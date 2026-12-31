#include "MediaQueue.h"
#include "core/util/CConfig.h"
#include <wrl/client.h>
#include "core/util/CacheKey.h"
#include <fstream>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlwapi.h>
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "shlwapi.lib")
#include <future>
#include <chrono>

#pragma comment(lib, "ole32.lib")

namespace
{
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using Bytes = MediaQueue::Pixels;
constexpr unsigned MaxFile = ImageCodec::MAX_FILE_BYTES;
constexpr unsigned Size = MediaQueue::Side;

std::string Utf8(const std::wstring& str)
{
    int length = WideCharToMultiByte(CP_UTF8, 0, str.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (!length)
        return {};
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
    if (cookie)
        r.headers.emplace_back("Cookie", "rc_uid=" + s.userId + "; rc_token=" + s.authToken);
    r.timeoutMs = 120000;
    return r;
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
        {L".png", "image/png"},
        {L".jpg", "image/jpeg"},
        {L".jpeg", "image/jpeg"},
        {L".gif", "image/gif"},
        {L".webp", "image/webp"},
        {L".pdf", "application/pdf"},
        {L".mov", "video/quicktime"},
        {L".webm", "video/webm"},
        {L".mkv", "video/x-matroska"},
        {L".m4v", "video/mp4"},
        {L".avi", "video/x-msvideo"},
        {L".wmv", "video/x-ms-wmv"},
        {L".bmp", "image/bmp"},
        {L".heic", "image/heic"},
        {L".tiff", "image/tiff"},
        {L".txt", "text/plain"},
        {L".zip", "application/zip"},
        {L".mp4", "video/mp4"},
        {L".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {L".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"}};
    for (auto& item : types)
        if (!_wcsicmp(ext.c_str(), item.first))
            return item.second;
    return "application/octet-stream";
}

std::string BeginMultipart(
    HttpRequest& req,
    const std::string& field,
    const std::string& name,
    const std::string& mime,
    size_t size,
    const std::string& text = {})
{
    req.method = "POST";
    const auto boundary = "----RocketChatClient" + std::to_string(GetTickCount64()) + std::to_string(size);
    req.contentType = "multipart/form-data; boundary=" + boundary;
    // rooms.upload 由 msg 创建可提及、可编辑的正文，description 则仅是附件说明。
    if (!text.empty())
        req.body = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"msg\"\r\n\r\n" + text + "\r\n";
    req.body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + field + "\"; filename=\"" + name +
                "\"\r\nContent-Type: " + mime + "\r\n\r\n";
    req.body.reserve(req.body.size() + size + 128);
    return "\r\n--" + boundary + "--\r\n";
}
}

MediaQueue::MediaQueue() : m_thread(&MediaQueue::Run, this) {}

MediaQueue::~MediaQueue()
{
    Stop();
}

void MediaQueue::Stop()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        m_jobs.clear();
    }
    m_wake.notify_all();
    m_client.Shutdown();
    if (m_thread.joinable())
        m_thread.join();
}

bool MediaQueue::Add(std::function<void()> job, bool configuration)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // 切换保护方式不能因下载队列已满而丢失，否则之后的请求仍可能写入明文。
    if (m_stop || (!configuration && m_jobs.size() >= 100))
        return false;
    m_jobs.push_back(std::move(job));
    m_wake.notify_one();
    return true;
}

void MediaQueue::Run()
{
    const auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    m_client.SetTransportRetryCount(NetworkPolicy::APPLICATION_TRANSPORT_RETRIES);
    if (!m_stop)
        m_client.Initialize();
    for (;;)
    {
        std::function<void()> work;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_wake.wait(lock, [&] { return m_stop.load() || !m_jobs.empty(); });
            if (m_stop)
                break;
            work = std::move(m_jobs.front());
            m_jobs.pop_front();
        }
        try
        {
            work();
        }
        catch (...)
        { /* do not unwind a worker */
        }
    }
    if (SUCCEEDED(hr))
        CoUninitialize();
}

