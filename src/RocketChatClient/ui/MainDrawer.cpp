#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include <algorithm>
#include <imm.h>

namespace
{
using Theme::ChatPx;

COLORREF CardColor()
{
    return Theme::Dark ? RGB(40, 40, 40) : Theme::Panel;
}

void TextLine(CDC& dc, CFont& font, const std::wstring& value, CRect area, COLORREF color, UINT align = DT_LEFT)
{
    dc.SelectObject(&font);
    dc.SetTextColor(color);
    dc.SetBkMode(TRANSPARENT);
    dc.DrawText(value.c_str(), -1, area, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX | align);
}

std::wstring Name(const User& user)
{
    return Utf8ToWide(user.displayName.empty() ? user.username : user.displayName);
}
}

void CMainDlg::ShowDrawer(bool open)
{
    if (open && !m_room.roomId.empty() && !m_denied && !m_closing)
    {
        CloseMembers();
        m_drawer.Open(*this);
    }
    else if (m_drawer.GetSafeHwnd())
    {
        if (::IsChild(m_drawer.m_hWnd, ::GetFocus()))
            GetDlgItem(IDC_ROOM_DRAWER)->SetFocus();
        m_drawer.Close();
    }
    GetDlgItem(IDC_ROOM_DRAWER)->Invalidate(FALSE);
}

void CMainDlg::CRoomDrawer::Close()
{
    if (!m_hWnd)
        return;
    SaveNote();
    ++m_request;
    KillTimer(HOVER_TIMER);
    KillTimer(SEARCH_TIMER);
    DismissCard();
    ShowWindow(SW_HIDE);
}

bool CMainDlg::CRoomDrawer::Active(UINT64 ticket) const
{
    return ticket == m_request && IsOpen() && !m_owner->m_closing && !m_owner->m_denied &&
           m_owner->m_room.roomId == m_roomId;
}

void CMainDlg::CRoomDrawer::Open(CMainDlg& owner)
{
    m_owner = &owner;
    if (!m_hWnd)
    {
        if (!CreateEx(
                WS_EX_CONTROLPARENT, AfxRegisterWndClass(0, ::LoadCursor(nullptr, IDC_ARROW)), L"会话设置",
                WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, CRect(0, 0, 0, 0), &owner, 1200))
            return;
        const CRect empty(0, 0, 0, 0);
        const DWORD style = WS_CHILD | WS_TABSTOP;
        for (int id = Identity; id < End; ++id)
        {
            const bool toggle = id == PinRoom || id == QuietRoom || id == QuietUser;
            Row(id).Create(L"", style | (toggle ? BS_AUTOCHECKBOX | BS_PUSHLIKE : BS_OWNERDRAW), empty, this, id);
        }
        Row(Identity).SetWindowText(L"查看资料");
        Row(Share).SetWindowText(L"复制群聊信息");
        Row(Announcement).SetWindowText(L"群公告");
        Row(PinRoom).SetWindowText(L"设为置顶");
        Row(QuietRoom).SetWindowText(L"消息免打扰");
        Row(QuietUser).SetWindowText(L"联系人免打扰");
        Row(Files).SetWindowText(L"会话附件");
        Row(ClearScreen).SetWindowText(L"清屏");
        Row(LeaveRoom).SetWindowText(L"退出群聊…");
        Row(DeleteRoom).SetWindowText(L"解散群聊…");
        Row(Back).SetWindowText(L"返回会话设置");
        m_note.Create(style | ES_AUTOHSCROLL, empty, this, IDC_ROOM_NOTE);
        m_note.SetLimitText(CConfig::MAX_ROOM_NOTE_LENGTH);
        m_note.SetCueBanner(L"填写备注", TRUE);
        m_filter.Create(style | ES_AUTOHSCROLL, empty, this, IDC_GROUP_FILTER);
        m_filter.SetLimitText(256);
        m_details.Create(
            style | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_WANTRETURN, empty, this,
            IDC_GROUP_DETAILS);
        m_details.SetLimitText(0);
        for (auto* field : {&m_note, &m_filter, &m_details})
            field->SetFont(&owner.m_labelFont);
        m_list.Create(
            style | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS, empty, this,
            IDC_GROUP_LIST);
        m_list.SetItemHeight(0, ChatPx(58));
    }
    else
        Close();
    m_fieldBrush.DeleteObject();
    m_listBrush.DeleteObject();
    m_fieldBrush.CreateSolidBrush(CardColor());
    m_listBrush.CreateSolidBrush(Theme::Drawer);
    for (auto hwnd : {m_hWnd, m_list.m_hWnd, m_details.m_hWnd})
        Theme::ApplyScroll(hwnd);
    m_roomId = owner.m_room.roomId;
    m_page = Page::Overview;
    m_query.clear();
    m_info = {};
    m_count = -1;
    m_preview.clear();
    m_users.clear();
    m_list.ResetContent();
    m_scroll = m_wheel = 0;
    m_writing = m_fetching = m_more = m_savingAnnouncement = false;
    m_notice.clear();
    const auto note = owner.m_preferences.roomNotes.find(m_roomId);
    m_note.SetWindowText(note == owner.m_preferences.roomNotes.end() ? L"" : Utf8ToWide(note->second).c_str());
    m_note.SetModify(FALSE);
    Navigate(Page::Overview);
    if (owner.SingleDirect())
        return;
    SetTimer(HOVER_TIMER, 80, nullptr);
    Search();
    if (owner.m_room.type != Channel::TYPE_DIRECT)
        owner.m_api->GetGroupInfo(
            owner.m_room, owner.Bind([ticket = m_request](CMainDlg& ui, const Api::GroupResult& result) {
                auto& drawer = ui.m_drawer;
                if (ui.Invalid(result.sessionInvalid) || !drawer.Active(ticket))
                    return;
                drawer.m_info = result;
                if (drawer.m_page == Page::Details)
                    drawer.ShowDetails();
                else if (drawer.m_page == Page::Bulletin)
                    drawer.ShowAnnouncement();
                drawer.Arrange();
                drawer.Refresh();
            }));
}

