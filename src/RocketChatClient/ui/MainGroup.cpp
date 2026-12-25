#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include <algorithm>

// 对话框使用打开时的房间快照。通知、切换房间或后台同步都不能改变操作目标。
class CMainDlg::CGroupDlg final : public CDialogEx, public std::enable_shared_from_this<CGroupDlg>
{
public:
    CGroupDlg(CMainDlg& owner, Channel room)
        : CDialogEx(room.roomId.empty() ? IDD_CREATE_GROUP : IDD_GROUP_INFO, &owner),
          m_owner(owner),
          m_target(std::move(room))
    {
    }

private:
    CMainDlg& m_owner;
    const Channel m_target;
    std::vector<User> m_users;
    std::set<std::string> m_seen;
    std::string m_filter;
    int m_offset = 0;
    bool m_fetching = false, m_more = false, m_writing = false, m_archived = false;
    UINT64 m_detailsTicket = 0;

    // 工作线程只投递到主窗口的队列。关闭窗口后，迟到的结果不能触碰控件。
    template <class F>
    auto Reply(F fn)
    {
        return m_owner.Bind([weak = weak_from_this(), fn](CMainDlg& ui, const auto& result) {
            auto page = weak.lock();
            if (result.sessionInvalid && page && page->GetSafeHwnd())
                page->EndDialog(IDCANCEL);
            if (ui.Invalid(result.sessionInvalid) || !page || !page->GetSafeHwnd())
                return;
            fn(*page, result);
        });
    }

    std::wstring Value(int id) const
    {
        CString value;
        GetDlgItemText(id, value);
        value.Trim();
        return value.GetString();
    }

    void Hint(const std::wstring& text) { SetDlgItemText(IDC_GROUP_HINT, text.c_str()); }

    bool Creating() const { return m_target.roomId.empty(); }

    bool Direct() const { return m_target.type == Channel::TYPE_DIRECT; }

    char SelectedType() const
    {
        const auto index = ::SendDlgItemMessage(m_hWnd, IDC_GROUP_TYPE, CB_GETCURSEL, 0, 0);
        return index == 1 ? Channel::TYPE_PUBLIC : index == 2 ? Channel::TYPE_DIRECT : Channel::TYPE_PRIVATE;
    }

