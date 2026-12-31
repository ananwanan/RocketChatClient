#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include <algorithm>
#include <imm.h>

namespace
{
using Theme::ChatPx;
constexpr int SELECTED_LIST = 1090, SELECTION_TITLE = 1091, RETRY_MEMBERS = 1092;
constexpr UINT_PTR SEARCH_TIMER = 1, AVATAR_TIMER = 2;

enum ContactGroup
{
    RECENT,
    PINNED,
    CONTACTS,
    ALL_MEMBERS,
    SEARCH_RESULTS,
    GROUP_COUNT
};

constexpr int DIRECTORY_STATUS = -100;
const wchar_t* GROUPS[] = {L"最近聊天", L"置顶联系人", L"我的联系人", L"所有成员", L"搜索结果"};

std::wstring InviteName(const User& user)
{
    return Utf8ToWide(user.displayName.empty() ? user.username : user.displayName);
}
}

class CMainDlg::CInviteDlg final : public CDialogEx, public std::enable_shared_from_this<CInviteDlg>
{
public:
    explicit CInviteDlg(CMainDlg& owner) : CDialogEx(IDD_INVITE_MEMBERS, &owner), m_owner(owner), m_room(owner.m_room)
    {
    }

    bool Changed() const { return m_added != 0; }

private:
    struct Contact
    {
        User user;
        int group = 0;
        bool directory = false;
    };

    CMainDlg& m_owner;
    const Channel m_room;
    CEdit m_search;

    class PickerList final : public CListBox
    {
    public:
        std::function<void()> toggle;

    private:
        LRESULT WindowProc(UINT msg, WPARAM wp, LPARAM lp) override
        {
            const auto result = CListBox::WindowProc(msg, wp, lp);
            if (msg == WM_LBUTTONUP && IsWindowEnabled())
            {
                BOOL outside = FALSE;
                const int row = ItemFromPoint(CPoint(GET_X_LPARAM(lp), GET_Y_LPARAM(lp)), outside);
                CRect rect;
                if (!outside && GetItemRect(row, rect) != LB_ERR &&
                    rect.PtInRect(CPoint(GET_X_LPARAM(lp), GET_Y_LPARAM(lp))))
                {
                    SetCurSel(row);
                    toggle();
                }
            }
            return result;
        }
    } m_contacts, m_chosen;

    CStatic m_title, m_hint;
    CButton m_ok, m_cancel, m_retry;
    CBrush m_background, m_field;
    std::vector<Contact> m_people;
    std::vector<int> m_rows;
    std::vector<size_t> m_selected;
    std::set<std::string> m_memberIds, m_memberNames, m_readyAvatars;
    bool m_expanded[GROUP_COUNT] = {true, true, true, false, true};
    bool m_directoryFetching = false, m_directoryMore = true;
    int m_directoryOffset = 0;
    std::wstring m_directoryError;
    std::set<std::string> m_directoryIds;
    bool m_loading = true, m_loadFailed = false, m_writing = false, m_cancelRequested = false;
    UINT64 m_searchTicket = 0;
    int m_added = 0;
    CRect m_searchBox;

    bool Open() const
    {
        return GetSafeHwnd() && !m_owner.m_closing && !m_owner.m_denied && m_owner.m_room.roomId == m_room.roomId;
    }

    std::wstring Query() const
    {
        CString text;
        m_search.GetWindowText(text);
        text.Trim();
        if (!text.IsEmpty() && text[0] == L'@')
            text.Delete(0);
        return text.GetString();
    }

    bool Existing(const User& user) const
    {
        return (!user.userId.empty() && (user.userId == m_owner.m_self.userId || m_memberIds.contains(user.userId))) ||
               user.username == m_owner.m_self.username || m_memberNames.contains(user.username);
    }

    size_t AddContact(const User& user, int group)
    {
        for (size_t i = 0; i < m_people.size(); ++i)
            if ((!user.userId.empty() && user.userId == m_people[i].user.userId) ||
                (!user.username.empty() && user.username == m_people[i].user.username))
            {
                if (!user.userId.empty())
                    m_people[i].user = user;
                m_people[i].directory |= group == ALL_MEMBERS;
                return i;
            }
        m_people.push_back({user, group, group == ALL_MEMBERS});
        return m_people.size() - 1;
    }

