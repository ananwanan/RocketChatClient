#include "test_assert.h"
#include "core/util/Latex.h"
#include "ui/MathLayout.h"
#include <wrl/client.h>

#pragma comment(lib, "dwrite.lib")

namespace
{
using Microsoft::WRL::ComPtr;

void Plain(std::wstring&) {}

class PreviewLayout
{
    ComPtr<IDWriteFactory> m_factory;
    ComPtr<IDWriteTextFormat> m_format;

public:
    bool Create()
    {
        return SUCCEEDED(DWriteCreateFactory(
                   DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                   reinterpret_cast<IUnknown**>(m_factory.GetAddressOf()))) &&
               SUCCEEDED(m_factory->CreateTextFormat(
                   L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                   DWRITE_FONT_STRETCH_NORMAL, 16, L"zh-CN", &m_format));
    }

    bool Render(std::wstring text, float width = 520.f, float* height = nullptr)
    {
        const auto spans = Latex::Preview(text, Plain);
        if (spans.size() != 1)
            return false;
        const auto& span = spans.front();
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(MathLayout::CreateLayout(m_factory.Get(), m_format.Get(), text, spans, width, &layout)))
            return false;
        ComPtr<IDWriteInlineObject> object;
        DWRITE_TEXT_RANGE range{};
        TEST_ASSERT(SUCCEEDED(layout->GetInlineObject(UINT32(span.start), &object, &range)));
        if (!object)
            return false;
        TEST_ASSERT(range.startPosition == span.start && range.length == span.length);
        DWRITE_INLINE_OBJECT_METRICS metrics{};
        TEST_ASSERT(SUCCEEDED(object->GetMetrics(&metrics)));
        TEST_ASSERT(
            metrics.width > 0 && metrics.width <= width && metrics.baseline > 0 && metrics.baseline <= metrics.height);
        DWRITE_HIT_TEST_METRICS hit{};
        FLOAT x{}, y{};
        TEST_ASSERT(SUCCEEDED(layout->HitTestTextPosition(UINT32(span.start), FALSE, &x, &y, &hit)));
        TEST_ASSERT(hit.textPosition == span.start && hit.length == span.length && !hit.isText);
        if (height)
            *height = metrics.height;
        return true;
    }
};
}

int RunLatexTests()
{
    const int before = testutil::FailureCount();
    std::wstring text = LR"(中文 $x_i^2$，\(\alpha+\beta\))";
    const auto inlineMath = Latex::Preview(text, [](std::wstring& body) { body.insert(0, L"前缀"); });
    TEST_ASSERT(inlineMath.size() == 2);
    if (inlineMath.size() == 2)
    {
        const auto& first = inlineMath.front();
        TEST_ASSERT(!first.block && text.substr(first.start, first.length) == L"$x_i^2$");
        TEST_ASSERT(first.delimiter == 1);
        TEST_ASSERT(
            inlineMath.back().delimiter == 2 &&
            text.substr(inlineMath.back().start, inlineMath.back().length) == LR"(\(\alpha+\beta\))");
    }
    text = L"前$$\n\\frac{1}{\\sqrt{x}}\n$$后";
    const auto display = Latex::Preview(text, Plain);
    TEST_ASSERT(
        display.size() == 1 && display[0].block &&
        text.substr(display[0].start, display[0].length) == L"$$\n\\frac{1}{\\sqrt{x}}\n$$");
    TEST_ASSERT(text.find(L"前\n$$") == 0 && text.find(L"$$\n后") != std::wstring::npos);
    for (const auto input :
         {L"\x60$x$\x60", L"~~~cpp\n$x$\n~~~", L"\\$5 and $10", L"$5 to $20", L"$x^2", L"[link](https://a/$b$)"})
    {
        text = input;
        TEST_ASSERT(Latex::Preview(text, Plain).empty() && text == input);
    }
    text = L"$" + std::wstring(1025, L'x') + L"$";
    TEST_ASSERT(Latex::Preview(text, Plain).empty());
    text.clear();
    for (int n = 0; n < 40; ++n)
        text += L"$x$ ";
    TEST_ASSERT(Latex::Preview(text, Plain).size() == 32);

    PreviewLayout preview;
    const bool ready = preview.Create();
    TEST_ASSERT(ready);
    if (!ready)
        return testutil::FailureCount() - before;
    TEST_ASSERT(preview.Render(L"前$$\n\\frac{1}{\\sqrt{x}}\n$$后"));
    float single{}, matrix{};
    TEST_ASSERT(preview.Render(L"中文 $x_i^2$ 正文", 520, &single));
    TEST_ASSERT(preview.Render(LR"(\[\begin{pmatrix}1&2\\3&4\end{pmatrix}\])", 520, &matrix));
    TEST_ASSERT(matrix > single);
    TEST_ASSERT(preview.Render(LR"($$\frac{1}{\sqrt{x}}$$)"));
    TEST_ASSERT(preview.Render(LR"(\(\alpha+\beta\))"));
    TEST_ASSERT(preview.Render(LR"($\sqrt[3]{x}$)"));
    TEST_ASSERT(preview.Render(LR"($\sum_{i=1}^{n}i$)"));
    const std::wstring gaussian = LR"(\int_{-\infty}^{+\infty}e^{-x^2}\,dx=\sqrt{\pi})";
    TEST_ASSERT(preview.Render(L"$$\n" + gaussian + L"\n$$"));
    TEST_ASSERT(preview.Render(L"$$\r\n" + gaussian + L"\r\n$$"));
    TEST_ASSERT(preview.Render(LR"($\int_0^1 x\,dx$)"));
    TEST_ASSERT(preview.Render(LR"($\oint+\iint+\iiint+\iiiint+\idotsint$)"));
    TEST_ASSERT(preview.Render(LR"($\left(\dfrac{a}{b}\right)$)"));
    TEST_ASSERT(preview.Render(LR"($\binom{n}{k}$)"));
    TEST_ASSERT(preview.Render(LR"($$\begin{aligned}a&=1\\b&=2\end{aligned}$$)"));
    TEST_ASSERT(preview.Render(LR"($\vec{v}+\hat{x}$)"));
    TEST_ASSERT(!preview.Render(L"$x_i^2$", 2));
    TEST_ASSERT(!preview.Render(L"$" + std::wstring(100, L'{') + L"x" + std::wstring(100, L'}') + L"$"));
    for (const auto input :
         {LR"($\unknown{1}$)", LR"($\sqrt[3]$)", LR"($\frac{a}{}$)", LR"($\begin{matrix}\end{matrix}$)",
          LR"($\begin{matrix}1&2\\3\end{matrix}$)", LR"($\left(x$)", LR"($\frac{a}$)", LR"($x_{2$)", LR"($\sqrt$)",
          LR"($\input{foo}$)", LR"($\includegraphics{test.png}$)", LR"($\newcommand{\evil}{1}$)",
          LR"($\magnification{100}$)", LR"($\begin{array}{cc}a&b\end{array}$)", LR"($\begin{matrix}1\end{cases}$)"})
    {
        TEST_ASSERT(!preview.Render(input));
    }
    TEST_ASSERT(preview.Render(LR"($$\begin{cases}x&x>0\\0&x=0\end{cases}$$)"));
    TEST_ASSERT(preview.Render(LR"($\overline{AB}+\underline{a}$)"));
    TEST_ASSERT(preview.Render(LR"($\text{中文}+\mathrm{m}$)"));
    TEST_ASSERT(preview.Render(L"$x^2+y^2=z^2$"));
    return testutil::FailureCount() - before;
}
