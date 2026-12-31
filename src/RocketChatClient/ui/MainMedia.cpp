#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "Theme.h"

#include <afxcontrolbarutil.h>
#include <algorithm>
#include <cmath>
#include <mfapi.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <shlwapi.h>
#include <wrl.h>
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "oleaut32.lib")

namespace
{
using namespace Microsoft::WRL;

// 不保留窗口指针，解码事件由界面定时器读取。关闭窗口后到达的通知不会访问旧控件。
class PlayerEvents final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaEngineNotify>
{
public:
    std::atomic<bool> failed{false};

    HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR parameter, DWORD) override
    {
        if (event == MF_MEDIA_ENGINE_EVENT_NOTIFYSTABLESTATE && parameter)
            ::SetEvent(reinterpret_cast<HANDLE>(parameter));
        if (event == MF_MEDIA_ENGINE_EVENT_ERROR)
            failed = true;
        return S_OK;
    }
};

const wchar_t* VideoName(const std::string& data, const std::string& mime)
{
    // 只提供本地容器格式提示，绝不把消息中的 URL、文件名或播放列表交给播放器。
    if (data.size() < 16)
        return nullptr;
    if (!data.compare(4, 4, "ftyp") || !data.compare(4, 4, "moov") || !data.compare(4, 4, "mdat"))
        return mime == "video/quicktime" ? L"clip.mov" : L"clip.mp4";
    if (!data.compare(0, 4, "\x1a\x45\xdf\xa3"))
        return mime == "video/webm" ? L"clip.webm" : L"clip.mkv";
    if (!data.compare(0, 4, "RIFF") && !data.compare(8, 4, "AVI "))
        return L"clip.avi";
    if (!data.compare(0, 8, "\x30\x26\xb2\x75\x8e\x66\xcf\x11"))
        return L"clip.wmv";
    return nullptr;
}

class CAttachmentDlg final : public CDialogEx
{
public:
    CAttachmentDlg(CWnd* owner, std::wstring name, std::wstring text)
        : CDialogEx(IDD_ATTACHMENT, owner),
          title(std::move(name)),
          body(std::move(text))
    {
    }

private:
    std::wstring title, body;

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        SetWindowText(title.c_str());
        SetDlgItemText(IDC_ATTACHMENT_BODY, body.c_str());
        CenterWindow();
        return TRUE;
    }
};

// 画布自己捕获鼠标，拖出窗口也会收到松开事件。缩放、平移和绘制使用同一份坐标。
class CMediaSurface final : public CStatic
{
public:
    explicit CMediaSurface(const ImageCodec::Bitmap& image) : m_image(&image) {}

    void SetImage(const ImageCodec::Bitmap& image)
    {
        if (GetCapture() == this)
            ::ReleaseCapture();
        m_image = &image;
        m_scrollX = m_scrollY = 0.5;
        m_zoomStep = m_wheelDelta = 0;
        UpdateLabel();
        Invalidate(FALSE);
    }

    /// 工具栏与键盘以画面中央为中心缩放，零表示恢复适应窗口。
    void ZoomBy(int steps)
    {
        m_wheelDelta = 0;
        CRect view;
        GetClientRect(view);
        ZoomAt(steps ? m_zoomStep + steps : 0, view, view.CenterPoint());
    }

    /// 累积高精度滚轮的半格增量，只处理落在画布内的滚轮消息。
    BOOL Wheel(short delta, CPoint point)
    {
        CRect view;
        GetClientRect(view);
        ScreenToClient(&point);
        if (!view.PtInRect(point))
            return FALSE;
        m_wheelDelta += delta;
        const int steps = m_wheelDelta / WHEEL_DELTA;
        m_wheelDelta %= WHEEL_DELTA;
        if (steps)
            ZoomAt(m_zoomStep + steps, view, point);
        return TRUE;
    }

    /// 仅在图片超出视口的方向移动，短边保留居中。
    void Pan(CSize offset)
    {
        if (m_zoomStep <= 0)
            return;
        CRect view;
        GetClientRect(view);
        const auto image = ImageRect(view);
        auto move = [](double current, int distance, int overflow) {
            return overflow > 0 ? std::clamp(current - distance / double(overflow), 0.0, 1.0) : 0.5;
        };
        m_scrollX = move(m_scrollX, offset.cx, image.Width() - view.Width());
        m_scrollY = move(m_scrollY, offset.cy, image.Height() - view.Height());
        Invalidate(FALSE);
    }

    /// 窄窗口保留比例和当前可用的手势。
    void UpdateLabel()
    {
        auto* label = GetParent()->GetDlgItem(IDC_MEDIA_INFO);
        CRect box;
        label->GetClientRect(box);
        CString text;
        text.Format(L"%d%%", static_cast<int>(std::lround(Zoom() * 100)));
        if (box.Width() >= 208)
            text += m_zoomStep > 0 ? L"    ·    拖动平移，双击还原" : L"    ·    滚轮缩放，双击放大";
        else if (box.Width() >= 110)
            text += m_zoomStep > 0 ? L"  ·  可拖动" : L"  ·  滚轮缩放";
        label->SetWindowText(text);
    }

private:
    const ImageCodec::Bitmap* m_image;
    CPoint m_last{};
    int m_zoomStep = 0, m_wheelDelta = 0;
    double m_scrollX = 0.5, m_scrollY = 0.5;

