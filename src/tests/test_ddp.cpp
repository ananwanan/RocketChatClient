#include "test_assert.h"
#include "core/ddp/DdpClient.h"
#include "core/util/CLogger.h"
#include <winsock2.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <algorithm>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")

namespace
{
using Json = nlohmann::json;
using namespace std::chrono_literals;

enum class Fault
{
    None,
    Drop,
    Silent,
    MissingReady,
    HttpStatus,
    Auth,
    Subscription,
    Malformed,
    HandshakeStall
};

// 仅绑定 loopback 的 RFC6455 / DDP 模拟端。SHA-1 仅用于标准 WebSocket 握手。
class MockDdpServer
{
public:
    explicit MockDdpServer(Fault fault) : m_fault(fault) {}

    ~MockDdpServer()
    {
        m_stop = true;
        if (m_listener != INVALID_SOCKET)
            closesocket(m_listener);
        if (m_thread.joinable())
            m_thread.join();
        WSACleanup();
    }

    bool Start()
    {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data))
            return false;
        m_listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(m_listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(m_listener, 8))
            return false;
        int size = sizeof(address);
        if (getsockname(m_listener, reinterpret_cast<sockaddr*>(&address), &size))
            return false;
        m_port = ntohs(address.sin_port);
        m_thread = std::thread([this] { Run(); });
        return true;
    }

    std::string Url() const { return "http://127.0.0.1:" + std::to_string(m_port); }

    std::atomic<int> connections{0}, logins{0}, roomSubscriptions{0}, userSubscriptions{0};
    std::atomic<bool> trigger{false};
    std::atomic<bool> validResume{true};

private:
    void WaitForClose(SOCKET client)
    {
        char ignored;
        while (Read(client, &ignored, 1))
        {
        }
    }

    bool Read(SOCKET client, char* data, size_t size)
    {
        while (size && !m_stop)
        {
            int got = recv(client, data, static_cast<int>(size), 0);
            if (got == SOCKET_ERROR && WSAGetLastError() == WSAETIMEDOUT)
                continue;
            if (got <= 0)
                return false;
            data += got;
            size -= got;
        }
        return size == 0;
    }

    bool Send(SOCKET client, const std::string& bytes)
    {
        size_t offset = 0;
        while (offset < bytes.size() && !m_stop)
        {
            int sent = send(client, bytes.data() + offset, static_cast<int>(bytes.size() - offset), 0);
            if (sent <= 0)
                return false;
            offset += sent;
        }
        return offset == bytes.size();
    }

    bool Packet(SOCKET client, const Json& packet)
    {
        const auto body = packet.dump();
        std::string frame(1, static_cast<char>(0x81));
        if (body.size() < 126)
            frame += static_cast<char>(body.size());
        else
        {
            frame += static_cast<char>(126);
            frame += static_cast<char>(body.size() >> 8);
            frame += static_cast<char>(body.size());
        }
        return Send(client, frame + body);
    }

    bool Handshake(SOCKET client, bool reject)
    {
        std::string headers;
        char value;
        while (headers.size() < 16384 && Read(client, &value, 1))
        {
            headers += value;
            if (headers.find("\r\n\r\n") != std::string::npos)
                break;
        }
        if (reject)
        {
            Send(client, "HTTP/1.1 503 Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return false;
        }
        const std::string name = "Sec-WebSocket-Key: ";
        const auto pos = headers.find(name);
        if (pos == std::string::npos)
            return false;
        auto key = headers.substr(pos + name.size(), headers.find("\r\n", pos) - pos - name.size());
        key += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        unsigned char digest[20]{};
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA1_ALGORITHM, nullptr, 0) < 0)
            return false;
        const auto result = BCryptHash(
            algorithm, nullptr, 0, reinterpret_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), digest,
            sizeof(digest));
        BCryptCloseAlgorithmProvider(algorithm, 0);
        if (result < 0)
            return false;
        char accept[64]{};
        DWORD count = sizeof(accept);
        if (!CryptBinaryToStringA(digest, sizeof(digest), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, accept, &count))
            return false;
        return Send(
            client,
            std::string(
                "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ") +
                accept + "\r\n\r\n");
    }

    void Serve(SOCKET client, bool first)
    {
        if (first && m_fault == Fault::HandshakeStall)
        {
            while (!m_stop)
                std::this_thread::sleep_for(20ms);
            return;
        }
        if (!Handshake(client, first && m_fault == Fault::HttpStatus))
            return;
        for (;;)
        {
            unsigned char head[2], mask[4];
            if (!Read(client, reinterpret_cast<char*>(head), 2))
                return;
            size_t length = head[1] & 127;
            if (length == 126)
            {
                unsigned char extended[2];
                if (!Read(client, reinterpret_cast<char*>(extended), 2))
                    return;
                length = (extended[0] << 8) | extended[1];
            }
            if (!(head[1] & 128) || length > 16384 || length == 127)
                return;
            if (!Read(client, reinterpret_cast<char*>(mask), 4))
                return;
            std::string body(length, '\0');
            if (!Read(client, body.data(), length))
                return;
            for (size_t i = 0; i < length; ++i)
                body[i] ^= mask[i % 4];
            if ((head[0] & 15) != 1)
                return;
            const auto packet = Json::parse(body, nullptr, false);
            if (!packet.is_object())
                return;
            const auto op = packet.value("msg", "");
            if (op == "connect")
                Packet(client, {{"msg", "connected"}, {"session", "mock"}});
            else if (op == "method")
            {
                ++logins;
                if (packet["params"][0].value("resume", "") != "DDP_TOKEN_DO_NOT_LOG")
                    validResume = false;
                if (first && m_fault == Fault::Auth)
                {
                    Packet(
                        client, {{"msg", "result"}, {"id", "auth"}, {"error", {{"reason", "DDP_TOKEN_DO_NOT_LOG"}}}});
                    WaitForClose(client);
                    return;
                }
                Packet(client, {{"msg", "result"}, {"id", "auth"}, {"result", {{"id", "user"}}}});
            }
            else if (op == "sub")
            {
                const auto id = packet.value("id", "");
                const bool room = packet.value("name", "") == "stream-room-messages";
                if (room)
                    ++roomSubscriptions;
                else if (packet.value("name", "") == "stream-notify-user")
                    ++userSubscriptions;
                if (first && m_fault == Fault::Subscription && id == "alerts")
                {
                    Packet(client, {{"msg", "nosub"}, {"id", id}});
                    WaitForClose(client);
                    return;
                }
                if (first && m_fault == Fault::MissingReady)
                    continue;
                if (first && m_fault == Fault::Malformed && id == "alerts")
                {
                    Send(client, std::string("\x81\x01", 2) + "{");
                    WaitForClose(client);
                    return;
                }
                Packet(client, {{"msg", "ready"}, {"subs", Json::array({id})}});
                if (room)
                {
                    Packet(
                        client,
                        {{"msg", "changed"},
                         {"collection", "stream-room-messages"},
                         {"fields",
                          {{"eventName", "room"},
                           {"args",
                            Json::array({Json{
                                {"_id", first ? "before" : "after"}, {"rid", "room"}, {"msg", "recovered"}}})}}}});
                    if (first && (m_fault == Fault::Drop || m_fault == Fault::Silent))
                    {
                        while (!trigger && !m_stop)
                            std::this_thread::sleep_for(10ms);
                        if (m_fault == Fault::Drop)
                            return;
                        // 保留 TCP 连接但不再响应，直到客户端心跳超时并关闭。
                        char ignored;
                        while (Read(client, &ignored, 1))
                        {
                        }
                        return;
                    }
                }
            }
            else if (op == "ping")
                Packet(client, {{"msg", "pong"}, {"id", "keepalive"}});
        }
    }

    void Run()
    {
        while (!m_stop)
        {
            const SOCKET client = accept(m_listener, nullptr, nullptr);
            if (client == INVALID_SOCKET)
                return;
            DWORD timeout = 100;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
            timeout = 1000;
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
            const bool first = ++connections == 1;
            try
            {
                Serve(client, first);
            }
            catch (...)
            {
            }
            closesocket(client);
        }
    }

    Fault m_fault;
    SOCKET m_listener = INVALID_SOCKET;
    int m_port = 0;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