    void TypeChanged()
    {
        const auto type = SelectedType();
        GetDlgItem(IDC_GROUP_NAME)->EnableWindow(type != Channel::TYPE_DIRECT);
        Hint(
            type == Channel::TYPE_DIRECT ? L"至少填写两名其他成员。私聊名称由成员决定，创建后无法在此增删成员。"
            : type == Channel::TYPE_PUBLIC
                ? L"公开频道可在频道目录中找到。初始成员可以留空。"
                : L"私有分组需邀请加入。初始成员可以留空。");
    }

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        if (Creating())
        {
            for (auto label : {L"私有分组", L"公开频道", L"多人私聊"})
                SendDlgItemMessage(IDC_GROUP_TYPE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            SendDlgItemMessage(IDC_GROUP_TYPE, CB_SETCURSEL, 0);
            SendDlgItemMessage(IDC_GROUP_NAME, EM_SETLIMITTEXT, 256);
            SendDlgItemMessage(IDC_GROUP_USERS, EM_SETLIMITTEXT, 4096);
            TypeChanged();
            GetDlgItem(IDC_GROUP_NAME)->SetFocus();
            return FALSE;
        }
        if (Direct())
            SetWindowText(L"私聊信息与成员");
        SetDlgItemText(IDC_STATIC_TITLE, Utf8ToWide(m_target.DisplayName()).c_str());
        SendDlgItemMessage(IDC_GROUP_FILTER, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"按姓名或用户名搜索"));
        SendDlgItemMessage(IDC_GROUP_USERS, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"输入要添加的用户名"));
        for (int id : {IDC_GROUP_FILTER, IDC_GROUP_USERS})
            SendDlgItemMessage(id, EM_SETLIMITTEXT, 256);
        if (Direct())
            for (int id : {IDC_GROUP_USERS, IDC_GROUP_INVITE, IDC_GROUP_REMOVE})
                GetDlgItem(id)->ShowWindow(SW_HIDE);
        Reload();
        return TRUE;
    }

    void OnOK() override
    {
        if (m_writing || m_owner.m_closing)
            return;
        if (!Creating())
            return SearchMembers();
        const auto type = SelectedType();
        const auto name = Value(IDC_GROUP_NAME);
        if (type != Channel::TYPE_DIRECT && name.empty())
            return Hint(L"请填写群名称。");
        std::vector<std::string> members;
        CString names(Value(IDC_GROUP_USERS).c_str());
        int start = 0;
        for (CString token = names.Tokenize(L" ,，;；\t\r\n", start); !token.IsEmpty();
             token = names.Tokenize(L" ,，;；\t\r\n", start))
            members.push_back(WideToUtf8(token.GetString()));
        m_writing = true;
        for (int id : {IDC_GROUP_TYPE, IDC_GROUP_NAME, IDC_GROUP_USERS, IDOK})
            GetDlgItem(id)->EnableWindow(FALSE);
        Hint(L"正在创建群聊…");
        m_owner.m_api->CreateGroup(
            type, WideToUtf8(name), members,
            m_owner.Bind([weak = weak_from_this()](CMainDlg& ui, const Api::GroupResult& result) {
                auto page = weak.lock();
                const bool open = page && page->GetSafeHwnd();
                if (open && result.sessionInvalid)
                    page->EndDialog(IDCANCEL);
                if (ui.Invalid(result.sessionInvalid))
                    return;
                if (!result.success)
                {
                    const auto message = L"未能创建群聊  " + Utf8ToWide(result.error);
                    if (!open)
                        return ui.Status(message, true);
                    page->m_writing = false;
                    for (int id : {IDC_GROUP_TYPE, IDC_GROUP_USERS, IDOK})
                        page->GetDlgItem(id)->EnableWindow(TRUE);
                    page->TypeChanged();
                    return page->Hint(message);
                }
                ++ui.m_roomRevision;
                ui.m_nextRefresh = 0;
                if (!open)
                    return ui.Status(L"群聊已创建，正在刷新会话列表");
                page->EndDialog(IDOK);
                const auto& room = result.room;
                if (std::none_of(ui.m_rooms.begin(), ui.m_rooms.end(), [&](const Channel& c) {
                        return c.roomId == room.roomId;
                    }))
                    ui.m_rooms.push_back(room);
                ui.m_browsing = false;
                ui.Set(IDC_CATALOG, L"频道目录");
                ui.Set(IDC_FILTER, L"");
                ui.ShowRooms(room.roomId);
            }));
    }

    void ShowDetails(const Api::GroupResult* info)
    {
        const auto& room = info && info->success ? info->room : m_target;
        std::wstring text = Direct() ? L"私聊" : room.type == Channel::TYPE_PRIVATE ? L"私有分组" : L"公开频道";
        if (room.encrypted)
            text += L" · 已加密";
        if (info && info->success)
        {
            if (info->readOnly)
                text += L" · 只读";
            if (info->archived)
                text += L" · 已归档";
            if (info->memberCount >= 0)
                text += L" · " + std::to_wstring(info->memberCount) + L" 人";
            if (!info->creator.empty())
                text += L" · 创建者 @" + Utf8ToWide(info->creator);
        }
        text += L"\r\n会话 ID  " + Utf8ToWide(room.roomId);
        if (!room.name.empty())
            text += L"\r\n名称  " + Utf8ToWide(room.name);
        if (info && info->success)
        {
            if (!info->topic.empty())
                text += L"\r\n主题  " + Utf8ToWide(info->topic);
            if (!info->announcement.empty())
                text += L"\r\n公告  " + Utf8ToWide(info->announcement);
            if (!info->description.empty())
                text += L"\r\n简介  " + Utf8ToWide(info->description);
        }
        else if (info)
            text += L"\r\n读取资料失败  " + Utf8ToWide(info->error);
        else if (!Direct())
            text += L"\r\n正在读取群资料…";
        SetDlgItemText(IDC_GROUP_DETAILS, text.c_str());
    }

    void Reload()
    {
        if (m_writing || m_fetching)
            return;
        ShowDetails(nullptr);
        if (!Direct())
        {
            m_owner.m_api->GetGroupInfo(
                m_target, Reply([ticket = ++m_detailsTicket](CGroupDlg& page, const Api::GroupResult& info) {
                    if (ticket != page.m_detailsTicket)
                        return;
                    if (info.success)
                        page.m_archived = info.archived;
                    page.ShowDetails(&info);
                    page.UpdateButtons();
                }));
        }
        SearchMembers();
    }

    int Selection() const
    {
        const auto i = ::SendDlgItemMessage(m_hWnd, IDC_GROUP_LIST, LB_GETCURSEL, 0, 0);
        if (i < 0 || static_cast<size_t>(i) >= m_users.size())
            return -1;
        const auto& user = m_users[static_cast<size_t>(i)];
        return user.userId.empty() || user.userId == m_owner.m_self.userId ? -1 : static_cast<int>(i);
    }

    void UpdateButtons()
    {
        const bool ready = !m_writing && !m_fetching;
        const bool manage = ready && !Direct() && !m_archived;
        for (int id : {IDC_GROUP_SEARCH, IDC_GROUP_FILTER, IDC_GROUP_REFRESH})
            GetDlgItem(id)->EnableWindow(ready);
        GetDlgItem(IDC_GROUP_MORE)->EnableWindow(ready && m_more);
        GetDlgItem(IDC_GROUP_USERS)->EnableWindow(manage);
        GetDlgItem(IDC_GROUP_INVITE)->EnableWindow(manage);
        GetDlgItem(IDC_GROUP_REMOVE)->EnableWindow(manage && Selection() >= 0);
    }

    void SearchMembers()
    {
        if (m_fetching || m_writing)
            return;
        m_filter = WideToUtf8(Value(IDC_GROUP_FILTER));
        if (!m_filter.empty() && m_filter.front() == '@')
            m_filter.erase(0, 1);
        m_offset = 0;
        m_users.clear();
        m_seen.clear();
        SendDlgItemMessage(IDC_GROUP_LIST, LB_RESETCONTENT);
        m_more = true;
        LoadMembers();
    }

    void LoadMembers()
    {
        if (m_fetching || m_writing || !m_more)
            return;
        m_fetching = true;
        UpdateButtons();
        SetDlgItemText(IDC_GROUP_COUNT, L"正在加载成员…");
        m_owner.m_api->Members(
            m_target, m_filter, m_offset, Reply([](CGroupDlg& page, const Api::MemberPage& data) {
                page.m_fetching = false;
                if (!data.success)
                {
                    page.SetDlgItemText(IDC_GROUP_COUNT, L"成员加载失败，请检查权限或刷新重试。");
                    page.Hint(Utf8ToWide(data.error));
                    page.UpdateButtons();
                    return;
                }
                for (const auto& user : data.users)
                {
                    auto key = user.userId.empty() ? "@" + user.username : user.userId;
                    if (page.m_seen.count(key))
                        continue;
                    auto label = Utf8ToWide("@" + user.username);
                    if (user.displayName != user.username)
                        label += L"   " + Utf8ToWide(user.displayName);
                    if (user.userId == page.m_owner.m_self.userId)
                        label += L"   （我）";
                    if (page.SendDlgItemMessage(
                            IDC_GROUP_LIST, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str())) >= 0)
                    {
                        page.m_users.push_back(user);
                        page.m_seen.insert(key);
                    }
                }
                page.m_more = data.more && data.nextOffset > page.m_offset;
                page.m_offset = data.nextOffset;
                std::wstring count = page.m_filter.empty() ? L"已加载 " : L"搜索结果  ";
                count += std::to_wstring(page.m_users.size());
                if (data.total >= 0)
                    count += L" / " + std::to_wstring(data.total);
                page.SetDlgItemText(IDC_GROUP_COUNT, (count + L" 人").c_str());
                page.UpdateButtons();
            }));
    }

    void FinishMember(bool add, const Action& result)
    {
        m_writing = false;
        UpdateButtons();
        if (!result.success)
        {
            const std::wstring reason = result.error.empty() ? L"请检查用户名和群管理权限" : Utf8ToWide(result.error);
            return Hint((add ? L"添加失败  " : L"移除失败  ") + reason);
        }
        m_owner.m_nextRefresh = 0;
        m_owner.CloseMembers();
        if (add)
            SetDlgItemText(IDC_GROUP_USERS, L"");
        SetDlgItemText(IDC_GROUP_FILTER, L"");
        Hint(add ? L"已添加成员。" : L"已移除成员。");
        Reload();
    }

    void Invite()
    {
        if (m_writing || m_fetching || Direct() || m_archived)
            return;
        auto name = Value(IDC_GROUP_USERS);
        if (!name.empty() && name.front() == L'@')
            name.erase(0, 1);
        if (name.empty() || name.find_first_of(L",， \t\r\n") != std::wstring::npos)
            return Hint(L"请填写一名成员的登录用户名。");
        m_writing = true;
        UpdateButtons();
        Hint(L"正在查找用户…");
        // 先按精确用户名取 ID，避免用显示名或搜索结果的第一项添加成员。
        m_owner.m_api->Profile(
            {}, WideToUtf8(name), Reply([name](CGroupDlg& page, const Action& profile) {
                if (!profile.success)
                    return page.FinishMember(true, profile);
                const auto& user = profile.user;
                if (user.userId.empty() || user.userId == page.m_owner.m_self.userId ||
                    _wcsicmp(Utf8ToWide(user.username).c_str(), name.c_str()) != 0)
                {
                    page.m_writing = false;
                    page.UpdateButtons();
                    return page.Hint(L"请检查用户名，不能邀请自己。");
                }
                page.Hint(L"正在添加成员…");
                page.m_owner.m_api->InviteMember(
                    page.m_target, user.userId,
                    page.Reply([](CGroupDlg& dlg, const Action& result) { dlg.FinishMember(true, result); }));
            }));
    }

    void RemoveSelected()
    {
        if (m_writing || m_fetching || Direct() || m_archived)
            return;
        const int i = Selection();
        if (i < 0)
            return;
        const auto user = m_users[i];
        const auto question =
            L"将 @" + Utf8ToWide(user.username) + L" 从“" + Utf8ToWide(m_target.DisplayName()) + L"”移除？";
        if (MessageBox(question.c_str(), L"移除群成员", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES ||
            m_owner.m_closing || !GetSafeHwnd() || m_archived)
            return;
        m_writing = true;
        UpdateButtons();
        Hint(L"正在移除成员…");
        m_owner.m_api->RemoveMember(
            m_target, user.userId,
            Reply([](CGroupDlg& page, const Action& result) { page.FinishMember(false, result); }));
    }

    BOOL PreTranslateMessage(MSG* msg) override
    {
        if (!Creating() && msg->message == WM_KEYDOWN && msg->wParam == VK_RETURN &&
            msg->hwnd == GetDlgItem(IDC_GROUP_FILTER)->GetSafeHwnd())
        {
            SearchMembers();
            return TRUE;
        }
        return CDialogEx::PreTranslateMessage(msg);
    }

    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* wnd, UINT type)
    {
        return Theme::ControlColor(dc, type, CDialogEx::OnCtlColor(dc, wnd, type));
    }

    afx_msg void OnButtonDraw(UINT, NMHDR* header, LRESULT* result)
    {
        *result = Theme::DrawButton(*reinterpret_cast<NMCUSTOMDRAW*>(header));
    }
    DECLARE_MESSAGE_MAP()
};

