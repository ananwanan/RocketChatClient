#pragma once

#include "core/util/Latex.h"
#include <d2d1.h>
#include <dwrite.h>

namespace MathLayout
{
/// 在 UI 线程按消息原文范围插入公式。解析、字体、尺寸检查失败时保留文本。
HRESULT CreateLayout(
    IDWriteFactory* factory,
    IDWriteTextFormat* format,
    const std::wstring& text,
    const std::vector<Latex::Span>& spans,
    float width,
    IDWriteTextLayout** result) noexcept;

/// 仅供内嵌对象在同步绘制回调期间借用，其他时间返回空。
ID2D1RenderTarget* DrawingTarget() noexcept;

/// 在当前绘制批次中用正文画刷绘制文本、彩色字形与内嵌公式。
void DrawTextLayout(ID2D1RenderTarget* target, D2D1_POINT_2F origin, IDWriteTextLayout* layout, ID2D1Brush* ink);
}
