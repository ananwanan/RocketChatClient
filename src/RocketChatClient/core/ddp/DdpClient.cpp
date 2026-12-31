#include "DdpClient.h"
#include "DdpSubscriptions.h"
#include "core/util/CLogger.h"
#include <algorithm>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <utility>
#pragma comment(lib, "winhttp.lib")

namespace
{
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Failure : std::exception
{
    const char* stage;
    DWORD code;

    Failure(const char* value, DWORD error) : stage(value), code(error) {}
};

void Require(bool ok, const char* stage = "protocol", DWORD code = ERROR_INVALID_DATA)
{
    if (!ok)
        throw Failure(stage, code);
}

void RequireWin(bool ok, const char* stage)
{
    if (!ok)
        throw Failure(stage, GetLastError());
}

using Handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

std::wstring Wide(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), -1, nullptr, 0);
    Require(n > 1);
    std::wstring result(n, 0);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), -1, result.data(), n);
    result.pop_back();
    return result;
}

// Context and buffers can outlive both the worker and the window. WinHTTP releases
// the last reference on HANDLE_CLOSING, after the outstanding operations finish.
struct Io
{
    std::shared_ptr<Io> untilClosed;
    std::mutex mutex;
    std::condition_variable cv;
    bool written = false, read = false, failed = false;
    DWORD error = 0;
    char input[16384]{};
    std::string output;
    WINHTTP_WEB_SOCKET_STATUS status{};

    static void CALLBACK Complete(HINTERNET, DWORD_PTR context, DWORD code, void* data, DWORD length)
    {
        if (!context)
            return;
        auto* io = reinterpret_cast<Io*>(context);
        if (code == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING)
        {
            auto keep = std::move(io->untilClosed);
            return;
        }
        std::lock_guard<std::mutex> lock(io->mutex);
        switch (code)
        {
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
            io->failed = true;
            io->error =
                data && length >= sizeof(WINHTTP_ASYNC_RESULT)
                    ? static_cast<WINHTTP_ASYNC_RESULT*>(data)->dwError
                    : ERROR_INVALID_DATA;
            break;
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE:
            io->written = true;
            break;
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            io->read = true;
            break;
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            if (data && length >= sizeof(io->status))
            {
                io->status = *static_cast<WINHTTP_WEB_SOCKET_STATUS*>(data);
                io->read = true;
            }
            else
                io->failed = true;
            break;
        default:
            return;
        }
        io->cv.notify_all();
    }

    void Attach(HINTERNET handle, const std::shared_ptr<Io>& owner, bool upgraded = false)
    {
        DWORD_PTR ctx = reinterpret_cast<DWORD_PTR>(this);
        if (!upgraded)
            RequireWin(WinHttpSetOption(handle, WINHTTP_OPTION_CONTEXT_VALUE, &ctx, sizeof(ctx)) != FALSE, "context");
        // WinHttpWebSocketCompleteUpgrade already received this context.
        RequireWin(
            WinHttpSetStatusCallback(
                handle, Complete, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) !=
                WINHTTP_INVALID_STATUS_CALLBACK,
            "callback");
        untilClosed = owner;
    }

    bool Wait(bool reading, const std::atomic<bool>& stop, int timeoutMs, bool oneTick = false)
    {
        auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        std::unique_lock<std::mutex> lock(mutex);
        bool& flag = reading ? read : written;
        while (!flag && !failed && !stop)
        {
            cv.wait_for(lock, 100ms);
            if (oneTick)
                break;
            Require(Clock::now() < deadline || flag, reading ? "read-timeout" : "write-timeout", ERROR_WINHTTP_TIMEOUT);
        }
        Require(!stop, "stopped", ERROR_CANCELLED);
        Require(!failed, reading ? "read" : "write", error);
        return std::exchange(flag, false);
    }
};

std::string Field(const Json& obj, const char* key)
{
    auto i = obj.find(key);
    return i != obj.end() && i->is_string() ? i->get<std::string>() : "";
}

