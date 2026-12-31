// RocketChatClientApi 实现：Rocket.Chat REST 登录/会话/频道 API 封装（里程碑 B1 + C1）。
//
// 设计说明（与头文件类注释一致）：
// - 基于 CHttpClient（A4）：请求入队即返回，回调在工作线程触发；本类所有回调
//   路径都不持有内部锁（与 CHttpClient 契约一致，回调内可安全再调用本类方法）；
// - 401 自动重登：SendAuthedOnce 收到 401 时，以内存凭据静默重登一次（PerformLogin），
//   成功后以新令牌重试原请求一次（重试不再重登，防死循环）；重登失败清除本地会话
//   并回调 sessionInvalid=true（B3 据此回登录框）；
// - 会话状态（serverUrl/userId/authToken/username/password）由 m_mutex 保护，
//   仅存内存；密码与 authToken 绝不写入日志（AGENTS.md 安全条款）；
// - 登录请求体经 nlohmann/json 序列化（引号/反斜杠/UTF-8 安全）；响应解析对
//   未知字段宽容（docs/01-开发步骤.md 风险表：6.x/7.x 字段差异）；
// - C1 频道/历史接口（GetChannelList/GetChannelHistory/FetchRoomList）基于
//   SendAuthed 实现：认证、401 自动重登、入队失败语义全部复用 B1 机制；
//   数据解析委托 core/model（Channel::FromJson/Message::FromJson）。

#include "RocketChatClientApi.h"

#include "core/util/CLogger.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <climits>
#include <exception>
#include <stdexcept>
#include <map>
#include <set>
#include "core/model/Timestamp.h"

namespace
{

/// \brief 去除首尾空白（空格/制表符/CR/LF）
std::string TrimWhitespace(const std::string& text)
{
    const char* ws = " \t\r\n";
    const size_t begin = text.find_first_not_of(ws);
    if (begin == std::string::npos)
    {
        return std::string();
    }
    const size_t end = text.find_last_not_of(ws);
    return text.substr(begin, end - begin + 1);
}

/// \brief ASCII 小写（仅用于协议前缀比较）
std::string ToLowerAscii(const std::string& text)
{
    std::string result = text;
    for (char& c : result)
    {
        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    }
    return result;
}

/// \brief 宽容地从服务器响应体提取错误描述（message 或 error 字段）；
///        解析失败/字段缺失/类型不符时返回空串。
std::string ExtractServerMessage(const std::string& body)
{
    if (body.empty())
    {
        return std::string();
    }
    try
    {
        const nlohmann::json j = nlohmann::json::parse(body);
        if (j.is_object())
        {
            auto messageIt = j.find("message");
            if (messageIt != j.end() && messageIt->is_string())
            {
                return messageIt->get<std::string>();
            }
            auto errorIt = j.find("error");
            if (errorIt != j.end() && errorIt->is_string())
            {
                return errorIt->get<std::string>();
            }
        }
    }
    catch (const std::exception&)
    {
        // 非 JSON 响应：静默返回空串（调用方已有状态码可用）
    }
    return std::string();
}

/// \brief 业务成败判定（C1 列表/历史接口共用）：status == "error" 或
///        success == false 视为业务失败。字段缺失时不算失败（宽容：部分
///        端点不返回这两个字段，以"是否含数据数组"兜底判断）。
bool IsApiBusinessError(const nlohmann::json& j)
{
    if (!j.is_object())
    {
        return false;
    }
    const auto statusIt = j.find("status");
    if (statusIt != j.end() && statusIt->is_string() && statusIt->get<std::string>() == "error")
    {
        return true;
    }
    const auto successIt = j.find("success");
    if (successIt != j.end() && successIt->is_boolean() && !successIt->get<bool>())
    {
        return true;
    }
    return false;
}

/// \brief 查询参数值百分号编码（仅保留 RFC 3986 非保留字符 A-Za-z0-9-_.~，
///        其余按 %XX 编码；C1 历史接口的 roomId 等参数用）。
std::string UrlEncodeQueryComponent(const std::string& text)
{
    static const char kHexDigits[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(text.size());
    for (const unsigned char c : text)
    {
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~';
        if (unreserved)
        {
            result += static_cast<char>(c);
        }
        else
        {
            result += '%';
            result += kHexDigits[c >> 4];
            result += kHexDigits[c & 0x0F];
        }
    }
    return result;
}

/// \brief 组装认证请求头（X-User-Id / X-Auth-Token，docs/01 §1.1 认证头约定）
HttpHeaders MakeAuthHeaders(const std::string& userId, const std::string& authToken)
{
    HttpHeaders headers;
    headers.emplace_back("X-User-Id", userId);
    headers.emplace_back("X-Auth-Token", authToken);
    return headers;
}

/// \brief 传输层失败的可读描述（含 WinHTTP/Win32 错误码）
std::string DescribeTransportFailure(const HttpResponse& response)
{
    std::string text = response.transportErrorText.empty() ? std::string("未知传输错误") : response.transportErrorText;
    if (response.transportErrorCode != 0)
    {
        text += "（错误码 " + std::to_string(response.transportErrorCode) + "）";
    }
    return text;
}

/// \brief 拼装带状态码与服务器描述的失败消息
std::string DescribeHttpStatus(int statusCode, const std::string& body)
{
    std::string message = "服务器返回状态码 " + std::to_string(statusCode);
    const std::string serverMessage = ExtractServerMessage(body);
    if (!serverMessage.empty())
    {
        message += "：" + serverMessage;
    }
    return message;
}

}  // namespace

// ---------------------------------------------------------------------------
// 构造 / 服务器地址
// ---------------------------------------------------------------------------

RocketChatClientApi::RocketChatClientApi(CHttpClient* httpClient) : m_httpClient(httpClient) {}

RocketChatClientApi::~RocketChatClientApi() = default;

std::string RocketChatClientApi::NormalizeServerUrl(const std::string& serverUrl)
{
    std::string trimmed = TrimWhitespace(serverUrl);
    if (trimmed.empty())
    {
        return std::string();
    }

    // 含 "://" 即视为已带协议前缀：http/https（任意大小写）原样保留，仅去尾部 '/'；
    // 其他协议（ftp:// 等）同样原样保留，由 SetServerUrl 统一拒绝。
    // 无协议前缀时补全 http://（内网部署多为明文 HTTP；B2 登录框可据此提示）。
    if (trimmed.find("://") == std::string::npos)
    {
        trimmed = "http://" + trimmed;
    }

    // 去掉尾部 '/'（端点统一按 base + "/api/v1/..." 拼接，避免双斜杠）
    while (!trimmed.empty() && trimmed.back() == '/')
    {
        trimmed.pop_back();
    }
    return trimmed;
}

bool RocketChatClientApi::SetServerUrl(const std::string& serverUrl, std::string* errorMessage)
{
    const std::string normalized = NormalizeServerUrl(serverUrl);

    // 校验：协议 http/https、主机名非空、不内嵌凭据、无重复协议分隔符、无内部空白
    std::string error;
    if (normalized.empty())
    {
        error = "服务器地址为空";
    }
    else
    {
        const size_t schemeEnd = normalized.find("://");
        const std::string scheme = (schemeEnd == std::string::npos) ? std::string() : normalized.substr(0, schemeEnd);
        // 协议名大小写不敏感（URL 规范）：统一转小写后比较
        const std::string loweredScheme = ToLowerAscii(scheme);
        if (loweredScheme != "http" && loweredScheme != "https")
        {
            error = "仅支持 http/https 协议";
        }
        else
        {
            const std::string authoritySource = normalized.substr(schemeEnd + 3);
            const size_t pathStart = authoritySource.find('/');
            const std::string authority =
                (pathStart == std::string::npos) ? authoritySource : authoritySource.substr(0, pathStart);
            if (authority.empty())
            {
                error = "服务器地址缺少主机名";
            }
            else if (authority.find('@') != std::string::npos)
            {
                error = "服务器地址不得内嵌用户名/密码";
            }
            else if (authority.find("://") != std::string::npos)
            {
                error = "服务器地址格式非法";
            }
            else if (normalized.find_first_of("?#\\") != std::string::npos)
            {
                error = "请填写服务器根地址，不能包含查询串、反斜线或片段";
            }
            else if (normalized.find_first_of(" \t\r\n") != std::string::npos)
            {
                error = "服务器地址不得包含空白字符";
            }
        }
    }

    if (!error.empty())
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = error;
        }
        CLogger::Instance().Warn("服务器地址设置被拒绝：" + error);
        return false;
    }

    if (errorMessage != nullptr)
    {
        errorMessage->clear();  // 成功时清空输出参数（避免残留上次的失败原因）
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_serverUrl != normalized)
        {
            // 切换服务器使原会话失效（令牌与服务器绑定；凭据一并清除）
            ClearSessionLocked();
        }
        m_serverUrl = normalized;
    }
    CLogger::Instance().Info("服务器地址已设置：" + normalized);
    return true;
}

std::string RocketChatClientApi::GetServerUrl() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_serverUrl;
}

// ---------------------------------------------------------------------------
// 会话状态
// ---------------------------------------------------------------------------