    LRESULT WindowProc(UINT msg, WPARAM wp, LPARAM lp) override
    {
        if (m_image->pixels.empty())
            return CStatic::WindowProc(msg, wp, lp);
        switch (msg)
        {
        case WM_SETCURSOR:
            ::SetCursor(::LoadCursor(nullptr, m_zoomStep > 0 ? IDC_HAND : IDC_ARROW));
            return TRUE;
        case WM_LBUTTONDOWN:
            if (m_zoomStep > 0)
            {
                m_last = CPoint(lp);
                SetCapture();
                ::SetCursor(::LoadCursor(nullptr, IDC_SIZEALL));
            }
            return 0;
        case WM_CANCELMODE:
            if (GetCapture() == this)
                ::ReleaseCapture();
            break;
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP:
            // 捕获被系统夺走后立即停止平移，无需等待下一次按键。
            if (GetCapture() == this)
            {
                const CPoint point(lp);
                Pan(point - m_last);
                m_last = point;
                if (msg == WM_LBUTTONUP)
                {
                    ::ReleaseCapture();
                    ::SetCursor(::LoadCursor(nullptr, IDC_HAND));
                }
                return 0;
            }
            break;
        case WM_LBUTTONDBLCLK:
        {
            CRect view;
            GetClientRect(view);
            m_wheelDelta = 0;
            ZoomAt(m_zoomStep > 0 ? 0 : 4, view, CPoint(lp));
            return 0;
        }
        }
        return CStatic::WindowProc(msg, wp, lp);
    }

    // 以适应窗口的尺寸为基准，每四格放大一倍。回到第 0 格时恢复完整预览。
    double Zoom() const { return std::exp2(m_zoomStep / 4.0); }

    CRect ImageRect(const CRect& view) const
    {
        const auto scale =
            Zoom() * (std::min)(view.Width() / double(m_image->width), view.Height() / double(m_image->height));
        const int width = (std::max)(1, static_cast<int>(std::lround(scale * m_image->width)));
        const int height = (std::max)(1, static_cast<int>(std::lround(scale * m_image->height)));
        const auto left = view.left + std::lround((view.Width() - width) * (width > view.Width() ? m_scrollX : 0.5));
        const auto top = view.top + std::lround((view.Height() - height) * (height > view.Height() ? m_scrollY : 0.5));
        return CRect(left, top, left + width, top + height);
    }

    void ZoomAt(int step, const CRect& view, CPoint point)
    {
        if (!m_image->width || !m_image->height || view.IsRectEmpty())
            return;
        if (GetCapture() == this)
            ::ReleaseCapture();
        step = std::clamp(step, -8, 12);
        const auto before = ImageRect(view);
        m_zoomStep = step;
        const auto after = ImageRect(view);
        // 固定指针下的图像位置。超出窗口的部分按比例分配到两边，避免越过图片边界。
        auto scroll = [](int cursor, int origin, int oldSize, int newSize, int visible) {
            if (newSize <= visible)
                return 0.5;
            const double anchor = (cursor - origin) / double(oldSize);
            return std::clamp((anchor * newSize - cursor) / (newSize - visible), 0.0, 1.0);
        };
        m_scrollX = scroll(point.x, before.left, before.Width(), after.Width(), view.Width());
        m_scrollY = scroll(point.y, before.top, before.Height(), after.Height(), view.Height());
        UpdateLabel();
        auto* dialog = GetParent();
        dialog->GetDlgItem(IDC_MEDIA_ZOOM_OUT)->EnableWindow(step > -8);
        dialog->GetDlgItem(IDC_MEDIA_ZOOM_IN)->EnableWindow(step < 12);
        Invalidate(FALSE);
    }

    void DrawItem(LPDRAWITEMSTRUCT item) override
    {
        const CRect r(item->rcItem);
        if (r.IsRectEmpty())
            return;
        auto* surface = CDC::FromHandle(item->hDC);
        constexpr COLORREF BACKGROUND = RGB(20, 20, 21);
        if (m_image->pixels.empty())
            return surface->FillSolidRect(r, RGB(0, 0, 0));

        // 只缓冲可见区域。将底色与缩放后的图像一次提交，避免滚轮连动时露出清屏帧。
        CMemDC frame(*surface, r);
        auto& dc = frame.GetDC();
        dc.FillSolidRect(r, BACKGROUND);
        const auto w = m_image->width, h = m_image->height;
        if (!w || !h)
            return;
        const auto image = ImageRect(r);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -static_cast<LONG>(h);
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        const int saved = dc.SaveDC();
        dc.SetStretchBltMode(HALFTONE);
        dc.SetBrushOrg(0, 0);
        ::StretchDIBits(
            dc.GetSafeHdc(), image.left, image.top, image.Width(), image.Height(), 0, 0, w, h, m_image->pixels.data(),
            &info, DIB_RGB_COLORS, SRCCOPY);
        if (saved != 0)
            dc.RestoreDC(saved);
    }
};

