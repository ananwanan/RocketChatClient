#include "JoyPixels.h"
#include "MathLayout.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <lodepng.h>
#include <map>
#include <memory>
#include <wrl/implements.h>

namespace
{
using View = std::wstring_view;

struct Sprite
{
    View text;
    const wchar_t* name;
    unsigned offset, bytes;
};

constexpr Sprite sprites[] = {
#include "../../../third_party/joypixels-11.0.0/sprites.inc"
};

const Sprite* Lookup(View text)
{
    auto it = std::lower_bound(std::begin(sprites), std::end(sprites), text, [](const Sprite& item, View key) {
        return item.text < key;
    });
    return it != std::end(sprites) && it->text == text ? it : nullptr;
}

// 一次消费完整序列。未知的 ZWJ 组合也一起交给系统，避免只将前半截替换成图片。
unsigned CodePoint(View text)
{
    if (text.empty())
        return 0;
    if (text.size() >= 2 && IS_SURROGATE_PAIR(text[0], text[1]))
        return 0x10000 + ((text[0] - 0xd800) << 10) + (text[1] - 0xdc00);
    return text[0];
}

size_t SequenceLength(View text)
{
    auto regional = [](unsigned c) {
        return c >= 0x1f1e6 && c <= 0x1f1ff;
    };
    size_t n = 0;
    for (;;)
    {
        const unsigned c = CodePoint(text.substr(n));
        n += c > 0xffff ? 2 : 1;
        if (regional(c) && regional(CodePoint(text.substr(n))))
            n += 2;
        while (n < text.size())
        {
            const unsigned next = CodePoint(text.substr(n));
            if (next == 0xfe0e || next == 0xfe0f || next == 0x20e3)
                ++n;
            else if ((next >= 0x1f3fb && next <= 0x1f3ff) || (next >= 0xe0020 && next <= 0xe007f))
                n += 2;
            else
                break;
        }
        if (n + 1 >= text.size() || text[n] != 0x200d)
            return n;
        ++n;
    }
}

struct Image
{
    unsigned side{};
    std::unique_ptr<unsigned char, decltype(&std::free)> pixels{nullptr, &std::free};

    bool Draw(ID2D1RenderTarget* target, D2D1_RECT_F area) const
    {
        const auto props =
            D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
        if (!target || FAILED(target->CreateBitmap(D2D1::SizeU(side, side), pixels.get(), side * 4, props, &bitmap)))
            return false;
        target->DrawBitmap(bitmap.Get(), area);
        return true;
    }
};

using Icon = std::shared_ptr<Image>;
using Images = std::map<const Sprite*, Icon>;
Images cache;
std::future<Images> loading;

Icon Decode(const unsigned char* data, size_t bytes)
{
    LodePNGState state;
    lodepng_state_init(&state);
    unsigned w = 0, h = 0;
    const auto error = lodepng_inspect(&w, &h, &state, data, bytes);
    lodepng_state_cleanup(&state);
    if (error || !w || w != h || w > 64)
        return {};
    auto image = std::make_shared<Image>();
    unsigned char* rgba = nullptr;
    const auto result = lodepng_decode32(&rgba, &w, &h, data, bytes);
    image->pixels.reset(rgba);
    if (result || !rgba)
        return {};
    image->side = w;
    for (unsigned i = 0; i < w * h * 4; i += 4)
    {
        std::swap(rgba[i], rgba[i + 2]);
        for (unsigned c = 0; c < 3; ++c)
            rgba[i + c] = static_cast<unsigned char>((rgba[i + c] * rgba[i + 3] + 127) / 255);
    }
    return image;
}

Images ReadPack(std::filesystem::path dir)
{
    Images images;
    if (!std::filesystem::is_directory(dir))
        return images;
    // 可直接解压官方目录，或只放所需的 PNG。
    if (std::filesystem::is_directory(dir / L"png" / L"64"))
        dir /= L"png/64";
    // 文件名只取自固定索引，不使用消息正文。最多读 3991 张，每张解码后最多 16 KiB。
    for (const auto& sprite : sprites)
    {
        const auto path = dir / (std::wstring(sprite.name) + L".png");
        std::error_code ec;
        const auto bytes = std::filesystem::file_size(path, ec);
        if (ec || !bytes || bytes > 65536)
            continue;
        std::vector<unsigned char> data(static_cast<size_t>(bytes));
        if (std::ifstream(path, std::ios::binary).read(reinterpret_cast<char*>(data.data()), data.size()))
            if (auto image = Decode(data.data(), data.size()))
                images.emplace(&sprite, std::move(image));
    }
    return images;
}

Icon Get(const Sprite& sprite)
{
    if (auto it = cache.find(&sprite); it != cache.end())
        return it->second;
    if (!sprite.bytes)
        return {};
    static const auto resource = FindResourceW(nullptr, L"EMOJIONE", RT_RCDATA);
    static const auto bytes = resource ? SizeofResource(nullptr, resource) : 0;
    static const auto data =
        bytes ? static_cast<const unsigned char*>(LockResource(LoadResource(nullptr, resource))) : nullptr;
    if (!data || sprite.offset > bytes || sprite.bytes > bytes - sprite.offset)
        return {};
    return cache.emplace(&sprite, Decode(data + sprite.offset, sprite.bytes)).first->second;
}

class InlineEmoji final
    : public Microsoft::WRL::
          RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDWriteInlineObject>
{
    Icon m_image;
    float m_side;

public:
    InlineEmoji(Icon image, float side) : m_image(std::move(image)), m_side(side) {}

    HRESULT STDMETHODCALLTYPE Draw(void*, IDWriteTextRenderer*, FLOAT x, FLOAT y, BOOL, BOOL rtl, IUnknown*) override
    {
        x = std::round(rtl ? x - m_side : x);
        y = std::round(y);
        return m_image->Draw(MathLayout::DrawingTarget(), D2D1::RectF(x, y, x + m_side, y + m_side)) ? S_OK : E_FAIL;
    }

    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override
    {
        *metrics = {m_side, m_side, m_side * .83f, FALSE};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* metrics) override
    {
        *metrics = {};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION* before, DWRITE_BREAK_CONDITION* after) override
    {
        *before = *after = DWRITE_BREAK_CONDITION_CAN_BREAK;
        return S_OK;
    }
};
}