void CMainDlg::CRoomDrawer::SaveNote()
{
    if (!m_note.GetSafeHwnd() || !m_note.GetModify() || m_roomId.empty())
        return;
    CString text;
    m_note.GetWindowText(text);
    text.Trim();
    m_note.SetModify(FALSE);
    auto& notes = m_owner->m_preferences.roomNotes;
    if (text.IsEmpty())
        notes.erase(m_roomId);
    else
        notes[m_roomId] = WideToUtf8(text.GetString());
    m_owner->SavePreferences();
    // 失焦可能是点击另一条会话引起的，等点击处理完再按新备注筛选，避免行位置提前改变。
    m_owner->m_box->Post([](CMainDlg& ui) {
        ui.UpdateRoomTitle();
        ui.ShowRooms();
    });
}

bool CMainDlg::CRoomDrawer::CanEditAnnouncement() const
{
    return m_info.CanEditAnnouncement(m_owner->m_self, m_owner->m_room);
}

void CMainDlg::CRoomDrawer::ShowAnnouncement()
{
    m_announcementError.clear();
    CString text(Utf8ToWide(m_info.announcement).c_str());
    if (!m_info.success)
        text = m_info.error.empty() ? L"正在读取群公告…" : (L"读取群公告失败  " + Utf8ToWide(m_info.error)).c_str();
    else if (text.IsEmpty() && !CanEditAnnouncement())
        text = L"暂无公告";
    text.Replace(L"\r\n", L"\n");
    text.Replace(L"\n", L"\r\n");
    m_details.SetWindowText(text);
}

void CMainDlg::CRoomDrawer::SaveAnnouncement()
{
    if (m_page != Page::Bulletin || m_savingAnnouncement || !CanEditAnnouncement())
        return;
    CString text;
    m_details.GetWindowText(text);
    text.Replace(L"\r\n", L"\n");
    const auto value = WideToUtf8(text.GetString());
    if (value == m_info.announcement)
        return Navigate(Page::Overview);

    m_announcementError.clear();
    m_savingAnnouncement = true;
    Refresh();
    m_owner->m_api->SetAnnouncement(
        m_owner->m_room, value, m_owner->Bind([ticket = m_request, value](CMainDlg& ui, const Action& result) {
            auto& drawer = ui.m_drawer;
            if (ui.Invalid(result.sessionInvalid) || !drawer.Active(ticket))
                return;
            drawer.m_savingAnnouncement = false;
            if (!result.success)
            {
                drawer.m_announcementError = result.status == 403 ? L"没有修改群公告的权限" : L"保存失败，请重试";
                ui.Status(L"群公告保存失败  " + Utf8ToWide(result.error), true);
                drawer.Refresh();
                return;
            }
            drawer.m_info.announcement = value;
            ui.Status(value.empty() ? L"已清空群公告" : L"已保存群公告");
            if (drawer.m_page == Page::Bulletin)
                return drawer.Navigate(Page::Overview);
            if (drawer.m_page == Page::Details)
                drawer.ShowDetails();
            drawer.Refresh();
        }));
}

void CMainDlg::CRoomDrawer::Navigate(Page page)
{
    DismissCard();
    KillTimer(SEARCH_TIMER);
    const bool reset = m_page == Page::Roster && (!m_query.empty() || !Input().empty() || m_fetching);
    m_page = page;
    if (page == Page::Invite || page == Page::Overview)
        m_filter.SetWindowText(L"");
    m_filter.SetCueBanner(page == Page::Invite ? L"输入登录用户名" : L"搜索姓名或用户名", TRUE);
    if (page == Page::Details)
        ShowDetails();
    if (page == Page::Bulletin)
        ShowAnnouncement();
    if (page == Page::Invite)
        m_notice.clear();
    if (page == Page::Roster)
    {
        std::vector<Message> avatars;
        for (const auto& user : m_users)
            avatars.emplace_back().sender = user;
        m_owner->Avatars(avatars);
    }
    Arrange();
    Refresh();
    if (reset || (page == Page::Roster && !m_fetching && !m_notice.empty()))
        Search();
    if (page == Page::Roster || page == Page::Invite)
        m_filter.SetFocus();
    else if (page == Page::Bulletin && CanEditAnnouncement())
        m_details.SetFocus();
    else
        Row(page == Page::Overview ? Identity : Back).SetFocus();
}

