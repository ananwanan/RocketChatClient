#pragma once
#include <functional>
#include <string>
#include <vector>

namespace Latex
{
/// 公式在预览文本中的范围，包含定界符。选区仍可直接复制源码。
struct Span
{
    size_t start, length;
    bool block;
    size_t delimiter;  ///< 单侧定界符长度，正文按此范围读取，不复制排版树。
};

/// 隔离公式后调用普通 Markdown / 表情转换，再还原公式并计算显示范围。
std::vector<Span> Preview(std::wstring& text, const std::function<void(std::wstring&)>& format);
}
