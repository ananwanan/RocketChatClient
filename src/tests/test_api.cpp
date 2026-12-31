// RocketChatClientApi 单元测试（里程碑 B1 + C1 验收）。
//
// 分两部分：
//
// 1) mock 服务器测试：内置一个轻量 Rocket.Chat 服务器模拟（Winsock，127.0.0.1
//    临时端口，零第三方依赖，模式同 test_httpclient 的 MockHttpServer），端点：
//      POST /api/v1/login    凭据校验（tester/secret；发新令牌并作废旧令牌）
//                            特殊用户模拟异常响应：err500/badjson/notoken/apierr
//      GET  /api/v1/me       校验 X-User-Id/X-Auth-Token，返回用户对象（含 UTF-8 名字）
//      POST /api/v1/logout   校验令牌并使其失效
//      GET  /api/v1/ping     认证探针（AuthedRequest 测试）
//      GET  /api/v1/echoauth 回显收到的认证头（验证认证头封装）
//      POST /api/v1/echo     回显请求体（验证请求体透传）
//      GET  /api/v1/channels.list  公开频道列表（C1；ControlSetRoomListFail 可模拟失败）
//      GET  /api/v1/im.list        私聊列表（C1）
//      GET  /api/v1/groups.list    私有分组列表（C1）
//      GET  /api/v1/channels.history、/groups.history、/im.history
//                                  历史消息（C1；按 count 参数生成消息；特殊 roomId
//                                  模拟异常：ROOM500/ROOMBAD/ROOMERR）
//    另有测试控制接口（测试主线程直接调用，非 HTTP）：
//      ControlExpireToken()  作废当前令牌（模拟登录态失效，触发 401 自动重登）
//      ControlSetPassword()  更改登录端点接受的密码（模拟改密，使重登失败）
//      ControlSetRoomListFail() 模拟某个房间列表端点失败（C1 部分失败/全部失败）
//    覆盖：登录成功/失败（错误密码、不存在用户）/网络错误（地址错误）/参数校验/
//    服务器错误与非法响应体、GetMe、Logout、AuthedRequest（含 401 自动重登重试、
//    重登失败、未登录拒绝）、服务器地址规范化与切换失效、失败登录不破坏会话；
//    C1：Channel/Message/时间戳模型宽容解析、GetChannelList 合并/排序/未读/类型、
//    部分失败与全部失败、GetChannelHistory 端点选择/分页参数/百分号编码/异常路径。
//
// 2) 真实服务器验收（环境变量门控，默认跳过）：设置以下环境变量后执行
//    （B1 验收标准："对真实服务器登录成功/失败（错误密码、地址错误）均有正确回调"；
//    C1 验收标准："能取到真实服务器的频道与最近 50 条消息"）：
//      ROCKET_LIVE_URL       服务器地址，如 http://192.0.2.10:3000
//      ROCKET_LIVE_USER      用户名
//      ROCKET_LIVE_PASSWORD  密码
//    凭据仅经环境变量传入，绝不写入仓库（AGENTS.md 安全条款）。

#include "test_assert.h"
#include "core/api/RocketChatClientApi.h"
#include "core/ddp/DdpSubscriptions.h"
#include "core/model/Channel.h"
#include "core/model/Message.h"
#include "core/model/Timestamp.h"

#include <winsock2.h>

#pragma comment(lib, "ws2_32.lib")

#include <nlohmann/json.hpp>

#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace
{

/// \brief 百分号解码（%XX 与 '+'→空格；非法转义原样保留）。mock 查询串解析用。
std::string UrlDecodeComponent(const std::string& text)
{
    auto hexValue = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    std::string result;
    result.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '%' && i + 2 < text.size())
        {
            const int hi = hexValue(text[i + 1]);
            const int lo = hexValue(text[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                result += static_cast<char>(hi * 16 + lo);
                i += 2;
                continue;
            }
        }
        result += (text[i] == '+') ? ' ' : text[i];
    }
    return result;
}

// ---------------------------------------------------------------------------
// 本地 mock Rocket.Chat 服务器
// ---------------------------------------------------------------------------

/// \brief 套接字 RAII 守卫（模式同 test_httpclient：Route 关闭后置 INVALID_SOCKET，
///        守卫不会重复关闭）。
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

class MockRocketServer
{
public:
    MockRocketServer() = default;

    ~MockRocketServer() { Stop(); }