BEGIN_MESSAGE_MAP(CMainDlg::CGroupDlg, CDialogEx)
    ON_WM_CTLCOLOR()
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDOK, IDCANCEL, &CGroupDlg::OnButtonDraw)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_GROUP_SEARCH, IDC_GROUP_REMOVE, &CGroupDlg::OnButtonDraw)
    ON_CBN_SELCHANGE(IDC_GROUP_TYPE, &CGroupDlg::TypeChanged)
    ON_LBN_SELCHANGE(IDC_GROUP_LIST, &CGroupDlg::UpdateButtons)
    ON_BN_CLICKED(IDC_GROUP_SEARCH, &CGroupDlg::SearchMembers)
    ON_BN_CLICKED(IDC_GROUP_MORE, &CGroupDlg::LoadMembers)
    ON_BN_CLICKED(IDC_GROUP_REFRESH, &CGroupDlg::Reload)
    ON_BN_CLICKED(IDC_GROUP_INVITE, &CGroupDlg::Invite)
    ON_BN_CLICKED(IDC_GROUP_REMOVE, &CGroupDlg::RemoveSelected)
END_MESSAGE_MAP()

void CMainDlg::GroupDialog(Channel room)
{
    if (!m_ready || m_closing)
        return;
    CloseMembers();
    auto page = std::make_shared<CGroupDlg>(*this, std::move(room));
    page->DoModal();
}
