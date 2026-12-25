#pragma once
#include "core/util/Latex.h"
#include <memory>
#include <string>

/// 常用表情的选择器和气泡共享同一份 Unicode 对照表。
namespace Emoji
{
struct Symbol
{
    const wchar_t* value;
    const wchar_t* name;
};

inline constexpr Symbol Palette[] = {
    {L"😀", L"grinning"},
    {L"😄", L"smile"},
    {L"😅", L"sweat_smile"},
    {L"😂", L"joy"},
    {L"🤣", L"rofl"},
    {L"😊", L"blush"},
    {L"😉", L"wink"},
    {L"😍", L"heart_eyes"},
    {L"😘", L"kissing_heart"},
    {L"😎", L"sunglasses"},
    {L"😋", L"yum"},
    {L"🤔", L"thinking"},
    {L"🤗", L"hugs"},
    {L"🤭", L"hand_over_mouth"},
    {L"😴", L"sleeping"},
    {L"😌", L"relieved"},
    {L"😢", L"cry"},
    {L"😭", L"sob"},
    {L"😡", L"rage"},
    {L"😱", L"scream"},
    {L"👍", L"thumbsup"},
    {L"👎", L"thumbsdown"},
    {L"👏", L"clap"},
    {L"🙌", L"raised_hands"},
    {L"👋", L"wave"},
    {L"🙏", L"pray"},
    {L"🤝", L"handshake"},
    {L"👌", L"ok_hand"},
    {L"✌", L"v"},
    {L"💪", L"muscle"},
    {L"❤", L"heart"},
    {L"💙", L"blue_heart"},
    {L"💚", L"green_heart"},
    {L"💜", L"purple_heart"},
    {L"💔", L"broken_heart"},
    {L"💕", L"two_hearts"},
    {L"🔥", L"fire"},
    {L"✨", L"sparkles"},
    {L"🎉", L"tada"},
    {L"🎁", L"gift"},
    {L"🌟", L"star2"},
    {L"🌈", L"rainbow"},
    {L"☀", L"sunny"},
    {L"🌙", L"crescent_moon"},
    {L"🌹", L"rose"},
    {L"🍀", L"four_leaf_clover"},
    {L"🍎", L"apple"},
    {L"🍰", L"cake"},
    {L"☕", L"coffee"},
    {L"🍻", L"beers"},
    {L"🐶", L"dog"},
    {L"🐱", L"cat"},
    {L"🐼", L"panda_face"},
    {L"🐧", L"penguin"},
    {L"🚀", L"rocket"},
    {L"💡", L"bulb"},
    {L"📌", L"pushpin"},
    {L"✅", L"white_check_mark"},
    {L"❌", L"x"},
    {L"💯", L"100"}};
/// 将显示副本中的常用短码换成表情，保留消息原文及代码。
void Expand(std::wstring& text);
struct Layout;
/// 用同一份 DirectWrite 排版数据测量、绘制与命中。
std::shared_ptr<Layout> Measure(
    const std::wstring& text,
    int wrap,
    int& width,
    int& height,
    const std::vector<Latex::Span>& formulas = {});
/// 启用系统彩色字形，目标不可用时返回 false 交回 GDI。
bool Draw(const Layout& layout, HDC dc, const RECT& area, COLORREF background, UINT32 first, UINT32 count);
/// 返回显示字符串中的 UTF-16 光标位置。
UINT32 Caret(const Layout& layout, int x, int y);
}
