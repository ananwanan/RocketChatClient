// CHttpClient 单元测试（里程碑 A4 验收）。
//
// 开发环境无外网（docs/01-开发步骤.md 1.2-6 内网约束），验收标准"对任意公网
// JSON 接口异步取数"以**本地 mock HTTP 服务器**替代（验收标准允许"mock 或本地"）：
// 内置一个基于 Winsock 的轻量 HTTP/1.1 服务器（127.0.0.1 临时端口，零第三方依赖），
// 提供以下端点：
//   GET  /hello             → 200 {"message":"hello","seq":N}（N 为累计命中数）
//   POST /echo              → 200，响应体 = 请求体（原样回显）
//   GET  /headers           → 200，响应体 = 收到的请求头 JSON（验证自定义头送达）
//   GET  /status/<code>     → <code> {"error":"simulated <code>"}
//   GET  /slow?ms=<n>       → 延迟 n 毫秒后 200（超时/取消测试）
//   GET  /large?bytes=&chunk=&delay= → 200，分块延迟发送大响应体（流式读取测试）
//   GET  /chunked           → 200，不提供 Content-Length 的分块响应
//   POST /api/v1/rooms.upload/room → 校验 PNG 附件并回显 multipart 中的 msg
//   GET  /file-upload/id/test.mp4 → 视频预览和保存使用的二进制样本
//   GET  /file-upload/id/poster.mp4 → 可选的本地 H.264 视频首帧样本
//   GET  /flaky             → 前 N 次直接断开连接，之后 200 {"ok":true}（重试验证）
//   GET  /drop              → 永远直接断开连接（重试耗尽验证）
//
// 验证点：异步回调（工作线程触发、调用线程不阻塞）、GET/POST、自定义头、
// 4xx/5xx 状态码透传、超时、排队中取消、在途取消（句柄关闭中断）、CancelAll、
// FIFO 队列顺序、传输失败重试、非法 URL、大响应体分块读取、多实例独立、
// Shutdown 回调契约、入队拒绝与生命周期幂等。

#include "test_assert.h"
#include "core/net/CHttpClient.h"
#include "core/net/MediaQueue.h"

#include <winsock2.h>
#include "core/util/CacheKey.h"
#include "core/util/CConfig.h"
#include "core/util/CLogger.h"