    MockRocketServer(const MockRocketServer&) = delete;
    MockRocketServer& operator=(const MockRocketServer&) = delete;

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
        m_acceptThread = std::thread(&MockRocketServer::AcceptLoop, this);
        return true;
    }

    /// \brief 停止服务器：唤醒并 join 全部线程（幂等，可重复调用）。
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

    std::string BaseUrl() const { return "http://127.0.0.1:" + std::to_string(m_port); }

    // ---- 测试控制（测试主线程直接调用；API 调用均同步等待，无并发问题）----

    /// \brief 作废当前令牌（模拟登录态在服务端失效 → 下次带认证请求收到 401）。
    void ControlExpireToken()
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_currentToken.clear();
    }

    /// 开启 4.8 的订阅快照。默认关闭以继续覆盖旧三列表回退。
    void ControlEnableInbox() { m_enableInbox = true; }

    /// 覆盖用户目录响应，验证 HTTP、业务错误与异常分页。
    void ControlDirectoryResponse(int status, std::string body)
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_directoryStatus = status;
        m_directoryBody = std::move(body);
    }

    struct ContextRequest
    {
        std::string path, target;
        std::map<std::string, std::string> query;
    };

    /// 设置可按时间双向读取的数据集；每次重新配置会清除阶段错误和请求记录。
    void ControlContext(nlohmann::json anchor, nlohmann::json messages)
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_contextAnchor = std::move(anchor);
        m_contextMessages = std::move(messages);
        m_contextResponses.clear();
        m_contextRequests.clear();
    }

    /// 阶段为 anchor、before 或 after；覆盖响应便于模拟权限及结构错误。
    void ControlContextResponse(const std::string& stage, int status, std::string body)
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_contextResponses[stage] = {status, std::move(body)};
    }

    std::vector<ContextRequest> ContextRequests() const
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        return m_contextRequests;
    }

    /// \brief 更改登录端点接受的密码（模拟管理员改密 → 用旧凭据自动重登将失败）。
    void ControlSetPassword(const std::string& newPassword)
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_loginPassword = newPassword;
    }

    /// \brief 当前是否有有效令牌（验证 logout 的服务器侧失效效果）。
    bool IsTokenValid() const
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        return !m_currentToken.empty();
    }

    /// \brief 模拟某个房间列表端点失败（返回 500）；fail=false 恢复（C1 测试用）。
    /// \param apiPath 端点名："channels.list" / "im.list" / "groups.list"
    void ControlSetRoomListFail(const std::string& apiPath, bool fail)
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (fail)
        {
            m_roomListFailEndpoints.insert(apiPath);
        }
        else
        {
            m_roomListFailEndpoints.erase(apiPath);
        }
    }

    /// \brief 最近一次历史请求收到的查询参数（已百分号解码；无请求时为空）。
    std::map<std::string, std::string> LastHistoryQuery() const
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        return m_lastHistoryQuery;
    }

    int LoginHits() const { return m_loginHits.load(); }

    int MeHits() const { return m_meHits.load(); }

    int LogoutHits() const { return m_logoutHits.load(); }

    int HistoryHits() const { return m_historyHits.load(); }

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
            m_clientThreads.emplace_back(&MockRocketServer::HandleClient, this, socket);
        }
    }

    /// \brief 处理一条连接：读请求（头部+体）→ 路由 → 响应 → 关闭。
    ///        每连接单请求（响应一律带 Connection: close）。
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
        const size_t questionMark = target.find('?');
        if (questionMark != std::string::npos)
        {
            path = target.substr(0, questionMark);
        }

        // 解析查询串（k=v&k2=v2，键值均百分号解码；C1 历史接口参数验证用）
        std::map<std::string, std::string> query;
        if (questionMark != std::string::npos)
        {
            const std::string queryStr = target.substr(questionMark + 1);
            size_t qpos = 0;
            for (;;)
            {
                const size_t amp = queryStr.find('&', qpos);
                const std::string pair =
                    (amp == std::string::npos) ? queryStr.substr(qpos) : queryStr.substr(qpos, amp - qpos);
                const size_t eq = pair.find('=');
                if (eq != std::string::npos)
                {
                    query[UrlDecodeComponent(pair.substr(0, eq))] = UrlDecodeComponent(pair.substr(eq + 1));
                }
                else if (!pair.empty())
                {
                    query[UrlDecodeComponent(pair)] = std::string();
                }
                if (amp == std::string::npos)
                {
                    break;
                }
                qpos = amp + 1;
            }
        }

        if (path == "/api/v1/login")
        {
            RouteLogin(socket, body);
        }
        else if (path == "/api/v1/me")
        {
            m_meHits.fetch_add(1);
            if (IsValidAuth(headers))
            {
                Respond(socket, 200, "application/json", MakeUserJson().dump());
            }
            else
            {
                Respond(
                    socket, 401, "application/json",
                    MakeJson({{"status", "error"}, {"message", "You must be logged in to do this."}}).dump());
            }
        }
        else if (path == "/api/v1/logout")
        {
            m_logoutHits.fetch_add(1);
            bool valid = false;
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                valid = IsValidAuthLocked(headers);
                if (valid)
                    m_currentToken.clear();  // 注销使令牌失效（与真实服务器一致）
            }
            if (valid)
            {
                Respond(
                    socket, 200, "application/json",
                    MakeJson({{"status", "success"}, {"data", MakeJson({{"message", "You've been logged out!"}})}})
                        .dump());
            }
            else
            {
                Respond(
                    socket, 401, "application/json",
                    MakeJson({{"status", "error"}, {"message", "You must be logged in to do this."}}).dump());
            }
        }
        else if (path == "/api/v1/groups.create" || path == "/api/v1/channels.create" || path == "/api/v1/im.create")
        {
            auto data = nlohmann::json::parse(body, nullptr, false);
            const bool direct = path == "/api/v1/im.create";
            const bool ok =
                IsValidAuth(headers) && method == "POST" && data.is_object() &&
                (direct ? data["usernames"] == "wang,li"
                        : (data["name"] == "project" && data["members"] == nlohmann::json::array({"wang", "li"})));
            Respond(
                socket, ok ? 200 : 400, "application/json",
                !ok      ? R"({"success":false})"
                : direct ? R"({"success":true,"room":{"rid":"D"}})"
                : path == "/api/v1/groups.create"
                    ? R"({"success":true,"group":{"_id":"G","t":"p","name":"project"}})"
                    : R"({"success":true,"channel":{"_id":"C","t":"c","name":"project"}})");
        }
        else if (path == "/api/v1/groups.info")
        {
            const bool ok = IsValidAuth(headers) && method == "GET";
            Respond(
                socket, ok ? 200 : 403, "application/json",
                R"({"success":true,"group":{"_id":"room + 1","topic":"进展","announcement":"例会",
                    "u":{"_id":"U-wang","username":"wang"},"usersCount":3}})");
        }
        else if (path == "/api/v1/groups.setAnnouncement" || path == "/api/v1/channels.setAnnouncement")
        {
            const auto data = nlohmann::json::parse(body, nullptr, false);
            const bool group = path == "/api/v1/groups.setAnnouncement";
            if (method != "POST" || !IsValidAuth(headers) || !data.is_object() || data.size() != 2 ||
                !data.contains("roomId") || data["roomId"] != (group ? "room + 1" : "C") ||
                !data.contains("announcement") || !data["announcement"].is_string())
                return Respond(socket, 400, "application/json", R"({"success":false})");
            const auto& value = data["announcement"];
            if (value == "denied")
                return Respond(socket, 403, "application/json", R"({"success":false,"error":"forbidden"})");
            if (value == "failed")
                return Respond(socket, 200, "application/json", R"({"success":false,"error":"not allowed"})");
            const bool ok = group ? value == "今天\n开会 \"A\"" : value == "";
            Respond(socket, 200, "application/json", MakeJson({{"success", ok}, {"announcement", value}}).dump());
        }
        else if (
            path == "/api/v1/rooms.leave" || path == "/api/v1/channels.delete" || path == "/api/v1/groups.delete" ||
            path == "/api/v1/im.delete" || path == "/api/v1/im.close")
        {
            const auto data = nlohmann::json::parse(body, nullptr, false);
            if (method != "POST" || !IsValidAuth(headers) || !data.is_object() || data.size() != 1 ||
                !data.contains("roomId") || !data["roomId"].is_string())
                return Respond(socket, 400, "application/json", R"({"success":false})");
            const auto rid = data["roomId"].get<std::string>();
            if (rid == "denied")
                return Respond(socket, 403, "application/json", R"({"success":false,"error":"forbidden"})");
            if (rid == "last-owner")
                return Respond(
                    socket, 200, "application/json", R"({"success":false,"error":"error-you-are-last-owner"})");
            const bool ok =
                path == "/api/v1/rooms.leave"
                    ? rid == "c + 1" || rid == "p + 1"
                    : rid == (path == "/api/v1/channels.delete" ? "c + 1"
                              : path == "/api/v1/groups.delete" ? "p + 1"
                                                                : "d + 1");
            Respond(socket, ok ? 200 : 400, "application/json", ok ? R"({"success":true})" : R"({"success":false})");
        }
        else if (path == "/api/v1/groups.invite" || path == "/api/v1/channels.kick")
        {
            auto data = nlohmann::json::parse(body, nullptr, false);
            const bool ok = IsValidAuth(headers) && method == "POST" && data.is_object() &&
                            data["roomId"] == "room + 1" && data["userId"] == "U";
            Respond(
                socket, ok ? 200 : 403, "application/json",
                ok ? R"({"success":true})" : R"({"success":false,"error":"denied"})");
        }
        else if (path == "/api/v1/groups.members")
        {
            const bool ok = IsValidAuth(headers) && method == "GET" && query["roomId"] == "room + 1" &&
                            query["filter"] == "小王&" && query["offset"] == "50" && query["count"] == "50";
            Respond(
                socket, ok ? 200 : 400, "application/json",
                ok ? R"({"success":true,"members":[{"username":"wang","name":"小王","_id":"U"},{}],"total":63})"
                   : R"({"success":false})");
        }
        else if (
            path == "/api/v1/chat.getMessage" || path == "/api/v1/channels.messages" ||
            path == "/api/v1/groups.messages" || path == "/api/v1/im.messages")
        {
            RouteContext(socket, method, path, target, query, headers);
        }
        else if (path == "/api/v1/users.list")
        {
            if (!IsValidAuth(headers))
                return Respond(socket, 401, "application/json", R"({"success":false})");
            const bool valid =
                method == "GET" && query["count"] == "50" &&
                nlohmann::json::parse(query["sort"], nullptr, false) == nlohmann::json({{"username", 1}, {"_id", 1}}) &&
                nlohmann::json::parse(query["fields"], nullptr, false) ==
                    nlohmann::json({{"_id", 1}, {"username", 1}, {"name", 1}, {"avatarUrl", 1}, {"status", 1}});
            if (!valid)
                return Respond(socket, 400, "application/json", R"({"success":false,"error":"bad query"})");
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                if (m_directoryStatus)
                    return Respond(socket, m_directoryStatus, "application/json", m_directoryBody);
            }
            const int offset = std::stoi(query["offset"]);
            auto users = nlohmann::json::array();
            for (int i = offset; i < (std::min)(offset + 50, 55); ++i)
                users.push_back(
                    i == 1 ? nlohmann::json::object()
                           : nlohmann::json(
                                 {{"_id", "U" + std::to_string(i)},
                                  {"username", "user" + std::to_string(i)},
                                  {"name", "成员" + std::to_string(i)}}));
            Respond(
                socket, 200, "application/json",
                nlohmann::json({{"success", true}, {"users", users}, {"offset", offset}, {"total", 55}}).dump());
        }
        else if (path == "/api/v1/users.setStatus")
        {
            auto data = nlohmann::json::parse(body, nullptr, false);
            const bool ok = IsValidAuth(headers) && method == "POST" && data.is_object() && data["status"] == "busy" &&
                            data["message"] == "会议中";
            Respond(socket, 200, "application/json", ok ? R"({"success":true})" : R"({"success":false})");
        }
        else if (path == "/api/v1/ping")
        {
            if (IsValidAuth(headers))
            {
                Respond(socket, 200, "application/json", MakeJson({{"ok", true}}).dump());
            }
            else
            {
                Respond(socket, 401, "application/json", MakeJson({{"status", "error"}}).dump());
            }
        }
        else if (path == "/api/v1/echoauth")
        {
            // 回显收到的认证头（验证 API 正确附加 X-User-Id / X-Auth-Token）
            nlohmann::json resp;
            const auto userIt = headers.find("x-user-id");
            const auto tokenIt = headers.find("x-auth-token");
            resp["userId"] = (userIt != headers.end()) ? userIt->second : "";
            resp["authToken"] = (tokenIt != headers.end()) ? tokenIt->second : "";
            Respond(socket, 200, "application/json", resp.dump());
        }
        else if (path == "/api/v1/echo")
        {
            // 回显请求体（验证请求体透传）
            Respond(socket, 200, "application/json", body.empty() ? "{}" : body);
        }
        else if (m_enableInbox && (path == "/api/v1/subscriptions.get" || path == "/api/v1/rooms.get"))
        {
            const bool ok = method == "GET" && IsValidAuth(headers);
            Respond(
                socket, ok ? 200 : 403, "application/json",
                !ok ? R"({"success":false})"
                : path == "/api/v1/subscriptions.get"
                    ? R"({"success":true,"update":[{"_id":"SUB","rid":"R1","t":"p","unread":5,"userMentions":2,"roles":["moderator"]}]})"
                    : R"({"success":true,"update":[{"_id":"R1","t":"p","name":"team",
                         "lastMessage":{"_id":"M1","u":{"_id":"other","name":"小林"},"ts":1700000100,
                         "msg":"周五\r\n 见","mentions":[{"_id":"U-tester"}]}}]})");
        }
        else if (path == "/api/v1/channels.list")
        {
            RouteRoomList(socket, headers, "channels.list", "channels", MakeChannelsJson());
        }
        else if (path == "/api/v1/im.list")
        {
            RouteRoomList(socket, headers, "im.list", "ims", MakeImsJson());
        }
        else if (path == "/api/v1/groups.list")
        {
            RouteRoomList(socket, headers, "groups.list", "groups", MakeGroupsJson());
        }
        else if (path == "/api/v1/channels.history" || path == "/api/v1/groups.history" || path == "/api/v1/im.history")
        {
            RouteHistory(socket, headers, query);
        }
        else
        {
            Respond(socket, 404, "application/json", MakeJson({{"error", "not found"}}).dump());
        }
    }

    void RouteContext(
        SOCKET& socket,
        const std::string& method,
        const std::string& path,
        const std::string& target,
        const std::map<std::string, std::string>& query,
        const std::map<std::string, std::string>& headers)
    {
        if (!IsValidAuth(headers))
            return Respond(socket, 401, "application/json", R"({"success":false})");
        if (method != "GET")
            return Respond(socket, 400, "application/json", R"({"success":false})");
        try
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_contextRequests.push_back({path, target, query});
            const bool anchor = path == "/api/v1/chat.getMessage";
            const auto selector = anchor ? nlohmann::json() : nlohmann::json::parse(query.at("query"));
            const auto sort = anchor ? nlohmann::json() : nlohmann::json::parse(query.at("sort"));
            const bool before = !anchor && sort.at("ts") == -1;
            const std::string stage = anchor ? "anchor" : (before ? "before" : "after");
            if (const auto failure = m_contextResponses.find(stage); failure != m_contextResponses.end())
                return Respond(socket, failure->second.first, "application/json", failure->second.second);
            if (anchor)
            {
                if (!m_contextAnchor.is_object() || query.at("msgId") != m_contextAnchor.value("_id", ""))
                    return Respond(socket, 404, "application/json", R"({"success":false,"error":"not found"})");
                return Respond(
                    socket, 200, "application/json",
                    nlohmann::json({{"success", true}, {"message", m_contextAnchor}}).dump());
            }
            const int count = std::stoi(query.at("count"));
            if (count <= 0 || count > 100 || query.at("offset") != "0" || (sort.at("ts") != 1 && sort.at("ts") != -1))
                return Respond(socket, 400, "application/json", R"({"success":false,"error":"bad query"})");
            const auto bound = selector.at("ts").at(before ? "$lte" : "$gte").at("$date").get<long long>();
            const auto excluded = selector.at("_id").at("$ne").get<std::string>();
            std::vector<nlohmann::json> rows;
            for (const auto& row : m_contextMessages)
            {
                const auto timestamp = ParseRocketTimestampToEpochMs(row.at("ts"));
                const auto type = row.value("t", "");
                if (row.value("rid", "") == query.at("roomId") && row.value("_id", "") != excluded &&
                    !row.value("_hidden", false) && type != "rm" && type != "e2e" &&
                    (before ? timestamp <= bound : timestamp >= bound))
                    rows.push_back(row);
            }
            std::stable_sort(rows.begin(), rows.end(), [before](const auto& left, const auto& right) {
                const auto a = ParseRocketTimestampToEpochMs(left.at("ts"));
                const auto b = ParseRocketTimestampToEpochMs(right.at("ts"));
                if (a == b)
                    return left.at("_id").template get<std::string>() < right.at("_id").template get<std::string>();
                return before ? a > b : a < b;
            });
            if (rows.size() > static_cast<size_t>(count))
                rows.resize(static_cast<size_t>(count));
            Respond(socket, 200, "application/json", nlohmann::json({{"success", true}, {"messages", rows}}).dump());
        }
        catch (...)
        {
            Respond(socket, 400, "application/json", R"({"success":false,"error":"bad context query"})");
        }
    }

    /// \brief GET 房间列表端点（C1）：失败注入 → 认证校验 → 返回 mock 数据。
    /// \param apiPath 端点名（失败注入键："channels.list" 等）
    /// \param wrapperKey 响应体中数组的键名（channels/ims/groups，与真实服务器一致）
    void RouteRoomList(
        SOCKET& socket,
        const std::map<std::string, std::string>& headers,
        const std::string& apiPath,
        const std::string& wrapperKey,
        nlohmann::json data)
    {
        bool shouldFail = false;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            shouldFail = (m_roomListFailEndpoints.count(apiPath) != 0);
        }
        if (shouldFail)
        {
            Respond(
                socket, 500, "application/json",
                MakeJson({{"status", "error"}, {"message", "simulated endpoint failure"}}).dump());
            return;
        }
        if (!IsValidAuth(headers))
        {
            Respond(
                socket, 401, "application/json",
                MakeJson({{"status", "error"}, {"message", "You must be logged in to do this."}}).dump());
            return;
        }
        nlohmann::json resp = nlohmann::json::object();
        resp["success"] = true;
        resp[wrapperKey] = std::move(data);
        Respond(socket, 200, "application/json", resp.dump());
    }

    /// \brief GET 历史消息端点（C1）：记录查询参数 → 认证校验 → 异常 roomId 模拟 →
    ///        按 count 参数生成消息（时间倒序，最新在前，与真实服务器一致）。
    void RouteHistory(
        SOCKET& socket,
        const std::map<std::string, std::string>& headers,
        const std::map<std::string, std::string>& query)
    {
        m_historyHits.fetch_add(1);
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_lastHistoryQuery = query;
        }

        if (!IsValidAuth(headers))
        {
            Respond(
                socket, 401, "application/json",
                MakeJson({{"status", "error"}, {"message", "You must be logged in to do this."}}).dump());
            return;
        }

        const auto roomIdIt = query.find("roomId");
        const std::string roomId = (roomIdIt != query.end()) ? roomIdIt->second : std::string();

        // 特殊 roomId：模拟服务器异常响应（C1 异常路径测试）
        if (roomId == "ROOM500")
        {
            Respond(
                socket, 500, "application/json",
                MakeJson({{"status", "error"}, {"message", "simulated server error"}}).dump());
            return;
        }
        if (roomId == "ROOMBAD")
        {
            Respond(socket, 200, "text/html", "<html>not json at all</html>");
            return;
        }
        if (roomId == "ROOMERR")
        {
            // 200 但业务失败（与真实服务器 room-not-found 形态一致）
            Respond(
                socket, 200, "application/json",
                MakeJson({{"status", "error"},
                          {"error", "error-type(room-not-found)"},
                          {"message", "error-type(room-not-found)"},
                          {"room-not-found", roomId}})
                    .dump());
            return;
        }

        // count 参数（缺省 50；mock 至多生成 100 条，控制测试开销）
        int count = 50;
        const auto countIt = query.find("count");
        if (countIt != query.end())
        {
            count = static_cast<int>(::strtol(countIt->second.c_str(), nullptr, 10));
        }
        if (count < 1)
            count = 1;
        if (count > 100)
            count = 100;

        nlohmann::json messages = nlohmann::json::array();
        for (int i = 0; i < count; ++i)
        {
            nlohmann::json message = MakeJson({
                {"_id", "M-" + roomId + "-" + std::to_string(i)},
                {"rid", roomId},
                {"msg", "消息 #" + std::to_string(i)},
                {"ts", 1700000000 - i * 60},  // 数字 ts（epoch 秒），时间倒序
                {"u", MakeUserJson()},
                {"replies", i == 0 ? nlohmann::json::array({1, 2}) : nlohmann::json::array()},
            });
            messages.push_back(std::move(message));
        }
        Respond(
            socket, 200, "application/json", MakeJson({{"success", true}, {"messages", std::move(messages)}}).dump());
    }

    /// \brief POST /api/v1/login：凭据校验 + 特殊异常响应模拟。
    void RouteLogin(SOCKET& socket, const std::string& body)
    {
        m_loginHits.fetch_add(1);

        std::string user;
        std::string password;
        bool bodyParsed = false;
        try
        {
            const nlohmann::json j = nlohmann::json::parse(body);
            if (j.is_object())
            {
                bodyParsed = true;
                const auto userIt = j.find("user");
                if (userIt != j.end() && userIt->is_string())
                    user = userIt->get<std::string>();
                const auto passIt = j.find("password");
                if (passIt != j.end() && passIt->is_string())
                    password = passIt->get<std::string>();
            }
        }
        catch (const std::exception&)
        {
        }
        if (!bodyParsed)
        {
            Respond(
                socket, 400, "application/json",
                MakeJson({{"status", "error"}, {"message", "Invalid request body"}}).dump());
            return;
        }

        // 特殊测试用户：模拟服务器端各种异常响应
        if (user == "err500")
        {
            Respond(
                socket, 500, "application/json",
                MakeJson({{"status", "error"}, {"message", "simulated server error"}}).dump());
            return;
        }
        if (user == "badjson")
        {
            Respond(socket, 200, "text/html", "<html>not json at all</html>");
            return;
        }
        if (user == "notoken")
        {
            // 200 success 但 data 缺少 authToken
            Respond(
                socket, 200, "application/json",
                MakeJson({{"status", "success"}, {"data", MakeJson({{"userId", "U-notoken"}})}}).dump());
            return;
        }
        if (user == "apierr")
        {
            // 200 但 status=error（业务失败）
            Respond(
                socket, 200, "application/json",
                MakeJson({{"status", "error"}, {"message", "Login disabled by admin"}}).dump());
            return;
        }

        // 正常凭据校验：tester + 当前密码 → 发放新令牌（旧令牌作废，与真实服务器一致）
        std::string token;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            if (user == "tester" && password == m_loginPassword)
            {
                token = "T" + std::to_string(++m_tokenSerial);
                m_currentToken = token;
            }
        }
        if (token.empty())
        {
            // 与真实服务器实测一致：{"status":"error","error":"Unauthorized","message":"Unauthorized"}
            Respond(
                socket, 401, "application/json",
                MakeJson({{"status", "error"}, {"error", "Unauthorized"}, {"message", "Unauthorized"}}).dump());
            return;
        }

        Respond(
            socket, 200, "application/json",
            MakeJson({{"status", "success"},
                      {"data", MakeJson({{"userId", "U-tester"}, {"authToken", token}, {"me", MakeUserJson()}})}})
                .dump());
    }

    /// \brief mock 的"当前用户"对象（含 UTF-8 显示名，验证端到端 UTF-8 解析）。
    ///        调用方无需持锁。
    static nlohmann::json MakeUserJson()
    {
        return MakeJson(
            {{"_id", "U-tester"},
             {"username", "tester"},
             {"name", "测试用户"},
             {"avatarUrl", "/avatar/tester"},
             {"roles", nlohmann::json::array({"user"})},
             {"active", true}});
    }

    /// \brief mock 公开频道列表数据（C1）：2 个公开频道——alert 分别为数字与布尔、
    ///        最后消息时间 l 为数字；另含未知字段（验证解析宽容）。
    static nlohmann::json MakeChannelsJson()
    {
        nlohmann::json list = nlohmann::json::array();
        list.push_back(MakeJson({
            {"_id", "CH-GEN"},
            {"t", "c"},
            {"name", "general"},
            {"fname", "General"},
            {"usernames", nlohmann::json::array({"tester", "alice"})},
            {"alert", 3},
            {"l", 1700000100},
            {"ts", "2020-01-01T00:00:00.000Z"},
            {"msgs", 100},
            {"unknownField", MakeJson({{"x", 1}})},
        }));
        list.push_back(MakeJson({
            {"_id", "CH-DEV"},
            {"t", "c"},
            {"name", "dev"},
            {"fname", "Dev Team"},
            {"usernames", nlohmann::json::array({"tester"})},
            {"alert", true},  // 布尔形态 → 未读数 1
            {"l", 1700000200},
        }));
        return list;
    }

    /// \brief mock 私聊列表数据（C1）：2 个私聊（username = 对方用户名）。
    static nlohmann::json MakeImsJson()
    {
        nlohmann::json list = nlohmann::json::array();
        list.push_back(MakeJson({
            {"_id", "DM-ALICE"},
            {"t", "d"},
            {"username", "alice"},
            {"usernames", nlohmann::json::array({"tester", "alice"})},
            {"alert", 0},
            {"l", 1700000300},
            {"msgs", 5},
        }));
        list.push_back(MakeJson({
            {"_id", "DM-BOB"},
            {"t", "d"},
            {"username", "bob"},
            {"usernames", nlohmann::json::array({"tester", "bob"})},
            {"alert", 7},
            {"l", 1700000400},
        }));
        return list;
    }

    /// \brief mock 私有分组列表数据（C1）：1 个私有分组。
    static nlohmann::json MakeGroupsJson()
    {
        nlohmann::json list = nlohmann::json::array();
        list.push_back(MakeJson({
            {"_id", "GR-SECRET"},
            {"t", "p"},
            {"name", "secret-team"},
            {"fname", "Secret Team"},
            {"alert", 2},
            {"l", 1700000500},
        }));
        return list;
    }

    /// \brief 构造 JSON 对象（initializer-list 键值对）。
    static nlohmann::json MakeJson(std::initializer_list<std::pair<const char*, nlohmann::json>> items)
    {
        nlohmann::json j = nlohmann::json::object();
        for (const auto& item : items)
        {
            j[item.first] = item.second;
        }
        return j;
    }

    /// \brief 校验请求头中的认证信息（调用方已持有 m_stateMutex 时用 Locked 版本）。
    bool IsValidAuth(const std::map<std::string, std::string>& headers) const
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        return IsValidAuthLocked(headers);
    }

    bool IsValidAuthLocked(const std::map<std::string, std::string>& headers) const
    {
        if (m_currentToken.empty())
            return false;
        const auto userIt = headers.find("x-user-id");
        const auto tokenIt = headers.find("x-auth-token");
        return userIt != headers.end() && userIt->second == "U-tester" && tokenIt != headers.end() &&
               tokenIt->second == m_currentToken;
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
        case 400:
            return "Bad Request";
        case 401:
            return "Unauthorized";
        case 404:
            return "Not Found";
        case 500:
            return "Internal Server Error";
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

    SOCKET m_listener = INVALID_SOCKET;
    int m_port = 0;
    std::thread m_acceptThread;
    std::vector<std::thread> m_clientThreads;
    std::mutex m_threadsMutex;
    std::atomic<bool> m_running{false};
    std::atomic<int> m_loginHits{0};
    std::atomic<int> m_meHits{0};
    std::atomic<int> m_logoutHits{0};
    std::atomic<int> m_historyHits{0};
    std::atomic<bool> m_enableInbox{false};

    // ---- 业务状态（m_stateMutex 保护）----
    mutable std::mutex m_stateMutex;
    std::string m_currentToken;              ///< 当前有效令牌（空 = 无有效会话）
    std::string m_loginPassword = "secret";  ///< 登录端点接受的密码（可被 ControlSetPassword 更改）
    int m_directoryStatus = 0;
    std::string m_directoryBody;
    nlohmann::json m_contextAnchor, m_contextMessages;
    std::map<std::string, std::pair<int, std::string>> m_contextResponses;
    std::vector<ContextRequest> m_contextRequests;
    int m_tokenSerial = 0;                                  ///< 令牌发放序号
    std::set<std::string> m_roomListFailEndpoints;          ///< 被模拟失败的房间列表端点（C1）
    std::map<std::string, std::string> m_lastHistoryQuery;  ///< 最近一次历史请求的查询参数（C1）
};

