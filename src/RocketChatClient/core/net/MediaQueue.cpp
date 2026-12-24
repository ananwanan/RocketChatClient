#include "MediaQueue.h"
#include "core/util/CConfig.h"
#include <wincodec.h>
#include <wrl/client.h>
#include "core/util/CacheKey.h"
#include <fstream>
#include <future>
#include <chrono>
#include <algorithm>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace
{
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using Bytes = MediaQueue::Pixels;
constexpr unsigned MaxFile = 64u * 1024 * 1024;
constexpr unsigned Size = MediaQueue::Side;

std::string Utf8(const std::wstring& str)
{
    int length = WideCharToMultiByte(CP_UTF8, 0, str.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (!length) return {};
    std::string result(length, 0);
    WideCharToMultiByte(CP_UTF8, 0, str.c_str(), -1, result.data(), length, nullptr, nullptr);
    result.pop_back();
    return result;
}

HttpRequest MakeRequest(const MediaQueue::Session& s, const std::string& path, bool cookie = false)
{
    HttpRequest r;
    r.url = s.serverUrl + path;
    r.headers = {{"X-Auth-Token", s.authToken}, {"X-User-Id", s.userId}};
    if (cookie) r.headers.emplace_back("Cookie", "rc_uid=" + s.userId + "; rc_token=" + s.authToken);
    r.timeoutMs = 120000;
    return r;
}

Bytes Decode(std::string& data, unsigned& width, unsigned& height, bool avatar,
             const std::string& uploadMime = {})
{
    if (data.empty() || data.size() > (avatar ? 4u * 1024 * 1024 : MaxFile)) return {};
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> convert;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(data.data()), static_cast<DWORD>(data.size()))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) ||
        !w || !h || w > 16384 || h > 16384 || static_cast<UINT64>(w) * h > 64000000) return {};
    if (!uploadMime.empty())
    {
        GUID format{};
        if (FAILED(decoder->GetContainerFormat(&format))) return {};
        const auto& expected = uploadMime == "image/png" ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg;
        if (!IsEqualGUID(format, expected)) return {};
    }
    const double scale = (std::min)(1.0, 2560.0 / (std::max)(w, h));
    width = avatar ? Size : (std::max)(1u, static_cast<unsigned>(w * scale));
    height = avatar ? Size : (std::max)(1u, static_cast<unsigned>(h * scale));
    if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(frame.Get(), width, height, WICBitmapInterpolationModeFant)) ||
        FAILED(factory->CreateFormatConverter(&convert)) ||
        FAILED(convert->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGR,
                                  WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return {};
    Bytes pixels(width * height * 4);
    if (FAILED(convert->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()))) return {};
    return pixels;
}

MediaQueue::Action Error(std::string text)
{
    MediaQueue::Action a;
    a.error = std::move(text);
    return a;
}

std::string Mime(const fs::path& file)
{
    const auto ext = file.extension().wstring();
    const std::pair<const wchar_t*, const char*> types[] = {
        {L".png","image/png"}, {L".jpg","image/jpeg"}, {L".jpeg","image/jpeg"},
        {L".gif","image/gif"}, {L".webp","image/webp"}, {L".pdf","application/pdf"},
        {L".mov","video/quicktime"}, {L".webm","video/webm"}, {L".mkv","video/x-matroska"},
        {L".m4v","video/mp4"}, {L".avi","video/x-msvideo"}, {L".wmv","video/x-ms-wmv"},
        {L".bmp","image/bmp"}, {L".heic","image/heic"}, {L".tiff","image/tiff"},
        {L".txt","text/plain"}, {L".zip","application/zip"}, {L".mp4","video/mp4"},
        {L".docx","application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {L".xlsx","application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"}
    };
    for (auto& item : types) if (!_wcsicmp(ext.c_str(), item.first)) return item.second;
    return "application/octet-stream";
}

std::string BeginMultipart(HttpRequest& req, const std::string& field, const std::string& name,
                           const std::string& mime, size_t size)
{
    req.method = "POST";
    const auto boundary = "----RocketChatClient" + std::to_string(GetTickCount64()) + std::to_string(size);
    req.contentType = "multipart/form-data; boundary=" + boundary;
    req.body = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + field +
               "\"; filename=\"" + name + "\"\r\nContent-Type: " + mime + "\r\n\r\n";
    req.body.reserve(req.body.size() + size + 128);
    return "\r\n--" + boundary + "--\r\n";
}
}

