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
#include "Theme.h"
#pragma comment(lib, "msimg32.lib")
#include "core/util/Markdown.h"
#include <unordered_map>
#define FMT_HEADER_ONLY
#include <fmt/xchar.h>

#include <algorithm>
#include <cstdlib>
#include <gdiplus.h>

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{
// 先按原始消息识别提及，再取得 Markdown、表情和公式排版后的 UTF-16 位置。
// 用独立的占位符保护显示名里的空格和 Markdown 符号，避免把代码中的相同用户名也染色。
class MentionPreview
{
    static constexpr wchar_t FIRST = 0xe100, LAST = 0xf8ff;
    std::vector<std::wstring> m_tokens;

public:
    void Mask(std::wstring& text, const std::map<std::string, std::string>& names)
    {
        m_tokens.clear();
        if (text.find(L'@') == std::wstring::npos)
            return;
        const auto source = WideToUtf8(text);
        if (text.find(L"&#") != std::wstring::npos ||
            std::any_of(text.begin(), text.end(), [](wchar_t c) { return c >= FIRST && c <= LAST; }))
        {
            text = Utf8ToWide(Message::DisplayMentions(source, names));
            return;
        }
        text = Utf8ToWide(Message::DisplayMentions(source, names, [&](const std::string& token) {
            if (m_tokens.size() > LAST - FIRST)
                return token;
            const auto marker = static_cast<wchar_t>(FIRST + m_tokens.size());
            m_tokens.push_back(Utf8ToWide(token));
            return WideToUtf8(std::wstring(1, marker));
        }));
    }

    void Restore(
        std::wstring& text,
        std::vector<Emoji::Mention>& mentions,
        size_t offset,
        std::vector<Latex::Span>* formulas = nullptr) const
    {
        if (m_tokens.empty())
            return;
        size_t formula = 0;
        std::wstring out;
        for (size_t i = 0; i < text.size(); ++i)
        {
            if (formulas && formula < formulas->size() && (*formulas)[formula].start == i)
            {
                auto& span = (*formulas)[formula++];
                span.start = out.size();
                out.append(text, i, span.length);
                i += span.length - 1;
                continue;
            }
            const auto index = static_cast<size_t>(text[i] - FIRST);
            if (index >= m_tokens.size())
                out += text[i];
            else
            {
                const auto& token = m_tokens[index];
                mentions.push_back({offset + out.size(), token.size()});
                out += token;
            }
        }
        text.swap(out);
    }
};

// ---- 布局常量（像素）----
const int kRowSideMargin = Theme::ChatPx(19);        ///< 行内容距控件左右边缘
const int kAvatarSize = Theme::ChatPx(32);           ///< 头像占位圆形直径
const int kAvatarGap = Theme::ChatPx(8);             ///< 头像与气泡/头行的水平间距
const int kBubbleMaxWidth = Theme::ChatPx(480);      ///< 气泡最大宽度（换行宽度与控件宽度解耦的上限）
constexpr int kBubbleMinAvailable = 80;              ///< 极窄窗口时气泡可用宽度兜底
const int kBubblePadX = Theme::ChatPx(10);           ///< 气泡内边距（水平）
const int kBubblePadY = Theme::ChatPx(7);            ///< 气泡内边距（垂直）
const int kBubbleRadius = Theme::ChatPx(11);         ///< 气泡圆角半径
const int kHeaderHeight = Theme::ChatPx(18);         ///< 昵称/时间头行高度
constexpr int kHeaderGap = 3;                        ///< 头行与气泡的垂直间距
constexpr int kTimeBand = 44;                        ///< 居中时间标签及上下留白
constexpr int kRowGap = 8;                           ///< 行与行的垂直间距
constexpr long long kGroupWindowMs = 5 * 60 * 1000;  ///< 同发送者连续消息合并窗口（5 分钟）
constexpr int kSystemRowHeight = 28;                 ///< 系统消息行高（单行居中）
constexpr int kTextFallbackLineHeight = 18;          ///< 无 DC 时文本测量的单行高度估计

// ---- 滚动常量 ----
constexpr int kScrollLinePixels = 30;       ///< 滚动"一行"的像素数（滚动条/键盘行滚动）
constexpr int kWheelLinesPerNotch = 3;      ///< 滚轮一格折算的行数
constexpr int kLoadMoreTopThreshold = 160;  ///< 距顶部该像素内视为"到顶"，触发加载更早历史
constexpr int kDefaultClientWidth = 640;    ///< 句柄未就绪时布局兜底宽度
constexpr int kDefaultClientHeight = 480;   ///< 句柄未就绪时可见区兜底高度

const wchar_t kAttachmentPlaceholder[] = L"（附件）";  ///< 空文本消息的气泡占位（F2 前）
const wchar_t kFallbackNickname[] = L"用户";           ///< 发送者无任何名字时的兜底昵称

/// \brief 消息时间文本：同日 HH:mm / 同年 MM-dd HH:mm / 跨年 yyyy-MM-dd HH:mm。
///        时间未知（timestampMs <= 0）返回空串（头行不显示时间）。
std::wstring FormatMessageTime(long long timestampMs, int& localDate)
{
    if (timestampMs <= 0 || timestampMs > 32503679999000LL)
    {
        return std::wstring();
    }
    const CTime messageTime(static_cast<time_t>(timestampMs / 1000));
    localDate = messageTime.GetYear() * 10000 + messageTime.GetMonth() * 100 + messageTime.GetDay();
    const CTime now = CTime::GetCurrentTime();
    const auto hour = messageTime.GetHour(), minute = messageTime.GetMinute();
    if (messageTime.GetYear() != now.GetYear())
        return fmt::format(
            L"{:04}-{:02}-{:02} {:02}:{:02}", messageTime.GetYear(), messageTime.GetMonth(), messageTime.GetDay(), hour,
            minute);
    if (messageTime.GetMonth() != now.GetMonth() || messageTime.GetDay() != now.GetDay())
        return fmt::format(L"{:02}-{:02} {:02}:{:02}", messageTime.GetMonth(), messageTime.GetDay(), hour, minute);
    return fmt::format(L"{:02}:{:02}", hour, minute);
}

/// \brief 整数夹取到 [lo, hi]。
int ClampInt(int value, int lo, int hi)
{
    if (value < lo)
        return lo;
    if (value > hi)
        return hi;
    return value;
}

}  // namespace

BEGIN_MESSAGE_MAP(CMessageListCtrl, CWnd)
    ON_WM_PAINT()
    ON_WM_LBUTTONDOWN()
    ON_WM_MOUSEMOVE()
    ON_WM_CAPTURECHANGED()
    ON_WM_LBUTTONUP()
    ON_WM_SETCURSOR()
    ON_WM_ERASEBKGND()
    ON_WM_SIZE()
    ON_WM_NCHITTEST()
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

void CMessageListCtrl::SetSelfUser(const std::string& userId, const std::string& username)
{
    m_selfUsername = username;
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
        row.isSelf = !row.isSystem && !m_selfUserId.empty() && !row.senderId.empty() && row.senderId == m_selfUserId;
    }
    RecomputeAllRows();
    UpdateScrollbar();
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