#pragma comment(lib, "ws2_32.lib")

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{

const std::string VIDEO_BYTES("video\0data", 10);

// ---------------------------------------------------------------------------
// 本地 mock HTTP 服务器
// ---------------------------------------------------------------------------

/// \brief 套接字 RAII 守卫：确保任何退出路径都关闭连接（Route 关闭后置
///        INVALID_SOCKET，守卫不会重复关闭）。
struct SocketGuard
{
    SOCKET& socket;

    explicit SocketGuard(SOCKET& s) : socket(s) {}

    ~SocketGuard()
    {
        if (socket != INVALID_SOCKET)
        {
            ::closesocket(socket);
            socket = INVALID_SOCKET;
        }
    }
};

class MockHttpServer
{
public:
    MockHttpServer() = default;

    ~MockHttpServer() { Stop(); }

    MockHttpServer(const MockHttpServer&) = delete;
    MockHttpServer& operator=(const MockHttpServer&) = delete;

    /// \brief 在 127.0.0.1 随机端口启动监听（后台 accept 线程）。
    bool Start(std::string* errorMessage)
    {
        WSADATA wsaData = {};
        if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
        {
            if (errorMessage != nullptr)
                *errorMessage = "WSAStartup 失败";
            return false;
        }

        m_listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_listener == INVALID_SOCKET)
        {
            if (errorMessage != nullptr)
                *errorMessage = "创建监听套接字失败";
            ::WSACleanup();
            return false;
        }

        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);  // 127.0.0.1（宏常量，勿加 :: 前缀）
        addr.sin_port = 0;                                // 由系统分配临时端口
        if (::bind(m_listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(m_listener, 16) != 0)
        {
            if (errorMessage != nullptr)
                *errorMessage = "bind/listen 失败";
            ::closesocket(m_listener);
            m_listener = INVALID_SOCKET;
            ::WSACleanup();
            return false;
        }

        int addrLen = sizeof(addr);
        ::getsockname(m_listener, reinterpret_cast<sockaddr*>(&addr), &addrLen);
        m_port = ::ntohs(addr.sin_port);

        m_running.store(true);
        m_acceptThread = std::thread(&MockHttpServer::AcceptLoop, this);
        return true;
    }

    /// \brief 停止服务器：唤醒并 join 全部线程（含 /slow 睡眠线程——按 25ms 片
    ///        检查停止标志，Stop 后及时退出）。
    void Stop()
    {
        const bool wasRunning = m_running.exchange(false);
        if (m_listener != INVALID_SOCKET)
        {
            ::closesocket(m_listener);  // 使阻塞中的 accept 失败返回
            m_listener = INVALID_SOCKET;
        }
        if (m_acceptThread.joinable())
        {
            m_acceptThread.join();
        }
        std::vector<std::thread> clientThreads;
        {
            std::lock_guard<std::mutex> lock(m_threadsMutex);
            clientThreads.swap(m_clientThreads);
        }
        for (std::thread& t : clientThreads)
        {
            if (t.joinable())
                t.join();
        }
        if (wasRunning)
        {
            ::WSACleanup();
        }
    }

    int Port() const { return m_port; }

    std::string BaseUrl() const { return "http://127.0.0.1:" + std::to_string(m_port); }

    /// \brief 设置 /flaky 端点接下来多少次请求直接断开连接（模拟传输层故障）。
    void SetFlakyDrops(int count) { m_flakyDropsRemaining.store(count); }

    int RequestHits() const { return m_requestHits.load(); }  // 已路由请求总数（判断"请求已到达服务器"）

    int HelloHits() const { return m_helloHits.load(); }

    int FlakyHits() const { return m_flakyHits.load(); }

    int DropHits() const { return m_dropHits.load(); }

    std::string posterClip;  // 仅在 Start 之前写入。

private:
    void AcceptLoop()
    {
        while (m_running.load())
        {
            SOCKET socket = ::accept(m_listener, nullptr, nullptr);
            if (socket == INVALID_SOCKET)
            {
                if (!m_running.load())
                    break;
                const int err = ::WSAGetLastError();
                if (err == WSAEINTR || err == WSAECONNABORTED)
                    continue;
                break;
            }
            std::lock_guard<std::mutex> lock(m_threadsMutex);
            if (!m_running.load())
            {
                ::closesocket(socket);
                break;
            }
            m_clientThreads.emplace_back(&MockHttpServer::HandleClient, this, socket);
        }
    }

    /// \brief 处理一条连接：读请求（头部+体）→ 路由 → 响应 → 关闭。
    ///        每连接单请求（响应一律带 Connection: close，客户端每请求新建连接）。
    void HandleClient(SOCKET socket)
    {
        // 接收超时 300ms：Stop() 置位 m_running 后，阻塞在 recv 的线程可及时退出
        DWORD receiveTimeout = 300;
        ::setsockopt(
            socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receiveTimeout), sizeof(receiveTimeout));

        SocketGuard guard(socket);

        // 读取请求头（至 \r\n\r\n）
        std::string buffer;
        char chunk[4096];
        size_t headerEnd = std::string::npos;
        for (;;)
        {
            const int n = ::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0);
            if (n <= 0)
                return;  // 超时或对端关闭 → 放弃本连接
            buffer.append(chunk, static_cast<size_t>(n));
            headerEnd = buffer.find("\r\n\r\n");
            if (headerEnd != std::string::npos)
                break;
            if (buffer.size() > 64 * 1024)
                return;  // 头部异常大，放弃
        }

        // 解析请求行："METHOD TARGET HTTP/1.1"
        const std::string requestLine = buffer.substr(0, buffer.find("\r\n"));
        const size_t firstSpace = requestLine.find(' ');
        const size_t secondSpace =
            (firstSpace == std::string::npos) ? std::string::npos : requestLine.find(' ', firstSpace + 1);
        if (firstSpace == std::string::npos || secondSpace == std::string::npos)
            return;
        const std::string method = requestLine.substr(0, firstSpace);
        const std::string target = requestLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);
        if (method.empty() || target.empty())
            return;

        // 解析请求头（名称转小写便于查找）
        std::map<std::string, std::string> headers;
        size_t pos = requestLine.size() + 2;
        while (pos < headerEnd)
        {
            const size_t lineEnd = buffer.find("\r\n", pos);
            if (lineEnd == std::string::npos || lineEnd > headerEnd)
                break;
            const std::string line = buffer.substr(pos, lineEnd - pos);
            const size_t colon = line.find(':');
            if (colon != std::string::npos)
            {
                std::string name = line.substr(0, colon);
                std::string value = line.substr(colon + 1);
                Trim(name);
                Trim(value);
                for (char& c : name)
                    c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
                if (!name.empty())
                    headers[name] = value;
            }
            pos = lineEnd + 2;
        }

        // 读取请求体（Content-Length）
        size_t contentLength = 0;
        const auto lengthIt = headers.find("content-length");
        if (lengthIt != headers.end())
        {
            contentLength = static_cast<size_t>(::strtoul(lengthIt->second.c_str(), nullptr, 10));
        }
        std::string body = buffer.substr(std::min(headerEnd + 4, buffer.size()));
        while (body.size() < contentLength)
        {
            const int n = ::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0);
            if (n <= 0)
                return;
            body.append(chunk, static_cast<size_t>(n));
        }
        if (body.size() > contentLength)
            body.resize(contentLength);

        m_requestHits.fetch_add(1);
        Route(socket, method, target, headers, body);
    }

    /// \brief 路由分发；所有分支都负责关闭套接字（置 INVALID_SOCKET，守卫不重复关闭）。
    void Route(
        SOCKET& socket,
        const std::string& method,
        const std::string& target,
        const std::map<std::string, std::string>& headers,
        const std::string& body)
    {
        std::string path = target;
        std::string query;
        const size_t questionMark = target.find('?');
        if (questionMark != std::string::npos)
        {
            path = target.substr(0, questionMark);
            query = target.substr(questionMark + 1);
        }

        if (path == "/hello")
        {
            const int seq = m_helloHits.fetch_add(1) + 1;
            Respond(socket, 200, "application/json", "{\"message\":\"hello\",\"seq\":" + std::to_string(seq) + "}");
        }
        else if (path == "/echo")
        {
            Respond(socket, 200, "application/json", body);
        }
        else if (path == "/headers")
        {
            std::string json = "{";
            bool first = true;
            for (const auto& header : headers)
            {
                if (!first)
                    json += ",";
                first = false;
                json += "\"" + header.first + "\":\"" + JsonEscape(header.second) + "\"";
            }
            json += "}";
            Respond(socket, 200, "application/json", json);
        }
        else if (path.rfind("/status/", 0) == 0)
        {
            const int code = ::atoi(path.c_str() + 8);  // 跳过 "/status/"
            if (code >= 100 && code <= 599)
            {
                Respond(socket, code, "application/json", "{\"error\":\"simulated " + std::to_string(code) + "\"}");
            }
            else
            {
                Respond(socket, 400, "application/json", "{\"error\":\"bad status code\"}");
            }
        }
        else if (path == "/slow")
        {
            const int ms = GetIntParam(query, "ms", 1000);
            SleepSlices(ms);
            if (!m_running.load())
            {
                Close(socket);  // 服务器已停止：不再响应
                return;
            }
            Respond(socket, 200, "application/json", "{\"slow\":true}");
        }
        else if (path == "/large")
        {
            const size_t bytes = static_cast<size_t>(GetIntParam(query, "bytes", 1024 * 1024));
            const size_t chunkSize = static_cast<size_t>(GetIntParam(query, "chunk", 64 * 1024));
            const int delay = GetIntParam(query, "delay", 0);
            RespondLarge(socket, bytes, chunkSize, delay);
        }
        else if (path == "/chunked")
        {
            SendAll(
                socket,
                "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                "3\r\nabc\r\n4\r\ndefg\r\n0\r\n\r\n");
            Close(socket);
        }
        else if (method == "POST" && path == "/api/v1/rooms.upload/room")
        {
            const auto type = headers.find("content-type");
            const bool valid =
                type != headers.end() && type->second.find("multipart/form-data") == 0 &&
                body.find("name=\"file\"; filename=\"") != std::string::npos &&
                body.find("Content-Type: image/png\r\n\r\n\x89PNG\r\n\x1a\n") != std::string::npos;
            const std::string field = "Content-Disposition: form-data; name=\"msg\"\r\n\r\n";
            std::string caption;
            auto start = body.find(field);
            if (start != std::string::npos)
            {
                start += field.size();
                caption = body.substr(start, body.find("\r\n--", start) - start);
            }
            const nlohmann::json reply = {{"success", valid}, {"message", {{"msg", caption}}}};
            Respond(socket, valid ? 200 : 400, "application/json", reply.dump());
        }
        else if (method == "GET" && path == "/file-upload/id/test.mp4")
        {
            Respond(socket, 200, "video/mp4", VIDEO_BYTES);
        }
        else if (method == "GET" && path == "/file-upload/id/poster.mp4" && !posterClip.empty())
        {
            Respond(socket, 200, "video/mp4", posterClip);
        }
        else if (path == "/flaky")
        {
            m_flakyHits.fetch_add(1);
            const int previous = m_flakyDropsRemaining.fetch_sub(1);
            if (previous > 0)
            {
                Close(socket);  // 模拟传输层故障：不响应直接断开
                return;
            }
            if (previous < 0)
                m_flakyDropsRemaining.store(0);
            Respond(socket, 200, "application/json", "{\"ok\":true}");
        }
        else if (path == "/oversize")
        {
            const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 67108865\r\nConnection: close\r\n\r\n";
            ::send(socket, response.data(), static_cast<int>(response.size()), 0);
            Close(socket);
        }
        else if (path == "/drop")
        {
            m_dropHits.fetch_add(1);
            Close(socket);  // 永远断开，不响应
        }
        else
        {
            Respond(socket, 404, "application/json", "{\"error\":\"not found\"}");
        }
    }

    /// \brief 发送完整响应并关闭连接。
    void Respond(SOCKET& socket, int status, const std::string& contentType, const std::string& body)
    {
        const std::string head =
            "HTTP/1.1 " + std::to_string(status) + " " + ReasonPhrase(status) +
            "\r\n"
            "Content-Type: " +
            contentType +
            "\r\n"
            "Content-Length: " +
            std::to_string(body.size()) +
            "\r\n"
            "Connection: close\r\n\r\n";
        const bool ok = SendAll(socket, head) && SendAll(socket, body);
        Close(socket);
        (void)ok;
    }

    /// \brief 发送大响应体：头部 + 分块延迟发送。内容模式 'a' + (i % 26)，
    ///        供测试验证分块读取的完整性（字节数与内容都不容错）。
    void RespondLarge(SOCKET& socket, size_t bytes, size_t chunkSize, int delayMs)
    {
        if (chunkSize == 0)
            chunkSize = 1;
        const std::string head =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Content-Length: " +
            std::to_string(bytes) +
            "\r\n"
            "Connection: close\r\n\r\n";
        if (!SendAll(socket, head))
        {
            Close(socket);
            return;
        }

        std::string chunkData(chunkSize, '\0');
        size_t sent = 0;
        bool firstChunk = true;
        while (sent < bytes)
        {
            if (!firstChunk && delayMs > 0 && !SleepSlices(delayMs))
            {
                Close(socket);  // 停止信号：中断发送
                return;
            }
            firstChunk = false;
            const size_t thisChunk = std::min(chunkSize, bytes - sent);
            for (size_t i = 0; i < thisChunk; ++i)
            {
                chunkData[i] = static_cast<char>('a' + ((sent + i) % 26));
            }
            if (!SendAll(socket, chunkData.substr(0, thisChunk)))
            {
                Close(socket);
                return;
            }
            sent += thisChunk;
        }
        Close(socket);
    }

    static bool SendAll(SOCKET socket, const std::string& data)
    {
        size_t sent = 0;
        while (sent < data.size())
        {
            const int n = ::send(socket, data.data() + sent, static_cast<int>(data.size() - sent), 0);
            if (n <= 0)
                return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    /// \brief 按 25ms 片睡眠；服务器停止时提前返回 false（用于中断 /slow、/large）。
    bool SleepSlices(int ms)
    {
        for (int elapsed = 0; elapsed < ms; elapsed += 25)
        {
            if (!m_running.load())
                return false;
            ::Sleep(25);
        }
        return m_running.load();
    }

    static void Close(SOCKET& socket)
    {
        if (socket != INVALID_SOCKET)
        {
            ::closesocket(socket);
            socket = INVALID_SOCKET;
        }
    }

    static std::string ReasonPhrase(int status)
    {
        switch (status)
        {
        case 200:
            return "OK";
        case 201:
            return "Created";
        case 204:
            return "No Content";
        case 301:
            return "Moved Permanently";
        case 302:
            return "Found";
        case 400:
            return "Bad Request";
        case 401:
            return "Unauthorized";
        case 403:
            return "Forbidden";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 409:
            return "Conflict";
        case 429:
            return "Too Many Requests";
        case 500:
            return "Internal Server Error";
        case 502:
            return "Bad Gateway";
        case 503:
            return "Service Unavailable";
        default:
            return "Status";
        }
    }

    static void Trim(std::string& text)
    {
        const char* ws = " \t";
        const size_t begin = text.find_first_not_of(ws);
        if (begin == std::string::npos)
        {
            text.clear();
            return;
        }
        const size_t end = text.find_last_not_of(ws);
        text = text.substr(begin, end - begin + 1);
    }

    static std::string JsonEscape(const std::string& text)
    {
        std::string result;
        result.reserve(text.size());
        for (const char c : text)
        {
            switch (c)
            {
            case '"':
                result += "\\\"";
                break;
            case '\\':
                result += "\\\\";
                break;
            case '\r':
                result += "\\r";
                break;
            case '\n':
                result += "\\n";
                break;
            case '\t':
                result += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    char buf[8] = {0};
                    ::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    result += buf;
                }
                else
                {
                    result += c;
                }
            }
        }
        return result;
    }

    static int GetIntParam(const std::string& query, const std::string& name, int defaultValue)
    {
        size_t pos = 0;
        while (pos < query.size())
        {
            const size_t amp = query.find('&', pos);
            const std::string pair = query.substr(pos, (amp == std::string::npos ? query.size() : amp) - pos);
            const size_t eq = pair.find('=');
            if (eq != std::string::npos && pair.substr(0, eq) == name)
            {
                return ::atoi(pair.c_str() + eq + 1);
            }
            if (amp == std::string::npos)
                break;
            pos = amp + 1;
        }
        return defaultValue;
    }

    SOCKET m_listener = INVALID_SOCKET;
    int m_port = 0;
    std::thread m_acceptThread;
    std::vector<std::thread> m_clientThreads;
    std::mutex m_threadsMutex;
    std::atomic<bool> m_running{false};
    std::atomic<int> m_flakyDropsRemaining{0};
    std::atomic<int> m_requestHits{0};
    std::atomic<int> m_helloHits{0};
    std::atomic<int> m_flakyHits{0};
    std::atomic<int> m_dropHits{0};
};

// ---------------------------------------------------------------------------
// 测试辅助
// ---------------------------------------------------------------------------

/// \brief 配置并初始化测试客户端（禁用系统代理：直连 127.0.0.1，避免开发机代理干扰）。
void SetupTestClient(CHttpClient& client)
{
    client.SetUseSystemProxy(false);
    TEST_ASSERT(client.Initialize(nullptr));
}

/// \brief 单请求结果状态。以 shared_ptr 承载：即使等待超时后回调迟到，
///        回调持有的副本仍保证对象存活，不会写已销毁内存。
struct OutcomeState
{
    std::mutex mutex;
    bool fired = false;
    HttpResponse response;
    DWORD callbackThreadId = 0;
};

using OutcomePtr = std::shared_ptr<OutcomeState>;

/// \brief 发起单个请求并等待回调；返回结果状态（回调必须在 waitTimeoutMs 内触发）。
OutcomePtr DoRequest(CHttpClient& client, const HttpRequest& request, DWORD waitTimeoutMs = 15000)
{
    OutcomePtr state = std::make_shared<OutcomeState>();
    const HANDLE doneEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);

    const uint64_t id = client.Request(request, [state, doneEvent](const HttpResponse& response) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->response = response;
            state->callbackThreadId = ::GetCurrentThreadId();
            state->fired = true;
        }
        ::SetEvent(doneEvent);
    });
    TEST_ASSERT(id != 0);

    const DWORD waitResult = ::WaitForSingleObject(doneEvent, waitTimeoutMs);
    ::CloseHandle(doneEvent);
    TEST_ASSERT_EQ(waitResult, DWORD(WAIT_OBJECT_0));  // 超时未回调 = 失败（不允许挂死）
    return state;
}