MediaQueue::MediaQueue() : m_thread(&MediaQueue::Run, this) {}
MediaQueue::~MediaQueue() { Stop(); }

void MediaQueue::Stop()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        m_jobs.clear();
    }
    m_wake.notify_all();
    m_client.Shutdown();
    if (m_thread.joinable()) m_thread.join();
}

bool MediaQueue::Add(std::function<void()> job)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stop || m_jobs.size() >= 100) return false;
    m_jobs.push_back(std::move(job));
    m_wake.notify_one();
    return true;
}

void MediaQueue::Run()
{
    const auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!m_stop) m_client.Initialize();
    for (;;)
    {
        std::function<void()> work;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_wake.wait(lock, [&] { return m_stop.load() || !m_jobs.empty(); });
            if (m_stop) break;
            work = std::move(m_jobs.front());
            m_jobs.pop_front();
        }
        try { work(); } catch (...) { /* do not unwind a worker */ }
    }
    if (SUCCEEDED(hr)) CoUninitialize();
}

HttpResponse MediaQueue::Transfer(HttpRequest& req)
{
    auto result = std::make_shared<std::promise<HttpResponse>>();
    auto ready = result->get_future();
    if (m_stop || !m_client.Request(req, [result](const HttpResponse& r) { result->set_value(r); }))
    {
        HttpResponse r;
        r.result = HttpResult::Cancelled;
        r.transportErrorText = "传输队列不可用";
        return r;
    }
    req.body.clear();
    return ready.get();
}

void MediaQueue::Avatar(Session s, std::string uid, std::string username, std::function<void(Pixels)> done)
{
    if (!Add([=, this] {
        try
        {
            const auto key = CacheKey(s.serverUrl + "\n" + s.userId + "\n" + uid);
            const auto root = fs::path(CConfig::Instance().GetConfigFilePath()).parent_path() / L"avatars";
            const auto file = root / (key + ".bgr");
            std::error_code ec;
            if (!key.empty() && fs::is_regular_file(file, ec) &&
                fs::file_time_type::clock::now() - fs::last_write_time(file, ec) < std::chrono::hours(24))
            {
                Bytes cached(Size * Size * 4);
                std::ifstream in(file, std::ios::binary);
                if (in.read(reinterpret_cast<char*>(cached.data()), cached.size()))
                {
                    done(std::move(cached));
                    return;
                }
            }
            auto req = MakeRequest(s, "/avatar/" + RocketChatClientApi::Escape(username) + "?format=png&size=68", true);
            req.timeoutMs = 6500;
            auto response = Transfer(req);
            Bytes image;
            unsigned w{}, h{};
            if (response.result == HttpResult::Ok && response.statusCode == 200)
                image = Decode(response.body, w, h, true);
            if (!image.empty() && !key.empty())
            {
                fs::create_directories(root, ec);
                std::ofstream out(file, std::ios::binary);
                out.write(reinterpret_cast<const char*>(image.data()), image.size());
            }
            done(std::move(image));
        }
        catch (...) { done({}); }
    })) done({});
}

void MediaQueue::Upload(Session s, std::string room, Path file, Completion done)
{
    if (!Add([=, this] {
        try
        {
            if (!fs::is_regular_file(file)) return done(Error("请选择普通文件"));
            const auto n = fs::file_size(file);
            if (!n || n > MaxFile) return done(Error("文件为空或超过客户端的 64 MiB 上限"));
            const auto name = Utf8(file.filename().wstring());
            if (name.empty() || name.find_first_of("\r\n\"") != std::string::npos)
                return done(Error("文件名无效"));
            auto req = MakeRequest(s, "/api/v1/rooms.upload/" + RocketChatClientApi::Escape(room));
            const auto tail = BeginMultipart(req, "file", name, Mime(file), static_cast<size_t>(n));
            const auto start = req.body.size();
            req.body.resize(start + n);
            std::ifstream in(file, std::ios::binary);
            if (!in.read(req.body.data() + start, static_cast<std::streamsize>(n)))
                return done(Error("文件读取失败"));
            req.body += tail;
            // 4.8 的 rooms.upload 自身会创建消息，禁止再 postMessage 一次。
            done(RocketChatClientApi::DecodeAction(Transfer(req)));
        }
        catch (...) { done(Error("无法读取或上传文件")); }
    })) done(Error("文件队列已满"));
}

