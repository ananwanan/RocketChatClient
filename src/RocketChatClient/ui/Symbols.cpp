#include "pch.h"
#include "Theme.h"
#include "core/model/Channel.h"
#include "resource.h"
#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <gdiplus.h>

#pragma warning(push, 0)
#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include <nanosvg.h>
#include <nanosvgrast.h>
#pragma warning(pop)

namespace
{
LPCWSTR ResourceName(int id, bool active)
{
    switch (id)
    {
    case IDC_THEME:
        return Theme::Dark ? L"SVG_SUN" : L"SVG_MOON";
    case IDC_MAXIMIZE:
        return active ? L"SVG_COPY" : L"SVG_SQUARE";
    case IDC_ROOM_INFO:
        return active ? L"SVG_USER_ROUND" : L"SVG_USERS_ROUND";
    case IDC_SEND:
        return L"SVG_SEND_HORIZONTAL";
    case IDC_MESSAGE_LIST:
        return L"SVG_MESSAGE_CIRCLE";
    case Channel::TYPE_PUBLIC:
        return L"SVG_HASH";
    case Channel::TYPE_PRIVATE:
        return L"SVG_LOCK_KEYHOLE";
    case IDC_CHATS:
        return L"SVG_MESSAGE_CIRCLE_MORE";
    case IDC_CONTACTS:
        return L"SVG_USER_ROUND";
    case IDC_GROUPED:
        return L"SVG_LAYOUT_GRID";
    case IDC_TOGGLE_SEARCH:
        return L"SVG_SEARCH";
    case IDC_ROOM_FILES:
        return L"SVG_FOLDER_OPEN";
    case IDC_ROOM_DRAWER:
        return L"SVG_ELLIPSIS";
    case IDC_MINIMIZE:
        return L"SVG_MINUS";
    case IDC_CLOSE_WINDOW:
        return L"SVG_X";
    case IDC_ADD_ROOM:
        return L"SVG_PLUS";
    case IDC_IMAGE_PICK:
        return L"SVG_IMAGE";
    case IDC_CLEAR_FILTER:
        return L"SVG_X";
    case IDC_SERVER:
        return L"SVG_ARROW_LEFT_RIGHT";
    case IDC_DIAGNOSTICS:
        return L"SVG_MENU";
    case IDC_CATALOG:
        return L"SVG_COMPASS";
    case IDC_EMOJI:
        return L"SVG_SMILE";
    case IDC_ATTACH:
        return L"SVG_FOLDER_CLOSED";
    case IDC_MENTION:
        return L"SVG_AT_SIGN";
    case IDC_LATEST:
        return L"SVG_ARROW_DOWN";
    case IDC_RETRY:
        return L"SVG_ROTATE_CCW";
    case IDC_RETURN_CHAT:
        return L"SVG_X";
    case IDC_CANCEL_MODE:
        return L"SVG_X";
    case IDC_PROFILE:
        return L"SVG_CIRCLE_USER_ROUND";
    case IDC_DIRECT:
        return L"SVG_USER_ROUND_PLUS";
    case IDC_CREATE_GROUP:
        return L"SVG_MESSAGE_SQUARE_PLUS";
    case IDC_FILTER:
        return L"SVG_SEARCH";
    case IDC_CURRENT_CHANNEL:
        return L"SVG_CHEVRON_RIGHT";
    default:
        return nullptr;
    }
}

// 仅解析内嵌的受信任图标，按资源和字号缓存透明度。主题切换只需改变着色。
const std::vector<unsigned char>& Mask(LPCWSTR key, int size)
{
    static std::map<std::pair<std::wstring, int>, std::vector<unsigned char>> masks;
    auto [entry, inserted] = masks.try_emplace({key, size});
    auto& pixels = entry->second;
    if (!inserted)
        return pixels;
    const auto module = AfxGetResourceHandle();
    const auto res = ::FindResource(module, key, RT_RCDATA);
    if (!res)
        return pixels;
    const auto bytes = static_cast<const char*>(::LockResource(::LoadResource(module, res)));
    if (!bytes)
        return pixels;
    std::string svg(bytes, ::SizeofResource(module, res));
    std::unique_ptr<NSVGimage, decltype(&nsvgDelete)> image(nsvgParse(svg.data(), "px", 96), nsvgDelete);
    std::unique_ptr<NSVGrasterizer, decltype(&nsvgDeleteRasterizer)> raster(
        nsvgCreateRasterizer(), nsvgDeleteRasterizer);
    if (!image || !raster || image->width <= 0)
        return pixels;
    std::vector<unsigned char> rgba(size * size * 4);
    nsvgRasterize(raster.get(), image.get(), 0, 0, size / image->width, rgba.data(), size, size, size * 4);
    pixels.resize(size * size);
    for (size_t i = 0; i < pixels.size(); ++i)
        pixels[i] = rgba[i * 4 + 3];
    return pixels;
}
}

void Theme::Symbol(HDC dc, const CRect& rect, int id, COLORREF color, bool active)
{
    auto key = ResourceName(id, active);
    if (!key)
        return;
    const int size = std::clamp((std::min)(rect.Width(), rect.Height()), 1, 48);
    const auto& mask = Mask(key, size);
    if (mask.empty())
        return;
    std::array<DWORD, 48 * 48> pixels;
    const DWORD rgb = RGB(GetBValue(color), GetGValue(color), GetRValue(color));
    for (size_t i = 0; i < mask.size(); ++i)
        pixels[i] = (static_cast<DWORD>(mask[i]) << 24) | rgb;
    Gdiplus::Bitmap icon(size, size, 4 * size, PixelFormat32bppARGB, reinterpret_cast<BYTE*>(pixels.data()));
    Gdiplus::Graphics g(dc);
    g.DrawImage(&icon, rect.CenterPoint().x - size / 2, rect.CenterPoint().y - size / 2, size, size);
}

void Theme::Round(HDC dc, const CRect& r, int radius, COLORREF fill)
{
    if (r.IsRectEmpty())
        return;
    const int d = (std::min)({radius * 2, r.Width(), r.Height()});
    if (d <= 1)
    {
        CDC::FromHandle(dc)->FillSolidRect(r, fill);
        return;
    }
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    Gdiplus::SolidBrush brush(Gdiplus::Color(GetRValue(fill), GetGValue(fill), GetBValue(fill)));
    if (d == r.Width() && d == r.Height())
    {
        g.FillEllipse(&brush, r.left, r.top, d, d);
        return;
    }
    Gdiplus::GraphicsPath path;
    path.AddArc(r.left, r.top, d, d, 180, 90);
    path.AddArc(r.right - d, r.top, d, d, 270, 90);
    path.AddArc(r.right - d, r.bottom - d, d, d, 0, 90);
    path.AddArc(r.left, r.bottom - d, d, d, 90, 90);
    path.CloseFigure();
    g.FillPath(&brush, &path);
}

void Theme::Avatar(HDC dc, const CRect& r, const std::vector<unsigned char>& pixels)
{
    constexpr int side = 34;
    if (pixels.size() != side * side * 4 || r.IsRectEmpty())
        return;
    Gdiplus::Bitmap image(side, side, 4 * side, PixelFormat32bppRGB, const_cast<BYTE*>(pixels.data()));
    Gdiplus::TextureBrush brush(&image, Gdiplus::WrapModeTileFlipXY);
    brush.TranslateTransform(static_cast<float>(r.left), static_cast<float>(r.top));
    brush.ScaleTransform(static_cast<float>(r.Width()) / side, static_cast<float>(r.Height()) / side);
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.FillEllipse(&brush, r.left, r.top, r.Width(), r.Height());
}
