#include "DdpClient.h"
#include "DdpSubscriptions.h"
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

void Require(bool ok)
{
    if (!ok)
        throw std::runtime_error("DDP transport");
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
            Require(WinHttpSetOption(handle, WINHTTP_OPTION_CONTEXT_VALUE, &ctx, sizeof(ctx)) != FALSE);
        // WinHttpWebSocketCompleteUpgrade already received this context.
        untilClosed = owner;
        Require(
            WinHttpSetStatusCallback(
                handle, Complete, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) !=
            WINHTTP_INVALID_STATUS_CALLBACK);
    }

    bool Wait(bool reading, const std::atomic<bool>& stop, bool oneTick = false)
    {
        auto deadline = Clock::now() + 12s;
        std::unique_lock<std::mutex> lock(mutex);
        bool& flag = reading ? read : written;
        while (!flag && !failed && !stop)
        {
            cv.wait_for(lock, 100ms);
            if (oneTick)
                break;
            Require(Clock::now() < deadline);
        }
        Require(!failed && !stop);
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
    if (session.authToken == m_session.authToken && m_room == room)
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
        catch (...)
        { /* 无论断网、握手拒绝还是无效帧，均退避并继续 REST 同步。 */
        }
        if (m_stop)
            break;
        m_sink(Event{Event::Offline});
        if (ready)
            delay = 1;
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
    auto url = Wide(session.serverUrl + "/websocket");
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = DWORD(-1);
    Require(WinHttpCrackUrl(url.c_str(), 0, 0, &parts) != FALSE);
    std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    Handle http(
        WinHttpOpen(
            L"RocketChatClient/2.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
            WINHTTP_FLAG_ASYNC),
        WinHttpCloseHandle);
    Require(http != nullptr);
    WinHttpSetTimeouts(http.get(), 8000, 8000, 10000, 75000);
    Handle connection(WinHttpConnect(http.get(), host.c_str(), parts.nPort, 0), WinHttpCloseHandle);
    Require(connection != nullptr);
    Handle req(
        WinHttpOpenRequest(
            connection.get(), L"GET", path.c_str(), nullptr, nullptr, WINHTTP_DEFAULT_ACCEPT_TYPES,
            parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0),
        WinHttpCloseHandle);
    Require(req != nullptr);
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    Require(WinHttpSetOption(req.get(), WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy)) != FALSE);
    Require(WinHttpSetOption(req.get(), WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) != FALSE);
    auto handshake = std::make_shared<Io>();
    handshake->Attach(req.get(), handshake);
    Require(
        WinHttpSendRequest(req.get(), nullptr, 0, nullptr, 0, 0, reinterpret_cast<DWORD_PTR>(handshake.get())) !=
        FALSE);
    handshake->Wait(false, m_stop);
    Require(WinHttpReceiveResponse(req.get(), nullptr) != FALSE);
    handshake->Wait(true, m_stop);
    DWORD status = 0, size = sizeof(status);
    Require(
        WinHttpQueryHeaders(
            req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr) &&
        status == 101);
    auto io = std::make_shared<Io>();
    Handle ws(WinHttpWebSocketCompleteUpgrade(req.get(), reinterpret_cast<DWORD_PTR>(io.get())), WinHttpCloseHandle);
    Require(ws != nullptr);
    io->Attach(ws.get(), io, true);
    req.reset();

    auto send = [&](const Json& packet) {
        io->output = packet.dump();
        DWORD rc = WinHttpWebSocketSend(
            ws.get(), WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, io->output.data(),
            static_cast<DWORD>(io->output.size()));
        Require(rc == NO_ERROR || rc == ERROR_IO_PENDING);
        io->Wait(false, m_stop);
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
            if (m_session.authToken != session.authToken)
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
            m_sink(std::move(event));
        }
        const auto now = Clock::now();
        Require(now - last < 65s && (ready || (authenticated && room.empty()) || now - switching < 20s));
        if (now - ping > 24s)
        {
            send({{"msg", "ping"}, {"id", "keepalive"}});
            ping = now;
        }
        if (!pending)
        {
            DWORD rc = WinHttpWebSocketReceive(ws.get(), io->input, sizeof(io->input), nullptr, nullptr);
            Require(rc == NO_ERROR || rc == ERROR_IO_PENDING);
            pending = true;
        }
        if (!io->Wait(true, m_stop, true))
            continue;
        pending = false;
        auto type = io->status.eBufferType;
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
            Require(!packet.contains("error") && packet.contains("result"));
            authenticated = true;
            subscribe("rooms", "stream-notify-user", session.userId + "/rooms-changed");
            subscribe("subs", "stream-notify-user", session.userId + "/subscriptions-changed");
            subscribe("alerts", "stream-notify-user", session.userId + "/notification");
            m_sink(Event{Event::Refresh});
        }
        else if (authenticated && op == "ready" && packet.contains("subs") && packet["subs"].is_array())
        {
            for (const auto& sid : packet["subs"])
                if (sid.is_string())
                    subscriptions.Ready(sid.get_ref<const std::string&>());
        }
        else if (op == "failed" || op == "error" || (op == "nosub" && subscriptions.IsCurrent(id)))
            return;
        else if (authenticated && (op == "changed" || op == "added"))
            Dispatch(packet, room, m_sink);
    }
}