class CMediaDlg final : public CDialogEx, public std::enable_shared_from_this<CMediaDlg>
{
public:
    CMediaDlg(CWnd* parent, const std::wstring& title, MediaQueue::PreviewPtr data)
        : CDialogEx(IDD_MEDIA, parent),
          m_title(title),
          m_data(std::move(data)),
          m_surface(*m_data)
    {
    }

    std::function<void(int)> navigate;
    bool loading = false;

    void ShowImage(const std::wstring& title, MediaQueue::PreviewPtr data)
    {
        m_data = std::move(data);
        m_surface.SetImage(*m_data);
        SetWindowText(title.c_str());
    }

private:
    std::wstring m_title;
    MediaQueue::PreviewPtr m_data;
    CMediaSurface m_surface;
    ComPtr<IMFMediaEngineEx> m_player;
    ComPtr<PlayerEvents> m_events;
    HMODULE m_platform = nullptr;
    decltype(&MFShutdown) m_shutdown = nullptr;
    bool m_ready = false, m_seeking = false, m_fullscreen = false;
    WINDOWPLACEMENT m_placement{sizeof(WINDOWPLACEMENT)};

    bool Video() const { return !m_data->bytes.empty(); }

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        if (!m_surface.SubclassDlgItem(IDC_MEDIA_SURFACE, this))
        {
            EndDialog(IDABORT);
            return FALSE;
        }
        Theme::Apply(*this);
        SetWindowText((m_title + (navigate ? L" · PageUp 上一张 / PageDown 下一张" : L"")).c_str());
        for (int id : {IDC_MEDIA_PLAY, IDC_MEDIA_SEEK, IDC_MEDIA_MUTE, IDC_MEDIA_VOLUME})
            GetDlgItem(id)->ShowWindow(Video() ? SW_SHOW : SW_HIDE);
        for (int id : {IDC_MEDIA_ZOOM_OUT, IDC_MEDIA_ZOOM_IN, IDC_MEDIA_FIT})
            GetDlgItem(id)->ShowWindow(Video() ? SW_HIDE : SW_SHOW);
        MONITORINFO info{sizeof(info)};
        if (::GetMonitorInfo(::MonitorFromWindow(GetOwner()->GetSafeHwnd(), MONITOR_DEFAULTTONEAREST), &info))
        {
            CRect window, work(info.rcWork);
            GetWindowRect(window);
            if (window.Width() > work.Width() || window.Height() > work.Height())
                SetWindowPos(
                    nullptr, 0, 0, (std::min)(window.Width(), work.Width()), (std::min)(window.Height(), work.Height()),
                    SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        m_ready = true;
        Layout();
        CenterWindow();
        if (Video())
        {
            SendDlgItemMessage(IDC_MEDIA_SEEK, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
            SendDlgItemMessage(IDC_MEDIA_VOLUME, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
            SetDlgItemText(IDC_MEDIA_INFO, L"正在打开视频…");
            if (!StartPlayer())
                Fail();
            else
            {
                UpdateVolume();
                SetTimer(1, 200, nullptr);
            }
        }
        return TRUE;
    }

    bool StartPlayer()
    {
        const auto* filename = VideoName(m_data->bytes, m_data->mime);
        if (!filename)
            return false;
        // N 版系统可能未安装媒体功能包。按需加载，避免影响登录和普通聊天。
        m_platform = ::LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m_platform)
            return false;
        auto start = reinterpret_cast<decltype(&MFStartup)>(::GetProcAddress(m_platform, "MFStartup"));
        auto stop = reinterpret_cast<decltype(&MFShutdown)>(::GetProcAddress(m_platform, "MFShutdown"));
        auto attributes =
            reinterpret_cast<decltype(&MFCreateAttributes)>(::GetProcAddress(m_platform, "MFCreateAttributes"));
        auto wrap = reinterpret_cast<decltype(&MFCreateMFByteStreamOnStream)>(
            ::GetProcAddress(m_platform, "MFCreateMFByteStreamOnStream"));
        if (!start || !stop || !attributes || !wrap || FAILED(start(MF_VERSION, MFSTARTUP_FULL)))
            return false;
        m_shutdown = stop;
        ComPtr<IMFMediaEngineClassFactory> factory;
        ComPtr<IMFAttributes> settings;
        ComPtr<IMFMediaEngine> engine;
        ComPtr<IStream> stream;
        ComPtr<IMFByteStream> source;
        m_events = Make<PlayerEvents>();
        auto window = m_surface.GetSafeHwnd();
        if (!m_events ||
            FAILED(
                ::CoCreateInstance(
                    CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
                    IID_PPV_ARGS(factory.GetAddressOf()))) ||
            FAILED(attributes(&settings, 2)) ||
            FAILED(settings->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, m_events.Get())) ||
            FAILED(settings->SetUINT64(MF_MEDIA_ENGINE_PLAYBACK_HWND, reinterpret_cast<UINT64>(window))) ||
            FAILED(factory->CreateInstance(0, settings.Get(), &engine)) || FAILED(engine.As(&m_player)))
            return false;
        stream.Attach(
            ::SHCreateMemStream(
                reinterpret_cast<const BYTE*>(m_data->bytes.data()), static_cast<UINT>(m_data->bytes.size())));
        if (!stream || FAILED(wrap(stream.Get(), &source)))
            return false;
        auto name = ::SysAllocString(filename);
        if (!name)
            return false;
        auto hr = m_player->SetSourceFromByteStream(source.Get(), name);
        ::SysFreeString(name);
        if (FAILED(hr))
            return false;
        FitVideo();
        return SUCCEEDED(m_player->Play());
    }

    void FitVideo()
    {
        if (!m_player)
            return;
        CRect surface;
        m_surface.GetClientRect(&surface);
        MFARGB black{0, 0, 0, 255};
        m_player->UpdateVideoStream(nullptr, &surface, &black);
    }

    void Fail()
    {
        KillTimer(1);
        SetDlgItemText(IDC_MEDIA_INFO, L"无法解码视频");
        if (m_player)
            m_player->Shutdown();
        m_player.Reset();
        for (int id : {IDC_MEDIA_PLAY, IDC_MEDIA_SEEK, IDC_MEDIA_MUTE, IDC_MEDIA_VOLUME})
            GetDlgItem(id)->EnableWindow(FALSE);
        MessageBox(
            L"无法播放这个视频。请检查文件格式和 Windows 媒体功能包，或右键消息将附件另存为。", L"视频播放",
            MB_ICONINFORMATION);
    }

    void Layout()
    {
        using Theme::ChatPx;
        CRect client;
        GetClientRect(client);
        const int w = client.Width(), h = client.Height();
        const int bar = ChatPx(Video() ? 82 : 54);
        if (w < ChatPx(400) || h <= bar)
            return;
        m_surface.SetWindowPos(nullptr, 0, 0, w, h - bar, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
        const int top = h - ChatPx(43), height = ChatPx(32);
        auto place = [&](int id, int x, int width) {
            GetDlgItem(id)->MoveWindow(x, top, width, height);
        };
        place(IDCANCEL, w - ChatPx(72), ChatPx(60));
        place(IDC_MEDIA_FULLSCREEN, w - ChatPx(164), ChatPx(84));
        if (Video())
        {
            // 进度条单独占一行，窗口收窄时给时间和音量保留可用空间。
            GetDlgItem(IDC_MEDIA_SEEK)->MoveWindow(ChatPx(8), h - bar + ChatPx(6), w - ChatPx(16), ChatPx(25));
            place(IDC_MEDIA_PLAY, ChatPx(12), ChatPx(60));
            const int slider = std::clamp(w - ChatPx(490), ChatPx(52), ChatPx(132));
            const int mute = w - ChatPx(258) - slider;
            place(IDC_MEDIA_INFO, ChatPx(80), (std::max)(1, mute - ChatPx(84)));
            place(IDC_MEDIA_MUTE, mute, ChatPx(76));
            GetDlgItem(IDC_MEDIA_VOLUME)->MoveWindow(mute + ChatPx(80), top + ChatPx(4), slider, ChatPx(24));
            FitVideo();
        }
        else
        {
            place(IDC_MEDIA_ZOOM_OUT, ChatPx(12), ChatPx(56));
            place(IDC_MEDIA_ZOOM_IN, ChatPx(76), ChatPx(56));
            place(IDC_MEDIA_FIT, ChatPx(140), ChatPx(84));
            place(IDC_MEDIA_INFO, ChatPx(238), (std::max)(1, w - ChatPx(410)));
            m_surface.UpdateLabel();
            m_surface.Invalidate(FALSE);
        }
    }

    afx_msg void OnZoom(UINT id) { m_surface.ZoomBy(id == IDC_MEDIA_FIT ? 0 : id == IDC_MEDIA_ZOOM_IN ? 1 : -1); }

    afx_msg BOOL OnMouseWheel(UINT flags, short delta, CPoint point)
    {
        if (!m_ready || Video())
            return CDialogEx::OnMouseWheel(flags, delta, point);
        return m_surface.Wheel(delta, point);
    }

    afx_msg void OnFullscreen()
    {
        constexpr DWORD frame = WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MAXIMIZEBOX;
        if (GetCapture() == &m_surface)
            ::ReleaseCapture();
        if (m_fullscreen)
        {
            ModifyStyle(0, frame, SWP_FRAMECHANGED);
            SetWindowPlacement(&m_placement);
        }
        else
        {
            MONITORINFO info{sizeof(info)};
            if (!GetWindowPlacement(&m_placement) ||
                !::GetMonitorInfo(::MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), &info))
                return;
            if (IsZoomed())
                ShowWindow(SW_RESTORE);
            ModifyStyle(frame, 0);
            const CRect screen(info.rcMonitor);
            SetWindowPos(
                &wndTop, screen.left, screen.top, screen.Width(), screen.Height(),
                SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        }
        m_fullscreen = !m_fullscreen;
        SetDlgItemText(IDC_MEDIA_FULLSCREEN, m_fullscreen ? L"退出全屏" : L"全屏");
    }

    BOOL PreTranslateMessage(MSG* msg) override
    {
        if (m_ready && msg->message == WM_KEYDOWN)
        {
            const auto key = msg->wParam;
            const bool repeat = (msg->lParam & (1L << 30)) != 0;
            if (key == VK_F11 || (key == VK_ESCAPE && m_fullscreen))
            {
                if (!repeat)
                    OnFullscreen();
                return TRUE;
            }
            if (!Video())
            {
                const int pan = Theme::ChatPx(48);
                switch (key)
                {
                case VK_PRIOR:
                case VK_NEXT:
                    if (navigate && !loading)
                        navigate(key == VK_PRIOR ? -1 : 1);
                    return TRUE;
                case VK_ADD:
                case VK_OEM_PLUS:
                    m_surface.ZoomBy(1);
                    return TRUE;
                case VK_SUBTRACT:
                case VK_OEM_MINUS:
                    m_surface.ZoomBy(-1);
                    return TRUE;
                case '0':
                case VK_NUMPAD0:
                    m_surface.ZoomBy(0);
                    return TRUE;
                case VK_LEFT:
                case VK_RIGHT:
                    m_surface.Pan(CSize(key == VK_LEFT ? pan : -pan, 0));
                    return TRUE;
                case VK_UP:
                case VK_DOWN:
                    m_surface.Pan(CSize(0, key == VK_UP ? pan : -pan));
                    return TRUE;
                }
            }
            else if (m_player)
            {
                switch (key)
                {
                case VK_SPACE:
                    if (!repeat)
                        OnPlay();
                    return TRUE;
                case 'M':
                    if (!repeat)
                        OnMute();
                    return TRUE;
                case VK_LEFT:
                case VK_RIGHT:
                {
                    const double elapsed = m_player->GetCurrentTime(), duration = m_player->GetDuration();
                    if (std::isfinite(elapsed) && std::isfinite(duration) && duration > 0)
                        m_player->SetCurrentTime(std::clamp(elapsed + (key == VK_LEFT ? -5. : 5.), 0., duration));
                    return TRUE;
                }
                case VK_UP:
                case VK_DOWN:
                    SetPlayerVolume(m_player->GetVolume() + (key == VK_UP ? 0.05 : -0.05));
                    return TRUE;
                }
            }
        }
        return CDialogEx::PreTranslateMessage(msg);
    }

    void OnOK() override {}

    afx_msg void OnSize(UINT type, int cx, int cy)
    {
        CDialogEx::OnSize(type, cx, cy);
        if (m_ready && type != SIZE_MINIMIZED)
            Layout();
    }

    afx_msg void OnGetMinMaxInfo(MINMAXINFO* info)
    {
        CDialogEx::OnGetMinMaxInfo(info);
        info->ptMinTrackSize = {Theme::ChatPx(540), Theme::ChatPx(280)};
    }

    afx_msg void OnPlay()
    {
        if (!m_player)
            return;
        if (m_player->IsEnded())
        {
            m_player->SetCurrentTime(0);
            m_player->Play();
        }
        else if (m_player->IsPaused())
            m_player->Play();
        else
            m_player->Pause();
    }

    void UpdateVolume()
    {
        SendDlgItemMessage(IDC_MEDIA_VOLUME, TBM_SETPOS, TRUE, std::lround(m_player->GetVolume() * 100));
        SetDlgItemText(IDC_MEDIA_MUTE, m_player->GetMuted() ? L"取消静音" : L"静音");
    }

    void SetPlayerVolume(double volume)
    {
        if (SUCCEEDED(m_player->SetVolume(std::clamp(volume, 0., 1.))) && m_player->GetMuted())
            m_player->SetMuted(FALSE);
        UpdateVolume();
    }

    afx_msg void OnMute()
    {
        if (!m_player)
            return;
        m_player->SetMuted(!m_player->GetMuted());
        UpdateVolume();
    }

    static CString TimeLabel(double value)
    {
        const int seconds = static_cast<int>(std::clamp(value, 0., 3600000.));
        CString label;
        if (seconds >= 3600)
            label.Format(L"%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
        else
            label.Format(L"%02d:%02d", seconds / 60, seconds % 60);
        return label;
    }

    afx_msg void OnHScroll(UINT code, UINT pos, CScrollBar* bar)
    {
        if (m_player && bar && bar->GetDlgCtrlID() == IDC_MEDIA_VOLUME)
        {
            if (code != TB_ENDTRACK)
                SetPlayerVolume(SendDlgItemMessage(IDC_MEDIA_VOLUME, TBM_GETPOS) / 100.0);
            return;
        }
        if (!m_player || !bar || bar->GetDlgCtrlID() != IDC_MEDIA_SEEK)
            return CDialogEx::OnHScroll(code, pos, bar);
        m_seeking = code == TB_THUMBTRACK;
        const auto duration = m_player->GetDuration();
        if (!std::isfinite(duration) || duration <= 0 || code == TB_ENDTRACK)
            return;
        const double target = duration * SendDlgItemMessage(IDC_MEDIA_SEEK, TBM_GETPOS) / 1000.0;
        SetDlgItemText(IDC_MEDIA_INFO, TimeLabel(target) + L" / " + TimeLabel(duration));
        if (!m_seeking)
            m_player->SetCurrentTime(target);
    }

    afx_msg void OnTimer(UINT_PTR id)
    {
        if (id != 1 || !m_player)
            return;
        if (m_events->failed.exchange(false))
            return Fail();
        const double duration = m_player->GetDuration(), elapsed = m_player->GetCurrentTime();
        if (!std::isfinite(duration) || duration <= 0 || !std::isfinite(elapsed))
            return;
        auto update = [&](int control, const CString& text) {
            CString previous;
            GetDlgItemText(control, previous);
            if (previous != text)
                SetDlgItemText(control, text);
        };
        update(IDC_MEDIA_PLAY, m_player->IsEnded() ? L"重播" : m_player->IsPaused() ? L"播放" : L"暂停");
        if (m_seeking)
            return;
        SendDlgItemMessage(
            IDC_MEDIA_SEEK, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::clamp(elapsed / duration, 0.0, 1.0) * 1000));
        update(IDC_MEDIA_INFO, TimeLabel(elapsed) + L" / " + TimeLabel(duration));
    }

    afx_msg void OnSliderDraw(NMHDR* header, LRESULT* result)
    {
        *result = Theme::DrawSlider(*reinterpret_cast<NMCUSTOMDRAW*>(header));
    }

    afx_msg void OnButtonDraw(NMHDR* header, LRESULT* result)
    {
        *result = Theme::DrawButton(*reinterpret_cast<NMCUSTOMDRAW*>(header));
    }

    afx_msg void OnDestroy()
    {
        m_ready = false;
        KillTimer(1);
        if (m_player)
            m_player->Shutdown();
        m_player.Reset();
        m_events.Reset();
        if (m_shutdown)
            m_shutdown();
        if (m_platform)
            ::FreeLibrary(m_platform);
        CDialogEx::OnDestroy();
    }

    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* wnd, UINT type)
    {
        if (type == CTLCOLOR_STATIC && wnd && wnd->GetDlgCtrlID() == IDC_MEDIA_SURFACE && !Video())
            return static_cast<HBRUSH>(::GetStockObject(NULL_BRUSH));
        return Theme::ControlColor(dc, type, CDialogEx::OnCtlColor(dc, wnd, type));
    }
    DECLARE_MESSAGE_MAP()
};

BEGIN_MESSAGE_MAP(CMediaDlg, CDialogEx)
    ON_WM_CTLCOLOR()
    ON_WM_MOUSEWHEEL()
    ON_WM_GETMINMAXINFO()
    ON_WM_SIZE()
    ON_WM_TIMER()
    ON_WM_HSCROLL()
    ON_CONTROL_RANGE(BN_CLICKED, IDC_MEDIA_ZOOM_OUT, IDC_MEDIA_FIT, &CMediaDlg::OnZoom)
    ON_STN_CLICKED(IDC_MEDIA_SURFACE, &CMediaDlg::OnPlay)
    ON_BN_CLICKED(IDC_MEDIA_PLAY, &CMediaDlg::OnPlay)
    ON_BN_CLICKED(IDC_MEDIA_MUTE, &CMediaDlg::OnMute)
    ON_BN_CLICKED(IDC_MEDIA_FULLSCREEN, &CMediaDlg::OnFullscreen)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_MEDIA_SEEK, &CMediaDlg::OnSliderDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_MEDIA_VOLUME, &CMediaDlg::OnSliderDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_MEDIA_PLAY, &CMediaDlg::OnButtonDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_MEDIA_ZOOM_OUT, &CMediaDlg::OnButtonDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_MEDIA_ZOOM_IN, &CMediaDlg::OnButtonDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_MEDIA_FIT, &CMediaDlg::OnButtonDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_MEDIA_MUTE, &CMediaDlg::OnButtonDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_MEDIA_FULLSCREEN, &CMediaDlg::OnButtonDraw)
    ON_NOTIFY(NM_CUSTOMDRAW, IDCANCEL, &CMediaDlg::OnButtonDraw)
    ON_WM_DESTROY()
