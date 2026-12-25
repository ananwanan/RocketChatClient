#include "pch.h"
#include "Emoji.h"
#include "Theme.h"
#include "MathLayout.h"
#include <algorithm>
#include <cmath>
#include <vector>
#include <d2d1.h>
#include <dwrite_3.h>
#include "resource.h"
#include <wrl/client.h>
#include <string_view>
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "d2d1.lib")

using Microsoft::WRL::ComPtr;

struct Emoji::Layout
{
    ComPtr<IDWriteTextLayout> run;
};

namespace
{
struct Alias
{
    std::wstring_view name, value;
};

const Alias aliases[] = {
#include "../../../third_party/gemoji/aliases.inc"
};

// AddFontMemResourceEx 只对 GDI 可见，给 DirectWrite 注册同一份 MiSans。
struct BodyFonts
{
    ComPtr<IDWriteFactory5> factory;
    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    ComPtr<IDWriteFontCollection1> fonts;
    ComPtr<IDWriteFontCollection> system;

    BodyFonts(IDWriteFactory* base)
    {
        base->GetSystemFontCollection(&system);
        auto module = AfxGetResourceHandle();
        auto res = ::FindResource(module, MAKEINTRESOURCE(IDR_MISANS), RT_RCDATA);
        if (!res || FAILED(base->QueryInterface(IID_PPV_ARGS(&factory))))
            return;
        auto bytes = ::LockResource(::LoadResource(module, res));
        ComPtr<IDWriteFontFile> file;
        ComPtr<IDWriteFontSetBuilder1> builder;
        ComPtr<IDWriteFontSet> set;
        if (!bytes || FAILED(factory->CreateInMemoryFontFileLoader(&loader)) ||
            FAILED(factory->RegisterFontFileLoader(loader.Get())) ||
            FAILED(
                loader->CreateInMemoryFontFileReference(base, bytes, ::SizeofResource(module, res), nullptr, &file)) ||
            FAILED(factory->CreateFontSetBuilder(&builder)) || FAILED(builder->AddFontFile(file.Get())) ||
            FAILED(builder->CreateFontSet(&set)))
            return;
        factory->CreateFontCollectionFromFontSet(set.Get(), &fonts);
    }

    ~BodyFonts()
    {
        if (factory && loader)
            factory->UnregisterFontFileLoader(loader.Get());
    }
};
}

void Emoji::Expand(std::wstring& text)
{
    if (text.find(L':') == std::wstring::npos)
        return;
    std::wstring result;
    size_t from = 0, fence = 0;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == L'\\' && !fence)
        {
            ++i;
            continue;
        }
        if (text[i] == L'\x60')
        {
            size_t n = 1;
            while (i + n < text.size() && text[i + n] == L'\x60')
                ++n;
            if (!fence || fence == n)
                fence = fence ? 0 : n;
            i += n - 1;
            continue;
        }
        if (fence || text[i] != L':')
            continue;
        if (text.compare(i, 3, L"://") == 0)
        {
            i = text.find_first_of(L" \r\n\t)>", i);
            if (i == std::wstring::npos)
                break;
            continue;
        }
        auto end = text.find(L':', i + 1);
        if (end == std::wstring::npos)
            break;
        const std::wstring_view name(text.data() + i + 1, end - i - 1);
        auto p =
            std::lower_bound(std::begin(aliases), std::end(aliases), name, [](const Alias& a, std::wstring_view key) {
                return a.name < key;
            });
        if (p == std::end(aliases) || p->name != name)
            continue;
        result.append(text, from, i - from);
        result += p->value;
        from = end + 1;
        i = end;
    }
    if (from)
    {
        result.append(text, from);
        text.swap(result);
    }
}

UINT32 Emoji::Caret(const Layout& layout, int x, int y)
{
    BOOL trailing{}, inside{};
    DWRITE_HIT_TEST_METRICS hit{};
    if (FAILED(layout.run->HitTestPoint(float(x - 1), float(y - 1), &trailing, &inside, &hit)))
        return 0;
    return hit.textPosition + (trailing ? hit.length : 0);
}