void CMainDlg::CRoomDrawer::Arrange()
{
    const auto& area = m_owner->m_layout.messages;
    const auto& editor = m_owner->m_layout.editor;
    const int width = (std::min)(ChatPx(328), area.width - 18);
    const int height = editor.y + editor.height - area.y - 9;
    if (height <= 0 || width <= 0)
        return;
    const bool overview = m_page == Page::Overview, single = m_owner->SingleDirect();
    const bool group = m_owner->m_room.type != Channel::TYPE_DIRECT;
    const bool roster = m_page == Page::Roster, invite = m_page == Page::Invite;
    const bool compact = height < ChatPx(420);
    const int side = ChatPx(compact ? 13 : 19);
    const int gap = ChatPx(compact ? 12 : height < ChatPx(730) ? 13 : 18), row = ChatPx(38);
    const int step = ChatPx(compact ? 59 : 72);
    const int capacity = compact ? 10 : 15;
    const int people = (std::min)(static_cast<int>(m_preview.size()), capacity - (group ? 1 : 0));
    m_tiles = people + (group ? 1 : 0);
    const int gridHeight = ChatPx(44) + (m_tiles + 4) / 5 * step;
    const int identityHeight = ChatPx(compact ? 56 : 66);
    const bool contact = single && !m_owner->m_room.peerId.empty() && m_owner->m_room.peerId != m_owner->m_self.userId;
    const int field = ChatPx(height < ChatPx(730) ? 62 : 66);

    // Clay 的同一次布局决定概览总高度和每个控件的纵向位置。隐藏的块不占间距。
    enum
    {
        Profile,
        Grid,
        Bulletin,
        Nickname,
        Note,
        Actions
    };

    PopupRow blocks[Actions + DeleteRoom - PinRoom + 1]{};
    blocks[Profile] = {identityHeight, 0};
    blocks[Grid] = {single ? 0 : gridHeight, gap};
    for (int i : {Bulletin, Nickname, Note})
        blocks[i] = {group ? field : 0, gap};
    const auto action = [](int id) {
        return Actions + id - PinRoom;
    };
    blocks[action(PinRoom)] = {row, gap};
    blocks[action(QuietRoom)] = {row, 0};
    blocks[action(QuietUser)] = {contact ? row : 0, gap};
    blocks[action(Files)] = {row, gap};
    blocks[action(Export)] = {row, 0};
    blocks[action(ClearScreen)] = {row, gap};
    blocks[action(LeaveRoom)] = {!single && m_owner->m_room.subscribed ? row : 0, gap};
    blocks[action(DeleteRoom)] = {CanDeleteRoom() ? row : 0, 0};
    const int content = ArrangePopupRows(width, side, blocks, _countof(blocks));
    if (!content)
        return;
    m_maxScroll = overview ? (std::max)(0, content - height) : 0;
    if (overview)
        m_scroll = std::clamp(m_scroll, 0, m_maxScroll);
    SetWindowPos(
        &wndTop, area.x + area.width - width - 8, area.y, width, height,
        SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOREDRAW);
    SCROLLINFO scroll{
        sizeof(scroll),
        SIF_PAGE | SIF_RANGE | SIF_POS,
        0,
        overview ? content - 1 : 0,
        static_cast<UINT>(height),
        overview ? m_scroll : 0};
    SetScrollInfo(SB_VERT, &scroll, FALSE);
    auto region = ::CreateRoundRectRgn(0, 0, width + 1, height + 1, 18, 18);
    if (region && !::SetWindowRgn(m_hWnd, region, FALSE))
        ::DeleteObject(region);
    CRect client;
    GetClientRect(client);
    const int right = client.right - side;
    auto place = [&](CWnd& control, bool show, CRect box) {
        if (show)
            control.SetWindowPos(
                nullptr, box.left, box.top, box.Width(), box.Height(),
                SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOZORDER | SWP_NOREDRAW);
        else if (control.GetStyle() & WS_VISIBLE)
            control.ShowWindow(SW_HIDE);
    };
    // 系统在需要滚动时占用右侧非客户区，只收窄内容，行高和滚动位置保持不变。
    const auto bounds = [&](int index) {
        const auto& box = blocks[index].box;
        return CRect(box.x, box.y - m_scroll, right, box.y + box.height - m_scroll);
    };
    const auto profile = bounds(Profile);
    const int copy = single ? right : right - ChatPx(66);
    place(Row(Identity), overview, {side, profile.top, copy, profile.bottom});
    place(Row(Share), overview && !single, {copy, profile.top, right, profile.bottom});
    m_grid = bounds(Grid);
    place(Row(Members), overview && !single, {side + 3, m_grid.top + 3, right - 3, m_grid.top + ChatPx(37)});
    const int cell = (m_grid.Width() - ChatPx(14)) / 5;
    for (int i = 0; i < 15; ++i)
    {
        int x = side + ChatPx(7) + (i % 5) * cell;
        int top = m_grid.top + ChatPx(37) + (i / 5) * step;
        auto& tile = Row(Tile + i);
        if (i < m_tiles)
        {
            tile.SetWindowText(i < people ? Name(m_preview[i]).c_str() : L"邀请");
            tile.EnableWindow(i < people || (CanManage() && !m_writing));
        }
        place(tile, overview && i < m_tiles, {x, top, x + cell, top + step});
    }
    const auto fieldBox = [&](int index) {
        auto box = bounds(index);
        box.top = box.bottom - row;
        return box;
    };
    m_announcement = fieldBox(Bulletin);
    place(Row(Announcement), overview && group, m_announcement);
    m_nickname = fieldBox(Nickname);
    m_noteBox = fieldBox(Note);
    CRect edit = m_noteBox;
    edit.DeflateRect(ChatPx(13), ChatPx(9));
    place(m_note, overview && group, edit);
    for (int id : {PinRoom, QuietRoom, QuietUser, Files, Export, ClearScreen, LeaveRoom, DeleteRoom})
    {
        const auto box = bounds(action(id));
        place(Row(id), overview && !box.IsRectEmpty(), box);
    }
    const int head = ChatPx(53);
    place(Row(Back), !overview, {side, ChatPx(7), right, head - 3});
    const bool bulletin = m_page == Page::Bulletin;
    const bool editable = bulletin && CanEditAnnouncement();
    CRect body(side, head + ChatPx(8), right, height - side);
    if (editable)
    {
        body.bottom -= row + ChatPx(40);
        m_announcement = body;
        body.DeflateRect(ChatPx(12), ChatPx(10));
    }
    place(m_details, m_page == Page::Details || bulletin, body);
    m_searchBox.SetRect(side, head + 3, right, head + ChatPx(35));
    edit = m_searchBox;
    edit.DeflateRect(ChatPx(30), ChatPx(6), ChatPx(9), ChatPx(5));
    place(m_filter, roster || invite, edit);
    const int submitTop = editable ? height - side - row : m_searchBox.bottom + gap;
    place(Row(Submit), invite || editable, {side, submitTop, right, submitTop + row});
    const bool footer = m_more || m_fetching || !m_notice.empty();
    place(m_list, roster, {5, m_searchBox.bottom + ChatPx(12), client.right - 5, height - (footer ? row + 8 : 8)});
    place(Row(More), roster && footer, {side, height - row - 6, right, height - 6});
    RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
}

