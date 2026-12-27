#include "test_assert.h"
#include "core/util/ImageCodec.h"

namespace
{
using namespace ImageCodec;

void TestClipboardAndPreview()
{
    // GDI 的第四个字节没有透明度含义。两行分别是红、绿和蓝、白。
    Bitmap source{{0, 0, 255, 0, 0, 255, 0, 17, 255, 0, 0, 0, 255, 255, 255, 255}, 2, 2};
    std::string bytes;
    TEST_ASSERT(EncodeClipboardPng(source, bytes));
    TEST_ASSERT(source.pixels.empty());
    TEST_ASSERT(bytes.compare(0, 8, "\x89PNG\r\n\x1a\n") == 0);
    const auto first = bytes;
    TEST_ASSERT(EncodeClipboardPng(source, bytes));
    TEST_ASSERT(bytes == first);

    Bitmap decoded;
    TEST_ASSERT(Decode(bytes, decoded));
    TEST_ASSERT_EQ(decoded.width, 2u);
    TEST_ASSERT_EQ(decoded.height, 2u);
    const std::vector<unsigned char> expected{0, 0, 255, 255, 0, 255, 0, 255, 255, 0, 0, 255, 255, 255, 255, 255};
    TEST_ASSERT(decoded.pixels == expected);
    TEST_ASSERT(Decode(bytes, decoded, Target::Avatar, "image/png"));
    TEST_ASSERT_EQ(decoded.width, AVATAR_SIDE);
    TEST_ASSERT_EQ(decoded.height, AVATAR_SIDE);
    TEST_ASSERT_EQ(decoded.pixels.size(), AVATAR_SIDE * AVATAR_SIDE * 4u);
    TEST_ASSERT(!Decode(bytes, decoded, Target::Avatar, "image/jpeg"));
    TEST_ASSERT(decoded.pixels.empty() && !decoded.width && !decoded.height);
    TEST_ASSERT(!Decode(bytes, decoded, Target::Avatar, "image/gif"));
    if (!bytes.empty())
        bytes.pop_back();
    TEST_ASSERT(!Decode(bytes, decoded));
    bytes = first;
    bytes.resize(MAX_AVATAR_BYTES + 1);
    TEST_ASSERT(!Decode(bytes, decoded, Target::Avatar));
}

void TestThumbnail()
{
    Bitmap longImage;
    longImage.width = 2880;
    longImage.height = 8;
    longImage.pixels.resize(4u * longImage.width * longImage.height);
    std::string bytes;
    TEST_ASSERT(EncodeClipboardPng(longImage, bytes));
    Bitmap decoded;
    TEST_ASSERT(Decode(bytes, decoded, Target::Thumbnail));
    TEST_ASSERT_EQ(decoded.width, 360u);
    TEST_ASSERT_EQ(decoded.height, 1u);
    TEST_ASSERT_EQ(decoded.pixels.size(), 360u * 4);
    TEST_ASSERT(Decode(bytes, decoded));
    TEST_ASSERT_EQ(decoded.width, 2560u);
    TEST_ASSERT_EQ(decoded.height, 7u);
}

void TestWicFallback()
{
    // 1 × 1 的 24 位 BMP，BGR 三字节后有一个填充字节。
    const unsigned char bmp[] = {
        'B', 'M', 58, 0, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0, 40, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0,  1,  0,  24,
        0,   0,   0,  0, 0, 4, 0, 0, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 10, 47, 98, 0};
    std::string bytes(reinterpret_cast<const char*>(bmp), sizeof(bmp));
    Bitmap decoded;
    TEST_ASSERT(Decode(bytes, decoded, Target::Thumbnail));
    TEST_ASSERT(decoded.pixels == std::vector<unsigned char>({10, 47, 98, 255}));
    TEST_ASSERT(Decode(bytes, decoded, Target::Avatar));
    TEST_ASSERT_EQ(decoded.pixels.size(), AVATAR_SIDE * AVATAR_SIDE * 4u);
    TEST_ASSERT(!Decode(bytes, decoded, Target::Avatar, "image/jpeg"));
    TEST_ASSERT(!Decode(bytes, decoded, Target::Avatar, "image/png"));
}

void TestInvalidImages()
{
    Bitmap invalid{{1, 2, 3}, 1, 1};
    std::string bytes;
    TEST_ASSERT(!EncodeClipboardPng(invalid, bytes));
    TEST_ASSERT(invalid.pixels.size() == 3 && bytes.empty());
    TEST_ASSERT(!Decode(bytes, invalid));
    bytes = "\x89PNG\r\n\x1a\n";
    TEST_ASSERT(!EncodeClipboardPng(invalid, bytes));
    TEST_ASSERT(!Decode(bytes, invalid));

    // 两个带有效 IHDR 校验码的 PNG 头，分别超过单边和像素总量上限。
    const char header[] = "\x89PNG\r\n\x1a\n\0\0\0\rIHDR";
    const char tooWide[] = "\0\0\x40\x01\0\0\0\x01\x08\x06\0\0\0\xc9\x5d\xdd\x66";
    const char tooLarge[] = "\0\0\x20\0\0\0\x20\0\x08\x06\0\0\0\x72\xaa\xca\x59";
    for (const char* dimensions : {tooWide, tooLarge})
    {
        bytes.assign(header, sizeof(header) - 1);
        bytes.append(dimensions, sizeof(tooWide) - 1);
        TEST_ASSERT(!EncodeClipboardPng(invalid, bytes));
        TEST_ASSERT(!Decode(bytes, invalid));
    }
}

void TestVideoRows()
{
    // 首行在缓冲区末尾，每个像素后四字节为行填充。
    const unsigned char frame[]{1, 2, 3, 0, 77, 77, 77, 77, 4, 5, 6, 0, 88, 88, 88, 88};
    Bitmap poster;
    TEST_ASSERT(VideoThumbnail(frame, sizeof(frame), 1, 2, -8, poster));
    TEST_ASSERT(poster.pixels == std::vector<unsigned char>({4, 5, 6, 0, 1, 2, 3, 0}));
    TEST_ASSERT(VideoThumbnail(frame, sizeof(frame), 1, 2, 8, poster));
    TEST_ASSERT(poster.pixels == std::vector<unsigned char>({1, 2, 3, 0, 4, 5, 6, 0}));
    TEST_ASSERT(!VideoThumbnail(frame, sizeof(frame) - 1, 1, 2, 8, poster));
    TEST_ASSERT(!VideoThumbnail(frame, sizeof(frame), 1, 2, 3, poster));
    TEST_ASSERT(!VideoThumbnail(nullptr, sizeof(frame), 1, 2, 8, poster));
    TEST_ASSERT(poster.pixels.empty());

    // 相间的黑白条缩小一半后，中间像素应为 sRGB 灰色，不能只取偶数列。
    std::vector<unsigned char> stripes(720 * 2 * 4);
    for (std::size_t offset = 4; offset < stripes.size(); offset += 8)
        stripes[offset] = stripes[offset + 1] = stripes[offset + 2] = 255;
    TEST_ASSERT(VideoThumbnail(stripes.data(), stripes.size(), 720, 2, 720 * 4, poster));
    TEST_ASSERT(poster.width == 360 && poster.height == 1);
    constexpr auto CENTER = 180 * 4;
    TEST_ASSERT(poster.pixels.size() == 360 * 4 && poster.pixels[CENTER] > 160 && poster.pixels[CENTER] < 210);
}
}

/// 验证媒体队列使用的图像编解码、缩放和输入限制。
int RunImageTests()
{
    const int before = testutil::FailureCount();
    TestClipboardAndPreview();
    TestThumbnail();
    TestWicFallback();
    TestInvalidImages();
    TestVideoRows();
    return testutil::FailureCount() - before;
}
