#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include <algorithm>

namespace
{
CRect Box(const ChatBox& b)
{
    return {b.x, b.y, b.x + b.width, b.y + b.height};
}

CRect SearchBox(const ChatBox& b, bool local)
{
    auto r = Box(b);
    const int gap = Theme::ChatPx(12);
    r.DeflateRect(gap, gap, local ? Theme::ChatPx(50) : 208, gap);
    return r;
}

// 系统提示文字在深灰底上对比度过低。无焦点且内容为空时补画提示，不写入输入值。
LRESULT CALLBACK SearchCue(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR key, DWORD_PTR)
{
    if (msg == WM_NCDESTROY)
        ::RemoveWindowSubclass(hwnd, SearchCue, key);
    const auto result = ::DefSubclassProc(hwnd, msg, wp, lp);
    if (msg == WM_PAINT && Theme::Dark && ::GetFocus() != hwnd && !::GetWindowTextLength(hwnd))
    {
        CClientDC dc(CWnd::FromHandle(hwnd));
        CRect area;
        ::GetClientRect(hwnd, area);
        const auto saved = dc.SaveDC();
        dc.FillSolidRect(area, Theme::Panel);
        dc.SelectObject(CWnd::FromHandle(hwnd)->GetFont());
        dc.SetTextColor(Theme::Secondary);
        dc.SetBkMode(TRANSPARENT);
        dc.DrawText(
            ::GetDlgCtrlID(hwnd) == IDC_FILTER ? L"搜索" : L"搜索聊天记录", area,
            DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        dc.RestoreDC(saved);
    }
    return result;
}

bool IsCaptionButton(int id)
{
    return id == IDC_PROFILE || (id >= IDC_THEME && id <= IDC_CLOSE_WINDOW);
}
}

void CMainDlg::CreateShellFonts()
{
    LOGFONT font{};
    for (auto* face : {&m_editFont, &m_labelFont, &m_smallFont, &m_chatTitle})
        face->DeleteObject();
    if (auto base = Theme::GetBodyFont())
        base->GetLogFont(&font);
    font.lfHeight = -Theme::ChatPx(15);
    m_editFont.CreateFontIndirect(&font);
    font.lfHeight = -Theme::ChatPx(14);
    m_labelFont.CreateFontIndirect(&font);
    font.lfHeight = -Theme::ChatPx(11);
    m_smallFont.CreateFontIndirect(&font);
    font.lfHeight = -Theme::ChatPx(16);
    font.lfWeight = FW_SEMIBOLD;
    m_chatTitle.CreateFontIndirect(&font);
    if (m_drawer.GetSafeHwnd())
        for (int id : {IDC_ROOM_NOTE, IDC_GROUP_FILTER, IDC_GROUP_DETAILS})
            m_drawer.GetDlgItem(id)->SetFont(&m_labelFont);
}

void CMainDlg::SetupShell()
{
    m_formulaPreview.CreateEx(
        0, AfxRegisterWndClass(0, ::LoadCursor(nullptr, IDC_ARROW)), L"公式预览", WS_CHILD | WS_CLIPSIBLINGS,
        CRect(0, 0, 1, 1), this, IDC_FORMULA_PREVIEW);
    m_tooltips.Create(this, TTS_ALWAYSTIP | TTS_NOPREFIX);
    m_tooltips.SetDelayTime(TTDT_INITIAL, 380);
    for (auto child = GetWindow(GW_CHILD); child; child = child->GetNextWindow())
    {
        const int id = child->GetDlgCtrlID();
        child->ModifyStyle(0, WS_CLIPSIBLINGS);
        if (id == IDC_FILTER || id == IDC_COMPOSE || id == IDC_SEARCH_TERM || id == IDC_CHANNEL_LIST)
        {
            child->ModifyStyle(WS_BORDER, 0);
            child->ModifyStyleEx(WS_EX_CLIENTEDGE | WS_EX_STATICEDGE, 0, SWP_FRAMECHANGED);
        }
        if (id == IDC_FILTER || id == IDC_SEARCH_TERM)
            ::SetWindowSubclass(child->m_hWnd, SearchCue, 1, 0);
        wchar_t type[32]{};
        ::GetClassName(child->m_hWnd, type, _countof(type));
        if (!_wcsicmp(type, L"Button"))
        {
            CString label;
            child->GetWindowText(label);
            if (id == IDC_LATEST)
                label = L"回到最新";
            if (id == IDC_ATTACH)
                label = L"发送文件";
            if (id == IDC_CATALOG)
                label = L"频道目录 / 返回会话";
            if (id == IDC_SEND)
                label = L"Enter 发送，Shift + Enter 换行";
            m_tooltips.AddTool(child, label);
        }
    }
    m_tooltips.AddTool(GetDlgItem(IDC_FILTER), L"搜索会话，或输入用户名发起私聊");
    m_tooltips.AddTool(GetDlgItem(IDC_CURRENT_CHANNEL), L"会话设置");
    m_tooltips.Activate(TRUE);
}

void CMainDlg::OnNcCalcSize(BOOL calculate, NCCALCSIZE_PARAMS* params)
{
    if (!m_ready)
        return CDialogEx::OnNcCalcSize(calculate, params);
    // 保留系统窗口样式及拖动行为；最大化时裁掉系统放在工作区外的缩放边框。
    if (IsZoomed())
    {
        MONITORINFO monitor{sizeof(monitor)};
        if (::GetMonitorInfo(::MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), &monitor))
            ::IntersectRect(&params->rgrc[0], &params->rgrc[0], &monitor.rcWork);
    }
}

