#include "pch.h"
#include "Theme.h"
#include "resource.h"
#include "core/util/CConfig.h"
#include "TextConv.h"
#include <cstdlib>
#include <algorithm>
#include <dwmapi.h>
#include <gdiplus.h>
#include <uxtheme.h>
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdiplus.lib")

namespace
{
HANDLE bodyResource{}, iconResource{};
ULONG_PTR graphicsToken{};
CFont body, icons, heading;
bool highContrast = false;
CBrush surfaceBrush, panelBrush;

// 滚动条属于非客户区。保留系统的命中、捕获和滚动逻辑，只在原位置重画。
void PaintVerticalScroll(HWND window)
{
    if (!Theme::Dark || !(::GetWindowLongPtr(window, GWL_STYLE) & WS_VSCROLL))
        return;
    SCROLLBARINFO info{sizeof(info)};
    RECT frame{};
    if (!::GetScrollBarInfo(window, OBJID_VSCROLL, &info) ||
        (info.rgstate[0] & (STATE_SYSTEM_INVISIBLE | STATE_SYSTEM_OFFSCREEN)) || !::GetWindowRect(window, &frame))
        return;
    RECT bar = info.rcScrollBar;
    POINT cursor{};
    const bool hover = ::GetCursorPos(&cursor) && ::PtInRect(&bar, cursor);
    ::OffsetRect(&bar, -frame.left, -frame.top);
    const int arrow = info.dxyLineButton;
    const int middle = (bar.left + bar.right) / 2;
    if (::IsRectEmpty(&bar))
        return;
    // 轨道与滑块一起提交，避免每次刷新时先擦掉上一帧的滑块。
    CWindowDC target(CWnd::FromHandle(window));
    CMemDC buffer(target, CRect(bar));
    HDC dc = buffer.GetDC().GetSafeHdc();
    const auto brush = static_cast<HBRUSH>(::GetStockObject(DC_BRUSH));
    const auto old = ::SetDCBrushColor(dc, Theme::Surface);
    ::FillRect(dc, &bar, brush);
    const bool disabled = (info.rgstate[0] & STATE_SYSTEM_UNAVAILABLE) || !::IsWindowEnabled(window);
    const auto color = [&](int part, bool hot) {
        if (disabled || (info.rgstate[part] & STATE_SYSTEM_UNAVAILABLE))
            return Theme::Border;
        if (info.rgstate[part] & STATE_SYSTEM_PRESSED)
            return Theme::Accent;
        return hot ? Theme::Secondary : RGB(69, 69, 69);
    };
    auto drawArrow = [&](int part, int y, int sign) {
        ::SetDCBrushColor(dc, color(part, hover && std::abs(cursor.y - frame.top - y) <= arrow / 2));
        for (int i = 0; i < 4 && i * 2 < arrow; ++i)
        {
            const int top = y + sign * (i - 2);
            RECT line{middle - i, top, middle + i + 1, top + 1};
            ::FillRect(dc, &line, brush);
        }
    };
    if (hover && !disabled)
    {
        drawArrow(1, bar.top + arrow / 2, 1);
        drawArrow(5, bar.bottom - arrow / 2, -1);
    }
    if (!disabled && info.xyThumbBottom > info.xyThumbTop)
    {
        const int radius = hover ? 4 : 2;
        CRect thumb(middle - radius, bar.top + info.xyThumbTop, middle + radius, bar.top + info.xyThumbBottom);
        Theme::Round(
            dc, thumb, radius,
            color(3, hover && cursor.y >= frame.top + thumb.top && cursor.y < frame.top + thumb.bottom));
    }
    ::SetDCBrushColor(dc, old);
}

LRESULT CALLBACK ScrollTheme(HWND window, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR)
{
    constexpr UINT repaint = WM_APP + 0x274;
    // ListView 的滚动过程直接调用 SetScrollInfo(TRUE)，不会经过 WM_NCPAINT。
    // 仅在这一轮原生滚动中暂停绘制，范围更新完后统一提交客户区和深色滑块。
    // 鼠标滚轮/键盘可能嵌套发送 WM_VSCROLL，最外层负责恢复重绘。
    static thread_local HWND scrolling = nullptr;
    const bool scrollList =
        Theme::Dark && ::GetDlgCtrlID(window) == IDC_CHANNEL_LIST && !scrolling && ::IsWindowVisible(window) &&
        (msg == WM_VSCROLL || msg == WM_MOUSEWHEEL || msg == LVM_SCROLL || msg == LVM_ENSUREVISIBLE || msg == WM_SIZE ||
         msg == LVM_SETCOLUMNWIDTH);
    if (scrollList)
    {
        scrolling = window;
        ::DefSubclassProc(window, WM_SETREDRAW, FALSE, 0);
        // 公共控件自行消费 WM_SETREDRAW，默认过程还需暂停非客户区的直接绘制。
        ::DefWindowProc(window, WM_SETREDRAW, FALSE, 0);
        const auto result = ::DefSubclassProc(window, msg, wp, lp);
        ::DefSubclassProc(window, WM_SETREDRAW, TRUE, 0);
        ::DefWindowProc(window, WM_SETREDRAW, TRUE, 0);
        scrolling = nullptr;
        ::RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_UPDATENOW);
        PaintVerticalScroll(window);
        return result;
    }
    if (msg == WM_NCDESTROY)
        ::RemoveWindowSubclass(window, ScrollTheme, id);
    // 这些无边框控件的非客户区只有垂直滚动条，避免系统先绘一帧白色轨道。
    if (msg == WM_NCPAINT && Theme::Dark)
    {
        const int control = ::GetDlgCtrlID(window);
        if ((control == IDC_MESSAGE_LIST || control == IDC_CHANNEL_LIST || control == IDC_COMPOSE) &&
            !(::GetWindowLongPtr(window, GWL_STYLE) & (WS_BORDER | WS_HSCROLL)) &&
            !(::GetWindowLongPtr(window, GWL_EXSTYLE) & WS_EX_CLIENTEDGE))
        {
            PaintVerticalScroll(window);
            return 0;
        }
    }
    if (msg == repaint)
    {
        PaintVerticalScroll(window);
        return 0;
    }
    const LRESULT result = ::DefSubclassProc(window, msg, wp, lp);
    switch (msg)
    {
    case WM_NCMOUSEMOVE:
        if (wp == HTVSCROLL)
        {
            TRACKMOUSEEVENT track{sizeof(track), TME_NONCLIENT | TME_LEAVE, window, 0};
            ::TrackMouseEvent(&track);
        }
        break;
    case WM_VSCROLL:
        // 系统的拖动循环会在返回后再画滑块，等它完成后刷新一次。
        if (LOWORD(wp) == SB_THUMBTRACK)
            ::PostMessage(window, repaint, 0, 0);
        break;
    case WM_NCPAINT:
    case WM_PAINT:
    case WM_SIZE:
    case WM_MOUSEWHEEL:
    case WM_NCMOUSELEAVE:
    case WM_NCLBUTTONDOWN:
    case WM_CAPTURECHANGED:
    case WM_ENABLE:
    case WM_KEYDOWN:
    case WM_CHAR:
    case WM_SETTEXT:
    case EM_SCROLLCARET:
    case EM_LINESCROLL:
    case LB_SETTOPINDEX:
    case LVM_SCROLL:
        break;
    default:
        return result;
    }
    if (::IsWindow(window))
        PaintVerticalScroll(window);
    return result;
}