/// \brief 多请求结果收集器：按**完成顺序**追加响应（位置即完成序）。
///        回调以 shared_ptr 自捕获（enable_shared_from_this），迟到回调也安全。
class MultiWaiter : public std::enable_shared_from_this<MultiWaiter>
{
public:
    explicit MultiWaiter(int count) : m_remaining(count) { m_allDone = ::CreateEventW(nullptr, TRUE, FALSE, nullptr); }

    ~MultiWaiter()
    {
        if (m_allDone != nullptr)
            ::CloseHandle(m_allDone);
    }

    MultiWaiter(const MultiWaiter&) = delete;
    MultiWaiter& operator=(const MultiWaiter&) = delete;

    /// \brief 生成一个"记录响应"回调（无需知道请求 ID，按完成顺序追加）。
    HttpCallback MakeCallback()
    {
        std::shared_ptr<MultiWaiter> self = shared_from_this();
        return [self](const HttpResponse& response) {
            self->Record(response);
        };
    }

    void Record(const HttpResponse& response)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_responses.push_back(response);
        if (--m_remaining == 0)
        {
            ::SetEvent(m_allDone);
        }
    }

    bool WaitAll(DWORD timeoutMs) { return ::WaitForSingleObject(m_allDone, timeoutMs) == WAIT_OBJECT_0; }

    /// \brief 完成顺序快照（位置 0 = 最先完成）。
    std::vector<HttpResponse> Responses()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_responses;
    }

private:
    std::mutex m_mutex;
    HANDLE m_allDone = nullptr;
    int m_remaining = 0;
    std::vector<HttpResponse> m_responses;
};

/// \brief 轮询等待 mock 服务器收到至少 expected 个请求（判断"请求已在途"）。
void WaitForServerHit(const MockHttpServer& server, int expected, DWORD timeoutMs = 5000)
{
    const ULONGLONG start = ::GetTickCount64();
    while (server.RequestHits() < expected && ::GetTickCount64() - start < timeoutMs)
    {
        ::Sleep(20);
    }
    TEST_ASSERT(server.RequestHits() >= expected);
}

/// \brief 在头部 JSON 中按不区分大小写查找头值。
bool FindHeader(const nlohmann::json& headersJson, const std::string& lowerName, std::string* value)
{
    for (const auto& element : headersJson.items())
    {
        std::string key = element.key();
        for (char& c : key)
            c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
        if (key == lowerName)
        {
            *value = element.value().get<std::string>();
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 测试用例
// ---------------------------------------------------------------------------

/// \brief 基本 GET：200 + JSON 体 + Content-Type；回调在工作线程触发（调用线程不阻塞）。
void TestGetHello()
{
    MockHttpServer server;
    std::string error;
    TEST_ASSERT(server.Start(&error));

    CHttpClient client;
    SetupTestClient(client);

    HttpRequest request;
    request.url = server.BaseUrl() + "/hello";
    const OutcomePtr outcome = DoRequest(client, request);

    TEST_ASSERT(outcome->fired);
    TEST_ASSERT(outcome->response.result == HttpResult::Ok);
    TEST_ASSERT_EQ(outcome->response.statusCode, 200);
    TEST_ASSERT(outcome->response.body.find("\"hello\"") != std::string::npos);
    TEST_ASSERT(outcome->response.body.find("\"seq\":1") != std::string::npos);
    TEST_ASSERT(outcome->response.contentType.find("application/json") != std::string::npos);
    TEST_ASSERT_EQ(outcome->response.transportErrorCode, 0);

    // 异步性：回调线程 ≠ 调用（模拟 UI）线程
    TEST_ASSERT(outcome->callbackThreadId != 0);
    TEST_ASSERT(outcome->callbackThreadId != ::GetCurrentThreadId());

    TEST_ASSERT_EQ(client.PendingCount(), size_t(0));
    client.Shutdown();
    server.Stop();
}

/// \brief POST：请求体原样回显（含 UTF-8 中文与 emoji），Content-Type 默认 application/json。
void TestPostEcho()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    const std::string body = R"({"roomId":"GENERAL","msg":"你好，世界 🚀"})";
    HttpRequest request;
    request.method = "POST";
    request.url = server.BaseUrl() + "/echo";
    request.body = body;
    const OutcomePtr outcome = DoRequest(client, request);

    TEST_ASSERT(outcome->fired);
    TEST_ASSERT(outcome->response.result == HttpResult::Ok);
    TEST_ASSERT_EQ(outcome->response.statusCode, 200);
    TEST_ASSERT_EQ(outcome->response.body, body);  // 字节级原样回显（UTF-8 透传）
    TEST_ASSERT(outcome->response.contentType.find("application/json") != std::string::npos);

    client.Shutdown();
    server.Stop();
}

/// \brief 自定义请求头（X-Auth-Token / X-User-Id，B1 认证头场景）送达服务器。
void TestCustomHeaders()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    HttpRequest request;
    request.url = server.BaseUrl() + "/headers";
    request.headers = {
        {"X-Auth-Token", "tok-abc-123"},
        {"X-User-Id", "user-42"},
    };
    const OutcomePtr outcome = DoRequest(client, request);

    TEST_ASSERT(outcome->fired);
    TEST_ASSERT(outcome->response.result == HttpResult::Ok);
    TEST_ASSERT_EQ(outcome->response.statusCode, 200);

    std::string token;
    std::string userId;
    bool parseOk = false;
    try
    {
        const nlohmann::json headersJson = nlohmann::json::parse(outcome->response.body);
        parseOk = FindHeader(headersJson, "x-auth-token", &token) && FindHeader(headersJson, "x-user-id", &userId);
    }
    catch (const nlohmann::json::exception&)
    {
        parseOk = false;
    }
    TEST_ASSERT(parseOk);
    if (parseOk)
    {
        TEST_ASSERT_EQ(token, std::string("tok-abc-123"));
        TEST_ASSERT_EQ(userId, std::string("user-42"));
    }

    client.Shutdown();
    server.Stop();
}

/// \brief 4xx/5xx 是有效 HTTP 响应：result=Ok + 状态码透传（401 重登由 B1 决策）。
void TestHttpErrorStatus()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    bool reported = false;
    CHttpClient client;
    SetupTestClient(client);

    for (const int code : {401, 404, 500})
    {
        HttpRequest request;
        request.url = server.BaseUrl() + "/status/" + std::to_string(code);
        request.downloadProgress = [&](DownloadProgress) {
            reported = true;
        };
        const OutcomePtr outcome = DoRequest(client, request);
        TEST_ASSERT(outcome->fired);
        TEST_ASSERT(outcome->response.result == HttpResult::Ok);
        TEST_ASSERT_EQ(outcome->response.statusCode, code);
        TEST_ASSERT_EQ(client.PendingCount(), size_t(0));
    }

    client.Shutdown();
    TEST_ASSERT(!reported);  // 错误响应体不能算作下载数据。
    server.Stop();
}