void CMessageListCtrl::SetMessages(const std::vector<Message>& oldestFirst, bool loading)
{
    m_cleared.clear();
    m_highlightId.clear();
    ClearSelection();
    m_folded.clear();
    m_thumbnails.clear();
    m_rows.clear();
    m_rows.reserve(oldestFirst.size());
    for (const Message& message : oldestFirst)
    {
        m_rows.push_back(BuildRowLayout(message));
    }

    RecomputeAllRows();
    m_scrollPos = MaxScroll();  // 滚动到底部（最新消息可见，聊天惯例）
    // 内容立即清空，等待缓存或首页的实际范围，避免先禁用滑块又立即启用。
    if (!loading || !Theme::Dark || !m_rows.empty())
        UpdateScrollbar();
    if (::IsWindow(m_hWnd))
    {
        InvalidateRect(nullptr, TRUE);
    }
}

void CMessageListCtrl::ClearScreen()
{
    for (const auto& row : m_rows)
        m_cleared.insert(row.id);
    ClearSelection();
    m_rows.clear();
    m_highlightId.clear();
    m_folded.clear();
    m_thumbnails.clear();
    m_scrollPos = 0;
    RecomputeAllRows();
    UpdateScrollbar();
    Invalidate(FALSE);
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
    const int oldBody = m_rows.empty() ? 0 : m_rows.front().bubbleY;
    ClearSelection();
    m_rows.insert(m_rows.begin(), fresh.begin(), fresh.end());

    // 3) 整体重布局 + 前缀和（O(n) 一次性，非逐帧）
    const int oldScrollPos = m_scrollPos;
    RecomputeAllRows();

    // 4) 原首行的时间标签、头像可能并入上一页，按正文位置补偿偏移。
    const int newBody = freshCount < m_rows.size() ? m_rows[freshCount].bubbleY : 0;
    const int addedHeight = m_prefix[freshCount] + newBody - oldBody;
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

bool CMessageListCtrl::RememberName(std::string username, const std::string& display)
{
    if (username.empty() || display.empty() || username == display)
        return false;
    for (auto& ch : username)
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
    if (m_names[username] == display)
        return false;
    m_names[username] = display;
    ++m_nameVersion;
    return true;
}

bool CMessageListCtrl::CanReuse(const RowLayout& row, const Message& m) const
{
    // Replies also depend on their parent, which may have been edited or paged in.
    return (row.nameVersion == m_nameVersion ||
            (m.text.find('@') == std::string::npos && m.quotedText.find('@') == std::string::npos &&
             m.caption.find('@') == std::string::npos)) &&
           row.fileSize == m.fileSize && m.quoteId.empty() && !row.wasReply && m.threadId.empty() && !m.removed &&
           row.timestampMs == m.timestampMs && row.senderId == m.sender.userId && row.isSystem == m.isSystem &&
           row.edited == m.isEdited && row.replyCount == m.replyCount && row.attachment == m.attachment &&
           row.senderLabel == (m.sender.displayName.empty() ? m.sender.username : m.sender.displayName) &&
           row.sourceText == m.text && row.quotedText == m.quotedText && row.filePath == m.filePath &&
           row.encrypted == m.encrypted && row.media == m.MediaType() && row.caption == m.caption &&
           row.mentioned == m.Mentions(m_selfUserId, m_selfUsername);
}

CMessageListCtrl::RowLayout CMessageListCtrl::BuildRowLayout(const Message& message) const
{
    RowLayout row;
    row.nameVersion = m_nameVersion;
    row.fileSize = message.fileSize;
    row.mediaId = row.id = message.messageId;
    row.senderId = message.sender.userId;
    row.timestampMs = message.timestampMs;
    row.isSystem = message.isSystem;
    row.edited = message.isEdited;
    row.isSelf = !row.isSystem && !m_selfUserId.empty() && !row.senderId.empty() && row.senderId == m_selfUserId;

    // 绘制缓存：UTF-8 → UTF-16 一次性转换（绘制路径零转换）
    row.sourceText = message.text;
    row.caption = message.caption;
    row.mentioned = message.Mentions(m_selfUserId, m_selfUsername);
    row.attachment = message.attachment;
    row.quotedText = message.quotedText;
    row.thumbnails = m_showThumbnails;
    row.media = message.MediaType();
    row.filePath = message.filePath;
    row.encrypted = message.encrypted;
    if (!message.removed && !message.encrypted && !message.UploadPath(m_server).empty())
        row.fileAction =
            row.media == Message::Media::Image ? L"预览图片"
            : row.media == Message::Media::Video
                ? L"播放视频"
                : L"查看附件";
    const auto links = message.WebLinks();
    if (!links.empty() && !message.removed && !message.encrypted)
        row.linkAction = links.size() == 1 ? L"打开链接" : L"打开链接 (" + std::to_wstring(links.size()) + L")";
    row.replyCount = message.replyCount;
    row.wasReply = !message.threadId.empty();
    row.senderLabel = message.sender.displayName.empty() ? message.sender.username : message.sender.displayName;
    row.text = Utf8ToWide(message.DisplayBody());
    if (message.isSystem)
        Emoji::Expand(row.text);
    else if (!message.removed)
    {
        MentionPreview preview;
        row.formulas = Latex::Preview(row.text, [&](std::wstring& display) {
            preview.Mask(display, m_names);
            Emoji::Expand(display);
            if (display.find_first_of(L"*_~\x60[]#|>\n") != std::wstring::npos || display.rfind(L"- ", 0) == 0)
                display = Utf8ToWide(MarkdownPreview(WideToUtf8(display)));
        });
        preview.Restore(row.text, row.mentions, 0, &row.formulas);
    }
    if (!message.removed && !message.quotedText.empty())
    {
        auto quoted = Utf8ToWide(Message::DisplayMentions(message.quotedText, m_names));
        Emoji::Expand(quoted);
        if (quoted.size() > 160)
            quoted = quoted.substr(0, 160) + L"…";
        row.PrependQuote(L"▎ " + quoted + L"\r\n");
    }
    if (!message.removed && !message.caption.empty())
    {
        if (!row.text.empty())
            row.text += L"\r\n";
        auto caption = Utf8ToWide(message.caption);
        MentionPreview preview;
        preview.Mask(caption, m_names);
        Emoji::Expand(caption);
        preview.Restore(caption, row.mentions, row.text.size());
        row.text += caption;
    }
    if (!message.attachment.empty())
    {
        if (!row.text.empty())
            row.text += L"\r\n";
        row.text +=
            (row.media == Message::Media::Image ? L"图片  "
             : row.media == Message::Media::Video
                 ? L"视频  "
                 : L"附件  ") +
            Utf8ToWide(message.attachment);
        if (!message.fileSize.empty())
            row.text += L"  ·  " + Utf8ToWide(message.fileSize);
    }
    if (message.replyCount > 0)
        row.text += L"\r\n↳ " + std::to_wstring(message.replyCount) + L" 条回复";
    if (message.removed)
        row.text = L"（消息已删除）";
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
    row.timeText = FormatMessageTime(row.timestampMs, row.localDate);

    // 头像占位字母：昵称首字符（ASCII 转大写；CJK 原样）
    row.initial = row.nickname.substr(0, IS_HIGH_SURROGATE(row.nickname.front()) ? 2 : 1);
    if (row.initial[0] >= L'a' && row.initial[0] <= L'z')
    {
        row.initial[0] = static_cast<wchar_t>(row.initial[0] - L'a' + L'A');
    }
    return row;
}

bool CMessageListCtrl::Grouped(const RowLayout& row, const RowLayout* prev)
{
    return prev && !row.edited && !row.mentioned && !prev->isSystem && !row.isSystem && !row.senderId.empty() &&
           prev->senderId == row.senderId && row.localDate == prev->localDate && prev->timestampMs > 0 &&
           row.timestampMs >= prev->timestampMs && row.timestampMs - prev->timestampMs <= kGroupWindowMs;
}

void CMessageListCtrl::ComputeRowGeometry(RowLayout& row, int clientWidth)
{
    if (row.isSystem)
    {
        row.bubbleX = 0;
        row.bubbleW = 0;
        row.bubbleH = 0;
        return;
    }

    // 两侧分别为自己的或对方的头像预留一列；连续发言与首条消息的正文对齐。
    int available = clientWidth - 2 * kRowSideMargin - kAvatarSize - kAvatarGap;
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
    row.emoji = Emoji::Measure(body, wrapWidth, measuredW, measuredH, row.formulas, row.quoteLength, row.mentions);
    if (!row.emoji)
        MeasureText(body, wrapWidth, &measuredW, &measuredH);

    row.bubbleW = ClampInt(measuredW + 2 * kBubblePadX, 2 * kBubblePadX + 8, available);
    if (row.ActionHeight())
    {
        const int minWidth = !row.fileAction.empty() && !row.linkAction.empty() ? 226 : 124;
        row.bubbleW = (std::min)(available, (std::max)(minWidth, row.bubbleW));
    }
    if (row.PreviewHeight())
        row.bubbleW = (std::min)(available, (std::max)(264, row.bubbleW));
    row.bubbleH = measuredH + 2 * kBubblePadY + row.ActionHeight() + row.PreviewHeight();
    const int inset = kRowSideMargin + kAvatarSize + kAvatarGap;
    row.bubbleX = row.isSelf ? (std::max)(kRowSideMargin, clientWidth - inset - row.bubbleW) : inset;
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
        clientWidth = kDefaultClientWidth;  // 句柄未就绪兜底（WM_SIZE 后会纠正）
    }
    m_lastClientWidth = clientWidth;

    for (auto& row : m_rows)
        ComputeRowGeometry(row, clientWidth);
    RebuildPrefixSums();

    m_scrollPos = ClampInt(m_scrollPos, 0, MaxScroll());
}