std::shared_ptr<Emoji::Layout> Emoji::Measure(
    const std::wstring& text,
    int wrap,
    int& width,
    int& height,
    const std::vector<Latex::Span>& formulas)
{
    auto symbol = [](wchar_t c) {
        return (c >= 0xd83c && c <= 0xd83e) || (c >= 0x2600 && c <= 0x27bf);
    };
    if (text.empty())
        return {};
    static ComPtr<IDWriteFactory> factory;
    if (!factory &&
        FAILED(DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(factory.GetAddressOf()))))
        return {};
    static BodyFonts body(factory.Get());
    auto layout = std::make_shared<Layout>();
    ComPtr<IDWriteTextFormat> format;
    const bool single = text.size() <= 2 && symbol(text[0]);
    LOGFONT lf{};
    if (auto font = Theme::GetBodyFont())
        font->GetLogFont(&lf);
    const wchar_t* family = body.fonts ? L"MiSans" : lf.lfFaceName;
    UINT32 index{};
    BOOL present = FALSE;
    if (!body.fonts &&
        (!body.system || !*family || FAILED(body.system->FindFamilyName(family, &index, &present)) || !present))
        family = L"Microsoft YaHei UI";
    const float size = lf.lfHeight < 0 ? float(-lf.lfHeight) : 14.f;
    if (FAILED(factory->CreateTextFormat(
            family, body.fonts.Get(), DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            single ? 30.f : size, L"zh-CN", &format)) ||
        FAILED(factory->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format.Get(), static_cast<float>(wrap - 2), 10000000.f,
            &layout->run)))
        return {};
    layout->run->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    for (UINT32 i = 0; i < text.size(); ++i)
    {
        if (!symbol(text[i]))
            continue;
        UINT32 n = IS_HIGH_SURROGATE(text[i]) && i + 1 < text.size() && IS_LOW_SURROGATE(text[i + 1]) ? 2 : 1;
        if (body.fonts && body.system)
            layout->run->SetFontCollection(body.system.Get(), {i, n});
        layout->run->SetFontFamilyName(L"Segoe UI Emoji", DWRITE_TEXT_RANGE{i, n});
    }
    for (const auto& span : formulas)
        MathLayout::Attach(factory.Get(), layout->run.Get(), span, size, static_cast<float>(wrap - 2));
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->run->GetMetrics(&metrics)))
        return {};
    width = (std::min)(wrap, static_cast<int>(std::ceil(metrics.widthIncludingTrailingWhitespace)) + 2);
    height = static_cast<int>(std::ceil(metrics.height)) + 2;
    return layout;
}

bool Emoji::Draw(const Layout& layout, HDC dc, const RECT& area, COLORREF background, UINT32 first, UINT32 count)
{
    static ComPtr<ID2D1Factory> factory;
    static ComPtr<ID2D1DCRenderTarget> target;
    if (!factory && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())))
        return false;
    auto props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f,
        96.f);
    if (!target && FAILED(factory->CreateDCRenderTarget(&props, &target)))
        return false;
    RECT clip{}, visible{};
    if (!::GetClipBox(dc, &clip) || !::IntersectRect(&visible, &area, &clip))
        return true;
    if (FAILED(target->BindDC(dc, &visible)))
        return false;
    auto origin = D2D1::Point2F(float(area.left - visible.left + 1), float(area.top - visible.top + 1));
    auto color = [](COLORREF rgb) {
        return D2D1::ColorF(GetRValue(rgb) / 255.f, GetGValue(rgb) / 255.f, GetBValue(rgb) / 255.f);
    };
    ComPtr<ID2D1SolidColorBrush> ink;
    if (FAILED(target->CreateSolidColorBrush(color(Theme::Ink), &ink)))
        return false;
    ComPtr<ID2D1SolidColorBrush> highlight;
    std::vector<DWRITE_HIT_TEST_METRICS> spans;
    if (count && SUCCEEDED(target->CreateSolidColorBrush(color(Theme::Highlight), &highlight)))
    {
        UINT32 n = 0;
        layout.run->HitTestTextRange(first, count, origin.x, origin.y, nullptr, 0, &n);
        spans.resize(n);
        if (n && FAILED(layout.run->HitTestTextRange(first, count, origin.x, origin.y, spans.data(), n, &n)))
            spans.clear();
    }
    target->BeginDraw();
    target->Clear(color(background));
    for (const auto& s : spans)
        target->FillRectangle(D2D1::RectF(s.left, s.top, s.left + s.width, s.top + s.height), highlight.Get());
    target->DrawTextLayout(origin, layout.run.Get(), ink.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    if (SUCCEEDED(target->EndDraw()))
        return true;
    target.Reset();
    return false;
}
