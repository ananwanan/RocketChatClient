#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include <algorithm>

bool CMainDlg::CRoomDrawer::CanManage() const
{
    return m_owner->m_room.type != Channel::TYPE_DIRECT && !m_info.archived;
}

std::wstring CMainDlg::CRoomDrawer::Count(bool header) const
{
    const auto count =
        m_count >= 0 ? m_count
        : m_info.memberCount >= 0
            ? m_info.memberCount
            : m_owner->m_room.memberCount;
    if (header)
        return count < 0 ? L"" : std::to_wstring(count);
    return count < 0 ? L"全部" : std::to_wstring(count) + L"名";
}

void CMainDlg::CRoomDrawer::ShowDetails()
{
    const auto& room = m_owner->m_room;
    const auto& info = m_info;
    auto text = Utf8ToWide(room.DisplayName());
    text += L"\r\n\r\n";
    text += room.type == Channel::TYPE_DIRECT ? L"多人私聊"
            : room.type == Channel::TYPE_PRIVATE
                ? L"私有分组"
                : L"公开频道";
    if (room.encrypted)
        text += L" · 已加密";
    if (info.readOnly)
        text += L" · 只读";
    if (info.archived)
        text += L" · 已归档";
    text += L"\r\n会话 ID  " + Utf8ToWide(m_roomId);
    if (!room.name.empty())
        text += L"\r\n名称  " + Utf8ToWide(room.name);
    if (!info.creator.empty())
        text += L"\r\n创建者  @" + Utf8ToWide(info.creator);
    if (room.type != Channel::TYPE_DIRECT)
    {
        if (info.success)
        {
            text += L"\r\n\r\n群公告\r\n" + Utf8ToWide(info.announcement.empty() ? "暂无公告" : info.announcement);
            if (!info.topic.empty())
                text += L"\r\n\r\n主题\r\n" + Utf8ToWide(info.topic);
            if (!info.description.empty())
                text += L"\r\n\r\n简介\r\n" + Utf8ToWide(info.description);
        }
        else
            text +=
                info.error.empty() ? L"\r\n\r\n正在读取群资料…" : L"\r\n\r\n读取资料失败  " + Utf8ToWide(info.error);
    }
    CString lines(text.c_str());
    lines.Replace(L"\r\n", L"\n");
    lines.Replace(L"\n", L"\r\n");
    m_details.SetWindowText(lines);
}

std::wstring CMainDlg::CRoomDrawer::Input() const
{
    CString value;
    m_filter.GetWindowText(value);
    value.Trim();
    if (!value.IsEmpty() && value[0] == L'@')
        value.Delete(0);
    return value.GetString();
}

void CMainDlg::CRoomDrawer::Search()
{
    KillTimer(SEARCH_TIMER);
    DismissCard();
    ++m_searchTicket;
    m_query = m_page == Page::Roster ? WideToUtf8(Input()) : "";
    m_offset = 0;
    m_list.ResetContent();
    m_users.clear();
    m_seen.clear();
    m_notice.clear();
    m_more = true;
    m_fetching = false;
    LoadMembers();
}

void CMainDlg::CRoomDrawer::LoadMembers()
{
    if (m_fetching || !m_more || !Active(m_request))
        return;
    m_fetching = true;
    if (m_page == Page::Roster)
    {
        m_notice.clear();
        Arrange();
        Refresh();
    }
    m_owner->m_api->Members(
        m_owner->m_room, m_query, m_offset,
        m_owner->Bind([ticket = m_request, search = m_searchTicket](CMainDlg& ui, const Api::MemberPage& page) {
            auto& d = ui.m_drawer;
            if (ui.Invalid(page.sessionInvalid) || !d.Active(ticket) || d.m_searchTicket != search)
                return;
            d.m_fetching = false;
            if (!page.success)
            {
                if (d.m_page != Page::Invite)
                    d.m_notice = L"读取失败，点击重试";
                ui.Status(L"无法读取成员  " + Utf8ToWide(page.error), true);
                d.Arrange();
                d.Refresh();
                return;
            }
            // 以服务端的原始偏移翻页，按 ID 去重，搜索总数不能覆盖群人数。
            std::vector<Message> avatars;
            const bool first = d.m_offset == 0 && d.m_query.empty();
            if (first)
                d.m_preview.clear();
            const auto previous = d.m_users.size();
            if (d.m_page == Page::Roster)
                d.m_list.SetRedraw(FALSE);
            for (const auto& user : page.users)
            {
                const auto key = user.userId.empty() ? "@" + user.username : user.userId;
                if (!d.m_seen.insert(key).second)
                    continue;
                const auto label = Utf8ToWide(user.displayName + "  @" + user.username);
                if (d.m_list.AddString(label.c_str()) < 0)
                    continue;
                d.m_users.push_back(user);
                if (first && d.m_preview.size() < 15)
                    d.m_preview.push_back(user);
                if (d.m_page == Page::Roster || d.m_users.size() <= 15)
                    avatars.emplace_back().sender = user;
            }
            if (d.m_page == Page::Roster)
                d.m_list.SetRedraw(TRUE);
            d.m_more = page.more && page.nextOffset > d.m_offset;
            // 异常服务器反复返回相同的一页时，保留手动翻页，停止自动请求。
            if (d.m_more && d.m_users.size() == previous && d.m_page == Page::Roster)
                d.m_notice = L"继续加载成员";
            d.m_offset = page.nextOffset;
            if (d.m_query.empty())
            {
                d.m_count = page.total >= 0 ? page.total : d.m_more ? -1 : static_cast<long long>(d.m_users.size());
                if (d.m_count >= 0 && d.m_count != ui.m_room.memberCount)
                {
                    ui.m_room.memberCount = static_cast<int>(d.m_count);
                    ui.UpdateRoomTitle();
                }
            }
            if (d.m_page == Page::Roster && d.m_users.empty() && !d.m_more)
                d.m_notice = d.m_query.empty() ? L"暂无成员" : L"没有匹配的成员";
            ui.Avatars(avatars);
            d.Arrange();
            d.Refresh();
        }));
}