    void Hint(const std::wstring& text) { m_hint.SetWindowText(text.c_str()); }

    std::wstring DirectoryStatus() const
    {
        if (m_directoryFetching)
            return L"正在加载所有成员…";
        if (!m_directoryError.empty())
            return L"加载失败，点击重试";
        return Query().empty() ? L"暂无成员" : L"没有匹配的成员";
    }

    void LoadDirectory()
    {
        if (m_directoryFetching || !m_directoryMore || !Open())
            return;
        m_directoryFetching = true;
        m_directoryError.clear();
        Rebuild();
        m_owner.m_api->UserDirectory(
            m_directoryOffset, m_owner.Bind([weak = weak_from_this()](CMainDlg& ui, const Api::MemberPage& result) {
                auto page = weak.lock();
                if (!page || !page->Open())
                    return;
                if (result.sessionInvalid)
                    page->EndDialog(IDCANCEL);
                if (ui.Invalid(result.sessionInvalid))
                    return;
                page->m_directoryFetching = false;
                if (!result.success)
                {
                    page->m_directoryError = Utf8ToWide(result.error);
                    if (page->m_directoryError.empty())
                        page->m_directoryError = L"无法读取用户目录";
                }
                else
                {
                    const auto before = page->m_directoryIds.size();
                    for (const auto& user : result.users)
                    {
                        page->m_directoryIds.insert(user.userId);
                        page->AddContact(user, ALL_MEMBERS);
                    }
                    if ((result.more && result.nextOffset <= page->m_directoryOffset) ||
                        (page->m_directoryOffset > 0 && !result.users.empty() && before == page->m_directoryIds.size()))
                        page->m_directoryError = L"服务器重复返回同一页，请重试";
                    else
                    {
                        page->m_directoryOffset = result.nextOffset;
                        page->m_directoryMore = result.more;
                    }
                }
                page->Rebuild();
                if (page->m_directoryError.empty() && page->m_directoryMore)
                    page->LoadDirectory();
            }));
    }

    void RefreshSelection()
    {
        const int top = m_chosen.GetTopIndex(), current = m_chosen.GetCurSel();
        m_chosen.SetRedraw(FALSE);
        m_chosen.ResetContent();
        for (auto index : m_selected)
            m_chosen.AddString((InviteName(m_people[index].user) + L"，点击移除").c_str());
        if (current >= 0 && !m_selected.empty())
            m_chosen.SetCurSel((std::min)(current, static_cast<int>(m_selected.size()) - 1));
        m_chosen.SetTopIndex((std::max)(0, top));
        m_chosen.SetRedraw(TRUE);
        const auto count = m_selected.size();
        m_title.SetWindowText((count ? L"添加成员 · 已选择 " + std::to_wstring(count) + L" 人" : L"添加成员").c_str());
        m_ok.SetWindowText(
            (m_writing ? L"正在添加…"
             : count   ? L"确定 (" + std::to_wstring(count) + L")"
                       : L"确定")
                .c_str());
        m_ok.EnableWindow(count && !m_loading && !m_loadFailed && !m_writing);
        m_search.EnableWindow(!m_writing);
        m_contacts.EnableWindow(!m_writing);
        m_chosen.EnableWindow(!m_writing);
        m_contacts.Invalidate(FALSE);
        m_chosen.Invalidate(FALSE);
    }

