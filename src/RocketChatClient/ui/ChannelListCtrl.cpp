// ChannelListCtrl 实现：频道列表控件（里程碑 C2）。
//
// 设计说明（与头文件类注释一致）：
// - 分组渲染：公开频道 → 私有分组 → 私聊（空组不生成标题行），组内保持
//   API 返回顺序（C1 已按 DisplayName 升序）；分组标题行不可选中（选中
//   回弹逻辑由父窗口 CMainDlg::OnChannelListChanged 处理）；
// - 未读角标：NM_CUSTOMDRAW 整行自绘（CDRF_SKIPDEFAULT），红色胶囊 + 白色
//   粗体数字（>=100 显示 "99+"）；选中行角标保持红底白字（蓝底上仍清晰）；
// - 列表视图通知发往父窗口：本控件不注册消息映射，由父窗口（CMainDlg）
//   经 ON_NOTIFY 接收 LVN_ITEMCHANGED / NM_CUSTOMDRAW 后调用本控件公有
//   方法（GetChannelAtRow / IsHeaderRow / CustomDrawRow）；
// - 自绘资源（字体/画刷/笔）惰性创建、析构释放；绘制只读系统颜色与
//   GetFont()，不修改全局状态。

#include "pch.h"
#include "ChannelListCtrl.h"

#include "TextConv.h"

#include <algorithm>

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{

/// \brief 分组标题（按房间类型；与 docs/01 §1.1 的端点语义对应：
///        channels.list→公开频道 / groups.list→私有分组 / im.list→私聊）。
const wchar_t* HeaderTitleFor(char type)
{
    switch (type)
    {
    case Channel::TYPE_PRIVATE:
        return L"私有分组";
    case Channel::TYPE_DIRECT:
        return L"私聊";
    default:
        return L"公开频道";
    }
}

// ---- 自绘配色 ----
const COLORREF kBadgeBack = RGB(224, 49, 49);     ///< 未读角标：红底
const COLORREF kBadgeText = RGB(255, 255, 255);   ///< 未读角标：白字
const COLORREF kHeaderBack = RGB(240, 240, 240);  ///< 分组标题行：浅灰底
const COLORREF kHeaderText = RGB(96, 96, 96);     ///< 分组标题行：灰字
const COLORREF kHeaderLine = RGB(215, 215, 215);  ///< 分组标题行底部分隔线

/// \brief 未读角标区域预留宽度（名称区右边界让位；角标实际宽度 <= 此值）。
const int kBadgeReserveWidth = 56;

} // namespace

CChannelListCtrl::CChannelListCtrl() = default;

CChannelListCtrl::~CChannelListCtrl()
{
    m_headerFont.DeleteObject();
    m_badgeFont.DeleteObject();
    m_badgeBrush.DeleteObject();
    m_badgePen.DeleteObject();
    m_headerPen.DeleteObject();
}

void CChannelListCtrl::PreSubclassWindow()
{
    CListCtrl::PreSubclassWindow();

    // 整行选中（点击行内任意列均选中该行）+ 双缓冲（滚动/重绘不闪）
    SetExtendedStyle(GetExtendedStyle() | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

    // 单列整行自绘，右侧为未读数留白。
    InsertColumn(0, L"会话", LVCFMT_LEFT, 220);
}

void CChannelListCtrl::SetChannels(const std::vector<Channel>& channels)
{
    DeleteAllItems();
    m_channels = channels;
    m_rows.clear();

    // 分组：公开 → 私有 → 私聊；组内保持输入顺序（API 已按 DisplayName 排序）
    const char types[] = { Channel::TYPE_PUBLIC, Channel::TYPE_PRIVATE, Channel::TYPE_DIRECT };
    for (const char type : types)
    {
        std::vector<size_t> group;
        for (size_t i = 0; i < m_channels.size(); ++i)
        {
            if (m_channels[i].type == type)
            {
                group.push_back(i);
            }
        }
        if (group.empty())
        {
            continue;    // 空组不生成标题行
        }
        m_rows.push_back(RowInfo{ true, HeaderTitleFor(type), -1 });
        for (const size_t i : group)
        {
            m_rows.push_back(RowInfo{ false, std::wstring(), static_cast<int>(i) });
        }
    }

    // 一次性插入（文本为默认绘制兜底；自绘模式下由 DrawRow 全权重绘）
    for (size_t r = 0; r < m_rows.size(); ++r)
    {
        const RowInfo& row = m_rows[r];
        const std::wstring text = row.isHeader
            ? row.title
            : FormatName(m_channels[static_cast<size_t>(row.channelIndex)]);
        InsertItem(static_cast<int>(r), text.c_str());
    }
}

bool CChannelListCtrl::IsHeaderRow(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_rows.size()))
    {
        return false;
    }
    return m_rows[static_cast<size_t>(row)].isHeader;
}

int CChannelListCtrl::FirstChannelRow() const
{
    for (size_t r = 0; r < m_rows.size(); ++r)
    {
        if (!m_rows[r].isHeader)
        {
            return static_cast<int>(r);
        }
    }
    return -1;
}

