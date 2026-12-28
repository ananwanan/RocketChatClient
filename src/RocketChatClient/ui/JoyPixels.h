#pragma once
#include "core/util/Latex.h"
#include <d2d1.h>
#include <dwrite.h>
#include <string_view>

namespace JoyPixels
{
/// 首次进入主窗口时异步读取配置目录下的可选 PNG 包。
void LoadPack(const std::wstring& configFile) noexcept;
/// UI 线程非阻塞地接收已解码的本地包，返回是否需要重排。
bool TakePack() noexcept;
/// 判断文本是否恰好为一个完整的表情序列。
bool IsEmoji(std::wstring_view text);
/// 按 UTF-16 范围嵌入图片，跳过公式，缺图时使用系统彩色字体。
void Apply(
    IDWriteTextLayout* layout,
    std::wstring_view text,
    const std::vector<Latex::Span>& formulas,
    IDWriteFontCollection* system);
/// 在表情面板的单元格中居中绘制，缺图或目标不可用时返回 false。
bool Draw(ID2D1RenderTarget* target, std::wstring_view text, D2D1_RECT_F cell, float side);
}