void RocketChatClientApi::ClearSessionLocked()
{
    m_userId.clear();
    m_authToken.clear();
    m_username.clear();
    m_password.clear();  // 重登凭据一并清除（会话已失效，无继续保留的必要）
    m_loggedIn = false;
}

bool RocketChatClientApi::IsLoggedIn() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_loggedIn;
}

RocketChatClientApi::SessionInfo RocketChatClientApi::GetSession() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    SessionInfo info;
    info.loggedIn = m_loggedIn;
    info.serverUrl = m_serverUrl;
    info.userId = m_userId;
    info.authToken = m_authToken;
    info.username = m_username;
    return info;
}

// ---------------------------------------------------------------------------
// Login
// ---------------------------------------------------------------------------

void RocketChatClientApi::Login(const std::string& username, const std::string& password, LoginCallback callback)
{
    if (!callback)
    {
        CLogger::Instance().Warn("Login：回调为空，调用被忽略");
        return;
    }

    // 快照调用时刻的服务器地址（之后 SetServerUrl 的变更不影响本次请求）
    std::string serverUrl;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        serverUrl = m_serverUrl;
    }

    // 参数校验：失败以同步回调投递（线程约定见类注释）
    if (serverUrl.empty())
    {
        LoginOutcome outcome;
        outcome.status = LoginStatus::InvalidParameter;
        outcome.message = "未设置服务器地址，请先调用 SetServerUrl";
        callback(outcome);
        return;
    }
    const std::string trimmedUsername = TrimWhitespace(username);
    if (trimmedUsername.empty() || password.empty())
    {
        LoginOutcome outcome;
        outcome.status = LoginStatus::InvalidParameter;
        outcome.message = "用户名或密码为空";
        callback(outcome);
        return;
    }

    PerformLogin(serverUrl, trimmedUsername, password, /*isRelogin=*/false, callback);
}

void RocketChatClientApi::PerformLogin(
    const std::string& serverUrl,
    const std::string& username,
    const std::string& password,
    bool isRelogin,
    const std::function<void(const LoginOutcome&)>& done)
{
    // 请求体序列化（nlohmann/json：引号、反斜杠、UTF-8 安全；密码只出现在请求体，绝不落日志）
    nlohmann::json bodyJson;
    bodyJson["user"] = username;
    bodyJson["password"] = password;
    const std::string body = bodyJson.dump();

    const std::string url = serverUrl + "/api/v1/login";
    CLogger::Instance().Info(std::string("登录请求已发送（user=") + username + (isRelogin ? "；自动重登）" : "）"));

    const uint64_t requestId =
        m_httpClient->Post(url, body, [this, username, password, isRelogin, done](const HttpResponse& response) {
            // 会话写入与否由 ProcessLoginResponse 依响应结果决定（失败不破坏已有会话）
            const LoginOutcome outcome = ProcessLoginResponse(response, username, password, isRelogin);
            if (done)
            {
                done(outcome);
            }
        });

    if (requestId == 0)
    {
        // 入队失败（未初始化/正在关闭/队列满）：不会再有回调，就地同步投递失败
        LoginOutcome outcome;
        outcome.status = LoginStatus::NetworkError;
        outcome.message = "请求入队失败（HTTP 客户端未初始化、正在关闭或队列已满）";
        CLogger::Instance().Error("登录请求入队失败：" + outcome.message);
        if (done)
        {
            done(outcome);
        }
    }
}

LoginOutcome RocketChatClientApi::ProcessLoginResponse(
    const HttpResponse& response,
    const std::string& username,
    const std::string& password,
    bool isRelogin)
{
    LoginOutcome outcome;
    outcome.httpStatusCode = (response.result == HttpResult::Ok) ? response.statusCode : 0;

    // 传输层失败（地址错误/不可达/超时等）：不改变已有会话
    if (response.result != HttpResult::Ok)
    {
        outcome.status = LoginStatus::NetworkError;
        outcome.message = "网络请求失败：" + DescribeTransportFailure(response);
        CLogger::Instance().Warn("登录失败（网络）：" + outcome.message);
        return outcome;
    }

    // 401：用户名或密码错误（对真实服务器实测：{"status":"error","message":"Unauthorized"}）
    if (response.statusCode == 401)
    {
        outcome.status = LoginStatus::BadCredentials;
        outcome.message = "用户名或密码错误";
        CLogger::Instance().Warn("登录失败：用户名或密码错误");
        return outcome;
    }

    // 其他非 2xx：服务器错误（不改变已有会话）
    if (response.statusCode < 200 || response.statusCode >= 300)
    {
        outcome.status = LoginStatus::ServerError;
        outcome.message = DescribeHttpStatus(response.statusCode, response.body);
        CLogger::Instance().Warn("登录响应未成功");
        return outcome;
    }

    // 2xx：解析响应体 {"status":"success","data":{"userId","authToken","me"}}
    nlohmann::json j;
    try
    {
        j = nlohmann::json::parse(response.body);
    }
    catch (const std::exception&)
    {
        outcome.status = LoginStatus::ServerError;
        outcome.message = "服务器响应非法（不是有效 JSON）";
        CLogger::Instance().Error("登录失败：响应不是有效 JSON");
        return outcome;
    }

    // 业务成败：status == "success"（部分版本/端点亦可能用布尔 success 字段，宽容兼容）
    bool apiSuccess = false;
    if (j.is_object())
    {
        const auto statusIt = j.find("status");
        if (statusIt != j.end() && statusIt->is_string() && statusIt->get<std::string>() == "success")
        {
            apiSuccess = true;
        }
        const auto successIt = j.find("success");
        if (successIt != j.end() && successIt->is_boolean() && successIt->get<bool>())
        {
            apiSuccess = true;
        }
    }
    if (!apiSuccess)
    {
        outcome.status = LoginStatus::ServerError;
        outcome.message = "登录未成功";
        const std::string serverMessage = ExtractServerMessage(response.body);
        if (!serverMessage.empty())
        {
            outcome.message += "：" + serverMessage;
        }
        CLogger::Instance().Warn("登录响应未成功");
        return outcome;
    }

    // data.userId / data.authToken 必须为非空字符串
    std::string userId;
    std::string authToken;
    const auto dataIt = j.find("data");
    if (dataIt != j.end() && dataIt->is_object())
    {
        const auto userIdIt = dataIt->find("userId");
        if (userIdIt != dataIt->end() && userIdIt->is_string())
        {
            userId = userIdIt->get<std::string>();
        }
        const auto authTokenIt = dataIt->find("authToken");
        if (authTokenIt != dataIt->end() && authTokenIt->is_string())
        {
            authToken = authTokenIt->get<std::string>();
        }
    }
    if (userId.empty() || authToken.empty())
    {
        outcome.status = LoginStatus::ServerError;
        outcome.message = "登录响应缺少 userId/authToken 字段";
        CLogger::Instance().Error("登录失败：" + outcome.message);
        return outcome;
    }

    // 成功：保存会话（覆盖旧会话）。凭据仅存内存，绝不落日志。
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_userId = userId;
        m_authToken = authToken;
        m_username = username;
        m_password = password;
        m_loggedIn = true;
    }
    outcome.status = LoginStatus::Success;
    outcome.userId = userId;
    outcome.authToken = authToken;
    outcome.message = "登录成功";
    if (dataIt != j.end() && dataIt->is_object())
    {
        const auto meIt = dataIt->find("me");
        if (meIt != dataIt->end())
        {
            outcome.user = User::FromJson(*meIt);
        }
    }
    CLogger::Instance().Info("登录成功（user=" + username + "，userId=" + userId + (isRelogin ? "；自动重登）" : "）"));
    return outcome;
}

// ---------------------------------------------------------------------------
// Logout
// ---------------------------------------------------------------------------

void RocketChatClientApi::Logout(LogoutCallback callback)
{
    if (!callback)
    {
        CLogger::Instance().Warn("Logout：回调为空，调用被忽略");
        return;
    }

    std::string serverUrl;
    std::string userId;
    std::string authToken;
    std::string username;
    bool loggedIn;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        loggedIn = m_loggedIn;
        serverUrl = m_serverUrl;
        userId = m_userId;
        authToken = m_authToken;
        username = m_username;
    }

    if (!loggedIn)
    {
        LogoutOutcome outcome;
        outcome.status = LogoutStatus::NotLoggedIn;
        outcome.message = "未登录，无需注销";
        callback(outcome);  // 同步回调（未发起网络请求）
        return;
    }

    HttpRequest request;
    request.method = "POST";
    request.url = serverUrl + "/api/v1/logout";
    request.headers = MakeAuthHeaders(userId, authToken);

    CLogger::Instance().Info("注销请求已发送（user=" + username + "）");

    const uint64_t requestId = m_httpClient->Request(request, [this, callback](const HttpResponse& response) {
        // 尽力而为注销：无论服务器结果如何都清除本地会话
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ClearSessionLocked();
        }

        LogoutOutcome outcome;
        outcome.httpStatusCode = (response.result == HttpResult::Ok) ? response.statusCode : 0;
        if (response.result != HttpResult::Ok)
        {
            outcome.status = LogoutStatus::Failed;
            outcome.message = "网络请求失败：" + DescribeTransportFailure(response) + "；本地会话已清除";
            CLogger::Instance().Warn("注销失败（网络）：" + outcome.message);
        }
        else if (response.statusCode >= 200 && response.statusCode < 300)
        {
            outcome.status = LogoutStatus::Success;
            outcome.message = "已注销";
            CLogger::Instance().Info("注销成功");
        }
        else if (response.statusCode == 401)
        {
            // 令牌已先行失效：服务器侧本就已注销，视为成功（本地会话同样已清除）
            outcome.status = LogoutStatus::Success;
            outcome.message = "登录状态已先行失效，本地会话已清除";
            CLogger::Instance().Info("注销：登录状态已先行失效，本地会话已清除");
        }
        else
        {
            outcome.status = LogoutStatus::Failed;
            outcome.message = DescribeHttpStatus(response.statusCode, response.body) + "；本地会话已清除";
            CLogger::Instance().Warn("注销失败：" + outcome.message);
        }
        callback(outcome);
    });

    if (requestId == 0)
    {
        // 入队失败：不会再有回调，就地清除会话并同步投递失败
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ClearSessionLocked();
        }
        LogoutOutcome outcome;
        outcome.status = LogoutStatus::Failed;
        outcome.message = "请求入队失败（HTTP 客户端未初始化、正在关闭或队列已满）；本地会话已清除";
        CLogger::Instance().Error("注销请求入队失败：" + outcome.message);
        callback(outcome);
    }
}

