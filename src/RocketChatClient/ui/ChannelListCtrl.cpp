#include "pch.h"
#include "ChannelListCtrl.h"

#include "TextConv.h"
#include "Theme.h"

#include <algorithm>
#include <ctime>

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

std::wstring ActivityTime(long long seconds)
{
    if (seconds <= 0 || seconds > 32535215999LL)
        return {};
    const auto now = std::time(nullptr);
    std::tm sent{}, today{};
    if (localtime_s(&sent, &seconds) || localtime_s(&today, &now))
        return {};
    const bool sameYear = sent.tm_year == today.tm_year;
    if (sameYear && sent.tm_yday == today.tm_yday)
    {
        wchar_t result[8];
        swprintf_s(result, L"%02d:%02d", sent.tm_hour, sent.tm_min);
        return result;
    }
    if ((sameYear && sent.tm_yday + 1 == today.tm_yday) ||
        (sent.tm_year + 1 == today.tm_year && today.tm_yday == 0 && sent.tm_mon == 11 && sent.tm_mday == 31))
        return L"昨天";
    const auto date = std::to_wstring(sent.tm_mon + 1) + L"/" + std::to_wstring(sent.tm_mday);
    return sameYear ? date : std::to_wstring(sent.tm_year + 1900) + L"/" + date;
}

std::wstring RoomName(const Channel& c)
{
    if (c.type == Channel::TYPE_DIRECT && c.title.empty() && c.name.empty() && !c.peerUsername.empty())
        return Utf8ToWide(c.peerUsername);
    return Utf8ToWide(c.DisplayName());
}

}  // namespace

BEGIN_MESSAGE_MAP(CChannelListCtrl, CListCtrl)
    ON_WM_RBUTTONDOWN()
    ON_WM_RBUTTONUP()
    ON_WM_MOUSEMOVE()
    ON_WM_MOUSELEAVE()
    ON_WM_MOUSEWHEEL()
END_MESSAGE_MAP()

void CChannelListCtrl::OnRButtonUp(UINT, CPoint point)
{
    // 原生列表会先改变选中项，迷你窗随即隐藏整个列表。右键直接按坐标定位菜单。
    ClientToScreen(&point);
    GetParent()->SendMessage(WM_CONTEXTMENU, reinterpret_cast<WPARAM>(m_hWnd), MAKELPARAM(point.x, point.y));
}

void CChannelListCtrl::SetHover(int row)
{
    if (row == m_hover)
        return;
    const int old = m_hover;
    m_hover = row;
    if (old >= 0 && old < GetItemCount())
        RedrawItems(old, old);
    if (row >= 0)
        RedrawItems(row, row);
}

void CChannelListCtrl::OnMouseMove(UINT flags, CPoint point)
{
    CListCtrl::OnMouseMove(flags, point);
    if (m_hover < 0)
    {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, m_hWnd, 0};
        ::TrackMouseEvent(&track);
    }
    SetHover(HitTest(point));
}

void CChannelListCtrl::OnMouseLeave()
{
    SetHover(-1);
    CListCtrl::OnMouseLeave();
}

BOOL CChannelListCtrl::OnMouseWheel(UINT flags, short delta, CPoint point)
{
    const auto handled = CListCtrl::OnMouseWheel(flags, delta, point);
    ScreenToClient(&point);
    SetHover(HitTest(point));
    return handled;
}

