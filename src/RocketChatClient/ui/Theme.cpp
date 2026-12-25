#include "pch.h"
#include "Theme.h"
#include "resource.h"

namespace
{
HANDLE bodyResource{}, iconResource{};
CFont body, icons, heading;
bool highContrast = false;
CBrush surfaceBrush, panelBrush;

HANDLE LoadFontResource(UINT id)
{
    auto module = AfxGetResourceHandle();
    auto resource = ::FindResource(module, MAKEINTRESOURCE(id), RT_RCDATA);
    if (!resource) return nullptr;
    const auto bytes = ::SizeofResource(module, resource);
    auto data = ::LockResource(::LoadResource(module, resource));
    DWORD fonts = 0;
    return data ? ::AddFontMemResourceEx(data, bytes, nullptr, &fonts) : nullptr;
}

wchar_t Glyph(int id)
{
    switch (id)
    {
    case IDC_DIRECT: return L'\uf4ad';
    case IDC_CATALOG: return L'\uf14e';
    case IDC_SERVER: return L'\uf362';
    case IDC_PROFILE: return L'\uf2bd';
    case IDC_ATTACH: return L'\uf0c6';
    case IDC_EMOJI: return L'\uf118';
    case IDC_MENTION: return L'\uf1fa';
    case IDC_SEND: return L'\uf1d8';
    case IDC_RETRY: return L'\uf2f9';
    case IDC_DIAGNOSTICS: return L'\uf013';
    case IDC_LATEST: return L'\uf063';
    default: return 0;
    }
}
}

