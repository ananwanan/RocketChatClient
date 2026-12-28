#pragma once
#include "core/api/RocketChatClientApi.h"
#include "core/util/ImageCodec.h"
#include "core/storage/AttachmentCache.h"
#include <condition_variable>
#include <filesystem>
#include <atomic>

/// 独立的文件工作队列，避免读取文件、图像解码和大上传挡住普通消息。
class MediaQueue
{
public:
    using Session = RocketChatClientApi::SessionInfo;
    using Action = RocketChatClientApi::Action;
    using Completion = RocketChatClientApi::ActionCallback;
    using Pixels = std::vector<unsigned char>;
    using Path = std::filesystem::path;
    static constexpr int Side = ImageCodec::AVATAR_SIDE;

    struct PreviewData : ImageCodec::Bitmap
    {
        std::string bytes;  ///< 视频、待上传的头像或剪贴板 PNG，供当前操作使用
        std::string mime, error;
    };

    using PreviewPtr = std::shared_ptr<PreviewData>;
    using PreviewDone = std::function<void(PreviewPtr)>;

    MediaQueue();
    ~MediaQueue();
    void Stop();
    /// 默认的附件缓存根目录，跟随当前配置目录。
    static Path DefaultCacheRoot();
    /// 在文件队列中获取当前账号已配置的附件目录，失败时返回空路径。
    void CacheFolder(std::string account, std::function<void(Path)> done);
    /// 在工作线程更新当前账号的预览缓存目录，可选清理过期条目。
    void ConfigureCache(
        std::string account,
        Path directory,
        int days,
        AttachmentCache::Protection protection = AttachmentCache::Protection::Plain,
        bool cleanup = true);
    /// 在已切换配置的队列中转换当前账号的存量附件。
    void ConvertCache(std::string account, std::function<void(AttachmentCache::Conversion)> done);
    void Avatar(Session session, std::string uid, std::string username, std::function<void(Pixels)> done);
    /// 一次请求上传文件和可选正文，避免正文与附件分成两条消息。
    void Upload(Session session, std::string room, Path file, Completion done, std::string text = {});
    /// 上传剪贴板快照和可选正文。重试复用原始像素或 PNG，避免落盘。
    void UploadImage(Session session, std::string room, PreviewPtr image, Completion done, std::string text = {});
    /// 按可视区域请求缩略图。视频只提取一个静音画面。
    void Thumbnail(Session session, Message message, std::string roomName, PreviewDone done);
    /// 解码本机聊天背景。
    void Background(Path path, PreviewDone done);
    /// 下载并原子替换目标文件。可选进度回调仅表示网络读取量，写入结果由 done 返回。
    void Download(
        Session session,
        Message message,
        std::string roomName,
        Path target,
        Completion done,
        DownloadProgressCallback progress = {});
    /// 异步读取本机头像并解码供确认，保存时上传同一份字节。
    void LoadAvatar(Path file, PreviewDone done);
    /// 上传已预览的头像并更新当前账号的头像缓存。
    void SetAvatar(Session session, PreviewPtr image, Completion done);
    /// 仅从同站上传目录读取并可选报告下载进度，按账号设置缓存原件。
    void Preview(
        Session session,
        Message message,
        std::string roomName,
        PreviewDone done,
        DownloadProgressCallback progress = {});

private:
    void Run();
    bool Add(std::function<void()> job, bool configuration = false);
    HttpResponse Transfer(HttpRequest& request);
    HttpResponse Fetch(
        const Session& session,
        const Message& message,
        const std::string& roomName,
        const DownloadProgressCallback& progress = {});
    AttachmentCache mCache;
    std::string mCacheAccount;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<std::function<void()>> m_jobs;
    std::atomic<bool> m_stop{false};
    CHttpClient m_client;
    std::thread m_thread;
};