// ---------------------------------------------------------------------------
// GetMe
// ---------------------------------------------------------------------------

void RocketChatClientApi::GetMe(MeCallback callback)
{
    if (!callback)
    {
        CLogger::Instance().Warn("GetMe：回调为空，调用被忽略");
        return;
    }

    if (!IsLoggedIn())
    {
        MeOutcome outcome;
        outcome.status = MeStatus::NotLoggedIn;
        outcome.message = "未登录";
        callback(outcome);  // 同步回调（未发起网络请求）
        return;
    }

    SendAuthed(
        "GET", "/me", std::string(),
        [callback](const HttpResponse& response, bool sessionInvalid, const std::string& message) {
            MeOutcome outcome;
            outcome.sessionInvalid = sessionInvalid;
            outcome.httpStatusCode = (response.result == HttpResult::Ok) ? response.statusCode : 0;

            if (response.result != HttpResult::Ok)
            {
                outcome.status = MeStatus::NetworkError;
                outcome.message = "网络请求失败：" + DescribeTransportFailure(response);
            }
            else if (response.statusCode == 401)
            {
                // 能到这里只可能是"401 且自动重登亦失败"（未登录已在上面拦截）
                outcome.status = MeStatus::Unauthorized;
                outcome.sessionInvalid = true;
                outcome.message = message.empty() ? "登录状态已失效" : message;
            }
            else if (response.statusCode >= 200 && response.statusCode < 300)
            {
                // /me 直接返回用户对象（实测）；对可能包裹在 data 中的版本宽容兼容
                nlohmann::json j;
                try
                {
                    j = nlohmann::json::parse(response.body);
                }
                catch (const std::exception&)
                {
                    outcome.status = MeStatus::ServerError;
                    outcome.message = "服务器响应非法（不是有效 JSON）";
                    callback(outcome);
                    return;
                }
                const nlohmann::json& userJson =
                    (j.is_object() && j.contains("data") && j["data"].is_object()) ? j["data"] : j;
                if (userJson.is_object() && !IsApiBusinessError(j))
                    outcome.user = User::FromJson(userJson);
                if (outcome.user.userId.empty())
                {
                    outcome.status = MeStatus::ServerError;
                    outcome.message = "服务器未返回有效的个人信息";
                }
                else
                {
                    outcome.status = MeStatus::Success;
                    outcome.message = "OK";
                }
            }
            else
            {
                outcome.status = MeStatus::ServerError;
                outcome.message = DescribeHttpStatus(response.statusCode, response.body);
            }
            callback(outcome);
        });
}

// ---------------------------------------------------------------------------
// AuthedRequest（带认证请求封装，C1 及后续里程碑的基础）
// ---------------------------------------------------------------------------

void RocketChatClientApi::AuthedRequest(
    const std::string& method,
    const std::string& apiPath,
    const std::string& body,
    AuthedRequestCallback callback)
{
    if (!callback)
    {
        CLogger::Instance().Warn("AuthedRequest：回调为空，调用被忽略");
        return;
    }
    if (method.empty() || apiPath.empty() || apiPath.front() != '/')
    {
        HttpResponse synthetic;
        synthetic.result = HttpResult::Internal;
        synthetic.transportErrorText = "请求参数非法";
        AuthedRequestOutcome outcome;
        outcome.response = synthetic;
        outcome.message = "请求参数非法：method 不得为空，apiPath 须以 '/' 开头";
        callback(outcome);  // 同步回调（未发起网络请求）
        return;
    }

    SendAuthed(
        method, apiPath, body,
        [callback](const HttpResponse& response, bool sessionInvalid, const std::string& message) {
            AuthedRequestOutcome outcome;
            outcome.response = response;
            outcome.sessionInvalid = sessionInvalid;
            outcome.message = message;
            outcome.success =
                (response.result == HttpResult::Ok && response.statusCode >= 200 && response.statusCode < 300);
            callback(outcome);
        });
}

void RocketChatClientApi::SendAuthed(
    const std::string& method,
    const std::string& apiPath,
    const std::string& body,
    const std::function<void(const HttpResponse&, bool, const std::string&)>& onResult)
{
    std::string serverUrl;
    std::string userId;
    std::string authToken;
    bool loggedIn;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        loggedIn = m_loggedIn;
        serverUrl = m_serverUrl;
        userId = m_userId;
        authToken = m_authToken;
    }

    if (!loggedIn || serverUrl.empty())
    {
        // 合成 401 响应：上层按"会话不可用"处理（sessionInvalid=true）
        HttpResponse synthetic;
        synthetic.result = HttpResult::Ok;
        synthetic.statusCode = 401;
        const std::string message = loggedIn ? "未设置服务器地址" : "未登录，无法发送带认证请求";
        CLogger::Instance().Warn("带认证请求被拒绝：" + message);
        onResult(synthetic, true, message);
        return;
    }

    SendAuthedOnce(method, serverUrl, apiPath, body, userId, authToken, onResult, /*allowRelogin=*/true);
}

void RocketChatClientApi::SendAuthedOnce(
    const std::string& method,
    const std::string& serverUrl,
    const std::string& apiPath,
    const std::string& body,
    const std::string& userId,
    const std::string& authToken,
    const std::function<void(const HttpResponse&, bool, const std::string&)>& onResult,
    bool allowRelogin)
{
    HttpRequest request;
    request.method = method;
    request.url = serverUrl + "/api/v1" + apiPath;
    request.body = body;
    request.headers = MakeAuthHeaders(userId, authToken);

    const uint64_t requestId = m_httpClient->Request(
        request, [this, method, apiPath, body, onResult, allowRelogin, serverUrl, userId,
                  authToken](const HttpResponse& response) {
            if (response.result == HttpResult::Ok && response.statusCode == 401 && allowRelogin)
            {
                // 同一批旧令牌请求只登录一次。不要把旧请求重放至另一个账号或服务器。
                auto retry =
                    [this, method, apiPath, body, onResult, serverUrl, userId, response](const LoginOutcome& r) {
                        const auto now = GetSession();
                        if (r.status != LoginStatus::Success || now.serverUrl != serverUrl || now.userId != userId ||
                            !now.loggedIn)
                        {
                            onResult(response, true, "登录状态已过期，请重新登录");
                            return;
                        }
                        SendAuthedOnce(method, serverUrl, apiPath, body, userId, now.authToken, onResult, false);
                    };
                std::string username, password;
                bool refreshed = false;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_serverUrl == serverUrl && userId == m_userId && m_loggedIn)
                    {
                        refreshed = m_authToken != authToken;
                        if (!refreshed && !m_password.empty())
                        {
                            m_refreshWaiters.emplace_back(retry);
                            if (m_refreshWaiters.size() > 1)
                                return;
                            username = m_username;
                            password = m_password;
                        }
                    }
                }
                if (refreshed)
                {
                    LoginOutcome r;
                    r.status = LoginStatus::Success;
                    retry(r);
                }
                else if (username.empty())
                    onResult(response, true, "会话已结束");
                else
                    PerformLogin(serverUrl, username, password, true, [this](const LoginOutcome& r) {
                        std::vector<LoginCallback> waiting;
                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            if (r.status != LoginStatus::Success)
                                ClearSessionLocked();
                            waiting.swap(m_refreshWaiters);
                        }
                        for (auto& fn : waiting)
                            fn(r);
                    });
                return;
            }

            // 非 401，或重登后的重试：投递最终结果
            const bool success =
                (response.result == HttpResult::Ok && response.statusCode >= 200 && response.statusCode < 300);
            std::string message;
            if (response.result != HttpResult::Ok)
            {
                message = "网络请求失败：" + DescribeTransportFailure(response);
            }
            else if (!success)
            {
                message = DescribeHttpStatus(response.statusCode, response.body);
            }
            const bool invalid = response.statusCode == 401 && apiPath == "/me";
            if (invalid)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_authToken == authToken)
                    ClearSessionLocked();
            }
            onResult(response, invalid, message);
        });

    if (requestId == 0)
    {
        // 入队失败：不会再有回调，就地同步投递失败（会话未失效）
        HttpResponse synthetic;
        synthetic.result = HttpResult::Internal;
        synthetic.transportErrorText = "请求入队失败（HTTP 客户端未初始化、正在关闭或队列已满）";
        CLogger::Instance().Error("带认证请求入队失败");
        onResult(synthetic, false, synthetic.transportErrorText);
    }
}