void Dispatch(const Json& packet, const std::string& room, const DdpClient::Sink& sink)
{
    using Event = DdpClient::Event;
    if (!packet.contains("fields"))
        return;
    const auto& f = packet["fields"];
    if (!f.contains("args") || !f["args"].is_array() || f["args"].empty())
        return;
    const auto name = Field(f, "eventName"), collection = Field(packet, "collection");
    const auto& arg = f["args"].front();
    Event e;
    if (collection == "stream-room-messages")
    {
        e.message = Message::FromJson(arg);
        e.room = e.message.roomId;
        e.id = e.message.messageId;
        if (e.id.empty() || e.room != room || room.empty())
            return;
        e.kind = e.message.removed ? Event::Deleted : Event::Incoming;
    }
    else if (collection == "stream-notify-room" && name == room + "/deleteMessage")
    {
        e.kind = Event::Deleted;
        e.id = arg.is_string() ? arg.get<std::string>() : Field(arg, "_id");
        e.room = room;
    }
    else if (collection == "stream-notify-user")
    {
        if (name.find("/notification") != std::string::npos)
        {
            e.kind = Event::Notification;
            e.title = Field(arg, "title");
            e.body = Field(arg, "text");
            if (arg.contains("payload"))
            {
                e.message = Message::FromNotification(arg["payload"], e.body);
                e.room = e.message.roomId;
                e.id = e.message.messageId;
                e.sender = e.message.sender.userId;
            }
        }
        else
            e.kind = Event::Refresh;
    }
    else
        return;
    sink(std::move(e));
}
}

DdpClient::~DdpClient()
{
    Stop();
}

DdpClient::DdpClient(Options options) : m_options(options)
{
    const Options defaults;
    if (m_options.ioTimeoutMs <= 0)
        m_options.ioTimeoutMs = defaults.ioTimeoutMs;
    if (m_options.handshakeTimeoutMs <= 0)
        m_options.handshakeTimeoutMs = defaults.handshakeTimeoutMs;
    if (m_options.idleTimeoutMs <= 0)
        m_options.idleTimeoutMs = defaults.idleTimeoutMs;
    if (m_options.pingIntervalMs <= 0)
        m_options.pingIntervalMs = defaults.pingIntervalMs;
}

void DdpClient::Emit(Event event) const
{
    try
    {
        if (m_sink)
            m_sink(std::move(event));
    }
    catch (...)
    {
        CLogger::Instance().Error("DDP stage=callback exception");
    }
}

void DdpClient::Start(const Session& session, Sink sink)
{
    Stop();
    m_session = session;
    m_sink = std::move(sink);
    m_stop = false;
    m_thread = std::thread(&DdpClient::Run, this);
}

void DdpClient::Stop()
{
    m_stop = true;
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
    m_session = {};
    m_room.clear();
    m_sink = {};
}

void DdpClient::Select(const Session& session, const std::string& room)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (session.authToken == m_session.authToken && session.serverUrl == m_session.serverUrl &&
        session.userId == m_session.userId && session.loggedIn == m_session.loggedIn && m_room == room)
        return;
    m_session = session;
    m_room = room;
    ++m_version;
    m_wake.notify_all();
}

void DdpClient::Run()
{
    int delay = 1;
    while (!m_stop)
    {
        Session session;
        unsigned version;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            version = m_version.load();
            session = m_session;
        }
        bool ready = false;
        try
        {
            if (session.loggedIn)
                Connect(session, ready);
        }
        catch (const Failure& error)
        {
            if (!m_stop)
                CLogger::Instance().Error(
                    "DDP stage=" + std::string(error.stage) + " code=" + std::to_string(error.code));
        }
        catch (...)
        {
            if (!m_stop)
                CLogger::Instance().Error("DDP stage=worker exception");
        }
        if (m_stop)
            break;
        Emit(Event{Event::Offline});
        if (ready)
            delay = 1;
        CLogger::Instance().Warn("DDP reconnect delay_ms=" + std::to_string(delay * 1000));
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_wake.wait_for(lock, std::chrono::seconds(delay), [&] {
                return m_stop.load() || version != m_version.load();
            }))
            delay = 1;
        else
            delay = (std::min)(60, delay * 2);
    }
}