// ---------------------------------------------------------------------------
// 测试辅助
// ---------------------------------------------------------------------------

/// \brief 测试夹具：mock 服务器 + HTTP 客户端 + API 实例（成员声明顺序即构造顺序，
///        api 持有 client 地址）。
struct TestEnv
{
    MockRocketServer server;
    CHttpClient client;
    RocketChatClientApi api{&client};
    std::string error;

    bool Start()
    {
        if (!server.Start(&error))
        {
            std::printf("  [夹具] mock 服务器启动失败：%s\n", error.c_str());
            return false;
        }
        client.SetUseSystemProxy(false);   // 直连 127.0.0.1，避免开发机代理干扰
        client.SetDefaultTimeoutMs(8000);  // 短超时，防测试挂死
        if (!client.Initialize(&error))
        {
            std::printf("  [夹具] HTTP 客户端初始化失败：%s\n", error.c_str());
            return false;
        }
        if (!api.SetServerUrl(server.BaseUrl(), &error))
        {
            std::printf("  [夹具] SetServerUrl 失败：%s\n", error.c_str());
            return false;
        }
        return true;
    }

    ~TestEnv()
    {
        client.Shutdown();  // 显式先关：api 尚存活时投递完全部回调（生命周期契约）
        server.Stop();
    }
};

/// \brief 通用回调等待状态。以 shared_ptr 承载：即使等待超时后回调迟到，
///        回调持有的副本仍保证对象存活，不会写已销毁内存（模式同 test_httpclient）。
template <typename T>
struct WaitState
{
    std::mutex mutex;
    bool fired = false;
    T outcome{};
    DWORD callbackThreadId = 0;
};

/// \brief 生成"记录结果"回调（记录结果、回调线程 ID，并置位完成事件）。
template <typename T>
std::function<void(const T&)> MakeRecorder(const std::shared_ptr<WaitState<T>>& state, HANDLE doneEvent)
{
    return [state, doneEvent](const T& outcome) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->outcome = outcome;
            state->callbackThreadId = ::GetCurrentThreadId();
            state->fired = true;
        }
        ::SetEvent(doneEvent);
    };
}

/// \brief 等待回调完成并拷贝结果；超时记为断言失败（不允许挂死）。
template <typename T>
T WaitOutcome(
    const std::shared_ptr<WaitState<T>>& state,
    HANDLE doneEvent,
    const std::string& what,
    DWORD timeoutMs = 15000)
{
    const DWORD waitResult = ::WaitForSingleObject(doneEvent, timeoutMs);
    ::CloseHandle(doneEvent);
    if (waitResult != WAIT_OBJECT_0)
    {
        std::printf("  [超时] %u ms 内未收到回调：%s\n", timeoutMs, what.c_str());
    }
    TEST_ASSERT(waitResult == WAIT_OBJECT_0);
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->outcome;
}

/// \brief 读取等待状态中记录的回调线程 ID。
template <typename T>
DWORD CallbackThreadOf(const std::shared_ptr<WaitState<T>>& state)
{
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->callbackThreadId;
}