void CMainDlg::CRoomDrawer::FinishChange(bool add, const Action& result)
{
    m_writing = false;
    if (!result.success)
    {
        const std::wstring reason = result.error.empty() ? L"请检查用户名和群管理权限" : Utf8ToWide(result.error);
        const auto message = (add ? L"添加失败  " : L"移除失败  ") + reason;
        if (add && m_page == Page::Invite)
            m_notice = message;
        m_owner->Status(message, true);
        Arrange();
        Refresh();
        return;
    }
    m_owner->m_nextRefresh = 0;
    m_owner->CloseMembers();
    m_owner->Status(add ? L"已添加成员" : L"已移除成员");
    m_preview.clear();
    m_count = -1;
    if (m_page == Page::Invite)
        Navigate(Page::Overview);
    else
        Arrange();
    m_filter.SetWindowText(L"");
    Search();
    Refresh();
}

void CMainDlg::CRoomDrawer::Invite()
{
    if (m_writing || m_page != Page::Invite || !CanManage())
        return;
    const auto name = Input();
    if (name.empty() || name.find_first_of(L",， \t\r\n@") != std::wstring::npos)
    {
        m_notice = L"请填写一名成员的登录用户名。";
        Invalidate(FALSE);
        return;
    }
    m_writing = true;
    m_notice = L"正在查找用户…";
    Refresh();
    // 先确认准确登录名，再按 ID 添加。用户离开这个邀请页后不再发起写入。
    m_owner->m_api->Profile(
        {}, WideToUtf8(name), m_owner->Bind([ticket = m_request, name](CMainDlg& ui, const Action& result) {
            auto& d = ui.m_drawer;
            if (ui.Invalid(result.sessionInvalid) || !d.Active(ticket))
                return;
            if (d.m_page != Page::Invite || !d.CanManage())
            {
                d.m_writing = false;
                d.Arrange();
                d.Refresh();
                return;
            }
            if (!result.success)
                return d.FinishChange(true, result);
            const auto& user = result.user;
            if (user.userId.empty() || user.userId == ui.m_self.userId ||
                _wcsicmp(Utf8ToWide(user.username).c_str(), name.c_str()) != 0)
            {
                d.m_writing = false;
                d.m_notice = L"请检查用户名，不能邀请自己。";
                d.Refresh();
                return;
            }
            d.m_notice = L"正在添加成员…";
            d.Refresh();
            ui.m_api->InviteMember(ui.m_room, user.userId, ui.Bind([ticket](CMainDlg& owner, const Action& change) {
                if (!owner.Invalid(change.sessionInvalid) && owner.m_drawer.Active(ticket))
                    owner.m_drawer.FinishChange(true, change);
            }));
        }));
}

