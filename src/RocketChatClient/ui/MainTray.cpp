#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "app/Desktop.h"
#include <algorithm>

namespace
{
void CopyLine(wchar_t* dest, size_t capacity, std::wstring value)
{
    if (value.size() >= capacity)
        value.resize(capacity - 1);
    if (!value.empty() && IS_HIGH_SURROGATE(value.back()))
        value.pop_back();
    for (auto& ch : value)
        if (ch < 32)
            ch = L' ';
    wcscpy_s(dest, capacity, value.c_str());
}
}

bool CMainDlg::AddTray()
{
    NOTIFYICONDATA icon{sizeof(icon)};
    icon.hWnd = m_hWnd;
    icon.uID = 1;
    icon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    icon.hIcon = m_flashVisible ? m_flashIcon.get() : AfxGetApp()->LoadIcon(IDR_MAINFRAME);
    icon.uCallbackMessage = WM_APP + 0x251;
    CopyLine(icon.szTip, _countof(icon.szTip), L"Rocket.Chat  ·  " + Utf8ToWide(m_self.username));
    m_tray = ::Shell_NotifyIcon(NIM_ADD, &icon) || ::Shell_NotifyIcon(NIM_MODIFY, &icon);
    return m_tray;
}

void CMainDlg::HideToTray()
{
    if (m_closing || !m_ready)
        return;
    if (!m_tray && !AddTray())
    {
        Status(L"系统托盘不可用，窗口将保持打开", true);
        return;
    }
    CloseMembers();
    ShowDrawer(false);
    m_emojiPicker.Close();
    m_pendingToast.clear();
    ShowWindow(SW_HIDE);
}

void CMainDlg::OnClose()
{
    ExitClient();
}

void CMainDlg::OnCancel()
{
    ExitClient();
}

void CMainDlg::ExitClient()
{
    if (m_closing)
        return;
    m_closing = true;
    EndDialog(IDCANCEL);
}

void CMainDlg::RestoreWindow(std::string room)
{
    if (m_closing)
        return;
    if (!IsWindowEnabled())
    {
        if (auto popup = GetLastActivePopup())
            popup->SetForegroundWindow();
        return;
    }
    if (m_trayLock.Locked())
    {
        if (!m_trayLock.Unlock(this) || m_closing)
            return;
        UpdateFlashIcon();
    }
    ShowWindow(IsIconic() ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow();
    DismissFlash(room);
    if (room.empty())
        return;  // 普通托盘恢复应保留筛选条件和阅读位置。
    if (std::none_of(m_rooms.begin(), m_rooms.end(), [&](const Channel& c) { return c.roomId == room; }))
    {
        // 新私聊的通知有时先于订阅刷新到达，只在下一次同步时尝试定位。
        m_pendingToast = room;
        Refresh();
        return;
    }
    m_pendingToast.clear();
    m_browsing = false;
    Set(IDC_CATALOG, L"频道目录");
    m_filling = true;
    Set(IDC_FILTER, L"");
    m_filling = false;
    ShowRooms(room);
    if (m_room.roomId == room)
        OnButton(IDC_LATEST);
}

LRESULT CMainDlg::OnTaskbarCreated(WPARAM, LPARAM)
{
    if (m_ready && !m_closing && !AddTray())
        RestoreWindow();
    return 0;
}

LRESULT CMainDlg::OnTray(WPARAM id, LPARAM event)
{
    using Cmd = TrayMenu::Command;
    if (!m_ready || m_closing || m_menuOpen || id != 1)
        return 0;
    if (event == WM_LBUTTONUP || event == NIN_KEYSELECT || event == NIN_SELECT)
    {
        const auto latest = m_flashes.Latest();
        RestoreWindow(latest ? latest->room : std::string{});
    }
    else if (event == NIN_BALLOONUSERCLICK)
        RestoreWindow(m_balloonRoom);
    else if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU)
    {
        if (!IsWindowEnabled())
        {
            RestoreWindow();
            return 0;
        }
        const auto current =
            m_self.status == "away"      ? Cmd::Away
            : m_self.status == "offline" ? Cmd::Invisible
            : m_self.status == "busy"    ? (m_statusAlias == Cmd::Dnd ? Cmd::Dnd : Cmd::Busy)
            : m_self.status == "online"
                ? (m_statusAlias == Cmd::Available ? Cmd::Available : Cmd::Online)
                : Cmd::None;
        POINT point{};
        ::GetCursorPos(&point);
        m_menuOpen = true;
        const auto cmd = TrayMenu::Show(
            m_hWnd, point, current, m_preferences.soundEnabled, m_preferences.flashEnabled, m_mini,
            m_trayLock.Locked());
        m_menuOpen = false;
        if (m_ready && !m_closing && IsWindowEnabled())
            RunTrayCommand(cmd);
    }
    return 0;
}