HANDLE LoadFontResource(UINT id)
{
    auto module = AfxGetResourceHandle();
    auto resource = ::FindResource(module, MAKEINTRESOURCE(id), RT_RCDATA);
    if (!resource)
        return nullptr;
    const auto bytes = ::SizeofResource(module, resource);
    auto data = ::LockResource(::LoadResource(module, resource));
    DWORD fonts = 0;
    return data ? ::AddFontMemResourceEx(data, bytes, nullptr, &fonts) : nullptr;
}

wchar_t Glyph(int id)
{
    switch (id)
    {
    case IDC_DIRECT:
        return L'\uf4ad';
    case IDC_CATALOG:
        return L'\uf14e';
    case IDC_SERVER:
        return L'\uf362';
    case IDC_PROFILE:
        return L'\uf2bd';
    case IDC_ATTACH:
        return L'\uf0c6';
    case IDC_EMOJI:
        return L'\uf118';
    case IDC_MENTION:
        return L'\uf1fa';
    case IDC_SEND:
        return L'\uf1d8';
    case IDC_RETRY:
        return L'\uf2f9';
    case IDC_DIAGNOSTICS:
        return L'\uf013';
    case IDC_LATEST:
        return L'\uf063';
    case IDC_MEDIA_ZOOM_OUT:
        return L'\uf010';
    case IDC_MEDIA_ZOOM_IN:
        return L'\uf00e';
    case IDC_MEDIA_FIT:
        return L'\uf065';
    default:
        return 0;
    }
}
}