LRESULT CMainDlg::OnNcHitTest(CPoint point)
{
    if (!m_ready)
        return CDialogEx::OnNcHitTest(point);
    ScreenToClient(&point);
    CRect r;
    GetClientRect(r);
    if (!IsZoomed())
    {
        const bool left = point.x < 5, right = point.x >= r.right - 5;
        if (point.y < 5)
            return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
        if (point.y >= r.bottom - 5)
            return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
        if (left)
            return HTLEFT;
        if (right)
            return HTRIGHT;
    }
    if (point.y < m_layout.caption.height)
    {
        const auto child = ChildWindowFromPoint(point, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
        if (!child || child == this || child->GetDlgCtrlID() == IDC_CONNECTION)
            return HTCAPTION;
    }
    return HTCLIENT;
}

CMainDlg::PaneState CMainDlg::Panes() const
{
    const auto& id = m_room.roomId;
    const bool chat = !id.empty();
    const auto draft = m_drafts.find(id);
    const auto failed = m_failed.find(id);
    return {
        chat,
        chat && !m_context && (m_searchBar || m_search),
        m_search,
        chat && !m_search && failed != m_failed.end() && !failed->second.empty(),
        chat && !m_search && draft != m_drafts.end() && !draft->second.mode.empty(),
        chat && SingleDirect(),
        chat && !m_search && !m_denied && !m_room.encrypted};
}

void CMainDlg::ToggleMini()
{
    CloseMembers();
    ShowDrawer(false);
    m_emojiPicker.Close();
    if (m_mini)
    {
        m_mini = false;
        SetWindowPlacement(&m_beforeMini);
    }
    else
    {
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetWindowPlacement(&m_beforeMini) ||
            !::GetMonitorInfo(::MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), &monitor))
            return;
        m_mini = true;
        if (IsZoomed())
            ShowWindow(SW_RESTORE);
        const CRect work(monitor.rcWork);
        const int w = (std::min)(Theme::ChatPx(476), work.Width());
        const int h = (std::min)(Theme::ChatPx(598), work.Height());
        SetWindowPos(nullptr, work.right - w, work.bottom - h, w, h, SWP_NOZORDER);
    }
    m_tooltips.UpdateTipText(m_mini ? L"还原窗口" : L"最大化或还原", GetDlgItem(IDC_MAXIMIZE));
    Layout();
}