    void Rebuild(bool resetTop = false)
    {
        const int top = m_contacts.GetTopIndex();
        const int current = m_contacts.GetCurSel();
        const int row = current >= 0 && current < static_cast<int>(m_rows.size()) ? m_rows[current] : INT_MIN;
        int previousGroup = 0;
        for (int i = 0; i <= current && i < static_cast<int>(m_rows.size()); ++i)
            if (m_rows[i] < 0 && m_rows[i] >= -GROUP_COUNT)
                previousGroup = m_rows[i];
        CString query(Query().c_str());
        query.MakeLower();
        m_contacts.SetRedraw(FALSE);
        m_contacts.ResetContent();
        m_rows.clear();
        for (int group = 0; group < GROUP_COUNT; ++group)
        {
            std::vector<int> matches;
            for (size_t i = 0; i < m_people.size(); ++i)
            {
                if (group == ALL_MEMBERS ? !m_people[i].directory : m_people[i].group != group)
                    continue;
                CString name((InviteName(m_people[i].user) + L" @" + Utf8ToWide(m_people[i].user.username)).c_str());
                name.MakeLower();
                if (query.IsEmpty() || name.Find(query) >= 0)
                    matches.push_back(static_cast<int>(i));
            }
            if (matches.empty() && group != ALL_MEMBERS)
                continue;
            m_rows.push_back(-group - 1);
            m_contacts.AddString(GROUPS[group]);
            if (m_expanded[group] || !query.IsEmpty())
            {
                if (group == ALL_MEMBERS && (m_directoryFetching || !m_directoryError.empty() || matches.empty()))
                {
                    m_rows.push_back(DIRECTORY_STATUS);
                    m_contacts.AddString(DirectoryStatus().c_str());
                }
                for (int index : matches)
                {
                    m_rows.push_back(index);
                    m_contacts.AddString(InviteName(m_people[index].user).c_str());
                }
            }
        }
        if (!resetTop)
        {
            int group = 0;
            for (size_t i = 0; i < m_rows.size(); ++i)
            {
                if (m_rows[i] < 0 && m_rows[i] >= -GROUP_COUNT)
                    group = m_rows[i];
                if (group == previousGroup && m_rows[i] == row)
                {
                    m_contacts.SetCurSel(static_cast<int>(i));
                    break;
                }
            }
            m_contacts.SetTopIndex((std::max)(0, top));
        }
        m_contacts.SetRedraw(TRUE);
        m_contacts.Invalidate(FALSE);
        RefreshSelection();
    }