END_MESSAGE_MAP()
}

bool CMainDlg::IsSnapshot() const
{
    if (m_context)
        return !m_contextHasPage;
    return m_search ? m_localSearch : !m_initial && !m_preview.empty();
}

const std::vector<Message>& CMainDlg::VisibleMessages() const
{
    if (m_context)
        return m_contextPager.Messages();
    return m_search ? m_results : (IsSnapshot() ? m_preview : m_pager.Messages());
}

const Message* CMainDlg::FindMessage(const std::string& id) const
{
    if (id.empty())
        return nullptr;
    const auto& source = VisibleMessages();
    const auto it = std::find_if(source.begin(), source.end(), [&](const Message& m) {
        return !m.removed && !m.encrypted && m.messageId == id && m.roomId == m_room.roomId;
    });
    return it == source.end() ? nullptr : &*it;
}

void CMainDlg::ViewAttachment(Message msg)
{
    if (msg.MediaType() != Message::Media::File)
        return OpenMedia(msg);
    if (m_closing || m_denied || m_room.encrypted || IsSnapshot())
        return;
    auto show = [epoch = m_epoch, query = m_query, msg](CMainDlg& ui, const MediaQueue::PreviewPtr& data) {
        if (ui.m_epoch != epoch || ui.m_query != query || ui.m_denied || ui.m_room.encrypted || !ui.IsWindowVisible() ||
            !ui.IsWindowEnabled())
            return;
        auto current = ui.FindMessage(msg.messageId);
        if (!current || current->filePath != msg.filePath)
            return;
        std::wstring text =
            L"文件名  " + Utf8ToWide(msg.attachment) +
            (msg.fileSize.empty() ? L"" : L"  ·  " + Utf8ToWide(msg.fileSize)) + L"\r\n类型  " +
            Utf8ToWide(msg.mime.empty() ? "application/octet-stream" : msg.mime) + L"\r\n上传者  " +
            Utf8ToWide(msg.sender.displayName.empty() ? msg.sender.username : msg.sender.displayName) + L"\r\n\r\n";
        if (!data)
            text += L"此格式不支持内嵌预览，可另存为后查看。";
        else if (!data->error.empty())
            text += Utf8ToWide(data->error);
        else
        {
            for (auto c : Utf8ToWide(data->bytes))
            {
                if (c == L'\n' && text.back() != L'\r')
                    text += L'\r';
                text += c;
            }
        }
        CAttachmentDlg dialog(&ui, Utf8ToWide(msg.attachment), std::move(text));
        if (dialog.DoModal() == IDOK && epoch == ui.m_epoch && !ui.m_closing && !ui.m_denied)
            ui.Save(msg);
    };
    auto ext = std::filesystem::path(Utf8ToWide(msg.attachment)).extension().wstring();
    bool plain = msg.mime.starts_with("text/") || msg.mime == "application/json";
    for (auto type : {L".txt", L".log", L".csv", L".md", L".json", L".xml"})
        if (!_wcsicmp(type, ext.c_str()))
            plain = true;
    if (!plain)
        return show(*this, {});
    if (m_mediaBusy)
        return Status(L"正在读取上一份附件，请稍候");
    m_mediaBusy = true;
    Status(L"正在读取文本附件…");
    m_files.Preview(
        m_api->GetSession(), msg, m_room.ConversationName(m_preferences.roomNotes),
        Bind([show, epoch = m_epoch, query = m_query](CMainDlg& ui, const MediaQueue::PreviewPtr& data) {
            ui.m_mediaBusy = false;
            if (epoch != ui.m_epoch || query != ui.m_query || ui.m_denied)
                return;
            ui.Status(L"");
            show(ui, data);
        }),
        DownloadStatus(msg, true));
}

