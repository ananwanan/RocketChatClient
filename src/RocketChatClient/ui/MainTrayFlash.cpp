#include "pch.h"
#include "MainDlg.h"
#include <algorithm>
#include <gdiplus.h>

namespace
{
// 缓存头像的第四字节是填充位。先以 RGB 读取，再绘入具有透明边缘的图标。
HICON MakeFlashIcon(const MediaQueue::Pixels* pixels)
{
    using namespace Gdiplus;
    constexpr int SIDE = MediaQueue::Side;
    Bitmap result(SIDE, SIDE, PixelFormat32bppARGB);
    {
        Graphics g(&result);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.Clear(Color(0, 0, 0, 0));
        if (pixels && pixels->size() == SIDE * SIDE * 4)
        {
            Bitmap photo(SIDE, SIDE, SIDE * 4, PixelFormat32bppRGB, const_cast<BYTE*>(pixels->data()));
            TextureBrush brush(&photo);
            g.FillEllipse(&brush, 0, 0, SIDE - 1, SIDE - 1);
        }
        else
        {
            // 下载完成前或关闭内容预览时，使用不含身份信息的消息图形。
            SolidBrush blue(Color(255, 28, 135, 244)), white(Color(255, 255, 255, 255));
            g.FillEllipse(&blue, 0, 1, 32, 30);
            for (int x : {6, 14, 22})
                g.FillEllipse(&white, x, 13, 5, 5);
        }
        SolidBrush red(Color(255, 245, 57, 71));
        Pen outline(Color(255, 255, 255, 255), 1.6f);
        g.FillEllipse(&red, 20, 20, 12, 12);
        g.DrawEllipse(&outline, 20, 20, 12, 12);
    }
    HICON icon = nullptr;
    return result.GetHICON(&icon) == Ok ? icon : nullptr;
}
}

void CMainDlg::ShowFlashFrame(bool avatar)
{
    m_flashVisible = avatar && m_flashIcon;
    m_nextFlash = GetTickCount64() + 500;
    if (!m_tray)
        return;
    NOTIFYICONDATA icon{sizeof(icon)};
    icon.hWnd = m_hWnd;
    icon.uID = 1;
    icon.uFlags = NIF_ICON;
    icon.hIcon = m_flashVisible ? m_flashIcon.get() : AfxGetApp()->LoadIcon(IDR_MAINFRAME);
    if (!::Shell_NotifyIcon(NIM_MODIFY, &icon) && !AddTray())
        RestoreWindow();
}

void CMainDlg::UpdateFlashIcon()
{
    const auto latest = m_flashes.Latest();
    if (!latest && !m_flashIcon)
        return;
    const auto pixels =
        latest && m_preferences.previews && !m_trayLock.Locked() ? m_view.FindAvatar(latest->sender) : nullptr;
    // 合并连续推送，避免在消息密集时不断重置闪动时间或重复创建图标。
    const auto sender = pixels ? latest->sender : std::string{};
    if (latest && m_flashIcon && m_flashSender == sender)
        return;
    m_flashSender = sender;
    m_flashIcon.reset(latest ? MakeFlashIcon(pixels) : nullptr);
    ShowFlashFrame(m_flashIcon != nullptr);
}

void CMainDlg::DismissFlash(const std::string& room)
{
    if (auto toast = m_hideToast.extract(room); !toast.empty())
        toast.mapped()();
    if (m_tray && !room.empty() && m_balloonRoom == room)
    {
        NOTIFYICONDATA icon{sizeof(icon)};
        icon.hWnd = m_hWnd;
        icon.uID = 1;
        icon.uFlags = NIF_INFO;
        ::Shell_NotifyIcon(NIM_MODIFY, &icon);
        m_balloonRoom.clear();
    }
    if (m_flashes.RemoveIf([&](const auto& entry) { return entry.room == room; }))
        UpdateFlashIcon();
}

void CMainDlg::ReconcileFlashes(bool inbox)
{
    m_flashes.RemoveIf([&](auto& entry) {
        if (!m_preferences.flashEnabled || !CanAlert(entry.room, entry.sender))
            return true;
        if (!inbox)
            return false;
        const auto it = std::find_if(m_rooms.begin(), m_rooms.end(), [&](const auto& c) {
            return c.roomId == entry.room && c.subscribed;
        });
        return entry.ClearedByInbox(it != m_rooms.end(), it != m_rooms.end() && it->unreadCount > 0);
    });
    UpdateFlashIcon();
}

void CMainDlg::FlashMessage(
    const std::string& room,
    const std::string& sender,
    const std::string& id,
    const std::string& username)
{
    if (!m_preferences.flashEnabled || !m_tray)
        return;
    const auto it = std::find_if(m_rooms.begin(), m_rooms.end(), [&](const auto& c) { return c.roomId == room; });
    const bool known = it != m_rooms.end();
    const bool direct =
        known && it->type == Channel::TYPE_DIRECT && !it->peerId.empty() && (sender.empty() || sender == it->peerId);
    const auto user = direct ? it->peerId : sender;
    const auto name = username.empty() && direct ? it->peerUsername : username;
    m_flashes.Push(room, user, id, known);
    UpdateFlashIcon();
    if (user.empty() || !m_preferences.previews || m_trayLock.Locked() || m_view.FindAvatar(user))
        return;
    if (!name.empty())
    {
        Message item;
        item.sender.userId = user;
        item.sender.username = name;
        return Avatars({item});
    }
    // 离线补拉和部分群通知只提供用户 ID。按 ID 异步查找，失败时继续显示通用图标。
    const auto now = GetTickCount64();
    if (m_avatarDue[user] > now)
        return;
    m_avatarDue[user] = now + 60000;
    m_api->Profile(user, {}, Bind([user](CMainDlg& ui, const Action& result) {
                       if (ui.Invalid(result.sessionInvalid) || !result.success || result.user.userId != user ||
                           result.user.username.empty())
                           return;
                       ui.m_avatarDue.erase(user);
                       if (ui.m_preferences.previews && !ui.m_trayLock.Locked() && ui.m_flashes.HasSender(user))
                       {
                           Message item;
                           item.sender = result.user;
                           ui.Avatars({item});
                       }
                   }));
}