bool CChannelListCtrl::GetChannelAtRow(int row, Channel* outChannel) const
{
    if (outChannel == nullptr || row < 0 || row >= static_cast<int>(m_rows.size()))
    {
        return false;
    }
    const RowInfo& info = m_rows[static_cast<size_t>(row)];
    if (info.isHeader || info.channelIndex < 0 ||
        info.channelIndex >= static_cast<int>(m_channels.size()))
    {
        return false;
    }
    *outChannel = m_channels[static_cast<size_t>(info.channelIndex)];
    return true;
}

std::wstring CChannelListCtrl::FormatName(const Channel& channel)
{
    const std::wstring name = Utf8ToWide(channel.DisplayName());
    if (name.empty())
    {
        return std::wstring();
    }
    // 与 Rocket.Chat 习惯一致：频道/分组用 '#'，私聊用 '@'
    const std::wstring prefix = (channel.type == Channel::TYPE_DIRECT) ? L"@" : L"#";
    return prefix + name;
}

LRESULT CChannelListCtrl::CustomDrawRow(LPNMLVCUSTOMDRAW pCustomDraw)
{
    if (pCustomDraw == nullptr)
    {
        return CDRF_DODEFAULT;
    }

    switch (pCustomDraw->nmcd.dwDrawStage)
    {
    case CDDS_PREPAINT:
        // 请求逐项通知，随后在 CDDS_ITEMPREPAINT 整行自绘
        return CDRF_NOTIFYITEMDRAW;

    case CDDS_ITEMPREPAINT:
        {
            const int row = static_cast<int>(pCustomDraw->nmcd.dwItemSpec);
            const bool selected = (GetItemState(row, LVIS_SELECTED) != 0);
            EnsureDrawResources();
            DrawRow(pCustomDraw->nmcd.hdc, row, pCustomDraw->nmcd.rc, selected);
            return CDRF_SKIPDEFAULT;    // 背景/文本/角标全部自绘，跳过默认绘制
        }

    default:
        return CDRF_DODEFAULT;
    }
}

