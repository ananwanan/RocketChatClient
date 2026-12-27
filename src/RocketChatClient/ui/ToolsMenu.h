#pragma once
#include <afxwin.h>
#include <optional>
#include <span>

/// 主窗口侧栏的工具菜单。
namespace ToolsMenu
{
struct Item
{
    UINT command;
    LPCWSTR text;
    wchar_t glyph;
    LPCWSTR caption = nullptr;
    bool enabled = true;
    bool divider = false;
    std::optional<bool> checked;
};

/// 在侧栏按钮旁弹出菜单。前三个命令并排显示，取消时返回 0。
UINT Show(HWND owner, CRect button, std::span<const Item> items);
}
