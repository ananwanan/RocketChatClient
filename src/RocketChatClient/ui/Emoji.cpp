#include "pch.h"
#include "Emoji.h"
#include "JoyPixels.h"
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
    DWRITE_TEXT_RANGE quote{};
    std::vector<DWRITE_TEXT_RANGE> mentions;
};

namespace
{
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
    const std::vector<Latex::Span>& formulas,
    size_t quoteLength,
    std::span<const Mention> mentions)
{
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
    const bool single = JoyPixels::IsEmoji(text);
    LOGFONT lf{};
    if (auto font = Theme::GetBodyFont())
        font->GetLogFont(&lf);
    const wchar_t* family = lf.lfFaceName;
    auto* embedded = !_wcsicmp(family, L"MiSans") ? body.fonts.Get() : nullptr;
    UINT32 index{};
    BOOL present = FALSE;
    if (!embedded &&
        (!body.system || !*family || FAILED(body.system->FindFamilyName(family, &index, &present)) || !present))
        family = L"Microsoft YaHei UI";
    const float size = static_cast<float>(Theme::ChatPx(MESSAGE_FONT_SIZE));
    if (FAILED(factory->CreateTextFormat(
            family, embedded, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            single ? size * 2 : size, L"zh-CN", &format)) ||
        FAILED(
            MathLayout::CreateLayout(
                factory.Get(), format.Get(), text, formulas, static_cast<float>(wrap - 2), &layout->run)))
        return {};
    layout->run->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    if (quoteLength)
    {
        layout->quote.length = static_cast<UINT32>((std::min)(quoteLength, text.size()));
        layout->run->SetFontSize(size - 2.f, layout->quote);
    }
    for (const auto& mention : mentions)
        layout->mentions.push_back({static_cast<UINT32>(mention.start), static_cast<UINT32>(mention.length)});
    JoyPixels::Apply(layout->run.Get(), text, formulas, embedded ? body.system.Get() : nullptr);
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->run->GetMetrics(&metrics)))
        return {};
    width = (std::min)(wrap, static_cast<int>(std::ceil(metrics.widthIncludingTrailingWhitespace)) + 2);
    height = static_cast<int>(std::ceil(metrics.height)) + 2;
    return layout;
}

bool Emoji::Draw(
    const Layout& layout,
    HDC dc,
    const RECT& area,
    COLORREF background,
    COLORREF foreground,
    UINT32 first,
    UINT32 count)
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
    if (FAILED(target->CreateSolidColorBrush(color(foreground), &ink)))
        return false;
    ComPtr<ID2D1SolidColorBrush> highlight;
    std::vector<DWRITE_HIT_TEST_METRICS> spans;
    // 夜间本人的蓝色气泡和默认蓝色选区很接近，改用更深的蓝色显示选中文字。
    const COLORREF selection = Theme::Dark && background == Theme::Self ? RGB(0, 49, 107) : Theme::Highlight;
    if (count && SUCCEEDED(target->CreateSolidColorBrush(color(selection), &highlight)))
    {
        UINT32 n = 0;
        layout.run->HitTestTextRange(first, count, origin.x, origin.y, nullptr, 0, &n);
        spans.resize(n);
        if (n && FAILED(layout.run->HitTestTextRange(first, count, origin.x, origin.y, spans.data(), n, &n)))
            spans.clear();
    }
    // 摘要和正文共享同一份布局，换行、选区和复制位置无需换算。
    ComPtr<ID2D1SolidColorBrush> quoteInk;
    if (layout.quote.length && !count && SUCCEEDED(target->CreateSolidColorBrush(color(foreground), &quoteInk)))
    {
        quoteInk->SetOpacity(.82f);
        layout.run->SetDrawingEffect(quoteInk.Get(), layout.quote);
    }
    ComPtr<ID2D1SolidColorBrush> mentionInk;
    const auto mentionColor =
        !Theme::Dark ? RGB(0, 80, 177)
        : background == Theme::Self
            ? RGB(255, 234, 125)
            : RGB(117, 201, 255);
    if (!layout.mentions.empty() && SUCCEEDED(target->CreateSolidColorBrush(color(mentionColor), &mentionInk)))
    {
        for (const auto& range : layout.mentions)
            layout.run->SetDrawingEffect(mentionInk.Get(), range);
        if (count)
            layout.run->SetDrawingEffect(nullptr, {first, count});
    }
    target->BeginDraw();
    target->Clear(color(background));
    for (const auto& s : spans)
        target->FillRectangle(D2D1::RectF(s.left, s.top, s.left + s.width, s.top + s.height), highlight.Get());
    MathLayout::DrawTextLayout(target.Get(), origin, layout.run.Get(), ink.Get());
    if (quoteInk)
        layout.run->SetDrawingEffect(nullptr, layout.quote);
    if (mentionInk)
        for (const auto& range : layout.mentions)
            layout.run->SetDrawingEffect(nullptr, range);
    if (SUCCEEDED(target->EndDraw()))
        return true;
    target.Reset();
    return false;
}