void CMessageListCtrl::RebuildPrefixSums()
{
    m_prefix.assign(m_rows.size() + 1, 0);
    for (size_t i = 0; i < m_rows.size();)
    {
        auto& head = m_rows[i];
        size_t end = i + 1;
        while (end < m_rows.size() && Grouped(m_rows[end], &m_rows[end - 1]))
            ++end;
        head.groupSize = end - i;
        head.folded = CanFold(head) && m_folded.count(head.id);
        // 翻页、删除或编辑会改变相邻关系，即使复用了正文布局也须重算时间标签。
        head.showTime =
            !head.timeText.empty() &&
            (!i || m_rows[i - 1].localDate != head.localDate ||
             std::abs(head.timestampMs - m_rows[i - 1].timestampMs) > kGroupWindowMs);
        for (size_t j = i; j < end; ++j)
        {
            auto& row = m_rows[j];
            row.grouped = j != i;
            row.hidden = row.grouped && head.folded;
            if (row.grouped)
            {
                row.groupSize = 1;
                row.folded = false;
                row.showTime = false;
            }
            row.headerY = row.showTime ? kTimeBand : row.grouped ? 0 : 6;
            const bool header =
                !row.grouped && !row.isSystem && (!row.isSelf || row.edited || CanFold(row) || !row.showTime);
            row.bubbleY = row.headerY + (header ? kHeaderHeight + kHeaderGap : 0);
            row.height = row.bubbleY + (row.isSystem ? kSystemRowHeight : row.bubbleH + kRowGap);
            m_prefix[j + 1] = m_prefix[j] + (row.hidden ? 0 : row.height);
        }
        i = end;
    }
}

void CMessageListCtrl::RevealNewTail(const std::string& previousTail)
{
    // 返回会话或收到新消息时，不要把新增的同组发言折叠成已读。
    if (m_folded.empty() || m_rows.empty() || m_rows.back().id == previousTail)
        return;
    size_t head = m_rows.size() - 1;
    while (head && Grouped(m_rows[head], &m_rows[head - 1]))
        --head;
    if (head + 1 < m_rows.size())
        m_folded.erase(m_rows[head].id);
}

void CMessageListCtrl::SetMessageFolding(bool enabled)
{
    if (m_messageFolding == enabled)
        return;
    m_messageFolding = enabled;
    if (!enabled)
        m_folded.clear();
    if (!m_rows.empty())
        Restore(Remember());
}