// ---------------------------------------------------------------------------
// C1：频道列表（channels.list / im.list / groups.list 拉取与合并）
// ---------------------------------------------------------------------------

void RocketChatClientApi::GetChannelList(ChannelListCallback callback)
{
    GetInbox(std::move(callback));
}

void RocketChatClientApi::GetLegacyLists(ChannelListCallback callback)
{
    if (!callback)
    {
        CLogger::Instance().Warn("GetChannelList：回调为空，调用被忽略");
        return;
    }

    // 聚合状态：三个列表端点各自完成后汇聚，最后一个完成者投递最终结果。
    // 以 shared_ptr 承载：即使某请求迟到（如超时），聚合对象仍存活，不会写已销毁内存。
    struct AggregateState
    {
        std::mutex mutex;
        int remaining = 3;                  ///< 尚未完成的端点数
        bool sessionInvalid = false;        ///< 任一端点报告会话失效
        bool anySuccess = false;            ///< 任一端点成功
        std::vector<Channel> channels;      ///< 成功端点的频道（追加合并）
        std::vector<std::string> failures;  ///< 失败端点描述（"端点: 原因"）
    };

    auto agg = std::make_shared<AggregateState>();

    static const char* kListEndpoints[] = {"/channels.list", "/im.list", "/groups.list"};
    for (const char* endpoint : kListEndpoints)
    {
        const std::string apiPath = endpoint;
        FetchRoomList(apiPath, [agg, callback, apiPath](const RoomListFetchResult& result) {
            {
                std::lock_guard<std::mutex> lock(agg->mutex);
                if (result.sessionInvalid)
                {
                    agg->sessionInvalid = true;
                }
                if (result.success)
                {
                    agg->anySuccess = true;
                    agg->channels.insert(agg->channels.end(), result.channels.begin(), result.channels.end());
                }
                else
                {
                    agg->failures.push_back(apiPath + "：" + result.message);
                }
                if (--agg->remaining > 0)
                    return;
            }

            // 三个端点全部完成：投递合并结果（恰好一次）
            ChannelListOutcome outcome;
            outcome.sessionInvalid = agg->sessionInvalid;
            if (outcome.sessionInvalid)
            {
                outcome.message = "登录状态已失效，无法获取频道列表";
                CLogger::Instance().Warn("GetChannelList：会话失效");
            }
            else if (!agg->anySuccess)
            {
                std::string message = "频道列表获取失败";
                for (const std::string& failure : agg->failures)
                {
                    message += "\n" + failure;
                }
                outcome.message = message;
                CLogger::Instance().Warn("GetChannelList：" + message);
            }
            else
            {
                outcome.success = true;
                outcome.channels = agg->channels;
                // 按 DisplayName 升序排序（ASCII 小写化比较；相同名按 roomId 保证稳定）
                auto lowerName = [](const Channel& channel) {
                    std::string name = channel.DisplayName();
                    for (char& c : name)
                    {
                        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
                    }
                    return name;
                };
                std::stable_sort(
                    outcome.channels.begin(), outcome.channels.end(), [&lowerName](const Channel& a, const Channel& b) {
                        const std::string nameA = lowerName(a);
                        const std::string nameB = lowerName(b);
                        if (nameA != nameB)
                        {
                            return nameA < nameB;
                        }
                        return a.roomId < b.roomId;
                    });
                if (!agg->failures.empty())
                {
                    std::string message = "部分列表获取失败";
                    for (const std::string& failure : agg->failures)
                    {
                        message += "\n" + failure;
                    }
                    outcome.message = message;
                    CLogger::Instance().Warn("GetChannelList：" + message);
                }
                else
                {
                    outcome.message = "OK";
                }
            }
            callback(outcome);
        });
    }
}

void RocketChatClientApi::FetchRoomList(
    const std::string& apiPath,
    const std::function<void(const RoomListFetchResult&)>& onResult)
{
    SendAuthed(
        "GET", apiPath, std::string(),
        [apiPath, onResult](const HttpResponse& response, bool sessionInvalid, const std::string& message) {
            RoomListFetchResult result;
            result.sessionInvalid = sessionInvalid;
            result.httpStatusCode = (response.result == HttpResult::Ok) ? response.statusCode : 0;

            if (response.result != HttpResult::Ok)
            {
                // 传输层失败（地址错误/不可达/超时等）
                result.message = "网络请求失败：" + DescribeTransportFailure(response);
            }
            else if (response.statusCode == 401)
            {
                // 能到这里只可能是"401 且自动重登亦失败"或"重登后重试仍 401"：
                // 会话确定不可用（B3 据此回登录框）
                result.sessionInvalid = sessionInvalid;
                result.message = message.empty() ? "登录状态已失效" : message;
            }
            else if (response.statusCode >= 200 && response.statusCode < 300)
            {
                nlohmann::json j;
                try
                {
                    j = nlohmann::json::parse(response.body);
                }
                catch (const std::exception&)
                {
                    result.message = "服务器响应非法（不是有效 JSON）";
                    CLogger::Instance().Error(apiPath + " 响应不是有效 JSON");
                    onResult(result);
                    return;
                }

                // 业务成败：status=error / success=false 视为失败（字段缺失不算，宽容）
                if (IsApiBusinessError(j))
                {
                    result.message = ExtractServerMessage(response.body);
                    if (result.message.empty())
                    {
                        result.message = "服务器返回业务错误";
                    }
                    CLogger::Instance().Warn(apiPath + " 业务失败：" + result.message);
                    onResult(result);
                    return;
                }

                // 定位频道数组：顶层数组，或按已知键名探测（6.x/7.x 键名差异宽容）
                const nlohmann::json* listJson = nullptr;
                if (j.is_array())
                {
                    listJson = &j;
                }
                else if (j.is_object())
                {
                    static const char* kArrayKeys[] = {"channels", "ims", "groups", "updateDetails", "result"};
                    for (const char* key : kArrayKeys)
                    {
                        const auto it = j.find(key);
                        if (it != j.end() && it->is_array())
                        {
                            listJson = &(*it);
                            break;
                        }
                    }
                }
                if (listJson == nullptr)
                {
                    result.message = "服务器响应中未找到频道列表字段";
                    CLogger::Instance().Error(apiPath + "：" + result.message);
                    onResult(result);
                    return;
                }

                // 逐条解析（非对象条目与 roomId 为空的条目跳过）
                std::vector<Channel> channels;
                channels.reserve(listJson->size());
                for (const auto& item : *listJson)
                {
                    if (!item.is_object())
                    {
                        continue;
                    }
                    Channel channel = Channel::FromJson(item);
                    if (channel.roomId.empty())
                    {
                        continue;
                    }
                    channels.push_back(std::move(channel));
                }
                result.success = true;
                result.channels = std::move(channels);
                result.message = "OK";
                CLogger::Instance().Info(apiPath + " 拉取成功：" + std::to_string(result.channels.size()) + " 个频道");
            }
            else
            {
                // 其他非 2xx：服务器错误
                result.message = DescribeHttpStatus(response.statusCode, response.body);
            }
            onResult(result);
        });
}

// ---------------------------------------------------------------------------
// C1：频道历史（channels.history / groups.history / im.history 分页）
// ---------------------------------------------------------------------------

void RocketChatClientApi::GetChannelHistory(
    const Channel& channel,
    long long latestEpochSec,
    int count,
    ChannelHistoryCallback callback)
{
    History(channel, latestEpochSec > 0 ? latestEpochSec * 1000 : 0, 0, 0, count, callback);
}

