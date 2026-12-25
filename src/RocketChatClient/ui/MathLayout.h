#pragma once
#include "core/util/Latex.h"
#include <dwrite.h>

namespace MathLayout
{
    /// 将公式作为一个可命中的内嵌对象放入气泡。字体或空间不足时保留原文。
    void Attach(IDWriteFactory* factory, IDWriteTextLayout* layout, const Latex::Span& span,
                float fontSize, float available);
}