    void LoadMembers(int offset = 0)
    {
        m_loading = true;
        m_loadFailed = false;
        m_retry.ShowWindow(SW_HIDE);
        Hint(L"正在核对群成员…");
        RefreshSelection();
        m_owner.m_api->Members(
            m_room, "", offset,
            m_owner.Bind([weak = weak_from_this(), offset](CMainDlg& ui, const Api::MemberPage& result) {
                auto page = weak.lock();
                if (!page || !page->Open())
                    return;
                if (result.sessionInvalid)
                    page->EndDialog(IDCANCEL);
                if (ui.Invalid(result.sessionInvalid))
                    return;
                const auto previous = page->m_memberIds.size();
                if (result.success)
                    for (const auto& user : result.users)
                    {
                        if (!user.userId.empty())
                            page->m_memberIds.insert(user.userId);
                        if (!user.username.empty())
                            page->m_memberNames.insert(user.username);
                    }
                std::erase_if(page->m_selected, [&](size_t i) { return page->Existing(page->m_people[i].user); });
                page->m_loading = false;
                if (!result.success ||
                    (result.more && (result.nextOffset <= offset || previous == page->m_memberIds.size())))
                {
                    page->m_loadFailed = true;
                    page->Hint(L"无法核对群成员，请重试。" + Utf8ToWide(result.error));
                    page->m_retry.ShowWindow(SW_SHOW);
                }
                else if (result.more)
                    return page->LoadMembers(result.nextOffset);
                else
                    page->Hint(L"选择联系人；也可搜索完整登录用户名。");
                page->RefreshSelection();
            }));
    }

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        m_background.CreateSolidBrush(Theme::Surface);
        m_field.CreateSolidBrush(Theme::Panel);
        const CRect empty(0, 0, 0, 0);
        const DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP;
        m_search.Create(style | ES_AUTOHSCROLL, empty, this, IDC_GROUP_FILTER);
        m_search.SetLimitText(256);
        m_search.SetCueBanner(L"搜索", TRUE);
        const DWORD listStyle =
            style | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS;
        m_contacts.Create(listStyle, empty, this, IDC_GROUP_LIST);
        m_chosen.Create(listStyle, empty, this, SELECTED_LIST);
        m_contacts.toggle = [this] {
            Toggle(false);
        };
        m_chosen.toggle = [this] {
            Toggle(true);
        };
        m_title.Create(L"添加成员", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, empty, this, SELECTION_TITLE);
        m_hint.Create(L"", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, empty, this, IDC_GROUP_HINT);
        m_ok.Create(L"确定", style | BS_OWNERDRAW, empty, this, IDOK);
        m_cancel.Create(L"取消", style | BS_OWNERDRAW, empty, this, IDCANCEL);
        m_retry.Create(L"重试", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, empty, this, RETRY_MEMBERS);
        for (CWnd* child = GetWindow(GW_CHILD); child; child = child->GetNextWindow())
            child->SetFont(&m_owner.m_labelFont);
        for (auto* list : {&m_contacts, &m_chosen})
        {
            list->SetItemHeight(0, ChatPx(58));
            Theme::ApplyScroll(list->m_hWnd);
        }
        CRect frame(0, 0, ChatPx(670), ChatPx(640));
        AdjustWindowRectEx(&frame, GetStyle(), FALSE, GetExStyle());
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfo(MonitorFromWindow(m_owner.m_hWnd, MONITOR_DEFAULTTONEAREST), &monitor);
        SetWindowPos(
            nullptr, 0, 0, (std::min)(frame.Width(), static_cast<int>(monitor.rcWork.right - monitor.rcWork.left)),
            (std::min)(frame.Height(), static_cast<int>(monitor.rcWork.bottom - monitor.rcWork.top)),
            SWP_NOMOVE | SWP_NOZORDER);
        CenterWindow(&m_owner);
        Arrange();
        auto rooms = m_owner.m_rooms;
        std::stable_sort(rooms.begin(), rooms.end(), [](const Channel& a, const Channel& b) {
            return a.lastMessageTsSec > b.lastMessageTsSec;
        });
        int recent = 0;
        std::vector<Message> avatars;
        for (const auto& room : rooms)
        {
            if (room.type != Channel::TYPE_DIRECT || room.peerUsername.empty() || room.usernames.size() > 2 ||
                room.memberCount > 2 || room.peerUsername == m_owner.m_self.username)
                continue;
            User user;
            user.userId = room.peerId;
            user.username = room.peerUsername;
            user.displayName = room.DisplayName();
            const bool pinned = m_owner.m_preferences.pinnedRooms.contains(room.roomId);
            AddContact(user, pinned ? PINNED : recent++ < 8 ? RECENT : CONTACTS);
            avatars.emplace_back().sender = user;
        }
        m_owner.Avatars(avatars);
        Rebuild();
        LoadMembers();
        LoadDirectory();
        SetTimer(AVATAR_TIMER, 500, nullptr);
        m_search.SetFocus();
        return FALSE;
    }

    void Arrange()
    {
        if (!m_search.GetSafeHwnd())
            return;
        CRect area;
        GetClientRect(area);
        const int split = area.Width() * 49 / 100, pad = ChatPx(24), bottom = area.bottom;
        m_searchBox.SetRect(pad, ChatPx(22), split - pad, ChatPx(58));
        m_search.MoveWindow(pad + ChatPx(31), ChatPx(28), split - 2 * pad - ChatPx(40), ChatPx(24));
        m_contacts.MoveWindow(ChatPx(14), ChatPx(70), split - ChatPx(18), bottom - ChatPx(84));
        m_title.MoveWindow(split + pad, ChatPx(23), area.right - split - 2 * pad, ChatPx(28));
        m_chosen.MoveWindow(split + ChatPx(14), ChatPx(68), area.right - split - ChatPx(28), bottom - ChatPx(218));
        m_hint.MoveWindow(split + pad, bottom - ChatPx(142), area.right - split - 2 * pad, ChatPx(60));
        m_retry.MoveWindow(split + pad, bottom - ChatPx(78), ChatPx(68), ChatPx(26));
        m_ok.MoveWindow(area.right - pad - ChatPx(206), bottom - ChatPx(64), ChatPx(98), ChatPx(40));
        m_cancel.MoveWindow(area.right - pad - ChatPx(98), bottom - ChatPx(64), ChatPx(98), ChatPx(40));
        Invalidate(FALSE);
    }

    void Toggle(bool selected)
    {
        if (m_writing)
            return;
        if (selected)
        {
            const int row = m_chosen.GetCurSel();
            if (row >= 0 && row < static_cast<int>(m_selected.size()))
                m_selected.erase(m_selected.begin() + row);
        }
        else
        {
            const int row = m_contacts.GetCurSel();
            if (row < 0 || row >= static_cast<int>(m_rows.size()))
                return;
            const int index = m_rows[row];
            if (index == DIRECTORY_STATUS)
            {
                if (!m_directoryError.empty())
                {
                    if (!m_loading && !m_loadFailed)
                        Hint(m_directoryError);
                    LoadDirectory();
                }
                return;
            }
            if (index < 0)
            {
                m_expanded[-index - 1] = !m_expanded[-index - 1];
                return Rebuild();
            }
            if (Existing(m_people[index].user))
                return;
            const auto found = std::find(m_selected.begin(), m_selected.end(), static_cast<size_t>(index));
            if (found == m_selected.end())
                m_selected.push_back(index);
            else
                m_selected.erase(found);
        }
        RefreshSelection();
    }

    void SearchChanged()
    {
        if (!m_chosen.GetSafeHwnd())
            return;
        ++m_searchTicket;
        KillTimer(SEARCH_TIMER);
        Rebuild(true);
        if (!m_writing && !Query().empty())
            SetTimer(SEARCH_TIMER, 350, nullptr);
    }

    void Lookup()
    {
        const auto query = Query();
        if (query.empty() || query.find_first_of(L",， \t\r\n@") != std::wstring::npos || m_writing)
            return;
        m_owner.m_api->Profile(
            {}, WideToUtf8(query),
            m_owner.Bind([weak = weak_from_this(), ticket = m_searchTicket, query](CMainDlg& ui, const Action& result) {
                auto page = weak.lock();
                if (!page || !page->Open())
                    return;
                if (result.sessionInvalid)
                    page->EndDialog(IDCANCEL);
                if (ui.Invalid(result.sessionInvalid) || ticket != page->m_searchTicket || page->m_writing)
                    return;
                if (result.success && !result.user.userId.empty() &&
                    _wcsicmp(Utf8ToWide(result.user.username).c_str(), query.c_str()) == 0)
                {
                    page->AddContact(result.user, SEARCH_RESULTS);
                    std::vector<Message> avatars(1);
                    avatars.front().sender = result.user;
                    ui.Avatars(avatars);
                    page->Rebuild();
                }
                if (!page->m_loading && !page->m_loadFailed)
                    page->Hint(
                        std::none_of(page->m_rows.begin(), page->m_rows.end(), [](int row) { return row >= 0; })
                            ? L"没有匹配的联系人。请检查完整登录用户名或重试搜索。"
                            : L"选择联系人；已在群内的成员不可重复添加。");
            }));
    }

    void Next()
    {
        if (!Open())
            return EndDialog(IDCANCEL);
        if (m_selected.empty())
            return EndDialog(IDOK);
        const auto user = m_people[m_selected.front()].user;
        Hint(L"正在添加 " + InviteName(user) + L"…");
        // 单次只提交一个用户，失败保留未完成选择，成功项不重复提交。
        if (user.userId.empty())
        {
            m_owner.m_api->Profile(
                {}, user.username, m_owner.Bind([weak = weak_from_this(), user](CMainDlg& ui, const Action& result) {
                    auto page = weak.lock();
                    if (!page || !page->Open())
                        return;
                    if (result.sessionInvalid)
                        page->EndDialog(IDCANCEL);
                    if (ui.Invalid(result.sessionInvalid))
                        return;
                    if (page->m_cancelRequested)
                        return page->EndDialog(IDCANCEL);
                    if (!result.success || result.user.userId.empty() || result.user.username != user.username)
                        return page->Failed(result.error);
                    page->m_people[page->m_selected.front()].user = result.user;
                    page->Next();
                }));
            return;
        }
        if (Existing(user))
        {
            m_selected.erase(m_selected.begin());
            RefreshSelection();
            return Next();
        }
        m_owner.m_api->InviteMember(
            m_room, user.userId, m_owner.Bind([weak = weak_from_this(), user](CMainDlg& ui, const Action& result) {
                auto page = weak.lock();
                if (!page || !page->Open())
                    return;
                if (result.sessionInvalid)
                    page->EndDialog(IDCANCEL);
                if (ui.Invalid(result.sessionInvalid))
                    return;
                if (result.success)
                {
                    ++page->m_added;
                    ui.m_nextRefresh = 0;
                    page->m_memberIds.insert(user.userId);
                    page->m_selected.erase(page->m_selected.begin());
                    page->RefreshSelection();
                }
                if (page->m_cancelRequested)
                    return page->EndDialog(IDCANCEL);
                if (!result.success)
                    return page->Failed(result.error);
                page->Next();
            }));
    }

    void Failed(const std::string& reason)
    {
        m_writing = false;
        Hint(
            L"已添加 " + std::to_wstring(m_added) + L" 人；添加失败：" +
            Utf8ToWide(reason.empty() ? "请检查用户和邀请权限" : reason));
        RefreshSelection();
    }

    void OnOK() override
    {
        if (m_writing || m_loading || m_loadFailed || m_selected.empty() || !Open())
            return;
        m_writing = true;
        ++m_searchTicket;
        KillTimer(SEARCH_TIMER);
        RefreshSelection();
        Next();
    }

    void OnCancel() override
    {
        if (!m_writing)
            return CDialogEx::OnCancel();
        m_cancelRequested = true;
        m_cancel.EnableWindow(FALSE);
        Hint(L"当前请求完成后取消，已添加的成员将保留。");
    }

    BOOL PreTranslateMessage(MSG* msg) override
    {
        if (msg->message == WM_KEYDOWN)
        {
            if (msg->hwnd == m_search.m_hWnd && msg->wParam == VK_RETURN)
            {
                const auto context = ImmGetContext(m_search.m_hWnd);
                const bool composing = context && ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0) > 0;
                if (context)
                    ImmReleaseContext(m_search.m_hWnd, context);
                if (composing)
                    return CDialogEx::PreTranslateMessage(msg);
                KillTimer(SEARCH_TIMER);
                Lookup();
                return TRUE;
            }
            const bool selected = msg->hwnd == m_chosen.m_hWnd;
            if ((selected || msg->hwnd == m_contacts.m_hWnd) &&
                (msg->wParam == VK_SPACE || msg->wParam == VK_RETURN || (selected && msg->wParam == VK_DELETE)))
            {
                Toggle(selected);
                return TRUE;
            }
        }
        return CDialogEx::PreTranslateMessage(msg);
    }

    void DrawItem(LPDRAWITEMSTRUCT item)
    {
        auto* dc = CDC::FromHandle(item->hDC);
        const int saved = dc->SaveDC();
        const CRect rect(item->rcItem);
        dc->FillSolidRect(rect, Theme::Surface);
        dc->SetBkMode(TRANSPARENT);
        dc->SelectObject(&m_owner.m_labelFont);
        auto text = [&](const std::wstring& label, CRect box, COLORREF ink, UINT align = DT_LEFT) {
            dc->SetTextColor(ink);
            dc->DrawText(label.c_str(), -1, box, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX | align);
        };
        const int id = item->CtlID;
        if (id == IDOK || id == IDCANCEL || id == RETRY_MEMBERS)
        {
            const bool enabled = !(item->itemState & ODS_DISABLED);
            const COLORREF color = id == IDOK ? (enabled ? Theme::Accent : Theme::Selected) : Theme::Panel;
            Theme::Round(*dc, rect, ChatPx(12), color);
            CString label;
            GetDlgItemText(id, label);
            text(
                label.GetString(), rect,
                enabled && id == IDOK ? RGB(255, 255, 255)
                : enabled             ? Theme::Ink
                                      : Theme::Secondary,
                DT_CENTER);
        }
        else if (item->itemID != static_cast<UINT>(-1))
        {
            const bool chosen = id == SELECTED_LIST;
            if ((chosen && item->itemID >= m_selected.size()) || (!chosen && item->itemID >= m_rows.size()))
            {
                dc->RestoreDC(saved);
                return;
            }
            const int index = chosen ? static_cast<int>(m_selected[item->itemID]) : m_rows[item->itemID];
            if (item->itemState & ODS_SELECTED)
                Theme::Round(*dc, rect, ChatPx(6), Theme::Selected);
            if (index == DIRECTORY_STATUS)
            {
                CRect label = rect;
                label.left += ChatPx(40);
                dc->SelectObject(&m_owner.m_smallFont);
                text(DirectoryStatus(), label, Theme::Secondary);
            }
            else if (index < 0)
            {
                CRect arrow = rect;
                arrow.left += ChatPx(10);
                arrow.right = arrow.left + ChatPx(22);
                text(m_expanded[-index - 1] || !Query().empty() ? L"⌄" : L"›", arrow, Theme::Secondary, DT_CENTER);
                CRect label = rect;
                label.left += ChatPx(40);
                text(GROUPS[-index - 1], label, Theme::Ink);
            }
            else
            {
                const auto& user = m_people[index].user;
                const bool existing = Existing(user);
                const bool checked =
                    std::find(m_selected.begin(), m_selected.end(), static_cast<size_t>(index)) != m_selected.end();
                const int cy = rect.CenterPoint().y;
                if (!chosen)
                {
                    CRect check(rect.left + ChatPx(10), cy - ChatPx(9), rect.left + ChatPx(28), cy + ChatPx(9));
                    CPen pen(PS_SOLID, 1, checked ? Theme::Accent : Theme::Secondary);
                    CBrush brush(checked ? Theme::Accent : Theme::Surface);
                    auto* oldPen = dc->SelectObject(&pen);
                    auto* oldBrush = dc->SelectObject(&brush);
                    dc->Ellipse(check);
                    dc->SelectObject(oldBrush);
                    dc->SelectObject(oldPen);
                    if (checked || existing)
                        text(L"✓", check, checked ? RGB(255, 255, 255) : Theme::Secondary, DT_CENTER);
                }
                const int left = rect.left + ChatPx(chosen ? 10 : 40);
                CRect avatar(left, cy - ChatPx(20), left + ChatPx(40), cy + ChatPx(20));
                const auto name = InviteName(user);
                const auto pixels = m_owner.m_view.FindAvatar(user.userId);
                if (pixels)
                    Theme::Avatar(*dc, avatar, *pixels);
                else
                {
                    Theme::Round(
                        *dc, avatar, ChatPx(20), Theme::AvatarColor(user.userId.empty() ? user.username : user.userId));
                    text(
                        name.substr(0, !name.empty() && IS_HIGH_SURROGATE(name.front()) ? 2 : 1), avatar,
                        RGB(255, 255, 255), DT_CENTER);
                }
                CRect label(
                    avatar.right + ChatPx(10), rect.top,
                    rect.right -
                        ChatPx(
                            chosen     ? 32
                            : existing ? 65
                                       : 12),
                    rect.bottom);
                text(name, label, existing && !chosen ? Theme::Secondary : Theme::Ink);
                CRect suffix(label.right, rect.top, rect.right - ChatPx(8), rect.bottom);
                if (chosen || existing)
                {
                    if (!chosen)
                        dc->SelectObject(&m_owner.m_smallFont);
                    text(chosen ? L"×" : L"已在群内", suffix, Theme::Secondary, DT_CENTER);
                }
            }
        }
        if ((item->itemState & ODS_FOCUS) && !(item->itemState & ODS_NOFOCUSRECT))
        {
            auto focus = rect;
            focus.DeflateRect(3, 3);
            dc->DrawFocusRect(focus);
        }
        dc->RestoreDC(saved);
    }

    LRESULT WindowProc(UINT msg, WPARAM wp, LPARAM lp) override
    {
        if (msg == WM_MEASUREITEM)
        {
            auto* item = reinterpret_cast<LPMEASUREITEMSTRUCT>(lp);
            if (item->CtlID == IDC_GROUP_LIST || item->CtlID == SELECTED_LIST)
            {
                item->itemHeight = ChatPx(58);
                return TRUE;
            }
        }
        if (msg == WM_DRAWITEM)
        {
            DrawItem(reinterpret_cast<LPDRAWITEMSTRUCT>(lp));
            return TRUE;
        }
        if (msg == WM_COMMAND)
        {
            const int id = LOWORD(wp), code = HIWORD(wp);
            if (id == IDC_GROUP_FILTER && code == EN_CHANGE)
                SearchChanged();
            else if (id == RETRY_MEMBERS && code == BN_CLICKED)
                LoadMembers();
        }
        if (msg == WM_TIMER)
        {
            if (wp == SEARCH_TIMER)
            {
                KillTimer(SEARCH_TIMER);
                Lookup();
            }
            else if (wp == AVATAR_TIMER)
            {
                if (!Open())
                    EndDialog(IDCANCEL);
                else
                {
                    // 所有成员只请求当前可见行的头像，避免完整目录挤满媒体队列。
                    std::vector<Message> avatars;
                    CRect area;
                    m_contacts.GetClientRect(area);
                    const int first = (std::max)(0, m_contacts.GetTopIndex());
                    const int last =
                        (std::min)(static_cast<int>(m_rows.size()), first + area.Height() / ChatPx(58) + 2);
                    for (int i = first; i < last; ++i)
                        if (m_rows[i] >= 0)
                            avatars.emplace_back().sender = m_people[m_rows[i]].user;
                    m_owner.Avatars(avatars);
                    bool changed = false;
                    for (const auto& contact : m_people)
                        if (!m_readyAvatars.contains(contact.user.userId) &&
                            m_owner.m_view.FindAvatar(contact.user.userId))
                            changed |= m_readyAvatars.insert(contact.user.userId).second;
                    if (changed)
                    {
                        m_contacts.Invalidate(FALSE);
                        m_chosen.Invalidate(FALSE);
                    }
                }
            }
            return 0;
        }
        if (msg == WM_SIZE)
            Arrange();
        if (msg == WM_CTLCOLORLISTBOX || msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLOREDIT)
        {
            const bool edit = reinterpret_cast<HWND>(lp) == m_search.m_hWnd;
            ::SetTextColor(
                reinterpret_cast<HDC>(wp), reinterpret_cast<HWND>(lp) == m_hint.m_hWnd ? Theme::Secondary : Theme::Ink);
            ::SetBkColor(reinterpret_cast<HDC>(wp), edit ? Theme::Panel : Theme::Surface);
            return reinterpret_cast<LRESULT>((edit ? m_field : m_background).GetSafeHandle());
        }
        if (msg == WM_ERASEBKGND)
            return TRUE;
        if (msg == WM_PAINT)
        {
            CPaintDC target(this);
            CMemDC buffer(target, this);
            auto& dc = buffer.GetDC();
            CRect area;
            GetClientRect(area);
            dc.FillSolidRect(area, Theme::Surface);
            const int split = area.Width() * 49 / 100;
            dc.FillSolidRect(split, 0, 1, area.Height(), Theme::Border);
            dc.FillSolidRect(
                split + ChatPx(24), area.bottom - ChatPx(80), area.right - split - ChatPx(48), 1, Theme::Border);
            Theme::Round(dc, m_searchBox, ChatPx(12), Theme::Panel);
            CRect icon = m_searchBox;
            icon.right = icon.left + ChatPx(32);
            Theme::Icon(dc, icon, L'\uf002', Theme::Secondary);
            return 0;
        }
        return CDialogEx::WindowProc(msg, wp, lp);
    }
};

void CMainDlg::InviteMembers()
{
    if (m_closing || m_denied || m_room.roomId.empty() || m_room.type == Channel::TYPE_DIRECT)
        return;
    CloseMembers();
    const auto roomId = m_room.roomId;
    auto page = std::make_shared<CInviteDlg>(*this);
    page->DoModal();
    if (page->Changed())
    {
        m_nextRefresh = 0;
        Status(L"群成员已更新");
        if (!m_closing && m_room.roomId == roomId && m_drawer.IsOpen())
            m_drawer.Open(*this);
    }
}
