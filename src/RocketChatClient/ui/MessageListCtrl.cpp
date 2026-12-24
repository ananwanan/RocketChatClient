// MessageListCtrl 实现：消息列表自绘控件（里程碑 C3；设计说明见 MessageListCtrl.h）。
//
// 虚拟化要点（替代 LVS_OWNERDATA 的等价实现）：
// - 行高前缀和 m_prefix（size = 行数+1）+ 二分查找定位可见行区间：绘制成本
//   恒为可见行数，与消息总量无关（1000+ 消息滚动流畅的关键）；
// - 滚动偏移 m_scrollPos 自管理（像素），原生滚动条仅做输入与指示
//   （SetScrollInfo 同步范围/位置）；前插更早历史时偏移 += 新行总高，
//   视口内容零跳动；
// - 行布局（grouped/height/bubbleX/Y/W/H）仅在 数据变化/宽度变化 时重算，
//   绘制路径零布局计算。

#include "pch.h"
#include "MessageListCtrl.h"

#include "TextConv.h"
#include "core/util/Markdown.h"
#include <unordered_map>
#define FMT_HEADER_ONLY
#include <fmt/xchar.h>

#include <algorithm>

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{

// ---- 布局常量（像素）----
constexpr int kRowSideMargin = 12;        ///< 行内容距控件左右边缘
constexpr int kAvatarSize = 34;           ///< 头像占位圆形直径
constexpr int kAvatarGap = 8;             ///< 头像与气泡/头行的水平间距
constexpr int kBubbleMaxWidth = 480;      ///< 气泡最大宽度（换行宽度与控件宽度解耦的上限）
constexpr int kBubbleMinAvailable = 80;   ///< 极窄窗口时气泡可用宽度兜底
constexpr int kBubblePadX = 12;           ///< 气泡内边距（水平）
constexpr int kBubblePadY = 8;            ///< 气泡内边距（垂直）
constexpr int kBubbleRadius = 12;         ///< 气泡圆角半径
constexpr int kHeaderHeight = 16;         ///< 昵称/时间头行高度
constexpr int kHeaderGap = 2;             ///< 头行与气泡的垂直间距
constexpr int kRowGap = 6;                ///< 行与行的垂直间距
constexpr long long kGroupWindowMs = 5 * 60 * 1000;   ///< 同发送者连续消息合并窗口（5 分钟）
constexpr int kSystemRowHeight = 28;      ///< 系统消息行高（单行居中）
constexpr int kTextFallbackLineHeight = 18;   ///< 无 DC 时文本测量的单行高度估计

// ---- 滚动常量 ----
constexpr int kScrollLinePixels = 30;     ///< 滚动"一行"的像素数（滚动条/键盘行滚动）
constexpr int kWheelLinesPerNotch = 3;    ///< 滚轮一格折算的行数
constexpr int kLoadMoreTopThreshold = 160;///< 距顶部该像素内视为"到顶"，触发加载更早历史
constexpr int kDefaultClientWidth = 640;  ///< 句柄未就绪时布局兜底宽度
constexpr int kDefaultClientHeight = 480; ///< 句柄未就绪时可见区兜底高度

// ---- 配色 ----
constexpr COLORREF kBackgroundColor = RGB(255, 255, 255);          ///< 列表背景（白）
constexpr COLORREF kOtherBubbleFill = RGB(241, 242, 244);          ///< 他人气泡底色
constexpr COLORREF kOtherBubbleBorder = RGB(226, 228, 232);        ///< 他人气泡描边
constexpr COLORREF kSelfBubbleFill = RGB(217, 234, 252);           ///< 本人气泡底色（浅蓝）
constexpr COLORREF kSelfBubbleBorder = RGB(196, 218, 242);         ///< 本人气泡描边
constexpr COLORREF kTextColor = RGB(32, 33, 36);                   ///< 正文
constexpr COLORREF kSecondaryTextColor = RGB(128, 128, 128);       ///< 时间/附件占位/空态提示
constexpr COLORREF kSystemTextColor = RGB(140, 140, 140);          ///< 系统消息

/// \brief 头像占位配色（8 色；昵称同色。白字粗体首字母在全部色上可读）。
const COLORREF kAvatarColors[] = {
    RGB(91, 155, 213),    // 蓝
    RGB(112, 173, 71),    // 绿
    RGB(237, 125, 49),    // 橙
    RGB(112, 48, 160),    // 紫
    RGB(0, 176, 240),     // 青
    RGB(192, 57, 43),     // 红
    RGB(0, 150, 136),     // 蓝绿
    RGB(63, 81, 181),     // 靛
};

const wchar_t kAttachmentPlaceholder[] = L"（附件）";   ///< 空文本消息的气泡占位（F2 前）
const wchar_t kFallbackNickname[] = L"用户";            ///< 发送者无任何名字时的兜底昵称

/// \brief 消息时间文本：同日 HH:mm / 同年 MM-dd HH:mm / 跨年 yyyy-MM-dd HH:mm。
///        时间未知（timestampMs <= 0）返回空串（头行不显示时间）。
std::wstring FormatMessageTime(long long timestampMs)
{
    if (timestampMs <= 0 || timestampMs > 32503679999000LL)
    {
        return std::wstring();
    }
    const CTime messageTime(static_cast<time_t>(timestampMs / 1000));
    const CTime now = CTime::GetCurrentTime();
    const auto hour = messageTime.GetHour(), minute = messageTime.GetMinute();
    if (messageTime.GetYear() != now.GetYear())
        return fmt::format(L"{:04}-{:02}-{:02} {:02}:{:02}", messageTime.GetYear(),
                           messageTime.GetMonth(), messageTime.GetDay(), hour, minute);
    if (messageTime.GetMonth() != now.GetMonth() || messageTime.GetDay() != now.GetDay())
        return fmt::format(L"{:02}-{:02} {:02}:{:02}", messageTime.GetMonth(),
                           messageTime.GetDay(), hour, minute);
    return fmt::format(L"{:02}:{:02}", hour, minute);
}

/// \brief userId → 头像/昵称配色索引（FNV-1a 32 位哈希取模：同一用户恒定同色）。
int HashColorIndex(const std::string& senderId)
{
    unsigned int hash = 2166136261u;
    for (const char c : senderId)
    {
        hash ^= static_cast<unsigned char>(c);
        hash *= 16777619u;
    }
    const size_t colorCount = sizeof(kAvatarColors) / sizeof(kAvatarColors[0]);
    return static_cast<int>(hash % colorCount);
}

/// \brief 整数夹取到 [lo, hi]。
int ClampInt(int value, int lo, int hi)
{
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

} // namespace

BEGIN_MESSAGE_MAP(CMessageListCtrl, CWnd)
    ON_WM_PAINT()
    ON_WM_ERASEBKGND()
    ON_WM_SIZE()
    ON_WM_VSCROLL()
    ON_WM_MOUSEWHEEL()
    ON_WM_KEYDOWN()
END_MESSAGE_MAP()

CMessageListCtrl::CMessageListCtrl() = default;

CMessageListCtrl::~CMessageListCtrl()
{
    // 子窗口通常随父窗口销毁；此处显式销毁确保句柄在成员（GDI 资源）之前脱离
    if (::IsWindow(m_hWnd))
    {
        DestroyWindow();
    }
}

// ---------------------------------------------------------------------------
// 公有接口
// ---------------------------------------------------------------------------

void CMessageListCtrl::SetSelfUserId(const std::string& userId)
{
    if (m_selfUserId == userId)
    {
        return;
    }
    m_selfUserId = userId;
    if (m_rows.empty())
    {
        return;
    }

    // 已有行：重算 isSelf（本人判定变化只影响对齐方向，不影响分组/高度），
    // 再整体重布局（滚动位置保持）
    for (RowLayout& row : m_rows)
    {
        row.isSelf = !row.isSystem && !m_selfUserId.empty() &&
                     !row.senderId.empty() && row.senderId == m_selfUserId;
    }
    RecomputeAllRows();
    if (::IsWindow(m_hWnd))
    {
        InvalidateRect(nullptr, TRUE);
    }
}

void CMessageListCtrl::SetEmptyHint(const std::wstring& text)
{
    m_emptyHint = text;
    if (::IsWindow(m_hWnd))
    {
        InvalidateRect(nullptr, TRUE);
    }
}

void CMessageListCtrl::SetMessages(const std::vector<Message>& oldestFirst)
{
    m_rows.clear();
    m_rows.reserve(oldestFirst.size());
    for (const Message& message : oldestFirst)
    {
        m_rows.push_back(BuildRowLayout(message));
    }

    RecomputeAllRows();
    m_scrollPos = MaxScroll();    // 滚动到底部（最新消息可见，聊天惯例）
    UpdateScrollbar();
    if (::IsWindow(m_hWnd))
    {
        InvalidateRect(nullptr, TRUE);
    }
}

void CMessageListCtrl::PrependMessages(const std::vector<Message>& oldestFirstOlder)
{
    if (oldestFirstOlder.empty())
    {
        return;
    }

    // 1) 构建更早消息的行布局（插入后由 RecomputeAllRows 统一计算几何：
    //    原首行的 prev 变为新末行，可能构成 grouped，须整体重算）
    std::vector<RowLayout> fresh;
    fresh.reserve(oldestFirstOlder.size());
    for (const Message& message : oldestFirstOlder)
    {
        fresh.push_back(BuildRowLayout(message));
    }

    // 2) 前插到序列头部
    const size_t freshCount = fresh.size();
    m_rows.insert(m_rows.begin(), fresh.begin(), fresh.end());

    // 3) 整体重布局 + 前缀和（O(n) 一次性，非逐帧）
    const int oldScrollPos = m_scrollPos;
    RecomputeAllRows();

    // 4) 滚动偏移补偿：偏移 += 新插入行总高 → 原首行在视口中的位置不变
    //    （RecomputeAllRows 已将旧偏移夹取到新范围；总高只增不减，无需再夹上界，
    //    但防御性夹取无害）
    const int addedHeight = m_prefix[freshCount];
    m_scrollPos = ClampInt(oldScrollPos + addedHeight, 0, MaxScroll());
    UpdateScrollbar();
    if (::IsWindow(m_hWnd))
    {
        InvalidateRect(nullptr, TRUE);
    }
}

void CMessageListCtrl::SetLoadMoreCallback(std::function<void()> callback)
{
    m_loadMoreCallback = std::move(callback);
}

// ---------------------------------------------------------------------------
// 布局与滚动
// ---------------------------------------------------------------------------

bool CMessageListCtrl::CanReuse(const RowLayout& row, const Message& m)
{
    // Replies also depend on their parent, which may have been edited or paged in.
    return !row.wasReply && m.threadId.empty() && !m.removed &&
           row.timestampMs == m.timestampMs && row.senderId == m.sender.userId &&
           row.isSystem == m.isSystem && row.edited == m.isEdited &&
           row.replyCount == m.replyCount && row.attachment == m.attachment &&
           row.senderLabel == (m.sender.displayName.empty() ? m.sender.username : m.sender.displayName) &&
           row.sourceText == m.text;
}

CMessageListCtrl::RowLayout CMessageListCtrl::BuildRowLayout(const Message& message) const
{
    RowLayout row;
    row.id = message.messageId;
    row.senderId = message.sender.userId;
    row.timestampMs = message.timestampMs;
    row.isSystem = message.isSystem;
    row.edited = message.isEdited;
    row.isSelf = !row.isSystem && !m_selfUserId.empty() &&
                 !row.senderId.empty() && row.senderId == m_selfUserId;

    // 绘制缓存：UTF-8 → UTF-16 一次性转换（绘制路径零转换）
    row.sourceText = message.text;
    row.attachment = message.attachment;
    row.replyCount = message.replyCount;
    row.wasReply = !message.threadId.empty();
    row.senderLabel = message.sender.displayName.empty() ? message.sender.username : message.sender.displayName;
    row.text = Utf8ToWide(message.isSystem ? message.text : MarkdownPreview(message.text));
    // DrawText 不会主动折断超长 URL 和连续标识符。只在绘制副本中加入可断行点。
    std::wstring wrapped;
    unsigned run = 0;
    for (wchar_t c : row.text)
    {
        if (c > 32 && c < 127) ++run;
        else run = 0;
        if (run > 36) { wrapped += L'\u200b'; run = 1; }
        wrapped += c;
    }
    row.text.swap(wrapped);
    if (!message.attachment.empty())
    {
        if (!row.text.empty()) row.text += L"\r\n";
        row.text += L"〔附件〕" + Utf8ToWide(message.attachment);
    }
    if (message.replyCount > 0)
        row.text += L"\r\n↳ " + std::to_wstring(message.replyCount) + L" 条回复";
    if (message.removed) row.text = L"（消息已删除）";
    std::wstring nickname = Utf8ToWide(message.sender.displayName);
    if (nickname.empty())
    {
        nickname = Utf8ToWide(message.sender.username);
    }
    if (nickname.empty())
    {
        nickname = kFallbackNickname;
    }
    row.nickname = std::move(nickname);
    row.timeText = FormatMessageTime(row.timestampMs);

    // 头像占位字母：昵称首字符（ASCII 转大写；CJK 原样）
    wchar_t initial = row.nickname.empty() ? L'?' : row.nickname.front();
    if (initial >= L'a' && initial <= L'z')
    {
        initial = static_cast<wchar_t>(initial - L'a' + L'A');
    }
    row.initial = initial;
    row.colorIndex = HashColorIndex(row.senderId);
    return row;
}

bool CMessageListCtrl::Grouped(const RowLayout& row, const RowLayout* prev)
{
    return prev && !row.edited && !prev->isSystem && !row.isSystem &&
           !row.senderId.empty() && prev->senderId == row.senderId &&
           prev->timestampMs > 0 && row.timestampMs >= prev->timestampMs &&
           row.timestampMs - prev->timestampMs <= kGroupWindowMs;
}

void CMessageListCtrl::ComputeRowGeometry(RowLayout& row, const RowLayout* prev, int clientWidth)
{
    row.grouped = Grouped(row, prev);

    if (row.isSystem)
    {
        row.height = kSystemRowHeight;
        row.bubbleX = 0;
        row.bubbleW = 0;
        row.bubbleH = 0;
        return;
    }

    // 气泡可用宽度 = 客户区宽 - 双边距（他人再减头像列）；正文按此换行测量
    int available = clientWidth - 2 * kRowSideMargin;
    if (!row.isSelf)
    {
        available -= (kAvatarSize + kAvatarGap);
    }
    if (available < kBubbleMinAvailable)
    {
        available = kBubbleMinAvailable;
    }
    available = (std::min)(available, kBubbleMaxWidth);
    int wrapWidth = available - 2 * kBubblePadX;
    if (wrapWidth < 40)
    {
        wrapWidth = 40;
    }

    const std::wstring body = row.text.empty() ? std::wstring(kAttachmentPlaceholder) : row.text;
    int measuredW = 0;
    int measuredH = 0;
    MeasureText(body, wrapWidth, &measuredW, &measuredH);

    row.bubbleW = ClampInt(measuredW + 2 * kBubblePadX, 2 * kBubblePadX + 8, available);
    row.bubbleH = measuredH + 2 * kBubblePadY;
    const int headerBlock = row.grouped ? 0 : (kHeaderHeight + kHeaderGap);
    row.height = headerBlock + row.bubbleH + kRowGap;

    if (row.isSelf)
    {
        // 本人消息：气泡右对齐（bubbleW 已夹取 ≤ available，不会越过左边距）
        row.bubbleX = clientWidth - kRowSideMargin - row.bubbleW;
        if (row.bubbleX < kRowSideMargin)
        {
            row.bubbleX = kRowSideMargin;
        }
    }
    else
    {
        row.bubbleX = kRowSideMargin + kAvatarSize + kAvatarGap;
    }
}

void CMessageListCtrl::RecomputeAllRows()
{
    int clientWidth = 0;
    if (::IsWindow(m_hWnd))
    {
        CRect rc;
        GetClientRect(&rc);
        clientWidth = rc.Width();
    }
    if (clientWidth <= 0)
    {
        clientWidth = kDefaultClientWidth;    // 句柄未就绪兜底（WM_SIZE 后会纠正）
    }
    m_lastClientWidth = clientWidth;

    for (size_t i = 0; i < m_rows.size(); ++i)
    {
        const RowLayout* prev = (i == 0) ? nullptr : &m_rows[i - 1];
        ComputeRowGeometry(m_rows[i], prev, clientWidth);
    }
    RebuildPrefixSums();

    m_scrollPos = ClampInt(m_scrollPos, 0, MaxScroll());
    UpdateScrollbar();
}

void CMessageListCtrl::RebuildPrefixSums()
{
    m_prefix.assign(m_rows.size() + 1, 0);
    for (size_t i = 0; i < m_rows.size(); ++i)
    {
        m_prefix[i + 1] = m_prefix[i] + m_rows[i].height;
    }
}

void CMessageListCtrl::VisibleRange(int* first, int* last) const
{
    *first = 0;
    *last = 0;
    const size_t count = m_rows.size();
    if (count == 0 || m_prefix.size() != count + 1)
    {
        return;
    }

    int clientHeight = 0;
    if (::IsWindow(m_hWnd))
    {
        CRect rc;
        GetClientRect(&rc);
        clientHeight = rc.Height();
    }
    if (clientHeight <= 0)
    {
        clientHeight = kDefaultClientHeight;
    }

    // first：满足 prefix[i+1] > scrollPos 的最小 i（行 i 覆盖 [prefix[i], prefix[i+1])）
    auto itFirst = std::upper_bound(m_prefix.begin(), m_prefix.end(), m_scrollPos);
    int f = static_cast<int>(itFirst - m_prefix.begin()) - 1;
    f = ClampInt(f, 0, static_cast<int>(count) - 1);

    // last：自 first+1 起首个 prefix[k] >= scrollPos + clientHeight 的 k（行 k-1 可见）
    const int target = m_scrollPos + clientHeight;
    auto itLast = std::lower_bound(m_prefix.begin() + f + 1, m_prefix.end(), target);
    int l = static_cast<int>(itLast - m_prefix.begin());
    if (l < f)
    {
        l = f;
    }

    *first = f;
    *last = l;
}

int CMessageListCtrl::TotalHeight() const
{
    return m_prefix.empty() ? 0 : m_prefix.back();
}

int CMessageListCtrl::MaxScroll() const
{
    int clientHeight = 0;
    if (::IsWindow(m_hWnd))
    {
        CRect rc;
        GetClientRect(&rc);
        clientHeight = rc.Height();
    }
    const int maxScroll = TotalHeight() - clientHeight;
    return maxScroll > 0 ? maxScroll : 0;
}

void CMessageListCtrl::UpdateScrollbar()
{
    if (!::IsWindow(m_hWnd))
    {
        return;
    }
    int clientHeight = 0;
    CRect rc;
    GetClientRect(&rc);
    clientHeight = rc.Height();

    SCROLLINFO si = {};
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL;
    si.nMin = 0;
    si.nMax = TotalHeight() > 0 ? TotalHeight() - 1 : 0;    // 位置域 = 0..(nMax - nPage + 1)
    si.nPage = clientHeight > 0 ? clientHeight : 1;
    si.nPos = m_scrollPos;
    SetScrollInfo(SB_VERT, &si, TRUE);
}

void CMessageListCtrl::ScrollByPixels(int deltaPixels)
{
    const int newPos = ClampInt(m_scrollPos + deltaPixels, 0, MaxScroll());
    if (newPos != m_scrollPos)
    {
        m_scrollPos = newPos;
        // 同步滚动条滑块位置（滚轮/键盘/行滚动路径；SB_THUMBTRACK 路径滑块
        // 已在正确位置，无需 SetScrollInfo，避免与拖动竞争）
        UpdateScrollbar();
        if (::IsWindow(m_hWnd))
        {
            InvalidateRect(nullptr, TRUE);
        }
    }
    NotifyLoadMoreAtTop();
}

void CMessageListCtrl::NotifyLoadMoreAtTop() const
{
    if (m_rows.empty() || !m_loadMoreCallback)
    {
        return;
    }
    if (m_scrollPos <= kLoadMoreTopThreshold)
    {
        m_loadMoreCallback();    // 同步回调；重入防护由父窗口"加载中"标志承担
    }
}

// ---------------------------------------------------------------------------
// 窗口过程
// ---------------------------------------------------------------------------

void CMessageListCtrl::OnPaint()
{
    CPaintDC dc(this);
    CRect client;
    GetClientRect(&client);
    if (client.IsRectEmpty())
    {
        return;
    }

    // 双缓冲：内存 DC 绘制后一次 BitBlt（配合 OnEraseBkgnd 返回 TRUE 消除闪烁）
    CDC memDC;
    if (!memDC.CreateCompatibleDC(&dc))
    {
        DrawContent(&dc);    // 兜底：直接在绘画 DC 上绘制
        return;
    }
    CBitmap memBmp;
    if (!memBmp.CreateCompatibleBitmap(&dc, client.Width(), client.Height()))
    {
        DrawContent(&dc);
        return;
    }
    CBitmap* pOldBmp = memDC.SelectObject(&memBmp);
    DrawContent(&memDC);
    dc.BitBlt(0, 0, client.Width(), client.Height(), &memDC, 0, 0, SRCCOPY);
    memDC.SelectObject(pOldBmp);
}

BOOL CMessageListCtrl::OnEraseBkgnd(CDC* /*pDC*/)
{
    return TRUE;    // 背景由 OnPaint 全量绘制（双缓冲），无需擦除
}

void CMessageListCtrl::OnSize(UINT /*nType*/, int /*cx*/, int /*cy*/)
{
    if (!::IsWindow(m_hWnd))
    {
        return;
    }
    CRect rc;
    GetClientRect(&rc);
    if (rc.Width() != m_lastClientWidth)
    {
        RecomputeAllRows();    // 宽度变化 → 全量重布局（含滚动夹取与滚动条同步）
    }
    else
    {
        m_scrollPos = ClampInt(m_scrollPos, 0, MaxScroll());
        UpdateScrollbar();
    }
    InvalidateRect(nullptr, TRUE);
}

void CMessageListCtrl::OnVScroll(UINT nSBCode, UINT nPos, CScrollBar* /*pScrollBar*/)
{
    switch (nSBCode)
    {
    case SB_LINEUP:
        ScrollByPixels(-kScrollLinePixels);
        break;
    case SB_LINEDOWN:
        ScrollByPixels(kScrollLinePixels);
        break;
    case SB_PAGEUP:
    {
        CRect rc;
        GetClientRect(&rc);
        ScrollByPixels(-(rc.Height() > 0 ? rc.Height() : kDefaultClientHeight));
        break;
    }
    case SB_PAGEDOWN:
    {
        CRect rc;
        GetClientRect(&rc);
        ScrollByPixels(rc.Height() > 0 ? rc.Height() : kDefaultClientHeight);
        break;
    }
    case SB_THUMBTRACK:
    case SB_THUMBPOSITION:
    {
        const int maxScroll = MaxScroll();
        SCROLLINFO info{sizeof(SCROLLINFO), SIF_TRACKPOS};
        const int pos = GetScrollInfo(SB_VERT, &info, SIF_TRACKPOS) ? info.nTrackPos : static_cast<int>(nPos);
        m_scrollPos = ClampInt(pos, 0, maxScroll);
        UpdateScrollbar();
        if (::IsWindow(m_hWnd))
        {
            InvalidateRect(nullptr, TRUE);
        }
        NotifyLoadMoreAtTop();
        break;
    }
    case SB_ENDSCROLL:
    default:
        break;
    }
}

BOOL CMessageListCtrl::OnMouseWheel(UINT /*nFlags*/, short zDelta, CPoint /*pt*/)
{
    const int notches = zDelta / WHEEL_DELTA;    // 一格 ±1；多格滚轮自然折算
    if (notches != 0)
    {
        ScrollByPixels(-notches * kScrollLinePixels * kWheelLinesPerNotch);
    }
    return TRUE;
}

void CMessageListCtrl::OnKeyDown(UINT nChar, UINT nRepCnt, UINT nFlags)
{
    switch (nChar)
    {
    case VK_UP:
        ScrollByPixels(-kScrollLinePixels);
        return;
    case VK_DOWN:
        ScrollByPixels(kScrollLinePixels);
        return;
    case VK_PRIOR:
    {
        CRect rc;
        GetClientRect(&rc);
        ScrollByPixels(-(rc.Height() > 0 ? rc.Height() : kDefaultClientHeight));
        return;
    }
    case VK_NEXT:
    {
        CRect rc;
        GetClientRect(&rc);
        ScrollByPixels(rc.Height() > 0 ? rc.Height() : kDefaultClientHeight);
        return;
    }
    case VK_HOME:
        if (m_scrollPos != 0)
        {
            m_scrollPos = 0;
            UpdateScrollbar();
            if (::IsWindow(m_hWnd))
            {
                InvalidateRect(nullptr, TRUE);
            }
        }
        NotifyLoadMoreAtTop();
        return;
    case VK_END:
    {
        const int pos = MaxScroll();
        if (m_scrollPos != pos)
        {
            m_scrollPos = pos;
            UpdateScrollbar();
            if (::IsWindow(m_hWnd))
            {
                InvalidateRect(nullptr, TRUE);
            }
        }
        return;
    }
    default:
        CWnd::OnKeyDown(nChar, nRepCnt, nFlags);
    }
}

// ---------------------------------------------------------------------------
// 绘制
// ---------------------------------------------------------------------------

void CMessageListCtrl::DrawContent(CDC* pDC) const
{
    CRect client;
    GetClientRect(&client);
    pDC->FillSolidRect(&client, kBackgroundColor);

    if (m_rows.empty())
    {
        DrawEmptyHint(pDC);
        return;
    }

    EnsureDrawResources();
    int first = 0;
    int last = 0;
    VisibleRange(&first, &last);
    for (int i = first; i < last; ++i)
    {
        const int rowTop = m_prefix[static_cast<size_t>(i)] - m_scrollPos;
        DrawRow(pDC, static_cast<size_t>(i), rowTop, client.Width());
    }
}

void CMessageListCtrl::DrawEmptyHint(CDC* pDC) const
{
    if (m_emptyHint.empty())
    {
        return;
    }
    CRect client;
    GetClientRect(&client);
    pDC->SetBkMode(TRANSPARENT);
    pDC->SetTextColor(kSecondaryTextColor);
    CFont* pBaseFont = GetParent() ? GetParent()->GetFont() : GetFont();
    CFont* pOldFont = (pBaseFont != nullptr) ? pDC->SelectObject(pBaseFont) : nullptr;
    pDC->DrawText(m_emptyHint.c_str(), -1, &client,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    if (pOldFont != nullptr)
    {
        pDC->SelectObject(pOldFont);
    }
}

void CMessageListCtrl::DrawRow(CDC* pDC, size_t index, int rowTop, int clientWidth) const
{
    const RowLayout& row = m_rows[index];
    CFont* pBaseFont = GetParent() ? GetParent()->GetFont() : GetFont();
    CFont* pOldFont = (pBaseFont != nullptr) ? pDC->SelectObject(pBaseFont) : nullptr;

    // ---- 系统消息：居中灰色单行 ----
    if (row.isSystem)
    {
        pDC->SetBkMode(TRANSPARENT);
        pDC->SetTextColor(kSystemTextColor);
        if (!row.text.empty())
        {
            CRect rc(0, rowTop, clientWidth, rowTop + row.height);
            pDC->DrawText(row.text.c_str(), -1, &rc,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        if (pOldFont != nullptr)
        {
            pDC->SelectObject(pOldFont);
        }
        return;
    }

    // ---- 头行（昵称 + 时间 + 已编辑标记；grouped 行省略）----
    if (!row.grouped)
    {
        const int headerTop = rowTop;
        if (!row.isSelf)
        {
            // 头像占位：圆形（userId 哈希配色）+ 白色粗体首字母
            const int ax = kRowSideMargin;
            const int ay = headerTop + 1;
            auto image = m_images.find(row.senderId);
            if (image != m_images.end())
            {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = kAvatarSize;
                bi.bmiHeader.biHeight = -kAvatarSize;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                const int saved = pDC->SaveDC();
                CRgn circle;
                circle.CreateEllipticRgn(ax, ay, ax + kAvatarSize, ay + kAvatarSize);
                pDC->SelectClipRgn(&circle, RGN_AND);
                ::SetDIBitsToDevice(pDC->GetSafeHdc(), ax, ay, kAvatarSize, kAvatarSize, 0, 0, 0,
                                    kAvatarSize, image->second.data(), &bi, DIB_RGB_COLORS);
                pDC->RestoreDC(saved);
            }
            else
            {
                CBrush* oldBrush = pDC->SelectObject(&m_avatarBrushes[static_cast<size_t>(row.colorIndex)]);
                CPen* pOldPen = pDC->SelectObject(&m_nullPen);
                pDC->Ellipse(ax, ay, ax + kAvatarSize, ay + kAvatarSize);
                pDC->SelectObject(pOldPen);

                CRect avatarRect(ax, ay, ax + kAvatarSize, ay + kAvatarSize);
                pDC->SetBkMode(TRANSPARENT);
                pDC->SetTextColor(RGB(255, 255, 255));
                CFont* pAvatarFont = (m_nicknameFont.GetSafeHandle() != nullptr)
                                         ? &m_nicknameFont : pBaseFont;
                CFont* pOldAvatarFont = (pAvatarFont != nullptr)
                                            ? pDC->SelectObject(pAvatarFont) : nullptr;
                pDC->DrawText(&row.initial, 1, &avatarRect,
                              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                if (pOldAvatarFont != nullptr)
                {
                    pDC->SelectObject(pOldAvatarFont);
                }
                pDC->SelectObject(oldBrush);
            }
        }

        pDC->SetBkMode(TRANSPARENT);
        int timeX = 0;
        if (!row.isSelf)
        {
            // 昵称（粗体，与头像同色系）
            timeX = kRowSideMargin + kAvatarSize + kAvatarGap;
            CFont* pNickFont = (m_nicknameFont.GetSafeHandle() != nullptr)
                                   ? &m_nicknameFont : pBaseFont;
            CFont* pOldNickFont = (pNickFont != nullptr) ? pDC->SelectObject(pNickFont) : nullptr;
            pDC->SetTextColor(kAvatarColors[static_cast<size_t>(row.colorIndex)]);
            const CSize nickExtent = pDC->GetTextExtent(
                row.nickname.c_str(), static_cast<int>(row.nickname.size()));
            CRect nickRect(timeX, headerTop, timeX + nickExtent.cx + 2, headerTop + kHeaderHeight);
            pDC->DrawText(row.nickname.c_str(), -1, &nickRect,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            if (pOldNickFont != nullptr)
            {
                pDC->SelectObject(pOldNickFont);
            }
            timeX += nickExtent.cx + 8;
        }

        // 时间（+ 已编辑标记）：他人接昵称后左对齐；本人右对齐至气泡右缘
        std::wstring timeText = row.timeText;
        if (row.edited)
        {
            if (!timeText.empty())
            {
                timeText += L" · ";
            }
            timeText += L"已编辑";
        }
        if (!timeText.empty())
        {
            if (pBaseFont) pDC->SelectObject(pBaseFont);
            pDC->SetTextColor(kSecondaryTextColor);
            if (row.isSelf)
            {
                CRect rc(kRowSideMargin, headerTop, clientWidth - kRowSideMargin,
                         headerTop + kHeaderHeight);
                pDC->DrawText(timeText.c_str(), -1, &rc,
                              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }
            else
            {
                CRect rc(timeX, headerTop, clientWidth - kRowSideMargin, headerTop + kHeaderHeight);
                pDC->DrawText(timeText.c_str(), -1, &rc,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }
        }
    }

    // ---- 气泡（圆角矩形 + 自动换行正文）----
    const int bubbleTop = rowTop + (row.grouped ? 0 : (kHeaderHeight + kHeaderGap));
    CRect bubbleRect(row.bubbleX, bubbleTop,
                     row.bubbleX + row.bubbleW, bubbleTop + row.bubbleH);
    CBrush* oldBubbleBrush = pDC->SelectObject(row.isSelf ? &m_bubbleBrushSelf : &m_bubbleBrushOther);
    CPen* pOldBubblePen = pDC->SelectObject(row.isSelf ? &m_bubblePenSelf : &m_bubblePenOther);
    pDC->RoundRect(bubbleRect.left, bubbleRect.top, bubbleRect.right, bubbleRect.bottom,
                   kBubbleRadius, kBubbleRadius);
    pDC->SelectObject(pOldBubblePen);
    if (oldBubbleBrush) pDC->SelectObject(oldBubbleBrush);

    if (pBaseFont) pDC->SelectObject(pBaseFont);
    pDC->SetBkMode(TRANSPARENT);
    CRect textRect(bubbleRect.left + kBubblePadX, bubbleRect.top + kBubblePadY,
                   bubbleRect.right - kBubblePadX, bubbleRect.bottom - kBubblePadY);
    if (row.text.empty())
    {
        // 空文本（纯附件消息，F2 渲染附件前）：灰色占位
        pDC->SetTextColor(kSecondaryTextColor);
        pDC->DrawText(kAttachmentPlaceholder, -1, &textRect,
                      DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    else
    {
        pDC->SetTextColor(kTextColor);
        pDC->DrawText(row.text.c_str(), -1, &textRect, DT_WORDBREAK | DT_NOPREFIX);
    }

    if (pOldFont != nullptr)
    {
        pDC->SelectObject(pOldFont);
    }
}

void CMessageListCtrl::EnsureDrawResources() const
{
    if (m_bubbleBrushOther.GetSafeHandle() != nullptr)
    {
        return;    // 已创建
    }

    m_bubbleBrushOther.CreateSolidBrush(kOtherBubbleFill);
    m_bubbleBrushSelf.CreateSolidBrush(kSelfBubbleFill);
    m_bubblePenOther.CreatePen(PS_SOLID, 1, kOtherBubbleBorder);
    m_bubblePenSelf.CreatePen(PS_SOLID, 1, kSelfBubbleBorder);
    m_nullPen.CreatePen(PS_NULL, 0, RGB(0, 0, 0));

    static_assert(sizeof(kAvatarColors) / sizeof(kAvatarColors[0]) == kAvatarColorCount,
                  "kAvatarColors 条目数必须与 kAvatarColorCount 一致");
    for (std::size_t i = 0; i < kAvatarColorCount; ++i)
    {
        m_avatarBrushes[i].CreateSolidBrush(kAvatarColors[i]);
    }

    // 昵称/头像首字母字体：控件当前字体（继承对话框字体）的粗体版本
    CFont* pBase = GetParent() ? GetParent()->GetFont() : GetFont();
    if (pBase != nullptr && pBase->GetSafeHandle() != nullptr)
    {
        LOGFONT lf = {};
        if (::GetObject(pBase->GetSafeHandle(), sizeof(lf), &lf) > 0)
        {
            lf.lfWeight = FW_BOLD;
            m_nicknameFont.CreateFontIndirect(&lf);
        }
    }
}

void CMessageListCtrl::MeasureText(const std::wstring& text, int wrapWidth,
                                   int* outWidth, int* outHeight)
{
    *outWidth = 0;
    *outHeight = 0;
    if (text.empty())
    {
        return;
    }
    if (wrapWidth < 1)
    {
        wrapWidth = 1;
    }

    CDC* pDC = ::IsWindow(m_hWnd) ? GetDC() : nullptr;
    if (pDC == nullptr)
    {
        // 句柄未就绪兜底：按平均字宽估计（仅影响初始布局，WM_SIZE 重布局会纠正）
        *outWidth = ClampInt(static_cast<int>(text.size()) * 9, 1, wrapWidth);
        *outHeight = kTextFallbackLineHeight;
        return;
    }

    CFont* pFont = GetParent() ? GetParent()->GetFont() : GetFont();
    CFont* pOldFont = (pFont != nullptr) ? pDC->SelectObject(pFont) : nullptr;
    CRect rc(0, 0, wrapWidth, 0);
    pDC->DrawText(text.c_str(), -1, &rc, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    if (pOldFont != nullptr)
    {
        pDC->SelectObject(pOldFont);
    }
    ReleaseDC(pDC);

    int w = rc.Width();
    w = ClampInt(w, 1, wrapWidth);
    int h = rc.Height();
    if (h < 1)
    {
        h = 1;
    }
    *outWidth = w;
    *outHeight = h;
}
void CMessageListCtrl::Avatar(const std::string& id, std::vector<unsigned char> pixels)
{
    if (pixels.size() != 4 * kAvatarSize * kAvatarSize) return;
    if (m_images.size() >= 768) m_images.erase(m_images.begin());
    m_images[id] = std::move(pixels);
    Invalidate(FALSE);
}

std::string CMessageListCtrl::Hit(CPoint screen) const
{
    ScreenToClient(&screen);
    CRect bounds;
    GetClientRect(&bounds);
    if (!bounds.PtInRect(screen) || m_rows.empty()) return {};
    int y = screen.y + m_scrollPos;
    if (y < 0 || y >= TotalHeight()) return {};
    const auto i = std::upper_bound(m_prefix.begin(), m_prefix.end(), y) - m_prefix.begin() - 1;
    return m_rows[i].id;
}

void CMessageListCtrl::ToEnd()
{
    m_scrollPos = MaxScroll();
    UpdateScrollbar();
    Invalidate(FALSE);
}

// 复用已有行高，保留阅读位置。锚点跟随消息 ID，前插、删除或编辑不强制回底。
void CMessageListCtrl::Update(const std::vector<Message>& messages, bool follow)
{
    int first = 0, last = 0;
    VisibleRange(&first, &last);
    std::string anchor;
    int inset = 0;
    if (!follow && first < last)
    {
        anchor = m_rows[first].id;
        inset = m_scrollPos - m_prefix[first];
    }
    std::unordered_map<std::string, const Message*> index;
    index.reserve(messages.size());
    std::unordered_map<std::string, size_t> oldRows;
    oldRows.reserve(m_rows.size());
    for (size_t i = 0; i < m_rows.size(); ++i) oldRows.emplace(m_rows[i].id, i);
    for (const auto& m : messages) index[m.messageId] = &m;
    std::vector<RowLayout> rows;
    rows.reserve(messages.size());
    for (const auto& m : messages)
    {
        const auto pos = rows.size();
        const auto old = oldRows.find(m.messageId);
        const bool reuse = old != oldRows.end() && CanReuse(m_rows[old->second], m);
        auto row = reuse ? std::move(m_rows[old->second]) : BuildRowLayout(m);
        if (reuse) oldRows.erase(old);
        if (!m.threadId.empty())
        {
            auto parent = index.find(m.threadId);
            std::wstring quote = L"↳ 回复线程";
            if (parent != index.end())
            {
                const Message& p = *parent->second;
                auto excerpt = Utf8ToWide(p.text.empty() ? p.attachment : p.text);
                std::replace(excerpt.begin(), excerpt.end(), L'\n', L' ');
                std::replace(excerpt.begin(), excerpt.end(), L'\r', L' ');
                if (excerpt.size() > 72) excerpt = excerpt.substr(0, 72) + L"…";
                quote = L"↳ " + Utf8ToWide(p.sender.displayName) + L"  " + excerpt;
            }
            row.text = quote + L"\r\n" + row.text;
        }
        const RowLayout* prev = pos ? &rows.back() : nullptr;
        if (!reuse || row.grouped != Grouped(row, prev))
            ComputeRowGeometry(row, prev, m_lastClientWidth > 0 ? m_lastClientWidth : kDefaultClientWidth);
        rows.emplace_back(std::move(row));
    }
    m_rows.swap(rows);
    RebuildPrefixSums();
    if (follow) m_scrollPos = MaxScroll();
    else
    {
        for (size_t i = 0; i < m_rows.size(); ++i)
            if (!anchor.empty() && m_rows[i].id == anchor)
            {
                m_scrollPos = m_prefix[i] + inset;
                break;
            }
        m_scrollPos = ClampInt(m_scrollPos, 0, MaxScroll());
    }
    UpdateScrollbar();
    Invalidate(FALSE);
}

void CMessageListCtrl::RefreshDate()
{
    SYSTEMTIME local{};
    ::GetLocalTime(&local);
    const int date = local.wYear * 10000 + local.wMonth * 100 + local.wDay;
    if (date == m_displayDate) return;
    m_displayDate = date;
    for (auto& row : m_rows) row.timeText = FormatMessageTime(row.timestampMs);
    if (!m_rows.empty()) Invalidate(FALSE);
}