void RocketChatClientApi::History(
    const Channel& channel,
    long long latestMs,
    long long oldestMs,
    int offset,
    int count,
    ChannelHistoryCallback callback)
{
    if (!callback)
    {
        CLogger::Instance().Warn("GetChannelHistory：回调为空，调用被忽略");
        return;
    }
    if (channel.roomId.empty())
    {
        ChannelHistoryOutcome outcome;
        outcome.message = "频道缺少 roomId，无法获取历史消息";
        CLogger::Instance().Warn("GetChannelHistory：" + outcome.message);
        callback(outcome);  // 同步回调（未发起网络请求）
        return;
    }

    // 端点按房间类型选择（私聊/私聊分组与公开频道的历史端点不同）
    std::string apiPath;
    if (channel.type == Channel::TYPE_PRIVATE)
    {
        apiPath = "/groups.history";
    }
    else if (channel.type == Channel::TYPE_DIRECT)
    {
        apiPath = "/im.history";
    }
    else
    {
        apiPath = "/channels.history";  // 'c' 及未知类型：按公开频道处理
    }

    // count 夹取 [1, 1000]（<=0 取服务器默认语义的 50）
    int effectiveCount = count;
    if (effectiveCount <= 0)
    {
        effectiveCount = 50;
    }
    else if (effectiveCount > 1000)
    {
        effectiveCount = 1000;
    }

    std::string query =
        "?roomId=" + Escape(channel.roomId) + "&count=" + std::to_string(effectiveCount) +
        "&offset=" + std::to_string((std::max)(0, offset)) + "&inclusive=true&showThreadMessages=true";
    if (latestMs > 0)
        query += "&latest=" + Escape(RocketIsoUtc(latestMs));
    if (oldestMs > 0)
        query += "&oldest=" + Escape(RocketIsoUtc(oldestMs));

    SendAuthed(
        "GET", apiPath + query, std::string(),
        [callback](const HttpResponse& response, bool sessionInvalid, const std::string& message) {
            ChannelHistoryOutcome outcome;
            outcome.serverTimeMs = response.serverTimeMs;
            outcome.sessionInvalid = sessionInvalid;
            outcome.httpStatusCode = (response.result == HttpResult::Ok) ? response.statusCode : 0;

            if (response.result != HttpResult::Ok)
            {
                outcome.message = "网络请求失败：" + DescribeTransportFailure(response);
            }
            else if (response.statusCode == 401)
            {
                // 无预览权限的频道也可能返回 401，不能仅凭该状态注销其他会话。
                outcome.sessionInvalid = sessionInvalid;
                outcome.message = message.empty() ? "登录状态已失效" : message;
            }
            else if (response.statusCode >= 200 && response.statusCode < 300)
            {
                nlohmann::json j;
                try
                {
                    j = nlohmann::json::parse(response.body);
                }
                catch (const std::exception&)
                {
                    outcome.message = "服务器响应非法（不是有效 JSON）";
                    CLogger::Instance().Error("频道历史响应不是有效 JSON");
                    callback(outcome);
                    return;
                }

                if (IsApiBusinessError(j))
                {
                    outcome.message = ExtractServerMessage(response.body);
                    if (outcome.message.empty())
                    {
                        outcome.message = "服务器返回业务错误";
                    }
                    CLogger::Instance().Warn("频道历史业务失败：" + outcome.message);
                    callback(outcome);
                    return;
                }

                // 定位消息数组：messages 键（标准形态）或顶层数组（宽容）
                const nlohmann::json* messagesJson = nullptr;
                if (j.is_array())
                {
                    messagesJson = &j;
                }
                else if (j.is_object())
                {
                    const auto it = j.find("messages");
                    if (it != j.end() && it->is_array())
                    {
                        messagesJson = &(*it);
                    }
                }
                if (messagesJson == nullptr)
                {
                    outcome.message = "服务器响应中未找到 messages 字段";
                    CLogger::Instance().Error("频道历史：" + outcome.message);
                    callback(outcome);
                    return;
                }

                // 逐条解析（非对象条目跳过；服务器返回顺序：最新在前）
                std::vector<Message> messages;
                messages.reserve(messagesJson->size());
                for (const auto& item : *messagesJson)
                {
                    if (!item.is_object())
                    {
                        continue;
                    }
                    messages.push_back(Message::FromJson(item));
                }
                outcome.success = true;
                outcome.messages = std::move(messages);
                outcome.message = "OK";
                CLogger::Instance().Info("频道历史拉取成功：" + std::to_string(outcome.messages.size()) + " 条消息");
            }
            else
            {
                outcome.message = DescribeHttpStatus(response.statusCode, response.body);
            }
            callback(outcome);
        });
}

namespace
{
using Json = nlohmann::json;

std::string Str(const Json& item, const char* key)
{
    auto it = item.find(key);
    return it != item.end() && it->is_string() ? it->get<std::string>() : std::string();
}

bool Flag(const Json& item, const char* key, bool fallback = false)
{
    auto it = item.find(key);
    return it != item.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

Json ReadObject(const HttpResponse& resp)
{
    if (resp.result != HttpResult::Ok || resp.statusCode < 200 || resp.statusCode >= 300)
        return {};
    auto obj = Json::parse(resp.body, nullptr, false);
    if (!obj.is_object() || !Flag(obj, "success", true) || IsApiBusinessError(obj))
        return {};
    return obj;
}

bool IsRoomArray(const Json& obj)
{
    return obj.contains("update") && obj["update"].is_array();
}

// 4.8.0 的 im.list 用 type 筛选房间，而 subscription 使用 t。
// 订阅自己的 _id 绝不能作为房间 ID 传给 im.history。
std::vector<Channel> JoinInbox(
    const Json& subs,
    const Json& rooms,
    const std::string& self,
    const std::string& username)
{
    std::map<std::string, Channel> byId;
    if (IsRoomArray(rooms))
    {
        for (const auto& item : rooms["update"])
        {
            const auto type = Str(item, "t");
            if (type != "d" && type != "p" && type != "c")
                continue;
            Channel c = Channel::FromJson(item);
            if (c.roomId.empty() || Flag(item, "archived"))
                continue;
            if (c.type == Channel::TYPE_DIRECT)
            {
                std::string peers;
                if (item.contains("uids") && item["uids"].is_array())
                {
                    const auto& ids = item["uids"];
                    for (size_t n = 0; n < ids.size(); ++n)
                    {
                        if (!ids[n].is_string() || ids[n] == self)
                            continue;
                        if (ids.size() == 2)
                            c.peerId = ids[n].get<std::string>();
                        if (n < c.usernames.size())
                        {
                            if (!peers.empty())
                                peers += ", ";
                            peers += c.usernames[n];
                        }
                    }
                }
                if (c.title.empty())
                    c.title = peers;
            }
            byId[c.roomId] = c;
        }
    }
    if (IsRoomArray(subs))
    {
        for (const auto& sub : subs["update"])
        {
            const auto id = Str(sub, "rid"), type = Str(sub, "t");
            if (id.empty() || (type != "d" && type != "c" && type != "p"))
                continue;
            if (Flag(sub, "archived") || !Flag(sub, "open", true))
            {
                byId.erase(id);
                continue;
            }
            auto meta = Channel::FromJson(sub);
            auto& c = byId[id];
            c.roomId = id;
            c.type = type.front();
            c.subscribed = true;
            // 只有当前账号在该房间的订阅角色可用于判断管理权限。
            const auto roles = sub.find("roles");
            c.roomManager =
                roles != sub.end() && roles->is_array() &&
                std::any_of(roles->begin(), roles->end(), [](const Json& role) {
                    return role == "owner" || role == "moderator";
                });
            c.encrypted = c.encrypted || meta.encrypted;
            c.lastReadMs = meta.lastReadMs;
            c.unreadCount = meta.unreadCount;
            c.userMentions = meta.userMentions;
            c.muted = Str(sub, "desktopNotifications") == "nothing" || Flag(sub, "disableNotifications");
            if (!meta.name.empty())
                c.name = meta.name;
            if (!meta.title.empty())
                c.title = meta.title;
            if (type == "d")
            {
                if (!meta.name.empty() && meta.title.empty())
                    c.title = meta.name;
                c.peerUsername = meta.name;
                if (c.peerId.empty())
                    c.peerId = Str(sub, "userId");
            }
        }
    }
    // 等订阅合并后再生成摘要，避免公开目录或订阅侧标记为加密的房间泄露正文。
    if (IsRoomArray(rooms))
    {
        for (const auto& item : rooms["update"])
        {
            if (!item.contains("lastMessage"))
                continue;
            auto it = byId.find(Str(item, "_id"));
            if (it == byId.end() || !it->second.subscribed)
                continue;
            const auto last = Message::FromJson(item["lastMessage"]);
            it->second.lastMentionsSelf = last.Mentions(self, username);
            it->second.SetLastPreview(last);
        }
    }
    std::vector<Channel> result;
    for (auto& entry : byId)
    {
        if (IsRoomArray(subs) && !entry.second.subscribed)
            continue;
        result.emplace_back(std::move(entry.second));
    }
    std::stable_sort(result.begin(), result.end(), [](const Channel& a, const Channel& b) {
        return ToLowerAscii(a.DisplayName()) < ToLowerAscii(b.DisplayName());
    });
    return result;
}
}

void RocketChatClientApi::GetInbox(ChannelListCallback done)
{
    if (!done)
        return;
    AuthedRequest("GET", "/subscriptions.get", {}, [this, done](const AuthedRequestOutcome& result) {
        if (result.sessionInvalid)
        {
            ChannelListOutcome out;
            out.sessionInvalid = true;
            out.httpStatusCode = result.response.statusCode;
            out.message = "登录已失效，请重新登录";
            done(out);
            return;
        }
        auto subs = std::make_shared<Json>(ReadObject(result.response));
        AuthedRequest("GET", "/rooms.get", {}, [this, done, subs](const AuthedRequestOutcome& r) {
            ChannelListOutcome out;
            out.sessionInvalid = r.sessionInvalid;
            out.httpStatusCode = r.response.statusCode;
            if (out.sessionInvalid)
            {
                out.message = "登录已失效，请重新登录";
            }
            else
            {
                const auto rooms = ReadObject(r.response);
                if (!IsRoomArray(*subs) && !IsRoomArray(rooms))
                {
                    if (!r.response.statusCode || r.response.statusCode == 429 || r.response.statusCode >= 500)
                    {
                        out.message = "会话同步暂时不可用";
                        done(out);
                        return;
                    }
                    GetLegacyLists(done);
                    return;
                }
                out.completeSubscriptions = IsRoomArray(*subs);
                const auto session = GetSession();
                out.channels = JoinInbox(*subs, rooms, session.userId, session.username);
                out.success = true;
                if (!IsRoomArray(*subs))
                    out.message = "订阅不可用，未读数暂不可用";
            }
            done(out);
        });
    });
}

std::string RocketChatClientApi::Escape(const std::string& value)
{
    return UrlEncodeQueryComponent(value);
}

RocketChatClientApi::Action RocketChatClientApi::DecodeAction(const HttpResponse& response)
{
    Action result;
    result.status = response.statusCode;
    const auto obj = ReadObject(response);
    if (!obj.is_object() || !Flag(obj, "success"))
    {
        result.error =
            response.result != HttpResult::Ok
                ? DescribeTransportFailure(response)
                : ExtractServerMessage(response.body);
        if (result.error.empty())
            result.error = "请求失败，HTTP " + std::to_string(result.status);
        return result;
    }
    if (obj.contains("message"))
        result.message = Message::FromJson(obj["message"]);
    if (obj.contains("user"))
        result.user = User::FromJson(obj["user"]);
    if (obj.contains("room"))
    {
        result.room = Channel::FromJson(obj["room"]);
        if (result.room.roomId.empty())
            result.room.roomId = Str(obj["room"], "rid");
    }
    result.success = true;
    return result;
}

void RocketChatClientApi::Command(const std::string& path, const Json& data, ActionCallback done)
{
    bool get = data.is_null();
    AuthedRequest(get ? "GET" : "POST", path, get ? "" : data.dump(), [done](const AuthedRequestOutcome& r) {
        auto a = DecodeAction(r.response);
        a.sessionInvalid = r.sessionInvalid;
        if (done)
            done(a);
    });
}

void RocketChatClientApi::SendText(
    const std::string& room,
    const std::string& text,
    const std::string& parent,
    ActionCallback done)
{
    if (parent.empty())
        Command("/chat.postMessage", {{"roomId", room}, {"text", text}}, done);
    else
        Command(
            "/chat.sendMessage", {{"message", {{"rid", room}, {"msg", text}, {"tmid", parent}, {"tshow", true}}}},
            done);
}

void RocketChatClientApi::Edit(
    const std::string& room,
    const std::string& id,
    const std::string& text,
    ActionCallback done)
{
    Command("/chat.update", {{"roomId", room}, {"msgId", id}, {"text", text}}, done);
}

void RocketChatClientApi::Remove(const std::string& room, const std::string& id, ActionCallback done)
{
    Command("/chat.delete", {{"roomId", room}, {"msgId", id}}, done);
}

void RocketChatClientApi::Read(const std::string& room, ActionCallback done)
{
    Command("/subscriptions.read", {{"rid", room}}, done);
}

void RocketChatClientApi::Direct(const std::string& username, ActionCallback done)
{
    Command("/im.create", {{"username", username}}, done);
}

void RocketChatClientApi::Profile(const std::string& id, const std::string& name, ActionCallback done)
{
    Command("/users.info?" + (id.empty() ? "username=" + Escape(name) : "userId=" + Escape(id)), nullptr, done);
}

namespace
{
// 多人私聊只有创建与成员查询入口，不能当作普通频道修改。
std::string GroupPath(char type)
{
    if (type == Channel::TYPE_PRIVATE)
        return "/groups.";
    if (type == Channel::TYPE_PUBLIC)
        return "/channels.";
    return {};
}

long long CountField(const Json& obj, const char* key)
{
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number_integer() || *it < 0 || *it > INT_MAX)
        return -1;
    return it->get<long long>();
}

RocketChatClientApi::GroupResult DecodeGroup(
    const AuthedRequestOutcome& response,
    char type,
    const std::string& expectedId)
{
    RocketChatClientApi::GroupResult out;
    out.sessionInvalid = response.sessionInvalid;
    const auto obj = ReadObject(response.response);
    if (out.sessionInvalid || !Flag(obj, "success"))
    {
        out.error = RocketChatClientApi::DecodeAction(response.response).error;
        return out;
    }
    const auto key = type == Channel::TYPE_PRIVATE ? "group" : type == Channel::TYPE_PUBLIC ? "channel" : "room";
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_object())
    {
        out.error = "服务器未返回群资料";
        return out;
    }
    const auto& data = *it;
    out.room = Channel::FromJson(data);
    if (out.room.roomId.empty() && type == Channel::TYPE_DIRECT)
        out.room.roomId = Str(data, "rid");
    if (out.room.roomId.empty() || (!expectedId.empty() && out.room.roomId != expectedId) ||
        (data.contains("t") && Str(data, "t") != std::string(1, type)))
    {
        out.error = "服务器返回的会话标识或类型不符";
        return out;
    }
    out.room.type = type;
    out.topic = Str(data, "topic");
    out.description = Str(data, "description");
    out.announcement = Str(data, "announcement");
    if (data.contains("u"))
    {
        out.creator = Str(data["u"], "username");
        out.creatorId = Str(data["u"], "_id");
    }
    out.memberCount = out.room.memberCount;
    out.readOnly = Flag(data, "ro");
    out.archived = Flag(data, "archived");
    out.success = true;
    return out;
}
}