void DdpClient::Connect(const Session& session, bool& ready)
{
    using namespace std::chrono_literals;
    CLogger::Instance().Debug(std::string("DDP connect proxy=") + (m_options.useSystemProxy ? "system" : "direct"));
    auto url = Wide(session.serverUrl + "/websocket");
    Require(
        session.serverUrl.find_first_of("\r\n\0", 0, 3) == std::string::npos &&
            session.serverUrl.find_first_of("\\?#") == std::string::npos,
        "url");
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = DWORD(-1);
    parts.dwUserNameLength = parts.dwPasswordLength = DWORD(-1);
    RequireWin(WinHttpCrackUrl(url.c_str(), 0, 0, &parts) != FALSE, "url");
    Require(
        (parts.nScheme == INTERNET_SCHEME_HTTP || parts.nScheme == INTERNET_SCHEME_HTTPS) && parts.dwHostNameLength &&
            !parts.dwUserNameLength && !parts.dwPasswordLength,
        "url");
    std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    Handle http(
        WinHttpOpen(
            L"RocketChatClient/2.0", NetworkPolicy::WinHttpAccessType(m_options.useSystemProxy), WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC),
        WinHttpCloseHandle);
    RequireWin(http != nullptr, "open");
    RequireWin(
        WinHttpSetTimeouts(
            http.get(), m_options.ioTimeoutMs, m_options.ioTimeoutMs, m_options.ioTimeoutMs, m_options.idleTimeoutMs) !=
            FALSE,
        "timeouts");
    Handle connection(WinHttpConnect(http.get(), host.c_str(), parts.nPort, 0), WinHttpCloseHandle);
    RequireWin(connection != nullptr, "connect");
    Handle req(
        WinHttpOpenRequest(
            connection.get(), L"GET", path.c_str(), nullptr, nullptr, WINHTTP_DEFAULT_ACCEPT_TYPES,
            parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0),
        WinHttpCloseHandle);
    RequireWin(req != nullptr, "request");
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    RequireWin(
        WinHttpSetOption(req.get(), WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy)) != FALSE,
        "redirect-policy");
    RequireWin(
        WinHttpSetOption(req.get(), WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) != FALSE, "upgrade-option");
    auto handshake = std::make_shared<Io>();
    handshake->Attach(req.get(), handshake);
    RequireWin(
        WinHttpSendRequest(req.get(), nullptr, 0, nullptr, 0, 0, reinterpret_cast<DWORD_PTR>(handshake.get())) != FALSE,
        "handshake-send");
    handshake->Wait(false, m_stop, m_options.ioTimeoutMs);
    RequireWin(WinHttpReceiveResponse(req.get(), nullptr) != FALSE, "handshake-receive");
    handshake->Wait(true, m_stop, m_options.ioTimeoutMs);
    DWORD status = 0, size = sizeof(status);
    RequireWin(
        WinHttpQueryHeaders(
            req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr) !=
            FALSE,
        "handshake-status");
    Require(status == 101, "handshake-http-status", status);
    auto io = std::make_shared<Io>();
    Handle ws(WinHttpWebSocketCompleteUpgrade(req.get(), reinterpret_cast<DWORD_PTR>(io.get())), WinHttpCloseHandle);
    RequireWin(ws != nullptr, "upgrade");
    io->Attach(ws.get(), io, true);
    req.reset();

    auto send = [&](const Json& packet) {
        io->output = packet.dump();
        DWORD rc = WinHttpWebSocketSend(
            ws.get(), WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, io->output.data(),
            static_cast<DWORD>(io->output.size()));
        Require(rc == NO_ERROR || rc == ERROR_IO_PENDING, "send", rc);
        io->Wait(false, m_stop, m_options.ioTimeoutMs);
    };
    auto subscribe = [&](const std::string& id, const char* stream, const std::string& topic) {
        send({{"msg", "sub"}, {"id", id}, {"name", stream}, {"params", Json::array({topic, false})}});
    };
    send({{"msg", "connect"}, {"version", "1"}, {"support", Json::array({"1"})}});
    std::string room, deleteSub, buffer;
    DdpSubscriptions subscriptions;
    bool authenticated = false, pending = false;
    auto last = Clock::now(), ping = last, switching = last;
    unsigned number = 0, selectedVersion = 0;
    while (!m_stop)
    {
        std::string wanted;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_session.authToken != session.authToken || m_session.serverUrl != session.serverUrl ||
                m_session.userId != session.userId || !m_session.loggedIn)
                return;
            wanted = m_room;
            // 快速 A → B → A 时，工作线程可能只看到 A，界面仍需收到当前选择的在线状态。
            if (selectedVersion != m_version.load())
            {
                selectedVersion = m_version.load();
                ready = false;
            }
        }
        if (authenticated && room != wanted)
        {
            if (!room.empty())
            {
                send({{"msg", "unsub"}, {"id", subscriptions.Messages()}});
                send({{"msg", "unsub"}, {"id", deleteSub}});
                subscriptions.Select({});
                deleteSub.clear();
            }
            room = wanted;
            ready = false;
            switching = Clock::now();
            if (!room.empty())
            {
                subscriptions.Select("messages" + std::to_string(++number));
                deleteSub = "delete" + std::to_string(number);
                subscribe(subscriptions.Messages(), "stream-room-messages", room);
                subscribe(deleteSub, "stream-notify-room", room + "/deleteMessage");
            }
        }
        if (!ready && subscriptions.Online())
        {
            ready = true;
            Event event{Event::Online};
            event.room = room;
            CLogger::Instance().Info("DDP online subscriptions-restored");
            Emit(std::move(event));
        }
        const auto now = Clock::now();
        Require(now - last < std::chrono::milliseconds(m_options.idleTimeoutMs), "idle-timeout", ERROR_WINHTTP_TIMEOUT);
        Require(
            ready || now - switching < std::chrono::milliseconds(m_options.handshakeTimeoutMs), "subscription-timeout",
            ERROR_WINHTTP_TIMEOUT);
        if (now - ping > std::chrono::milliseconds(m_options.pingIntervalMs))
        {
            send({{"msg", "ping"}, {"id", "keepalive"}});
            ping = now;
        }
        if (!pending)
        {
            DWORD rc = WinHttpWebSocketReceive(ws.get(), io->input, sizeof(io->input), nullptr, nullptr);
            Require(rc == NO_ERROR || rc == ERROR_IO_PENDING, "receive", rc);
            pending = true;
        }
        if (!io->Wait(true, m_stop, m_options.ioTimeoutMs, true))
            continue;
        pending = false;
        auto type = io->status.eBufferType;
        Require(type != WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE, "peer-close", ERROR_WINHTTP_CONNECTION_ERROR);
        Require(
            type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
            type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE);
        Require(io->status.dwBytesTransferred <= sizeof(io->input));
        buffer.append(io->input, io->status.dwBytesTransferred);
        Require(buffer.size() <= 4 * 1024 * 1024);
        last = Clock::now();
        if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
            continue;
        auto packet = Json::parse(buffer, nullptr, false);
        buffer.clear();
        Require(packet.is_object());
        const auto op = Field(packet, "msg"), id = Field(packet, "id");
        if (op == "ping")
        {
            Json pong = {{"msg", "pong"}};
            if (packet.contains("id"))
                pong["id"] = packet["id"];
            send(pong);
        }
        else if (op == "connected")
            send(
                {{"msg", "method"},
                 {"method", "login"},
                 {"id", "auth"},
                 {"params", Json::array({Json{{"resume", session.authToken}}})}});
        else if (op == "result" && id == "auth")
        {
            Require(!packet.contains("error") && packet.contains("result"), "authentication");
            authenticated = true;
            subscribe("rooms", "stream-notify-user", session.userId + "/rooms-changed");
            subscribe("subs", "stream-notify-user", session.userId + "/subscriptions-changed");
            subscribe("alerts", "stream-notify-user", session.userId + "/notification");
            Emit(Event{Event::Refresh});
        }
        else if (authenticated && op == "ready" && packet.contains("subs") && packet["subs"].is_array())
        {
            for (const auto& sid : packet["subs"])
                if (sid.is_string())
                    subscriptions.Ready(sid.get_ref<const std::string&>());
        }
        else if (
            op == "failed" || op == "error" ||
            (op == "nosub" &&
             (subscriptions.IsCurrent(id) || id == deleteSub || id == "alerts" || id == "rooms" || id == "subs")))
            throw Failure("subscription-rejected", ERROR_INVALID_DATA);
        else if (authenticated && (op == "changed" || op == "added"))
            Dispatch(packet, room, [this](Event event) { Emit(std::move(event)); });
    }
}
