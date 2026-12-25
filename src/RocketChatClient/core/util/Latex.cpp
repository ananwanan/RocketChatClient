#include "Latex.h"
#include <algorithm>
#include <string_view>
#include <utility>

namespace
{
using Latex::Kind;
using Latex::Node;
using View = std::wstring_view;
constexpr size_t MAX_FORMULA = 1024;
constexpr size_t MAX_SPANS = 32;
constexpr wchar_t MARK = 0xe000;

bool Letter(wchar_t c)
{
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

bool Space(wchar_t c)
{
    return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r';
}

// 仅解释白名单中的排版指令。不执行宏、文件操作或外部命令。
View Symbol(View name)
{
    static constexpr std::pair<View, View> symbols[] = {
        {L"alpha", L"α"},
        {L"beta", L"β"},
        {L"gamma", L"γ"},
        {L"delta", L"δ"},
        {L"epsilon", L"ϵ"},
        {L"varepsilon", L"ε"},
        {L"zeta", L"ζ"},
        {L"eta", L"η"},
        {L"theta", L"θ"},
        {L"vartheta", L"ϑ"},
        {L"iota", L"ι"},
        {L"kappa", L"κ"},
        {L"lambda", L"λ"},
        {L"mu", L"μ"},
        {L"nu", L"ν"},
        {L"xi", L"ξ"},
        {L"pi", L"π"},
        {L"rho", L"ρ"},
        {L"sigma", L"σ"},
        {L"tau", L"τ"},
        {L"upsilon", L"υ"},
        {L"phi", L"ϕ"},
        {L"varphi", L"φ"},
        {L"chi", L"χ"},
        {L"psi", L"ψ"},
        {L"omega", L"ω"},
        {L"Gamma", L"Γ"},
        {L"Delta", L"Δ"},
        {L"Theta", L"Θ"},
        {L"Lambda", L"Λ"},
        {L"Xi", L"Ξ"},
        {L"Pi", L"Π"},
        {L"Sigma", L"Σ"},
        {L"Upsilon", L"Υ"},
        {L"Phi", L"Φ"},
        {L"Psi", L"Ψ"},
        {L"Omega", L"Ω"},
        {L"sum", L"∑"},
        {L"prod", L"∏"},
        {L"int", L"∫"},
        {L"iint", L"∬"},
        {L"oint", L"∮"},
        {L"infty", L"∞"},
        {L"partial", L"∂"},
        {L"nabla", L"∇"},
        {L"pm", L"±"},
        {L"mp", L"∓"},
        {L"cdot", L" · "},
        {L"times", L" × "},
        {L"div", L" ÷ "},
        {L"le", L" ≤ "},
        {L"leq", L" ≤ "},
        {L"ge", L" ≥ "},
        {L"geq", L" ≥ "},
        {L"neq", L" ≠ "},
        {L"ne", L" ≠ "},
        {L"approx", L" ≈ "},
        {L"equiv", L" ≡ "},
        {L"propto", L" ∝ "},
        {L"sim", L" ∼ "},
        {L"to", L" → "},
        {L"rightarrow", L" → "},
        {L"leftarrow", L" ← "},
        {L"Rightarrow", L" ⇒ "},
        {L"Leftrightarrow", L" ⇔ "},
        {L"iff", L" ⇔ "},
        {L"in", L" ∈ "},
        {L"notin", L" ∉ "},
        {L"cup", L" ∪ "},
        {L"cap", L" ∩ "},
        {L"subset", L" ⊂ "},
        {L"subseteq", L" ⊆ "},
        {L"forall", L"∀"},
        {L"exists", L"∃"},
        {L"emptyset", L"∅"},
        {L"land", L" ∧ "},
        {L"lor", L" ∨ "},
        {L"neg", L"¬"},
        {L"circ", L"∘"},
        {L"angle", L"∠"},
        {L"ldots", L"…"},
        {L"dots", L"…"},
        {L"cdots", L"⋯"},
        {L"langle", L"⟨"},
        {L"rangle", L"⟩"},
        {L"vert", L"|"},
        {L"Vert", L"‖"},
        {L"|", L"‖"},
        {L"quad", L" "},
        {L"qquad", L"  "},
        {L",", L" "},
        {L";", L" "},
        {L":", L" "},
        {L" ", L" "},
        {L"{", L"{"},
        {L"}", L"}"},
        {L"%", L"%"},
        {L"$", L"$"},
        {L"_", L"_"},
        {L"#", L"#"},
        {L"&", L"&"}};
    for (const auto& item : symbols)
        if (item.first == name)
            return item.second;
    for (View fn :
         {L"sin", L"cos", L"tan", L"cot", L"arcsin", L"arccos", L"arctan", L"sinh", L"cosh", L"log", L"ln", L"exp",
          L"lim", L"min", L"max", L"det", L"gcd"})
        if (fn == name)
            return fn;
    return {};
}

class Parser
{
    View mInput;
    size_t mPos = 0;
    int mBudget = 256;
    bool mValid = true;

    wchar_t Peek() const { return mPos < mInput.size() ? mInput[mPos] : 0; }

    void Skip()
    {
        while (Space(Peek()))
            ++mPos;
    }

    Node Invalid()
    {
        mValid = false;
        return {};
    }

    Node Atom(int depth)
    {
        Skip();
        if (!mValid || depth > 16 || --mBudget < 0 || !Peek())
            return Invalid();
        const auto c = mInput[mPos++];
        if (c == L'{')
        {
            auto group = Row(depth + 1);
            if (Peek() != L'}')
                return Invalid();
            ++mPos;
            return group;
        }
        if (c == L'}' || c == L'_' || c == L'^' || c == L'$' || c == L'&' || c == L'%')
            return Invalid();
        if (c != L'\\')
        {
            std::wstring value(1, c);
            if (c >= 0xd800 && c <= 0xdbff && Peek() >= 0xdc00 && Peek() <= 0xdfff)
                value += mInput[mPos++];
            if (c == L'=' || c == L'<' || c == L'>' || c == L'+')
                value = L" " + value + L" ";
            if (c == L'-')
                value = L"−";
            return {Kind::Text, std::move(value), {}};
        }
        if (!Peek())
            return Invalid();
        const size_t start = mPos;
        if (Letter(Peek()))
            while (Letter(Peek()))
                ++mPos;
        else
            ++mPos;
        const auto command = mInput.substr(start, mPos - start);
        Node result;
        if (command == L"frac" || command == L"dfrac" || command == L"tfrac")
        {
            result.kind = Kind::Fraction;
            result.children.push_back(Atom(depth + 1));
            result.children.push_back(Atom(depth + 1));
        }
        else if (command == L"sqrt" || command == L"overline" || command == L"bar" || command == L"underline")
        {
            result.kind =
                command == L"sqrt" ? Kind::Radical
                : command == L"underline"
                    ? Kind::Underline
                    : Kind::Overline;
            Skip();
            if (Peek() == L'[' && result.kind == Kind::Radical)
                return Invalid();
            result.children.push_back(Atom(depth + 1));
        }
        else if (command == L"text" || command == L"mathrm" || command == L"operatorname")
        {
            Skip();
            if (Peek() != L'{')
                return Invalid();
            const auto first = ++mPos;
            while (Peek() && Peek() != L'}' && Peek() != L'{' && Peek() != L'\\')
                ++mPos;
            if (Peek() != L'}')
                return Invalid();
            result.kind = Kind::Text;
            result.text = mInput.substr(first, mPos - first);
            ++mPos;
        }
        else if (command == L"left" || command == L"right")
            return Atom(depth + 1);
        else if (command != L"displaystyle" && command != L"!")
        {
            const auto symbol = Symbol(command);
            if (symbol.empty())
                return Invalid();
            result.kind = Kind::Text;
            result.text = symbol;
        }
        return result;
    }

    Node Row(int depth)
    {
        Node row;
        Skip();
        while (mValid && Peek() && Peek() != L'}')
        {
            auto base = Atom(depth);
            Skip();
            if (Peek() == L'^' || Peek() == L'_')
            {
                Node scripts;
                scripts.kind = Kind::Scripts;
                scripts.children.resize(3);
                scripts.children[0] = std::move(base);
                bool used[3]{};
                while (mValid && (Peek() == L'^' || Peek() == L'_'))
                {
                    const int slot = mInput[mPos++] == L'^' ? 1 : 2;
                    if (used[slot])
                        return Invalid();
                    used[slot] = true;
                    scripts.children[slot] = Atom(depth + 1);
                    Skip();
                }
                base = std::move(scripts);
            }
            // 合并连续字符，减少 DirectWrite 子布局数。
            if (base.kind == Kind::Text && !row.children.empty() && row.children.back().kind == Kind::Text)
                row.children.back().text += base.text;
            else
                row.children.push_back(std::move(base));
        }
        return row;
    }

public:
    explicit Parser(View input) : mInput(input) {}

    Node Parse()
    {
        auto result = Row(0);
        return mValid && mPos == mInput.size() ? std::move(result) : Node{};
    }
};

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
        const auto expression = View(text).substr(fragment.start + fragment.delimiter, length - 2 * fragment.delimiter);
        auto root = Parser(expression).Parse();
        if (fragment.block && !out.empty() && out.back() != L'\n')
            out += L'\n';
        const size_t start = out.size();
        out.append(text, fragment.start, length);
        if (!root.children.empty())
        {
            // 内嵌对象不能跨 DirectWrite 段落。只规范化预览中的换行，消息原文不变。
            for (size_t i = start; i < out.size(); ++i)
                if (out[i] == L'\r' || out[i] == L'\n')
                    out[i] = L' ';
            spans.push_back({start, length, fragment.block, std::move(root)});
        }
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