HANDLE MakeWaitEvent()
{
    return ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

/// \brief 发起登录并等待回调。
LoginOutcome DoLogin(RocketChatClientApi& api, const std::string& user, const std::string& password)
{
    auto state = std::make_shared<WaitState<LoginOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    api.Login(user, password, MakeRecorder(state, ev));
    return WaitOutcome(state, ev, "Login(" + user + ")");
}

/// \brief 发起注销并等待回调。
LogoutOutcome DoLogout(RocketChatClientApi& api)
{
    auto state = std::make_shared<WaitState<LogoutOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    api.Logout(MakeRecorder(state, ev));
    return WaitOutcome(state, ev, "Logout");
}

/// \brief 发起 GetMe 并等待回调。
MeOutcome DoGetMe(RocketChatClientApi& api)
{
    auto state = std::make_shared<WaitState<MeOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    api.GetMe(MakeRecorder(state, ev));
    return WaitOutcome(state, ev, "GetMe");
}

/// \brief 发起带认证请求并等待回调。
AuthedRequestOutcome DoAuthed(
    RocketChatClientApi& api,
    const std::string& method,
    const std::string& apiPath,
    const std::string& body)
{
    auto state = std::make_shared<WaitState<AuthedRequestOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    api.AuthedRequest(method, apiPath, body, MakeRecorder(state, ev));
    return WaitOutcome(state, ev, "AuthedRequest(" + method + " " + apiPath + ")");
}

/// \brief 发起频道列表拉取（C1）并等待回调。
ChannelListOutcome DoGetChannelList(RocketChatClientApi& api)
{
    auto state = std::make_shared<WaitState<ChannelListOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    api.GetChannelList(MakeRecorder(state, ev));
    return WaitOutcome(state, ev, "GetChannelList");
}

/// \brief 发起频道历史拉取（C1）并等待回调。
ChannelHistoryOutcome DoGetChannelHistory(
    RocketChatClientApi& api,
    const Channel& channel,
    long long latestEpochSec,
    int count)
{
    auto state = std::make_shared<WaitState<ChannelHistoryOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    api.GetChannelHistory(channel, latestEpochSec, count, MakeRecorder(state, ev));
    return WaitOutcome(state, ev, "GetChannelHistory(" + channel.roomId + ")");
}

ChannelHistoryOutcome DoMessageContext(
    RocketChatClientApi& api,
    const Channel& channel,
    const std::string& id,
    int count)
{
    auto state = std::make_shared<WaitState<ChannelHistoryOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    api.MessageContext(channel, id, count, MakeRecorder(state, ev));
    return WaitOutcome(state, ev, "MessageContext(" + channel.roomId + ")");
}

/// \brief 读取环境变量（Win32 API，避免 CRT 弃用警告）；未设置返回空串。
std::string GetEnvVar(const char* name)
{
    if (name == nullptr || *name == '\0')
    {
        return std::string();
    }
    const DWORD required = ::GetEnvironmentVariableA(name, nullptr, 0);
    if (required == 0)
    {
        return std::string();
    }
    std::string value(static_cast<size_t>(required), '\0');  // required 含终止符位置
    const DWORD copied = ::GetEnvironmentVariableA(name, value.data(), required);
    if (copied == 0 || copied >= required)
    {
        return std::string();
    }
    value.resize(copied);
    return value;
}

// ---------------------------------------------------------------------------
// 测试用例（mock 服务器）
// ---------------------------------------------------------------------------

/// \brief 服务器地址规范化（纯函数）。
void TestNormalizeServerUrl()
{
    TEST_ASSERT_EQ(
        RocketChatClientApi::NormalizeServerUrl("  http://192.0.2.10:3000/  "), std::string("http://192.0.2.10:3000"));
    TEST_ASSERT_EQ(
        RocketChatClientApi::NormalizeServerUrl("https://chat.example.com"), std::string("https://chat.example.com"));
    TEST_ASSERT_EQ(
        RocketChatClientApi::NormalizeServerUrl("192.0.2.10:3000/"),
        std::string("http://192.0.2.10:3000"));  // 无协议 → 补 http://
    TEST_ASSERT_EQ(
        RocketChatClientApi::NormalizeServerUrl("HTTP://Example.COM:3009///"),
        std::string("HTTP://Example.COM:3009"));  // 协议大小写保留，尾斜杠去除
    TEST_ASSERT_EQ(
        RocketChatClientApi::NormalizeServerUrl("http://192.0.2.10:3000/rocket/"),
        std::string("http://192.0.2.10:3000/rocket"));  // 路径前缀保留
    TEST_ASSERT_EQ(RocketChatClientApi::NormalizeServerUrl(""), std::string(""));
    TEST_ASSERT_EQ(RocketChatClientApi::NormalizeServerUrl("   "), std::string(""));
}

/// \brief SetServerUrl 校验：非法地址拒绝，合法地址接受。
void TestSetServerUrlValidation()
{
    TestEnv env;
    if (!env.Start())
        return;

    std::string err;
    TEST_ASSERT(!env.api.SetServerUrl("", &err));
    TEST_ASSERT(!err.empty());
    TEST_ASSERT(!env.api.SetServerUrl("   ", &err));
    TEST_ASSERT(!err.empty());
    TEST_ASSERT(!env.api.SetServerUrl("http://", &err));  // 无主机名
    TEST_ASSERT(!err.empty());
    TEST_ASSERT(!env.api.SetServerUrl("ftp://files.example.com", &err));  // 规范化后仍非法
    TEST_ASSERT(!err.empty());
    TEST_ASSERT(!env.api.SetServerUrl("http://user:pass@host/", &err));  // 内嵌凭据
    TEST_ASSERT(!err.empty());
    TEST_ASSERT(!env.api.SetServerUrl("http://exa mple.com", &err));  // 含空白

    TEST_ASSERT(env.api.SetServerUrl("http://192.0.2.10:3000", &err));
    TEST_ASSERT(err.empty());
    TEST_ASSERT_EQ(env.api.GetServerUrl(), std::string("http://192.0.2.10:3000"));
    TEST_ASSERT(env.api.SetServerUrl("https://chat.example.com/base/", &err));
    TEST_ASSERT_EQ(env.api.GetServerUrl(), std::string("https://chat.example.com/base"));
}

/// \brief 切换服务器地址：同地址保留会话，不同地址清除会话。
void TestServerUrlChangeClearsSession()
{
    TestEnv env;
    if (!env.Start())
        return;

    const LoginOutcome login = DoLogin(env.api, "tester", "secret");
    TEST_ASSERT_EQ(int(login.status), int(LoginStatus::Success));
    TEST_ASSERT(env.api.IsLoggedIn());

    // 同地址（规范化后相同）：会话保留
    TEST_ASSERT(env.api.SetServerUrl(env.server.BaseUrl() + "/"));
    TEST_ASSERT(env.api.IsLoggedIn());

    // 不同地址：会话清除（令牌与服务器绑定）
    TEST_ASSERT(env.api.SetServerUrl("http://127.0.0.1:1"));
    TEST_ASSERT(!env.api.IsLoggedIn());
    const auto session = env.api.GetSession();
    TEST_ASSERT(session.userId.empty());
    TEST_ASSERT(session.authToken.empty());
    TEST_ASSERT(session.username.empty());
}

/// \brief 登录成功：结果字段、会话保存、回调线程、服务器命中。
void TestLoginSuccess()
{
    TestEnv env;
    if (!env.Start())
        return;

    auto state = std::make_shared<WaitState<LoginOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    env.api.Login("tester", "secret", MakeRecorder(state, ev));
    const LoginOutcome outcome = WaitOutcome(state, ev, "Login");

    TEST_ASSERT_EQ(int(outcome.status), int(LoginStatus::Success));
    TEST_ASSERT_EQ(outcome.userId, std::string("U-tester"));
    TEST_ASSERT(!outcome.authToken.empty());
    TEST_ASSERT_EQ(outcome.httpStatusCode, 200);

    // data.me 解析（含 UTF-8 显示名）
    TEST_ASSERT_EQ(outcome.user.userId, std::string("U-tester"));
    TEST_ASSERT_EQ(outcome.user.username, std::string("tester"));
    TEST_ASSERT_EQ(outcome.user.displayName, std::string("测试用户"));
    TEST_ASSERT_EQ(outcome.user.avatarUrl, std::string("/avatar/tester"));

    // 会话已保存
    TEST_ASSERT(env.api.IsLoggedIn());
    const auto session = env.api.GetSession();
    TEST_ASSERT(session.loggedIn);
    TEST_ASSERT_EQ(session.userId, outcome.userId);
    TEST_ASSERT_EQ(session.authToken, outcome.authToken);
    TEST_ASSERT_EQ(session.username, std::string("tester"));
    TEST_ASSERT_EQ(session.serverUrl, env.server.BaseUrl());

    // 网络路径回调在工作线程触发（非测试主线程）
    const DWORD callbackThread = CallbackThreadOf(state);
    TEST_ASSERT(callbackThread != 0);
    TEST_ASSERT(callbackThread != ::GetCurrentThreadId());

    TEST_ASSERT_EQ(env.server.LoginHits(), 1);
}

/// \brief 登录失败——凭据错误（验收标准②"错误密码"；另覆盖不存在用户）。
void TestLoginBadCredentials()
{
    TestEnv env;
    if (!env.Start())
        return;

    // 错误密码
    const LoginOutcome wrongPwd = DoLogin(env.api, "tester", "wrong-password");
    TEST_ASSERT_EQ(int(wrongPwd.status), int(LoginStatus::BadCredentials));
    TEST_ASSERT_EQ(wrongPwd.httpStatusCode, 401);
    TEST_ASSERT(!wrongPwd.message.empty());
    TEST_ASSERT(!env.api.IsLoggedIn());

    // 不存在用户
    const LoginOutcome unknownUser = DoLogin(env.api, "nobody999", "whatever");
    TEST_ASSERT_EQ(int(unknownUser.status), int(LoginStatus::BadCredentials));
    TEST_ASSERT_EQ(unknownUser.httpStatusCode, 401);
    TEST_ASSERT(!env.api.IsLoggedIn());
    TEST_ASSERT(env.api.GetSession().userId.empty());
    TEST_ASSERT(env.api.GetSession().authToken.empty());
}

/// \brief 登录失败——网络错误（验收标准②"地址错误"：关闭端口 → 连接被拒）。
void TestLoginNetworkError()
{
    TestEnv env;
    if (!env.Start())
        return;

    std::string err;
    TEST_ASSERT(env.api.SetServerUrl("http://127.0.0.1:1", &err));
    const LoginOutcome outcome = DoLogin(env.api, "tester", "secret");
    TEST_ASSERT_EQ(int(outcome.status), int(LoginStatus::NetworkError));
    TEST_ASSERT_EQ(outcome.httpStatusCode, 0);
    TEST_ASSERT(!outcome.message.empty());
    TEST_ASSERT(!env.api.IsLoggedIn());
}

/// \brief 登录——参数校验（未设置地址/空用户名/空密码/空回调）。
void TestLoginInvalidParameter()
{
    TestEnv env;
    if (!env.Start())
        return;

    // 空回调：调用被忽略（不发请求、不回调、不崩溃）
    env.api.Login("tester", "secret", LoginCallback());

    // 未设置服务器地址：同步回调 InvalidParameter
    {
        RocketChatClientApi noServerApi(&env.client);
        auto state = std::make_shared<WaitState<LoginOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        noServerApi.Login("tester", "secret", MakeRecorder(state, ev));
        const LoginOutcome outcome = WaitOutcome(state, ev, "Login(未设置地址)");
        TEST_ASSERT_EQ(int(outcome.status), int(LoginStatus::InvalidParameter));
        // 参数校验失败的回调在调用线程同步触发
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }

    // 空用户名（含纯空白）
    {
        auto state = std::make_shared<WaitState<LoginOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.Login("   ", "secret", MakeRecorder(state, ev));
        const LoginOutcome outcome = WaitOutcome(state, ev, "Login(空用户名)");
        TEST_ASSERT_EQ(int(outcome.status), int(LoginStatus::InvalidParameter));
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }

    // 空密码
    {
        auto state = std::make_shared<WaitState<LoginOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.Login("tester", "", MakeRecorder(state, ev));
        const LoginOutcome outcome = WaitOutcome(state, ev, "Login(空密码)");
        TEST_ASSERT_EQ(int(outcome.status), int(LoginStatus::InvalidParameter));
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }
}

/// \brief 登录——服务器错误与非法响应体（500/非 JSON/缺字段/业务失败）。
void TestLoginServerErrorAndBadBody()
{
    TestEnv env;
    if (!env.Start())
        return;

    // HTTP 500
    const LoginOutcome err500 = DoLogin(env.api, "err500", "x");
    TEST_ASSERT_EQ(int(err500.status), int(LoginStatus::ServerError));
    TEST_ASSERT_EQ(err500.httpStatusCode, 500);

    // 200 但响应体不是 JSON
    const LoginOutcome badJson = DoLogin(env.api, "badjson", "x");
    TEST_ASSERT_EQ(int(badJson.status), int(LoginStatus::ServerError));
    TEST_ASSERT_EQ(badJson.httpStatusCode, 200);

    // 200 success 但缺少 authToken 字段
    const LoginOutcome noToken = DoLogin(env.api, "notoken", "x");
    TEST_ASSERT_EQ(int(noToken.status), int(LoginStatus::ServerError));
    TEST_ASSERT(!env.api.IsLoggedIn());

    // 200 但 status=error（业务失败）
    const LoginOutcome apiErr = DoLogin(env.api, "apierr", "x");
    TEST_ASSERT_EQ(int(apiErr.status), int(LoginStatus::ServerError));
    TEST_ASSERT(!env.api.IsLoggedIn());
}

/// \brief 登录失败不破坏已有会话（凭据错误/网络错误两种路径）。
void TestLoginFailureKeepsSession()
{
    TestEnv env;
    if (!env.Start())
        return;

    const LoginOutcome first = DoLogin(env.api, "tester", "secret");
    TEST_ASSERT_EQ(int(first.status), int(LoginStatus::Success));
    const std::string tokenBefore = env.api.GetSession().authToken;
    TEST_ASSERT(!tokenBefore.empty());

    // 错误密码：会话不被破坏
    const LoginOutcome wrongPwd = DoLogin(env.api, "tester", "wrong");
    TEST_ASSERT_EQ(int(wrongPwd.status), int(LoginStatus::BadCredentials));
    TEST_ASSERT(env.api.IsLoggedIn());
    TEST_ASSERT_EQ(env.api.GetSession().authToken, tokenBefore);

    // 网络错误（停掉 mock 服务器模拟地址不可达）：会话不被破坏
    env.server.Stop();
    const LoginOutcome unreachable = DoLogin(env.api, "tester", "secret");
    TEST_ASSERT_EQ(int(unreachable.status), int(LoginStatus::NetworkError));
    TEST_ASSERT(env.api.IsLoggedIn());
    TEST_ASSERT_EQ(env.api.GetSession().authToken, tokenBefore);
}

void TestGroupManagement()
{
    TestEnv env;
    if (!env.Start())
        return;
    const auto login = DoLogin(env.api, "tester", "secret");
    TEST_ASSERT(login.status == LoginStatus::Success);
    using Api = RocketChatClientApi;
    auto group = [](auto call) {
        auto state = std::make_shared<WaitState<Api::GroupResult>>();
        const auto ready = MakeWaitEvent();
        call(MakeRecorder(state, ready));
        return WaitOutcome(state, ready, "group");
    };
    auto action = [](auto call) {
        auto state = std::make_shared<WaitState<Api::Action>>();
        const auto ready = MakeWaitEvent();
        call(MakeRecorder(state, ready));
        return WaitOutcome(state, ready, "member");
    };
    for (char type : {'c', 'p', 'd'})
    {
        Channel target;
        target.type = type;
        target.roomId = std::string(1, type) + " + 1";
        TEST_ASSERT(action([&](auto done) { env.api.LeaveRoom(target, done); }).success == (type != 'd'));
        TEST_ASSERT(action([&](auto done) { env.api.CloseDirect(target, done); }).success == (type == 'd'));
        TEST_ASSERT(action([&](auto done) { env.api.DeleteRoom(target, done); }).success);
        target.roomId = "denied";
        const auto leave = [&](auto done) {
            if (type == 'd')
                env.api.CloseDirect(target, done);
            else
                env.api.LeaveRoom(target, done);
        };
        const auto deniedLeave = action(leave);
        const auto deniedDelete = action([&](auto done) { env.api.DeleteRoom(target, done); });
        TEST_ASSERT(!deniedLeave.success && deniedLeave.status == 403 && deniedLeave.error == "forbidden");
        TEST_ASSERT(!deniedDelete.success && deniedDelete.status == 403 && deniedDelete.error == "forbidden");
        target.roomId = "last-owner";
        const auto owner = action(leave);
        TEST_ASSERT(!owner.success && owner.error == "error-you-are-last-owner");
        target.roomId.clear();
        TEST_ASSERT(!action([&](auto done) { env.api.LeaveRoom(target, done); }).success);
        TEST_ASSERT(!action([&](auto done) { env.api.DeleteRoom(target, done); }).success);
        target.roomId = "c + 1";
        target.type = 'x';
        TEST_ASSERT(!action([&](auto done) { env.api.LeaveRoom(target, done); }).success);
        TEST_ASSERT(!action([&](auto done) { env.api.DeleteRoom(target, done); }).success);
    }
    for (char type : {'p', 'c', 'd'})
    {
        const auto result =
            group([&](auto done) { env.api.CreateGroup(type, "project", {"@wang", "tester", "wang", "li"}, done); });
        TEST_ASSERT(result.success && result.room.type == type && !result.room.roomId.empty());
    }
    Channel room;
    room.type = 'p';
    room.roomId = "room + 1";
    auto info = group([&](auto done) { env.api.GetGroupInfo(room, done); });
    TEST_ASSERT(info.success && info.memberCount == 3 && info.creator == "wang" && info.topic == "进展");
    TEST_ASSERT(info.creatorId == "U-wang" && info.announcement == "例会");
    TEST_ASSERT(!info.CanEditAnnouncement(login.user, room));
    auto admin = User::FromJson({{"_id", "U-admin"}, {"roles", {"user", "admin"}}});
    TEST_ASSERT(info.CanEditAnnouncement(admin, room));
    TEST_ASSERT(!User::FromJson({{"roles", "admin"}}).isAdmin);
    auto creator = User::FromJson({{"_id", "U-wang"}, {"username", "renamed"}});
    TEST_ASSERT(info.CanEditAnnouncement(creator, room));
    creator.userId = "different";
    creator.username = info.creator;
    TEST_ASSERT(!info.CanEditAnnouncement(creator, room));
    info.creatorId.clear();
    TEST_ASSERT(info.CanEditAnnouncement(creator, room));
    room.roomManager = true;
    TEST_ASSERT(info.CanEditAnnouncement(login.user, room));
    info.archived = true;
    TEST_ASSERT(!info.CanEditAnnouncement(admin, room));
    info.archived = false;
    auto save = [&](const std::string& value) {
        return action([&](auto done) { env.api.SetAnnouncement(room, value, done); });
    };
    TEST_ASSERT(save("今天\n开会 \"A\"").success);
    const auto denied = save("denied");
    TEST_ASSERT(!denied.success && denied.status == 403 && denied.error == "forbidden");
    const auto failed = save("failed");
    TEST_ASSERT(!failed.success && failed.status == 200 && failed.error == "not allowed");
    TEST_ASSERT(action([&](auto done) { env.api.InviteMember(room, "U", done); }).success);
    TEST_ASSERT(!action([&](auto done) { env.api.InviteMember(room, "forbidden", done); }).success);
    room.type = 'c';
    TEST_ASSERT(action([&](auto done) { env.api.RemoveMember(room, "U", done); }).success);
    TEST_ASSERT(!info.CanEditAnnouncement(admin, room));
    room.roomId = "C";
    TEST_ASSERT(save("").success);
    room.type = 'd';
    TEST_ASSERT(!save("").success);
    TEST_ASSERT(!action([&](auto done) { env.api.RemoveMember(room, "U", done); }).success);
    room.type = 'p';
    room.roomId.clear();
    TEST_ASSERT(!save("").success);
    room.roomId = "other";
    TEST_ASSERT(!info.CanEditAnnouncement(admin, room));
    TEST_ASSERT(!group([&](auto done) { env.api.GetGroupInfo(room, done); }).success);
}

/// 用户目录覆盖身份校验、字段最小化、原始条数翻页和错误响应。
void TestUserDirectory()
{
    TestEnv env;
    if (!env.Start())
        return;
    auto directory = [&](int offset) {
        auto state = std::make_shared<WaitState<RocketChatClientApi::MemberPage>>();
        const auto event = MakeWaitEvent();
        env.api.UserDirectory(offset, MakeRecorder(state, event));
        return WaitOutcome(state, event, "users.list");
    };
    TEST_ASSERT(!directory(0).success);
    TEST_ASSERT(DoLogin(env.api, "tester", "secret").status == LoginStatus::Success);
    auto first = directory(0);
    TEST_ASSERT(first.success && first.more && first.nextOffset == 50 && first.total == 55);
    TEST_ASSERT(first.users.size() == 49 && first.users.front().userId == "U0");
    TEST_ASSERT(first.users.back().username == "user49");
    auto last = directory(first.nextOffset);
    TEST_ASSERT(last.success && !last.more && last.nextOffset == 55 && last.users.size() == 5);
    TEST_ASSERT(last.users.front().username == "user50");
    const auto empty = directory(55);
    TEST_ASSERT(empty.success && !empty.more && empty.users.empty());
    TEST_ASSERT(!directory(-1).success && !directory(INT_MAX).success);
    env.server.ControlExpireToken();
    TEST_ASSERT(directory(0).success);
    for (const auto& response : std::vector<std::pair<int, std::string>>{
             {403, R"({"success":true,"users":[]})"},
             {200, R"({"success":false,"error":"denied","users":[]})"},
             {200, "not json"},
             {200, R"({"success":true,"users":{}})"},
             {200, R"({"success":true,"users":[],"total":10})"},
             {200, R"({"success":true,"users":[],"offset":50})"}})
    {
        env.server.ControlDirectoryResponse(response.first, response.second);
        const auto result = directory(0);
        TEST_ASSERT(!result.success && !result.error.empty());
    }
    auto users = nlohmann::json::array();
    for (int i = 0; i < 50; ++i)
        users.push_back({{"_id", "id" + std::to_string(i)}, {"username", "name" + std::to_string(i)}});
    env.server.ControlDirectoryResponse(200, nlohmann::json({{"success", true}, {"users", users}}).dump());
    const auto noTotal = directory(0);
    TEST_ASSERT(noTotal.success && noTotal.more && noTotal.nextOffset == 50 && noTotal.total == -1);
    env.server.ControlDirectoryResponse(200, R"({"success":true,"users":[]})");
    TEST_ASSERT(!directory(50).more);
    env.server.ControlSetPassword("changed");
    env.server.ControlExpireToken();
    const auto expired = directory(0);
    TEST_ASSERT(!expired.success && expired.sessionInvalid);
}

/// \brief GetMe：未登录拒绝、正常取回、令牌失效透明重登、重登失败标记会话失效。
void TestGetMe()
{
    TestEnv env;
    if (!env.Start())
        return;

    // 未登录：同步 NotLoggedIn（不发请求）
    {
        auto state = std::make_shared<WaitState<MeOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.GetMe(MakeRecorder(state, ev));
        const MeOutcome outcome = WaitOutcome(state, ev, "GetMe(未登录)");
        TEST_ASSERT_EQ(int(outcome.status), int(MeStatus::NotLoggedIn));
        TEST_ASSERT(!outcome.sessionInvalid);
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }

    // 登录后正常 GetMe
    const LoginOutcome login = DoLogin(env.api, "tester", "secret");
    TEST_ASSERT_EQ(int(login.status), int(LoginStatus::Success));

    const MeOutcome me = DoGetMe(env.api);
    TEST_ASSERT_EQ(int(me.status), int(MeStatus::Success));
    TEST_ASSERT(!me.sessionInvalid);
    TEST_ASSERT_EQ(me.httpStatusCode, 200);
    TEST_ASSERT_EQ(me.user.userId, std::string("U-tester"));
    TEST_ASSERT_EQ(me.user.username, std::string("tester"));
    TEST_ASSERT_EQ(me.user.displayName, std::string("测试用户"));
    TEST_ASSERT_EQ(me.user.avatarUrl, std::string("/avatar/tester"));

    {
        Channel room;
        room.type = Channel::TYPE_PRIVATE;
        room.roomId = "room + 1";
        auto members = std::make_shared<WaitState<RocketChatClientApi::MemberPage>>();
        const auto ready = MakeWaitEvent();
        env.api.Members(room, "小王&", 50, MakeRecorder(members, ready));
        const auto page = WaitOutcome(members, ready, "groups.members");
        TEST_ASSERT(page.success && page.more);
        TEST_ASSERT(page.nextOffset == 52);
        TEST_ASSERT(page.users.size() == 1 && page.users[0].username == "wang");
        for (bool accepted : {true, false})
        {
            auto status = std::make_shared<WaitState<RocketChatClientApi::Action>>();
            const auto event = MakeWaitEvent();
            env.api.SetStatus(accepted ? "busy" : "invalid", "会议中", MakeRecorder(status, event));
            TEST_ASSERT(WaitOutcome(status, event, "users.setStatus").success == accepted);
        }
    }

    // 令牌失效（服务端作废）→ GetMe 透明自动重登并重试成功
    const int loginHitsBefore = env.server.LoginHits();
    env.server.ControlExpireToken();
    const MeOutcome meAfterExpire = DoGetMe(env.api);
    TEST_ASSERT_EQ(int(meAfterExpire.status), int(MeStatus::Success));
    TEST_ASSERT(!meAfterExpire.sessionInvalid);
    TEST_ASSERT(env.api.IsLoggedIn());
    TEST_ASSERT_EQ(env.server.LoginHits(), loginHitsBefore + 1);     // 发生过一次自动重登
    TEST_ASSERT(env.api.GetSession().authToken != login.authToken);  // 令牌已更新

    // 重登失败（服务端改密 + 令牌失效）→ Unauthorized + sessionInvalid + 会话清除
    env.server.ControlSetPassword("changed-password");
    env.server.ControlExpireToken();
    const MeOutcome meAfterPwdChange = DoGetMe(env.api);
    TEST_ASSERT_EQ(int(meAfterPwdChange.status), int(MeStatus::Unauthorized));
    TEST_ASSERT(meAfterPwdChange.sessionInvalid);
    TEST_ASSERT(!env.api.IsLoggedIn());
    TEST_ASSERT(env.api.GetSession().authToken.empty());
    TEST_ASSERT(env.api.GetSession().username.empty());  // 凭据一并清除
}

/// \brief Logout：未登录、正常注销（服务器侧令牌失效）、重复注销、令牌先行失效。
void TestLogout()
{
    TestEnv env;
    if (!env.Start())
        return;

    // 未登录：同步 NotLoggedIn
    {
        auto state = std::make_shared<WaitState<LogoutOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.Logout(MakeRecorder(state, ev));
        const LogoutOutcome outcome = WaitOutcome(state, ev, "Logout(未登录)");
        TEST_ASSERT_EQ(int(outcome.status), int(LogoutStatus::NotLoggedIn));
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }

    // 正常注销
    const LoginOutcome login = DoLogin(env.api, "tester", "secret");
    TEST_ASSERT_EQ(int(login.status), int(LoginStatus::Success));
    TEST_ASSERT(env.server.IsTokenValid());

    const LogoutOutcome logout = DoLogout(env.api);
    TEST_ASSERT_EQ(int(logout.status), int(LogoutStatus::Success));
    TEST_ASSERT_EQ(logout.httpStatusCode, 200);
    TEST_ASSERT(!env.api.IsLoggedIn());
    const auto session = env.api.GetSession();
    TEST_ASSERT(session.userId.empty());
    TEST_ASSERT(session.authToken.empty());
    TEST_ASSERT(session.username.empty());
    TEST_ASSERT(!env.server.IsTokenValid());  // 服务器侧令牌已失效
    TEST_ASSERT_EQ(env.server.LogoutHits(), 1);

    // 重复注销：NotLoggedIn
    const LogoutOutcome logoutAgain = DoLogout(env.api);
    TEST_ASSERT_EQ(int(logoutAgain.status), int(LogoutStatus::NotLoggedIn));

    // 令牌先行失效（服务端作废）后 Logout：视为成功，本地会话清除
    DoLogin(env.api, "tester", "secret");
    env.server.ControlExpireToken();
    const LogoutOutcome logoutExpired = DoLogout(env.api);
    TEST_ASSERT_EQ(int(logoutExpired.status), int(LogoutStatus::Success));
    TEST_ASSERT(!env.api.IsLoggedIn());
}

/// \brief AuthedRequest：认证头封装、请求体透传、401 自动重登、重登失败、未登录拒绝。
void TestAuthedRequest()
{
    TestEnv env;
    if (!env.Start())
        return;

    // 未登录：拒绝（sessionInvalid，同步回调）
    {
        auto state = std::make_shared<WaitState<AuthedRequestOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.AuthedRequest("GET", "/ping", "", MakeRecorder(state, ev));
        const AuthedRequestOutcome outcome = WaitOutcome(state, ev, "AuthedRequest(未登录)");
        TEST_ASSERT(!outcome.success);
        TEST_ASSERT(outcome.sessionInvalid);
        TEST_ASSERT_EQ(outcome.response.statusCode, 401);
        TEST_ASSERT(!outcome.message.empty());
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }

    // 登录后正常请求
    const LoginOutcome login = DoLogin(env.api, "tester", "secret");
    TEST_ASSERT_EQ(int(login.status), int(LoginStatus::Success));

    // 认证头正确附加（服务器回显收到的 X-User-Id / X-Auth-Token）
    const AuthedRequestOutcome echoAuth = DoAuthed(env.api, "GET", "/echoauth", "");
    TEST_ASSERT(echoAuth.success);
    TEST_ASSERT_EQ(echoAuth.response.statusCode, 200);
    {
        nlohmann::json echoed = nlohmann::json::parse(echoAuth.response.body);
        TEST_ASSERT_EQ(echoed["userId"].get<std::string>(), login.userId);
        TEST_ASSERT_EQ(echoed["authToken"].get<std::string>(), login.authToken);
    }

    // 请求体透传（POST /echo 回显）
    const AuthedRequestOutcome echoBody = DoAuthed(env.api, "POST", "/echo", "{\"hello\":\"世界\"}");
    TEST_ASSERT(echoBody.success);
    TEST_ASSERT_EQ(echoBody.response.body, std::string("{\"hello\":\"世界\"}"));

    // 401 → 自动重登 → 重试成功
    const int loginHitsBefore = env.server.LoginHits();
    env.server.ControlExpireToken();
    const AuthedRequestOutcome afterExpire = DoAuthed(env.api, "GET", "/ping", "");
    TEST_ASSERT(afterExpire.success);
    TEST_ASSERT_EQ(afterExpire.response.statusCode, 200);
    TEST_ASSERT(!afterExpire.sessionInvalid);
    TEST_ASSERT_EQ(env.server.LoginHits(), loginHitsBefore + 1);     // 发生过一次自动重登
    TEST_ASSERT(env.api.GetSession().authToken != login.authToken);  // 令牌已更新

    // 401 → 重登失败（服务端改密）→ sessionInvalid + 会话清除
    env.server.ControlSetPassword("changed-password");
    env.server.ControlExpireToken();
    const AuthedRequestOutcome afterPwdChange = DoAuthed(env.api, "POST", "/ping", "{\"x\":1}");
    TEST_ASSERT(!afterPwdChange.success);
    TEST_ASSERT(afterPwdChange.sessionInvalid);
    TEST_ASSERT_EQ(afterPwdChange.response.statusCode, 401);
    TEST_ASSERT(!env.api.IsLoggedIn());
    TEST_ASSERT(env.api.GetSession().authToken.empty());

    // 重新登录（mock 密码已更改）后可继续正常工作
    const LoginOutcome relogin = DoLogin(env.api, "tester", "changed-password");
    TEST_ASSERT_EQ(int(relogin.status), int(LoginStatus::Success));
    const AuthedRequestOutcome ping = DoAuthed(env.api, "GET", "/ping", "");
    TEST_ASSERT(ping.success);

    // 非法参数：同步失败回调（apiPath 未以 '/' 开头）
    {
        auto state = std::make_shared<WaitState<AuthedRequestOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.AuthedRequest("GET", "ping-no-slash", "", MakeRecorder(state, ev));
        const AuthedRequestOutcome outcome = WaitOutcome(state, ev, "AuthedRequest(非法参数)");
        TEST_ASSERT(!outcome.success);
        TEST_ASSERT(!outcome.message.empty());
        TEST_ASSERT_EQ(int(outcome.response.result), int(HttpResult::Internal));
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }
}

// ---------------------------------------------------------------------------
// C1 测试用例：数据模型解析（纯函数）与频道/历史 API（mock 服务器）
// ---------------------------------------------------------------------------

/// \brief Channel::FromJson 宽容解析（验收标准"单元测试覆盖解析"）。
void TestChannelModelParsing()
{
    // 完整公开频道：全字段 + 未知字段（宽容）
    {
        const nlohmann::json j = nlohmann::json::parse(R"({
            "_id": "CH1", "t": "c", "name": "general", "fname": "General",
            "usernames": ["tester", "alice"], "alert": 3, "l": 1700000100,
            "ts": "2020-01-01T00:00:00.000Z", "msgs": 100,
            "unknownField": {"x": 1}
        })");
        const Channel ch = Channel::FromJson(j);
        TEST_ASSERT_EQ(ch.roomId, std::string("CH1"));
        TEST_ASSERT_EQ(ch.name, std::string("general"));
        TEST_ASSERT_EQ(ch.title, std::string("General"));
        TEST_ASSERT_EQ(int(ch.type), int(Channel::TYPE_PUBLIC));
        TEST_ASSERT_EQ(ch.unreadCount, 3);
        TEST_ASSERT_EQ(ch.lastMessageTsSec, 1700000100LL);
        TEST_ASSERT_EQ(ch.usernames.size(), size_t(2));
        TEST_ASSERT(ch.peerUsername.empty());
        TEST_ASSERT_EQ(ch.DisplayName(), std::string("General"));
    }

    // 私聊分组：fname 缺失 → title 空；DisplayName 回退 name
    {
        const nlohmann::json j =
            nlohmann::json::parse(R"({"_id": "GR1", "t": "p", "name": "secret-team", "alert": 2, "l": 1700000500})");
        const Channel ch = Channel::FromJson(j);
        TEST_ASSERT_EQ(int(ch.type), int(Channel::TYPE_PRIVATE));
        TEST_ASSERT(ch.title.empty());
        TEST_ASSERT_EQ(ch.DisplayName(), std::string("secret-team"));
        TEST_ASSERT_EQ(ch.unreadCount, 2);
    }

    // 私聊：username → peerUsername；alert 布尔 true → 1；l 为 ISO 字符串；
    // DisplayName 回退 "#对方用户名"
    {
        const nlohmann::json j = nlohmann::json::parse(
            R"({"_id": "DM1", "t": "d", "username": "alice", "alert": true,
                "l": "2023-12-23T12:00:00.000Z"})");
        const Channel ch = Channel::FromJson(j);
        TEST_ASSERT_EQ(int(ch.type), int(Channel::TYPE_DIRECT));
        TEST_ASSERT_EQ(ch.peerUsername, std::string("alice"));
        TEST_ASSERT_EQ(ch.unreadCount, 1);
        TEST_ASSERT_EQ(ch.lastMessageTsSec, 1703332800LL);  // 2023-12-23T12:00:00Z
        TEST_ASSERT_EQ(ch.DisplayName(), std::string("#alice"));
    }

    // 缺失/异常字段：未知 t → 'c'；alert false → 0；无 l → 回落 ts；负 alert → 0
    {
        const nlohmann::json j = nlohmann::json::parse(
            R"({"_id": "CH2", "t": "x", "name": "odd", "alert": false,
                "ts": 1699999999})");
        const Channel ch = Channel::FromJson(j);
        TEST_ASSERT_EQ(int(ch.type), int(Channel::TYPE_PUBLIC));
        TEST_ASSERT_EQ(ch.unreadCount, 0);
        TEST_ASSERT_EQ(ch.lastMessageTsSec, 1699999999LL);  // 回落 ts
    }
    {
        const nlohmann::json j =
            nlohmann::json::parse(R"({"_id": "CH3", "t": "c", "name": "neg", "alert": -5, "l": 1700000000})");
        TEST_ASSERT_EQ(Channel::FromJson(j).unreadCount, 0);
    }

    // 未知人数不能误报为零。房间名称保持原样，只有标题栏附加人数。
    {
        const auto room = Channel::FromJson({{"name", "摄影社"}, {"usersCount", 65}});
        TEST_ASSERT_EQ(room.memberCount, 65);
        TEST_ASSERT_EQ(room.DisplayName(), std::string("摄影社"));
        TEST_ASSERT_EQ(Channel::FromJson({{"usersCount", 0}}).memberCount, 0);
        TEST_ASSERT_EQ(Channel::FromJson({{"usersCount", -1}}).memberCount, -1);
        TEST_ASSERT_EQ(Channel::FromJson({{"usersCount", "3"}}).memberCount, -1);
        TEST_ASSERT_EQ(Channel::FromJson({{"usersCount", 4294967296LL}}).memberCount, -1);
        TEST_ASSERT_EQ(Channel::FromJson(nlohmann::json::object()).memberCount, -1);
    }

    // 只有当前账号已订阅的非加密房间可以显示摘要。撤回、房间错配等情况要清除旧值。
    {
        auto room = Channel::FromJson(
            nlohmann::json::parse(
                R"({"_id":"DM","t":"d","lm":1700000200,"lastMessage":{"ts":1700000100,"msg":"hello"}})"));
        TEST_ASSERT_EQ(room.lastMessageTsSec, 1700000200LL);
        TEST_ASSERT(room.lastPreview.empty());
        Message last = Message::FromJson(
            nlohmann::json::parse(
                R"({"rid":"DM","u":{"_id":"A","name":"Alice"},"file":{"name":"picture.jpg","description":"风景"}})"));
        room.SetLastPreview(last);
        TEST_ASSERT(room.lastPreview.empty());
        room.subscribed = true;
        room.SetLastPreview(last);
        TEST_ASSERT_EQ(room.lastPreview, std::string("[图片]风景"));
        room.encrypted = true;
        room.SetLastPreview(last);
        TEST_ASSERT(room.lastPreview.empty());
        room.encrypted = false;
        last.encrypted = true;
        room.SetLastPreview(last);
        TEST_ASSERT(room.lastPreview.empty());
        last.encrypted = false;
        last.removed = true;
        room.SetLastPreview(last);
        TEST_ASSERT(room.lastPreview.empty());
        last.removed = false;
        last.roomId = "elsewhere";
        room.SetLastPreview(last);
        TEST_ASSERT(room.lastPreview.empty());
        last.roomId = "DM";
        last.attachment.clear();
        last.text = std::string(239, 'a') + "完成";
        room.SetLastPreview(last);
        TEST_ASSERT_EQ(room.lastPreview, std::string(239, 'a') + "完");
    }

    // 非对象 / 空对象 → 空频道（roomId 为空）
    {
        TEST_ASSERT(Channel::FromJson(nlohmann::json(nullptr)).roomId.empty());
        TEST_ASSERT(Channel::FromJson(nlohmann::json(42)).roomId.empty());
        TEST_ASSERT(Channel::FromJson(nlohmann::json::object()).roomId.empty());
    }

    // DisplayName 兜底链：title → name → "#peer" → roomId
    {
        Channel ch;
        TEST_ASSERT(ch.DisplayName().empty());  // 全空 → 空串
        ch.roomId = "X1";
        TEST_ASSERT_EQ(ch.DisplayName(), std::string("X1"));
        ch.peerUsername = "bob";
        TEST_ASSERT_EQ(ch.DisplayName(), std::string("#bob"));  // peer 优先于 roomId
        ch.name = "chan";
        TEST_ASSERT_EQ(ch.DisplayName(), std::string("chan"));  // name 优先于 peer
        ch.title = "Chan";
        TEST_ASSERT_EQ(ch.DisplayName(), std::string("Chan"));  // title 最优先
    }
}

