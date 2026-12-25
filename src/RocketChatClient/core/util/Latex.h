#pragma once
#include <functional>
#include <string>
#include <vector>

namespace Latex
{
    /// 公式的排版树。上下标节点的子项依次为基底、上标、下标。
    enum class Kind { Text, Row, Fraction, Radical, Scripts, Overline, Underline };
    struct Node
    {
        Kind kind = Kind::Row;
        std::wstring text;
        std::vector<Node> children;
    };

    /// 公式在预览文本中的范围，包含定界符。选区仍可直接复制源码。
    struct Span
    {
        size_t start, length;
        bool block;
        Node root;
    };

    /// 隔离公式后调用普通 Markdown / 表情转换，再还原公式并计算显示范围。
    std::vector<Span> Preview(std::wstring& text, const std::function<void(std::wstring&)>& format);
}
