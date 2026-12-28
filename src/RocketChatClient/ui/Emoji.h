#pragma once
#include "core/util/Latex.h"
#include <windows.h>
#include <memory>
#include <span>
#include <string>
#include <string_view>

/// 常用表情的选择器和气泡共享同一份 Unicode 对照表。
namespace Emoji
{
/// 气泡的 DirectWrite 排版、数学公式和 GDI 回退使用同一字号。
inline constexpr int MESSAGE_FONT_SIZE = 15;

struct Alias
{
    std::wstring_view name, value;
};

/// 短码搜索和消息展开共用离线别名表，所有字符串均为静态只读数据。
std::span<const Alias> Aliases();
/// 将显示副本中的常用短码换成表情，保留消息原文及代码。
void Expand(std::wstring& text);

struct Mention
{
    size_t start, length;
};

struct Layout;
/// 用同一份 DirectWrite 排版数据测量、绘制与命中。引用区按 UTF-16 单元数指定。
std::shared_ptr<Layout> Measure(
    const std::wstring& text,
    int wrap,
    int& width,
    int& height,
    const std::vector<Latex::Span>& formulas = {},
    size_t quoteLength = 0,
    std::span<const Mention> mentions = {});
/// 绘制内嵌表情和系统彩色字形，目标不可用时返回 false 交回 GDI。
bool Draw(
    const Layout& layout,
    HDC dc,
    const RECT& area,
    COLORREF background,
    COLORREF foreground,
    UINT32 first,
    UINT32 count);
/// 返回显示字符串中的 UTF-16 光标位置。
UINT32 Caret(const Layout& layout, int x, int y);
}
