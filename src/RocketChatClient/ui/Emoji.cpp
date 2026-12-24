#include "pch.h"
#include "Emoji.h"
#include "Theme.h"
#include <algorithm>
#include <cmath>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <string_view>
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "d2d1.lib")

using Microsoft::WRL::ComPtr;
struct Emoji::Layout
{
    ComPtr<IDWriteTextLayout> run;
};

void Emoji::Expand(std::wstring& text)
{
    if (text.find(L':') == std::wstring::npos || text.size() > 24576) return;
    std::wstring result;
    size_t from = 0;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] != L':') continue;
        const auto end = text.find(L':', i + 1);
        if (end == std::wstring::npos) break;
        if (end - i > 30) continue;
        const std::wstring_view name(text.data() + i + 1, end - i - 1);
        const wchar_t* value = nullptr;
        if (name == L"+1") value = L"👍";
        else if (name == L"-1") value = L"👎";
        else if (name == L"slightly_smiling_face") value = L"🙂";
        else for (const auto& item : Palette) if (name == item.name) { value = item.value; break; }
        if (!value) continue;
        result.append(text, from, i - from);
        result += value;
        from = end + 1;
        i = end;
    }
    if (from) { result.append(text, from); text.swap(result); }
}

std::shared_ptr<Emoji::Layout> Emoji::Measure(const std::wstring& text, int wrap, int& width, int& height)
{
    auto symbol = [](wchar_t c) { return (c >= 0xd83c && c <= 0xd83e) || (c >= 0x2600 && c <= 0x27bf); };
    if (text.size() > 4096 || !std::any_of(text.begin(), text.end(), symbol)) return {};
    static ComPtr<IDWriteFactory> factory;
    if (!factory && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                          reinterpret_cast<IUnknown**>(factory.GetAddressOf())))) return {};
    auto layout = std::make_shared<Layout>();
    ComPtr<IDWriteTextFormat> format;
    const bool single = text.size() <= 2 && symbol(text[0]);
    if (FAILED(factory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                       single ? 30.f : 15.f, L"zh-CN", &format)) ||
        FAILED(factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format.Get(),
                                         static_cast<float>(wrap), 8192.f, &layout->run))) return {};
    for (UINT32 i = 0; i < text.size(); ++i)
    {
        if (!symbol(text[i])) continue;
        UINT32 n = IS_HIGH_SURROGATE(text[i]) && i + 1 < text.size() && IS_LOW_SURROGATE(text[i + 1]) ? 2 : 1;
        layout->run->SetFontFamilyName(L"Segoe UI Emoji", DWRITE_TEXT_RANGE{i, n});
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->run->GetMetrics(&metrics)) || metrics.height > 4096.f) return {};
    width = (std::min)(wrap, static_cast<int>(std::ceil(metrics.widthIncludingTrailingWhitespace)) + 2);
    height = static_cast<int>(std::ceil(metrics.height)) + 2;
    return layout;
}

bool Emoji::Draw(const Layout& layout, HDC dc, const RECT& area, COLORREF background)
{
    static ComPtr<ID2D1Factory> factory;
    static ComPtr<ID2D1DCRenderTarget> target;
    if (!factory && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf()))) return false;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
    if (!target && FAILED(factory->CreateDCRenderTarget(&props, &target))) return false;
    if (FAILED(target->BindDC(dc, &area))) return false;
    auto color = [](COLORREF rgb) {
        return D2D1::ColorF(GetRValue(rgb) / 255.f, GetGValue(rgb) / 255.f, GetBValue(rgb) / 255.f);
    };
    ComPtr<ID2D1SolidColorBrush> ink;
    if (FAILED(target->CreateSolidColorBrush(color(Theme::Ink), &ink))) return false;
    target->BeginDraw();
    target->Clear(color(background));
    target->DrawTextLayout(D2D1::Point2F(1.f, 1.f), layout.run.Get(), ink.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    if (SUCCEEDED(target->EndDraw())) return true;
    target.Reset();
    return false;
}
