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

class CMediaDlg final : public CDialogEx
{
public:
    CMediaDlg(CWnd* parent, const std::wstring& title, MediaQueue::PreviewPtr data)
        : CDialogEx(IDD_MEDIA, parent),
          m_title(title),
          m_data(std::move(data))
    {
    }

private:
    std::wstring m_title;
    MediaQueue::PreviewPtr m_data;
    ComPtr<IMFMediaEngineEx> m_player;
    ComPtr<PlayerEvents> m_events;
    HMODULE m_platform = nullptr;
    decltype(&MFShutdown) m_shutdown = nullptr;
    bool m_ready = false, m_seeking = false;
    int m_zoomStep = 0, m_wheelDelta = 0;
    double m_scrollX = 0.5, m_scrollY = 0.5;

    bool Video() const { return !m_data->bytes.empty(); }

    BOOL OnInitDialog() override
    {
        CDialogEx::OnInitDialog();
        Theme::Apply(*this);
        SetWindowText(m_title.c_str());
        GetDlgItem(IDC_MEDIA_PLAY)->ShowWindow(Video() ? SW_SHOW : SW_HIDE);
        GetDlgItem(IDC_MEDIA_SEEK)->ShowWindow(Video() ? SW_SHOW : SW_HIDE);
        if (!Video())
            UpdateZoomLabel();
        m_ready = true;
        Layout();
        CenterWindow();
        if (Video())
        {
            SendDlgItemMessage(IDC_MEDIA_SEEK, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
            SetDlgItemText(IDC_MEDIA_INFO, L"正在打开视频…");
            if (!StartPlayer())
                Fail();
            else
                SetTimer(1, 200, nullptr);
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
        auto window = GetDlgItem(IDC_MEDIA_SURFACE)->GetSafeHwnd();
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
        GetDlgItem(IDC_MEDIA_SURFACE)->GetClientRect(&surface);
        MFARGB black{0, 0, 0, 255};
        m_player->UpdateVideoStream(nullptr, &surface, &black);
    }

    void Fail()
    {
        KillTimer(1);
        SetDlgItemText(IDC_MEDIA_INFO, L"无法解码视频");
        GetDlgItem(IDC_MEDIA_PLAY)->EnableWindow(FALSE);
        GetDlgItem(IDC_MEDIA_SEEK)->EnableWindow(FALSE);
        MessageBox(
            L"无法播放这个视频。请检查文件格式和 Windows 媒体功能包，或右键消息将附件另存为。", L"视频播放",
            MB_ICONINFORMATION);
    }

    void Layout()
    {
        CRect client;
        GetClientRect(client);
        const int w = client.Width(), h = client.Height();
        if (w < 370 || h < 160)
            return;
        auto* surface = GetDlgItem(IDC_MEDIA_SURFACE);
        if (Video())
            surface->MoveWindow(0, 0, w, h - 48);
        else
            surface->SetWindowPos(nullptr, 0, 0, w, h - 48, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
        GetDlgItem(IDC_MEDIA_PLAY)->MoveWindow(10, h - 39, 68, 30);
        GetDlgItem(IDC_MEDIA_SEEK)->MoveWindow(86, h - 39, w - 320, 30);
        GetDlgItem(IDC_MEDIA_INFO)->MoveWindow(Video() ? w - 226 : 14, h - 33, Video() ? 142 : w - 100, 22);
        GetDlgItem(IDCANCEL)->MoveWindow(w - 76, h - 39, 66, 30);
        if (Video())
            FitVideo();
        else
            surface->Invalidate(FALSE);
    }

    // 以适应窗口的尺寸为基准，每四格放大一倍。回到第 0 格时恢复完整预览。
    double Zoom() const { return std::exp2(m_zoomStep / 4.0); }

    void UpdateZoomLabel()
    {
        CString label;
        label.Format(
            L"滚轮缩放  ·  适应窗口的 %d%%  ·  拖动窗口边缘可调整大小", static_cast<int>(std::lround(Zoom() * 100)));
        SetDlgItemText(IDC_MEDIA_INFO, label);
    }

    CRect ImageRect(const CRect& view) const
    {
        const auto scale =
            Zoom() * (std::min)(view.Width() / double(m_data->width), view.Height() / double(m_data->height));
        const int width = (std::max)(1, static_cast<int>(std::lround(scale * m_data->width)));
        const int height = (std::max)(1, static_cast<int>(std::lround(scale * m_data->height)));
        const auto left = view.left + std::lround((view.Width() - width) * (width > view.Width() ? m_scrollX : 0.5));
        const auto top = view.top + std::lround((view.Height() - height) * (height > view.Height() ? m_scrollY : 0.5));
        return CRect(left, top, left + width, top + height);
    }

    afx_msg BOOL OnMouseWheel(UINT flags, short delta, CPoint point)
    {
        if (!m_ready || Video() || !m_data->width || !m_data->height)
            return CDialogEx::OnMouseWheel(flags, delta, point);
        auto* surface = GetDlgItem(IDC_MEDIA_SURFACE);
        CRect view;
        surface->GetClientRect(view);
        surface->ScreenToClient(&point);
        if (!view.PtInRect(point))
            return FALSE;

        m_wheelDelta += delta;
        const int step = std::clamp(m_zoomStep + m_wheelDelta / WHEEL_DELTA, -8, 12);
        m_wheelDelta %= WHEEL_DELTA;
        if (step == m_zoomStep)
            return TRUE;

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
        UpdateZoomLabel();
        surface->Invalidate(FALSE);
        return TRUE;
    }

    afx_msg void OnDrawItem(int id, LPDRAWITEMSTRUCT item)
    {
        if (id != IDC_MEDIA_SURFACE)
            return CDialogEx::OnDrawItem(id, item);
        const CRect r(item->rcItem);
        if (r.IsRectEmpty())
            return;
        auto* surface = CDC::FromHandle(item->hDC);
        constexpr COLORREF BACKGROUND = RGB(25, 32, 45);
        if (Video())
            return surface->FillSolidRect(r, BACKGROUND);

        // 只缓冲可见区域。将底色与缩放后的图像一次提交，避免滚轮连动时露出清屏帧。
        CMemDC frame(*surface, r);
        auto& dc = frame.GetDC();
        dc.FillSolidRect(r, BACKGROUND);
        const auto w = m_data->width, h = m_data->height;
        if (!w || !h || m_data->pixels.empty())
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
            dc.GetSafeHdc(), image.left, image.top, image.Width(), image.Height(), 0, 0, w, h, m_data->pixels.data(),
            &info, DIB_RGB_COLORS, SRCCOPY);
        if (saved != 0)
            dc.RestoreDC(saved);
    }

    afx_msg void OnSize(UINT type, int cx, int cy)
    {
        CDialogEx::OnSize(type, cx, cy);
        if (m_ready && type != SIZE_MINIMIZED)
            Layout();
    }

    afx_msg void OnGetMinMaxInfo(MINMAXINFO* info)
    {
        CDialogEx::OnGetMinMaxInfo(info);
        info->ptMinTrackSize = {460, 280};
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

    afx_msg void OnHScroll(UINT code, UINT pos, CScrollBar* bar)
    {
        if (!m_player || !bar || bar->GetDlgCtrlID() != IDC_MEDIA_SEEK)
            return CDialogEx::OnHScroll(code, pos, bar);
        m_seeking = code == TB_THUMBTRACK;
        const auto duration = m_player->GetDuration();
        if (!m_seeking && std::isfinite(duration) && duration > 0 && code != TB_ENDTRACK)
            m_player->SetCurrentTime(duration * SendDlgItemMessage(IDC_MEDIA_SEEK, TBM_GETPOS) / 1000.0);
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
        if (!m_seeking)
            SendDlgItemMessage(
                IDC_MEDIA_SEEK, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::clamp(elapsed / duration, 0.0, 1.0) * 1000));
        auto time = [](double value) {
            const int seconds = static_cast<int>(std::clamp(value, 0., 3600000.));
            CString label;
            label.Format(L"%02d:%02d", seconds / 60, seconds % 60);
            return label;
        };
        SetDlgItemText(IDC_MEDIA_INFO, time(elapsed) + L" / " + time(duration));
        SetDlgItemText(IDC_MEDIA_PLAY, m_player->IsEnded() ? L"重播" : m_player->IsPaused() ? L"播放" : L"暂停");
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
    ON_WM_DRAWITEM()
    ON_WM_MOUSEWHEEL()
    ON_WM_GETMINMAXINFO()
    ON_WM_SIZE()
    ON_WM_TIMER()
    ON_WM_HSCROLL()
    ON_BN_CLICKED(IDC_MEDIA_PLAY, &CMediaDlg::OnPlay)
    ON_WM_DESTROY()
END_MESSAGE_MAP()
}

bool CMainDlg::IsSnapshot() const
{
    return m_search ? m_localSearch : !m_initial && !m_preview.empty();
}

const Message* CMainDlg::FindMessage(const std::string& id) const
{
    if (id.empty())
        return nullptr;
    const auto& source = m_search ? m_results : (IsSnapshot() ? m_preview : m_pager.Messages());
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
            L"文件名  " + Utf8ToWide(msg.attachment) + L"\r\n类型  " +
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
        m_api->GetSession(), msg,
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
        session, msg,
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
            CMediaDlg dialog(&ui, Utf8ToWide(current->attachment), data);
            dialog.DoModal();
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
        m_api->GetSession(), *m,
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