bool RocketChatClientApi::GroupResult::IsCreator(const User& user) const
{
    return !creatorId.empty() ? creatorId == user.userId : !creator.empty() && creator == user.username;
}

bool RocketChatClientApi::GroupResult::CanEditAnnouncement(const User& self, const Channel& current) const
{
    return success && !archived && !self.userId.empty() && !room.roomId.empty() && room.roomId == current.roomId &&
           room.type == current.type && !GroupPath(room.type).empty() &&
           (self.isAdmin || IsCreator(self) || current.roomManager);
}

void RocketChatClientApi::CreateGroup(
    char type,
    const std::string& name,
    const std::vector<std::string>& members,
    GroupCallback done)
{
    if (!done)
        return;
    const bool direct = type == Channel::TYPE_DIRECT;
    const auto title = TrimWhitespace(name);
    const auto self = ToLowerAscii(GetSession().username);
    std::vector<std::string> users;
    std::set<std::string> seen;
    for (auto user : members)
    {
        user = TrimWhitespace(user);
        if (!user.empty() && user.front() == '@')
            user.erase(0, 1);
        if (user.empty() || user.find_first_of(", \t\r\n") != std::string::npos)
        {
            GroupResult error;
            error.error = "请填写有效的成员用户名";
            return done(error);
        }
        const auto key = ToLowerAscii(user);
        if (key != self && seen.insert(key).second)
            users.emplace_back(std::move(user));
    }
    if (direct ? users.size() < 2 : (GroupPath(type).empty() || title.empty()))
    {
        GroupResult error;
        error.error = direct ? "多人私聊至少需要两名其他成员" : "请填写群名称并选择群类型";
        return done(error);
    }
    Json body;
    if (direct)
    {
        std::string names;
        for (const auto& user : users)
        {
            if (!names.empty())
                names += ',';
            names += user;
        }
        body = {{"usernames", names}};
    }
    else
        body = {{"name", title}, {"members", users}};
    AuthedRequest(
        "POST", direct ? "/im.create" : GroupPath(type) + "create", body.dump(),
        [type, done, title, users](const AuthedRequestOutcome& response) {
            auto result = DecodeGroup(response, type, {});
            if (result.success && result.room.title.empty() && result.room.name.empty())
            {
                if (type == Channel::TYPE_DIRECT)
                {
                    for (const auto& user : users)
                    {
                        if (!result.room.title.empty())
                            result.room.title += ", ";
                        result.room.title += user;
                    }
                }
                else
                    result.room.title = title;
            }
            done(result);
        });
}

void RocketChatClientApi::GetGroupInfo(const Channel& room, GroupCallback done)
{
    if (!done)
        return;
    const auto prefix = GroupPath(room.type);
    if (prefix.empty() || room.roomId.empty())
        return done({});
    AuthedRequest(
        "GET", prefix + "info?roomId=" + Escape(room.roomId), {},
        [type = room.type, id = room.roomId, done](const AuthedRequestOutcome& response) {
            done(DecodeGroup(response, type, id));
        });
}

void RocketChatClientApi::SetAnnouncement(const Channel& room, const std::string& announcement, ActionCallback done)
{
    if (!done)
        return;
    const auto prefix = GroupPath(room.type);
    if (prefix.empty() || room.roomId.empty())
        return done({});
    Command(prefix + "setAnnouncement", {{"roomId", room.roomId}, {"announcement", announcement}}, done);
}

void RocketChatClientApi::InviteMember(const Channel& room, const std::string& userId, ActionCallback done)
{
    if (!done)
        return;
    const auto prefix = GroupPath(room.type);
    if (prefix.empty() || room.roomId.empty() || userId.empty() || userId == GetSession().userId)
        return done({});
    Command(prefix + "invite", {{"roomId", room.roomId}, {"userId", userId}}, done);
}