void CMainDlg::SetTrayStatus(TrayMenu::Command cmd)
{
    using Cmd = TrayMenu::Command;
    if (m_profileBusy)
        return;
    m_profileBusy = true;
    Controls();
    // 切换状态时保留服务器上最新的签名，尤其是首次 me 请求仍在途的情况。
    m_api->GetMe(Bind([cmd](CMainDlg& ui, const MeOutcome& me) {
        if (ui.Invalid(me.sessionInvalid))
            return;
        if (me.status != MeStatus::Success || me.user.userId != ui.m_self.userId)
        {
            ui.m_profileBusy = false;
            ui.Controls();
            ui.MessageBox(L"无法读取当前签名，请稍后重试。", L"切换状态", MB_OK | MB_ICONWARNING);
            return;
        }
        const std::string status =
            cmd == Cmd::Away                      ? "away"
            : cmd == Cmd::Busy || cmd == Cmd::Dnd ? "busy"
            : cmd == Cmd::Invisible
                ? "offline"
                : "online";
        const auto signature = me.user.statusText;
        ui.m_api->SetStatus(status, signature, ui.Bind([cmd, status, signature](CMainDlg& owner, const Action& result) {
            if (owner.Invalid(result.sessionInvalid))
                return;
            owner.m_profileBusy = false;
            owner.Controls();
            if (!result.success)
            {
                owner.MessageBox(L"服务器未能保存状态，请稍后重试。", L"切换状态", MB_OK | MB_ICONWARNING);
                return;
            }
            owner.m_self.status = status;
            owner.m_self.statusText = signature;
            owner.m_statusAlias = cmd;
            owner.GetDlgItem(IDC_PROFILE)->Invalidate(FALSE);
            owner.ReconcileFlashes();
            owner.Status(status == "busy" ? L"已暂停消息提醒" : L"已更新在线状态");
        }));
    }));
}

