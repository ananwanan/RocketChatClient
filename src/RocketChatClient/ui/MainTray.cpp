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
    icon.hIcon = AfxGetApp()->LoadIcon(IDR_MAINFRAME);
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

void CMainDlg::RestoreWindow(const std::string& room)
{
    if (m_closing)
        return;
    if (!IsWindowEnabled())
    {
        if (auto popup = GetLastActivePopup())
            popup->SetForegroundWindow();
        return;
    }
    ShowWindow(IsIconic() ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow();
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
    if (!m_ready || m_closing || id != 1)
        return 0;
    if (event == WM_LBUTTONUP || event == NIN_KEYSELECT || event == NIN_SELECT)
        RestoreWindow();
    else if (event == NIN_BALLOONUSERCLICK)
        RestoreWindow(m_balloonRoom);
    else if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU)
    {
        if (!IsWindowEnabled())
        {
            RestoreWindow();
            return 0;
        }
        CMenu menu;
        menu.CreatePopupMenu();
        menu.AppendMenu(MF_STRING, 1, L"打开 Rocket.Chat");
        menu.AppendMenu(MF_SEPARATOR);
        menu.AppendMenu(MF_STRING, 2, L"退出程序");
        menu.SetDefaultItem(1);
        CPoint point;
        ::GetCursorPos(&point);
        SetForegroundWindow();
        const auto cmd = menu.TrackPopupMenu(TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, point.x, point.y, this);
        PostMessage(WM_NULL);
        if (cmd == 1)
            RestoreWindow();
        if (cmd == 2)
            ExitClient();
    }
    return 0;
}

void CMainDlg::SavePreferences()
{
    if (m_account.empty())
        return Status(L"本机偏好仅在本次登录生效", true);
    auto& config = CConfig::Instance();
    auto settings = config.GetSettings();
    settings.chat[m_account] = m_preferences;
    config.SetSettings(settings);
    if (!config.Save())
        Status(L"偏好写入失败，更改仅在本次登录生效", true);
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
    menu.AppendMenu(MF_STRING, 3, c.type == Channel::TYPE_DIRECT ? L"私聊信息与成员…" : L"群信息与成员…");
    menu.AppendMenu(MF_SEPARATOR);
    menu.AppendMenu(MF_STRING | (m_preferences.mutedRooms.count(c.roomId) ? MF_CHECKED : 0), 1, L"此会话免打扰");
    if (c.type == Channel::TYPE_DIRECT && !c.peerId.empty() && c.peerId != m_self.userId)
        menu.AppendMenu(
            MF_STRING | (m_preferences.mutedUsers.count(c.peerId) ? MF_CHECKED : 0), 2, L"此联系人免打扰（含群聊）");
    const auto cmd = menu.TrackPopupMenu(TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, point.x, point.y, this);
    if (cmd == 1)
        Mute(c.roomId, false);
    if (cmd == 2)
        Mute(c.peerId, true);
    if (cmd == 3 && !m_closing)
        GroupDialog(c);
}

void CMainDlg::Alert(
    const std::string& room,
    const std::string& sender,
    const std::string& id,
    std::wstring title,
    std::wstring body)
{
    // 当前会话增量、其他会话的 DDP 通知、断线后的未读变化都走同一出口。
    if (!m_preferences.notifications || m_closing || m_self.status == "busy" || sender == m_self.userId ||
        (Focused() && room == m_room.roomId && !m_search && m_view.AtEnd()))
        return;
    if (m_preferences.mutedRooms.count(room) || m_preferences.mutedUsers.count(sender))
        return;
    auto it = std::find_if(m_rooms.begin(), m_rooms.end(), [&](const Channel& c) { return c.roomId == room; });
    if (m_preferences.directOnly && (it == m_rooms.end() || it->type != Channel::TYPE_DIRECT))
        return;
    if (it != m_rooms.end() && Muted(*it))
        return;
    if (room == m_room.roomId && Muted(m_room))
        return;
    if (room.empty() && (!m_preferences.mutedRooms.empty() || !m_preferences.mutedUsers.empty()))
        return;
    if (sender.empty() && !m_preferences.mutedUsers.empty() && (it == m_rooms.end() || it->peerId.empty()))
        return;
    if (m_notified.size() >= 1024)
        m_notified.clear();
    if (!id.empty() && !m_notified.insert(id).second)
        return;
    const auto now = GetTickCount64();
    auto& last = m_lastAlert[room];
    if (last && now - last < 1500)
        return;
    last = now;
    if (!m_preferences.previews)
    {
        title = L"Rocket.Chat";
        body = L"收到新消息";
    }
    if (title.empty())
        title = L"Rocket.Chat";
    if (body.empty())
        body = L"收到新消息";
    auto open = [room, weak = std::weak_ptr<Mailbox>(m_box)] {
        if (auto box = weak.lock())
            box->Post([room](CMainDlg& ui) { ui.RestoreWindow(room); });
    };
    if (Desktop::Toast(title, body, open))
        return;
    if (m_tray)
    {
        NOTIFYICONDATA icon{sizeof(icon)};
        icon.hWnd = m_hWnd;
        icon.uID = 1;
        icon.uFlags = NIF_INFO;
        icon.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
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