void RocketChatClientApi::RemoveMember(const Channel& room, const std::string& userId, ActionCallback done)
{
    if (!done)
        return;
    const auto prefix = GroupPath(room.type);
    if (prefix.empty() || room.roomId.empty() || userId.empty() || userId == GetSession().userId)
        return done({});
    Command(prefix + "kick", {{"roomId", room.roomId}, {"userId", userId}}, done);
}

void RocketChatClientApi::LeaveRoom(const Channel& room, ActionCallback done)
{
    if (!done)
        return;
    if (room.roomId.empty() || GroupPath(room.type).empty())
        return done({});
    Command("/rooms.leave", {{"roomId", room.roomId}}, done);
}

void RocketChatClientApi::CloseDirect(const Channel& room, ActionCallback done)
{
    if (!done)
        return;
    if (room.roomId.empty() || room.type != Channel::TYPE_DIRECT)
        return done({});
    Command("/im.close", {{"roomId", room.roomId}}, done);
}

void RocketChatClientApi::DeleteRoom(const Channel& room, ActionCallback done)
{
    if (!done)
        return;
    const auto prefix = room.type == Channel::TYPE_DIRECT ? std::string("/im.") : GroupPath(room.type);
    if (prefix.empty() || room.roomId.empty())
        return done({});
    Command(prefix + "delete", {{"roomId", room.roomId}}, done);
}