void CMainDlg::RunTrayCommand(TrayMenu::Command cmd)
{
    using Cmd = TrayMenu::Command;
    if (!m_ready || m_closing || !IsWindowEnabled() || (m_trayLock.Locked() && cmd != Cmd::Open && cmd != Cmd::Exit))
        return;
    switch (cmd)
    {
    case Cmd::Online:
    case Cmd::Available:
    case Cmd::Away:
    case Cmd::Busy:
    case Cmd::Dnd:
    case Cmd::Invisible:
        return SetTrayStatus(cmd);
    case Cmd::Offline:
        if (MessageBox(
                L"离线会注销当前账号并返回登录页。普通文字草稿会保留，其他编辑状态和文件传输任务不会保留。继续吗？",
                L"离线", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES &&
            !m_closing)
        {
            m_closing = true;
            EndDialog(ID_SWITCH);
        }
        return;
    case Cmd::More:
        RestoreWindow();
        return EditProfile();
    case Cmd::Sound:
        m_preferences.soundEnabled = !m_preferences.soundEnabled;
        SavePreferences();
        return;
    case Cmd::Flash:
        m_preferences.flashEnabled = !m_preferences.flashEnabled;
        ReconcileFlashes();
        SavePreferences();
        return;
    case Cmd::Lock:
        if (m_tray && m_trayLock.Lock(this) && !m_closing)
        {
            HideToTray();
            UpdateFlashIcon();
        }
        return;
    case Cmd::Screenshot:
        return Screenshot();
    case Cmd::Transfer:
        RestoreWindow();
        if (m_room.roomId.empty() || m_search || m_denied || m_room.encrypted)
        {
            Status(L"请先打开可发送文件的会话，再按 Ctrl+Alt+T 选择文件。", true);
            return;
        }
        return Choose(false);
    case Cmd::Mini:
        RestoreWindow();
        return ToggleMini();
    case Cmd::Open:
        RestoreWindow();
        if (m_mini && !m_trayLock.Locked() && !m_closing)
            ToggleMini();
        return;
    case Cmd::Exit:
        return ExitClient();
    case Cmd::None:
        return;
    }
}

bool CMainDlg::SavePreferences()
{
    if (m_account.empty())
    {
        Status(L"本机偏好仅在本次登录生效", true);
        return false;
    }
    auto& config = CConfig::Instance();
    auto settings = config.GetSettings();
    settings.chat[m_account] = m_preferences;
    config.SetSettings(settings);
    if (config.Save())
        return true;
    Status(L"偏好写入失败，更改仅在本次登录生效", true);
    return false;
}

bool CMainDlg::Muted(const Channel& c) const
{
    return c.muted || m_preferences.mutedRooms.count(c.roomId) ||
           (c.type == Channel::TYPE_DIRECT && !c.peerId.empty() && m_preferences.mutedUsers.count(c.peerId));
}

void CMainDlg::Mute(const std::string& id, bool contact)
{
    if (id.empty() || m_closing)
        return;
    auto& values = contact ? m_preferences.mutedUsers : m_preferences.mutedRooms;
    const bool enable = !values.erase(id);
    if (enable)
        values.insert(id);
    ReconcileFlashes();
    ShowRooms();
    Status(
        std::wstring(contact ? L"该联系人的消息" : L"该会话") +
        (enable ? L"已开启本机免打扰，未读数仍会更新" : L"已取消本机免打扰"));
    SavePreferences();
}

void CMainDlg::ChannelMenu(CPoint point)
{
    int row;
    if (point == CPoint(-1, -1))
    {
        row = m_list.GetNextItem(-1, LVNI_SELECTED);
        CRect area;
        if (row < 0 || !m_list.GetItemRect(row, area, LVIR_BOUNDS))
            return;
        point = area.CenterPoint();
        m_list.ClientToScreen(&point);
    }
    else
    {
        CPoint local(point);
        m_list.ScreenToClient(&local);
        row = m_list.HitTest(local);
    }
    Channel c;
    if (!m_list.GetChannelAtRow(row, &c))
        return;
    CMenu menu;
    menu.CreatePopupMenu();
    menu.AppendMenu(MF_STRING, 3, c.type == Channel::TYPE_DIRECT ? L"私聊设置" : L"群聊设置");
    menu.AppendMenu(MF_SEPARATOR);
    menu.AppendMenu(MF_STRING | (m_preferences.pinnedRooms.count(c.roomId) ? MF_CHECKED : 0), 4, L"设为置顶");
    menu.AppendMenu(MF_STRING | (m_preferences.mutedRooms.count(c.roomId) ? MF_CHECKED : 0), 1, L"此会话免打扰");
    if (c.type == Channel::TYPE_DIRECT && !c.peerId.empty() && c.peerId != m_self.userId)
        menu.AppendMenu(
            MF_STRING | (m_preferences.mutedUsers.count(c.peerId) ? MF_CHECKED : 0), 2, L"此联系人免打扰（含群聊）");
    const auto cmd = menu.TrackPopupMenu(TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, point.x, point.y, this);
    if (cmd == 1)
        Mute(c.roomId, false);
    if (cmd == 2)
        Mute(c.peerId, true);
    if (cmd == 4 && !m_closing)
        Pin(c.roomId);
    if (cmd == 3 && !m_closing)
    {
        if (c.roomId != m_room.roomId)
        {
            const auto& source = m_browsing ? m_catalog : m_rooms;
            const auto target =
                std::find_if(source.begin(), source.end(), [&](const auto& r) { return r.roomId == c.roomId; });
            if (target == source.end())
                return;
            Switch(*target);
            ShowRooms(c.roomId);
        }
        if (c.roomId == m_room.roomId)
            ShowDrawer(true);
    }
}

bool CMainDlg::CanAlert(const std::string& room, const std::string& sender) const
{
    if (!m_preferences.notifications || m_closing || m_self.status == "busy" || sender == m_self.userId)
        return false;
    if (m_preferences.mutedRooms.count(room) || m_preferences.mutedUsers.count(sender))
        return false;
    auto it = std::find_if(m_rooms.begin(), m_rooms.end(), [&](const Channel& c) { return c.roomId == room; });
    if (m_preferences.directOnly && (it == m_rooms.end() || it->type != Channel::TYPE_DIRECT))
        return false;
    if (it != m_rooms.end() && Muted(*it))
        return false;
    if (room == m_room.roomId && Muted(m_room))
        return false;
    if (room.empty() && (!m_preferences.mutedRooms.empty() || !m_preferences.mutedUsers.empty()))
        return false;
    if (sender.empty() && !m_preferences.mutedUsers.empty() && (it == m_rooms.end() || it->peerId.empty()))
        return false;
    return true;
}

bool CMainDlg::RememberNotification(const std::string& id)
{
    if (id.empty())
        return true;
    if (!m_notified.insert(id).second)
        return false;
    m_notificationOrder.push_back(id);
    if (m_notificationOrder.size() > 4096)
    {
        m_notified.erase(m_notificationOrder.front());
        m_notificationOrder.pop_front();
    }
    return true;
}

void CMainDlg::Alert(
    const std::string& room,
    const std::string& sender,
    const std::string& id,
    std::wstring title,
    std::wstring body,
    bool mentioned,
    const std::string& username)
{
    // 当前会话增量、其他会话的 DDP 通知、断线后的未读变化都走同一出口。
    // 先去重再更新角标，避免已读后收到同一条推送又重新点亮。免打扰不影响未读。
    if (!RememberNotification(id))
        return;
    if (mentioned && (m_live || room == m_room.roomId))
        MarkMention(room);
    if (!CanAlert(room, sender) || (Focused() && room == m_room.roomId && !m_search && m_view.AtEnd()))
        return;
    // Toast 合并时仍应定位最后一条消息的发送者。
    FlashMessage(room, sender, id, username);
    const auto now = GetTickCount64();
    // 普通消息的限流窗口内允许一次个人提及，连续提及仍然合并。
    auto& [last, wasMention] = m_lastAlert[room];
    if (last && now - last < 1500 && (!mentioned || wasMention))
        return;
    last = now;
    wasMention = mentioned;
    const bool preview = m_preferences.previews && !m_trayLock.Locked();
    if (!preview)
    {
        title = L"Rocket.Chat";
        body = L"收到新消息";
    }
    if (title.empty())
        title = L"Rocket.Chat";
    if (mentioned && preview)
        title = L"有人 @ 你  ·  " + title;
    if (body.empty())
        body = L"收到新消息";
    auto open = [room, weak = std::weak_ptr<Mailbox>(m_box)] {
        if (auto box = weak.lock())
            box->Post([room](CMainDlg& ui) { ui.RestoreWindow(room); });
    };
    // 一个会话只保留一条系统提醒，阅读时可以撤回尚在队列中的弹窗。
    if (auto previous = m_hideToast.extract(room); !previous.empty())
        previous.mapped()();
    std::function<void()> hide;
    if (Desktop::Toast(title, body, open, m_preferences.soundEnabled, hide))
    {
        if (m_hideToast.size() >= 64)
        {
            m_hideToast.begin()->second();
            m_hideToast.erase(m_hideToast.begin());
        }
        m_hideToast.emplace(room, std::move(hide));
        return;
    }
    if (m_tray)
    {
        NOTIFYICONDATA icon{sizeof(icon)};
        icon.hWnd = m_hWnd;
        icon.uID = 1;
        icon.uFlags = NIF_INFO;
        icon.uFlags |= NIF_REALTIME;
        icon.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
        if (!m_preferences.soundEnabled)
            icon.dwInfoFlags |= NIIF_NOSOUND;
        CopyLine(icon.szInfoTitle, _countof(icon.szInfoTitle), title);
        CopyLine(icon.szInfo, _countof(icon.szInfo), body);
        if (::Shell_NotifyIcon(NIM_MODIFY, &icon))
        {
            m_balloonRoom = room;
            return;
        }
    }
    FLASHWINFO info{sizeof(info), m_hWnd, FLASHW_TRAY, 3, 0};
    ::FlashWindowEx(&info);
}
