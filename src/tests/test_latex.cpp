#include "test_assert.h"
#include "core/util/Latex.h"

int RunLatexTests()
{
    const int before = testutil::FailureCount();
    auto plain = [](std::wstring&) {};
    std::wstring text = LR"(中文 $x_i^2$，\(\alpha+\beta\))";
    const auto inlineMath = Latex::Preview(text, [](std::wstring& body) { body.insert(0, L"前缀"); });
    TEST_ASSERT(inlineMath.size() == 2);
    if (inlineMath.size() == 2)
    {
        const auto& first = inlineMath.front();
        TEST_ASSERT(!first.block && text.substr(first.start, first.length) == L"$x_i^2$");
        TEST_ASSERT(first.root.children.front().kind == Latex::Kind::Scripts);
        TEST_ASSERT(inlineMath.back().root.children.front().text == L"α + β");
    }
    text = L"前$$\n\\frac{1}{\\sqrt{x}}\n$$后";
    auto display = Latex::Preview(text, plain);
    TEST_ASSERT(display.size() == 1 && display[0].block &&
                display[0].root.children.front().kind == Latex::Kind::Fraction);
    TEST_ASSERT(text.find(L"前\n$$") == 0 && text.find(L"$$\n后") != std::wstring::npos);
    text = LR"(\[x^2+y^2=z^2\])";
    TEST_ASSERT(Latex::Preview(text, plain).size() == 1);
    for (const auto input : {L"\x60$x$\x60", L"~~~cpp\n$x$\n~~~", L"\\$5 and $10", L"$5 to $20",
                             L"$\\unknown{1}$", L"$\\frac{a}$", L"$x_{2$", L"$x^2", L"[link](https://a/$b$)"})
    {
        text = input;
        TEST_ASSERT(Latex::Preview(text, plain).empty() && text == input);
    }
    text = L"$" + std::wstring(100, L'{') + L"x" + std::wstring(100, L'}') + L"$";
    TEST_ASSERT(Latex::Preview(text, plain).empty());
    return testutil::FailureCount() - before;
}