Message RocketChatClientApi::FileEntry(const nlohmann::json& file, const std::string& room)
{
    const auto id = Str(file, "_id"), name = Str(file, "name");
    if (room.empty() || id.empty() || name.empty() || Str(file, "rid") != room || !Flag(file, "complete", true) ||
        Flag(file, "uploading") || Flag(file, "encrypted") ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
        return {};
    Message entry;
    entry.messageId = "upload:" + id;
    entry.roomId = room;
    entry.attachment = name;
    entry.caption = Str(file, "description");
    entry.mime = Str(file, "type");
    entry.filePath = "/file-upload/" + id + "/" + Escape(name);
    if (entry.UploadPath({}).empty())
        return {};
    if (file.contains("user"))
        entry.sender = User::FromJson(file["user"]);
    if (entry.sender.userId.empty())
        entry.sender.userId = Str(file, "userId");
    if (file.contains("uploadedAt"))
        entry.timestampMs = ParseRocketTimestampToEpochMs(file["uploadedAt"]);
    entry.timestampSec = entry.timestampMs / 1000;
    if (file.contains("size") && file["size"].is_number_unsigned())
        entry.fileSize = Message::FormatSize(file["size"].get<uint64_t>());
    return entry;
}

void RocketChatClientApi::Files(const Channel& room, int offset, std::function<void(FilePage)> done)
{
    if (!done)
        return;
    if (room.roomId.empty() || room.encrypted || offset < 0)
        return done({});
    const std::string endpoint =
        room.type == Channel::TYPE_DIRECT ? "/im.files"
        : room.type == Channel::TYPE_PRIVATE
            ? "/groups.files"
            : "/channels.files";
    auto path = endpoint + "?roomId=" + Escape(room.roomId) + "&count=50&offset=" + std::to_string(offset) +
                "&sort=" + Escape(R"({"uploadedAt":-1,"_id":-1})");
    AuthedRequest("GET", path, {}, [done, offset, rid = room.roomId](const AuthedRequestOutcome& r) {
        FilePage page;
        page.sessionInvalid = r.sessionInvalid;
        const auto obj = ReadObject(r.response);
        if (Flag(obj, "success") && obj.contains("files") && obj["files"].is_array())
        {
            for (const auto& item : obj["files"])
            {
                auto entry = FileEntry(item, rid);
                if (!entry.messageId.empty())
                    page.files.push_back(std::move(entry));
            }
            const int count = static_cast<int>(obj["files"].size());
            page.nextOffset = offset + count;
            page.more =
                count &&
                (obj.contains("total") && obj["total"].is_number_integer()
                     ? page.nextOffset < obj["total"].get<long long>()
                     : count >= 50);
            page.success = true;
        }
        done(std::move(page));
    });
}

void RocketChatClientApi::Members(
    const Channel& room,
    const std::string& filter,
    int offset,
    std::function<void(MemberPage)> done)
{
    if (!done)
        return;
    if (room.roomId.empty() || offset < 0 || offset > INT_MAX - 50)
        return done({});
    const std::string endpoint =
        room.type == Channel::TYPE_DIRECT
            ? "/im.members"
            : (room.type == Channel::TYPE_PRIVATE ? "/groups.members" : "/channels.members");
    std::string path = endpoint + "?roomId=" + Escape(room.roomId) + "&count=50&offset=" + std::to_string(offset);
    if (!filter.empty())
        path += "&filter=" + Escape(filter);
    AuthedRequest("GET", path, {}, [done, offset](const AuthedRequestOutcome& r) {
        MemberPage page;
        page.sessionInvalid = r.sessionInvalid;
        const auto obj = ReadObject(r.response);
        if (Flag(obj, "success") && obj.contains("members") && obj["members"].is_array())
        {
            for (const auto& item : obj["members"])
            {
                auto user = User::FromJson(item);
                if (!user.username.empty())
                    page.users.push_back(std::move(user));
            }
            // 用原始条数推进分页，忽略个别缺少用户名的条目。
            if (obj["members"].size() > static_cast<size_t>(INT_MAX - offset))
                return done({});
            const int count = static_cast<int>(obj["members"].size());
            page.nextOffset = offset + count;
            page.total = CountField(obj, "total");
            page.more = count && (page.total >= 0 ? page.nextOffset < page.total : count >= 50);
            page.success = true;
        }
        else
            page.error = DecodeAction(r.response).error;
        done(std::move(page));
    });
}

void RocketChatClientApi::UserDirectory(int offset, std::function<void(MemberPage)> done)
{
    if (!done)
        return;
    if (offset < 0 || offset > INT_MAX - 50)
    {
        MemberPage page;
        page.error = "用户目录分页参数无效";
        return done(std::move(page));
    }
    // 4.8 users.list 支持 fields / sort；只取展示和邀请所需字段，不读取邮箱等资料。
    const auto path =
        "/users.list?count=50&offset=" + std::to_string(offset) + "&sort=" + Escape(R"({"username":1,"_id":1})") +
        "&fields=" + Escape(R"({"_id":1,"username":1,"name":1,"avatarUrl":1,"status":1})");
    AuthedRequest("GET", path, {}, [done, offset](const AuthedRequestOutcome& result) {
        MemberPage page;
        page.sessionInvalid = result.sessionInvalid;
        const auto obj = ReadObject(result.response);
        if (!Flag(obj, "success") || !obj.contains("users") || !obj["users"].is_array())
        {
            page.error = DecodeAction(result.response).error;
            if (page.error.empty())
                page.error = "无法读取用户目录";
            return done(std::move(page));
        }
        const auto& users = obj["users"];
        page.total = CountField(obj, "total");
        if (users.size() > static_cast<size_t>(INT_MAX - offset) ||
            (obj.contains("offset") && CountField(obj, "offset") != offset) || (users.empty() && page.total > offset))
        {
            page.error = "用户目录分页响应无效";
            return done(std::move(page));
        }
        // 偏移按原始条数计算，缺少 ID 或登录名的条目不能用于邀请。
        for (const auto& item : users)
        {
            auto user = User::FromJson(item);
            if (!user.userId.empty() && !user.username.empty())
                page.users.push_back(std::move(user));
        }
        const int count = static_cast<int>(users.size());
        page.nextOffset = offset + count;
        page.more = count && (page.total >= 0 ? page.nextOffset < page.total : count >= 50);
        page.success = true;
        done(std::move(page));
    });
}

void RocketChatClientApi::SetStatus(const std::string& status, const std::string& signature, ActionCallback done)
{
    Command("/users.setStatus", {{"status", status}, {"message", signature}}, done);
}

void RocketChatClientApi::Sync(const std::string& room, long long sinceMs, ChannelHistoryCallback done)
{
    Delta("/chat.syncMessages?roomId=" + Escape(room) + "&lastUpdate=" + Escape(RocketIsoUtc(sinceMs)), true, done);
}

void RocketChatClientApi::Search(
    const std::string& room,
    const std::string& term,
    int offset,
    ChannelHistoryCallback done)
{
    Delta(
        "/chat.search?roomId=" + Escape(room) + "&searchText=" + Escape(term) +
            "&count=50&offset=" + std::to_string(offset),
        false, done);
}

namespace
{
bool ReadContextResponse(const AuthedRequestOutcome& response, ChannelHistoryOutcome& out, Json& body)
{
    out.sessionInvalid = response.sessionInvalid;
    out.httpStatusCode = response.response.result == HttpResult::Ok ? response.response.statusCode : 0;
    out.serverTimeMs = response.response.serverTimeMs;
    if (!response.success || response.sessionInvalid)
    {
        out.message = response.message.empty() ? "无法读取消息上下文" : response.message;
        return false;
    }
    body = Json::parse(response.response.body, nullptr, false);
    if (!body.is_object() || !Flag(body, "success") || IsApiBusinessError(body))
    {
        out.message = ExtractServerMessage(response.response.body);
        if (out.message.empty())
            out.message = "消息上下文响应无效或服务器拒绝访问";
        return false;
    }
    return true;
}
}

struct RocketChatClientApi::ContextRequest
{
    Channel room;
    std::string server, user, anchorId;
    long long anchorTime = 0;
    int count = 20;
    std::map<std::string, Message> messages;
    ChannelHistoryCallback done;

    bool Current(const SessionInfo& session, ChannelHistoryOutcome& out) const
    {
        if (session.loggedIn && session.serverUrl == server && session.userId == user)
            return true;
        out.sessionInvalid = !session.loggedIn;
        out.message = "登录会话已变化，请重新定位消息";
        return false;
    }
};

void RocketChatClientApi::MessageContext(
    const Channel& room,
    const std::string& messageId,
    int countEachSide,
    ChannelHistoryCallback callback)
{
    if (!callback)
        return;
    ChannelHistoryOutcome out;
    if (room.roomId.empty() || messageId.empty() || room.encrypted ||
        (room.type != Channel::TYPE_PUBLIC && room.type != Channel::TYPE_PRIVATE && room.type != Channel::TYPE_DIRECT))
    {
        out.message = "消息或会话信息无效，无法查看上下文";
        callback(out);
        return;
    }
    const auto session = GetSession();
    if (!session.loggedIn)
    {
        out.sessionInvalid = true;
        out.message = "请先登录后查看消息上下文";
        callback(out);
        return;
    }
    auto request = std::make_shared<ContextRequest>();
    request->room = room;
    request->server = session.serverUrl;
    request->user = session.userId;
    request->anchorId = messageId;
    request->count = countEachSide <= 0 ? 20 : (std::min)(countEachSide, 100);
    request->done = std::move(callback);
    AuthedRequest(
        "GET", "/chat.getMessage?msgId=" + Escape(messageId), {},
        [this, request](const AuthedRequestOutcome& response) {
            ChannelHistoryOutcome result;
            Json body;
            const bool validResponse = ReadContextResponse(response, result, body);
            if (!request->Current(GetSession(), result) || !validResponse)
                return request->done(result);
            const auto item = body.find("message");
            if (item == body.end() || !item->is_object())
            {
                result.message = "原消息不存在或已不可访问";
                return request->done(result);
            }
            Message anchor;
            try
            {
                anchor = Message::FromJson(*item);
            }
            catch (...)
            {
                result.message = "原消息格式无效";
                return request->done(result);
            }
            if (anchor.messageId != request->anchorId || anchor.roomId != request->room.roomId ||
                anchor.timestampMs <= 0 || anchor.removed || anchor.encrypted || Flag(*item, "_hidden"))
            {
                result.message = "原消息已删除、不可访问或不属于当前会话";
                return request->done(result);
            }
            request->anchorTime = anchor.timestampMs;
            request->messages.emplace(anchor.messageId, std::move(anchor));
            FetchContextSide(request, false);
        });
}

void RocketChatClientApi::FetchContextSide(std::shared_ptr<ContextRequest> request, bool newer)
{
    ChannelHistoryOutcome stale;
    if (!request->Current(GetSession(), stale))
        return request->done(stale);
    const std::string endpoint =
        request->room.type == Channel::TYPE_PRIVATE ? "/groups.messages"
        : request->room.type == Channel::TYPE_DIRECT
            ? "/im.messages"
            : "/channels.messages";
    // 4.8 的 history 固定倒序；messages 的正序查询才能取紧邻原消息的后文。
    // parseJsonQuery 使用 EJSON.parse，$date 必须传毫秒。im.messages 只保留 sort.ts，
    // 因此时间边界包含同毫秒邻居，锚点单独保留，不靠不稳定的同时间 ID 排序定位。
    const Json query = {
        {"ts", {{newer ? "$gte" : "$lte", {{"$date", request->anchorTime}}}}},
        {"_id", {{"$ne", request->anchorId}}},
        {"_hidden", {{"$ne", true}}},
        {"t", {{"$nin", Json::array({"rm", "e2e"})}}}};
    const Json sort = {{"ts", newer ? 1 : -1}};
    const std::string path =
        endpoint + "?roomId=" + Escape(request->room.roomId) + "&count=" + std::to_string(request->count) +
        "&offset=0&sort=" + Escape(sort.dump()) + "&query=" + Escape(query.dump());
    AuthedRequest("GET", path, {}, [this, request, newer](const AuthedRequestOutcome& response) {
        ChannelHistoryOutcome result;
        Json body;
        const bool validResponse = ReadContextResponse(response, result, body);
        if (!request->Current(GetSession(), result) || !validResponse)
            return request->done(result);
        const auto items = body.find("messages");
        if (items == body.end() || !items->is_array() || items->size() > static_cast<size_t>(request->count))
        {
            result.message = "消息上下文列表格式无效";
            return request->done(result);
        }
        try
        {
            for (const auto& item : *items)
            {
                auto message = Message::FromJson(item);
                if (!item.is_object() || message.messageId.empty() || message.roomId != request->room.roomId ||
                    message.timestampMs <= 0 || (newer && message.timestampMs < request->anchorTime) ||
                    (!newer && message.timestampMs > request->anchorTime))
                    throw std::runtime_error("invalid context boundary");
                if (message.removed || message.encrypted || Flag(item, "_hidden"))
                {
                    if (message.messageId == request->anchorId)
                        throw std::runtime_error("context anchor no longer available");
                    continue;
                }
                const auto existing = request->messages.find(message.messageId);
                if (existing != request->messages.end())
                {
                    if (existing->second.timestampMs != message.timestampMs)
                        throw std::runtime_error("inconsistent context timestamp");
                    if (message.messageId == request->anchorId || existing->second.updatedMs >= message.updatedMs)
                        continue;
                }
                request->messages[message.messageId] = std::move(message);
            }
        }
        catch (...)
        {
            result.message = "消息上下文内容无效或不属于当前会话";
            return request->done(result);
        }
        if (!newer)
            return FetchContextSide(request, true);
        for (auto& [id, message] : request->messages)
            result.messages.push_back(std::move(message));
        std::sort(result.messages.begin(), result.messages.end(), [](const Message& a, const Message& b) {
            return a.timestampMs != b.timestampMs ? a.timestampMs > b.timestampMs : a.messageId > b.messageId;
        });
        result.success = true;
        result.message = "OK";
        request->done(result);
    });
}

void RocketChatClientApi::Delta(const std::string& path, bool sync, ChannelHistoryCallback done)
{
    if (!done)
        return;
    AuthedRequest("GET", path, {}, [done, sync](const AuthedRequestOutcome& r) {
        ChannelHistoryOutcome out;
        out.sessionInvalid = r.sessionInvalid;
        out.httpStatusCode = r.response.statusCode;
        out.serverTimeMs = r.response.serverTimeMs;
        const auto obj = ReadObject(r.response);
        const auto& data = sync && obj.contains("result") ? obj["result"] : obj;
        const char* key = sync ? "updated" : "messages";
        if (data.contains(key) && data[key].is_array())
        {
            for (const auto& m : data[key])
            {
                Message msg = Message::FromJson(m);
                if (!msg.messageId.empty())
                    out.messages.emplace_back(std::move(msg));
            }
            if (sync && data.contains("deleted") && data["deleted"].is_array())
                for (const auto& d : data["deleted"])
                {
                    auto id = d.is_string() ? d.get<std::string>() : Str(d, "_id");
                    if (!id.empty())
                        out.deleted.emplace_back(std::move(id));
                }
            out.success = true;
        }
        else
            out.message = r.message.empty() ? "响应中缺少消息列表" : r.message;
        done(out);
    });
}

void RocketChatClientApi::GetPublicChannels(ChannelListCallback done)
{
    if (done)
        FetchPublicPage(0, std::make_shared<ChannelListOutcome>(), done);
}

void RocketChatClientApi::FetchPublicPage(
    int offset,
    std::shared_ptr<ChannelListOutcome> state,
    ChannelListCallback done)
{
    const auto path = "/channels.list?count=100&offset=" + std::to_string(offset);
    AuthedRequest("GET", path, {}, [this, offset, state, done](const AuthedRequestOutcome& r) {
        state->sessionInvalid = r.sessionInvalid;
        state->httpStatusCode = r.response.statusCode;
        const auto body = ReadObject(r.response);
        if (state->sessionInvalid || !body.contains("channels") || !body["channels"].is_array())
        {
            state->message = r.message;
            done(*state);
            return;
        }
        const auto& items = body["channels"];
        int total = 0;
        if (body.contains("total") && body["total"].is_number_integer())
            total = body["total"].get<int>();
        std::set<std::string> existing;
        for (auto& c : state->channels)
            existing.insert(c.roomId);
        bool progress = false;
        for (const auto& item : items)
        {
            auto channel = Channel::FromJson(item);
            if (channel.roomId.empty() || !existing.insert(channel.roomId).second)
                continue;
            progress = true;
            state->channels.emplace_back(std::move(channel));
        }
        int next = offset + static_cast<int>(items.size());
        if (progress && (total ? next < total : items.size() == 100))
        {
            FetchPublicPage(next, state, done);
            return;
        }
        state->success = true;
        done(*state);
    });
}