/// \brief 超时：服务器延迟 5s，请求超时 400ms → result=Timeout 且快速返回。
void TestTimeout()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    HttpRequest request;
    request.url = server.BaseUrl() + "/slow?ms=5000";
    request.timeoutMs = 400;
    const ULONGLONG start = ::GetTickCount64();
    const OutcomePtr outcome = DoRequest(client, request, 10000);
    const ULONGLONG elapsed = ::GetTickCount64() - start;

    TEST_ASSERT(outcome->fired);
    TEST_ASSERT(outcome->response.result == HttpResult::Timeout);
    TEST_ASSERT_EQ(outcome->response.statusCode, 0);
    TEST_ASSERT(outcome->response.transportErrorCode != 0);
    TEST_ASSERT(!outcome->response.transportErrorText.empty());
    TEST_ASSERT(elapsed < 4000);  // 不应等满服务器的 5s
    TEST_ASSERT_EQ(client.PendingCount(), size_t(0));

    client.Shutdown();
    server.Stop();
}

/// \brief 取消在途请求：Cancel 应立即中断阻塞中的 WinHTTP 调用（句柄关闭），
///        回调以 Cancelled 触发，且远快于服务器延迟。
void TestCancelInFlight()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    HttpRequest request;
    request.url = server.BaseUrl() + "/slow?ms=30000";

    const OutcomePtr state = std::make_shared<OutcomeState>();
    const HANDLE doneEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const uint64_t id = client.Request(request, [state, doneEvent](const HttpResponse& response) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->response = response;
            state->fired = true;
        }
        ::SetEvent(doneEvent);
    });
    TEST_ASSERT(id != 0);

    WaitForServerHit(server, 1);  // 确认请求已在途（服务器已收到）
    TEST_ASSERT(client.Cancel(id));

    const ULONGLONG start = ::GetTickCount64();
    const DWORD waitResult = ::WaitForSingleObject(doneEvent, 5000);
    const ULONGLONG elapsed = ::GetTickCount64() - start;
    ::CloseHandle(doneEvent);

    TEST_ASSERT_EQ(waitResult, DWORD(WAIT_OBJECT_0));
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        TEST_ASSERT(state->fired);
        TEST_ASSERT(state->response.result == HttpResult::Cancelled);
    }
    TEST_ASSERT(elapsed < 4000);  // 取消应立即中断，而非等满 30s
    TEST_ASSERT_EQ(client.PendingCount(), size_t(0));

    // 重复取消已完成的请求 → false
    TEST_ASSERT(!client.Cancel(id));

    client.Shutdown();
    server.Stop();
}

/// \brief 取消排队中的请求：活跃请求完成后，被取消者以 Cancelled 回调，其余正常。
///        完成顺序（位置）：活跃(0) → 被取消(1) → 正常(2)。
void TestCancelQueued()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    auto waiter = std::make_shared<MultiWaiter>(3);

    HttpRequest slowRequest;
    slowRequest.url = server.BaseUrl() + "/slow?ms=1200";
    HttpRequest helloRequest1;
    helloRequest1.url = server.BaseUrl() + "/hello";
    HttpRequest helloRequest2;
    helloRequest2.url = server.BaseUrl() + "/hello";

    const uint64_t idSlow = client.Request(slowRequest, waiter->MakeCallback());
    const uint64_t idCancelMe = client.Request(helloRequest1, waiter->MakeCallback());
    const uint64_t idOther = client.Request(helloRequest2, waiter->MakeCallback());
    TEST_ASSERT(idSlow != 0 && idCancelMe != 0 && idOther != 0);

    WaitForServerHit(server, 1);  // 第一个请求已在途
    TEST_ASSERT(client.Cancel(idCancelMe));

    TEST_ASSERT(waiter->WaitAll(15000));

    const std::vector<HttpResponse> responses = waiter->Responses();
    TEST_ASSERT_EQ(responses.size(), size_t(3));
    if (responses.size() == 3)
    {
        TEST_ASSERT(responses[0].result == HttpResult::Ok);  // 活跃请求正常完成
        TEST_ASSERT_EQ(responses[0].statusCode, 200);
        TEST_ASSERT(responses[1].result == HttpResult::Cancelled);  // 被取消者直接回调
        TEST_ASSERT(responses[2].result == HttpResult::Ok);         // 其余正常
        TEST_ASSERT_EQ(responses[2].statusCode, 200);
    }

    client.Shutdown();
    server.Stop();
}

/// \brief CancelAll：在途与排队请求全部以 Cancelled 回调。
void TestCancelAll()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    auto waiter = std::make_shared<MultiWaiter>(3);

    HttpRequest slowRequest;
    slowRequest.url = server.BaseUrl() + "/slow?ms=20000";
    HttpRequest helloRequest1;
    helloRequest1.url = server.BaseUrl() + "/hello";
    HttpRequest helloRequest2;
    helloRequest2.url = server.BaseUrl() + "/hello";

    client.Request(slowRequest, waiter->MakeCallback());
    client.Request(helloRequest1, waiter->MakeCallback());
    client.Request(helloRequest2, waiter->MakeCallback());

    WaitForServerHit(server, 1);
    client.CancelAll();

    TEST_ASSERT(waiter->WaitAll(5000));
    const std::vector<HttpResponse> responses = waiter->Responses();
    TEST_ASSERT_EQ(responses.size(), size_t(3));
    for (const HttpResponse& response : responses)
    {
        TEST_ASSERT(response.result == HttpResult::Cancelled);
    }
    TEST_ASSERT_EQ(client.PendingCount(), size_t(0));

    client.Shutdown();
    server.Stop();
}

/// \brief FIFO 队列顺序：5 个请求按入队顺序串行完成（完成顺序 == 服务器 seq 顺序）。
void TestQueueOrderFifo()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    const int count = 5;
    auto waiter = std::make_shared<MultiWaiter>(count);
    for (int i = 0; i < count; ++i)
    {
        HttpRequest request;
        request.url = server.BaseUrl() + "/hello";
        TEST_ASSERT(client.Request(request, waiter->MakeCallback()) != 0);
    }

    TEST_ASSERT(waiter->WaitAll(15000));

    const std::vector<HttpResponse> responses = waiter->Responses();
    TEST_ASSERT_EQ(responses.size(), size_t(count));
    if (responses.size() == static_cast<size_t>(count))
    {
        for (int i = 0; i < count; ++i)
        {
            TEST_ASSERT_EQ(responses[static_cast<size_t>(i)].statusCode, 200);
            // 串行队列：第 i 个完成的响应，其服务器 seq 必为 i+1
            const nlohmann::json body = nlohmann::json::parse(responses[static_cast<size_t>(i)].body, nullptr, false);
            TEST_ASSERT(body.is_object() && body.contains("seq"));
            if (body.is_object() && body.contains("seq"))
            {
                TEST_ASSERT_EQ(body["seq"].get<int>(), i + 1);
            }
        }
    }

    client.Shutdown();
    server.Stop();
}