void CChannelListCtrl::DrawRow(HDC hdc, int row, const RECT& rowRect, bool selected)
{
    if (hdc == nullptr || row < 0 || row >= static_cast<int>(m_rows.size()))
    {
        return;
    }
    if (IsRectEmpty(&rowRect))
    {
        return;
    }

    const RowInfo& info = m_rows[static_cast<size_t>(row)];

    // ---- 行背景 ----
    CRect bg(rowRect);
    if (info.isHeader)
    {
        CBrush headerBrush;
        headerBrush.CreateSolidBrush(kHeaderBack);
        FillRect(hdc, &bg, headerBrush);
    }
    else
    {
        // 选中 → 系统高亮色；未选中 → 窗口底色（系统共享画刷，勿删除）
        const HBRUSH backBrush = selected ? ::GetSysColorBrush(COLOR_HIGHLIGHT)
                                          : ::GetSysColorBrush(COLOR_WINDOW);
        FillRect(hdc, &bg, backBrush);
    }

    // ---- 分组标题行：粗体灰字 + 底部分隔线（永不按选中态绘制）----
    if (info.isHeader)
    {
        ::SetBkMode(hdc, TRANSPARENT);
        ::SetTextColor(hdc, kHeaderText);
        HGDIOBJ oldFont = ::SelectObject(hdc, m_headerFont.GetSafeHandle());
        CRect textRect(rowRect);
        textRect.left += 8;
        DrawText(hdc, info.title.c_str(), -1, &textRect,
                 DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        ::SelectObject(hdc, oldFont);

        if (m_headerPen.GetSafeHandle() != nullptr)
        {
            const HGDIOBJ oldPen = ::SelectObject(hdc, m_headerPen.GetSafeHandle());
            ::MoveToEx(hdc, rowRect.left + 4, rowRect.bottom - 1, nullptr);
            ::LineTo(hdc, rowRect.right - 4, rowRect.bottom - 1);
            ::SelectObject(hdc, oldPen);
        }
        return;
    }

    // ---- 频道行 ----
    if (info.channelIndex < 0 || info.channelIndex >= static_cast<int>(m_channels.size()))
    {
        return;
    }
    const Channel& channel = m_channels[static_cast<size_t>(info.channelIndex)];
    const std::wstring name = FormatName(channel);
    const int padLeft = 8;
    const int padRight = 8;

    ::SetBkMode(hdc, TRANSPARENT);
    ::SetTextColor(hdc, selected ? ::GetSysColor(COLOR_HIGHLIGHTTEXT)
                                 : ::GetSysColor(COLOR_WINDOWTEXT));

    // 频道名（超宽省略号；右侧为角标预留区域）
    HGDIOBJ oldFont = nullptr;
    if (CFont* pNameFont = GetFont())
    {
        oldFont = ::SelectObject(hdc, pNameFont->GetSafeHandle());
    }
    CRect nameRect(rowRect);
    nameRect.left += padLeft;
    if (channel.type == Channel::TYPE_DIRECT)
    {
        const COLORREF color = channel.presence == "online" ? RGB(16, 164, 113)
            : channel.presence == "busy" ? RGB(222, 68, 66)
            : channel.presence == "away" ? RGB(233, 164, 50) : RGB(158, 169, 182);
        CBrush dot(color);
        auto brush = ::SelectObject(hdc, dot.GetSafeHandle());
        auto pen = ::SelectObject(hdc, ::GetStockObject(NULL_PEN));
        const int y = (rowRect.top + rowRect.bottom) / 2;
        ::Ellipse(hdc, nameRect.left, y - 4, nameRect.left + 8, y + 4);
        ::SelectObject(hdc, brush);
        ::SelectObject(hdc, pen);
        nameRect.left += 13;
    }
    nameRect.right -= padRight + (channel.unreadCount > 0 ? kBadgeReserveWidth : 0);
    if (!name.empty())
    {
        DrawText(hdc, name.c_str(), -1, &nameRect,
                 DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    }
    if (oldFont != nullptr)
    {
        ::SelectObject(hdc, oldFont);
    }

    // ---- 未读角标（红底白字胶囊，锚定行右侧）----
    if (channel.unreadCount <= 0 || m_badgeFont.GetSafeHandle() == nullptr ||
        m_badgeBrush.GetSafeHandle() == nullptr || m_badgePen.GetSafeHandle() == nullptr)
    {
        return;
    }

    wchar_t countText[8];
    if (channel.unreadCount >= 100)
    {
        wcscpy_s(countText, L"99+");
    }
    else
    {
        swprintf_s(countText, L"%d", channel.unreadCount);
    }

    // 角标高度随行高自适应（行高过小时收缩，避免超出行矩形）
    const int rowHeight = rowRect.bottom - rowRect.top;
    const int badgeHeight = (std::min)(16, (std::max)(12, rowHeight - 3));

    // 数字宽度 → 角标宽度（胶囊形：宽 >= 高）
    oldFont = ::SelectObject(hdc, m_badgeFont.GetSafeHandle());
    SIZE textSize = { 0, 0 };
    ::GetTextExtentPoint32(hdc, countText, static_cast<int>(wcslen(countText)), &textSize);
    ::SelectObject(hdc, oldFont);
    const int badgeWidth = (std::max<int>)(badgeHeight + 6, static_cast<int>(textSize.cx) + 12);

    const int x2 = rowRect.right - padRight;
    const int x1 = x2 - badgeWidth;
    const int yMid = (rowRect.top + rowRect.bottom) / 2;
    const int y1 = yMid - badgeHeight / 2;

    const HGDIOBJ oldBrush = ::SelectObject(hdc, m_badgeBrush.GetSafeHandle());
    const HGDIOBJ oldPen = ::SelectObject(hdc, m_badgePen.GetSafeHandle());
    ::RoundRect(hdc, x1, y1, x2, y1 + badgeHeight, badgeHeight, badgeHeight);
    ::SelectObject(hdc, oldBrush);
    ::SelectObject(hdc, oldPen);

    // 角标数字（白色粗体，水平/垂直居中）
    ::SetTextColor(hdc, kBadgeText);
    oldFont = ::SelectObject(hdc, m_badgeFont.GetSafeHandle());
    CRect badgeRect(x1, y1, x2, y1 + badgeHeight);
    DrawText(hdc, countText, -1, &badgeRect,
             DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    ::SelectObject(hdc, oldFont);
}

void CChannelListCtrl::EnsureDrawResources()
{
    // 标题粗体字体：与控件字体同字号，仅加粗（失败时退回系统默认粗体）
    if (m_headerFont.GetSafeHandle() == nullptr)
    {
        LOGFONT logFont = {};
        if (CFont* pBaseFont = GetFont())
        {
            if (pBaseFont->GetObject(sizeof(logFont), &logFont) != 0)
            {
                logFont.lfWeight = FW_BOLD;
                m_headerFont.CreateFontIndirect(&logFont);
            }
        }
        if (m_headerFont.GetSafeHandle() == nullptr)
        {
            m_headerFont.CreateFont(-12, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                    DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"");
        }
    }

    // 角标数字字体：粗体，约 11px（ em 高度）
    if (m_badgeFont.GetSafeHandle() == nullptr)
    {
        m_badgeFont.CreateFont(-11, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"");
    }

    // 角标画刷/描边（同色）与标题行分隔线笔
    if (m_badgeBrush.GetSafeHandle() == nullptr)
    {
        m_badgeBrush.CreateSolidBrush(kBadgeBack);
    }
    if (m_badgePen.GetSafeHandle() == nullptr)
    {
        m_badgePen.CreatePen(PS_SOLID, 1, kBadgeBack);
    }
    if (m_headerPen.GetSafeHandle() == nullptr)
    {
        m_headerPen.CreatePen(PS_SOLID, 1, kHeaderLine);
    }
}