struct Events
{
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<DdpClient::Event> values;

    void Add(DdpClient::Event event)
    {
        std::lock_guard lock(mutex);
        values.push_back(std::move(event));
        wake.notify_all();
    }

    bool Wait(DdpClient::Event::Kind kind, int count, const std::string& id = "")
    {
        std::unique_lock lock(mutex);
        return wake.wait_for(lock, 8s, [&] {
            return std::count_if(values.begin(), values.end(), [&](const auto& event) {
                       return event.kind == kind && (id.empty() || event.id == id);
                   }) >= count;
        });
    }
};

void TestRecovery(Fault fault)
{
    MockDdpServer server(fault);
    TEST_ASSERT(server.Start());
    DdpClient::Options options;
    options.useSystemProxy = false;
    options.ioTimeoutMs = 800;
    options.handshakeTimeoutMs = 600;
    options.idleTimeoutMs = 800;
    options.pingIntervalMs = 200;
    DdpClient client(options);
    DdpClient::Session session;
    session.serverUrl = server.Url();
    session.loggedIn = true;
    session.userId = "user";
    session.authToken = "DDP_TOKEN_DO_NOT_LOG";
    Events events;
    client.Start(session, [&](auto event) {
        const bool offline = event.kind == DdpClient::Event::Offline;
        events.Add(std::move(event));
        if (offline)
            throw std::runtime_error("callback secret must not be logged");
    });
    const bool room = fault != Fault::MissingReady;
    if (room)
        client.Select(session, "room");
    if (fault == Fault::Drop || fault == Fault::Silent)
    {
        TEST_ASSERT(events.Wait(DdpClient::Event::Online, 1));
        TEST_ASSERT(events.Wait(DdpClient::Event::Incoming, 1, "before"));
        server.trigger = true;
    }
    TEST_ASSERT(events.Wait(DdpClient::Event::Offline, 1));
    if (room)
        TEST_ASSERT(events.Wait(DdpClient::Event::Incoming, 1, "after"));
    TEST_ASSERT(events.Wait(DdpClient::Event::Online, fault == Fault::Drop || fault == Fault::Silent ? 2 : 1));
    client.Stop();
    TEST_ASSERT(server.connections >= 2);
    TEST_ASSERT(server.logins >= (fault == Fault::HttpStatus ? 1 : 2));
    TEST_ASSERT(server.validResume);
    TEST_ASSERT(server.userSubscriptions >= 3);
    if (fault == Fault::Drop || fault == Fault::Silent)
        TEST_ASSERT(server.roomSubscriptions >= 2);
    const auto count = events.values.size();
    std::this_thread::sleep_for(150ms);
    TEST_ASSERT_EQ(events.values.size(), count);
}