void CMainDlg::CRoomDrawer::Remove(int index)
{
    if (m_writing || !CanManage() || index < 0 || index >= static_cast<int>(m_users.size()))
        return;
    const auto user = m_users[index];
    if (user.userId.empty() || user.userId == m_owner->m_self.userId)
        return;
    DismissCard();
    const auto ticket = m_request;
    const auto question =
        L"将 @" + Utf8ToWide(user.username) + L" 从“" + Utf8ToWide(m_owner->m_room.DisplayName()) + L"”移除？";
    if (MessageBox(question.c_str(), L"移除群成员", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES ||
        !Active(ticket) || !CanManage())
        return;
    m_writing = true;
    m_owner->m_api->RemoveMember(
        m_owner->m_room, user.userId, m_owner->Bind([ticket](CMainDlg& ui, const Action& change) {
            if (!ui.Invalid(change.sessionInvalid) && ui.m_drawer.Active(ticket))
                ui.m_drawer.FinishChange(false, change);
        }));
}

void CMainDlg::CRoomDrawer::Visit(const User& user)
{
    DismissCard();
    if (user.userId == m_owner->m_self.userId)
        m_owner->EditProfile();
    else
        m_owner->ShowContactCard(user);
}

void CMainDlg::CRoomDrawer::Menu(CPoint point)
{
    const bool keyboard = point == CPoint(-1, -1);
    const int i = keyboard ? m_list.GetCurSel() : MemberAt(point);
    if (i < 0 || i >= static_cast<int>(m_users.size()))
        return;
    if (keyboard)
    {
        CRect r;
        m_list.GetItemRect(i, &r);
        point = r.CenterPoint();
        m_list.ClientToScreen(&point);
    }
    const auto ticket = m_request, search = m_searchTicket;
    m_list.SetCurSel(i);
    DismissCard();
    CMenu menu;
    menu.CreatePopupMenu();
    menu.AppendMenu(MF_STRING, 1, L"查看资料");
    if (!m_writing && CanManage() && !m_users[i].userId.empty() && m_users[i].userId != m_owner->m_self.userId)
        menu.AppendMenu(MF_STRING, 2, L"移除成员…");
    const auto cmd = menu.TrackPopupMenu(TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, point.x, point.y, this);
    if (!Active(ticket) || search != m_searchTicket)
        return;
    if (cmd == 1)
        Visit(m_users[i]);
    else if (cmd == 2)
        Remove(i);
}

int CMainDlg::CRoomDrawer::MemberAt(CPoint screen)
{
    HWND child = ::WindowFromPoint(screen);
    if (m_page == Page::Overview && ::GetParent(child) == m_hWnd)
    {
        const int i = ::GetDlgCtrlID(child) - Tile;
        const int count = m_tiles - (m_owner->m_room.type == Channel::TYPE_DIRECT ? 0 : 1);
        if (i >= 0 && i < count && i < static_cast<int>(m_preview.size()))
            return i;
    }
    else if (m_page == Page::Roster && child == m_list.m_hWnd)
    {
        m_list.ScreenToClient(&screen);
        BOOL outside = FALSE;
        const int i = m_list.ItemFromPoint(screen, outside);
        CRect r;
        if (!outside && i < static_cast<int>(m_users.size()) && m_list.GetItemRect(i, &r) != LB_ERR &&
            r.PtInRect(screen))
            return i;
    }
    return -1;
}

void CMainDlg::CRoomDrawer::DismissCard()
{
    auto& card = m_owner->m_hoverCard;
    if (card && card->GetSafeHwnd())
        card->DestroyWindow();
    card.reset();
    if (m_hot >= 0)
    {
        if (m_page == Page::Overview && m_hot < 15)
            Row(Tile + m_hot).Invalidate(FALSE);
        else
            m_list.Invalidate(FALSE);
    }
    m_hot = -1;
    m_hoverDue = m_leaveDue = 0;
}

void CMainDlg::CRoomDrawer::Hover()
{
    CPoint pt;
    const auto& card = m_owner->m_hoverCard;
    // 按下名片内的原生按钮时它会短暂成为前台窗口，必须等到抬起才能收到 BN_CLICKED。
    const bool foreground = m_owner->Focused() || (card && card->GetSafeHwnd() == ::GetForegroundWindow());
    if (!Active(m_request) || !foreground || !m_owner->IsWindowEnabled() || !::GetCursorPos(&pt))
        return DismissCard();
    const auto now = GetTickCount64();
    if (card && card->GetSafeHwnd() && card->IsWindowVisible())
    {
        CRect rect;
        card->GetWindowRect(rect);
        if (rect.PtInRect(pt) || ::IsChild(card->m_hWnd, ::GetCapture()))
        {
            m_leaveDue = 0;
            return;
        }
    }
    if (::GetCapture())
        return DismissCard();
    if (m_page == Page::Roster && m_more && !m_fetching && m_notice.empty() && !m_users.empty())
    {
        CRect area;
        m_list.GetClientRect(area);
        if (m_list.GetTopIndex() + area.Height() / static_cast<int>(m_list.GetItemHeight(0)) + 1 >=
            static_cast<int>(m_users.size()))
            LoadMembers();
    }
    const int index = MemberAt(pt);
    if (index < 0)
    {
        // 名片和列表间的间隙需要保留一点通过时间，允许把鼠标移到名片按钮。
        if (card && !m_leaveDue)
            m_leaveDue = now + 300;
        if (!card || now >= m_leaveDue)
            DismissCard();
        return;
    }
    m_leaveDue = 0;
    const bool roster = m_page == Page::Roster;
    if (m_hot != index)
    {
        DismissCard();
        m_hot = index;
        if (roster)
            m_list.Invalidate(FALSE);
        else
            Row(Tile + index).Invalidate(FALSE);
        m_hoverDue = now + 300;
        return;
    }
    if (!m_hoverDue || now < m_hoverDue)
        return;
    m_hoverDue = 0;
    CRect anchor;
    if (roster)
    {
        m_list.GetItemRect(index, &anchor);
        m_list.ClientToScreen(&anchor);
    }
    else
        Row(Tile + index).GetWindowRect(&anchor);
    CRect drawer;
    GetWindowRect(drawer);
    anchor.left = drawer.left;
    anchor.right = drawer.right;
    m_owner->ShowContactCard(roster ? m_users[index] : m_preview[index], &anchor);
}