/// \brief 传输失败自动重试：前 2 次连接被服务器断开，第 3 次成功（重试次数=2）。
void TestRetryRecovers()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));
    server.SetFlakyDrops(2);

    CHttpClient client;
    SetupTestClient(client);
    client.SetTransportRetryCount(2);

    HttpRequest request;
    request.url = server.BaseUrl() + "/flaky";
    const OutcomePtr outcome = DoRequest(client, request);

    TEST_ASSERT(outcome->fired);
    TEST_ASSERT(outcome->response.result == HttpResult::Ok);
    TEST_ASSERT_EQ(outcome->response.statusCode, 200);
    TEST_ASSERT(outcome->response.body.find("\"ok\":true") != std::string::npos);
    TEST_ASSERT(server.FlakyHits() >= 3);  // 初始 + 2 次重试

    client.Shutdown();
    server.Stop();
}

/// \brief 重试耗尽：/drop 永远断开 → Transport 失败，且尝试次数 = 1 + 重试次数。
void TestRetryExhausted()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);
    client.SetTransportRetryCount(1);

    HttpRequest request;
    request.url = server.BaseUrl() + "/drop";
    const OutcomePtr outcome = DoRequest(client, request);

    TEST_ASSERT(outcome->fired);
    TEST_ASSERT(outcome->response.result == HttpResult::Transport);
    TEST_ASSERT_EQ(outcome->response.statusCode, 0);
    TEST_ASSERT(outcome->response.transportErrorCode != 0);
    TEST_ASSERT(!outcome->response.transportErrorText.empty());
    TEST_ASSERT_EQ(server.DropHits(), 2);  // 初始 + 1 次重试

    client.Shutdown();
    server.Stop();
}

/// \brief 非法 URL：入队成功（返回 ID）但回调 InvalidUrl，不触网、不挂死。
void TestInvalidUrl()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    for (const char* badUrl :
         {"not-a-url", "ftp://example.com/x", "http://", "http://user:pass@localhost/", "https://localhost/\r\n"})
    {
        HttpRequest request;
        request.url = badUrl;
        const OutcomePtr outcome = DoRequest(client, request, 5000);
        TEST_ASSERT(outcome->fired);
        TEST_ASSERT(outcome->response.result == HttpResult::InvalidUrl);
        TEST_ASSERT_EQ(outcome->response.statusCode, 0);
        TEST_ASSERT(!outcome->response.transportErrorText.empty());
        TEST_ASSERT_EQ(client.PendingCount(), size_t(0));
    }
    TEST_ASSERT_EQ(server.RequestHits(), 0);  // 非法 URL 未触网

    client.Shutdown();
    server.Stop();
}

/// \brief 大响应体分块延迟读取：1MB / 32KB 块 / 每块延迟 15ms → 字节数与内容模式完整。
void TestLargeSlowBody()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    std::vector<DownloadProgress> progress;
    DWORD progressThread = 0;
    CHttpClient client;
    SetupTestClient(client);

    HttpRequest request;
    request.url = server.BaseUrl() + "/large?bytes=1048576&chunk=32768&delay=15";
    request.timeoutMs = 20000;
    request.downloadProgress = [&](DownloadProgress p) {
        progressThread = GetCurrentThreadId();
        progress.push_back(p);
    };
    const OutcomePtr outcome = DoRequest(client, request);
    client.Shutdown();

    TEST_ASSERT(outcome->fired);
    TEST_ASSERT(outcome->response.result == HttpResult::Ok);
    TEST_ASSERT_EQ(outcome->response.statusCode, 200);
    TEST_ASSERT_EQ(outcome->response.body.size(), size_t(1048576));

    TEST_ASSERT_EQ(progressThread, outcome->callbackThreadId);
    TEST_ASSERT(progressThread != GetCurrentThreadId());
    TEST_ASSERT(progress.size() >= 3);  // 包含至少一次读取中的进度。
    if (!progress.empty())
    {
        TEST_ASSERT_EQ(progress.front().received, uint64_t(0));
        TEST_ASSERT_EQ(progress.back().received, uint64_t(1048576));
        TEST_ASSERT(std::all_of(progress.begin(), progress.end(), [](DownloadProgress p) {
            return p.total == 1048576 && p.received <= p.total;
        }));
        TEST_ASSERT(std::adjacent_find(progress.begin(), progress.end(), [](DownloadProgress a, DownloadProgress b) {
                        return a.received >= b.received;
                    }) == progress.end());
    }

    // 内容模式完整性：body[i] == 'a' + (i % 26)
    bool patternOk = true;
    for (size_t i = 0; i < outcome->response.body.size(); ++i)
    {
        if (outcome->response.body[i] != static_cast<char>('a' + (i % 26)))
        {
            patternOk = false;
            break;
        }
    }
    TEST_ASSERT(patternOk);

    server.Stop();
}

/// 无总长度时仍报告实际字节数，进度回调允许取消请求，抛异常不应导致下载失败。
void TestDownloadProgress()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));
    std::vector<DownloadProgress> progress;
    int cancelCalls = 0, throwCalls = 0;
    CHttpClient client;
    SetupTestClient(client);

    HttpRequest request;
    request.url = server.BaseUrl() + "/chunked";
    request.downloadProgress = [&](DownloadProgress p) {
        progress.push_back(p);
    };
    const auto chunked = DoRequest(client, request);
    request.downloadProgress = [&](DownloadProgress) {
        ++cancelCalls;
        client.CancelAll();
    };
    const auto cancelled = DoRequest(client, request);
    request.downloadProgress = [&](DownloadProgress) {
        ++throwCalls;
        throw std::runtime_error("test");
    };
    const auto recovered = DoRequest(client, request);
    client.Shutdown();
    server.Stop();

    TEST_ASSERT(chunked->response.result == HttpResult::Ok);
    TEST_ASSERT_EQ(chunked->response.body, "abcdefg");
    TEST_ASSERT(progress.size() >= 2);
    if (!progress.empty())
    {
        TEST_ASSERT_EQ(progress.front().received, uint64_t(0));
        TEST_ASSERT_EQ(progress.back().received, uint64_t(7));
        TEST_ASSERT(std::all_of(progress.begin(), progress.end(), [](DownloadProgress p) { return p.total == 0; }));
    }
    TEST_ASSERT_EQ(cancelCalls, 1);
    TEST_ASSERT(cancelled->response.result == HttpResult::Cancelled);
    TEST_ASSERT_EQ(throwCalls, 1);
    TEST_ASSERT(recovered->response.result == HttpResult::Ok);
    TEST_ASSERT_EQ(recovered->response.body, "abcdefg");
}

template <class Result, class Start>
Result WaitForMedia(Start start)
{
    auto done = std::make_shared<std::promise<Result>>();
    auto result = done->get_future();
    start([done](const Result& value) { done->set_value(value); });
    const bool ready = result.wait_for(std::chrono::seconds(15)) == std::future_status::ready;
    TEST_ASSERT(ready);
    return ready ? result.get() : Result{};
}

