#include "ImageCodec.h"
#include <algorithm>
#include <cstdlib>
#include <memory>
#include <utility>
#include <wincodec.h>
#include <wrl/client.h>
#include <lodepng.h>
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize2.h>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace ImageCodec
{
namespace
{
using Microsoft::WRL::ComPtr;
using PngBuffer = std::unique_ptr<unsigned char, decltype(&std::free)>;
constexpr unsigned MAX_SIDE = 16384;
constexpr unsigned MAX_PIXELS = 64000000;
// 限制单张图用于缩放的完整 RGBA 缓冲区为 32 MiB，大图交给 WIC 的缩放解码路径。
constexpr unsigned MAX_RESIZE_PIXELS = 8u * 1024 * 1024;

bool ValidSize(unsigned w, unsigned h)
{
    return w && h && w <= MAX_SIDE && h <= MAX_SIDE && w * h <= MAX_PIXELS;
}

bool InspectPng(const std::string& bytes, unsigned& w, unsigned& h)
{
    LodePNGState state;
    lodepng_state_init(&state);
    const auto error =
        lodepng_inspect(&w, &h, &state, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
    lodepng_state_cleanup(&state);
    return !error && ValidSize(w, h);
}

Bitmap TargetSize(unsigned w, unsigned h, Target target)
{
    const unsigned limit = target == Target::Thumbnail ? 360 : 2560;
    const auto longest = (std::max)(limit, (std::max)(w, h));
    Bitmap result;
    result.width = target == Target::Avatar ? AVATAR_SIDE : (std::max)(1u, w * limit / longest);
    result.height = target == Target::Avatar ? AVATAR_SIDE : (std::max)(1u, h * limit / longest);
    return result;
}

bool Resize(
    const unsigned char* data,
    unsigned w,
    unsigned h,
    int stride,
    stbir_pixel_layout format,
    Target target,
    Bitmap& out)
{
    Bitmap scaled = TargetSize(w, h, target);
    scaled.pixels.resize(4u * scaled.width * scaled.height);
    STBIR_RESIZE resize;
    stbir_resize_init(
        &resize, data, w, h, stride, scaled.pixels.data(), scaled.width, scaled.height, 0, format,
        STBIR_TYPE_UINT8_SRGB);
    // PNG 含真实透明度，缩放时进行 alpha 加权和 RGBA → BGRA 排列转换。
    // 视频帧的第四字节只是填充，使用独立四通道模式。
    if (format == STBIR_RGBA)
        stbir_set_pixel_layouts(&resize, format, STBIR_BGRA);
    if (!stbir_resize_extended(&resize))
        return false;
    out = std::move(scaled);
    return true;
}

bool DecodeWic(std::string& bytes, Target target, std::string_view expectedMime, Bitmap& out)
{
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    UINT w{}, h{};
    GUID format{};
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size()))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !ValidSize(w, h))
        return false;
    if (!expectedMime.empty())
    {
        const auto& expected = expectedMime == "image/png" ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg;
        if (FAILED(decoder->GetContainerFormat(&format)) || !IsEqualGUID(format, expected))
            return false;
    }

    ComPtr<IWICBitmapScaler> scaler;
    IWICBitmapSource* source = frame.Get();
    const auto dest = TargetSize(w, h, target);
    if (w * h > MAX_RESIZE_PIXELS)
    {
        w = dest.width;
        h = dest.height;
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(frame.Get(), w, h, WICBitmapInterpolationModeFant)))
            return false;
        source = scaler.Get();
    }
    ComPtr<IWICBitmapSource> converted;
    Bitmap decoded;
    decoded.width = w;
    decoded.height = h;
    decoded.pixels.resize(w * h * 4u);
    if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, source, &converted)) ||
        FAILED(converted->CopyPixels(nullptr, w * 4, static_cast<UINT>(decoded.pixels.size()), decoded.pixels.data())))
        return false;
    if (w != dest.width || h != dest.height)
        return Resize(decoded.pixels.data(), w, h, 0, STBIR_BGRA, target, out);
    out = std::move(decoded);
    return true;
}
}

