#include "test_assert.h"
#include "ui/Emoji.h"
#include "ui/JoyPixels.h"
#include "ui/MathLayout.h"
#include <algorithm>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace
{
void CheckLayout()
{
    ComPtr<IDWriteFactory> factory;
    ComPtr<IDWriteTextFormat> format;
    const bool ready =
        SUCCEEDED(DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(factory.GetAddressOf()))) &&
        SUCCEEDED(factory->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 16,
            L"zh-CN", &format));
    TEST_ASSERT(ready);
    if (!ready)
        return;
    std::wstring body =
        L"0123 © 👍🏽🇨🇳❤️1️⃣👨‍👩‍👧‍👦 👩‍💻 😀‍😀 $😂$";
    const auto formulas = Latex::Preview(body, Emoji::Expand);
    ComPtr<IDWriteTextLayout> layout;
    TEST_ASSERT(SUCCEEDED(MathLayout::CreateLayout(factory.Get(), format.Get(), body, formulas, 600, &layout)));
    if (!layout)
        return;
    JoyPixels::Apply(layout.Get(), body, formulas, nullptr);
    for (std::wstring_view symbol : {L"👍🏽", L"🇨🇳", L"❤️", L"1️⃣", L"👨‍👩‍👧‍👦"})
    {
        const auto pos = static_cast<UINT32>(body.find(symbol));
        ComPtr<IDWriteInlineObject> object;
        DWRITE_TEXT_RANGE range{};
        TEST_ASSERT(SUCCEEDED(layout->GetInlineObject(pos, &object, &range)));
        TEST_ASSERT(object && range.startPosition == pos && range.length == symbol.size());
        DWRITE_HIT_TEST_METRICS hit{};
        FLOAT x{}, y{};
        TEST_ASSERT(SUCCEEDED(layout->HitTestTextPosition(pos, FALSE, &x, &y, &hit)));
        TEST_ASSERT(!hit.isText && hit.length == symbol.size() && hit.textPosition == pos);
    }
    for (auto symbol : {L"0123", L"©", L"👩‍💻", L"😀‍😀", L"😂"})
    {
        ComPtr<IDWriteInlineObject> object;
        DWRITE_TEXT_RANGE range{};
        TEST_ASSERT(SUCCEEDED(layout->GetInlineObject(static_cast<UINT32>(body.find(symbol)), &object, &range)));
        // 公式可以整体内嵌或回退为文本，但不能将其中的表情单独替换成图片。
        TEST_ASSERT(
            !object ||
            (std::wstring_view(symbol) == L"😂" && range.startPosition == body.find(L'$') && range.length == 4));
    }
}
}

/// 验证表情短码兼容性、完整序列和气泡命中范围。
int RunEmojiTests()
{
    const int before = testutil::FailureCount();
    const auto aliases = Emoji::Aliases();
    TEST_ASSERT(aliases.size() == 6989);
    TEST_ASSERT(std::all_of(aliases.begin(), aliases.end(), [](auto a) {
        return a.name.size() + 2 <= 128 && !a.value.empty();
    }));
    TEST_ASSERT(std::adjacent_find(aliases.begin(), aliases.end(), [](auto a, auto b) {
                    return a.name >= b.name;
                }) == aliases.end());
    std::wstring text =
        LR"(:thumbsup_tone3::woman_technologist_tone3: :om: :+1: `:joy:` \:joy: https://local/:joy: :unknown:)";
    Emoji::Expand(text);
    TEST_ASSERT(text == LR"(👍🏽👩🏽‍💻 🕉️ 👍 `:joy:` \:joy: https://local/:joy: :unknown:)");
    TEST_ASSERT(JoyPixels::IsEmoji(L"👩🏽‍💻") && JoyPixels::IsEmoji(L"❤️"));
    TEST_ASSERT(!JoyPixels::IsEmoji(L"1") && !JoyPixels::IsEmoji(L"🙂🙂"));
    CheckLayout();
    return testutil::FailureCount() - before;
}