/// \brief Message::FromJson 宽容解析（验收标准"单元测试覆盖解析"）。
void TestMessageModelParsing()
{
    TEST_ASSERT(Message::FormatSize(0) == "0 B");
    TEST_ASSERT(Message::FormatSize(1023) == "1023 B");
    TEST_ASSERT(Message::FormatSize(1536) == "1.5 KB");
    TEST_ASSERT(Message::FormatSize(1048576) == "1 MB");
    TEST_ASSERT(Message::FormatSize(5ULL << 30) == "5 GB");
    const auto quoted = Message::FromJson(nlohmann::json::parse(R"json({
        "msg":"[ ](https://chat/channel/test?msg=Q1) @Alice https://example.test",
        "mentions":[{"username":"alice","name":"张三"}],
        "attachments":[{"message_link":"https://chat/channel/test?msg=Q1","author_name":"小明",
        "attachments":[{"image_url":"/file-upload/id/a.png","image_type":"image/png"}]}]
    })json"));
    TEST_ASSERT(quoted.quoteId == "Q1" && quoted.DisplayBody() == "@Alice https://example.test");
    TEST_ASSERT(
        quoted.MediaType() == Message::Media::Image && quoted.UploadPath("https://chat") == "/file-upload/id/a.png");
    TEST_ASSERT(quoted.WebLinks() == std::vector<std::string>{"https://example.test"});
    TEST_ASSERT(quoted.MentionNames() == std::vector<std::string>{"alice"});
    TEST_ASSERT(
        Message::DisplayMentions("@Alice，@alice.dev @alice @bob me@alice \x60@alice\x60", quoted.mentionNames) ==
        "@张三，@alice.dev @张三 @bob me@alice \x60@alice\x60");
    TEST_ASSERT(
        Message::DisplayMentions(
            "👋 @Alice，@Bob.dev a@alice.com \x60@alice\x60 /@alice @here\n> @alice", quoted.mentionNames,
            [](const std::string& token) { return "[" + token + "]"; }) ==
        "👋 [@张三]，[@Bob.dev] a@alice.com \x60@alice\x60 /@alice @here\n> @alice");
    TEST_ASSERT(quoted.text.find("[ ](") == 0);
    TEST_ASSERT(Message::FromJson({{"file", {{"size", 2048}}}}).fileSize == "2 KB");
    {
        nlohmann::json file = {{"_id", "F1"}, {"rid", "R1"}, {"name", "a b.mp4"}, {"type", "video/mp4"}};
        auto entry = RocketChatClientApi::FileEntry(file, "R1");
        TEST_ASSERT(entry.filePath == "/file-upload/F1/a%20b.mp4");
        TEST_ASSERT(entry.MediaType() == Message::Media::Video);
        TEST_ASSERT(RocketChatClientApi::FileEntry(file, "other").messageId.empty());
        file["_id"] = "../bad";
        TEST_ASSERT(RocketChatClientApi::FileEntry(file, "R1").messageId.empty());
    }
    {
        const auto source = nlohmann::json::parse(R"json({
            "msg":"[页面](https://example.test/a(b)) 和 http://intranet/a?b=1&c=2。file:///C:/test",
            "u":{"_id":"U1","statusText":"会议中"},
            "attachments":[{"author_name":"张三","message_link":"https://chat/group/dev?msg=Q","text":"原文"},
                           {"title":"clip.MP4","video_url":"/file-upload/F/clip.MP4?download=1"}]
        })json");
        auto message = Message::FromJson(source);
        TEST_ASSERT(message.sender.statusText == "会议中");
        TEST_ASSERT(message.quotedText == "张三 · 原文");
        TEST_ASSERT(message.attachment == "clip.MP4");
        TEST_ASSERT(message.MediaType() == Message::Media::Video);
        TEST_ASSERT(message.UploadPath("https://chat") == "/file-upload/F/clip.MP4");
        const auto links = message.WebLinks();
        TEST_ASSERT(links.size() == 2);
        if (links.size() == 2)
        {
            TEST_ASSERT(links[0] == "https://example.test/a(b)");
            TEST_ASSERT(links[1] == "http://intranet/a?b=1&c=2");
        }
        message.mime = "image/png";
        TEST_ASSERT(message.MediaType() == Message::Media::Image);
        message.filePath = "https://chat/rc/file-upload/id/photo.png";
        TEST_ASSERT(message.UploadPath("https://chat/rc") == "/file-upload/id/photo.png");
        for (auto path :
             {"https://chat.evil/file-upload/id/x", "//evil/x", "/file-upload/../../x", "/file-upload/id/%2e%2E/x",
              "/file-upload/id/%5c..", "/file-upload/%00"})
        {
            message.filePath = path;
            TEST_ASSERT(message.UploadPath("https://chat").empty());
        }
        message.text = "javascript:alert(1) file://server/x https://name@host/x";
        TEST_ASSERT(message.WebLinks().empty());
    }
    // 完整消息：全字段 + UTF-8 文本
    {
        const nlohmann::json j = nlohmann::json::parse(R"({
            "_id": "M1", "rid": "CH1", "msg": "你好，世界",
            "ts": "2024-01-01T00:00:00.000Z",
            "u": {"_id": "U1", "username": "alice", "name": "Alice"},
            "editedAt": "2024-01-02T00:00:00.000Z",
            "replies": [1, 2]
        })");
        const Message msg = Message::FromJson(j);
        TEST_ASSERT_EQ(msg.messageId, std::string("M1"));
        TEST_ASSERT_EQ(msg.roomId, std::string("CH1"));
        TEST_ASSERT_EQ(msg.text, std::string("你好，世界"));
        TEST_ASSERT_EQ(msg.timestampSec, 1704067200LL);
        TEST_ASSERT_EQ(msg.timestampMs, 1704067200000LL);
        TEST_ASSERT_EQ(msg.rawTimestamp, std::string("2024-01-01T00:00:00.000Z"));
        TEST_ASSERT_EQ(msg.sender.userId, std::string("U1"));
        TEST_ASSERT_EQ(msg.sender.displayName, std::string("Alice"));
        TEST_ASSERT(!msg.isSystem);
        TEST_ASSERT(msg.isEdited);
        TEST_ASSERT_EQ(msg.replyCount, 2);
    }

    // 系统消息：u 为 null → isSystem，sender 为空
    {
        const nlohmann::json j = nlohmann::json::parse(
            R"({"_id": "M2", "rid": "CH1", "msg": "alice 加入了频道", "ts": 1704067200, "u": null})");
        const Message msg = Message::FromJson(j);
        TEST_ASSERT(msg.isSystem);
        TEST_ASSERT(msg.sender.userId.empty());
        TEST_ASSERT(!msg.isEdited);
        TEST_ASSERT_EQ(msg.replyCount, 0);
        TEST_ASSERT_EQ(msg.timestampSec, 1704067200LL);
        TEST_ASSERT_EQ(msg.rawTimestamp, std::string("1704067200"));  // 数字 ts 的字符串形式
    }

    // editedAt 为空串 → 未编辑
    {
        const nlohmann::json j = nlohmann::json::parse(R"({"_id": "M3", "msg": "x", "ts": 1, "editedAt": ""})");
        TEST_ASSERT(!Message::FromJson(j).isEdited);
    }

    // 非对象 → 空消息
    {
        TEST_ASSERT(Message::FromJson(nlohmann::json(nullptr)).messageId.empty());
        TEST_ASSERT(Message::FromJson(nlohmann::json("str")).messageId.empty());
    }
}