void MediaQueue::Download(Session s, std::string path, Path target, Completion done)
{
    if (!Add([=, this] {
        try
        {
            auto r = Fetch(s, path);
            if (r.result != HttpResult::Ok || r.statusCode != 200)
                return done(Error("下载失败，请核对权限、地址或文件大小"));
            auto tmp = target;
            tmp += L".rocket-" + std::to_wstring(GetTickCount64()) + L".part";
            HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE) return done(Error("无法创建临时文件"));
            DWORD written = 0;
            bool ok = WriteFile(f, r.body.data(), static_cast<DWORD>(r.body.size()), &written, nullptr)
                      && written == r.body.size();
            CloseHandle(f);
            if (!ok || !MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                DeleteFileW(tmp.c_str());
                return done(Error("保存失败，原文件未替换"));
            }
            Action a;
            a.success = true;
            done(a);
        }
        catch (...) { done(Error("下载失败")); }
    })) done(Error("文件队列已满"));
}

HttpResponse MediaQueue::Fetch(const Session& session, const std::string& path)
{
    Message file;
    file.filePath = path;
    auto allowed = file.UploadPath(session.serverUrl);
    if (allowed.empty())
    {
        HttpResponse r;
        r.result = HttpResult::InvalidUrl;
        return r;
    }
    auto request = MakeRequest(session, allowed, true);
    return Transfer(request);
}

void MediaQueue::Preview(Session session, Message message, PreviewDone done)
{
    auto data = std::make_shared<PreviewData>();
    if (Add([=, this] {
        try
        {
            auto response = Fetch(session, message.filePath);
            if (response.result != HttpResult::Ok || response.statusCode != 200 || response.body.empty())
                data->error = "附件读取失败，请检查访问权限和文件大小";
            else if (message.MediaType() == Message::Media::Image)
            {
                data->pixels = Decode(response.body, data->width, data->height, false);
                if (data->pixels.empty()) data->error = "图片尺寸过大、文件损坏或缺少对应的图像解码器";
            }
            else if (message.MediaType() == Message::Media::Video)
            {
                data->mime = message.mime.empty() ? response.contentType : message.mime;
                data->bytes = std::move(response.body);
            }
            else data->error = "该附件不支持预览";
        }
        catch (...) { data->error = "附件预览失败"; }
        done(data);
    })) return;
    data->error = "文件队列已满";
    done(data);
}

void MediaQueue::LoadAvatar(Path file, PreviewDone done)
{
    auto data = std::make_shared<PreviewData>();
    if (Add([file, done, data] {
        try
        {
            data->mime = Mime(file);
            const auto size = fs::file_size(file);
            if (!size || size > 4u * 1024 * 1024 || (data->mime != "image/jpeg" && data->mime != "image/png"))
                data->error = "请选择不超过 4 MiB 的 PNG 或 JPEG 图片";
            else
            {
                data->bytes.resize(static_cast<size_t>(size));
                std::ifstream in(file, std::ios::binary);
                if (in.read(data->bytes.data(), static_cast<std::streamsize>(size)))
                    data->pixels = Decode(data->bytes, data->width, data->height, true, data->mime);
                if (data->pixels.empty()) data->error = "无法解码头像，请选择其他图片";
            }
        }
        catch (...) { data->error = "无法读取头像"; }
        done(data);
    })) return;
    data->error = "文件队列已满";
    done(data);
}

void MediaQueue::SetAvatar(Session session, PreviewPtr image, Completion done)
{
    if (!image || image->pixels.empty() || image->bytes.empty()) return done(Error("未选择头像"));
    if (!Add([=, this] {
        try
        {
            auto req = MakeRequest(session, "/api/v1/users.setAvatar");
            const auto tail = BeginMultipart(req, "image", image->mime == "image/png" ? "avatar.png" : "avatar.jpg",
                                             image->mime, image->bytes.size());
            req.body += image->bytes;
            req.body += tail;
            auto result = RocketChatClientApi::DecodeAction(Transfer(req));
            if (result.success)
            {
                const auto key = CacheKey(session.serverUrl + "\n" + session.userId + "\n" + session.userId);
                const auto root = fs::path(CConfig::Instance().GetConfigFilePath()).parent_path() / L"avatars";
                std::error_code ec;
                fs::create_directories(root, ec);
                if (!key.empty())
                {
                    std::ofstream out(root / (key + ".bgr"), std::ios::binary);
                    out.write(reinterpret_cast<const char*>(image->pixels.data()), image->pixels.size());
                }
            }
            done(result);
        }
        catch (...) { done(Error("头像上传失败")); }
    })) done(Error("文件队列已满"));
}