bool Decode(std::string& bytes, Bitmap& out, Target target, std::string_view expectedMime)
{
    out = {};
    if (bytes.empty() || bytes.size() > (target == Target::Avatar ? MAX_AVATAR_BYTES : MAX_FILE_BYTES) ||
        (!expectedMime.empty() && expectedMime != "image/png" && expectedMime != "image/jpeg"))
        return false;
    if (bytes.compare(0, 8, "\x89PNG\r\n\x1a\n") != 0)
        return expectedMime != "image/png" && DecodeWic(bytes, target, expectedMime, out);
    unsigned w{}, h{};
    if (expectedMime == "image/jpeg" || !InspectPng(bytes, w, h))
        return false;
    if (w * h > MAX_RESIZE_PIXELS)
        return DecodeWic(bytes, target, expectedMime, out);

    LodePNGState state;
    lodepng_state_init(&state);
    // 最多每像素 16 位 RGBA，加 Adam7 七个扫描序列的行过滤字节。
    state.decoder.zlibsettings.max_output_size = 8u * w * h + 7u * h;
    unsigned char* rgba = nullptr;
    const auto error =
        lodepng_decode(&rgba, &w, &h, &state, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
    lodepng_state_cleanup(&state);
    PngBuffer decoded(rgba, std::free);
    return !error && decoded && Resize(decoded.get(), w, h, 0, STBIR_RGBA, target, out);
}

bool EncodeClipboardPng(Bitmap& image, std::string& bytes)
{
    unsigned w = image.width, h = image.height;
    if (!bytes.empty())
        return bytes.size() <= MAX_FILE_BYTES && InspectPng(bytes, w, h);
    if (!ValidSize(w, h) || image.pixels.size() != 4u * w * h || image.pixels.size() > MAX_FILE_BYTES)
        return false;
    // GDI 的 BGRX 位图没有有效 alpha。用 WIC 转成紧凑 RGB，避免将截图误编码为全透明。
    std::vector<unsigned char> rgb(w * h * 3u);
    {
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICBitmap> bitmap;
        ComPtr<IWICBitmapSource> converted;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
            FAILED(factory->CreateBitmapFromMemory(
                w, h, GUID_WICPixelFormat32bppBGR, 4 * w, static_cast<UINT>(image.pixels.size()), image.pixels.data(),
                &bitmap)) ||
            FAILED(WICConvertBitmapSource(GUID_WICPixelFormat24bppRGB, bitmap.Get(), &converted)) ||
            FAILED(converted->CopyPixels(nullptr, w * 3, static_cast<UINT>(rgb.size()), rgb.data())))
            return false;
    }

    unsigned char* data = nullptr;
    size_t size{};
    const auto error = lodepng_encode24(&data, &size, rgb.data(), w, h);
    PngBuffer encoded(data, std::free);
    if (error || !encoded || !size || size > MAX_FILE_BYTES)
        return false;
    bytes.assign(reinterpret_cast<const char*>(encoded.get()), size);
    decltype(image.pixels){}.swap(image.pixels);
    return true;
}

bool VideoThumbnail(
    const unsigned char* data,
    std::size_t size,
    unsigned width,
    unsigned height,
    int stride,
    Bitmap& out)
{
    out = {};
    const auto pitch = std::abs(static_cast<long long>(stride));
    if (!data || !width || !height || width > 8192 || height > 8192 || width * height > 16777216 || pitch < width * 4 ||
        pitch > 65536 || size < static_cast<std::size_t>(pitch) * height)
        return false;
    if (stride < 0)
        data += pitch * (height - 1);
    return Resize(data, width, height, stride, STBIR_4CHANNEL, Target::Thumbnail, out);
}
}