void JoyPixels::LoadPack(const std::wstring& configFile) noexcept
{
    static bool started = false;
    if (started || configFile.empty())
        return;
    try
    {
        const auto dir = std::filesystem::path(configFile).parent_path() / L"joypixels";
        loading = std::async(std::launch::async, ReadPack, dir);
        started = true;
    }
    catch (...)
    {
        // 可选包失败不影响内嵌表情。
    }
}

bool JoyPixels::TakePack() noexcept
{
    try
    {
        if (!loading.valid() || loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return false;
        auto images = loading.get();
        if (images.empty())
            return false;
        cache.swap(images);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool JoyPixels::IsEmoji(View text)
{
    return !text.empty() && Lookup(text);
}

void JoyPixels::Apply(
    IDWriteTextLayout* layout,
    View text,
    const std::vector<Latex::Span>& formulas,
    IDWriteFontCollection* system)
{
    size_t formula = 0;
    for (size_t i = 0; i < text.size();)
    {
        while (formula < formulas.size() && formulas[formula].start + formulas[formula].length <= i)
            ++formula;
        if (formula < formulas.size() && formulas[formula].start <= i)
        {
            i = formulas[formula].start + formulas[formula].length;
            continue;
        }
        const auto c = text[i];
        // 普通汉字与 ASCII 不查表。数字、# 和 * 只有跟随变体选择符时才可能是表情。
        const bool candidate =
            (c >= 0x2000 && c < 0x3300) || (c >= 0xd83c && c <= 0xd83e) || c == 0xa9 || c == 0xae ||
            (i + 1 < text.size() && text[i + 1] == 0xfe0f);
        if (!candidate)
        {
            ++i;
            continue;
        }
        const auto n = SequenceLength(text.substr(i));
        const auto sprite = Lookup(text.substr(i, n));
        const DWRITE_TEXT_RANGE range{UINT32(i), UINT32(n)};
        i += n;
        if (!sprite && !(c >= 0xd83c && c <= 0xd83e) && !(c >= 0x2600 && c <= 0x27bf))
            continue;
        float em{};
        if (auto image = sprite ? Get(*sprite) : nullptr;
            image && SUCCEEDED(layout->GetFontSize(range.startPosition, &em)))
        {
            auto object = Microsoft::WRL::Make<InlineEmoji>(std::move(image), std::round(em * 1.2f));
            if (object && SUCCEEDED(layout->SetInlineObject(object.Get(), range)))
                continue;
        }
        if (system)
            layout->SetFontCollection(system, range);
        layout->SetFontFamilyName(L"Segoe UI Emoji", range);
    }
}

bool JoyPixels::Draw(ID2D1RenderTarget* target, View text, D2D1_RECT_F cell, float side)
{
    const auto sprite = Lookup(text);
    if (!sprite)
        return false;
    const auto image = Get(*sprite);
    const float x = std::round((cell.left + cell.right - side) / 2);
    const float y = std::round((cell.top + cell.bottom - side) / 2);
    return image && image->Draw(target, D2D1::RectF(x, y, x + side, y + side));
}