void CMainDlg::OpenMedia(const Message& msg)
{
    if (m_mediaBusy)
        return Status(L"正在读取上一份附件，请稍候");
    if (m_closing || m_denied || m_room.encrypted || IsSnapshot())
        return;
    const auto session = m_api->GetSession();
    if (msg.UploadPath(session.serverUrl).empty())
        return Status(L"仅支持预览本站的上传文件", true);
    m_mediaBusy = true;
    Status(L"正在读取附件…");
    m_files.Preview(
        session, msg, m_room.ConversationName(m_preferences.roomNotes),
        Bind([epoch = m_epoch, query = m_query, id = msg.messageId,
              path = msg.filePath](CMainDlg& ui, const MediaQueue::PreviewPtr& data) {
            ui.m_mediaBusy = false;
            if (ui.m_epoch != epoch || ui.m_query != query || ui.m_denied || ui.IsSnapshot())
                return;
            ui.Status(L"");
            if (!ui.IsWindowVisible() || !ui.IsWindowEnabled())
                return;
            const auto* current = ui.FindMessage(id);
            if (!current || current->filePath != path)
                return;
            if (!data->error.empty())
                return ui.Status(Utf8ToWide(data->error), true);
            ui.Status(L"附件已读取");
            auto dialog = std::make_shared<CMediaDlg>(&ui, Utf8ToWide(current->attachment), data);
            if (current->MediaType() == Message::Media::Image)
            {
                auto gallery = std::make_shared<std::vector<Message>>();
                const auto& source = ui.VisibleMessages();
                for (const auto& image : source)
                    if (!image.removed && !image.encrypted && image.roomId == ui.m_room.roomId &&
                        image.MediaType() == Message::Media::Image &&
                        !image.UploadPath(ui.m_api->GetSession().serverUrl).empty())
                        gallery->push_back(image);
                std::stable_sort(gallery->begin(), gallery->end(), [](const Message& a, const Message& b) {
                    return a.timestampMs < b.timestampMs;
                });
                const auto selected = std::find_if(gallery->begin(), gallery->end(), [&](const Message& image) {
                    return image.messageId == id;
                });
                auto position = std::make_shared<int>(static_cast<int>(selected - gallery->begin()));
                auto weak = std::weak_ptr<CMediaDlg>(dialog);
                dialog->navigate = [&ui, weak, gallery, position, epoch, query](int direction) {
                    auto page = weak.lock();
                    if (!page || !page->GetSafeHwnd() || page->loading)
                        return;
                    if (ui.m_epoch != epoch || ui.m_query != query || ui.m_denied)
                        return static_cast<void>(page->EndDialog(IDCANCEL));
                    int next = *position + direction;
                    while (next >= 0 && next < static_cast<int>(gallery->size()))
                    {
                        const auto* live = ui.FindMessage((*gallery)[next].messageId);
                        if (live && live->filePath == (*gallery)[next].filePath)
                            break;
                        next += direction;
                    }
                    if (next < 0 || next >= static_cast<int>(gallery->size()))
                    {
                        page->SetDlgItemText(IDC_MEDIA_INFO, direction < 0 ? L"已是第一张图片" : L"已是最后一张图片");
                        return;
                    }
                    page->loading = true;
                    page->SetDlgItemText(IDC_MEDIA_INFO, L"正在读取图片…");
                    const auto image = (*gallery)[next];
                    ui.m_files.Preview(
                        ui.m_api->GetSession(), image, ui.m_room.ConversationName(ui.m_preferences.roomNotes),
                        ui.Bind([weak, position, next, image, epoch,
                                 query](CMainDlg& owner, const MediaQueue::PreviewPtr& result) {
                            auto viewer = weak.lock();
                            if (!viewer || !viewer->GetSafeHwnd())
                                return;
                            viewer->loading = false;
                            if (owner.m_epoch != epoch || owner.m_query != query || owner.m_denied)
                                return static_cast<void>(viewer->EndDialog(IDCANCEL));
                            const auto* live = owner.FindMessage(image.messageId);
                            if (!live || live->filePath != image.filePath || !result || !result->error.empty() ||
                                result->pixels.empty())
                            {
                                viewer->SetDlgItemText(IDC_MEDIA_INFO, L"图片读取失败，可再次按翻页键重试");
                                return;
                            }
                            *position = next;
                            viewer->ShowImage(
                                Utf8ToWide(image.attachment) + L" · PageUp 上一张 / PageDown 下一张", result);
                        }));
                };
            }
            dialog->DoModal();
        }),
        DownloadStatus(msg, true));
}