HttpResponse MediaQueue::Transfer(HttpRequest& req)
{
    auto result = std::make_shared<std::promise<HttpResponse>>();
    auto ready = result->get_future();
    // 由回调独占 promise 的最后一个引用。拷贝大响应失败时，等待方也能收到 broken_promise。
    if (m_stop || !m_client.Request(req, [result = std::move(result)](const HttpResponse& r) { result->set_value(r); }))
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
                auto req =
                    MakeRequest(s, "/avatar/" + RocketChatClientApi::Escape(username) + "?format=png&size=68", true);
                req.timeoutMs = 6500;
                auto response = Transfer(req);
                ImageCodec::Bitmap image;
                if (response.result == HttpResult::Ok && response.statusCode == 200)
                    ImageCodec::Decode(response.body, image, ImageCodec::Target::Avatar);
                if (!image.pixels.empty() && !key.empty())
                {
                    fs::create_directories(root, ec);
                    std::ofstream out(file, std::ios::binary);
                    out.write(reinterpret_cast<const char*>(image.pixels.data()), image.pixels.size());
                }
                done(std::move(image.pixels));
            }
            catch (...)
            {
                done({});
            }
        }))
        done({});
}

void MediaQueue::Upload(Session s, std::string room, Path file, Completion done, std::string text)
{
    if (!Add([=, this] {
            try
            {
                if (!fs::is_regular_file(file))
                    return done(Error("请选择普通文件"));
                const auto n = fs::file_size(file);
                if (!n || n > MaxFile)
                    return done(Error("文件为空或超过客户端的 64 MiB 上限"));
                const auto name = Utf8(file.filename().wstring());
                if (name.empty() || name.find_first_of("\r\n\"") != std::string::npos)
                    return done(Error("文件名无效"));
                auto req = MakeRequest(s, "/api/v1/rooms.upload/" + RocketChatClientApi::Escape(room));
                const auto tail = BeginMultipart(req, "file", name, Mime(file), static_cast<size_t>(n), text);
                const auto start = req.body.size();
                req.body.resize(start + n);
                std::ifstream in(file, std::ios::binary);
                if (!in.read(req.body.data() + start, static_cast<std::streamsize>(n)))
                    return done(Error("文件读取失败"));
                req.body += tail;
                // 4.8 的 rooms.upload 自身会创建消息，禁止再 postMessage 一次。
                done(RocketChatClientApi::DecodeAction(Transfer(req)));
            }
            catch (...)
            {
                done(Error("无法读取或上传文件"));
            }
        }))
        done(Error("文件队列已满"));
}

void MediaQueue::Download(
    Session s,
    Message message,
    std::string roomName,
    Path target,
    Completion done,
    DownloadProgressCallback progress)
{
    if (!Add([=, this] {
            try
            {
                auto r = Fetch(s, message, roomName, progress);
                if (r.result != HttpResult::Ok || r.statusCode != 200)
                    return done(Error("下载失败，请核对权限、地址或文件大小"));
                auto tmp = target;
                tmp += L".rocket-" + std::to_wstring(GetTickCount64()) + L".part";
                HANDLE f =
                    CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f == INVALID_HANDLE_VALUE)
                    return done(Error("无法创建临时文件"));
                DWORD written = 0;
                bool ok = WriteFile(f, r.body.data(), static_cast<DWORD>(r.body.size()), &written, nullptr) &&
                          written == r.body.size();
                CloseHandle(f);
                if (!ok ||
                    !MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                {
                    DeleteFileW(tmp.c_str());
                    return done(Error("保存失败，原文件未替换"));
                }
                Action a;
                a.success = true;
                done(a);
            }
            catch (...)
            {
                done(Error("下载失败"));
            }
        }))
        done(Error("文件队列已满"));
}

namespace
{
bool CacheHash(const std::string& key)
{
    return key.size() == 64 && key.find_first_not_of("0123456789abcdef") == std::string::npos;
}

}  // namespace

MediaQueue::Path MediaQueue::DefaultCacheRoot()
{
    return Path(CConfig::Instance().GetConfigFilePath()).parent_path();
}

void MediaQueue::CacheFolder(std::string account, std::function<void(Path)> done)
{
    if (!Add([=, this] {
            std::error_code ec;
            if (!mCache.directory.empty() && mCacheAccount == account)
            {
                fs::create_directories(mCache.directory, ec);
                if (!ec && fs::is_directory(mCache.directory, ec))
                    return done(mCache.directory);
            }
            done({});
        }))
        done({});
}