void CMessageListCtrl::ToggleMessages(const std::string& id)
{
    if (!m_messageFolding || id.empty())
        return;
    ClearSelection();
    if (!m_folded.erase(id))
        m_folded.insert(id);
    RebuildPrefixSums();
    m_scrollPos = ClampInt(m_scrollPos, 0, MaxScroll());
    UpdateScrollbar();
    Invalidate(FALSE);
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
    // 内容不足一屏时 lower_bound 返回 end()，前缀数组比行数多一个元素。
    *last = (std::min)(l, static_cast<int>(count));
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
    CRect rc;
    GetClientRect(&rc);
    const int clientHeight = (std::max)(1, rc.Height());
    const int height = TotalHeight();

    SCROLLINFO si = {};
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL;
    si.nMin = 0;
    si.nMax = (std::max)(0, height - 1);  // 位置域 = 0..(nMax - nPage + 1)
    si.nPage = clientHeight;
    si.nPos = m_scrollPos;
    // SIF_DISABLENOSCROLL 切换可用状态时，即使 bRedraw 为 FALSE，系统仍会直接画一次滚动条。
    const bool changing =
        Theme::Dark && IsWindowVisible() && ((GetScrollLimit(SB_VERT) > 0) != (height > clientHeight));
    if (changing)
        SetRedraw(FALSE);
    SetScrollInfo(SB_VERT, &si, !Theme::Dark);
    if (changing)
    {
        SetRedraw(TRUE);
        RedrawWindow(nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
    }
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
        m_loadMoreCallback();  // 同步回调；重入防护由父窗口"加载中"标志承担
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

    CMemDC frame(dc, client);
    DrawContent(&frame.GetDC());
}

BOOL CMessageListCtrl::OnEraseBkgnd(CDC* /*pDC*/)
{
    return TRUE;  // 背景由 OnPaint 全量绘制（双缓冲），无需擦除
}

void CMessageListCtrl::OnSize(UINT /*nType*/, int /*cx*/, int /*cy*/)
{
    if (!::IsWindow(m_hWnd))
    {
        return;
    }
    CRect rc;
    GetClientRect(&rc);
    if (rc.IsRectEmpty())
        return;
    const bool follow = TotalHeight() - m_lastClientHeight - m_scrollPos < 12;
    int first = 0, last = 0;
    VisibleRange(&first, &last);
    const int inset = first < last ? m_scrollPos - m_prefix[first] : 0;
    m_lastClientHeight = rc.Height();
    if (rc.Width() != m_lastClientWidth)
        RecomputeAllRows();
    if (follow)
        m_scrollPos = MaxScroll();
    else if (first < last)
        m_scrollPos = ClampInt(m_prefix[first] + inset, 0, MaxScroll());
    else
        m_scrollPos = ClampInt(m_scrollPos, 0, MaxScroll());
    UpdateScrollbar();
    Invalidate(FALSE);
}

LRESULT CMessageListCtrl::OnNcHitTest(CPoint point)
{
    // 等待新会话时保留的滑块仅用于显示，不能拖动旧会话的滚动范围。
    const auto hit = CWnd::OnNcHitTest(point);
    return hit == HTVSCROLL && m_rows.empty() && Theme::Dark ? HTNOWHERE : hit;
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
    const int notches = zDelta / WHEEL_DELTA;  // 一格 ±1；多格滚轮自然折算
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

void CMessageListCtrl::ShowThumbnails(bool enabled)
{
    if (m_showThumbnails == enabled)
        return;
    const auto position = Remember();
    const bool follow = AtEnd();
    m_showThumbnails = enabled;
    m_thumbnails.clear();
    for (auto& row : m_rows)
        row.thumbnails = enabled;
    RecomputeAllRows();
    if (follow)
        ToEnd();
    else
        Restore(position);
    Invalidate(FALSE);
}

std::string CMessageListCtrl::NextThumbnail() const
{
    int first{}, last{};
    VisibleRange(&first, &last);
    for (int i = first; i < last; ++i)
    {
        const auto& r = m_rows[i];
        if (!r.hidden && r.PreviewHeight() && !m_thumbnails.count(r.filePath))
            return r.mediaId;
    }
    return {};
}

void CMessageListCtrl::Thumbnail(const std::string& path, MediaQueue::PreviewPtr data)
{
    if (m_thumbnails.size() >= 48)
    {
        int first{}, last{};
        VisibleRange(&first, &last);
        std::erase_if(m_thumbnails, [&](const auto& entry) {
            for (int i = first; i < last; ++i)
                if (!m_rows[i].hidden && m_rows[i].filePath == entry.first)
                    return false;
            return true;
        });
    }
    m_thumbnails[path] = std::move(data);
    Invalidate(FALSE);
}

namespace
{
void FitImage(CDC* dc, CRect area, const MediaQueue::PreviewData& image, bool cover)
{
    if (area.IsRectEmpty() || !image.width || !image.height || image.pixels.empty())
        return;
    const double sx = double(area.Width()) / image.width, sy = double(area.Height()) / image.height;
    const double scale = cover ? (std::max)(sx, sy) : (std::min)(sx, sy);
    const int w = (std::max)(1, int(image.width * scale)), h = (std::max)(1, int(image.height * scale));
    const auto center = area.CenterPoint();
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = image.width;
    bi.bmiHeader.biHeight = -int(image.height);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    int saved = dc->SaveDC();
    dc->IntersectClipRect(area);
    dc->SetStretchBltMode(HALFTONE);
    ::SetBrushOrgEx(dc->GetSafeHdc(), 0, 0, nullptr);
    ::StretchDIBits(
        dc->GetSafeHdc(), center.x - w / 2, center.y - h / 2, w, h, 0, 0, image.width, image.height,
        image.pixels.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
    if (cover)
    {
        CDC tint;
        CBitmap pixel;
        if (tint.CreateCompatibleDC(dc) && pixel.CreateCompatibleBitmap(dc, 1, 1))
        {
            auto old = tint.SelectObject(&pixel);
            tint.FillSolidRect(0, 0, 1, 1, Theme::Surface);
            ::AlphaBlend(
                dc->GetSafeHdc(), area.left, area.top, area.Width(), area.Height(), tint.GetSafeHdc(), 0, 0, 1, 1,
                BLENDFUNCTION{AC_SRC_OVER, 0, 160, 0});
            tint.SelectObject(old);
        }
    }
    dc->RestoreDC(saved);
}
}

void CMessageListCtrl::DrawContent(CDC* pDC) const
{
    CRect client;
    GetClientRect(&client);
    pDC->FillSolidRect(&client, Theme::Surface);
    if (m_background)
        FitImage(pDC, client, *m_background, true);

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
        if (m_rows[i].hidden)
            continue;
        const int rowTop = m_prefix[static_cast<size_t>(i)] - m_scrollPos;
        DrawRow(pDC, static_cast<size_t>(i), rowTop, client.Width());
    }
}

void CMessageListCtrl::DrawEmptyHint(CDC* pDC) const
{
    CRect client;
    GetClientRect(&client);
    if (m_emptyHint.empty())
    {
        // 未选择会话时只绘制低对比度的聊天气泡。状态提示和错误消息始终优先。
        Gdiplus::Graphics graphics(pDC->GetSafeHdc());
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        const CPoint center = client.CenterPoint();
        graphics.TranslateTransform(static_cast<float>(center.x), static_cast<float>(center.y));
        Gdiplus::GraphicsPath bubble;
        bubble.AddBezier(-42, -4, -42, -24, -24, -38, 0, -38);
        bubble.AddBezier(0, -38, 24, -38, 42, -24, 42, -4);
        bubble.AddBezier(42, -4, 42, 16, 24, 30, 0, 30);
        bubble.AddBezier(0, 30, -2, 30, -6, 30, -10, 29);
        bubble.AddBezier(-10, 29, -16, 34, -23, 37, -32, 38);
        bubble.AddBezier(-32, 38, -27, 31, -25, 25, -26, 22);
        bubble.AddBezier(-26, 22, -36, 16, -42, 7, -42, -4);
        bubble.CloseFigure();
        for (int x : {-16, 0, 16})
            bubble.AddEllipse(x - 4, -8, 8, 8);
        Gdiplus::Color color;
        color.SetFromCOLORREF(Theme::Border);
        Gdiplus::SolidBrush fill(color);
        graphics.FillPath(&fill, &bubble);
        return;
    }
    pDC->SetBkMode(TRANSPARENT);
    pDC->SetTextColor(Theme::Secondary);
    CFont* pBaseFont = Theme::GetBodyFont();
    CFont* pOldFont = (pBaseFont != nullptr) ? pDC->SelectObject(pBaseFont) : nullptr;
    pDC->DrawText(
        m_emptyHint.c_str(), -1, &client, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    if (pOldFont != nullptr)
        pDC->SelectObject(pOldFont);
}

CRect CMessageListCtrl::AvatarRect(const RowLayout& row, int top, int width) const
{
    const int x = row.isSelf ? width - kRowSideMargin - kAvatarSize : kRowSideMargin;
    return CRect(CPoint(x, top + row.headerY), CSize(kAvatarSize, kAvatarSize));
}

void CMessageListCtrl::DrawHeader(CDC* dc, const RowLayout& row, int top, int width) const
{
    const auto hdc = dc->GetSafeHdc();
    CRect avatar = AvatarRect(row, top, width);
    if (const auto image = FindAvatar(row.senderId))
        Theme::Avatar(hdc, avatar, *image);
    else
    {
        Theme::Round(hdc, avatar, kAvatarSize / 2, Theme::AvatarColor(row.senderId));
        CFont* previous = m_messageFont.GetSafeHandle() ? dc->SelectObject(&m_messageFont) : nullptr;
        dc->SetTextColor(RGB(255, 255, 255));
        dc->DrawText(row.initial.c_str(), -1, &avatar, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if (previous)
            dc->SelectObject(previous);
    }

    CRect header(kRowSideMargin, avatar.top, width - kRowSideMargin, avatar.top + kHeaderHeight);
    const UINT flags = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS;
    if (CanFold(row))
    {
        CRect region = GroupRect(row, top, width);
        const auto caption = std::wstring(row.folded ? L"展开 " : L"收起 ") + std::to_wstring(row.groupSize) + L" 条";
        dc->SetTextColor(Theme::Accent);
        dc->DrawText(caption.c_str(), -1, region, flags | DT_CENTER);
        if (row.isSelf)
            header.left = region.right;
        else
            header.right = region.left;
    }

    // 时间分段首条已在中间显示日期与时间，段内仅保留短时间。
    std::wstring detail;
    if (!row.showTime && row.timeText.size() >= 5)
        detail = row.timeText.substr(row.timeText.size() - 5);
    if (row.edited)
        detail += detail.empty() ? L"已编辑" : L" · 已编辑";
    dc->SetTextColor(Theme::Secondary);
    if (row.isSelf)
    {
        header.right = avatar.left - kAvatarGap;
        if (!detail.empty() && !header.IsRectEmpty())
            dc->DrawText(detail.c_str(), -1, &header, flags | DT_RIGHT);
        return;
    }

    header.left = avatar.right + kAvatarGap;
    const int badgeWidth = row.mentioned ? dc->GetTextExtent(L"@ 你", 3).cx + 12 : 0;
    const int suffix = detail.empty() ? 0 : dc->GetTextExtent(detail.c_str(), static_cast<int>(detail.size())).cx + 10;
    CRect name = header;
    name.right =
        (std::min)(name.right - badgeWidth - (badgeWidth ? 6 : 0) - suffix,
                   name.left + dc->GetTextExtent(row.nickname.c_str(), static_cast<int>(row.nickname.size())).cx + 1);
    name.right = (std::max)(name.left + 20, name.right);
    dc->DrawText(row.nickname.c_str(), -1, &name, flags);
    header.left = name.right + 7;
    if (row.mentioned)
    {
        CRect badge(header.left, header.top, header.left + badgeWidth, header.bottom);
        Theme::Round(hdc, badge, 6, Theme::Dark ? RGB(109, 66, 16) : RGB(255, 231, 185));
        dc->SetTextColor(Theme::Dark ? RGB(255, 231, 185) : RGB(130, 62, 0));
        dc->DrawText(L"@ 你", -1, &badge, flags | DT_CENTER);
        header.left = badge.right + 7;
    }
    if (!detail.empty() && !header.IsRectEmpty())
    {
        dc->SetTextColor(Theme::Secondary);
        dc->DrawText(detail.c_str(), -1, &header, flags);
    }
}

void CMessageListCtrl::DrawRow(CDC* pDC, size_t index, int rowTop, int clientWidth) const
{
    const RowLayout& row = m_rows[index];
    const auto hdc = pDC->GetSafeHdc();
    const int saved = pDC->SaveDC();
    const auto highlight = [&](CRect box) {
        if (row.id != m_highlightId || m_highlightId.empty())
            return;
        box.InflateRect(3, 3);
        CPen outline(PS_SOLID, (std::max)(2, Theme::ChatPx(2)), Theme::Accent);
        const auto oldPen = ::SelectObject(hdc, outline.GetSafeHandle());
        const auto oldBrush = ::SelectObject(hdc, ::GetStockObject(NULL_BRUSH));
        pDC->RoundRect(box, CPoint(kBubbleRadius * 2, kBubbleRadius * 2));
        ::SelectObject(hdc, oldBrush);
        ::SelectObject(hdc, oldPen);
    };
    pDC->SetBkMode(TRANSPARENT);
    pDC->SetTextColor(Theme::Secondary);
    if (m_captionFont.GetSafeHandle())
        pDC->SelectObject(&m_captionFont);
    if (row.showTime)
    {
        const int half = pDC->GetTextExtent(row.timeText.c_str(), static_cast<int>(row.timeText.size())).cx / 2 + 10;
        const int center = rowTop + kTimeBand / 2;
        CRect stamp(clientWidth / 2 - half, center - 11, clientWidth / 2 + half, center + 11);
        Theme::Round(hdc, stamp, 11, Theme::Dark ? Theme::Caption : Theme::Border);
        pDC->DrawText(row.timeText.c_str(), -1, stamp, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    }
    const int bubbleTop = rowTop + row.bubbleY;
    if (row.isSystem)
    {
        CRect rc(kRowSideMargin, bubbleTop, clientWidth - kRowSideMargin, bubbleTop + kSystemRowHeight);
        pDC->DrawText(
            row.text.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        highlight(rc);
        pDC->RestoreDC(saved);
        return;
    }

    if (!row.grouped)
        DrawHeader(pDC, row, rowTop, clientWidth);
    const COLORREF background = row.isSelf ? Theme::Self : Theme::Bubble;
    const COLORREF foreground = row.isSelf ? Theme::SelfInk : Theme::Ink;
    CRect bubbleRect(row.bubbleX, bubbleTop, row.bubbleX + row.bubbleW, bubbleTop + row.bubbleH);
    if (!Theme::Dark && !row.isSelf)
    {
        CRect inner(bubbleRect);
        inner.DeflateRect(1, 1);
        Theme::Round(hdc, bubbleRect, kBubbleRadius, Theme::Border);
        Theme::Round(hdc, inner, kBubbleRadius - 1, background);
    }
    else
        Theme::Round(hdc, bubbleRect, kBubbleRadius, background);
    CRect textRect(
        bubbleRect.left + kBubblePadX, bubbleRect.top + kBubblePadY, bubbleRect.right - kBubblePadX,
        bubbleRect.bottom - kBubblePadY - row.ActionHeight() - row.PreviewHeight());
    const auto [first, count] = Selection(index);
    if (row.text.empty() || !row.emoji || !Emoji::Draw(*row.emoji, hdc, textRect, background, foreground, first, count))
    {
        if (m_messageFont.GetSafeHandle())
            pDC->SelectObject(&m_messageFont);
        pDC->SetTextColor(foreground);
        pDC->DrawText(
            row.text.empty() ? kAttachmentPlaceholder : row.text.c_str(), -1, &textRect, DT_WORDBREAK | DT_NOPREFIX);
        if (m_captionFont.GetSafeHandle())
            pDC->SelectObject(&m_captionFont);
    }

    if (row.PreviewHeight())
    {
        CRect box(textRect.left, textRect.bottom + 6, textRect.right, textRect.bottom + row.PreviewHeight());
        Theme::Round(hdc, box, 6, Theme::Surface);
        const auto it = m_thumbnails.find(row.filePath);
        const bool ready = it != m_thumbnails.end() && it->second && !it->second->pixels.empty();
        if (ready)
        {
            CRgn corners;
            const int clip = pDC->SaveDC();
            if (corners.CreateRoundRectRgn(box.left, box.top, box.right + 1, box.bottom + 1, 12, 12))
                pDC->SelectClipRgn(&corners, RGN_AND);
            FitImage(pDC, box, *it->second, false);
            pDC->RestoreDC(clip);
        }
        if (!ready || row.media == Message::Media::Video)
        {
            pDC->SetTextColor(ready ? RGB(255, 255, 255) : Theme::Secondary);
            auto label = ready ? L"▶ 播放" : it == m_thumbnails.end() ? L"点击预览" : L"无缩略图，点击打开";
            if (ready)
            {
                box.DeflateRect((std::max)(0, (box.Width() - 76) / 2), 56);
                Theme::Round(hdc, box, 16, RGB(30, 30, 30));
            }
            pDC->DrawText(label, -1, box, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
        }
    }
    if (row.ActionHeight())
    {
        CRect action(textRect.left, textRect.bottom + row.PreviewHeight() + 4, textRect.right, bubbleRect.bottom - 3);
        const int mid = bubbleRect.CenterPoint().x;
        pDC->SetTextColor(row.isSelf && Theme::Dark ? Theme::SelfInk : Theme::Accent);
        if (!row.fileAction.empty())
        {
            CRect file(action);
            if (!row.linkAction.empty())
                file.right = mid;
            pDC->DrawText(row.fileAction.c_str(), -1, file, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
        if (!row.linkAction.empty())
        {
            if (!row.fileAction.empty())
                action.left = mid;
            pDC->DrawText(row.linkAction.c_str(), -1, action, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
    }
    highlight(bubbleRect);
    pDC->RestoreDC(saved);
}

void CMessageListCtrl::RefreshTheme(bool fontChanged)
{
    m_captionFont.DeleteObject();
    m_messageFont.DeleteObject();
    if (fontChanged)
    {
        const auto position = Remember();
        const bool follow = AtEnd();
        RecomputeAllRows();
        if (follow)
            ToEnd();
        else
            Restore(position);
    }
    Invalidate(FALSE);
}

void CMessageListCtrl::EnsureDrawResources() const
{
    if (m_captionFont.GetSafeHandle() && m_messageFont.GetSafeHandle())
        return;
    LOGFONT lf{};
    if (auto base = Theme::GetBodyFont(); base && base->GetLogFont(&lf))
    {
        if (!m_captionFont.GetSafeHandle())
        {
            lf.lfHeight = -Theme::ChatPx(12);
            m_captionFont.CreateFontIndirect(&lf);
        }
        if (!m_messageFont.GetSafeHandle())
        {
            lf.lfHeight = -Theme::ChatPx(Emoji::MESSAGE_FONT_SIZE);
            m_messageFont.CreateFontIndirect(&lf);
        }
    }
}

void CMessageListCtrl::MeasureText(const std::wstring& text, int wrapWidth, int* outWidth, int* outHeight)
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

    EnsureDrawResources();
    CFont* pFont = m_messageFont.GetSafeHandle() ? &m_messageFont : Theme::GetBodyFont();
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

void CMessageListCtrl::Avatar(const std::string& id, MediaQueue::Pixels pixels)
{
    if (pixels.size() != 4 * 34 * 34)
        return;
    if (m_images.size() >= 768 && !m_images.contains(id))
        m_images.erase(m_images.begin());
    m_images[id] = std::move(pixels);
    Invalidate(FALSE);
}

const MediaQueue::Pixels* CMessageListCtrl::FindAvatar(const std::string& id) const
{
    const auto image = m_images.find(id);
    return image == m_images.end() ? nullptr : &image->second;
}

CRect CMessageListCtrl::GroupRect(const RowLayout& row, int top, int width) const
{
    const int x = row.isSelf ? kRowSideMargin : width - kRowSideMargin - 80;
    return CRect(CPoint(x, top + row.headerY), CSize(80, kHeaderHeight));
}

std::string CMessageListCtrl::Hit(CPoint screen, Part* part, std::string* avatarUserId) const
{
    if (part)
        *part = Part::None;
    if (avatarUserId)
        avatarUserId->clear();
    ScreenToClient(&screen);
    CRect bounds;
    GetClientRect(&bounds);
    if (!bounds.PtInRect(screen) || m_rows.empty())
        return {};
    int y = screen.y + m_scrollPos;
    if (y < 0 || y >= TotalHeight())
        return {};
    const auto i = std::upper_bound(m_prefix.begin(), m_prefix.end(), y) - m_prefix.begin() - 1;
    const auto& row = m_rows[i];
    const int top = m_prefix[i] - m_scrollPos;
    if (screen.y < top + row.headerY)
        return {};
    const int bottom = top + row.bubbleY + row.bubbleH;
    Part result = Part::Body;
    if (CanFold(row) && GroupRect(row, top, bounds.Width()).PtInRect(screen))
        result = Part::Group;
    else if (!row.grouped && !row.isSystem && AvatarRect(row, top, bounds.Width()).PtInRect(screen))
    {
        result = Part::Avatar;
        if (avatarUserId)
            *avatarUserId = row.senderId;
    }
    else if (
        row.PreviewHeight() && screen.x >= row.bubbleX && screen.x < row.bubbleX + row.bubbleW &&
        screen.y >= bottom - kBubblePadY - row.ActionHeight() - row.PreviewHeight() &&
        screen.y < bottom - row.ActionHeight() - 4)
        result = Part::Attachment;
    else if (
        row.ActionHeight() && screen.x >= row.bubbleX && screen.x < row.bubbleX + row.bubbleW &&
        screen.y >= bottom - row.ActionHeight() - 4 && screen.y < bottom)
        result = !row.fileAction.empty() && (row.linkAction.empty() || screen.x < row.bubbleX + row.bubbleW / 2)
                     ? Part::Attachment
                     : Part::Links;
    if (part)
        *part = result;
    return row.id;
}

void CMessageListCtrl::ClearSelection()
{
    m_anchor = m_caret = {};
    m_pressedId.clear();
    m_dragging = false;
    if (GetSafeHwnd() && GetCapture() == this)
        ::ReleaseCapture();
}

std::pair<UINT32, UINT32> CMessageListCtrl::Selection(size_t index) const
{
    auto [a, b] = std::minmax(m_anchor, m_caret);
    if (a == b || index < a.first || index > b.first || m_rows[index].hidden || m_rows[index].isSystem)
        return {};
    UINT32 first = index == a.first ? a.second : 0;
    UINT32 end = index == b.first ? b.second : static_cast<UINT32>(m_rows[index].text.size());
    return {first, end - first};
}

std::wstring CMessageListCtrl::SelectedText() const
{
    std::wstring out;
    if (m_anchor == m_caret)
        return out;
    for (size_t i = 0; i < m_rows.size(); ++i)
    {
        auto [first, n] = Selection(i);
        if (!n)
            continue;
        if (!out.empty())
            out += L"\r\n";
        for (auto ch : std::wstring_view(m_rows[i].text).substr(first, n))
        {
            if (ch == L'\n' && !out.empty() && out.back() != L'\r')
                out += L'\r';
            out += ch;
        }
    }
    return out;
}

bool CMessageListCtrl::TextCursor(CPoint pt, Cursor& cursor, bool start) const
{
    if (!TotalHeight())
        return false;
    const int y = ClampInt(pt.y + m_scrollPos, 0, TotalHeight() - 1);
    const size_t i = std::upper_bound(m_prefix.begin(), m_prefix.end(), y) - m_prefix.begin() - 1;
    const auto& r = m_rows[i];
    int x = pt.x - r.bubbleX - kBubblePadX;
    int dy = pt.y + m_scrollPos - m_prefix[i] - r.bubbleY - kBubblePadY;
    const int h = r.bubbleH - 2 * kBubblePadY - r.ActionHeight() - r.PreviewHeight();
    if (start && (r.text.empty() || !r.emoji || x < 0 || x >= r.bubbleW - 2 * kBubblePadX || dy < 0 || dy >= h))
        return false;
    const UINT32 end = static_cast<UINT32>(r.text.size());
    cursor = {i, !r.emoji || dy < 0 ? 0u : dy >= h ? end : (std::min)(end, Emoji::Caret(*r.emoji, x, dy))};
    return true;
}

void CMessageListCtrl::OnLButtonDown(UINT flags, CPoint pt)
{
    SetFocus();
    ClearSelection();
    if (TextCursor(pt, m_anchor, true))
    {
        m_caret = m_anchor;
        m_dragging = true;
        SetCapture();
    }
    else
    {
        CPoint screen(pt);
        ClientToScreen(&screen);
        m_pressedId = Hit(screen, &m_pressedPart);
        if (!m_pressedId.empty())
            SetCapture();
    }
    Invalidate(FALSE);
    CWnd::OnLButtonDown(flags, pt);
}

void CMessageListCtrl::OnMouseMove(UINT flags, CPoint pt)
{
    if (m_dragging)
    {
        CRect rc;
        GetClientRect(rc);
        if (pt.y < 0 || pt.y >= rc.bottom)
            ScrollByPixels(pt.y < 0 ? -24 : 24);
        if (TextCursor(pt, m_caret, false))
            Invalidate(FALSE);
    }
    CWnd::OnMouseMove(flags, pt);
}

void CMessageListCtrl::OnCaptureChanged(CWnd* window)
{
    m_dragging = false;
    m_pressedId.clear();
    CWnd::OnCaptureChanged(window);
}

void CMessageListCtrl::OnLButtonUp(UINT flags, CPoint point)
{
    CWnd::OnLButtonUp(flags, point);
    if (m_dragging)
    {
        OnMouseMove(flags, point);
        m_dragging = false;
        if (GetCapture() == this)
            ::ReleaseCapture();
        return;
    }
    ClientToScreen(&point);
    Part part;
    std::string avatarUserId;
    const auto id = Hit(point, &part, &avatarUserId);
    // 表情弹窗可能在按下时关闭，不能把随后的单独抬起当成一次点击。
    const bool matched = !id.empty() && id == m_pressedId && part == m_pressedPart && GetCapture() == this;
    m_pressedId.clear();
    if (GetCapture() == this)
        ::ReleaseCapture();
    if (!matched)
        return;
    if (part == Part::Group)
        ToggleMessages(id);
    else if (m_activateAvatar && !avatarUserId.empty())
        m_activateAvatar(avatarUserId);
    else if (m_activate && (part == Part::Attachment || part == Part::Links))
    {
        if (part == Part::Attachment)
        {
            const auto row = std::find_if(m_rows.begin(), m_rows.end(), [&](const auto& r) { return r.id == id; });
            if (row != m_rows.end())
            {
                const auto mediaId = row->mediaId;
                m_activate(mediaId, false);
            }
        }
        else
            m_activate(id, true);
    }
}

BOOL CMessageListCtrl::OnSetCursor(CWnd* window, UINT hit, UINT message)
{
    if (hit == HTCLIENT)
    {
        CPoint point;
        ::GetCursorPos(&point);
        Part part;
        Hit(point, &part);
        ScreenToClient(&point);
        Cursor cursor;
        if (m_dragging || TextCursor(point, cursor, true))
        {
            ::SetCursor(::LoadCursor(nullptr, IDC_IBEAM));
            return TRUE;
        }
        if (part == Part::Group || part == Part::Links || part == Part::Attachment ||
            (part == Part::Avatar && m_activateAvatar))
        {
            ::SetCursor(::LoadCursor(nullptr, IDC_HAND));
            return TRUE;
        }
    }
    return CWnd::OnSetCursor(window, hit, message);
}

CMessageListCtrl::ReadingPosition CMessageListCtrl::Remember() const
{
    ReadingPosition position;
    position.folded = m_folded;
    if (!m_rows.empty())
        position.tail = m_rows.back().id;
    int first = 0, last = 0;
    VisibleRange(&first, &last);
    if (first < last && !AtEnd())
    {
        position.id = m_rows[first].id;
        position.inset = m_scrollPos - m_prefix[first] - m_rows[first].bubbleY;
        position.offset = m_scrollPos;
        position.timestampMs = m_rows[first].timestampMs;
        // 原锚点被撤回时，仍让原视口中的存活消息留在相同的纵向位置。
        for (int i = first + 1; i < last; ++i)
            if (!m_rows[i].hidden)
                position.neighbors.emplace(m_rows[i].id, m_scrollPos - m_prefix[i] - m_rows[i].bubbleY);
    }
    return position;
}

void CMessageListCtrl::Restore(const ReadingPosition& position)
{
    if (m_messageFolding)
        m_folded = position.folded;
    RevealNewTail(position.tail);
    RebuildPrefixSums();
    m_scrollPos = MaxScroll();
    if (!position.id.empty())
    {
        m_scrollPos = ClampInt(position.offset, 0, MaxScroll());
        size_t neighbor = m_rows.size(), next = m_rows.size(), previous = m_rows.size();
        int neighborInset = 0;
        bool found = false;
        for (size_t i = 0; i < m_rows.size(); ++i)
        {
            const auto& row = m_rows[i];
            if (row.hidden)
                continue;
            if (row.id == position.id)
            {
                m_scrollPos = ClampInt(m_prefix[i] + row.bubbleY + position.inset, 0, MaxScroll());
                found = true;
                break;
            }
            const auto saved = position.neighbors.find(row.id);
            if (saved != position.neighbors.end() && (neighbor == m_rows.size() || saved->second > neighborInset))
            {
                neighbor = i;
                neighborInset = saved->second;
            }
            if (position.timestampMs > 0)
            {
                if (row.timestampMs >= position.timestampMs && next == m_rows.size())
                    next = i;
                else if (row.timestampMs < position.timestampMs)
                    previous = i;
            }
        }
        if (!found)
        {
            if (neighbor != m_rows.size())
                m_scrollPos = ClampInt(m_prefix[neighbor] + m_rows[neighbor].bubbleY + neighborInset, 0, MaxScroll());
            else
            {
                // 整屏都已移除时回到原时间附近，不因锚点消失直接跳到最新消息。
                const auto nearby = next != m_rows.size() ? next : previous;
                if (nearby != m_rows.size())
                    m_scrollPos = ClampInt(m_prefix[nearby], 0, MaxScroll());
            }
        }
    }
    UpdateScrollbar();
    Invalidate(FALSE);
}

bool CMessageListCtrl::FocusMessage(const std::string& id)
{
    if (id.empty())
    {
        m_highlightId.clear();
        Invalidate(FALSE);
        return true;
    }
    const auto found = std::find_if(m_rows.begin(), m_rows.end(), [&](const RowLayout& row) { return row.id == id; });
    if (found == m_rows.end())
        return false;
    const size_t index = static_cast<size_t>(found - m_rows.begin());
    size_t head = index;
    while (head && Grouped(m_rows[head], &m_rows[head - 1]))
        --head;
    m_folded.erase(m_rows[head].id);
    ClearSelection();
    RebuildPrefixSums();
    CRect client;
    GetClientRect(&client);
    m_scrollPos = ClampInt(m_prefix[index] + m_rows[index].bubbleY - client.Height() / 3, 0, MaxScroll());
    m_highlightId = id;
    UpdateScrollbar();
    Invalidate(FALSE);
    return true;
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
        inset = m_scrollPos - m_prefix[first] - m_rows[first].bubbleY;
    }
    const auto previousTail = m_rows.empty() ? std::string() : m_rows.back().id;
    std::unordered_map<std::string, const Message*> index;
    index.reserve(messages.size());
    std::unordered_map<std::string, size_t> oldRows;
    oldRows.reserve(m_rows.size());
    for (size_t i = 0; i < m_rows.size(); ++i)
        oldRows.emplace(m_rows[i].id, i);
    for (const auto& m : messages)
    {
        index[m.messageId] = &m;
        RememberName(m.sender.username, m.sender.displayName);
        for (const auto& [name, display] : m.mentionNames)
            RememberName(name, display);
    }
    const bool selecting = m_dragging || m_anchor != m_caret;
    auto snapshot = [&](Cursor c) {
        return selecting ? std::make_pair(m_rows[c.first].id, m_rows[c.first].text)
                         : std::pair<std::string, std::wstring>{};
    };
    const auto startText = snapshot(m_anchor), endText = snapshot(m_caret);
    std::vector<RowLayout> rows;
    rows.reserve(messages.size());
    for (const auto& m : messages)
    {
        if (m_cleared.contains(m.messageId))
            continue;
        const auto old = oldRows.find(m.messageId);
        const bool reuse = old != oldRows.end() && CanReuse(m_rows[old->second], m);
        auto row = reuse ? std::move(m_rows[old->second]) : BuildRowLayout(m);
        if (reuse)
            oldRows.erase(old);
        if (!m.quoteId.empty() && !m.removed && !m.encrypted)
        {
            auto found = index.find(m.quoteId);
            const Message* source = found == index.end() ? nullptr : found->second;
            if (source && (source->removed || source->encrypted || source->roomId != m.roomId || source == &m))
                source = nullptr;
            if (row.quotedText.empty())
            {
                std::wstring excerpt = L"引用消息";
                if (source)
                {
                    excerpt = Utf8ToWide(
                        source->sender.displayName + " · " + Message::DisplayMentions(source->DisplayBody(), m_names));
                    if (excerpt.size() > 160)
                        excerpt = excerpt.substr(0, 160) + L"…";
                }
                row.PrependQuote(L"▎ " + excerpt + L"\r\n");
            }
            if (source && row.filePath.empty() && source->MediaType() == Message::Media::Image &&
                !source->UploadPath(m_server).empty())
            {
                row.mediaId = source->messageId;
                row.filePath = source->filePath;
                row.media = Message::Media::Image;
                row.fileAction = L"预览引用图片";
            }
        }
        if (!m.threadId.empty())
        {
            auto parent = index.find(m.threadId);
            std::wstring quote = L"↳ 回复线程";
            if (parent != index.end())
            {
                const Message& p = *parent->second;
                auto excerpt = Utf8ToWide(p.text.empty() && p.caption.empty() ? p.attachment : p.Content());
                Emoji::Expand(excerpt);
                std::replace(excerpt.begin(), excerpt.end(), L'\n', L' ');
                std::replace(excerpt.begin(), excerpt.end(), L'\r', L' ');
                if (excerpt.size() > 72)
                    excerpt = excerpt.substr(0, 72) + L"…";
                quote = L"↳ " + Utf8ToWide(p.sender.displayName) + L"  " + excerpt;
            }
            row.PrependQuote(quote + L"\r\n");
        }
        if (!reuse)
            ComputeRowGeometry(row, m_lastClientWidth > 0 ? m_lastClientWidth : kDefaultClientWidth);
        rows.emplace_back(std::move(row));
    }
    // 实时追加及前插不应破坏选区。内容或顺序变化时放弃失效的 UTF-16 偏移。
    if (selecting)
    {
        auto remap = [&](Cursor& c, const auto& original) {
            auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& r) {
                return r.id == original.first && original.second == r.text;
            });
            if (it == rows.end())
                return false;
            c.first = it - rows.begin();
            return true;
        };
        if (!remap(m_anchor, startText) || !remap(m_caret, endText))
            ClearSelection();
    }
    m_rows.swap(rows);
    RevealNewTail(previousTail);
    RebuildPrefixSums();
    if (follow)
        m_scrollPos = MaxScroll();
    else
    {
        for (size_t i = 0; i < m_rows.size(); ++i)
            if (!anchor.empty() && m_rows[i].id == anchor)
            {
                m_scrollPos = m_prefix[i] + m_rows[i].bubbleY + inset;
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
    if (date == m_displayDate)
        return;
    m_displayDate = date;
    for (auto& row : m_rows)
        row.timeText = FormatMessageTime(row.timestampMs, row.localDate);
    if (!m_rows.empty())
        Invalidate(FALSE);
}
