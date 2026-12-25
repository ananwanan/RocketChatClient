#pragma once
#include "core/api/RocketChatClientApi.h"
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
    static constexpr int Side = 34;

    struct PreviewData
    {
        Pixels pixels;        ///< WIC 输出的 32 位 BGR 图像，按行从上到下
        unsigned width = 0, height = 0;
        std::string bytes;    ///< 视频或准备上传的头像原文，仅保留在内存中
        std::string mime, error;
    };
    using PreviewPtr = std::shared_ptr<PreviewData>;
    using PreviewDone = std::function<void(PreviewPtr)>;

    MediaQueue();
    ~MediaQueue();
    void Stop();
    void Avatar(Session session, std::string uid, std::string username, std::function<void(Pixels)> done);
    void Upload(Session session, std::string room, Path file, Completion done);
    /// 上传剪贴板快照。重试复用原始像素或 PNG，避免落盘。
    void UploadImage(Session session, std::string room, PreviewPtr image, Completion done);
    /// 按可视区域请求缩略图。视频只提取一个静音画面。
    void Thumbnail(Session session, Message message, PreviewDone done);
    /// 解码本机聊天背景。
    void Background(Path path, PreviewDone done);
    void Download(Session session, std::string path, Path target, Completion done);
    /// 异步读取本机头像并解码供确认，保存时上传同一份字节。
    void LoadAvatar(Path file, PreviewDone done);
    /// 上传已预览的头像并更新当前账号的头像缓存。
    void SetAvatar(Session session, PreviewPtr image, Completion done);
    /// 仅从同站上传目录读取，视频不落临时文件。
    void Preview(Session session, Message message, PreviewDone done);
private:
    void Run();
    bool Add(std::function<void()> job);
    HttpResponse Transfer(HttpRequest& request);
    HttpResponse Fetch(const Session& session, const std::string& path);
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<std::function<void()>> m_jobs;
    std::atomic<bool> m_stop{false};
    CHttpClient m_client;
    std::thread m_thread;
};