void TestImageCaption()
{
    auto data = nlohmann::json::parse(R"({
        "_id":"photo1", "u":{"_id":"author"}, "msg":"请看原图",
        "file":{"name":"pic.png","type":"image/png"},
        "attachments":[
            {"message_link":"https://example.org/msg","text":"被引用的消息"},
            {"image_url":"/file-upload/id/pic.png","description":"第一行\n第二行"}
        ]
    })");
    auto m = Message::FromJson(data);
    TEST_ASSERT(m.MediaType() == Message::Media::Image);
    TEST_ASSERT_EQ(m.attachment, std::string("pic.png"));
    TEST_ASSERT_EQ(m.quotedText, std::string("被引用的消息"));
    TEST_ASSERT_EQ(m.text, std::string("请看原图"));
    TEST_ASSERT_EQ(m.Content(), std::string("请看原图\n第一行\n第二行"));
    data["msg"] = "";
    auto& image = data["attachments"][1];
    image["text"] = image["description"];
    TEST_ASSERT_EQ(Message::FromJson(data).Content(), std::string("第一行\n第二行"));
    image.erase("description");
    TEST_ASSERT_EQ(Message::FromJson(data).Content(), std::string("第一行\n第二行"));
    data["msg"] = image["text"];
    TEST_ASSERT(Message::FromJson(data).caption.empty());
    image.erase("image_url");
    image["description"] = "没有下载链接";
    TEST_ASSERT_EQ(Message::FromJson(data).caption, std::string("没有下载链接"));
    data["attachments"] = nullptr;
    data["file"]["description"] = "文件说明";
    TEST_ASSERT_EQ(Message::FromJson(data).caption, std::string("文件说明"));
    for (const auto type : {"rm", "e2e"})
    {
        data["t"] = type;
        TEST_ASSERT(Message::FromJson(data).caption.empty());
    }
}

void TestNotificationPayload()
{
    auto payload = nlohmann::json::parse(R"({
        "rid":"R", "_id":"M", "sender":{"_id":"alice-id","username":"alice"},
        "message":{"msg":"消息正文","mentions":[{"_id":"self"}]}
    })");
    auto m = Message::FromNotification(payload, "通知预览");
    TEST_ASSERT(m.roomId == "R" && m.messageId == "M");
    TEST_ASSERT(m.sender.userId == "alice-id" && m.sender.username == "alice");
    TEST_ASSERT(m.text == "消息正文" && m.Mentions("self", "me"));

    payload.erase("message");
    m = Message::FromNotification(payload, "@me 你好");
    TEST_ASSERT(m.sender.username == "alice" && !m.isSystem);
    TEST_ASSERT(m.text == "@me 你好" && m.Mentions("self", "me"));

    payload = nlohmann::json::parse(R"({
        "sender":{"_id":"bob-id"},
        "message":{"rid":"R2","_id":"M2","u":{"_id":"bob-id","username":"bob"}}
    })");
    m = Message::FromNotification(payload, "");
    TEST_ASSERT(m.roomId == "R2" && m.messageId == "M2");
    TEST_ASSERT(m.sender.userId == "bob-id" && m.sender.username == "bob");

    payload["sender"]["_id"] = "alice-id";
    m = Message::FromNotification(payload, "");
    TEST_ASSERT(m.sender.userId == "alice-id" && m.sender.username.empty());
    payload["sender"]["username"] = "alice";
    m = Message::FromNotification(payload, "");
    TEST_ASSERT(m.sender.userId == "alice-id" && m.sender.username == "alice");
    payload["sender"].erase("_id");
    m = Message::FromNotification(payload, "");
    TEST_ASSERT(m.sender.userId == "bob-id" && m.sender.username == "bob");
    payload["sender"] = nullptr;
    m = Message::FromNotification(payload, "");
    TEST_ASSERT(m.sender.userId == "bob-id" && m.sender.username == "bob");
    m = Message::FromNotification(nullptr, "@me");
    TEST_ASSERT(m.isSystem && m.sender.username.empty() && !m.Mentions("self", "me"));
}

void TestPersonalMentions()
{
    // ID 优先，避免用户改名后把其他人的消息当作个人提及。
    auto json = nlohmann::json::parse(R"({
        "u":{"_id":"other"}, "msg":"@ananwanan",
        "mentions":[null, {}, {"_id":"self","username":"oldname"}, {"username":"alice"}]
    })");
    auto m = Message::FromJson(json);
    TEST_ASSERT_EQ(m.mentions.size(), size_t(2));
    TEST_ASSERT(m.Mentions("self", "newname"));
    TEST_ASSERT(m.Mentions("alice-id", "Alice"));
    TEST_ASSERT(!m.Mentions("another-id", "oldname"));
    TEST_ASSERT(!m.Mentions("another-id", "ananwanan"));
    TEST_ASSERT(!m.Mentions("other", "alice"));
    TEST_ASSERT(!m.Mentions("", ""));
    json["mentions"] = nlohmann::json::array();
    m = Message::FromJson(json);
    for (const auto text :
         {"@ananwanan", "请 @AnanWanan，看下", "(@ananwanan)", "@ananwanan.", "> @ananwanan\n@ananwanan 你好",
          "`code` @ananwanan"})
    {
        m.text = text;
        TEST_ASSERT(m.Mentions("self", "ananwanan"));
    }
    for (const auto text :
         {"@ananwanan2", "@ananwanan.other", "@ananwanan-2", "@ananwanan_test", "me@ananwanan",
          "https://host/@ananwanan", "@@ananwanan", "\\@ananwanan", "> @ananwanan", "`@ananwanan`",
          "```txt\n@ananwanan\n```", "@all @here"})
    {
        m.text = text;
        TEST_ASSERT(!m.Mentions("self", "ananwanan"));
    }
    m.text = "@an.an-01 你好";
    TEST_ASSERT(m.Mentions("self", "an.an-01"));
    m.text.clear();
    m.caption = m.quotedText = "@ananwanan";
    TEST_ASSERT(!m.Mentions("self", "ananwanan"));
    for (const auto type : {"rm", "e2e"})
    {
        json["t"] = type;
        TEST_ASSERT(!Message::FromJson(json).Mentions("self", "ananwanan"));
    }
    json.erase("t");
    json.erase("u");
    TEST_ASSERT(!Message::FromJson(json).Mentions("self", "ananwanan"));

    TEST_ASSERT(Channel::FromJson({{"ls", {{"$date", 1700000000123LL}}}}).lastReadMs == 1700000000123LL);
    TEST_ASSERT(Channel::FromJson({{"ls", nullptr}}).lastReadMs == 0);
    const auto onlyMention = Channel::FromJson({{"userMentions", 2}, {"unread", 0}});
    TEST_ASSERT_EQ(onlyMention.userMentions, 2);
    TEST_ASSERT_EQ(onlyMention.unreadCount, 2);
    TEST_ASSERT(Channel::FromJson({{"groupMentions", 1}}).userMentions == 0);
    TEST_ASSERT(Channel::FromJson({{"userMentions", -1}}).userMentions == 0);
    TEST_ASSERT(Channel::FromJson({{"userMentions", "invalid"}}).userMentions == 0);

    TestEnv env;
    if (!env.Start())
        return;
    env.server.ControlEnableInbox();
    DoLogin(env.api, "tester", "secret");
    const auto inbox = DoGetChannelList(env.api);
    TEST_ASSERT(inbox.success && inbox.completeSubscriptions);
    TEST_ASSERT_EQ(inbox.channels.size(), size_t(1));
    if (!inbox.channels.empty())
    {
        const auto& room = inbox.channels.front();
        TEST_ASSERT(room.roomId == "R1" && room.lastMessageId == "M1");
        TEST_ASSERT(room.roomManager);
        TEST_ASSERT(room.lastMentionsSelf && room.lastSenderId == "other");
        TEST_ASSERT_EQ(room.lastMessageTsSec, 1700000100LL);
        TEST_ASSERT_EQ(room.lastPreview, std::string("小林：周五 见"));
        TEST_ASSERT_EQ(room.userMentions, 2);
        TEST_ASSERT_EQ(room.unreadCount, 5);
    }
}

/// \brief Rocket.Chat 时间戳解析（数字/ISO 字符串/时区偏移/非法值）。
void TestRocketTimestampParsing()
{
    // 已知常量：2024-01-01T00:00:00Z = 1704067200 秒
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("2024-01-01T00:00:00.000Z")), 1704067200000LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("2024-01-01T00:00:00Z")),
                   1704067200000LL);  // 无小数秒
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("1970-01-01T00:00:00.500Z")), 500LL);
    TEST_ASSERT_EQ(
        ParseRocketTimestampToEpochMs(nlohmann::json("1970-01-01T08:00:00+08:00")),
        0LL);  // 东八区零点 = Unix 纪元
    TEST_ASSERT_EQ(
        ParseRocketTimestampToEpochMs(nlohmann::json("1970-01-01T00:00:00-05:00")),
        18000000LL);  // 西五区 → +5h
    TEST_ASSERT_EQ(
        ParseRocketTimestampToEpochMs(nlohmann::json("2024-01-01T00:00:00")),
        1704067200000LL);  // 无时区后缀 → 视为 UTC

    // 数字形态：epoch 秒（×1000）/ 已是毫秒（原样）
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json(1704067200)), 1704067200000LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json(1704067200.123)), 1704067200123LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json(1704067200000LL)), 1704067200000LL);

    // 纯数字字符串 → 数字形态
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("1704067200")), 1704067200000LL);

    // 非法值 → 0
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json(nullptr)), 0LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json(0)), 0LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json(-1)), 0LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("not-a-date")), 0LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("2024-13-01T00:00:00Z")), 0LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("2024-01-32T00:00:00Z")), 0LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("2024-01-01T25:00:00Z")), 0LL);
    TEST_ASSERT_EQ(ParseRocketTimestampToEpochMs(nlohmann::json("2024-01-01T00:00:00XYZ")), 0LL);
}