void CMainDlg::ActivateMessage(const std::string& id, bool links)
{
    auto message = FindMessage(id);
    if (!message || m_closing || m_denied)
        return;
    if (!links)
    {
        if (IsSnapshot() || m_room.encrypted)
            return Status(L"请返回在线会话后打开附件");
        ViewAttachment(*message);
        return;
    }
    const auto urls = message->WebLinks();
    if (urls.empty())
        return;
    size_t index = 0;
    if (urls.size() > 1)
    {
        CMenu menu;
        menu.CreatePopupMenu();
        for (size_t n = 0; n < urls.size(); ++n)
        {
            CString label(Utf8ToWide(urls[n]).c_str());
            if (label.GetLength() > 84)
                label = label.Left(84) + L"…";
            label.Replace(L"&", L"&&");
            menu.AppendMenu(MF_STRING, n + 1, label);
        }
        CPoint pt;
        ::GetCursorPos(&pt);
        const auto choice = menu.TrackPopupMenu(TPM_NONOTIFY | TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, this);
        if (choice < 1 || choice > urls.size() || m_closing)
            return;
        index = choice - 1;
    }
    auto url = Utf8ToWide(urls[index]);
    URL_COMPONENTS parts{sizeof(parts)};
    parts.dwHostNameLength = parts.dwUserNameLength = parts.dwPasswordLength = static_cast<DWORD>(-1);
    if (!::WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts) ||
        (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) || !parts.dwHostNameLength ||
        parts.dwUserNameLength || parts.dwPasswordLength ||
        url.find_first_of(L"\u202a\u202b\u202c\u202d\u202e\u2066\u2067\u2068\u2069") != std::wstring::npos)
        return Status(L"无法打开该网址", true);
    if (MessageBox(url.c_str(), L"在默认浏览器中打开此地址？", MB_YESNO | MB_DEFBUTTON2) != IDYES || m_closing)
        return;
    if (reinterpret_cast<INT_PTR>(::ShellExecuteW(m_hWnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        Status(L"打开链接失败，请检查默认浏览器设置", true);
}

void CMainDlg::LoadThumbnail()
{
    if (!m_preferences.thumbnails || m_thumbnailBusy || !m_initial || m_denied || m_room.encrypted || IsSnapshot())
        return;
    auto id = m_view.NextThumbnail();
    auto m = FindMessage(id);
    if (!m)
        return;
    m_thumbnailBusy = true;
    m_thumbnails.Thumbnail(
        m_api->GetSession(), *m, m_room.ConversationName(m_preferences.roomNotes),
        Bind([epoch = m_epoch, query = m_query, id,
              path = m->filePath](CMainDlg& ui, const MediaQueue::PreviewPtr& data) {
            ui.m_thumbnailBusy = false;
            if (!ui.m_preferences.thumbnails || epoch != ui.m_epoch || query != ui.m_query || ui.IsSnapshot() ||
                ui.m_room.encrypted || ui.m_denied)
                return;
            auto current = ui.FindMessage(id);
            if (current && current->filePath == path)
                ui.m_view.Thumbnail(path, data);
        }));
}