void CChannelListCtrl::PreSubclassWindow()
{
    CListCtrl::PreSubclassWindow();

    // 整行选中（点击行内任意列均选中该行）+ 双缓冲（滚动/重绘不闪）
    SetExtendedStyle(GetExtendedStyle() | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

    // 单列整行自绘，右侧为未读数留白。
    InsertColumn(0, L"会话", LVCFMT_LEFT, 220);
}

int CChannelListCtrl::SetChannels(
    std::vector<Channel> channels,
    const std::string& collapsed,
    const std::string& selected,
    bool reveal,
    bool resetTop,
    bool selectFirst,
    bool grouped,
    bool recent)
{
    // 未读、在线状态会频繁刷新。不能 DeleteAllItems 或反复设置焦点，否则原生控件会滚回顶部。
    const int top = GetTopIndex();
    const char header = HeaderType(top);
    Channel anchor;
    GetChannelAtRow(top, &anchor);
    std::vector<RowInfo> rows;
    int active = -1, restore = -1;
    auto addRoom = [&](int i) {
        const auto& c = channels[i];
        if (c.roomId == selected)
            active = static_cast<int>(rows.size());
        if (c.roomId == anchor.roomId)
            restore = static_cast<int>(rows.size());
        rows.push_back({false, c.type, false, FormatName(c), i});
    };
    std::stable_sort(channels.begin(), channels.end(), [recent](const Channel& a, const Channel& b) {
        if (a.pinned != b.pinned)
            return a.pinned;
        return recent && a.lastMessageTsSec > b.lastMessageTsSec;
    });
    if (!grouped)
    {
        for (int i = 0; i < static_cast<int>(channels.size()); ++i)
            addRoom(i);
        // 在顶部的用户应能看到刚移动到最前面的会话，翻阅中则保持阅读位置。
        if (top == 0)
            restore = 0;
    }
    else
    {
        for (const char type : {Channel::TYPE_PUBLIC, Channel::TYPE_PRIVATE, Channel::TYPE_DIRECT})
        {
            const bool folded = collapsed.find(type) != std::string::npos;
            const auto start = rows.size();
            int count = 0, unread = 0;
            bool mentioned = false;
            for (int i = 0; i < static_cast<int>(channels.size()); ++i)
            {
                const auto& c = channels[i];
                if (c.type != type)
                    continue;
                if (!count++)
                {
                    if (header == type || (folded && !anchor.roomId.empty() && anchor.type == type))
                        restore = static_cast<int>(start);
                    rows.push_back({true, type, folded, HeaderTitleFor(type), -1});
                }
                if (c.unreadCount > 0)
                    ++unread;
                if (c.userMentions > 0)
                    mentioned = true;
                if (folded)
                    continue;
                addRoom(i);
            }
            if (count)
            {
                rows[start].title += L"   " + std::to_wstring(count);
                if (folded && mentioned)
                    rows[start].title += L"  ·  @我";
                if (folded && unread)
                    rows[start].title += L"  ·  " + std::to_wstring(unread) + L" 个会话未读";
            }
        }
    }

    const bool resize = IsWindowVisible() && GetItemCount() != static_cast<int>(rows.size());
    if (resize)
        SetRedraw(FALSE);
    auto old = std::move(m_rows);
    m_rows = std::move(rows);
    m_channels = std::move(channels);
    const int n = static_cast<int>(m_rows.size());
    for (int i = GetItemCount() - 1; i >= n; --i)
        DeleteItem(i);
    for (int i = 0; i < n; ++i)
    {
        const auto& text = m_rows[i].title;
        if (i >= GetItemCount())
            InsertItem(i, text.c_str());
        else if (i >= static_cast<int>(old.size()) || old[i].title != text)
            SetItemText(i, 0, text.c_str());
    }
    const int previous = GetNextItem(-1, LVNI_SELECTED);
    if (selectFirst && active < 0 && selected.empty())
        active = FirstChannelRow();
    if (previous != active || reveal)
    {
        if (previous >= 0)
            SetItemState(previous, 0, LVIS_SELECTED | LVIS_FOCUSED);
        if (active >= 0)
            SetItemState(active, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    if (resize)
        SetRedraw(TRUE);
    CRect client;
    GetClientRect(client);
    if (GetColumnWidth(0) != client.Width() - 1)
        SetColumnWidth(0, (std::max)(1, client.Width() - 1));
    if (reveal && active >= 0)
        EnsureVisible(active, FALSE);
    else if (n)
    {
        const int target = resetTop ? 0 : (restore >= 0 ? restore : std::clamp(top, 0, n - 1));
        CRect bounds;
        if (target != GetTopIndex() && GetItemRect(0, &bounds, LVIR_BOUNDS))
            Scroll(CSize(0, (target - GetTopIndex()) * bounds.Height()));
    }
    Invalidate(FALSE);
    return active;
}

char CChannelListCtrl::HeaderType(int row) const
{
    return IsHeaderRow(row) ? m_rows[row].type : 0;
}

void CChannelListCtrl::SetPresence(const std::string& id, const std::string& value)
{
    for (int i = 0; i < static_cast<int>(m_rows.size()); ++i)
    {
        if (m_rows[i].isHeader)
            continue;
        auto& c = m_channels[m_rows[i].channelIndex];
        if (c.roomId != id)
            continue;
        if (c.presence != value)
        {
            c.presence = value;
            RedrawItems(i, i);
        }
        return;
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
    if (info.isHeader || info.channelIndex < 0 || info.channelIndex >= static_cast<int>(m_channels.size()))
    {
        return false;
    }
    *outChannel = m_channels[static_cast<size_t>(info.channelIndex)];
    return true;
}

std::wstring CChannelListCtrl::FormatName(const Channel& channel)
{
    const std::wstring name = RoomName(channel);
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
        const int saved = ::SaveDC(pCustomDraw->nmcd.hdc);
        DrawRow(pCustomDraw->nmcd.hdc, row, pCustomDraw->nmcd.rc, selected);
        ::RestoreDC(pCustomDraw->nmcd.hdc, saved);
        return CDRF_SKIPDEFAULT;
    }

    default:
        return CDRF_DODEFAULT;
    }
}

void CChannelListCtrl::DrawAvatar(
    HDC dc,
    const CRect& area,
    const Channel& channel,
    const std::wstring& name,
    COLORREF background)
{
    const bool direct = channel.type == Channel::TYPE_DIRECT;
    const auto* pixels = direct && m_avatarLookup && !channel.peerId.empty() ? m_avatarLookup(channel.peerId) : nullptr;
    if (pixels && !pixels->empty())
    {
        Theme::Avatar(dc, area, *pixels);
    }
    else
    {
        const auto& key = channel.peerId.empty() ? channel.roomId : channel.peerId;
        Theme::Round(dc, area, area.Width() / 2, Theme::AvatarColor(key));
        // 取首个 Unicode 码点，避免截断以表情开头的名字。
        auto initial = name.empty() ? L"?" : name.substr(0, IS_HIGH_SURROGATE(name.front()) ? 2 : 1);
        if (initial.front() >= L'a' && initial.front() <= L'z')
            initial.front() = static_cast<wchar_t>(initial.front() - L'a' + L'A');
        ::SelectObject(dc, m_avatarFont.GetSafeHandle());
        ::SetTextColor(dc, RGB(255, 255, 255));
        CRect label = area;
        ::DrawText(dc, initial.c_str(), -1, &label, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    }
    if (direct)
    {
        const COLORREF color =
            channel.presence == "online" ? RGB(35, 190, 126)
            : channel.presence == "busy" ? RGB(233, 78, 82)
            : channel.presence == "away"
                ? RGB(245, 176, 54)
                : RGB(150, 156, 165);
        const int radius = (std::max)(3, area.Width() / 9);
        CRect dot(area.right - radius * 2, area.bottom - radius * 2, area.right, area.bottom);
        CRect ring(dot);
        ring.InflateRect(2, 2);
        Theme::Round(dc, ring, radius + 2, background);
        Theme::Round(dc, dot, radius, color);
    }
}

void CChannelListCtrl::DrawRow(HDC dc, int row, const RECT& rowRect, bool selected)
{
    if (!dc || row < 0 || row >= static_cast<int>(m_rows.size()) || IsRectEmpty(&rowRect))
        return;
    const auto& info = m_rows[row];
    CRect bounds(rowRect);
    EnsureDrawResources(bounds.Height());
    const auto px = [&](int value) {
        return MulDiv(value, bounds.Height(), 66);
    };
    const int center = bounds.CenterPoint().y;
    const int edge = bounds.right - px(13);
    const auto draw = [&](const std::wstring& s, CFont& font, COLORREF color, CRect rect, UINT align = DT_LEFT) {
        if (rect.Width() <= 0 || s.empty())
            return;
        ::SelectObject(dc, font.GetSafeHandle());
        ::SetTextColor(dc, color);
        ::DrawText(dc, s.c_str(), -1, &rect, align | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    };
    ::SetBkMode(dc, TRANSPARENT);
    const auto background = !info.isHeader && m_channels[info.channelIndex].pinned ? Theme::Panel : Theme::Surface;
    CDC::FromHandle(dc)->FillSolidRect(bounds, background);
    const bool hot = row == m_hover;
    const auto hover = Theme::Dark ? RGB(55, 55, 55) : RGB(233, 238, 245);
    const auto fill = selected ? Theme::Selected : hot ? hover : background;
    if (selected || hot)
    {
        CRect card(bounds);
        card.DeflateRect(px(3), px(2));
        Theme::Round(dc, card, px(6), fill);
    }
    if (info.isHeader)
    {
        Theme::Icon(
            dc, CRect(bounds.left + px(10), bounds.top, bounds.left + px(32), bounds.bottom),
            info.collapsed ? L'\uf054' : L'\uf078', Theme::Secondary);
        draw(info.title, m_previewFont, Theme::Secondary, CRect(bounds.left + px(40), bounds.top, edge, bounds.bottom));
        return;
    }

    const auto& channel = m_channels[info.channelIndex];
    const auto name = RoomName(channel);
    const int radius = px(21);
    CRect avatar(bounds.left + px(13), center - radius, bounds.left + px(13) + radius * 2, center + radius);
    DrawAvatar(dc, avatar, channel, name, fill);
    const int textLeft = avatar.right + px(12);
    const auto stamp = ActivityTime(channel.lastMessageTsSec);
    ::SelectObject(dc, m_timeFont.GetSafeHandle());
    SIZE stampSize{};
    ::GetTextExtentPoint32(dc, stamp.c_str(), static_cast<int>(stamp.size()), &stampSize);
    CRect title(textLeft, center - px(22), edge, center);
    if (!stamp.empty())
    {
        draw(stamp, m_timeFont, Theme::Secondary, title, DT_RIGHT);
        title.right -= stampSize.cx + px(8);
    }
    draw(name, m_nameFont, Theme::Ink, title);

    CRect subtitle(textLeft, center, edge, center + px(21));
    if (channel.unreadCount > 0)
    {
        const auto label = channel.unreadCount > 99 ? L"99+" : std::to_wstring(channel.unreadCount);
        ::SelectObject(dc, m_badgeFont.GetSafeHandle());
        SIZE extent{};
        ::GetTextExtentPoint32(dc, label.c_str(), static_cast<int>(label.size()), &extent);
        const int half = px(8);
        const int width = (std::max)(2 * half, static_cast<int>(extent.cx) + px(8));
        const int y = subtitle.CenterPoint().y;
        CRect badge(edge - width, y - half, edge, y + half);
        const auto color = Theme::Dark ? RGB(85, 85, 85) : RGB(111, 125, 143);
        Theme::Round(dc, badge, half, color);
        draw(label, m_badgeFont, RGB(255, 255, 255), badge, DT_CENTER);
        subtitle.right = badge.left - px(6);
    }
    if (channel.muted)
    {
        CRect icon(subtitle);
        icon.left = icon.right - px(18);
        Theme::Icon(dc, icon, L'\uf1f6', Theme::Secondary);
        subtitle.right = icon.left - px(5);
    }
    if (channel.userMentions > 0)
    {
        const auto alert = Theme::Dark ? RGB(255, 122, 91) : RGB(192, 52, 34);
        const std::wstring tag = L"[@我]";
        draw(tag, m_previewFont, alert, subtitle);
        SIZE extent{};
        ::GetTextExtentPoint32(dc, tag.c_str(), static_cast<int>(tag.size()), &extent);
        subtitle.left += extent.cx + px(4);
    }
    std::wstring preview;
    if (channel.encrypted)
        preview = L"加密会话";
    else if (channel.subscribed && !channel.lastPreview.empty())
        preview = Utf8ToWide(channel.lastPreview);
    else
        preview = HeaderTitleFor(channel.type);
    draw(preview, m_previewFont, Theme::Secondary, subtitle);
}

void CChannelListCtrl::EnsureDrawResources(int height)
{
    if (m_fontHeight == height)
        return;
    m_fontHeight = height;
    LOGFONT lf{};
    if (auto base = GetFont())
        base->GetLogFont(&lf);
    auto create = [&](CFont& font, int size, int weight) {
        font.DeleteObject();
        lf.lfHeight = -MulDiv(size, height, 66);
        lf.lfWeight = weight;
        font.CreateFontIndirect(&lf);
    };
    create(m_nameFont, 15, FW_NORMAL);
    create(m_previewFont, 13, FW_NORMAL);
    create(m_timeFont, 12, FW_NORMAL);
    create(m_avatarFont, 19, FW_SEMIBOLD);
    create(m_badgeFont, 11, FW_BOLD);
}

void CChannelListCtrl::PaintRows(CDC& target)
{
    CRect client;
    GetClientRect(client);
    CMemDC buffer(target, client);
    auto& dc = buffer.GetDC();
    const int saved = dc.SaveDC();
    dc.FillSolidRect(client, Theme::Surface);
    for (int row = (std::max)(0, GetTopIndex()); row < GetItemCount(); ++row)
    {
        CRect bounds;
        if (!GetItemRect(row, bounds, LVIR_BOUNDS) || bounds.top >= client.bottom)
            break;
        bounds.left = client.left;
        bounds.right = client.right;
        DrawRow(dc.GetSafeHdc(), row, bounds, (GetItemState(row, LVIS_SELECTED) & LVIS_SELECTED) != 0);
    }
    dc.RestoreDC(saved);
}

LRESULT CChannelListCtrl::WindowProc(UINT msg, WPARAM wp, LPARAM lp)
{
    if (Theme::Dark && msg == WM_KEYDOWN && GetItemCount() > 0 &&
        (wp == VK_UP || wp == VK_DOWN || wp == VK_PRIOR || wp == VK_NEXT || wp == VK_HOME || wp == VK_END) &&
        !(::GetKeyState(VK_CONTROL) & 0x8000) && !(::GetKeyState(VK_SHIFT) & 0x8000))
    {
        // 选择会话会同步触发父窗口布局。将选择与滚动分开，避免原生按键处理在布局后补画浅色滑块。
        int row = GetNextItem(-1, LVNI_FOCUSED);
        const int page = (std::max)(1, GetCountPerPage() - 1);
        row =
            wp == VK_HOME || (row < 0 && wp != VK_END) ? 0
            : wp == VK_END
                ? GetItemCount() - 1
                : (std::max)(0, row) +
                      (wp == VK_UP      ? -1
                       : wp == VK_DOWN  ? 1
                       : wp == VK_PRIOR ? -page
                                        : page);
        row = std::clamp(row, 0, GetItemCount() - 1);
        SetItemState(-1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        SetItemState(row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        EnsureVisible(row, FALSE);
        Invalidate(FALSE);
        return 0;
    }
    // 复用原有逐行自绘，避免原生 ListView 在 WM_PAINT 中直接重画浅色滚动条。
    // 行范围、选择、命中、滚动及辅助功能仍由原生控件维护。
    if (Theme::Dark && (msg == WM_PAINT || msg == WM_PRINTCLIENT))
    {
        if (wp)
            PaintRows(*CDC::FromHandle(reinterpret_cast<HDC>(wp)));
        else if (msg == WM_PAINT)
        {
            CPaintDC dc(this);
            PaintRows(dc);
        }
        return 0;
    }
    return CListCtrl::WindowProc(msg, wp, lp);
}

void CChannelListCtrl::RefreshTheme()
{
    m_fontHeight = 0;
    SetBkColor(Theme::Surface);
    SetTextBkColor(Theme::Surface);
    SetTextColor(Theme::Ink);
    Invalidate(FALSE);
}
