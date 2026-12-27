#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace ImageCodec
{
constexpr unsigned MAX_FILE_BYTES = 64u * 1024 * 1024;
constexpr unsigned MAX_AVATAR_BYTES = 4u * 1024 * 1024;
constexpr unsigned AVATAR_SIDE = 34;

/// 与 GDI 和现有头像缓存一致。行从上到下，每像素 B、G、R、填充位。
struct Bitmap
{
    std::vector<unsigned char> pixels;
    unsigned width = 0, height = 0;
};

enum class Target
{
    Preview,
    Thumbnail,
    Avatar
};

/// 在已初始化 COM 的媒体线程解码首帧。头像上传需同时匹配文件声明的 PNG 或 JPEG 类型。
bool Decode(std::string& bytes, Bitmap& out, Target target = Target::Preview, std::string_view expectedMime = {});

/// 在媒体线程将剪贴板 BGRX 转为 PNG。成功后释放原始像素，重试或粘贴已有 PNG 时复用原字节。
bool EncodeClipboardPng(Bitmap& image, std::string& bytes);

/// 从 Media Foundation 返回的 RGB32 缓冲区生成缩略图，支持带填充和自底向上的行。
bool VideoThumbnail(
    const unsigned char* data,
    std::size_t size,
    unsigned width,
    unsigned height,
    int stride,
    Bitmap& out);
}