/// 文件名来自服务器，不能允许覆盖同名文件、路径穿越或设备名。
void TestAttachmentNames()
{
    namespace fs = std::filesystem;
    const auto root =
        fs::temp_directory_path() /
        ("RocketChatNames-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    std::error_code ec;
    const bool created = fs::create_directory(root, ec);
    TEST_ASSERT(created);
    if (!created)
        return;
    AttachmentCache cache{root, 1};
    AttachmentCache::Entry a{CacheKey("a"), "room-1", "项目:甲", "计划.txt"};
    AttachmentCache::Entry b{CacheKey("b"), "room-1", "项目:甲", "计划.txt"};
    AttachmentCache::Entry c{CacheKey("c"), "room-2", "项目?甲", "计划.txt"};
    cache.Write(a, "first");
    cache.Write(b, "second");
    cache.Write(c, "third");
    const auto room = root / L"项目_甲";
    TEST_ASSERT(fs::is_regular_file(room / L"计划.txt"));
    TEST_ASSERT(fs::is_regular_file(room / L"计划 (2).txt"));
    TEST_ASSERT(cache.Read(a) == "first" && cache.Read(b) == "second" && cache.Read(c) == "third");
    TEST_ASSERT(std::distance(fs::directory_iterator(root), fs::directory_iterator{}) == 2);

    AttachmentCache::Entry device{CacheKey("d"), "room-3", "..", "CON.txt. "};
    cache.Write(device, "device");
    TEST_ASSERT(fs::is_regular_file(root / L"未命名会话" / L"_CON.txt") && cache.Read(device) == "device");
    AttachmentCache::Entry unsafe{CacheKey("e"), "room-3", "..", "../bad\\path:stream.txt"};
    cache.Write(unsafe, "safe");
    TEST_ASSERT(cache.Read(unsafe) == "safe");
    TEST_ASSERT(fs::is_regular_file(root / L"未命名会话" / L".._bad_path_stream.txt"));
    AttachmentCache::Entry shortcut{CacheKey("shortcut"), "room-1", "项目:甲", "链接.lnk"};
    cache.Write(shortcut, "shortcut");
    TEST_ASSERT(!fs::exists(room / L"链接.lnk") && fs::is_regular_file(room / L"链接.lnk.download"));
    TEST_ASSERT(cache.Read(shortcut) == "shortcut");
    const auto first = room / L"计划.txt";
    std::ofstream(first) << "user edit";
    fs::last_write_time(first, fs::file_time_type::clock::now() - std::chrono::hours(72), ec);
    cache.Cleanup(std::atomic<bool>{false});
    TEST_ASSERT(fs::exists(first) && cache.Read(a).empty());
    fs::remove_all(root, ec);
    TEST_ASSERT(!ec);
}

void TestAttachmentConversion()
{
    namespace fs = std::filesystem;
    using Mode = AttachmentCache::Protection;
    const auto root =
        fs::temp_directory_path() /
        ("RocketConvert-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    const bool created = fs::create_directory(root);
    TEST_ASSERT(created);
    if (!created)
        return;
    AttachmentCache cache{root, 0};
    const AttachmentCache::Entry a{CacheKey("a"), "room", "工作组", "示例.png"};
    const AttachmentCache::Entry b{CacheKey("b"), "room", "工作组", "示例.png"};
    const auto room = root / L"工作组";
    const auto original = room / L"示例.png";
    const auto full = root / (a.key + ".rcache");
    const auto content = room / L"示例.png.rcache";
    const std::string bytes("png\0binary", 10);
    cache.Write(a, bytes);
    cache.Write(b, "other");
    fs::last_write_time(original, fs::file_time_type::clock::now() - std::chrono::hours(36));
    const auto stamp = fs::last_write_time(original);
    cache.protection = Mode::Content;
    std::atomic<bool> stop{true};
    TEST_ASSERT(!cache.Convert(stop).complete && fs::exists(original));
    stop = false;
    for (auto mode : {Mode::Content, Mode::Full, Mode::Plain, Mode::Full, Mode::Content, Mode::Plain})
    {
        cache.protection = mode;
        const auto result = cache.Convert(stop);
        TEST_ASSERT(result.complete && result.converted == 2 && result.skipped == 0);
        TEST_ASSERT(cache.Read(a) == bytes && cache.Read(b) == "other");
        TEST_ASSERT(fs::exists(room) == (mode != Mode::Full));
        TEST_ASSERT(fs::exists(original) == (mode == Mode::Plain));
        TEST_ASSERT(fs::exists(content) == (mode == Mode::Content));
        TEST_ASSERT(fs::exists(full) == (mode == Mode::Full));
        auto path = mode == Mode::Plain ? original : mode == Mode::Content ? content : full;
        TEST_ASSERT(fs::exists(path) && fs::last_write_time(path) == stamp);
        TEST_ASSERT(cache.Convert(stop).converted == 0);
    }

    // 同一附件曾以两种方式保存，锁定时不删除原件，重试后合并相同内容。
    cache.protection = Mode::Full;
    cache.Write(a, bytes);
    HANDLE busy = CreateFileW(original.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    TEST_ASSERT(busy != INVALID_HANDLE_VALUE);
    if (busy != INVALID_HANDLE_VALUE)
    {
        const auto partial = cache.Convert(stop);
        TEST_ASSERT(partial.complete && partial.skipped == 1 && partial.converted == 1 && fs::exists(original));
        CloseHandle(busy);
        const auto retry = cache.Convert(stop);
        TEST_ASSERT(retry.complete && retry.converted == 1 && !retry.skipped && !fs::exists(room));
        TEST_ASSERT(cache.Read(a) == bytes && cache.Read(b) == "other");
        cache.protection = Mode::Plain;
        TEST_ASSERT(cache.Convert(stop).converted == 2);
    }

    // 旧版全加密只写入原始字节的 DPAPI 密文，和仅加密内容的格式相同。
    cache.protection = Mode::Content;
    cache.Write(a, bytes);
    fs::rename(content, full);
    std::ofstream(original) << "user edit";
    const auto personal = room / L"自存.txt";
    std::ofstream(personal) << "personal";
    auto result = cache.Convert(stop);
    TEST_ASSERT(result.complete && result.converted == 2 && result.skipped == 1);
    TEST_ASSERT(fs::exists(original) && fs::exists(personal) && !fs::exists(full));
    TEST_ASSERT(cache.Read(a) == bytes && cache.Read(b) == "other");
    TEST_ASSERT(fs::exists(root / L"旧版附件" / (a.key + ".bin.rcache")));
    cache.protection = Mode::Full;
    cache.Write(b, "conflict");
    result = cache.Convert(stop);
    TEST_ASSERT(result.converted == 1 && result.skipped == 2);
    TEST_ASSERT(cache.Read(b) == "conflict" && cache.Read(a) == bytes);
    cache.protection = Mode::Content;
    TEST_ASSERT(cache.Read(b) == "other");
    std::ofstream(full) << "damaged";
    TEST_ASSERT(cache.Convert(stop).skipped == 3 && fs::exists(full));
    std::error_code ec;
    fs::remove_all(root, ec);
    TEST_ASSERT(!ec);
}

/// 经真实工作队列发送同一份剪贴板和磁盘 PNG，校验服务器收到的正文以及视频预览与保存的进度。
void TestMediaQueue()
{
    namespace fs = std::filesystem;
    MockHttpServer server;
    // 部分系统未安装媒体功能包。可选传入一个 640 × 360 的 H.264 MP4，
    // 检查首帧格式变更以及解码器将高度补齐到 368 行的情况。
    wchar_t clipPath[32768]{};
    const auto size = GetEnvironmentVariableW(L"ROCKET_TEST_VIDEO", clipPath, std::size(clipPath));
    if (size && size < std::size(clipPath))
    {
        std::ifstream clip(clipPath, std::ios::binary);
        server.posterClip.assign(std::istreambuf_iterator<char>(clip), std::istreambuf_iterator<char>());
        TEST_ASSERT(!server.posterClip.empty());
    }
    TEST_ASSERT(server.Start(nullptr));
    const MediaQueue::Session session{true, server.BaseUrl(), "mock-user", "mock-token"};
    const auto dir =
        fs::temp_directory_path() /
        ("RocketChatMedia-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    std::error_code error;
    const bool created = fs::create_directory(dir, error);
    TEST_ASSERT(created);
    if (!created)
        return;

    std::vector<DownloadProgress> previewProgress, saveProgress;
    MediaQueue queue;
    const std::string caption = "截图说明\n第二行 @someone";
    auto image = std::make_shared<MediaQueue::PreviewData>();
    image->width = image->height = 1;
    image->pixels = {1, 2, 3, 255};
    const auto clipboard =
        WaitForMedia<MediaQueue::Action>([&](auto done) { queue.UploadImage(session, "room", image, done, caption); });
    TEST_ASSERT(clipboard.success);
    TEST_ASSERT_EQ(clipboard.message.text, caption);
    const auto png = dir / "test.png";
    if (clipboard.success)
    {
        std::ofstream(png, std::ios::binary) << image->bytes;
        const auto file =
            WaitForMedia<MediaQueue::Action>([&](auto done) { queue.Upload(session, "room", png, done, caption); });
        TEST_ASSERT(file.success);
        TEST_ASSERT_EQ(file.message.text, caption);
    }

    Message video;
    video.filePath = "/file-upload/id/test.mp4";
    const auto preview = WaitForMedia<MediaQueue::PreviewPtr>([&](auto done) {
        queue.Preview(session, video, "群聊", done, [&](DownloadProgress p) { previewProgress.push_back(p); });
    });
    const auto target = dir / "test.mp4";
    const auto saved = WaitForMedia<MediaQueue::Action>([&](auto done) {
        queue.Download(session, video, "群聊", target, done, [&](DownloadProgress p) { saveProgress.push_back(p); });
    });
    if (!server.posterClip.empty())
    {
        video.filePath = "/file-upload/id/poster.mp4";
        const auto poster =
            WaitForMedia<MediaQueue::PreviewPtr>([&](auto done) { queue.Thumbnail(session, video, "群聊", done); });
        TEST_ASSERT(poster && poster->width == 360 && poster->height == 202);
        TEST_ASSERT(poster && poster->pixels.size() == 360 * 202 * 4 && poster->bytes.empty());
    }
    const auto account = CacheKey(session.serverUrl + "\n" + session.userId);
    const auto folder = dir / "RocketChatAttachments" / account;
    queue.ConfigureCache(account, dir, 2, AttachmentCache::Protection::Full);
    TEST_ASSERT(MediaQueue::DefaultCacheRoot() == fs::path(CConfig::Instance().GetConfigFilePath()).parent_path());
    const auto configured = WaitForMedia<MediaQueue::Path>([&](auto done) { queue.CacheFolder(account, done); });
    TEST_ASSERT(configured == folder && fs::is_directory(configured));
    TEST_ASSERT(WaitForMedia<MediaQueue::Path>([&](auto done) { queue.CacheFolder("other", done); }).empty());
    video.filePath = "/file-upload/id/test.mp4";
    auto get = [&](const MediaQueue::Session& current) {
        return WaitForMedia<MediaQueue::PreviewPtr>([&](auto done) { queue.Preview(current, video, "群聊", done); });
    };
    const auto before = server.RequestHits();
    const auto firstCache = get(session);
    TEST_ASSERT(firstCache && firstCache->bytes == VIDEO_BYTES);
    const auto cached = folder / (CacheKey(account + "\n" + video.filePath) + ".rcache");
    TEST_ASSERT(fs::is_regular_file(cached));
    TEST_ASSERT(fs::file_size(cached, error) > VIDEO_BYTES.size() && !error);
    queue.ConfigureCache(account, dir, 2, AttachmentCache::Protection::Full);
    const auto again = get(session);
    TEST_ASSERT(again && again->bytes == VIDEO_BYTES && server.RequestHits() == before + 1);
    auto other = session;
    other.userId = "another";
    get(other);
    TEST_ASSERT(server.RequestHits() == before + 2);
    std::ofstream(cached, std::ios::binary) << "corrupt";
    const auto repaired = get(session);
    TEST_ASSERT(repaired && repaired->bytes == VIDEO_BYTES && server.RequestHits() == before + 3);
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(72);
    const auto unrelated = folder / "keep.txt";
    std::ofstream(unrelated) << "keep";
    fs::last_write_time(unrelated, old, error);
    fs::last_write_time(cached, old, error);
    queue.ConfigureCache(account, dir, 2, AttachmentCache::Protection::Full);
    const auto downloaded =
        WaitForMedia<MediaQueue::Action>([&](auto done) { queue.Download(session, video, "群聊", target, done); });
    TEST_ASSERT(downloaded.success && fs::is_regular_file(cached));
    const auto refreshed = get(session);
    TEST_ASSERT(refreshed && refreshed->bytes == VIDEO_BYTES && server.RequestHits() == before + 4);
    TEST_ASSERT(fs::exists(unrelated));
    auto convert = [&](const std::string& user) {
        return WaitForMedia<AttachmentCache::Conversion>([&](auto done) { queue.ConvertCache(user, done); });
    };
    TEST_ASSERT(!convert("other").complete);
    TEST_ASSERT(convert(account).complete && fs::exists(cached));
    // 切换保存方式不改写已有文件。明文缓存可直接读取，下载、预览和缩略图共享。
    TEST_ASSERT_EQ(server.RequestHits(), server.posterClip.empty() ? 8 : 9);
    const auto previous = server.RequestHits();
    auto read = [](const fs::path& path) {
        std::ifstream stream(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    };
    video.roomId = "room-a";
    video.attachment = "演示视频.mp4";
    video.filePath += "?ignored=1";
    const auto room = folder / L"群聊";
    const auto plain = room / L"演示视频.mp4";
    const auto content = room / L"演示视频.mp4.rcache";
    queue.ConfigureCache(account, dir, 2);
    const auto original = get(session);
    TEST_ASSERT(original && original->bytes == VIDEO_BYTES && read(plain) == VIDEO_BYTES);
    TEST_ASSERT(fs::exists(cached));
    video.filePath = "/file-upload/id/test.mp4";
    auto reuse =
        WaitForMedia<MediaQueue::Action>([&](auto done) { queue.Download(session, video, "群聊", target, done); });
    TEST_ASSERT(reuse.success && server.RequestHits() == previous + 1);

    queue.ConfigureCache(account, dir, 2, AttachmentCache::Protection::Content);
    const auto firstProtected = get(session);
    TEST_ASSERT(firstProtected && firstProtected->bytes == VIDEO_BYTES);
    const auto encrypted = read(content);
    TEST_ASSERT(encrypted.size() > VIDEO_BYTES.size() && encrypted.find(VIDEO_BYTES) == std::string::npos);
    const auto secondProtected = get(session);
    TEST_ASSERT(secondProtected && secondProtected->bytes == VIDEO_BYTES && server.RequestHits() == previous + 2);
    TEST_ASSERT(read(plain) == VIDEO_BYTES);
    queue.ConfigureCache(account, dir, 2, AttachmentCache::Protection::Full);
    const auto full = get(session);
    TEST_ASSERT(full && full->bytes == VIDEO_BYTES && server.RequestHits() == previous + 2);

    queue.ConfigureCache(account, dir, 2);
    std::ofstream(plain) << "edited";
    const auto reloaded = get(session);
    const auto numbered = room / L"演示视频 (2).mp4";
    TEST_ASSERT(reloaded && reloaded->bytes == VIDEO_BYTES && server.RequestHits() == previous + 3);
    TEST_ASSERT(read(plain) == "edited" && read(numbered) == VIDEO_BYTES);
    const auto personal = room / L"其他.mp4";
    std::ofstream(personal) << "personal";
    for (const auto& file : {plain, content, numbered, personal})
        fs::last_write_time(file, old, error);
    queue.ConfigureCache(account, dir, 0);
    const auto retained = get(session);
    TEST_ASSERT(retained && retained->bytes == VIDEO_BYTES && server.RequestHits() == previous + 3);
    queue.ConfigureCache(account, dir, 2);
    WaitForMedia<MediaQueue::Path>([&](auto done) { queue.CacheFolder(account, done); });
    TEST_ASSERT(!fs::exists(numbered) && !fs::exists(content));
    TEST_ASSERT(read(plain) == "edited" && read(personal) == "personal");
    video.roomId.clear();
    const auto hits = server.RequestHits();
    const auto migrated = convert(account);
    TEST_ASSERT(migrated.complete && migrated.converted == 1 && migrated.skipped == 0 && !fs::exists(cached));
    const auto local = get(session);
    TEST_ASSERT(local && local->bytes == VIDEO_BYTES && server.RequestHits() == hits);
    queue.Stop();
    server.Stop();
    fs::remove_all(folder, error);
    fs::remove(folder.parent_path(), error);
    TEST_ASSERT(preview && preview->error.empty() && preview->bytes == VIDEO_BYTES);
    TEST_ASSERT(saved.success);
    {
        std::ifstream stream(target, std::ios::binary);
        const std::string bytes{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
        TEST_ASSERT_EQ(bytes, VIDEO_BYTES);
    }
    for (const auto* progress : {&previewProgress, &saveProgress})
    {
        TEST_ASSERT(
            progress->size() >= 2 && progress->front().received == 0 &&
            progress->back().received == VIDEO_BYTES.size() && progress->back().total == VIDEO_BYTES.size());
    }
    fs::remove(png, error);
    fs::remove(target, error);
    TEST_ASSERT(fs::remove(dir, error));
}

/// \brief 多实例独立：两个客户端并发使用同一服务器互不干扰（无隐藏全局状态）。
void TestTwoClientsIndependent()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient clientA;
    CHttpClient clientB;
    SetupTestClient(clientA);
    SetupTestClient(clientB);

    auto waiter = std::make_shared<MultiWaiter>(2);
    HttpRequest requestA;
    requestA.url = server.BaseUrl() + "/hello";
    HttpRequest requestB;
    requestB.url = server.BaseUrl() + "/hello";

    const uint64_t idA = clientA.Request(requestA, waiter->MakeCallback());
    const uint64_t idB = clientB.Request(requestB, waiter->MakeCallback());
    TEST_ASSERT(idA != 0 && idB != 0);

    TEST_ASSERT(waiter->WaitAll(10000));
    const std::vector<HttpResponse> responses = waiter->Responses();
    TEST_ASSERT_EQ(responses.size(), size_t(2));
    for (const HttpResponse& response : responses)
    {
        TEST_ASSERT(response.result == HttpResult::Ok);
        TEST_ASSERT_EQ(response.statusCode, 200);
    }
    TEST_ASSERT(server.HelloHits() >= 2);

    clientA.Shutdown();
    clientB.Shutdown();
    server.Stop();
}

/// \brief Shutdown 契约：返回前，在途与已排队请求均已投递 Cancelled 回调；
///        Shutdown 幂等；关闭后入队被拒绝。
void TestShutdownDeliversAllCallbacks()
{
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));

    CHttpClient client;
    SetupTestClient(client);

    auto waiter = std::make_shared<MultiWaiter>(2);
    HttpRequest slowRequest;
    slowRequest.url = server.BaseUrl() + "/slow?ms=30000";
    HttpRequest helloRequest;
    helloRequest.url = server.BaseUrl() + "/hello";

    client.Request(slowRequest, waiter->MakeCallback());
    const uint64_t queuedId = client.Request(helloRequest, waiter->MakeCallback());
    TEST_ASSERT(queuedId != 0);

    WaitForServerHit(server, 1);  // 第一个请求已在途，第二个仍在排队
    client.Shutdown();            // 返回前两个回调都必须已投递（join 同步保证可见性）

    TEST_ASSERT(waiter->WaitAll(1000));
    const std::vector<HttpResponse> responses = waiter->Responses();
    TEST_ASSERT_EQ(responses.size(), size_t(2));
    for (const HttpResponse& response : responses)
    {
        TEST_ASSERT(response.result == HttpResult::Cancelled);
    }

    client.Shutdown();  // 幂等
    HttpRequest anyRequest;
    anyRequest.url = server.BaseUrl() + "/hello";
    TEST_ASSERT_EQ(client.Request(anyRequest, [](const HttpResponse&) {}), uint64_t(0));

    server.Stop();
}

/// \brief 生命周期与入队拒绝：未初始化/关闭后/空回调 → Request 返回 0；Initialize 幂等。
void TestRequestRejectionAndIdempotency()
{
    CHttpClient client;
    HttpRequest request;
    request.url = "http://127.0.0.1:1/never-connected";

    // 未初始化 → 拒绝
    TEST_ASSERT_EQ(client.Request(request, [](const HttpResponse&) {}), uint64_t(0));
    TEST_ASSERT(!client.IsInitialized());

    TEST_ASSERT(client.Initialize(nullptr));
    TEST_ASSERT(client.Initialize(nullptr));  // 幂等
    TEST_ASSERT(client.IsInitialized());

    // 空回调 → 拒绝
    TEST_ASSERT_EQ(client.Request(request, HttpCallback()), uint64_t(0));

    client.Shutdown();
    TEST_ASSERT(!client.IsInitialized());
    TEST_ASSERT_EQ(client.Request(request, [](const HttpResponse&) {}), uint64_t(0));

    // 关闭后可重新初始化
    TEST_ASSERT(client.Initialize(nullptr));
    client.Shutdown();
}

void TestRetryBudgetAndSafety()
{
    TEST_ASSERT(NetworkPolicy::WinHttpAccessType(true) == WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY);
    TEST_ASSERT(NetworkPolicy::WinHttpAccessType(false) == WINHTTP_ACCESS_TYPE_NO_PROXY);
    TEST_ASSERT(NetworkPolicy::TransientError(HRESULT_FROM_WIN32(ERROR_WINHTTP_CONNECTION_ERROR)));
    TEST_ASSERT(NetworkPolicy::TransientError(HRESULT_FROM_WIN32(ERROR_WINHTTP_INVALID_SERVER_RESPONSE)));
    TEST_ASSERT(!NetworkPolicy::TransientError(HRESULT_FROM_WIN32(ERROR_WINHTTP_SECURE_FAILURE)));
    TEST_ASSERT(!NetworkPolicy::TransientError(E_INVALIDARG));
    TEST_ASSERT(!NetworkPolicy::TransientError(0));
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));
    CHttpClient client;
    SetupTestClient(client);
    client.SetTransportRetryCount(5);
    HttpRequest request;
    request.url = server.BaseUrl() + "/drop";
    request.timeoutMs = 400;
    const auto start = GetTickCount64();
    const auto timed = DoRequest(client, request);
    TEST_ASSERT(timed->response.result == HttpResult::Timeout);
    TEST_ASSERT(GetTickCount64() - start < 1200);
    TEST_ASSERT(server.DropHits() <= 2);

    request.url = server.BaseUrl() + "/slow?ms=2000";
    const auto slow = DoRequest(client, request);
    TEST_ASSERT(slow->response.result == HttpResult::Timeout);

    request.timeoutMs = 5000;
    request.url = server.BaseUrl() + "/drop";
    request.method = "POST";
    request.body = "DO_NOT_LOG_PASSWORD";
    const int drops = server.DropHits();
    const auto post = DoRequest(client, request);
    TEST_ASSERT(post->response.result == HttpResult::Transport);
    TEST_ASSERT_EQ(server.DropHits() - drops, 1);

    request.method = "GET";
    request.body.clear();
    request.url = server.BaseUrl() + "/oversize";
    const int hits = server.RequestHits();
    TEST_ASSERT(DoRequest(client, request)->response.result == HttpResult::Transport);
    TEST_ASSERT_EQ(server.RequestHits() - hits, 1);

    request.url = server.BaseUrl() + "/status/503";
    const int statusHits = server.RequestHits();
    const auto status = DoRequest(client, request);
    TEST_ASSERT_EQ(status->response.statusCode, 503);
    TEST_ASSERT_EQ(server.RequestHits() - statusHits, 1);
    client.Shutdown();
}

void TestCancelRetryBackoff()
{
    for (int action = 0; action < 3; ++action)
    {
        MockHttpServer server;
        TEST_ASSERT(server.Start(nullptr));
        CHttpClient client;
        SetupTestClient(client);
        client.SetTransportRetryCount(5);
        HttpRequest request;
        request.url = server.BaseUrl() + "/drop";
        auto waiter = std::make_shared<MultiWaiter>(1);
        const auto id = client.Request(request, waiter->MakeCallback());
        WaitForServerHit(server, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        const auto start = GetTickCount64();
        if (action == 0)
            TEST_ASSERT(client.Cancel(id));
        else if (action == 1)
            client.CancelAll();
        else
            client.Shutdown();
        TEST_ASSERT(waiter->WaitAll(1000));
        TEST_ASSERT(GetTickCount64() - start < 700);
        const auto responses = waiter->Responses();
        TEST_ASSERT_EQ(responses.size(), size_t(1));
        if (!responses.empty())
            TEST_ASSERT(responses[0].result == HttpResult::Cancelled);
        TEST_ASSERT_EQ(server.DropHits(), 1);
        client.Shutdown();
    }
}

void TestNetworkLogRedaction()
{
    namespace fs = std::filesystem;
    auto& logger = CLogger::Instance();
    const auto level = logger.GetLevel();
    const auto folder = fs::temp_directory_path() / ("RocketNetworkLogs-" + std::to_string(GetTickCount64()));
    TEST_ASSERT(logger.Initialize(folder.u8string()));
    logger.SetLevel(LogLevel::Debug);
    MockHttpServer server;
    TEST_ASSERT(server.Start(nullptr));
    CHttpClient client;
    SetupTestClient(client);
    HttpRequest request;
    request.url = server.BaseUrl() + "/status/503?token=DO_NOT_LOG_QUERY";
    request.headers = {{"X-Auth-Token", "DO_NOT_LOG_HEADER"}};
    request.method = "POST";
    request.body = "DO_NOT_LOG_BODY";
    const auto status = DoRequest(client, request);
    TEST_ASSERT_EQ(status->response.statusCode, 503);
    request.url = "http://user:DO_NOT_LOG_URL@localhost/";
    TEST_ASSERT(DoRequest(client, request)->response.result == HttpResult::InvalidUrl);
    client.Shutdown();
    logger.Shutdown();
    std::string logs;
    for (const auto& entry : fs::directory_iterator(folder))
    {
        std::ifstream file(entry.path(), std::ios::binary);
        logs.append(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    TEST_ASSERT(logs.find("status=503") != std::string::npos);
    TEST_ASSERT(logs.find("elapsed_ms=") != std::string::npos);
    TEST_ASSERT(logs.find("result=InvalidUrl") != std::string::npos);
    TEST_ASSERT(logs.find("DO_NOT_LOG") == std::string::npos);
    logger.Initialize((fs::temp_directory_path() / "RocketChatClientTestLogs").u8string());
    logger.SetLevel(level);
}

}  // namespace

int RunHttpClientTests()
{
    const int before = testutil::FailureCount();

    TestGetHello();
    TestPostEcho();
    TestCustomHeaders();
    TestHttpErrorStatus();
    TestTimeout();
    TestCancelInFlight();
    TestCancelQueued();
    TestCancelAll();
    TestQueueOrderFifo();
    TestRetryRecovers();
    TestRetryExhausted();
    TestInvalidUrl();
    TestLargeSlowBody();
    TestDownloadProgress();
    TestAttachmentNames();
    TestAttachmentConversion();
    TestMediaQueue();
    TestTwoClientsIndependent();
    TestShutdownDeliversAllCallbacks();
    TestRequestRejectionAndIdempotency();
    TestRetryBudgetAndSafety();
    TestCancelRetryBackoff();
    TestNetworkLogRedaction();

    return testutil::FailureCount() - before;
}
