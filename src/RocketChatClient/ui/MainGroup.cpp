#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"
#include <algorithm>

class CMainDlg::CGroupDlg final : public CDialogEx, public std::enable_shared_from_this<CGroupDlg>
{
public:
    explicit CGroupDlg(CMainDlg& owner) : CDialogEx(IDD_CREATE_GROUP, &owner), m_owner(owner) {}

private:
    CMainDlg& m_owner;
    bool m_writing = false;

    std::wstring Value(int id) const
    {
        CString value;
        GetDlgItemText(id, value);
        value.Trim();
        return value.GetString();
    }

    void Hint(const std::wstring& text) { SetDlgItemText(IDC_GROUP_HINT, text.c_str()); }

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
        for (auto label : {L"私有分组", L"公开频道", L"多人私聊"})
            SendDlgItemMessage(IDC_GROUP_TYPE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        SendDlgItemMessage(IDC_GROUP_TYPE, CB_SETCURSEL, 0);
        SendDlgItemMessage(IDC_GROUP_NAME, EM_SETLIMITTEXT, 256);
        SendDlgItemMessage(IDC_GROUP_USERS, EM_SETLIMITTEXT, 4096);
        TypeChanged();
        GetDlgItem(IDC_GROUP_NAME)->SetFocus();
        return FALSE;
    }

    void OnOK() override
    {
        if (m_writing || m_owner.m_closing)
            return;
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
    ON_CBN_SELCHANGE(IDC_GROUP_TYPE, &CGroupDlg::TypeChanged)
END_MESSAGE_MAP()

void CMainDlg::CreateGroup()
{
    if (!m_ready || m_closing)
        return;
    CloseMembers();
    auto page = std::make_shared<CGroupDlg>(*this);
    page->DoModal();
}

bool CMainDlg::CRoomDrawer::CanDeleteRoom() const
{
    const auto& owner = *m_owner;
    return !owner.SingleDirect() && !owner.m_room.roomId.empty() &&
           (owner.m_self.isAdmin || owner.m_room.roomManager ||
            (m_info.success && m_info.room.roomId == owner.m_room.roomId && m_info.IsCreator(owner.m_self)));
}

void CMainDlg::ChangeMembership(bool dissolve)
{
    const auto room = m_room;
    if (m_closing || room.roomId.empty() || SingleDirect() || m_roomActions.contains(room.roomId) ||
        (!dissolve && !room.subscribed))
        return;
    const bool hide = !dissolve && room.type == Channel::TYPE_DIRECT;
    const auto title = dissolve ? L"解散群聊" : hide ? L"关闭多人私聊" : L"退出群聊";
    const auto text =
        std::wstring(title) + L"“" + Utf8ToWide(room.DisplayName()) +
        (dissolve ? L"”？\n\n群聊及其消息将从服务器删除，所有成员都会受到影响。此操作不可撤销。"
         : hide ? L"”？\n\nRocket.Chat 4.8 不支持退出多人私聊。此操作仅隐藏会话，您仍是成员，收到新消息时可能重新显示。"
                : L"”？\n\n退出后将不再接收该群的消息。");
    if (MessageBox(text.c_str(), title, MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES || m_closing ||
        m_room.roomId != room.roomId)
        return;
    m_roomActions.insert(room.roomId);
    m_drawer.Refresh();
    Status(dissolve ? L"正在解散群聊…" : hide ? L"正在关闭多人私聊…" : L"正在退出群聊…");
    auto done = Bind([room, dissolve, hide](CMainDlg& ui, const Action& result) {
        ui.m_roomActions.erase(room.roomId);
        if (ui.Invalid(result.sessionInvalid))
            return;
        ui.m_drawer.Refresh();
        if (!result.success)
            return ui.Status(
                (dissolve ? L"解散失败："
                 : hide   ? L"关闭失败："
                          : L"退出失败：") +
                    Utf8ToWide(result.error),
                true);
        ++ui.m_roomRevision;
        ++ui.m_catalogRequest;
        ui.m_catalogLoading = false;
        ui.m_nextRefresh = 0;
        ui.CancelExport();
        ui.m_store.Forget(room.roomId);
        ui.DismissFlash(room.roomId);
        std::erase_if(ui.m_rooms, [&](const Channel& item) { return item.roomId == room.roomId; });
        std::erase_if(ui.m_catalog, [&](const Channel& item) { return item.roomId == room.roomId; });
        if (ui.m_room.roomId == room.roomId)
            ui.Switch({});
        ui.m_drafts.erase(room.roomId);
        ui.QueueDraft(room.roomId, {});
        ui.FlushDrafts();
        ui.ShowRooms();
        ui.Status(dissolve ? L"群聊已解散" : hide ? L"已关闭多人私聊，成员身份未改变" : L"已退出群聊");
    });
    if (dissolve)
        m_api->DeleteRoom(room, done);
    else if (hide)
        m_api->CloseDirect(room, done);
    else
        m_api->LeaveRoom(room, done);
}
