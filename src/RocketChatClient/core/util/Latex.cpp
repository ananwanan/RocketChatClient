#include "Latex.h"
#include <algorithm>
#include <string_view>

namespace
{
using View = std::wstring_view;
constexpr size_t MAX_FORMULA = 1024;
constexpr size_t MAX_SPANS = 32;
constexpr wchar_t MARK = 0xe000;

bool Space(wchar_t c)
{
    return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r';
}

struct Fragment
{
    size_t start, end, delimiter;
    bool block;
};

size_t CodeEnd(View source, size_t i)
{
    const auto ch = source[i];
    size_t n = 1;
    while (i + n < source.size() && source[i + n] == ch)
        ++n;
    const auto line = source.rfind(L'\n', i);
    const size_t from = line == View::npos ? 0 : line + 1;
    const bool fence = n >= 3 && source.find_first_not_of(L" \t", from) == i;
    if (ch == L'~' && !fence)
        return i + n;
    size_t pos = i + n;
    while ((pos = source.find(ch, pos)) != View::npos)
    {
        size_t run = 1;
        while (pos + run < source.size() && source[pos + run] == ch)
            ++run;
        if (!fence && run == n)
            return pos + n;
        if (fence && run >= n)
        {
            const auto previous = source.rfind(L'\n', pos);
            const auto next = source.find_first_not_of(L" \t\r", pos + run);
            if (previous != View::npos && previous > i && source.find_first_not_of(L" \t", previous + 1) == pos &&
                (next == View::npos || source[next] == L'\n'))
                return pos + run;
        }
        pos += run;
    }
    return fence ? source.size() : i + n;
}

std::vector<Fragment> FindFormulas(View source)
{
    std::vector<Fragment> parts;
    for (size_t i = 0; i < source.size() && parts.size() < MAX_SPANS;)
    {
        const wchar_t ch = source[i];
        if (ch == L'\x60' || ch == L'~')
        {
            i = CodeEnd(source, i);
            continue;
        }
        if ((i == 0 || source[i - 1] == L'\n') && (source.substr(i, 4) == L"    " || ch == L'\t'))
        {
            i = source.find(L'\n', i);
            continue;
        }
        if (source.substr(i, 3) == L"://" || source.substr(i, 2) == L"](")
        {
            i = source.find_first_of(L" \t\r\n)>", i + 2);
            continue;
        }
        const auto pair = source.substr(i, 2);
        View close;
        if (pair == L"\\[")
            close = L"\\]";
        else if (pair == L"\\(")
            close = L"\\)";
        else if (pair == L"$$")
            close = L"$$";
        else if (ch == L'$')
            close = L"$";
        else
        {
            i += ch == L'\\' ? 2 : 1;
            continue;
        }
        const bool block = close == L"$$" || close == L"\\]";
        const size_t begin = i + close.size();
        size_t next = begin;
        if (begin < source.size() && (close != L"$" || !Space(source[begin])))
        {
            for (size_t j = begin; j < source.size() && j - begin <= MAX_FORMULA; ++j)
            {
                if ((!block && (source[j] == L'\r' || source[j] == L'\n')) || source[j] == L'\x60')
                    break;
                if (source.substr(j, close.size()) == close)
                {
                    const bool currency =
                        close == L"$" &&
                        (Space(source[j - 1]) ||
                         (j + 1 < source.size() && source[j + 1] >= L'0' && source[j + 1] <= L'9'));
                    if (j > begin && !currency && source.find_first_not_of(L" \r\n\t", begin) < j)
                    {
                        next = j + close.size();
                        parts.push_back({i, next, close.size(), block});
                    }
                    break;
                }
                if (source[j] == L'\\')
                    ++j;
            }
        }
        i = next;
    }
    return parts;
}
}

std::vector<Latex::Span> Latex::Preview(std::wstring& text, const std::function<void(std::wstring&)>& format)
{
    if (text.size() > 24576 || text.find_first_of(L"$\\") == View::npos ||
        std::any_of(text.begin(), text.end(), [](wchar_t c) { return c >= MARK && c < MARK + MAX_SPANS; }))
    {
        format(text);
        return {};
    }
    const auto parts = FindFormulas(text);
    if (parts.empty())
    {
        format(text);
        return {};
    }
    // Markdown 解析会吃掉反斜线、下划线与星号。用不在输入中的字符临时隔离公式。
    std::wstring masked;
    size_t from = 0;
    for (size_t i = 0; i < parts.size(); ++i)
    {
        masked.append(text, from, parts[i].start - from);
        masked += static_cast<wchar_t>(MARK + i);
        from = parts[i].end;
    }
    masked.append(text, from);
    format(masked);
    std::wstring out;
    std::vector<Span> spans;
    size_t index = 0;
    for (size_t pos = 0; pos < masked.size(); ++pos)
    {
        const auto c = masked[pos];
        if (c < MARK || c >= MARK + MAX_SPANS)
        {
            out += c;
            continue;
        }
        // 链接目标、实体或被 Markdown 隐藏的内容可能改变标记的数量或顺序。
        if (index == parts.size() || c != MARK + index)
        {
            format(text);
            return {};
        }
        const auto& fragment = parts[index++];
        const size_t length = fragment.end - fragment.start;
        if (fragment.block && !out.empty() && out.back() != L'\n')
            out += L'\n';
        const size_t start = out.size();
        out.append(text, fragment.start, length);
        spans.push_back({start, length, fragment.block, fragment.delimiter});
        if (fragment.block && pos + 1 < masked.size() && masked[pos + 1] != L'\n' && masked[pos + 1] != L'\r')
            out += L'\n';
    }
    if (index != parts.size())
    {
        format(text);
        return {};
    }
    text.swap(out);
    return spans;
}
