#include "pch.h"
#include "MainDlg.h"
#include "Theme.h"
#include <dwmapi.h>

namespace
{
// 遮罩只画选区。用户松开鼠标并退出遮罩后，才读取所选矩形的像素。
class CScreenshotDlg final : public CDialogEx
{
public:
    explicit CScreenshotDlg(CWnd* owner) : CDialogEx(IDD_TRAY_CAPTURE, owner) {}

    CRect selection{};

private:
    static constexpr COLORREF CLEAR = RGB(255, 0, 255);
    CPoint m_start{};
    CRect m_hint{};
    bool m_dragging = false;

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        SetWindowText(L"Rocket.Chat 截图");
        if (!::SetLayeredWindowAttributes(m_hWnd, CLEAR, 145, LWA_ALPHA | LWA_COLORKEY))
        {
            EndDialog(IDABORT);
            return FALSE;
        }
        const int x = ::GetSystemMetrics(SM_XVIRTUALSCREEN), y = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
        POINT cursor{};
        ::GetCursorPos(&cursor);
        MONITORINFO info{sizeof(info)};
        ::GetMonitorInfo(::MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &info);
        m_hint = info.rcWork;
        m_hint.OffsetRect(-x, -y);
        m_hint.top += Theme::ChatPx(35);
        m_hint.bottom = m_hint.top + Theme::ChatPx(40);
        SetWindowPos(
            &wndTopMost, x, y, ::GetSystemMetrics(SM_CXVIRTUALSCREEN), ::GetSystemMetrics(SM_CYVIRTUALSCREEN),
            SWP_SHOWWINDOW);
        SetForegroundWindow();
        SetFocus();
        return FALSE;
    }

    void OnOK() override {}

    LRESULT WindowProc(UINT msg, WPARAM wp, LPARAM lp) override
    {
        switch (msg)
        {
        case WM_SETCURSOR:
            ::SetCursor(::LoadCursor(nullptr, IDC_CROSS));
            return TRUE;
        case WM_ERASEBKGND:
            return TRUE;
        case WM_PAINT:
        {
            CPaintDC dc(this);
            CRect client;
            GetClientRect(client);
            dc.FillSolidRect(client, RGB(3, 10, 20));
            if (!m_dragging)
            {
                dc.SetBkMode(TRANSPARENT);
                dc.SetTextColor(RGB(255, 255, 255));
                const auto saved = dc.SaveDC();
                if (auto font = Theme::GetBodyFont())
                    dc.SelectObject(font);
                dc.DrawText(
                    L"拖动框选截图，松开复制到剪贴板    ·    Esc 或右键取消", m_hint,
                    DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                dc.RestoreDC(saved);
            }
            else if (!selection.IsRectEmpty())
            {
                dc.FillSolidRect(selection, CLEAR);
                CRect border(selection);
                border.InflateRect(1, 1);
                dc.Draw3dRect(border, RGB(83, 194, 255), RGB(83, 194, 255));
            }
            return 0;
        }
        case WM_LBUTTONDOWN:
            m_start = CPoint(lp);
            m_dragging = true;
            SetCapture();
            Invalidate(FALSE);
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP:
            if (!m_dragging)
                break;
            selection = CRect(m_start, CPoint(lp));
            selection.NormalizeRect();
            if (msg == WM_MOUSEMOVE)
                Invalidate(FALSE);
            else
            {
                m_dragging = false;
                ::ReleaseCapture();
                ClientToScreen(selection);
                EndDialog(selection.IsRectEmpty() ? IDCANCEL : IDOK);
            }
            return 0;
        case WM_RBUTTONDOWN:
        case WM_CANCELMODE:
            OnCancel();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && IsWindowVisible())
                OnCancel();
            break;
        }
        return CDialogEx::WindowProc(msg, wp, lp);
    }
};

bool CopyRegion(HWND owner, const CRect& area)
{
    // 与粘贴图片的大小限制保持一致，位图准备成功后再打开剪贴板。
    const int w = area.Width(), h = area.Height();
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || 4ULL * w * h > 64ULL * 1024 * 1024)
        return false;
    ::DwmFlush();
    CWindowDC screen(nullptr);
    CDC memory;
    CBitmap image;
    if (!memory.CreateCompatibleDC(&screen) || !image.CreateCompatibleBitmap(&screen, w, h))
        return false;
    auto old = memory.SelectObject(&image);
    if (!old)
        return false;
    const auto copied = memory.BitBlt(0, 0, w, h, &screen, area.left, area.top, SRCCOPY | CAPTUREBLT);
    memory.SelectObject(old);
    if (!copied || !::OpenClipboard(owner))
        return false;
    const bool ok = ::EmptyClipboard() && ::SetClipboardData(CF_BITMAP, image.GetSafeHandle());
    if (ok)
        image.Detach();  // 剪贴板接管位图。
    ::CloseClipboard();
    return ok;
}
}

void CMainDlg::Screenshot()
{
    CScreenshotDlg picker(this);
    const auto result = picker.DoModal();
    if (m_closing || result == IDCANCEL)
        return;
    if (result == IDOK && CopyRegion(m_hWnd, picker.selection))
        Status(L"截图已复制，按 Ctrl+V 可粘贴到会话");
    else
        MessageBox(L"无法复制截图，请缩小选区或稍后重试。", L"截图", MB_ICONWARNING | MB_OK);
}