void TestStopHandshake()
{
    MockDdpServer server(Fault::HandshakeStall);
    TEST_ASSERT(server.Start());
    DdpClient::Options options;
    options.useSystemProxy = false;
    DdpClient client(options);
    DdpClient::Session session;
    session.loggedIn = true;
    session.serverUrl = server.Url();
    client.Start(session, [](auto) {});
    const auto deadline = GetTickCount64() + 2000;
    while (!server.connections && GetTickCount64() < deadline)
        std::this_thread::sleep_for(10ms);
    TEST_ASSERT(server.connections > 0);
    const auto start = GetTickCount64();
    client.Stop();
    TEST_ASSERT(GetTickCount64() - start < 700);
}

void TestStopBackoffAndServerSwitch()
{
    DdpClient::Options options;
    options.useSystemProxy = false;
    DdpClient::Session session;
    session.loggedIn = true;
    session.userId = "user";
    session.authToken = "DDP_TOKEN_DO_NOT_LOG";
    {
        MockDdpServer server(Fault::Auth);
        TEST_ASSERT(server.Start());
        session.serverUrl = server.Url();
        Events events;
        DdpClient client(options);
        client.Start(session, [&](auto event) { events.Add(std::move(event)); });
        TEST_ASSERT(events.Wait(DdpClient::Event::Offline, 1));
        const auto start = GetTickCount64();
        client.Stop();
        TEST_ASSERT(GetTickCount64() - start < 700);
        TEST_ASSERT_EQ(server.connections.load(), 1);
    }
    MockDdpServer first(Fault::None), second(Fault::None);
    TEST_ASSERT(first.Start());
    TEST_ASSERT(second.Start());
    Events events;
    DdpClient client(options);
    session.serverUrl = first.Url();
    client.Start(session, [&](auto event) { events.Add(std::move(event)); });
    client.Select(session, "room");
    TEST_ASSERT(events.Wait(DdpClient::Event::Incoming, 1, "before"));
    // 相同用户、令牌及房间，仅服务器变化也必须重新连接。
    session.serverUrl = second.Url();
    client.Select(session, "room");
    TEST_ASSERT(events.Wait(DdpClient::Event::Incoming, 2, "before"));
    TEST_ASSERT(events.Wait(DdpClient::Event::Online, 2));
    client.Stop();
    TEST_ASSERT_EQ(first.connections.load(), 1);
    TEST_ASSERT_EQ(second.connections.load(), 1);
    TEST_ASSERT_EQ(second.logins.load(), 1);
}
}

int RunDdpTests()
{
    const int before = testutil::FailureCount();
    namespace fs = std::filesystem;
    auto& logger = CLogger::Instance();
    const auto level = logger.GetLevel();
    const auto folder = fs::temp_directory_path() / ("RocketDdpLogs-" + std::to_string(GetTickCount64()));
    TEST_ASSERT(logger.Initialize(folder.u8string()));
    logger.SetLevel(LogLevel::Debug);
    for (auto fault :
         {Fault::Drop, Fault::Silent, Fault::MissingReady, Fault::HttpStatus, Fault::Auth, Fault::Subscription,
          Fault::Malformed})
        TestRecovery(fault);
    TestStopHandshake();
    TestStopBackoffAndServerSwitch();
    logger.Shutdown();
    std::string logs;
    for (const auto& entry : fs::directory_iterator(folder))
    {
        std::ifstream file(entry.path(), std::ios::binary);
        logs.append(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    for (const auto* stage :
         {"stage=idle-timeout", "stage=subscription-timeout", "stage=authentication", "stage=subscription-rejected",
          "stage=handshake-http-status code=503", "stage=callback", "subscriptions-restored"})
        testutil::Report(logs.find(stage) != std::string::npos, __FILE__, __LINE__, stage);
    TEST_ASSERT(logs.find("DDP_TOKEN_DO_NOT_LOG") == std::string::npos);
    TEST_ASSERT(logs.find("callback secret") == std::string::npos);
    logger.Initialize((fs::temp_directory_path() / "RocketChatClientTestLogs").u8string());
    logger.SetLevel(level);
    return testutil::FailureCount() - before;
}
