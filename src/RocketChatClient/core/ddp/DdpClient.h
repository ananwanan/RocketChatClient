#pragma once
#include "core/api/RocketChatClientApi.h"
#include <atomic>
#include <condition_variable>

/// 单条 DDP 连接。异步 WinHTTP 回调只传输字节，协议状态归工作线程所有。
class DdpClient
{
public:
    /// 启动前固定的连接策略。超时分别约束单次 I/O、协议握手和空闲连接。
    struct Options
    {
        bool useSystemProxy = NetworkPolicy::USE_SYSTEM_PROXY;
        int ioTimeoutMs = 12000;
        int handshakeTimeoutMs = 20000;
        int idleTimeoutMs = 65000;
        int pingIntervalMs = 24000;
    };

    DdpClient() = default;
    /// 创建使用指定代理和超时的连接；非正超时恢复默认值。
    explicit DdpClient(Options options);

    struct Event
    {
        enum Kind
        {
            Online,
            Offline,
            Refresh,
            Incoming,
            Deleted,
            Notification
        } kind = Refresh;

        std::string room, id, title, body, sender;
        Message message;
    };

    using Sink = std::function<void(Event)>;
    using Session = RocketChatClientApi::SessionInfo;
    ~DdpClient();
    void Start(const Session& session, Sink sink);
    void Select(const Session& session, const std::string& room);
    void Stop();

private:
    void Run();
    void Connect(const Session& session, bool& ready);
    void Emit(Event event) const;
    Options m_options;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::atomic<bool> m_stop{true};
    std::atomic<unsigned> m_version{0};
    Session m_session;
    std::string m_room;
    Sink m_sink;
    std::thread m_thread;
};