void MediaQueue::ConfigureCache(
    std::string account,
    Path directory,
    int days,
    AttachmentCache::Protection protection,
    bool cleanup)
{
    Add(
        [=, this]() mutable {
            mCache.directory.clear();
            if (!CacheHash(account) || days < 0 || days > 3650)
                return;
            if (directory.empty())
                directory = DefaultCacheRoot();
            if (!directory.is_absolute() || GetDriveTypeW(directory.root_path().c_str()) != DRIVE_FIXED)
                return;
            directory /= L"RocketChatAttachments";
            std::error_code ec;
            fs::create_directories(directory, ec);
            if (ec || !fs::is_directory(directory, ec) ||
                (GetFileAttributesW(directory.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
                return;
            directory /= account;
            fs::create_directory(directory, ec);
            if (ec || !fs::is_directory(directory, ec) ||
                (GetFileAttributesW(directory.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
                return;
            mCache.directory = directory;
            mCacheAccount = account;
            mCache.days = days;
            mCache.protection = protection;
            if (cleanup && days)
                mCache.Cleanup(m_stop);
        },
        true);
}

void MediaQueue::ConvertCache(std::string account, std::function<void(AttachmentCache::Conversion)> done)
{
    if (!Add(
            [=, this] {
                AttachmentCache::Conversion result;
                try
                {
                    if (account == mCacheAccount && !mCache.directory.empty())
                        result = mCache.Convert(m_stop);
                }
                catch (...)
                {
                    result.complete = false;
                }
                done(result);
            },
            true))
        done({});
}

HttpResponse MediaQueue::Fetch(
    const Session& session,
    const Message& message,
    const std::string& roomName,
    const DownloadProgressCallback& progress)
{
    const auto allowed = message.UploadPath(session.serverUrl);
    if (allowed.empty())
    {
        HttpResponse r;
        r.result = HttpResult::InvalidUrl;
        return r;
    }
    AttachmentCache::Entry entry;
    if (session.loggedIn && !mCache.directory.empty() && !session.userId.empty() && !session.authToken.empty() &&
        CacheKey(session.serverUrl + "\n" + session.userId) == mCacheAccount)
    {
        entry = {CacheKey(mCacheAccount + "\n" + allowed), message.roomId, roomName, message.attachment};
        if (entry.fileName.empty() || entry.fileName == "附件" || entry.fileName == "引用图片")
        {
            // UploadPath 已校验百分号转义，并去掉查询参数和片段。
            entry.fileName = allowed.substr(allowed.rfind('/') + 1);
            if (!entry.fileName.empty())
                UrlUnescapeA(entry.fileName.data(), nullptr, nullptr, URL_UNESCAPE_INPLACE);
            entry.fileName.resize(strlen(entry.fileName.c_str()));
        }
        HttpResponse hit;
        if (!entry.key.empty())
            hit.body = mCache.Read(entry);
        if (!hit.body.empty())
        {
            hit.statusCode = 200;
            return hit;
        }
    }
    auto request = MakeRequest(session, allowed, true);
    request.downloadProgress = progress;
    auto response = Transfer(request);
    if (!entry.key.empty() && response.result == HttpResult::Ok && response.statusCode == 200 &&
        !response.body.empty() && response.body.size() <= MaxFile)
        mCache.Write(entry, response.body);
    return response;
}

void MediaQueue::Preview(
    Session session,
    Message message,
    std::string roomName,
    PreviewDone done,
    DownloadProgressCallback progress)
{
    auto data = std::make_shared<PreviewData>();
    if (Add([=, this] {
            try
            {
                auto response = Fetch(session, message, roomName, progress);
                if (response.result != HttpResult::Ok || response.statusCode != 200 || response.body.empty())
                    data->error = "附件读取失败，请检查访问权限和文件大小";
                else if (message.MediaType() == Message::Media::Image)
                {
                    if (!ImageCodec::Decode(response.body, *data))
                        data->error = "图片尺寸过大、文件损坏或缺少对应的图像解码器";
                }
                else if (message.MediaType() == Message::Media::Video)
                {
                    data->mime = message.mime.empty() ? response.contentType : message.mime;
                    data->bytes = std::move(response.body);
                }
                else if (
                    response.body.size() <= 1024 * 1024 && response.body.find('\0') == std::string::npos &&
                    MultiByteToWideChar(
                        CP_UTF8, MB_ERR_INVALID_CHARS, response.body.data(), static_cast<int>(response.body.size()),
                        nullptr, 0) > 0)
                    data->bytes = std::move(response.body);
                else
                    data->error = "仅支持预览 1 MiB 以内的 UTF-8 文本，可另存为后查看。";
            }
            catch (...)
            {
                data->error = "附件预览失败";
            }
            done(data);
        }))
        return;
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
                if (!size || size > ImageCodec::MAX_AVATAR_BYTES ||
                    (data->mime != "image/jpeg" && data->mime != "image/png"))
                    data->error = "请选择不超过 4 MiB 的 PNG 或 JPEG 图片";
                else
                {
                    data->bytes.resize(static_cast<size_t>(size));
                    std::ifstream in(file, std::ios::binary);
                    if (in.read(data->bytes.data(), static_cast<std::streamsize>(size)))
                        ImageCodec::Decode(data->bytes, *data, ImageCodec::Target::Avatar, data->mime);
                    if (data->pixels.empty())
                        data->error = "无法解码头像，请选择其他图片";
                }
            }
            catch (...)
            {
                data->error = "无法读取头像";
            }
            done(data);
        }))
        return;
    data->error = "文件队列已满";
    done(data);
}

void MediaQueue::SetAvatar(Session session, PreviewPtr image, Completion done)
{
    if (!image || image->pixels.empty() || image->bytes.empty())
        return done(Error("未选择头像"));
    if (!Add([=, this] {
            try
            {
                auto req = MakeRequest(session, "/api/v1/users.setAvatar");
                const auto tail = BeginMultipart(
                    req, "image", image->mime == "image/png" ? "avatar.png" : "avatar.jpg", image->mime,
                    image->bytes.size());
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
            catch (...)
            {
                done(Error("头像上传失败"));
            }
        }))
        done(Error("文件队列已满"));
}

namespace
{
// N 版 Windows 未安装媒体包时仍可显示图片、下载附件。
struct VideoRuntime
{
    HMODULE platform = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE reader = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    decltype(&MFShutdown) shutdown = nullptr;

    ~VideoRuntime()
    {
        if (shutdown)
            shutdown();
        if (reader)
            FreeLibrary(reader);
        if (platform)
            FreeLibrary(platform);
    }
};

void Poster(const std::string& bytes, MediaQueue::PreviewData& out)
{
    if (bytes.size() < 16 ||
        (bytes.compare(4, 4, "ftyp") && bytes.compare(4, 4, "moov") && bytes.compare(4, 4, "mdat") &&
         bytes.compare(0, 4, "\x1a\x45\xdf\xa3") && (bytes.compare(0, 4, "RIFF") || bytes.compare(8, 4, "AVI ")) &&
         bytes.compare(0, 8, "\x30\x26\xb2\x75\x8e\x66\xcf\x11")))
        return;
    VideoRuntime mf;
    if (!mf.platform || !mf.reader)
        return;
    auto start = reinterpret_cast<decltype(&MFStartup)>(GetProcAddress(mf.platform, "MFStartup"));
    auto stop = reinterpret_cast<decltype(&MFShutdown)>(GetProcAddress(mf.platform, "MFShutdown"));
    auto wrap = reinterpret_cast<decltype(&MFCreateMFByteStreamOnStream)>(
        GetProcAddress(mf.platform, "MFCreateMFByteStreamOnStream"));
    auto attrs = reinterpret_cast<decltype(&MFCreateAttributes)>(GetProcAddress(mf.platform, "MFCreateAttributes"));
    auto type = reinterpret_cast<decltype(&MFCreateMediaType)>(GetProcAddress(mf.platform, "MFCreateMediaType"));
    auto create = reinterpret_cast<decltype(&MFCreateSourceReaderFromByteStream)>(
        GetProcAddress(mf.reader, "MFCreateSourceReaderFromByteStream"));
    if (!start || !stop || !wrap || !attrs || !type || !create || FAILED(start(MF_VERSION, MFSTARTUP_FULL)))
        return;
    mf.shutdown = stop;
    ComPtr<IStream> data;
    data.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), static_cast<UINT>(bytes.size())));
    ComPtr<IMFByteStream> stream;
    ComPtr<IMFAttributes> settings;
    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFMediaType> rgb, actual;
    constexpr DWORD video = MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    if (!data || FAILED(wrap(data.Get(), &stream)) || FAILED(attrs(&settings, 1)) ||
        FAILED(settings->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE)) ||
        FAILED(create(stream.Get(), settings.Get(), &reader)) ||
        FAILED(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE)) ||
        FAILED(reader->SetStreamSelection(video, TRUE)) || FAILED(type(&rgb)) ||
        FAILED(rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)) ||
        FAILED(reader->SetCurrentMediaType(video, nullptr, rgb.Get())))
        return;
    UINT w{}, h{};
    auto readFormat = [&] {
        GUID subtype{};
        return SUCCEEDED(reader->GetCurrentMediaType(video, &actual)) &&
               SUCCEEDED(actual->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_RGB32 &&
               SUCCEEDED(MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w && h && w <= 8192 &&
               h <= 8192 && w * h <= 16777216;
    };
    if (!readFormat())
        return;
    ComPtr<IMFSample> sample;
    for (int i = 0; i < 12 && !sample; ++i)
    {
        DWORD flags{};
        if (FAILED(reader->ReadSample(video, 0, nullptr, &flags, nullptr, &sample)) ||
            (flags & MF_SOURCE_READERF_ERROR))
            return;
        // H.264 首帧可能同时返回有效样本和格式变更，重新核验解码输出后使用同一帧。
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !readFormat())
            return;
        if (!sample && (flags & MF_SOURCE_READERF_ENDOFSTREAM))
            return;
    }
    ComPtr<IMFMediaBuffer> buffer;
    if (!sample || FAILED(sample->ConvertToContiguousBuffer(&buffer)))
        return;
    UINT32 strideBits = w * 4;
    actual->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideBits);
    BYTE* ptr = nullptr;
    DWORD length{};
    if (FAILED(buffer->Lock(&ptr, nullptr, &length)))
        return;

    struct Unlock
    {
        IMFMediaBuffer* buffer;

        ~Unlock() { buffer->Unlock(); }
    } unlock{buffer.Get()};

    // 解码器可能在右侧或底部补齐宏块，例如 640 × 360 的画面存成 640 × 368。
    const auto stride = static_cast<LONG>(strideBits);
    MFVideoArea display{};
    if (SUCCEEDED(actual->GetBlob(
            MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<BYTE*>(&display), sizeof(display), nullptr)) &&
        !display.OffsetX.value && !display.OffsetX.fract && !display.OffsetY.value && !display.OffsetY.fract &&
        display.Area.cx > 0 && display.Area.cy > 0 && UINT(display.Area.cx) <= w && UINT(display.Area.cy) <= h)
    {
        if (stride < 0)
        {
            const auto padding = -static_cast<long long>(stride) * (h - display.Area.cy);
            if (padding >= length)
                return;
            ptr += padding;
            length -= static_cast<DWORD>(padding);
        }
        w = display.Area.cx;
        h = display.Area.cy;
    }
    ImageCodec::VideoThumbnail(ptr, length, w, h, stride, out);
}
}