/// \brief GetChannelList：未登录拒绝、三端点合并、排序、类型/未读/时间解析、回调线程。
void TestGetChannelList()
{
    TestEnv env;
    if (!env.Start())
        return;

    // 未登录：sessionInvalid（SendAuthed 合成 401，同步回调）
    {
        auto state = std::make_shared<WaitState<ChannelListOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.GetChannelList(MakeRecorder(state, ev));
        const ChannelListOutcome outcome = WaitOutcome(state, ev, "GetChannelList(未登录)");
        TEST_ASSERT(!outcome.success);
        TEST_ASSERT(outcome.sessionInvalid);
        TEST_ASSERT(outcome.channels.empty());
        TEST_ASSERT(!outcome.message.empty());
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }

    DoLogin(env.api, "tester", "secret");

    auto state = std::make_shared<WaitState<ChannelListOutcome>>();
    const HANDLE ev = MakeWaitEvent();
    env.api.GetChannelList(MakeRecorder(state, ev));
    const ChannelListOutcome outcome = WaitOutcome(state, ev, "GetChannelList");
    TEST_ASSERT(outcome.success);
    TEST_ASSERT(!outcome.sessionInvalid);
    TEST_ASSERT_EQ(outcome.message, std::string("OK"));

    // 合并 2 公开 + 2 私聊 + 1 私聊分组 = 5，按 DisplayName 升序：
    // "#alice" < "#bob" < "Dev Team" < "General" < "Secret Team"
    TEST_ASSERT_EQ(outcome.channels.size(), size_t(5));
    TEST_ASSERT_EQ(outcome.channels[0].DisplayName(), std::string("#alice"));
    TEST_ASSERT_EQ(outcome.channels[1].DisplayName(), std::string("#bob"));
    TEST_ASSERT_EQ(outcome.channels[2].DisplayName(), std::string("Dev Team"));
    TEST_ASSERT_EQ(outcome.channels[3].DisplayName(), std::string("General"));
    TEST_ASSERT_EQ(outcome.channels[4].DisplayName(), std::string("Secret Team"));

    // 按 roomId 查找并校验各字段解析
    auto findByRoom = [&outcome](const std::string& roomId) -> const Channel* {
        for (const Channel& ch : outcome.channels)
        {
            if (ch.roomId == roomId)
                return &ch;
        }
        return nullptr;
    };
    if (const Channel* gen = findByRoom("CH-GEN"))
    {
        TEST_ASSERT_EQ(int(gen->type), int(Channel::TYPE_PUBLIC));
        TEST_ASSERT_EQ(gen->unreadCount, 3);
        TEST_ASSERT_EQ(gen->lastMessageTsSec, 1700000100LL);
        TEST_ASSERT_EQ(gen->usernames.size(), size_t(2));
    }
    else
    {
        TEST_ASSERT(false);  // CH-GEN 缺失
    }
    if (const Channel* dev = findByRoom("CH-DEV"))
    {
        TEST_ASSERT_EQ(int(dev->type), int(Channel::TYPE_PUBLIC));
        TEST_ASSERT_EQ(dev->unreadCount, 1);  // alert 布尔 true → 1
    }
    else
    {
        TEST_ASSERT(false);
    }
    if (const Channel* alice = findByRoom("DM-ALICE"))
    {
        TEST_ASSERT_EQ(int(alice->type), int(Channel::TYPE_DIRECT));
        TEST_ASSERT_EQ(alice->peerUsername, std::string("alice"));
        TEST_ASSERT_EQ(alice->unreadCount, 0);
    }
    else
    {
        TEST_ASSERT(false);
    }
    if (const Channel* bob = findByRoom("DM-BOB"))
    {
        TEST_ASSERT_EQ(int(bob->type), int(Channel::TYPE_DIRECT));
        TEST_ASSERT_EQ(bob->unreadCount, 7);
    }
    else
    {
        TEST_ASSERT(false);
    }
    if (const Channel* secret = findByRoom("GR-SECRET"))
    {
        TEST_ASSERT_EQ(int(secret->type), int(Channel::TYPE_PRIVATE));
        TEST_ASSERT_EQ(secret->unreadCount, 2);
        TEST_ASSERT_EQ(secret->lastMessageTsSec, 1700000500LL);
    }
    else
    {
        TEST_ASSERT(false);
    }

    // 回调在工作线程触发（非调用线程）
    TEST_ASSERT(CallbackThreadOf(state) != ::GetCurrentThreadId());
}

/// \brief GetChannelList 失败路径：部分失败（部分成功）、全部失败、恢复。
void TestGetChannelListFailure()
{
    TestEnv env;
    if (!env.Start())
        return;
    DoLogin(env.api, "tester", "secret");

    // groups.list 失败 → 部分成功：4 个频道 + message 注明失败端点
    env.server.ControlSetRoomListFail("groups.list", true);
    const ChannelListOutcome partial = DoGetChannelList(env.api);
    TEST_ASSERT(partial.success);
    TEST_ASSERT(!partial.sessionInvalid);
    TEST_ASSERT_EQ(partial.channels.size(), size_t(4));
    TEST_ASSERT(partial.message.find("groups.list") != std::string::npos);

    // 三端点全部失败 → success=false，message 含全部端点
    env.server.ControlSetRoomListFail("channels.list", true);
    env.server.ControlSetRoomListFail("im.list", true);
    const ChannelListOutcome allFail = DoGetChannelList(env.api);
    TEST_ASSERT(!allFail.success);
    TEST_ASSERT(allFail.channels.empty());
    TEST_ASSERT(allFail.message.find("channels.list") != std::string::npos);
    TEST_ASSERT(allFail.message.find("im.list") != std::string::npos);
    TEST_ASSERT(allFail.message.find("groups.list") != std::string::npos);

    // 恢复后重新成功
    env.server.ControlSetRoomListFail("channels.list", false);
    env.server.ControlSetRoomListFail("im.list", false);
    env.server.ControlSetRoomListFail("groups.list", false);
    const ChannelListOutcome restored = DoGetChannelList(env.api);
    TEST_ASSERT(restored.success);
    TEST_ASSERT_EQ(restored.channels.size(), size_t(5));
}

/// \brief GetChannelHistory：端点选择、分页参数、百分号编码、消息解析、异常路径。
void TestGetChannelHistory()
{
    TestEnv env;
    if (!env.Start())
        return;

    // 未登录：sessionInvalid（同步回调）
    {
        Channel ch;
        ch.roomId = "CH-GEN";
        ch.type = Channel::TYPE_PUBLIC;
        auto state = std::make_shared<WaitState<ChannelHistoryOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.GetChannelHistory(ch, 0, 50, MakeRecorder(state, ev));
        const ChannelHistoryOutcome outcome = WaitOutcome(state, ev, "GetChannelHistory(未登录)");
        TEST_ASSERT(!outcome.success);
        TEST_ASSERT(outcome.sessionInvalid);
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
    }

    // roomId 为空：同步失败（不发请求）
    {
        Channel ch;
        auto state = std::make_shared<WaitState<ChannelHistoryOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.GetChannelHistory(ch, 0, 50, MakeRecorder(state, ev));
        const ChannelHistoryOutcome outcome = WaitOutcome(state, ev, "GetChannelHistory(空roomId)");
        TEST_ASSERT(!outcome.success);
        TEST_ASSERT(!outcome.sessionInvalid);
        TEST_ASSERT(outcome.message.find("roomId") != std::string::npos);
        TEST_ASSERT_EQ(CallbackThreadOf(state), ::GetCurrentThreadId());
        TEST_ASSERT_EQ(env.server.HistoryHits(), 0);  // 未发起任何请求
    }

    DoLogin(env.api, "tester", "secret");

    // 公开频道 → channels.history：消息解析 + 查询参数透传
    {
        Channel ch;
        ch.roomId = "CH-GEN";
        ch.type = Channel::TYPE_PUBLIC;
        const ChannelHistoryOutcome outcome = DoGetChannelHistory(env.api, ch, 1700000000, 3);
        TEST_ASSERT(outcome.success);
        TEST_ASSERT_EQ(outcome.httpStatusCode, 200);
        TEST_ASSERT_EQ(outcome.messages.size(), size_t(3));
        // 时间倒序（最新在前）与字段解析
        TEST_ASSERT_EQ(outcome.messages[0].messageId, std::string("M-CH-GEN-0"));
        TEST_ASSERT_EQ(outcome.messages[0].roomId, std::string("CH-GEN"));
        TEST_ASSERT_EQ(outcome.messages[0].text, std::string("消息 #0"));
        TEST_ASSERT_EQ(outcome.messages[0].timestampSec, 1700000000LL);
        TEST_ASSERT_EQ(outcome.messages[0].sender.username, std::string("tester"));
        TEST_ASSERT(!outcome.messages[0].isSystem);
        TEST_ASSERT_EQ(outcome.messages[0].replyCount, 2);
        TEST_ASSERT_EQ(outcome.messages[2].timestampSec, 1700000000LL - 120);
        // 查询参数：roomId/count/latest/inclusive
        const std::map<std::string, std::string> query = env.server.LastHistoryQuery();
        TEST_ASSERT_EQ(query.at("roomId"), std::string("CH-GEN"));
        TEST_ASSERT_EQ(query.at("count"), std::string("3"));
        TEST_ASSERT_EQ(query.at("latest"), std::string("2023-11-14T22:13:20.000Z"));
        TEST_ASSERT_EQ(query.at("inclusive"), std::string("true"));
    }

    // count 夹取：<=0 → 50（且不附带 latest）；>1000 → 1000
    // 注：LastHistoryQuery() 返回临时 map，须先拷贝到局部再 .at()
    // （直接对临时对象取子对象引用会悬空）
    {
        Channel ch;
        ch.roomId = "CH-GEN";
        ch.type = Channel::TYPE_PUBLIC;
        const ChannelHistoryOutcome zero = DoGetChannelHistory(env.api, ch, 0, 0);
        TEST_ASSERT(zero.success);
        const std::map<std::string, std::string> zeroQuery = env.server.LastHistoryQuery();
        TEST_ASSERT_EQ(zeroQuery.at("count"), std::string("50"));
        TEST_ASSERT(zeroQuery.count("latest") == 0);
        const ChannelHistoryOutcome big = DoGetChannelHistory(env.api, ch, 0, 5000);
        TEST_ASSERT(big.success);
        const std::map<std::string, std::string> bigQuery = env.server.LastHistoryQuery();
        TEST_ASSERT_EQ(bigQuery.at("count"), std::string("1000"));
    }

    // 私聊分组 → groups.history；私聊 → im.history（端点自动选择）
    {
        Channel p;
        p.roomId = "GR-SECRET";
        p.type = Channel::TYPE_PRIVATE;
        const ChannelHistoryOutcome outcome = DoGetChannelHistory(env.api, p, 0, 10);
        TEST_ASSERT(outcome.success);
        TEST_ASSERT_EQ(outcome.messages.size(), size_t(10));
        TEST_ASSERT_EQ(outcome.messages[0].roomId, std::string("GR-SECRET"));
    }
    {
        Channel d;
        d.roomId = "DM-ALICE";
        d.type = Channel::TYPE_DIRECT;
        const ChannelHistoryOutcome outcome = DoGetChannelHistory(env.api, d, 0, 10);
        TEST_ASSERT(outcome.success);
        TEST_ASSERT_EQ(outcome.messages.size(), size_t(10));
        TEST_ASSERT_EQ(outcome.messages[0].roomId, std::string("DM-ALICE"));
    }

    // roomId 百分号编码：含空格/特殊字符 → 服务器收到解码后的原值
    {
        Channel ch;
        ch.roomId = "ROOM X&Y";
        ch.type = Channel::TYPE_PUBLIC;
        const ChannelHistoryOutcome outcome = DoGetChannelHistory(env.api, ch, 0, 2);
        TEST_ASSERT(outcome.success);
        const std::map<std::string, std::string> query = env.server.LastHistoryQuery();
        TEST_ASSERT_EQ(query.at("roomId"), std::string("ROOM X&Y"));
        TEST_ASSERT_EQ(outcome.messages[0].roomId, std::string("ROOM X&Y"));
    }

    // 异常路径：500 / 非法 JSON / 业务错误
    {
        Channel ch;
        ch.roomId = "ROOM500";
        ch.type = Channel::TYPE_PUBLIC;
        const ChannelHistoryOutcome outcome = DoGetChannelHistory(env.api, ch, 0, 10);
        TEST_ASSERT(!outcome.success);
        TEST_ASSERT_EQ(outcome.httpStatusCode, 500);
        TEST_ASSERT(!outcome.message.empty());
    }
    {
        Channel ch;
        ch.roomId = "ROOMBAD";
        ch.type = Channel::TYPE_PUBLIC;
        const ChannelHistoryOutcome outcome = DoGetChannelHistory(env.api, ch, 0, 10);
        TEST_ASSERT(!outcome.success);
        TEST_ASSERT(outcome.message.find("JSON") != std::string::npos);
    }
    {
        Channel ch;
        ch.roomId = "ROOMERR";
        ch.type = Channel::TYPE_PUBLIC;
        const ChannelHistoryOutcome outcome = DoGetChannelHistory(env.api, ch, 0, 10);
        TEST_ASSERT(!outcome.success);
        TEST_ASSERT_EQ(outcome.httpStatusCode, 200);
        TEST_ASSERT(outcome.message.find("room-not-found") != std::string::npos);
    }

    // 回调在工作线程触发（非调用线程）
    {
        Channel ch;
        ch.roomId = "CH-GEN";
        ch.type = Channel::TYPE_PUBLIC;
        auto state = std::make_shared<WaitState<ChannelHistoryOutcome>>();
        const HANDLE ev = MakeWaitEvent();
        env.api.GetChannelHistory(ch, 0, 5, MakeRecorder(state, ev));
        WaitOutcome(state, ev, "GetChannelHistory(线程)");
        TEST_ASSERT(CallbackThreadOf(state) != ::GetCurrentThreadId());
    }
}

