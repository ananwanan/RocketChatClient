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

    MediaQueue();
    ~MediaQueue();
    void Stop();
    void Avatar(Session session, std::string uid, std::string username, std::function<void(Pixels)> done);
    void Upload(Session session, std::string room, Path file, Completion done);
    void Download(Session session, std::string path, Path target, Completion done);
private:
    void Run();
    bool Add(std::function<void()> job);
    HttpResponse Transfer(HttpRequest& request);
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<std::function<void()>> m_jobs;
    std::atomic<bool> m_stop{false};
    CHttpClient m_client;
    std::thread m_thread;
};