void CMainDlg::CRoomDrawer::Refresh()
{
    if (!IsOpen())
        return;
    const bool usable = m_owner->m_initial && !m_owner->m_room.encrypted && !m_owner->m_denied;
    const auto& prefs = m_owner->m_preferences;
    Row(PinRoom).SetCheck(prefs.pinnedRooms.contains(m_roomId) ? BST_CHECKED : BST_UNCHECKED);
    Row(QuietRoom).SetCheck(prefs.mutedRooms.contains(m_roomId) ? BST_CHECKED : BST_UNCHECKED);
    Row(QuietUser).SetCheck(prefs.mutedUsers.contains(m_owner->m_room.peerId) ? BST_CHECKED : BST_UNCHECKED);
    Row(Files).EnableWindow(usable);
    Row(ClearScreen).EnableWindow(m_owner->m_initial && !m_owner->m_search);
    Row(LeaveRoom).SetWindowText(m_owner->m_room.type == Channel::TYPE_DIRECT ? L"关闭多人私聊…" : L"退出群聊…");
    Row(LeaveRoom).EnableWindow(!m_owner->m_roomActions.contains(m_roomId));
    Row(DeleteRoom).EnableWindow(CanDeleteRoom() && !m_owner->m_roomActions.contains(m_roomId));
    if (m_page == Page::Overview && static_cast<bool>(Row(DeleteRoom).IsWindowVisible()) != CanDeleteRoom())
        Arrange();
    Row(Export).EnableWindow(!m_owner->m_cacheBusy);
    Row(Export).SetWindowText(m_owner->m_export ? L"取消导出聊天记录" : L"导出当前会话聊天记录");
    Row(Members).SetWindowText((L"查看" + Count() + L"群成员").c_str());
    const bool bulletin = m_page == Page::Bulletin;
    const bool editable = bulletin && CanEditAnnouncement();
    if (bulletin && editable != static_cast<bool>(Row(Submit).IsWindowVisible()))
    {
        // 订阅刷新可能改变当前账号的群角色，重新布局时保留编辑中的文字。
        Arrange();
        if (m_info.announcement.empty() && !m_details.GetModify())
            ShowAnnouncement();
    }
    const bool writable = editable && !m_savingAnnouncement;
    if (writable == ((m_details.GetStyle() & ES_READONLY) != 0))
        m_details.SetReadOnly(!writable);
    Row(Announcement).EnableWindow(!m_savingAnnouncement);
    Row(Submit).SetWindowText(bulletin ? (m_savingAnnouncement ? L"正在保存…" : L"保存公告") : L"添加成员");
    Row(Submit).EnableWindow(bulletin ? writable : CanManage() && !m_writing);
    m_filter.EnableWindow(m_page != Page::Invite || !m_writing);
    Row(More).EnableWindow(!m_fetching && !m_writing);
    Row(More).SetWindowText(m_fetching ? L"正在加载…" : m_notice.empty() ? L"加载更多" : m_notice.c_str());
    RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

void CMainDlg::CRoomDrawer::Activate(int id)
{
    if (!Active(m_request))
        return;
    auto& owner = *m_owner;
    DismissCard();
    if (id == Back)
        return Navigate(Page::Overview);
    if (id == Members)
        return Navigate(Page::Roster);
    if (id == More)
        return LoadMembers();
    if (id == Submit)
        return m_page == Page::Bulletin ? SaveAnnouncement() : Invite();
    if (id == Share)
    {
        const auto text = Utf8ToWide(owner.m_room.DisplayName() + "  " + m_roomId);
        const bool ok = CopyText(m_hWnd, text);
        return owner.Status(ok ? L"已复制群名和会话 ID" : L"无法复制到剪贴板", !ok);
    }
    if (id >= Tile && id < Tile + m_tiles)
    {
        if (id == Tile + m_tiles - 1 && owner.m_room.type != Channel::TYPE_DIRECT)
            return Navigate(Page::Invite);
        return Visit(m_preview[id - Tile]);
    }
    if (id == Announcement && !m_savingAnnouncement && owner.m_room.type != Channel::TYPE_DIRECT)
        return Navigate(Page::Bulletin);
    if (id == Identity && !owner.SingleDirect())
        return Navigate(Page::Details);
    if (id == PinRoom)
        return owner.Pin(owner.m_room.roomId);
    if (id == QuietRoom || id == QuietUser)
        return owner.Mute(id == QuietRoom ? owner.m_room.roomId : owner.m_room.peerId, id == QuietUser);
    if (id == DeleteRoom && !CanDeleteRoom())
        return;
    owner.ShowDrawer(false);
    if (id == Identity)
        owner.OnRoomTitle();
    else if (id == Files)
        owner.Attachments(false);
    else if (id == Export)
        owner.ExportHistory();
    else if (id == ClearScreen)
        owner.ClearScreen();
    else if (id == LeaveRoom || id == DeleteRoom)
        owner.ChangeMembership(id == DeleteRoom);
}

void CMainDlg::CRoomDrawer::Scroll(int position)
{
    position = std::clamp(position, 0, m_maxScroll);
    if (position == m_scroll || m_page != Page::Overview)
        return;
    DismissCard();
    m_scroll = position;
    Arrange();
}

bool CMainDlg::CRoomDrawer::Key(MSG* msg)
{
    const auto key = msg->wParam;
    const bool edit = msg->hwnd == m_filter.m_hWnd || msg->hwnd == m_note.m_hWnd || msg->hwnd == m_details.m_hWnd;
    if (edit && (key == VK_ESCAPE || key == VK_RETURN || key == VK_UP || key == VK_DOWN))
    {
        HIMC context = ::ImmGetContext(msg->hwnd);
        const bool composing = context && ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0) > 0;
        if (context)
            ::ImmReleaseContext(msg->hwnd, context);
        if (composing)
            return false;
    }
    if (key == VK_ESCAPE)
    {
        if (m_owner->m_hoverCard)
        {
            // 按 Esc 后指针仍在原行，等换行或离开后才重新计时。
            const int current = m_hot;
            DismissCard();
            m_hot = current;
        }
        else if (m_page != Page::Overview)
            Navigate(Page::Overview);
        else
            m_owner->ShowDrawer(false);
        return true;
    }
    if (!::IsChild(m_hWnd, msg->hwnd))
        return false;
    const bool list = msg->hwnd == m_list.m_hWnd;
    if (edit && key == 'A' && (::GetKeyState(VK_CONTROL) & 0x8000))
    {
        ::SendMessage(msg->hwnd, EM_SETSEL, 0, -1);
        return true;
    }
    if (list && key == VK_DELETE)
    {
        Remove(m_list.GetCurSel());
        return true;
    }
    if (key == VK_RETURN)
    {
        if (msg->hwnd == m_details.m_hWnd)
            return false;  // 多行公告交给原生编辑框处理回车和输入法。
        if (msg->hwnd == m_filter.m_hWnd)
        {
            if (m_page == Page::Invite)
                Invite();
            else
                Search();
        }
        else if (list)
        {
            const int i = m_list.GetCurSel();
            if (i >= 0 && i < static_cast<int>(m_users.size()))
                Visit(m_users[i]);
        }
        else if (msg->hwnd == m_note.m_hWnd)
        {
            SaveNote();
            m_note.SetSel(0, -1);
        }
        else
            ::SendMessage(msg->hwnd, BM_CLICK, 0, 0);
        return true;
    }
    if (key == VK_DOWN && msg->hwnd == m_filter.m_hWnd && m_page == Page::Roster && !m_users.empty())
    {
        m_list.SetFocus();
        m_list.SetCurSel(0);
        return true;
    }
    if (m_page == Page::Overview && (key == VK_NEXT || key == VK_PRIOR))
    {
        CRect area;
        GetClientRect(area);
        Scroll(m_scroll + (key == VK_NEXT ? 1 : -1) * (area.Height() - ChatPx(40)));
        return true;
    }
    if (key == VK_TAB || (m_page == Page::Overview && (key == VK_UP || key == VK_DOWN)))
    {
        const bool back = key == VK_UP || (key == VK_TAB && (::GetKeyState(VK_SHIFT) & 0x8000));
        auto next = ::GetNextDlgTabItem(m_hWnd, msg->hwnd, back);
        if (next)
        {
            ::SetFocus(next);
            CRect rect, client;
            ::GetWindowRect(next, rect);
            GetWindowRect(client);
            if (rect.top < client.top || rect.bottom > client.bottom)
                Scroll(m_scroll + rect.CenterPoint().y - client.CenterPoint().y);
        }
        return true;
    }
    return false;
}