/// 消息定位必须取锚点两侧最近的消息，不能以最新一页冒充附近上下文。
void TestMessageContext()
{
    TestEnv env;
    TEST_ASSERT(env.Start());
    if (!env.error.empty())
        return;
    using Json = nlohmann::json;
    constexpr long long base = 1700000000123LL;
    const std::string id = "anchor + &/?中文";
    Channel room;
    room.roomId = "room + &/?中文";
    room.type = Channel::TYPE_PUBLIC;
    const auto message = [&](const std::string& key, long long time) {
        return Json(
            {{"_id", key},
             {"rid", room.roomId},
             {"msg", key + " text"},
             {"ts", RocketIsoUtc(time)},
             {"u", {{"_id", "U"}, {"username", "tester"}}}});
    };
    auto anchor = message(id, base);
    anchor["msg"] = "anchor original";
    const auto fixture = [&] {
        env.server.ControlContext(
            anchor,
            Json::array(
                {message("old-far", base - 10000), message("old-2", base - 2), message("old-1", base - 1), anchor,
                 message("new-1", base + 1), message("new-2", base + 2), message("new-far", base + 10000)}));
    };
    fixture();
    auto result = DoMessageContext(env.api, room, id, 2);
    TEST_ASSERT(!result.success && result.sessionInvalid && result.messages.empty());
    TEST_ASSERT(DoLogin(env.api, "tester", "secret").status == LoginStatus::Success);

    for (const auto type : {Channel::TYPE_PUBLIC, Channel::TYPE_PRIVATE, Channel::TYPE_DIRECT})
    {
        room.type = type;
        fixture();
        result = DoMessageContext(env.api, room, id, 2);
        TEST_ASSERT(result.success && result.messages.size() == 5);
        std::vector<std::string> ids;
        for (const auto& item : result.messages)
            ids.push_back(item.messageId);
        TEST_ASSERT((ids == std::vector<std::string>{"new-2", "new-1", id, "old-1", "old-2"}));
        const auto requests = env.server.ContextRequests();
        TEST_ASSERT_EQ(requests.size(), size_t(3));
        bool sawBefore = false, sawAfter = false;
        for (const auto& request : requests)
        {
            auto query = request.query;
            if (request.path == "/api/v1/chat.getMessage")
            {
                TEST_ASSERT_EQ(query["msgId"], id);
                TEST_ASSERT_EQ(query.size(), size_t(1));
                TEST_ASSERT(request.target.find(id) == std::string::npos);
                continue;
            }
            const auto expected =
                type == Channel::TYPE_PUBLIC ? "/api/v1/channels.messages"
                : type == Channel::TYPE_PRIVATE
                    ? "/api/v1/groups.messages"
                    : "/api/v1/im.messages";
            TEST_ASSERT_EQ(request.path, std::string(expected));
            TEST_ASSERT_EQ(query["roomId"], room.roomId);
            TEST_ASSERT_EQ(query["count"], std::string("2"));
            TEST_ASSERT_EQ(query["offset"], std::string("0"));
            const auto selector = Json::parse(query["query"], nullptr, false);
            const auto sort = Json::parse(query["sort"], nullptr, false);
            TEST_ASSERT(selector.is_object() && sort.is_object());
            if (!selector.is_object() || !sort.is_object())
                continue;
            const bool before = sort.value("ts", 0) == -1;
            sawBefore |= before;
            sawAfter |= sort.value("ts", 0) == 1;
            const Json expectedSelector = {
                {"ts", {{before ? "$lte" : "$gte", {{"$date", base}}}}},
                {"_id", {{"$ne", id}}},
                {"_hidden", {{"$ne", true}}},
                {"t", {{"$nin", {"rm", "e2e"}}}}};
            TEST_ASSERT(selector == expectedSelector);
            TEST_ASSERT(request.target.find(room.roomId) == std::string::npos);
        }
        TEST_ASSERT(sawBefore && sawAfter);
    }

    for (const auto count : {0, -3, 1000})
    {
        fixture();
        result = DoMessageContext(env.api, room, id, count);
        TEST_ASSERT(result.success);
        for (const auto& request : env.server.ContextRequests())
            if (request.path != "/api/v1/chat.getMessage")
            {
                auto query = request.query;
                TEST_ASSERT_EQ(query["count"], std::string(count <= 0 ? "20" : "100"));
            }
    }

    // 同毫秒的邻居会出现在两侧，去重后仍保留最初核实的完整锚点。
    auto tie1 = message("tie-1", base), tie2 = message("tie-2", base);
    env.server.ControlContext(anchor, Json::array({anchor, tie1, tie2}));
    result = DoMessageContext(env.api, room, id, 3);
    TEST_ASSERT(result.success && result.messages.size() == 3);
    auto staleAnchor = anchor;
    staleAnchor["msg"] = "do not replace anchor";
    env.server.ControlContextResponse(
        "before", 200, Json({{"success", true}, {"messages", Json::array({staleAnchor, tie1})}}).dump());
    env.server.ControlContextResponse(
        "after", 200, Json({{"success", true}, {"messages", Json::array({tie1, tie2})}}).dump());
    result = DoMessageContext(env.api, room, id, 3);
    TEST_ASSERT(result.success && result.messages.size() == 3);
    int anchors = 0;
    for (const auto& item : result.messages)
        if (item.messageId == id)
        {
            ++anchors;
            TEST_ASSERT_EQ(item.text, std::string("anchor original"));
        }
    TEST_ASSERT_EQ(anchors, 1);

    fixture();
    auto removed = message("removed", base - 1), encrypted = message("encrypted", base - 2);
    auto hidden = message("hidden", base - 3);
    removed["t"] = "rm";
    encrypted["t"] = "e2e";
    hidden["_hidden"] = true;
    env.server.ControlContextResponse(
        "before", 200, Json({{"success", true}, {"messages", Json::array({removed, encrypted, hidden})}}).dump());
    result = DoMessageContext(env.api, room, id, 10);
    TEST_ASSERT(result.success && result.messages.size() == 4);
    for (const auto& item : result.messages)
        TEST_ASSERT(item.messageId != "removed" && item.messageId != "encrypted" && item.messageId != "hidden");

    const auto expectFailure = [&](const std::string& stage, int status, const std::string& body) {
        fixture();
        env.server.ControlContextResponse(stage, status, body);
        const auto outcome = DoMessageContext(env.api, room, id, 2);
        TEST_ASSERT(!outcome.success && outcome.messages.empty());
        if (status == 403 || status == 500)
            TEST_ASSERT_EQ(outcome.httpStatusCode, status);
    };
    for (const std::string stage : {"anchor", "before", "after"})
    {
        expectFailure(stage, 403, R"({"success":false,"error":"not-allowed"})");
        expectFailure(stage, 500, R"({"success":false})");
        expectFailure(stage, 200, R"({"success":false,"error":"business-failure"})");
        expectFailure(stage, 200, "not-json");
        expectFailure(stage, 200, R"({"success":"true"})");
        expectFailure(stage, 200, R"({"success":true})");
        expectFailure(stage, 200, stage == "anchor" ? Json({{"message", anchor}}).dump() : R"({"messages":[]})");
    }
    expectFailure("anchor", 200, R"({"success":true,"message":null})");
    expectFailure("before", 200, R"({"success":true,"messages":{}})");
    expectFailure("after", 200, R"({"success":true,"messages":[{},{}]})");
    fixture();
    result = DoMessageContext(env.api, room, "missing", 2);
    TEST_ASSERT(!result.success && result.messages.empty());
    TEST_ASSERT_EQ(result.httpStatusCode, 404);

    for (const std::string field : {"rid", "_id", "ts", "removed", "encrypted", "_hidden"})
    {
        auto bad = anchor;
        if (field == "rid")
            bad[field] = "different-room";
        else if (field == "_id")
            bad[field] = "different-message";
        else if (field == "ts")
            bad[field] = "not-a-date";
        else if (field == "_hidden")
            bad[field] = true;
        else
            bad["t"] = field == "removed" ? "rm" : "e2e";
        expectFailure("anchor", 200, Json({{"success", true}, {"message", bad}}).dump());
    }
    for (const std::string stage : {"before", "after"})
    {
        const bool before = stage == "before";
        for (const std::string field : {"rid", "_id", "ts", "wrong-side", "anchor-time"})
        {
            auto bad = message("bad-neighbor", base + (before ? -1 : 1));
            if (field == "rid")
                bad[field] = "different-room";
            else if (field == "_id")
                bad[field] = "";
            else if (field == "ts")
                bad[field] = "bad-time";
            else if (field == "wrong-side")
                bad["ts"] = RocketIsoUtc(base + (before ? 1 : -1));
            else
                bad["_id"] = id;
            expectFailure(stage, 200, Json({{"success", true}, {"messages", Json::array({bad})}}).dump());
        }
        const auto excess = Json::array({message("a", base), message("b", base), message("c", base)});
        expectFailure(stage, 200, Json({{"success", true}, {"messages", excess}}).dump());
    }

    fixture();
    auto noRoom = room;
    noRoom.roomId.clear();
    TEST_ASSERT(!DoMessageContext(env.api, noRoom, id, 2).success);
    TEST_ASSERT(!DoMessageContext(env.api, room, "", 2).success);
    TEST_ASSERT(env.server.ContextRequests().empty());
    auto state = std::make_shared<WaitState<ChannelHistoryOutcome>>();
    const HANDLE event = MakeWaitEvent();
    env.api.MessageContext(room, id, 2, MakeRecorder(state, event));
    TEST_ASSERT(WaitOutcome(state, event, "MessageContext callback thread").success);
    TEST_ASSERT(CallbackThreadOf(state) != ::GetCurrentThreadId());

    fixture();
    env.server.ControlContextResponse("after", 401, R"({"success":false,"error":"logged-out"})");
    const auto beforeRefresh = env.api.GetSession().authToken;
    result = DoMessageContext(env.api, room, id, 2);
    // 业务端点在成功重登后仍拒绝请求，不等于整个会话失效；遵循 SendAuthed 的统一约定。
    TEST_ASSERT(!result.success && !result.sessionInvalid && result.messages.empty());
    TEST_ASSERT_EQ(result.httpStatusCode, 401);
    TEST_ASSERT(!result.message.empty());
    TEST_ASSERT(env.api.GetSession().loggedIn && env.api.GetSession().authToken != beforeRefresh);
    const auto rejectedRequests = env.server.ContextRequests();
    TEST_ASSERT_EQ(rejectedRequests.size(), size_t(4));
    if (rejectedRequests.size() == 4)
    {
        TEST_ASSERT(rejectedRequests[2].target == rejectedRequests[3].target);
        TEST_ASSERT(Json::parse(rejectedRequests[3].query.at("sort")).at("ts") == 1);
    }
    TEST_ASSERT(DoGetMe(env.api).status == MeStatus::Success);

    fixture();
    env.server.ControlContextResponse("after", 401, R"({"success":false,"error":"logged-out"})");
    env.server.ControlSetPassword("changed-password");
    result = DoMessageContext(env.api, room, id, 2);
    TEST_ASSERT(!result.success && result.sessionInvalid && result.messages.empty());
    TEST_ASSERT_EQ(result.httpStatusCode, 401);
    TEST_ASSERT_EQ(env.server.ContextRequests().size(), size_t(3));
    TEST_ASSERT(!env.api.GetSession().loggedIn);

    env.server.ControlSetPassword("secret");
    TEST_ASSERT(DoLogin(env.api, "tester", "secret").status == LoginStatus::Success);
    fixture();
    env.server.ControlExpireToken();
    env.server.ControlSetPassword("changed-password");
    result = DoMessageContext(env.api, room, id, 2);
    TEST_ASSERT(!result.success && result.sessionInvalid && result.messages.empty());
}

}  // namespace

/// 真实服务器验收套件（环境变量门控；定义于本文件后部，凭据绝不入库）
int RunLiveServerTests();

static void TestDdpSubscriptions()
{
    DdpSubscriptions state;
    state.Ready("rooms");
    TEST_ASSERT(!state.Online());
    state.Ready("alerts");
    TEST_ASSERT(state.Online());

    state.Select("messages1");
    TEST_ASSERT(!state.Online());
    state.Ready("messages1");
    TEST_ASSERT(state.Online());
    TEST_ASSERT(state.IsCurrent("messages1"));
    state.Select({});
    TEST_ASSERT(state.Online());
    TEST_ASSERT(!state.IsCurrent("messages1"));  // 正常退订的 nosub 不能触发重连。
    TEST_ASSERT(!state.IsCurrent(""));

    DdpSubscriptions reconnect;
    reconnect.Select("messages2");
    reconnect.Ready("alerts");
    reconnect.Ready("messages1");
    TEST_ASSERT(!reconnect.Online());
    reconnect.Ready("messages2");
    TEST_ASSERT(reconnect.Online());
    reconnect.Select({});
    TEST_ASSERT(reconnect.Online());
}

int RunApiTests()
{
    const int before = testutil::FailureCount();

    TestNormalizeServerUrl();
    TestSetServerUrlValidation();
    TestServerUrlChangeClearsSession();
    TestLoginSuccess();
    TestLoginBadCredentials();
    TestLoginNetworkError();
    TestLoginInvalidParameter();
    TestLoginServerErrorAndBadBody();
    TestLoginFailureKeepsSession();
    TestGetMe();
    TestGroupManagement();
    TestUserDirectory();
    TestLogout();
    TestAuthedRequest();
    // C1：数据模型解析 + 频道列表/历史 API
    TestChannelModelParsing();
    TestMessageModelParsing();
    TestImageCaption();
    TestNotificationPayload();
    TestPersonalMentions();
    TestDdpSubscriptions();
    TestRocketTimestampParsing();
    TestGetChannelList();
    TestGetChannelListFailure();
    TestGetChannelHistory();
    TestMessageContext();

    // 真实服务器验收（未设置 ROCKET_LIVE_URL 时自动跳过）
    const int liveFailures = RunLiveServerTests();

    return testutil::FailureCount() - before;
}

// ---------------------------------------------------------------------------
// 真实服务器验收（环境变量门控；凭据绝不入库，见文件头注释）
// ---------------------------------------------------------------------------

int RunLiveServerTests()
{
    const int before = testutil::FailureCount();

    const std::string serverUrl = GetEnvVar("ROCKET_LIVE_URL");
    if (serverUrl.empty())
    {
        std::printf("  （跳过：未设置环境变量 ROCKET_LIVE_URL，不执行真实服务器验收）\n");
        return 0;
    }
    const std::string username = GetEnvVar("ROCKET_LIVE_USER");
    const std::string password = GetEnvVar("ROCKET_LIVE_PASSWORD");
    if (username.empty() || password.empty())
    {
        std::printf("  （跳过：ROCKET_LIVE_URL 已设置，但 ROCKET_LIVE_USER/ROCKET_LIVE_PASSWORD 缺失）\n");
        return 0;
    }
    std::printf("  真实服务器：%s（user=%s）\n", serverUrl.c_str(), username.c_str());

    CHttpClient client;
    client.SetUseSystemProxy(false);
    client.SetDefaultTimeoutMs(15000);
    std::string error;
    if (!client.Initialize(&error))
    {
        std::printf("  HTTP 客户端初始化失败：%s\n", error.c_str());
        TEST_ASSERT(false);
        return testutil::FailureCount() - before;
    }
    RocketChatClientApi api(&client);

    // L1：设置服务器地址
    TEST_ASSERT(api.SetServerUrl(serverUrl, &error));
    std::printf("  [live] SetServerUrl → %s\n", api.GetServerUrl().c_str());

    // L2：登录成功（验收标准①）
    const LoginOutcome login = DoLogin(api, username, password);
    TEST_ASSERT_EQ(int(login.status), int(LoginStatus::Success));
    TEST_ASSERT(!login.userId.empty());
    TEST_ASSERT(!login.authToken.empty());
    TEST_ASSERT_EQ(login.user.username, username);
    TEST_ASSERT(api.IsLoggedIn());
    std::printf("  [live] 登录成功：userId=%s，name=%s\n", login.userId.c_str(), login.user.displayName.c_str());

    // L3：GetMe 校验凭据
    const MeOutcome me = DoGetMe(api);
    TEST_ASSERT_EQ(int(me.status), int(MeStatus::Success));
    TEST_ASSERT_EQ(me.user.userId, login.userId);
    TEST_ASSERT_EQ(me.user.username, username);

    // L4：AuthedRequest 封装（X-User-Id/X-Auth-Token 认证头）
    const AuthedRequestOutcome authed = DoAuthed(api, "GET", "/me", "");
    TEST_ASSERT(authed.success);
    TEST_ASSERT_EQ(authed.response.statusCode, 200);

    // L5：C1 频道列表（验收标准："能取到真实服务器的频道"）
    const ChannelListOutcome channelList = DoGetChannelList(api);
    TEST_ASSERT(channelList.success);
    TEST_ASSERT(!channelList.sessionInvalid);
    std::printf("  [live] 频道列表：%zu 个频道\n", channelList.channels.size());
    for (const Channel& ch : channelList.channels)
    {
        std::printf(
            "    [%c] %s（roomId=%s，未读=%d）\n", ch.type, ch.DisplayName().c_str(), ch.roomId.c_str(),
            ch.unreadCount);
    }

    // L6：C1 频道历史（验收标准："最近 50 条消息"；取首个频道）
    if (!channelList.channels.empty())
    {
        const ChannelHistoryOutcome history = DoGetChannelHistory(api, channelList.channels[0], 0, 50);
        TEST_ASSERT(history.success);
        TEST_ASSERT(history.messages.size() <= 50);
        std::printf(
            "  [live] 频道 %s 历史：%zu 条消息\n", channelList.channels[0].DisplayName().c_str(),
            history.messages.size());
        if (!history.messages.empty())
        {
            // 消息解析合理性：首条（最新）有 id 且时间戳有效；列表为时间倒序
            TEST_ASSERT(!history.messages[0].messageId.empty());
            TEST_ASSERT(history.messages[0].timestampMs > 0);
            for (size_t i = 1; i < history.messages.size(); ++i)
            {
                TEST_ASSERT(history.messages[i - 1].timestampMs >= history.messages[i].timestampMs);
            }
        }
    }
    else
    {
        std::printf("  [live] （服务器无频道，跳过历史检查）\n");
    }

    // L7：错误密码（验收标准②）：BadCredentials，且已有会话不被破坏
    const std::string tokenBefore = api.GetSession().authToken;
    const LoginOutcome wrongPwd = DoLogin(api, username, password + "_wrong_");
    TEST_ASSERT_EQ(int(wrongPwd.status), int(LoginStatus::BadCredentials));
    TEST_ASSERT_EQ(wrongPwd.httpStatusCode, 401);
    TEST_ASSERT(api.IsLoggedIn());
    TEST_ASSERT_EQ(api.GetSession().authToken, tokenBefore);

    // L8：注销
    const LogoutOutcome logout = DoLogout(api);
    TEST_ASSERT_EQ(int(logout.status), int(LogoutStatus::Success));
    TEST_ASSERT(!api.IsLoggedIn());

    // L9：未登录 GetMe
    const MeOutcome meAfterLogout = DoGetMe(api);
    TEST_ASSERT_EQ(int(meAfterLogout.status), int(MeStatus::NotLoggedIn));

    // L10：地址错误（验收标准③）：NetworkError
    TEST_ASSERT(api.SetServerUrl("http://127.0.0.1:1", &error));
    const LoginOutcome unreachable = DoLogin(api, username, password);
    TEST_ASSERT_EQ(int(unreachable.status), int(LoginStatus::NetworkError));
    std::printf("  [live] 地址错误 → NetworkError（%s）\n", unreachable.message.c_str());

    client.Shutdown();
    std::printf("  [live] 真实服务器验收完成\n");
    return testutil::FailureCount() - before;
}