void MediaQueue::UploadImage(Session s, std::string room, PreviewPtr image, Completion done, std::string text)
{
    if (!Add([=, this] {
            try
            {
                if (!image || !ImageCodec::EncodeClipboardPng(*image, image->bytes))
                    return done(Error("剪贴板图片无法转换为 PNG"));
                auto req = MakeRequest(s, "/api/v1/rooms.upload/" + RocketChatClientApi::Escape(room));
                auto tail = BeginMultipart(req, "file", "clipboard.png", "image/png", image->bytes.size(), text);
                req.body += image->bytes;
                req.body += tail;
                done(RocketChatClientApi::DecodeAction(Transfer(req)));
            }
            catch (...)
            {
                done(Error("图片上传失败"));
            }
        }))
        done(Error("文件队列已满"));
}

void MediaQueue::Thumbnail(Session s, Message message, std::string roomName, PreviewDone done)
{
    auto data = std::make_shared<PreviewData>();
    if (!Add([=, this] {
            try
            {
                auto response = Fetch(s, message, roomName);
                if (response.result == HttpResult::Ok && response.statusCode == 200)
                {
                    if (message.MediaType() == Message::Media::Video)
                        Poster(response.body, *data);
                    else
                        ImageCodec::Decode(response.body, *data, ImageCodec::Target::Thumbnail);
                }
            }
            catch (...)
            {
            }
            done(data);
        }))
        done(data);
}

void MediaQueue::Background(Path file, PreviewDone done)
{
    auto data = std::make_shared<PreviewData>();
    if (!Add([=] {
            try
            {
                auto size = fs::file_size(file);
                if (size && size <= MaxFile)
                {
                    std::string bytes(static_cast<size_t>(size), '\0');
                    std::ifstream in(file, std::ios::binary);
                    if (in.read(bytes.data(), static_cast<std::streamsize>(size)))
                        ImageCodec::Decode(bytes, *data);
                }
            }
            catch (...)
            {
            }
            done(data);
        }))
        done(data);
}