void Theme::Initialize()
{
    bodyResource = LoadFontResource(IDR_MISANS);
    iconResource = LoadFontResource(IDR_FA_SOLID);
    HIGHCONTRAST hc{sizeof(hc)};
    highContrast = ::SystemParametersInfo(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
                   (hc.dwFlags & HCF_HIGHCONTRASTON);
    LOGFONT lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfHeight = -14;
    wcscpy_s(lf.lfFaceName, L"MiSans");
    body.CreateFontIndirect(&lf);
    if (!bodyResource && body.GetSafeHandle())
    {
        CWindowDC dc(nullptr);
        auto old = dc.SelectObject(&body);
        wchar_t actual[LF_FACESIZE]{};
        ::GetTextFace(dc.GetSafeHdc(), LF_FACESIZE, actual);
        dc.SelectObject(old);
        if (_wcsicmp(actual, L"MiSans"))
        {
            body.DeleteObject();
            wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
            body.CreateFontIndirect(&lf);
        }
    }
    lf.lfWeight = FW_SEMIBOLD;
    lf.lfHeight = -16;
    heading.CreateFontIndirect(&lf);
    lf.lfHeight = -13;
    lf.lfWeight = FW_BLACK;
    wcscpy_s(lf.lfFaceName, L"Font Awesome 6 Free Solid");
    if (iconResource) icons.CreateFontIndirect(&lf);
}

void Theme::SetDark(bool dark)
{
    Dark = dark && !highContrast;
    Surface = Dark ? RGB(23,28,37) : RGB(245,248,252);
    Panel = Dark ? RGB(38,46,60) : RGB(255,255,255);
    Border = Dark ? RGB(58,72,94) : RGB(224,231,241);
    Self = Dark ? RGB(34,66,108) : RGB(223,237,255);
    Accent = Dark ? RGB(137,187,255) : RGB(31,93,207);
    Ink = Dark ? RGB(235,241,250) : RGB(30,46,71);
    Secondary = Dark ? RGB(174,189,210) : RGB(90,108,132);
    Selected = Dark ? RGB(44,67,100) : RGB(225,237,255);
    Highlight = Dark ? RGB(30,104,182) : RGB(144,197,255);
    surfaceBrush.DeleteObject();
    panelBrush.DeleteObject();
    surfaceBrush.CreateSolidBrush(Surface);
    panelBrush.CreateSolidBrush(Panel);
}

HBRUSH Theme::ControlColor(CDC* dc, UINT type, HBRUSH fallback)
{
    if (!Dark) return fallback;
    bool panel = type == CTLCOLOR_EDIT || type == CTLCOLOR_LISTBOX;
    dc->SetTextColor(Ink);
    dc->SetBkColor(panel ? Panel : Surface);
    return static_cast<HBRUSH>((panel ? panelBrush : surfaceBrush).GetSafeHandle());
}

void Theme::Shutdown()
{
    surfaceBrush.DeleteObject();
    panelBrush.DeleteObject();
    icons.DeleteObject();
    body.DeleteObject();
    heading.DeleteObject();
    if (iconResource) ::RemoveFontMemResourceEx(iconResource);
    if (bodyResource) ::RemoveFontMemResourceEx(bodyResource);
}

CFont* Theme::GetBodyFont()
{
    return body.GetSafeHandle() ? &body : nullptr;
}

void Theme::Apply(CDialogEx& dialog)
{
    if (!body.GetSafeHandle()) return;
    dialog.SetFont(&body, FALSE);
    for (auto child = dialog.GetWindow(GW_CHILD); child; child = child->GetNextWindow())
    {
        const auto id = child->GetDlgCtrlID();
        const bool title = id == IDC_CURRENT_CHANNEL || id == IDC_PROFILE_NAME || id == IDC_STATIC_TITLE;
        child->SetFont(title && heading.GetSafeHandle() ? &heading : &body, FALSE);
    }
    if (!highContrast) dialog.SetBackgroundColor(Surface);
}

void Theme::Icon(HDC dc, const RECT& rect, wchar_t glyph, COLORREF color)
{
    if (!icons.GetSafeHandle()) return;
    const int saved = ::SaveDC(dc);
    RECT area = rect;
    ::SelectObject(dc, icons.GetSafeHandle());
    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, color);
    ::DrawText(dc, &glyph, 1, &area, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    ::RestoreDC(dc, saved);
}

LRESULT Theme::DrawButton(const NMCUSTOMDRAW& draw)
{
    if (highContrast || draw.dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    const int id = static_cast<int>(draw.hdr.idFrom);
    const bool primary = id == IDC_SEND || id == IDOK;
    const bool enabled = !!::IsWindowEnabled(draw.hdr.hwndFrom);
    const bool down = (draw.uItemState & CDIS_SELECTED) != 0;
    const bool hot = (draw.uItemState & CDIS_HOT) != 0;
    const auto bg = !enabled ? (Dark ? Surface : RGB(237, 241, 247)) : primary ?
        (down ? RGB(22, 68, 164) : hot ? RGB(46, 108, 228) : RGB(31,93,207)) :
        (down ? Self : hot ? Selected : Panel);
    const auto fg = !enabled ? RGB(138, 151, 170) : primary ? RGB(255, 255, 255) : Ink;
    CRect rect(draw.rc);
    CDC* dc = CDC::FromHandle(draw.hdc);
    const int saved = dc->SaveDC();
    dc->FillSolidRect(rect, Surface);
    CBrush brush(bg);
    CPen pen(PS_SOLID, 1, (draw.uItemState & CDIS_FOCUS) ? Accent :
             primary && enabled ? bg : Border);
    dc->SelectObject(&brush);
    dc->SelectObject(&pen);
    dc->RoundRect(rect, CPoint(12, 12));
    CString text;
    CWnd::FromHandle(draw.hdr.hwndFrom)->GetWindowText(text);
    if (body.GetSafeHandle()) dc->SelectObject(&body);
    const auto width = dc->GetTextExtent(text).cx;
    if (auto glyph = Glyph(id); glyph && icons.GetSafeHandle() && width + 28 <= rect.Width())
    {
        const int left = rect.left + (rect.Width() - width - 20) / 2;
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