LRESULT CMainDlg::CRoomDrawer::WindowProc(UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_NOTIFY:
    {
        const auto* header = reinterpret_cast<const NMHDR*>(lp);
        if (!header || header->code != NM_CUSTOMDRAW || header->idFrom < PinRoom || header->idFrom > QuietUser)
            break;
        const auto& draw = *reinterpret_cast<const NMCUSTOMDRAW*>(lp);
        if (draw.dwDrawStage != CDDS_PREPAINT)
            return CDRF_DODEFAULT;
        // 自动复选框处理鼠标、空格键和辅助功能的勾选状态，仅沿用原有的主题绘制。
        DRAWITEMSTRUCT item{};
        item.CtlType = ODT_BUTTON;
        item.CtlID = static_cast<UINT>(header->idFrom);
        item.hwndItem = header->hwndFrom;
        item.hDC = draw.hdc;
        item.rcItem = draw.rc;
        if (Row(item.CtlID).GetState() & BST_PUSHED)
            item.itemState |= ODS_SELECTED;
        if (draw.uItemState & CDIS_DISABLED)
            item.itemState |= ODS_DISABLED;
        if ((draw.uItemState & CDIS_FOCUS) && !(::SendMessage(item.hwndItem, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS))
            item.itemState |= ODS_FOCUS;
        Draw(item);
        return CDRF_SKIPDEFAULT;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_ROOM_NOTE && HIWORD(wp) == EN_KILLFOCUS)
            SaveNote();
        else if (LOWORD(wp) == IDC_GROUP_FILTER && HIWORD(wp) == EN_CHANGE && m_page == Page::Roster)
        {
            DismissCard();
            // 编辑期间立即淘汰上一个查询，等连续输入停下后再发请求。
            ++m_searchTicket;
            m_list.ResetContent();
            m_users.clear();
            m_more = false;
            m_fetching = true;
            SetTimer(SEARCH_TIMER, 260, nullptr);
        }
        else if (LOWORD(wp) == IDC_GROUP_LIST && HIWORD(wp) == LBN_DBLCLK)
        {
            const int index = m_list.GetCurSel();
            if (index >= 0 && index < static_cast<int>(m_users.size()))
                Visit(m_users[index]);
        }
        else if (HIWORD(wp) == BN_CLICKED && LOWORD(wp) >= Identity && LOWORD(wp) < End)
            Activate(LOWORD(wp));
        return 0;
    case WM_CONTEXTMENU:
        if (reinterpret_cast<HWND>(wp) == m_list.m_hWnd)
            Menu(CPoint(lp));
        return 0;
    case WM_TIMER:
        if (wp == HOVER_TIMER)
            Hover();
        else if (wp == SEARCH_TIMER && m_page == Page::Roster)
            Search();
        return 0;
    case WM_VSCROLL:
    {
        const int step = ChatPx(34);
        CRect area;
        GetClientRect(area);
        switch (LOWORD(wp))
        {
        case SB_LINEUP:
            Scroll(m_scroll - step);
            break;
        case SB_LINEDOWN:
            Scroll(m_scroll + step);
            break;
        case SB_PAGEUP:
            Scroll(m_scroll - area.Height());
            break;
        case SB_PAGEDOWN:
            Scroll(m_scroll + area.Height());
            break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION:
            Scroll(HIWORD(wp));
            break;
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (m_page == Page::Overview)
        {
            m_wheel += GET_WHEEL_DELTA_WPARAM(wp);
            Scroll(m_scroll - (m_wheel / WHEEL_DELTA) * ChatPx(72));
            m_wheel %= WHEEL_DELTA;
        }
        else if (m_page == Page::Roster || m_page == Page::Details || m_page == Page::Bulletin)
        {
            CWnd* control = m_page == Page::Roster ? static_cast<CWnd*>(&m_list) : &m_details;
            for (int i = 0; i < 3; ++i)
                control->SendMessage(WM_VSCROLL, GET_WHEEL_DELTA_WPARAM(wp) > 0 ? SB_LINEUP : SB_LINEDOWN);
        }
        return 0;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORSTATIC:
    {
        const auto control = reinterpret_cast<HWND>(lp);
        const bool field =
            control == m_note.m_hWnd || control == m_filter.m_hWnd ||
            (control == m_details.m_hWnd && m_page == Page::Bulletin && CanEditAnnouncement());
        ::SetBkColor(reinterpret_cast<HDC>(wp), field ? CardColor() : Theme::Drawer);
        ::SetTextColor(reinterpret_cast<HDC>(wp), Theme::Ink);
        return reinterpret_cast<LRESULT>((field ? m_fieldBrush : m_listBrush).GetSafeHandle());
    }
    case WM_MEASUREITEM:
        reinterpret_cast<MEASUREITEMSTRUCT*>(lp)->itemHeight = ChatPx(58);
        return TRUE;
    case WM_DRAWITEM:
        Draw(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT:
    {
        CPaintDC dc(this);
        CRect r;
        GetClientRect(r);
        CMemDC buffer(dc, r);
        Paint(buffer.GetDC(), r);
        return 0;
    }
    }
    return CWnd::WindowProc(msg, wp, lp);
}

void CMainDlg::CRoomDrawer::Paint(CDC& dc, CRect area)
{
    const int saved = dc.SaveDC();
    dc.FillSolidRect(area, Theme::Selected);
    area.DeflateRect(1, 1);
    Theme::Round(dc, area, 9, Theme::Drawer);
    auto& owner = *m_owner;
    if (m_page == Page::Overview)
    {
        if (!owner.SingleDirect())
            Theme::Round(dc, m_grid, 9, CardColor());
        if (owner.m_room.type != Channel::TYPE_DIRECT)
        {
            auto label = [&](CRect box, LPCWSTR title) {
                box.bottom = box.top;
                box.top -= ChatPx(28);
                box.left += ChatPx(13);
                TextLine(dc, owner.m_labelFont, title, box, Theme::Secondary);
            };
            label(m_announcement, L"群公告");
            label(m_nickname, L"我的本群昵称");
            label(m_noteBox, L"群聊备注（仅本机）");
            Theme::Round(dc, m_nickname, 9, CardColor());
            Theme::Round(dc, m_noteBox, 9, CardColor());
            auto nick = m_nickname;
            nick.DeflateRect(ChatPx(13), 0);
            TextLine(dc, owner.m_labelFont, Name(owner.m_self), nick, Theme::Ink);
        }
    }
    else if (m_page == Page::Bulletin && CanEditAnnouncement())
    {
        Theme::Round(dc, m_announcement, 9, CardColor());
        auto hint = m_announcement;
        hint.top = hint.bottom;
        hint.bottom += ChatPx(40);
        const bool failed = !m_announcementError.empty();
        TextLine(
            dc, owner.m_smallFont, failed ? m_announcementError : L"所有群成员可见，留空保存可清除公告。", hint,
            failed ? Theme::Accent : Theme::Secondary);
    }
    else if (m_page == Page::Roster || m_page == Page::Invite)
    {
        Theme::Round(dc, m_searchBox, 9, CardColor());
        const int x = m_searchBox.left + ChatPx(8), y = m_searchBox.top + ChatPx(8);
        Theme::Symbol(
            dc, {x, y, x + ChatPx(16), y + ChatPx(16)}, m_page == Page::Roster ? IDC_FILTER : IDC_MENTION,
            Theme::Secondary);
        if (m_page == Page::Invite)
        {
            area.DeflateRect(ChatPx(20), 0);
            area.top = m_searchBox.bottom + ChatPx(70);
            dc.SetBkMode(TRANSPARENT);
            dc.SelectObject(&owner.m_labelFont);
            dc.SetTextColor(Theme::Secondary);
            dc.DrawText(
                m_notice.empty() ? L"每次邀请一名成员，用户名可带 @。" : m_notice.c_str(), area,
                DT_WORDBREAK | DT_NOPREFIX);
        }
    }
    dc.RestoreDC(saved);
}

void CMainDlg::CRoomDrawer::Draw(const DRAWITEMSTRUCT& item)
{
    const int id = item.CtlID;
    const bool list = id == IDC_GROUP_LIST;
    if (list && item.itemID >= m_users.size())
        return;
    auto& owner = *m_owner;
    auto& room = owner.m_room;
    const bool enabled = !(item.itemState & ODS_DISABLED);
    const auto fg = enabled ? Theme::Ink : Theme::Secondary;
    const bool selected = (item.itemState & ODS_SELECTED) != 0;
    const CRect r(item.rcItem);
    if (r.IsRectEmpty())
        return;
    auto* target = CDC::FromHandle(item.hDC);
    CMemDC buffer(*target, r);
    auto& dc = buffer.GetDC();
    const int save = dc.SaveDC();
    const int mid = r.CenterPoint().y;
    auto avatar = [&](const std::string& key, const std::wstring& name, int x, int y, int radius) {
        CRect box(x - radius, y - radius, x + radius, y + radius);
        if (!key.empty())
            if (auto pixels = owner.m_view.FindAvatar(key))
            {
                Theme::Avatar(dc, box, *pixels);
                return;
            }
        Theme::Round(dc, box, radius, Theme::AvatarColor(key.empty() ? room.roomId : key));
        if (!name.empty())
            TextLine(
                dc, owner.m_labelFont, name.substr(0, IS_HIGH_SURROGATE(name.front()) ? 2 : 1), box, RGB(255, 255, 255),
                DT_CENTER);
    };
    auto arrow = [&] {
        const int x = r.right - ChatPx(16);
        Theme::Symbol(dc, {x - 8, mid - 8, x + 8, mid + 8}, IDC_CURRENT_CHANNEL, Theme::Secondary);
    };
    const auto bg = selected ? Theme::Selected : CardColor();
    const int inset = ChatPx(13);
    const int radius = ChatPx(16);
    dc.FillSolidRect(r, Theme::Drawer);
    if (list)
    {
        const auto& user = m_users[item.itemID];
        const bool hot = m_hot == static_cast<int>(item.itemID);
        if (hot || selected)
        {
            CRect bar = r;
            bar.DeflateRect(0, 2);
            Theme::Round(dc, bar, 7, hot ? Theme::Panel : Theme::Selected);
        }
        avatar(user.userId, Name(user), ChatPx(30), mid, ChatPx(20));
        const bool me = user.userId == owner.m_self.userId;
        const bool creator = m_info.IsCreator(user);
        const int x = ChatPx(59), end = r.right - (creator || me ? ChatPx(68) : inset);
        TextLine(dc, owner.m_labelFont, Name(user), {x, mid - ChatPx(21), end, mid + 1}, Theme::Ink);
        TextLine(
            dc, owner.m_smallFont, Utf8ToWide("@" + user.username), {x, mid + 1, end, mid + ChatPx(20)},
            Theme::Secondary);
        if (creator || me)
        {
            const int w = ChatPx(creator ? 49 : 28);
            CRect chip(r.right - w - inset, mid - ChatPx(9), r.right - inset, mid + ChatPx(9));
            Theme::Round(dc, chip, 5, creator ? (Theme::Dark ? RGB(83, 62, 45) : RGB(255, 239, 217)) : Theme::Self);
            TextLine(
                dc, owner.m_smallFont, creator ? L"创建者" : L"我", chip,
                creator ? (Theme::Dark ? RGB(255, 168, 90) : RGB(147, 77, 10)) : Theme::SelfInk, DT_CENTER);
        }
    }
    else if (id == Back)
    {
        const auto title =
            m_page == Page::Roster   ? (L"群聊成员  " + Count(true))
            : m_page == Page::Invite ? L"邀请成员"
            : m_page == Page::Bulletin
                ? L"群公告"
                : L"会话资料";
        Theme::Icon(dc, {0, 0, ChatPx(15), r.bottom}, L'\uf053', Theme::Ink);
        TextLine(dc, owner.m_chatTitle, title, {ChatPx(22), 0, r.right, r.bottom}, fg);
    }
    else if (id == Members)
    {
        dc.FillSolidRect(r, bg);
        TextLine(dc, owner.m_labelFont, L"群聊成员", {inset, 0, r.right / 2, r.bottom}, Theme::Ink);
        TextLine(
            dc, owner.m_smallFont, L"查看" + Count() + L"群成员", {ChatPx(88), 0, r.right - ChatPx(24), r.bottom},
            Theme::Secondary, DT_RIGHT);
        arrow();
    }
    else if (id >= Tile && id < Announcement)
    {
        const int index = id - Tile, x = r.Width() / 2;
        dc.FillSolidRect(r, CardColor());
        if (selected || index == m_hot)
            Theme::Round(dc, r, 7, Theme::Selected);
        const bool add = index == m_tiles - 1 && room.type != Channel::TYPE_DIRECT;
        const int y = mid - ChatPx(9);
        if (add)
        {
            Theme::Round(
                dc, {x - radius, y - radius, x + radius, y + radius}, radius,
                Theme::Dark ? RGB(57, 57, 57) : Theme::Border);
            const int size = ChatPx(10);
            Theme::Symbol(dc, {x - size, y - size, x + size, y + size}, IDC_ADD_ROOM, fg);
        }
        else if (index < static_cast<int>(m_preview.size()))
            avatar(m_preview[index].userId, Name(m_preview[index]), x, y, radius);
        CString label;
        Row(id).GetWindowText(label);
        TextLine(
            dc, owner.m_smallFont, label.GetString(), {2, y + radius + 1, r.right - 2, r.bottom - 1}, Theme::Secondary,
            DT_CENTER);
    }
    else if (id == Identity || id == Share)
    {
        Theme::Round(dc, r, 9, bg);
        if (!owner.SingleDirect())
            dc.FillSolidRect(id == Share ? 0 : r.right - 10, 0, 10, r.Height(), bg);
        if (id == Identity)
        {
            const auto name = Utf8ToWide(room.DisplayName());
            const int x = ChatPx(59), end = r.right - (owner.SingleDirect() ? ChatPx(25) : 4);
            avatar(owner.SingleDirect() ? room.peerId : "", name, ChatPx(29), mid, ChatPx(20));
            TextLine(dc, owner.m_labelFont, name, {x, mid - ChatPx(21), end, mid}, fg);
            TextLine(
                dc, owner.m_smallFont,
                Utf8ToWide(owner.SingleDirect() && !room.peerUsername.empty() ? "@" + room.peerUsername : room.roomId),
                {x, mid, end, mid + ChatPx(20)}, Theme::Secondary);
            if (owner.SingleDirect())
                arrow();
        }
        else
        {
            CRect pill(2, mid - ChatPx(13), r.right - ChatPx(9), mid + ChatPx(13));
            Theme::Round(dc, pill, 9, Theme::Dark ? RGB(79, 79, 79) : Theme::Border);
            pill.DeflateRect(1, 1);
            Theme::Round(dc, pill, 8, bg);
            TextLine(dc, owner.m_smallFont, L"复制", pill, fg, DT_CENTER);
        }
    }
    else if (id == More || id == Submit)
    {
        Theme::Round(dc, r, 8, id == Submit && enabled ? Theme::Primary : bg);
        CString caption;
        Row(id).GetWindowText(caption);
        TextLine(
            dc, owner.m_labelFont, caption.GetString(), r, id == Submit && enabled ? RGB(255, 255, 255) : fg,
            DT_CENTER);
    }
    else
    {
        Theme::Round(dc, r, 9, bg);
        const bool first = id == PinRoom || id == Files;
        if (first || id == QuietRoom || id == Export)
        {
            dc.FillSolidRect(0, first ? r.bottom - 10 : 0, r.Width(), 10, bg);
            if (first)
                dc.FillSolidRect(inset, r.bottom - 1, r.Width() - 2 * inset, 1, Theme::Border);
        }
        const bool toggle = id == PinRoom || id == QuietRoom || id == QuietUser;
        CString label;
        Row(id).GetWindowText(label);
        if (id == Announcement)
        {
            label = m_info.announcement.empty()
                        ? (m_info.success ? L"暂无公告" : L"查看群公告")
                        : Utf8ToWide(m_info.announcement).c_str();
            label.Replace(L"\r", L"");
            label.Replace(L"\n", L" ");
        }
        TextLine(dc, owner.m_labelFont, label.GetString(), {inset, 0, r.right - (toggle ? 56 : 30), r.bottom}, fg);
        if (toggle)
        {
            const bool checked = Row(id).GetCheck() == BST_CHECKED;
            const int x = r.right - 46;
            Theme::Round(
                dc, {x, mid - 9, x + 32, mid + 9}, 9,
                checked       ? Theme::Primary
                : Theme::Dark ? RGB(86, 86, 86)
                              : RGB(185, 192, 202));
            const int thumb = x + (checked ? 16 : 2);
            Theme::Round(dc, {thumb, mid - 7, thumb + 14, mid + 7}, 7, RGB(255, 255, 255));
        }
        else
            arrow();
    }
    if (!list && (item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT))
        dc.FillSolidRect(2, mid - 9, 2, 18, Theme::Accent);
    dc.RestoreDC(save);
}
