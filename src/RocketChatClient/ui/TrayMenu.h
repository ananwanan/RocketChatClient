#pragma once
#include <afxwin.h>

/// 登录会话的托盘右键菜单。
namespace TrayMenu
{
enum class Command
{
    None,
    Online,
    Available,
    Away,
    Busy,
    Dnd,
    Invisible,
    Offline,
    More,
    Sound,
    Flash,
    Lock,
    Screenshot,
    Transfer,
    Mini,
    Open,
    Exit
};

/// 解析客户端窗口内的组合键。调用者可根据 lParam 的第 30 位忽略按住时的重复动作。
Command Shortcut(const MSG& msg);

/// 在鼠标所在屏幕的工作区内弹出。取消时返回 None，锁定时仅提供解锁和退出。
Command Show(
    HWND owner,
    POINT screen,
    Command current,
    bool soundEnabled,
    bool flashEnabled,
    bool miniActive,
    bool locked = false);
}