void CMainDlg::Layout()
{
    CRect rc;
    GetClientRect(&rc);
    if (rc.Width() < (m_mini ? 430 : 550) || rc.Height() < 300)
        return;
    m_panes = Panes();
    const auto [room, find, results, retry, mode, singleDirect, writable] = m_panes;
    const bool editing = room && !results;
    m_layout = ArrangeChat(rc.Width(), rc.Height(), room, results, Theme::ChatPx(96), m_mini);
    const bool showList = !m_mini || !room;
    const auto& layout = m_layout;
    const int right = rc.right;
    // 等所有子控件就位再统一刷新，避免缩放时旧位置的内容残留。
    const auto place = [this](int id, int x, int y, int w, int h, bool visible = true) {
        auto child = GetDlgItem(id);
        if (!child)
            return;
        child->SetWindowPos(
            nullptr, x, y, (std::max)(1, w), (std::max)(1, h),
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    };
    const auto rail = Box(layout.rail);
    const int cap = layout.caption.height / 2;
    place(
        IDC_PROFILE, rail.right + 7, cap - 17,
        m_mini ? (std::min)(right - 300 - rail.right, 148L) : (std::min)(right - 620, 262), 34);
    place(IDC_CONNECTION, right - 375, cap - 15, 175, 30, !m_mini);
    place(IDC_THEME, right - 189, cap - 16, 32, 32);
    place(IDC_MINIMIZE, right - 137, cap - 16, 44, 32);
    place(IDC_MAXIMIZE, right - 93, cap - 16, 44, 32);
    place(IDC_CLOSE_WINDOW, right - 49, cap - 16, 44, 32);
    const int nav = rail.CenterPoint().x - 19;
    int y = rail.top + rail.Width() / 2 - 19;
    for (int id : {IDC_CHATS, IDC_CONTACTS, IDC_GROUPED, IDC_CATALOG})
    {
        place(id, nav, y, 38, 38);
        y += Theme::ChatPx(40);
    }
    place(IDC_SERVER, nav, rail.bottom - 88, 38, 38);
    place(IDC_DIAGNOSTICS, nav, rail.bottom - 46, 38, 38);
    const auto filter = SearchBox(layout.filter, true);
    place(
        IDC_FILTER, filter.left + 30, filter.CenterPoint().y - Theme::ChatPx(9), filter.Width() - 57, Theme::ChatPx(19),
        showList);
    place(
        IDC_CLEAR_FILTER, filter.right - 26, filter.CenterPoint().y - 12, 24, 24,
        showList && !Text(IDC_FILTER).empty());
    place(IDC_ADD_ROOM, filter.right + 8, filter.top, filter.Height(), filter.Height(), showList);
    place(IDC_DIRECT, 0, 0, 1, 1, false);
    place(IDC_CREATE_GROUP, 0, 0, 1, 1, false);
    const auto& rooms = layout.rooms;
    place(IDC_CHANNEL_LIST, rooms.x, rooms.y, rooms.width, rooms.height, showList);
    const auto head = Box(layout.heading);
    const int x = head.left, end = head.right;
    int icon = end - 12;
    for (int id : {IDC_ROOM_DRAWER, IDC_ROOM_INFO, IDC_ROOM_FILES, IDC_TOGGLE_SEARCH})
    {
        const bool visible = room && !find && !m_context && (id != IDC_ROOM_INFO || singleDirect);
        if (visible)
            icon -= Theme::ChatPx(35);
        place(id, icon, head.CenterPoint().y - 17, 34, 34, visible);
    }
    const int titleLeft = x + Theme::ChatPx(17);
    const int contextReloadWidth = Theme::ChatPx(76), contextBackWidth = Theme::ChatPx(112);
    const int contextReloadLeft = end - Theme::ChatPx(10) - contextReloadWidth;
    const int contextBackLeft = contextReloadLeft - Theme::ChatPx(8) - contextBackWidth;
    place(
        IDC_CURRENT_CHANNEL, titleLeft, head.CenterPoint().y - 21,
        (m_context ? contextBackLeft - Theme::ChatPx(8) : icon - Theme::ChatPx(12)) - titleLeft, 42, room && !find);
    const auto term = SearchBox(layout.heading, false);
    place(
        IDC_SEARCH_TERM, term.left + 30, term.CenterPoint().y - Theme::ChatPx(9), term.Width() - 38, Theme::ChatPx(19),
        find);
    place(IDC_SEARCH, end - 201, head.CenterPoint().y - 15, 48, 30, find);
    place(IDC_LOCAL_SEARCH, end - 148, head.CenterPoint().y - 15, 48, 30, find);
    place(IDC_NEXT_PAGE, end - 95, head.CenterPoint().y - 15, 48, 30, find);
    place(IDC_RETURN_CHAT, end - 42, head.CenterPoint().y - 15, 30, 30, find);
    place(IDC_CONTEXT_BACK, contextBackLeft, head.CenterPoint().y - 15, contextBackWidth, 30, room && m_context);
    place(IDC_CONTEXT_RELOAD, contextReloadLeft, head.CenterPoint().y - 15, contextReloadWidth, 30, room && m_context);

    const auto& messages = layout.messages;
    const int preview = writable ? m_formulaPreview.Measure(messages.width, messages.height / 2) : 0;
    const int editTop = Theme::ChatPx(41), editBottom = 48;
    if (preview)
    {
        // 在小窗口也尽量同时显示上下两行定界符和正文，保留至少一行消息的阅读空间。
        const int needed = editTop + Theme::ChatPx(64) + editBottom - layout.editor.height;
        const int spare = messages.height - preview - Theme::ChatPx(80);
        const int extra = (std::max)(0, (std::min)(needed, spare));
        m_layout.messages.height -= extra;
        m_layout.editor.y -= extra;
        m_layout.editor.height += extra;
    }
    place(
        IDC_MESSAGE_LIST, messages.x, messages.y, messages.width, messages.height - (room ? preview : 29),
        !m_mini || room);
    place(
        IDC_FORMULA_PREVIEW, messages.x, messages.y + messages.height - preview, messages.width, preview, preview > 0);
    const auto editor = Box(layout.editor);
    const int bottom = editor.bottom;
    int tool = x + 13;
    for (int id : {IDC_EMOJI, IDC_ATTACH, IDC_IMAGE_PICK, IDC_MENTION})
    {
        place(id, tool, editor.top + Theme::ChatPx(8), 32, 31, editing);
        tool += Theme::ChatPx(34);
    }
    place(IDC_LATEST, end - 45, editor.top + Theme::ChatPx(8), 32, 31, editing);
    place(IDC_CANCEL_MODE, end - 81, editor.top + Theme::ChatPx(8), 32, 31, mode);
    place(
        IDC_MODE, editing ? tool + 6 : x + 16, editor.top + (editing ? Theme::ChatPx(13) : 5),
        editing ? end - tool - 93 : end - x - 30, 20, room);
    place(IDC_COMPOSE, x + 20, editor.top + editTop, end - x - 31, editor.Height() - editTop - editBottom, editing);
    if (m_mini && !room)
        place(IDC_MAIN_STATUS, rooms.x + 12, rooms.y + rooms.height + 3, rooms.width - 24, 20);
    else
        place(
            IDC_MAIN_STATUS, x + 18, bottom - (editing ? 32 : 24), end - x - (editing ? (retry ? 244 : 142) : 36), 20);
    place(IDC_RETRY, end - 205, bottom - 40, 92, 30, retry);
    place(IDC_SEND, end - 105, bottom - 40, 88, 30, editing);
    CRect list;
    m_list.GetClientRect(&list);
    const int columnWidth = (std::max)(1, list.Width() - 1);
    if (m_list.GetColumnWidth(0) != columnWidth)
        m_list.SetColumnWidth(0, columnWidth);
    if (m_members.IsWindowVisible())
        PositionMembers();
    if (m_drawer.IsOpen())
        m_drawer.Arrange();
    RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

BOOL CMainDlg::OnEraseBkgnd(CDC*)
{
    return TRUE;
}

void CMainDlg::OnPaint()
{
    CPaintDC dc(this);
    CRect client;
    GetClientRect(client);
    dc.FillSolidRect(client, Theme::Caption);
    if (!m_ready)
        return;
    const auto& l = m_layout;
    const auto rail = Box(l.rail);
    const auto head = Box(l.heading);
    const auto editor = Box(l.editor);
    CRect body(rail.left, rail.top, head.right, editor.bottom);
    Theme::Round(dc, body, 8, Theme::Surface);
    dc.FillSolidRect(l.filter.x - 1, body.top, 1, body.Height(), Theme::Border);
    if (!m_mini)
        dc.FillSolidRect(l.heading.x - 1, body.top, 1, body.Height(), Theme::Border);
    const int middle = l.caption.height / 2;
    const int logo = rail.CenterPoint().x;
    Theme::Symbol(dc, CRect(logo - 11, middle - 11, logo + 11, middle + 11), IDC_CHATS, Theme::Secondary);
    dc.FillSolidRect(client.right - 147, middle - 8, 1, 16, Theme::Border);
    auto search = [&](const ChatBox& b, bool local) {
        auto rect = SearchBox(b, local);
        Theme::Round(dc, rect, 8, Theme::Panel);
        Theme::Symbol(
            dc, CRect(rect.left + 8, rect.CenterPoint().y - 8, rect.left + 24, rect.CenterPoint().y + 8), IDC_FILTER,
            Theme::Secondary);
    };
    if (!m_mini || m_room.roomId.empty())
        search(l.filter, true);
    if (!head.IsRectEmpty())
    {
        dc.FillSolidRect(head.left, head.bottom - 1, head.Width(), 1, Theme::Border);
        dc.FillSolidRect(editor.left, editor.top, editor.Width(), 1, Theme::Border);
        if (!m_context && (m_searchBar || m_search))
            search(l.heading, false);
    }
}

HBRUSH CMainDlg::OnCtlColor(CDC* dc, CWnd* wnd, UINT type)
{
    auto fallback = CDialogEx::OnCtlColor(dc, wnd, type);
    if (!wnd || !m_ready)
        return fallback;
    const int id = wnd->GetDlgCtrlID();
    if (id == IDC_FILTER || id == IDC_SEARCH_TERM)
    {
        dc->SetTextColor(Theme::Ink);
        dc->SetBkColor(Theme::Panel);
        return m_searchBrush;
    }
    if (id == IDC_CONNECTION)
    {
        dc->SetBkColor(Theme::Caption);
        dc->SetTextColor(Theme::Secondary);
        return m_captionBrush;
    }
    if (type == CTLCOLOR_STATIC || id == IDC_COMPOSE)
    {
        dc->SetBkColor(Theme::Surface);
        auto color = id == IDC_CURRENT_CHANNEL || id == IDC_COMPOSE ? Theme::Ink : Theme::Secondary;
        if (id == IDC_MAIN_STATUS && m_error)
            color = Theme::Dark ? RGB(255, 138, 138) : RGB(183, 45, 49);
        if (id == IDC_MODE && m_unseen)
            color = Theme::Accent;
        dc->SetTextColor(color);
        return m_editorBrush;
    }
    return Theme::ControlColor(dc, type, fallback);
}

void CMainDlg::OnDrawButton(UINT id, NMHDR* header, LRESULT* result)
{
    const auto& draw = *reinterpret_cast<NMCUSTOMDRAW*>(header);
    if (id == IDC_SEND || id == IDC_SEARCH || id == IDC_LOCAL_SEARCH || id == IDC_NEXT_PAGE || id == IDC_RETRY ||
        id == IDC_CONTEXT_BACK || id == IDC_CONTEXT_RELOAD)
    {
        *result = Theme::DrawButton(draw);
        return;
    }
    *result = CDRF_DODEFAULT;
    if (draw.dwDrawStage != CDDS_PREPAINT)
        return;
    *result = CDRF_SKIPDEFAULT;
    auto dc = CDC::FromHandle(draw.hdc);
    const int saved = dc->SaveDC();
    CRect r(draw.rc);
    const bool hot = !!(draw.uItemState & (CDIS_HOT | CDIS_SELECTED));
    const bool active =
        id == static_cast<UINT>(m_browsing ? IDC_CATALOG : m_section) || (id == IDC_ROOM_DRAWER && m_drawer.IsOpen()) ||
        (id == IDC_LATEST && m_unseen);
    dc->FillSolidRect(r, IsCaptionButton(id) ? Theme::Caption : id == IDC_CLEAR_FILTER ? Theme::Panel : Theme::Surface);
    const bool enabled = !!::IsWindowEnabled(draw.hdr.hwndFrom);
    if (hot || id == IDC_ADD_ROOM)
        Theme::Round(
            draw.hdc, r, 7, hot ? (id == IDC_CLOSE_WINDOW ? RGB(198, 47, 57) : Theme::Selected) : Theme::Panel);
    if (id == IDC_PROFILE)
    {
        CRect avatar(6, 2, 36, 32);
        if (auto image = m_view.FindAvatar(m_self.userId))
            Theme::Avatar(draw.hdc, avatar, *image);
        else
        {
            Theme::Round(draw.hdc, avatar, 13, Theme::AvatarColor(m_self.username));
            Theme::Symbol(draw.hdc, CRect(11, 8, 27, 24), IDC_CONTACTS, RGB(255, 255, 255));
        }
        dc->SetBkMode(TRANSPARENT);
        dc->SetTextColor(Theme::Ink);
        auto name = Utf8ToWide(m_self.displayName.empty() ? m_self.username : m_self.displayName);
        CRect text(43, 0, r.right - 8, r.bottom);
        constexpr UINT flags = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX;
        dc->SelectObject(&m_labelFont);
        dc->DrawText(name.c_str(), -1, text, flags);
        text.left += dc->GetTextExtent(name.c_str()).cx + 10;
        if (text.Width() > 32)
        {
            dc->SelectObject(&m_smallFont);
            dc->SetTextColor(Theme::Secondary);
            const auto signature = Utf8ToWide(m_self.statusText.empty() ? m_api->GetServerUrl() : m_self.statusText);
            dc->DrawText(signature.c_str(), -1, text, flags);
        }
    }
    else
    {
        const auto fg =
            !enabled                          ? (Theme::Dark ? RGB(90, 90, 90) : RGB(179, 184, 190))
            : (hot && id == IDC_CLOSE_WINDOW) ? RGB(255, 255, 255)
            : active                          ? Theme::Accent
            : hot                             ? Theme::Ink
                                              : (Theme::Dark ? RGB(193, 193, 193) : RGB(86, 95, 109));
        int side =
            r.Width() == 38 ? Theme::ChatPx(20)
            : IsCaptionButton(id) || id == IDC_CLEAR_FILTER
                ? 17
                : Theme::ChatPx(18);
        auto center = r.CenterPoint();
        CRect icon(center.x - side / 2, center.y - side / 2, center.x + side / 2, center.y + side / 2);
        Theme::Symbol(
            draw.hdc, icon, id, fg,
            (id == IDC_MAXIMIZE && (IsZoomed() || m_mini)) || (id == IDC_ROOM_INFO && SingleDirect()));
        if ((id == IDC_CHATS &&
             std::any_of(m_rooms.begin(), m_rooms.end(), [](const Channel& c) { return c.userMentions > 0; })) ||
            (id == IDC_LATEST && m_unseen))
            Theme::Round(
                draw.hdc, CRect(icon.right - 3, icon.top - 3, icon.right + 5, icon.top + 5), 4, RGB(255, 83, 47));
    }
    if ((draw.uItemState & CDIS_FOCUS) && !(::SendMessage(draw.hdr.hwndFrom, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS))
    {
        dc->FillSolidRect(r.CenterPoint().x - 5, r.bottom - 2, 10, 2, Theme::Accent);
    }
    dc->RestoreDC(saved);
}

bool CMainDlg::SingleDirect() const
{
    return m_room.type == Channel::TYPE_DIRECT && m_room.usernames.size() <= 2;
}

void CMainDlg::OnRoomTitle()
{
    if (m_closing || m_room.roomId.empty() || m_denied || m_context)
        return;
    if (!SingleDirect())
        return ShowDrawer(true);
    ShowDrawer(false);
    ShowContactCard();
}

void CMainDlg::OpenSearch()
{
    if (m_context)
        CloseContext();
    ShowDrawer(false);
    if (m_room.roomId.empty())
    {
        GetDlgItem(IDC_FILTER)->SetFocus();
        return;
    }
    m_searchBar = true;
    Layout();
    GetDlgItem(IDC_SEARCH_TERM)->SetFocus();
    SendDlgItemMessage(IDC_SEARCH_TERM, EM_SETSEL, 0, -1);
}

void CMainDlg::SelectSection(int id)
{
    ++m_catalogRequest;
    m_catalogLoading = m_browsing = false;
    m_section = id;
    Set(IDC_CATALOG, L"频道目录");
    Set(IDC_FILTER, L"");
    m_filteredCollapse.clear();
    ShowRooms({}, true);
    if (!m_list.GetChannelCount())
        Status(id == IDC_CONTACTS ? L"暂无私聊，可通过搜索框旁的 + 发起私聊" : L"暂无会话");
    else
        Status(L"");
}

void CMainDlg::PickNewRoom()
{
    CMenu menu;
    menu.CreatePopupMenu();
    menu.AppendMenu(MF_STRING, IDC_DIRECT, L"发起私聊");
    menu.AppendMenu(MF_STRING, IDC_CREATE_GROUP, L"新建群聊…");
    CRect button;
    GetDlgItem(IDC_ADD_ROOM)->GetWindowRect(button);
    auto cmd =
        menu.TrackPopupMenu(TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTALIGN, button.right, button.bottom + 4, this);
    if (cmd && !m_closing)
        OnButton(cmd);
}

void CMainDlg::Pin(const std::string& id)
{
    if (id.empty())
        return;
    auto& pins = m_preferences.pinnedRooms;
    const bool pin = !pins.erase(id);
    if (pin)
        pins.insert(id);
    ShowRooms({}, pin);
    Status(pin ? L"会话已置顶，可在全部会话中查看" : L"已取消置顶");
    SavePreferences();
}