void Theme::Initialize()
{
    Gdiplus::GdiplusStartupInput startup;
    Gdiplus::GdiplusStartup(&graphicsToken, &startup, nullptr);
    bodyResource = LoadFontResource(IDR_MISANS);
    iconResource = LoadFontResource(IDR_FA_SOLID);
    HIGHCONTRAST hc{sizeof(hc)};
    highContrast = ::SystemParametersInfo(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
    SetFontFamily(Utf8ToWide(CConfig::Instance().GetSettings().fontFamily));
    LOGFONT lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfHeight = -13;
    lf.lfWeight = FW_BLACK;
    wcscpy_s(lf.lfFaceName, L"Font Awesome 6 Free Solid");
    if (iconResource)
        icons.CreateFontIndirect(&lf);
}

void Theme::SetFontFamily(const std::wstring& family)
{
    LOGFONT lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfHeight = -14;
    CWindowDC dc(nullptr);
    CFont next;
    // 配置可从其他机器复制过来。核对实际字体，缺失时沿用默认回退顺序。
    for (auto face : {family.c_str(), L"MiSans", L"Microsoft YaHei UI"})
    {
        if (!*face || wcslen(face) >= LF_FACESIZE)
            continue;
        wcscpy_s(lf.lfFaceName, face);
        if (!next.CreateFontIndirect(&lf))
            continue;
        auto old = dc.SelectObject(&next);
        wchar_t actual[LF_FACESIZE]{};
        ::GetTextFace(dc.GetSafeHdc(), LF_FACESIZE, actual);
        dc.SelectObject(old);
        if (!_wcsicmp(actual, face) || !_wcsicmp(face, L"Microsoft YaHei UI"))
            break;
        next.DeleteObject();
    }
    if (!next.GetSafeHandle())
        return;
    body.DeleteObject();
    body.Attach(next.Detach());
    heading.DeleteObject();
    lf.lfWeight = FW_SEMIBOLD;
    lf.lfHeight = -17;
    heading.CreateFontIndirect(&lf);
}

int Theme::ChatPx(int value)
{
    static const auto dpi = std::clamp(::GetDpiForSystem(), 96U, 120U);
    return ::MulDiv(value, dpi, 96);
}

void Theme::SetDark(bool dark)
{
    Dark = dark && !highContrast;
    Caption = Dark ? RGB(22, 22, 22) : RGB(232, 236, 242);
    Drawer = Dark ? RGB(28, 28, 28) : RGB(243, 245, 249);
    Surface = Dark ? RGB(34, 34, 34) : RGB(248, 249, 251);
    Panel = Dark ? RGB(48, 48, 48) : RGB(255, 255, 255);
    Border = Dark ? RGB(51, 51, 51) : RGB(225, 229, 235);
    Bubble = Dark ? RGB(59, 59, 59) : RGB(255, 255, 255);
    Primary = RGB(0, 106, 211);
    Self = Dark ? RGB(0, 94, 185) : RGB(214, 234, 255);
    Accent = Dark ? RGB(48, 153, 255) : RGB(0, 101, 202);
    Ink = Dark ? RGB(236, 236, 236) : RGB(30, 39, 55);
    SelfInk = Dark ? RGB(255, 255, 255) : Ink;
    Secondary = Dark ? RGB(160, 160, 160) : RGB(101, 111, 127);
    Selected = Dark ? RGB(66, 66, 66) : RGB(224, 233, 247);
    Highlight = Dark ? RGB(39, 119, 201) : RGB(144, 197, 255);
    surfaceBrush.DeleteObject();
    panelBrush.DeleteObject();
    surfaceBrush.CreateSolidBrush(Surface);
    panelBrush.CreateSolidBrush(Panel);
}

HBRUSH Theme::ControlColor(CDC* dc, UINT type, HBRUSH fallback)
{
    if (!Dark)
        return fallback;
    bool panel = type == CTLCOLOR_EDIT || type == CTLCOLOR_LISTBOX;
    dc->SetTextColor(Ink);
    dc->SetBkColor(panel ? Panel : Surface);
    return static_cast<HBRUSH>((panel ? panelBrush : surfaceBrush).GetSafeHandle());
}

void Theme::Shutdown()
{
    if (graphicsToken)
        Gdiplus::GdiplusShutdown(graphicsToken);
    surfaceBrush.DeleteObject();
    panelBrush.DeleteObject();
    icons.DeleteObject();
    body.DeleteObject();
    heading.DeleteObject();
    if (iconResource)
        ::RemoveFontMemResourceEx(iconResource);
    if (bodyResource)
        ::RemoveFontMemResourceEx(bodyResource);
}

CFont* Theme::GetBodyFont()
{
    return body.GetSafeHandle() ? &body : nullptr;
}

COLORREF Theme::AvatarColor(const std::string& id)
{
    constexpr COLORREF colors[] = {
        RGB(62, 126, 187), RGB(31, 149, 137),  RGB(149, 107, 184), RGB(216, 126, 72),
        RGB(194, 94, 117), RGB(108, 124, 196), RGB(85, 151, 105),  RGB(85, 136, 160)};
    unsigned hash = 2166136261u;
    for (unsigned char byte : id)
        hash = (hash ^ byte) * 16777619u;
    return colors[hash % _countof(colors)];
}

void Theme::ApplyScroll(HWND hwnd)
{
    // 系统主题会在滚动范围变化后继续播放浅色动画，覆盖 WM_NCPAINT 中的深色轨道。
    const int id = ::GetDlgCtrlID(hwnd);
    if (id == IDC_MESSAGE_LIST || id == IDC_COMPOSE || id == IDC_CHANNEL_LIST)
        ::SetWindowTheme(hwnd, Dark ? L"" : nullptr, Dark ? L"" : nullptr);
    if (Dark)
        ::SetWindowSubclass(hwnd, ScrollTheme, 1, 0);
    else
        ::RemoveWindowSubclass(hwnd, ScrollTheme, 1);
}

void Theme::Apply(CDialogEx& dialog)
{
    const BOOL dark = Dark;
    if (!highContrast)
        ::DwmSetWindowAttribute(dialog.GetSafeHwnd(), DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    if (body.GetSafeHandle())
        dialog.SetFont(&body, FALSE);
    for (auto child = dialog.GetWindow(GW_CHILD); child; child = child->GetNextWindow())
    {
        const auto id = child->GetDlgCtrlID();
        const bool title = id == IDC_CURRENT_CHANNEL || id == IDC_PROFILE_NAME || id == IDC_STATIC_TITLE;
        if (body.GetSafeHandle())
            child->SetFont(title && heading.GetSafeHandle() ? &heading : &body, FALSE);
        // 列表控件可能要到加载数据后才获得 WS_VSCROLL。
        wchar_t type[32]{};
        ::GetClassName(child->GetSafeHwnd(), type, _countof(type));
        if (id == IDC_CHANNEL_LIST || id == IDC_MESSAGE_LIST || id == IDC_FORMULA_PREVIEW ||
            !_wcsicmp(type, L"ListBox") || (!_wcsicmp(type, L"Edit") && (child->GetStyle() & WS_VSCROLL)))
        {
            ApplyScroll(child->GetSafeHwnd());
            child->RedrawWindow(nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
        }
    }
    if (!highContrast)
        dialog.SetBackgroundColor(Surface);
}

void Theme::Icon(HDC dc, const RECT& rect, wchar_t glyph, COLORREF color)
{
    if (!icons.GetSafeHandle())
        return;
    const int saved = ::SaveDC(dc);
    RECT area = rect;
    ::SelectObject(dc, icons.GetSafeHandle());
    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, color);
    ::DrawText(dc, &glyph, 1, &area, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    ::RestoreDC(dc, saved);
}

LRESULT Theme::DrawSlider(const NMCUSTOMDRAW& draw)
{
    if (highContrast || draw.dwDrawStage != CDDS_PREPAINT)
        return CDRF_DODEFAULT;
    const auto slider = draw.hdr.hwndFrom;
    CRect thumb, track, area;
    ::GetClientRect(slider, area);
    ::SendMessage(slider, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb));
    ::SendMessage(slider, TBM_GETCHANNELRECT, 0, reinterpret_cast<LPARAM>(&track));
    if (thumb.IsRectEmpty() || track.IsRectEmpty())
        return CDRF_DODEFAULT;
    const auto center = thumb.CenterPoint();
    const int radius = ChatPx(6), half = ChatPx(2);
    const COLORREF ink = ::IsWindowEnabled(slider) ? Accent : Secondary;
    auto dc = CDC::FromHandle(draw.hdc);
    dc->FillSolidRect(area, Surface);
    track.top = center.y - half;
    track.bottom = center.y + half;
    Round(draw.hdc, track, half, Dark ? RGB(88, 88, 88) : RGB(194, 204, 219));
    track.right = center.x;
    Round(draw.hdc, track, half, ink);
    CRect dot(center, CSize(0, 0));
    dot.InflateRect(radius, radius);
    Round(draw.hdc, dot, radius, ink);
    if (::GetFocus() == slider && !(::SendMessage(slider, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS))
        dc->DrawFocusRect(area);
    return CDRF_SKIPDEFAULT;
}

LRESULT Theme::DrawCheck(const NMCUSTOMDRAW& draw)
{
    if (!Theme::Dark || draw.dwDrawStage != CDDS_PREPAINT)
        return CDRF_DODEFAULT;
    const bool checked = ::SendMessage(draw.hdr.hwndFrom, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool enabled = !!::IsWindowEnabled(draw.hdr.hwndFrom);
    const auto ink = enabled ? Theme::Ink : Theme::Secondary;
    const auto edge = draw.uItemState & (CDIS_HOT | CDIS_FOCUS) ? Theme::Accent : Theme::Secondary;
    auto dc = CDC::FromHandle(draw.hdc);
    const int saved = dc->SaveDC();
    dc->FillSolidRect(&draw.rc, Theme::Surface);
    const int y = (draw.rc.bottom - 16) / 2;
    CRect box(0, y, 16, y + 16);
    Theme::Round(draw.hdc, box, 5, checked && enabled ? Theme::Primary : edge);
    if (checked)
        Theme::Icon(draw.hdc, box, L'\uf00c', RGB(255, 255, 255));
    else
    {
        box.DeflateRect(1, 1);
        Theme::Round(draw.hdc, box, 4, Theme::Surface);
    }
    CRect text(draw.rc);
    text.left += 24;
    CString label;
    auto button = CWnd::FromHandle(draw.hdr.hwndFrom);
    button->GetWindowText(label);
    dc->SetBkMode(TRANSPARENT);
    dc->SelectObject(button->GetFont());
    dc->SetTextColor(ink);
    dc->DrawText(label, text, DT_SINGLELINE | DT_VCENTER);
    dc->RestoreDC(saved);
    return CDRF_SKIPDEFAULT;
}

LRESULT Theme::DrawButton(const NMCUSTOMDRAW& draw)
{
    if (highContrast || draw.dwDrawStage != CDDS_PREPAINT)
        return CDRF_DODEFAULT;
    const int id = static_cast<int>(draw.hdr.idFrom);
    const bool primary = id == IDC_SEND || id == IDOK;
    const bool enabled = !!::IsWindowEnabled(draw.hdr.hwndFrom);
    const bool down = (draw.uItemState & CDIS_SELECTED) != 0;
    const bool hot = (draw.uItemState & CDIS_HOT) != 0;
    const auto bg =
        !enabled ? (Dark ? Surface : RGB(237, 241, 247))
        : primary
            ? (down  ? RGB(22, 68, 164)
               : hot ? RGB(46, 108, 228)
                     : Primary)
            : (down  ? Self
               : hot ? Selected
                     : Panel);
    const auto fg = !enabled ? RGB(138, 151, 170) : primary ? RGB(255, 255, 255) : Ink;
    CRect rect(draw.rc);
    CDC* dc = CDC::FromHandle(draw.hdc);
    const int saved = dc->SaveDC();
    dc->FillSolidRect(rect, Surface);
    Round(draw.hdc, rect, 8, (draw.uItemState & CDIS_FOCUS) ? Accent : primary && enabled ? bg : Border);
    CRect inside(rect);
    inside.DeflateRect(1, 1);
    Round(draw.hdc, inside, 7, bg);
    CString text;
    CWnd::FromHandle(draw.hdr.hwndFrom)->GetWindowText(text);
    if (body.GetSafeHandle())
        dc->SelectObject(&body);
    const auto width = dc->GetTextExtent(text).cx;
    if (auto glyph = Glyph(id); glyph && icons.GetSafeHandle() && width + 28 <= rect.Width())
    {
        const int left = rect.left + (rect.Width() - width - 20) / 2;
        if (id == IDC_SEND || id == IDC_RETRY)
            Symbol(draw.hdc, CRect(left, rect.top, left + 16, rect.bottom), id, primary || !enabled ? fg : Accent);
        else
            Icon(draw.hdc, CRect(left, rect.top, left + 16, rect.bottom), glyph, primary || !enabled ? fg : Accent);
        rect.left += 20;
    }
    dc->SetBkMode(TRANSPARENT);
    dc->SetTextColor(fg);
    dc->DrawText(text, rect, DT_VCENTER | DT_SINGLELINE | DT_CENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    if (draw.uItemState & CDIS_FOCUS)
    {
        CRect focus(draw.rc);
        focus.DeflateRect(3, 3);
        dc->DrawFocusRect(&focus);
    }
    dc->RestoreDC(saved);
    return CDRF_SKIPDEFAULT;
}
