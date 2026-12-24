// CHttpClient 实现：WinHTTP 异步封装（里程碑 A4）。
//
// 架构说明（与头文件类注释一致）：
// - WinHTTP 原生异步是状态回调模型（WinHttpSendRequest 无等待句柄参数），
//   直接封装回调状态机复杂易错；本实现采用"专用工作线程 + FIFO 串行队列"：
//   调用方（UI 线程）入队即返回，工作线程串行执行 WinHTTP 同步调用序列
//   （SendRequest → ReceiveResponse → QueryHeaders → QueryDataAvailable/ReadData），
//   完成后在工作线程触发回调。UI 线程全程不阻塞（AGENTS.md 线程模型铁律）。
// - 超时：每次尝试设总截止时间，分阶段用 WinHttpSetTimeouts 按剩余时间收紧；
//   ERROR_WINHTTP_TIMEOUT → HttpResult::Timeout。
// - 取消：互斥量下"窃取"在途请求句柄所有权并 WinHttpCloseHandle，中断工作线程
//   阻塞中的 WinHTTP 调用（失败码 ERROR_WINHTTP_OPERATION_CANCELLED 等）；
//   排队中的请求出队时直接以 Cancelled 回调。所有权协议详见头文件。
// - 安全：日志绝不记录请求体/响应体/请求头（防密码与 authToken 落日志）；
//   请求头名称/值拒绝 CR/LF（防头注入）。

#include "CHttpClient.h"

#include "core/util/CLogger.h"

#include <algorithm>
#include <exception>

// WinHTTP 导入库（与 winhttp.h 配套；经 pragma 链接，不改动工程链接设置）
#pragma comment(lib, "winhttp.lib")

namespace
{

/// \brief 响应体单次读取块大小（64KB）
constexpr DWORD kReadChunkBytes = 64 * 1024;

/// \brief UTF-8 转 UTF-16（与 CLogger 内部实现一致）
std::wstring Utf8ToWide(const std::string& text)
{
    if (text.empty())
    {
        return std::wstring();
    }
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                          static_cast<int>(text.size()), nullptr, 0);
    if (len <= 0)
    {
        return std::wstring();
    }
    std::wstring wide(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                          static_cast<int>(text.size()), &wide[0], len);
    return wide;
}

/// \brief UTF-16 转 UTF-8（与 CLogger 内部实现一致）
std::string WideToUtf8(const std::wstring& text)
{
    if (text.empty())
    {
        return std::string();
    }
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                          static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0)
    {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(len), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                          static_cast<int>(text.size()), &utf8[0], len, nullptr, nullptr);
    return utf8;
}

/// \brief 解析后的 URL（仅支持 http/https）
struct ParsedUrl
{
    std::wstring host;        ///< 主机名（UTF-16，WinHttpConnect 用）
    INTERNET_PORT port = 0;   ///< 端口（URL 未指定时按协议取 80/443）
    std::wstring object;      ///< 路径 + 查询串（WinHttpOpenRequest 用，空则为 "/"）
    bool secure = false;      ///< 是否 https
};

/// \brief 解析 URL；失败时 error 写入可读原因（UTF-8）。
bool ParseHttpUrl(const std::string& urlUtf8, ParsedUrl* out, std::string* error)
{
    const std::wstring url = Utf8ToWide(urlUtf8);
    if (url.empty())
    {
        *error = "URL 为空";
        return false;
    }

    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    // 各部件缓冲区：URL 长度的 2 倍 + 余量，足够容纳任何单部件
    const DWORD partLen = static_cast<DWORD>(url.size() * 2 + 16);
    std::vector<wchar_t> schemeBuf(partLen, L'\0');
    std::vector<wchar_t> hostBuf(partLen, L'\0');
    std::vector<wchar_t> userBuf(64, L'\0');
    std::vector<wchar_t> passBuf(64, L'\0');
    std::vector<wchar_t> pathBuf(partLen, L'\0');
    std::vector<wchar_t> extraBuf(partLen, L'\0');
    uc.lpszScheme = schemeBuf.data();      uc.dwSchemeLength = partLen;
    uc.lpszHostName = hostBuf.data();      uc.dwHostNameLength = partLen;
    uc.lpszUserName = userBuf.data();      uc.dwUserNameLength = 64;
    uc.lpszPassword = passBuf.data();      uc.dwPasswordLength = 64;
    uc.lpszUrlPath = pathBuf.data();       uc.dwUrlPathLength = partLen;
    uc.lpszExtraInfo = extraBuf.data();    uc.dwExtraInfoLength = partLen;

    if (!::WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc))
    {
        *error = "URL 解析失败（WinHttpCrackUrl 错误 " + std::to_string(::GetLastError()) + "）";
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS)
    {
        *error = "仅支持 http/https 协议";
        return false;
    }
    if (uc.dwHostNameLength == 0)
    {
        *error = "URL 缺少主机名";
        return false;
    }
    if (uc.dwUserNameLength > 0 || uc.dwPasswordLength > 0)
    {
        *error = "不支持 URL 内嵌用户名/密码（凭据请走请求头或请求体）";
        return false;
    }

    out->secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    out->host.assign(hostBuf.data(), uc.dwHostNameLength);
    out->port = (uc.nPort != 0) ? uc.nPort : (out->secure ? 443 : 80);

    std::wstring object(pathBuf.data(), uc.dwUrlPathLength);
    object.append(extraBuf.data(), uc.dwExtraInfoLength);
    if (object.empty())
    {
        object = L"/";
    }
    out->object = std::move(object);
    return true;
}

/// \brief 组装 "Name: Value\r\n" 请求头行；名称为空或含 CR/LF（头注入）时返回空串。
std::wstring BuildHeaderLine(const std::string& name, const std::string& value)
{
    if (name.empty() ||
        name.find_first_of("\r\n") != std::string::npos ||
        value.find_first_of("\r\n") != std::string::npos)
    {
        return std::wstring();
    }
    return Utf8ToWide(name) + L": " + Utf8ToWide(value) + L"\r\n";
}

/// \brief 结果分类的可读标签（日志用）
const char* ResultTag(HttpResult result)
{
    switch (result)
    {
    case HttpResult::Ok:         return "Ok";
    case HttpResult::Timeout:    return "Timeout";
    case HttpResult::Cancelled:  return "Cancelled";
    case HttpResult::Transport:  return "Transport";
    case HttpResult::InvalidUrl: return "InvalidUrl";
    case HttpResult::Internal:   return "Internal";
    default:                     return "Unknown";
    }
}

} // namespace

// ---------------------------------------------------------------------------
// 构造 / 生命周期
// ---------------------------------------------------------------------------

CHttpClient::CHttpClient() = default;

CHttpClient::~CHttpClient()
{
    Shutdown();
}

bool CHttpClient::Initialize(std::string* errorMessage)
{
    // 生命周期锁：与 Shutdown 串行化，保证工作线程"启动→join"不成竞态
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_hSession != NULL)
    {
        return true;    // 已初始化（幂等）
    }

    HINTERNET session = ::WinHttpOpen(
        m_userAgent.c_str(),
        m_useSystemProxy ? WINHTTP_ACCESS_TYPE_DEFAULT_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY,
        NULL, NULL, 0);
    if (session == NULL)
    {
        const int err = static_cast<int>(::GetLastError());
        if (errorMessage != nullptr)
        {
            *errorMessage = "WinHttpOpen 失败: " + DescribeWinHttpError(err);
        }
        CLogger::Instance().Error("HTTP 客户端初始化失败: " + DescribeWinHttpError(err));
        return false;
    }

    HANDLE queueEvent = ::CreateEventW(NULL, TRUE, FALSE, NULL);
    if (queueEvent == NULL)
    {
        const int err = static_cast<int>(::GetLastError());
        ::WinHttpCloseHandle(session);
        if (errorMessage != nullptr)
        {
            *errorMessage = "创建队列事件失败（错误 " + std::to_string(err) + "）";
        }
        CLogger::Instance().Error("HTTP 客户端初始化失败: 创建队列事件失败");
        return false;
    }

    m_hSession = session;
    m_hQueueEvent = queueEvent;
    m_shutdown = false;
    m_activeId = 0;
    m_activeCancelled = false;
    m_activeDeadline = 0;
    m_activeTimedOut = false;
    m_hActiveConnect = NULL;
    m_hActiveRequest = NULL;
    m_worker = std::thread(&CHttpClient::WorkerMain, this);
    m_watchdog = std::thread(&CHttpClient::WatchdogMain, this);

    // 调试便利：给工作线程/看门狗命名（任务管理器/调试器可见）。
    // SetThreadDescription 为 Win10 1607+ API：动态解析导入，避免在更旧的
    // Windows 10 版本上因导入表缺失导致进程无法启动。
    using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    const HMODULE kernelModule = ::GetModuleHandleW(L"kernel32.dll");
    auto setThreadDescriptionFn = reinterpret_cast<SetThreadDescriptionFn>(
        kernelModule != NULL ? ::GetProcAddress(kernelModule, "SetThreadDescription") : NULL);
    if (setThreadDescriptionFn != NULL)
    {
        setThreadDescriptionFn(m_worker.native_handle(), L"CHttpClient worker");
        setThreadDescriptionFn(m_watchdog.native_handle(), L"CHttpClient watchdog");
    }

    CLogger::Instance().Info("HTTP 客户端已初始化（代理=" +
                             std::string(m_useSystemProxy ? "系统默认" : "禁用") +
                             "，默认超时=" + std::to_string(m_defaultTimeoutMs) +
                             "ms，传输重试=" + std::to_string(m_transportRetryCount) + "）");
    return true;
}

void CHttpClient::Shutdown()
{
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);

    HINTERNET stolenRequest = NULL;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_hSession == NULL && !m_worker.joinable())
        {
            return;    // 未初始化或已关闭（幂等）
        }

        m_shutdown = true;
        // 排队请求标记取消：工作线程退出前会逐个投递 Cancelled 回调，
        // 保证"Shutdown 开始前入队的请求必有一次回调"（见类注释）。
        for (QueueItem& item : m_queue)
        {
            item.cancelled = true;
        }
        // 在途请求：标记取消并窃取请求句柄，中断阻塞中的 WinHTTP 调用
        if (m_activeId != 0)
        {
            m_activeCancelled = true;
            if (m_hActiveRequest != NULL)
            {
                stolenRequest = m_hActiveRequest;
                m_hActiveRequest = NULL;
            }
        }
    }

    if (stolenRequest != NULL)
    {
        ::WinHttpCloseHandle(stolenRequest);
    }
    if (m_hQueueEvent != NULL)
    {
        ::SetEvent(m_hQueueEvent);    // 唤醒可能正阻塞等待任务的工作线程
    }

    // join 返回时：在途请求的 Cancelled 回调与排队请求的 Cancelled 回调均已投递完毕
    if (m_worker.joinable())
    {
        m_worker.join();
    }
    // 看门狗在 m_shutdown 置位后下一次轮询即退出；此时在途请求已结束，join 至多等一个轮询间隔
    if (m_watchdog.joinable())
    {
        m_watchdog.join();
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_hSession != NULL)
        {
            ::WinHttpCloseHandle(m_hSession);
            m_hSession = NULL;
        }
        if (m_hQueueEvent != NULL)
        {
            ::CloseHandle(m_hQueueEvent);
            m_hQueueEvent = NULL;
        }
        m_queue.clear();    // 此时应为空（工作线程已排干），双保险
        m_activeId = 0;
        m_activeCancelled = false;
        m_activeDeadline = 0;
        m_activeTimedOut = false;
        m_hActiveConnect = NULL;
        m_hActiveRequest = NULL;
        m_shutdown = false;    // 允许再次 Initialize
    }

    CLogger::Instance().Info("HTTP 客户端已关闭");
}

bool CHttpClient::IsInitialized() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_hSession != NULL;
}

// ---------------------------------------------------------------------------
// 请求入口
// ---------------------------------------------------------------------------

uint64_t CHttpClient::Request(const HttpRequest& request, HttpCallback callback)
{
    if (!callback)
    {
        return 0;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_hSession == NULL)
    {
        return 0;    // 未初始化
    }
    if (m_shutdown)
    {
        return 0;    // 正在关闭：拒绝新请求（保证已入队请求的回调契约）
    }
    const size_t pending = m_queue.size() + (m_activeId != 0 ? 1 : 0);
    if (pending >= MAX_PENDING_REQUESTS)
    {
        CLogger::Instance().Warn("HTTP 请求队列已满（上限 " + std::to_string(MAX_PENDING_REQUESTS) +
                                 "），拒绝新请求");
        return 0;
    }

    QueueItem item;
    item.id = m_nextId++;
    item.request = request;
    item.callback = std::move(callback);
    const uint64_t id = item.id;
    m_queue.push_back(std::move(item));
    ::SetEvent(m_hQueueEvent);
    return id;
}

uint64_t CHttpClient::Get(const std::string& url, HttpCallback callback, const HttpHeaders& headers)
{
    HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.headers = headers;
    return Request(request, std::move(callback));
}

uint64_t CHttpClient::Post(const std::string& url, const std::string& body, HttpCallback callback,
                           const HttpHeaders& headers)
{
    HttpRequest request;
    request.method = "POST";
    request.url = url;
    request.body = body;
    request.headers = headers;
    return Request(request, std::move(callback));
}

bool CHttpClient::Cancel(uint64_t requestId)
{
    if (requestId == 0)
    {
        return false;
    }

    HINTERNET stolenRequest = NULL;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_activeId == requestId)
        {
            // 在途请求：标记取消 + 窃取句柄（锁外关闭以中断 WinHTTP 阻塞调用）
            found = true;
            m_activeCancelled = true;
            if (m_hActiveRequest != NULL)
            {
                stolenRequest = m_hActiveRequest;
                m_hActiveRequest = NULL;
            }
        }
        else
        {
            for (QueueItem& item : m_queue)
            {
                if (item.id == requestId)
                {
                    item.cancelled = true;    // 排队中：出队时直接以 Cancelled 回调
                    found = true;
                    break;
                }
            }
        }
    }

    if (stolenRequest != NULL)
    {
        // 关闭句柄使工作线程阻塞中的 WinHTTP 调用失败并返回
        // ERROR_WINHTTP_OPERATION_CANCELLED / 无效句柄类错误（见头文件所有权协议）
        ::WinHttpCloseHandle(stolenRequest);
    }
    return found;    // false = 已完成或 ID 无效
}

void CHttpClient::CancelAll()
{
    HINTERNET stolenRequest = NULL;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (QueueItem& item : m_queue)
        {
            item.cancelled = true;
        }
        if (m_activeId != 0)
        {
            m_activeCancelled = true;
            if (m_hActiveRequest != NULL)
            {
                stolenRequest = m_hActiveRequest;
                m_hActiveRequest = NULL;
            }
        }
    }
    if (stolenRequest != NULL)
    {
        ::WinHttpCloseHandle(stolenRequest);
    }
}

size_t CHttpClient::PendingCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_queue.size() + (m_activeId != 0 ? 1 : 0);
}

// ---------------------------------------------------------------------------
// 配置
// ---------------------------------------------------------------------------

void CHttpClient::SetDefaultTimeoutMs(int timeoutMs)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_defaultTimeoutMs = timeoutMs;
}

void CHttpClient::SetTransportRetryCount(int count)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_transportRetryCount = std::max(0, std::min(count, MAX_TRANSPORT_RETRIES));
}

void CHttpClient::SetUserAgent(const std::string& userAgent)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_userAgent = userAgent.empty() ? L"RocketChatClient/1.0" : Utf8ToWide(userAgent);
}

void CHttpClient::SetUseSystemProxy(bool useSystemProxy)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_useSystemProxy = useSystemProxy;
}

void CHttpClient::SetIgnoreCertificateErrors(bool ignore)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ignoreCertificateErrors = ignore;
}

std::string CHttpClient::DescribeWinHttpError(int errorCode)
{
    if (errorCode == 0)
    {
        return "未知错误";
    }

    wchar_t* messageBuffer = NULL;
    const DWORD length = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, static_cast<DWORD>(errorCode), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&messageBuffer), 0, NULL);

    std::wstring text;
    if (length > 0 && messageBuffer != NULL)
    {
        text.assign(messageBuffer, length);
        ::LocalFree(messageBuffer);
        while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' '))
        {
            text.pop_back();
        }
    }

    std::string result = "WinHTTP 错误 " + std::to_string(errorCode);
    if (!text.empty())
    {
        result += "（" + WideToUtf8(text) + "）";
    }
    return result;
}

// ---------------------------------------------------------------------------
// 工作线程
// ---------------------------------------------------------------------------

void CHttpClient::WorkerMain()
{
    CLogger& log = CLogger::Instance();

    for (;;)
    {
        // 1) 取下一个任务（队列空时等待；Shutdown 置位且排干后退出）
        QueueItem item;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            for (;;)
            {
                if (!m_queue.empty())
                {
                    item = std::move(m_queue.front());
                    m_queue.pop_front();
                    m_activeId = item.id;
                    m_activeCancelled = false;    // 复位上一代取消标记（竞态窗口分析见头文件）
                    break;
                }
                if (m_shutdown)
                {
                    return;    // 队列已排干且正在关闭 → 工作线程退出
                }
                // 队列空：先复位事件再放锁等待。入队方在互斥量内 SetEvent，
                // 与"复位→放锁→等待"按互斥量定序，不会丢失唤醒。
                ::ResetEvent(m_hQueueEvent);
                lock.unlock();
                ::WaitForSingleObject(m_hQueueEvent, INFINITE);
                lock.lock();
            }
        }

        // 2) 执行：排队期间已被取消 → 直接以 Cancelled 回调；否则执行（含重试）
        HttpResponse response;
        if (item.cancelled)
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_activeId == item.id)
                {
                    m_activeId = 0;
                }
            }
            log.Info("HTTP[" + std::to_string(item.id) + "] < Cancelled（排队中取消）");
            response = MakeFailure(HttpResult::Cancelled, "请求已取消");
        }
        else
        {
            response = ExecuteWithRetry(item);
        }

        // 3) 回调（工作线程、不持任何内部锁；异常在此隔离，见 HttpCallback 约定）
        if (item.callback)
        {
            try
            {
                item.callback(response);
            }
            catch (const std::exception& ex)
            {
                log.Error(std::string("HTTP 回调抛出 std::exception: ") + ex.what());
            }
            catch (...)
            {
                log.Error("HTTP 回调抛出未知异常");
            }
        }
    }
}

void CHttpClient::WatchdogMain()
{
    // 截止时间看门狗：WinHttpSetTimeouts 对短超时不可靠（实测 WinHttpSendRequest 会阻塞
    // 至服务器响应、忽略毫秒级超时），故由本线程独立强制每次尝试的截止时间。到期时按与
    // Cancel 相同的所有权协议"窃取并关闭请求句柄"，中断工作线程阻塞中的 WinHTTP 调用；
    // 调用失败后 FinalizeFailure 依 m_activeTimedOut 将结果归类为 Timeout。
    for (;;)
    {
        HINTERNET stolenRequest = NULL;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_shutdown)
            {
                return;    // 客户端关闭 → 看门狗退出（Shutdown 负责 join）
            }
            // 有在途请求、已登记截止时间、且尚未取消/超时 → 检查是否到期。
            // m_activeDeadline 与 m_hActiveRequest 同于"领取所有权"时置位，故此处
            // m_activeDeadline != 0 蕴含 m_hActiveRequest != NULL（仍可窃取）。
            if (m_activeId != 0 && m_activeDeadline != 0 &&
                !m_activeCancelled && !m_activeTimedOut &&
                ::GetTickCount64() >= m_activeDeadline)
            {
                m_activeTimedOut = true;
                if (m_hActiveRequest != NULL)
                {
                    stolenRequest = m_hActiveRequest;
                    m_hActiveRequest = NULL;    // 窃取所有权（与 Cancel 一致，杜绝双重关闭）
                }
            }
        }
        if (stolenRequest != NULL)
        {
            // 锁外关闭句柄：使工作线程阻塞中的 WinHTTP 调用失败返回（见所有权协议）
            ::WinHttpCloseHandle(stolenRequest);
        }
        ::Sleep(static_cast<DWORD>(kWatchdogIntervalMs));
    }
}

HttpResponse CHttpClient::ExecuteWithRetry(QueueItem& item)
{
    int maxRetries = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        maxRetries = std::max(0, std::min(m_transportRetryCount, MAX_TRANSPORT_RETRIES));
    }

    CLogger& log = CLogger::Instance();
    for (int attempt = 0; ; ++attempt)
    {
        if (IsAbortRequested())
        {
            return MakeFailure(HttpResult::Cancelled, "请求已取消");
        }

        const HttpResponse response = ExecuteOnce(item);
        if (response.result == HttpResult::Ok ||
            response.result == HttpResult::Cancelled)
        {
            return response;    // 终态：成功 / 已取消
        }
        // 取消优先：尝试失败（含 InvalidUrl/超限等不重试错误）期间请求被取消，
        // 一律以 Cancelled 上报，兑现"被取消的请求必以 Cancelled 回调"契约。
        // （成功响应不受此影响：Cancel 对已完成请求返回 false，不会误判。）
        if (IsAbortRequested())
        {
            return MakeFailure(HttpResult::Cancelled, "请求已取消", response.transportErrorCode);
        }
        if (response.result == HttpResult::InvalidUrl ||
            response.result == HttpResult::Internal)
        {
            return response;    // 终态：不可重试错误
        }

        // 仅 Timeout / Transport 可重试（4xx/5xx 是有效 HTTP 响应，一律不重试）
        if (attempt >= maxRetries)
        {
            return response;
        }
        log.Warn("HTTP[" + std::to_string(item.id) + "] " + ResultTag(response.result) +
                 "，自动重试（" + std::to_string(attempt + 1) + "/" + std::to_string(maxRetries) + "）");
    }
}

HttpResponse CHttpClient::ExecuteOnce(QueueItem& item)
{
    CLogger& log = CLogger::Instance();
    const ULONGLONG startTick = ::GetTickCount64();

    // 1) 配置快照与截止时间
    int timeoutMs = DEFAULT_TIMEOUT_MS;
    bool ignoreCert = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        timeoutMs = (m_defaultTimeoutMs > 0) ? m_defaultTimeoutMs : DEFAULT_TIMEOUT_MS;
        ignoreCert = m_ignoreCertificateErrors;
        // 复位上一次尝试/请求遗留的超时标记：本尝试若被看门狗打断，FinalizeFailure
        // 须据"本次"置位判定 Timeout；领取所有权前失败的请求也不得读到陈旧值。
        m_activeTimedOut = false;
    }
    if (item.request.timeoutMs > 0)
    {
        timeoutMs = item.request.timeoutMs;
    }
    const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    auto remainingMs = [&deadline]() -> int {
        const ULONGLONG now = ::GetTickCount64();
        return (now >= deadline) ? 1 : static_cast<int>(deadline - now);
    };

    const std::string logPrefix = "HTTP[" + std::to_string(item.id) + "]";
    log.Debug(logPrefix + " > " + item.request.method + " " + item.request.url.substr(0, item.request.url.find('?')));

    // 2) 解析 URL（非法 URL 直接回调 InvalidUrl，不触网）
    ParsedUrl parsed;
    std::string parseError;
    if (!ParseHttpUrl(item.request.url, &parsed, &parseError))
    {
        log.Warn(logPrefix + " < InvalidUrl: " + parseError);
        ReleaseActiveHandles(item.id, NULL, NULL);    // 清理 pop 时登记的 m_activeId
        return MakeFailure(HttpResult::InvalidUrl, parseError);
    }

    // 3) 建立连接与请求句柄
    HINTERNET hConnect = ::WinHttpConnect(m_hSession, parsed.host.c_str(), parsed.port, 0);
    if (hConnect == NULL)
    {
        const int err = static_cast<int>(::GetLastError());
        ReleaseActiveHandles(item.id, NULL, NULL);
        const HttpResponse response = FinalizeFailure(err);
        log.Warn(logPrefix + " < " + ResultTag(response.result) + ": " + response.transportErrorText);
        return response;
    }

    const std::wstring verb = Utf8ToWide(item.request.method.empty() ? "GET" : item.request.method);
    const DWORD requestFlags = parsed.secure ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = ::WinHttpOpenRequest(hConnect, verb.c_str(), parsed.object.c_str(),
                                              NULL, WINHTTP_NO_REFERER,
                                              WINHTTP_DEFAULT_ACCEPT_TYPES, requestFlags);
    if (hRequest == NULL)
    {
        const int err = static_cast<int>(::GetLastError());
        ::WinHttpCloseHandle(hConnect);
        ReleaseActiveHandles(item.id, NULL, NULL);
        const HttpResponse response = FinalizeFailure(err);
        log.Warn(logPrefix + " < " + ResultTag(response.result) + ": " + response.transportErrorText);
        return response;
    }

    // Never forward custom authentication headers or cookies to redirect targets.
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy)))
    {
        const DWORD error = GetLastError();
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        return MapFailure(error);
    }

    // 4) 超时 / TLS 协议 / 证书策略 / 请求头
    const int remain = remainingMs();
    ::WinHttpSetTimeouts(hRequest, remain, remain, remain, remain);

    // 显式启用 TLS 1.2+（Rocket.Chat 现代服务器要求；不依赖系统默认）
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
    protocols |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
    ::WinHttpSetOption(hRequest, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));

    if (ignoreCert && parsed.secure)
    {
        DWORD securityFlags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                              SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                              SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                              SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        ::WinHttpSetOption(hRequest, WINHTTP_OPTION_SECURITY_FLAGS, &securityFlags, sizeof(securityFlags));
        log.Warn(logPrefix + " 已忽略 TLS 证书错误（SetIgnoreCertificateErrors，仅限测试环境）");
    }

    for (const auto& header : item.request.headers)
    {
        const std::wstring line = BuildHeaderLine(header.first, header.second);
        if (line.empty())
        {
            log.Warn(logPrefix + " 忽略非法请求头（名称为空或含 CR/LF）");
            continue;
        }
        ::WinHttpAddRequestHeaders(hRequest, line.c_str(), -1, WINHTTP_ADDREQ_FLAG_ADD);
    }
    if (!item.request.body.empty() && !item.request.contentType.empty())
    {
        const std::wstring line = BuildHeaderLine("Content-Type", item.request.contentType);
        if (!line.empty())
        {
            ::WinHttpAddRequestHeaders(hRequest, line.c_str(), -1, WINHTTP_ADDREQ_FLAG_ADD);
        }
    }

    // 5) 领取句柄所有权（此后 Cancel/Shutdown/看门狗可窃取并中断），再发送请求。
    //    未设状态回调时 WinHttpSendRequest 为阻塞调用：发送完成或失败才返回。
    //    截止时间与请求句柄在同一临界区登记，保证"看门狗可见截止时间 ⇒ 句柄必可窃取"。
    bool deadlinePassedAtClaim = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_activeId = item.id;    // 重新断言在途标识（重试时上一次尝试的 ReleaseActiveHandles 已清零）
        m_hActiveConnect = hConnect;
        m_hActiveRequest = hRequest;
        m_activeDeadline = deadline;
        m_activeTimedOut = false;
        deadlinePassedAtClaim = (::GetTickCount64() >= deadline);
    }
    if (deadlinePassedAtClaim)
    {
        // 领取前即已到期（罕见：领取前均为本地快速调用）：不再发送，直接以超时收尾
        ReleaseActiveHandles(item.id, hConnect, hRequest);
        log.Info(logPrefix + " < Timeout（发送前截止时间已到）");
        return MakeFailure(HttpResult::Timeout, "请求超时");
    }
    if (IsAbortRequested())
    {
        ReleaseActiveHandles(item.id, hConnect, hRequest);
        log.Info(logPrefix + " < Cancelled（发送前取消）");
        return MakeFailure(HttpResult::Cancelled, "请求已取消");
    }

    // 注意：dwTotalLength 必须等于"所有 SendRequest 调用要写入的总字节数"——
    // 本实现单次发送整个 body，故有 body 时传 body.size()；传 0 会立即失败
    // ERROR_INVALID_PARAMETER(87)（MSDN：无 body 时才为 0）。
    const DWORD bodyLength = static_cast<DWORD>(item.request.body.size());
    const BOOL sent = ::WinHttpSendRequest(
        hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        item.request.body.empty() ? WINHTTP_NO_REQUEST_DATA
                                  : static_cast<LPVOID>(item.request.body.data()),
        bodyLength, bodyLength, 0);
    if (!sent)
    {
        const int err = static_cast<int>(::GetLastError());
        ReleaseActiveHandles(item.id, hConnect, hRequest);
        const HttpResponse response = FinalizeFailure(err);
        if (response.result == HttpResult::Cancelled)
        {
            log.Info(logPrefix + " < Cancelled: " + response.transportErrorText);
        }
        else
        {
            log.Warn(logPrefix + " < " + ResultTag(response.result) + ": " + response.transportErrorText);
        }
        return response;
    }

    // 6) 接收响应头（阻塞至响应头到达或接收超时/被中断）。
    //    不再此处重设 WinHttpSetTimeouts：实测在 SendRequest 返回后再调用会扰乱内部
    //    状态（错误 5023），且截止时间已由看门狗线程强制（发送前设置的超时仅作长超时兜底）。
    if (!::WinHttpReceiveResponse(hRequest, NULL))
    {
        const int err = static_cast<int>(::GetLastError());
        ReleaseActiveHandles(item.id, hConnect, hRequest);
        const HttpResponse response = FinalizeFailure(err);
        if (response.result == HttpResult::Cancelled)
        {
            log.Info(logPrefix + " < Cancelled（等待响应时取消）");
        }
        else
        {
            log.Warn(logPrefix + " < " + ResultTag(response.result) + ": " + response.transportErrorText);
        }
        return response;
    }

    // 7) 读取状态码与 Content-Type（失败不致命：状态码缺省 0，类型缺省空）
    HttpResponse response;
    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (::WinHttpQueryHeaders(hRequest,
                              WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
                              WINHTTP_NO_HEADER_INDEX))
    {
        response.statusCode = static_cast<int>(statusCode);
    }
    wchar_t contentTypeBuf[256] = {0};
    DWORD contentTypeLen = static_cast<DWORD>(sizeof(contentTypeBuf) / sizeof(contentTypeBuf[0]));
    if (::WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_TYPE,
                              WINHTTP_HEADER_NAME_BY_INDEX, contentTypeBuf, &contentTypeLen,
                              WINHTTP_NO_HEADER_INDEX))
    {
        response.contentType = WideToUtf8(contentTypeBuf);
    }

    SYSTEMTIME st{};
    FILETIME ft{};
    DWORD size = sizeof(st);
    if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_DATE | WINHTTP_QUERY_FLAG_SYSTEMTIME,
                            nullptr, &st, &size, nullptr) && SystemTimeToFileTime(&st, &ft))
    {
        ULARGE_INTEGER ticks{};
        ticks.LowPart = ft.dwLowDateTime;
        ticks.HighPart = ft.dwHighDateTime;
        response.serverTimeMs = static_cast<long long>(ticks.QuadPart / 10000) - 11644473600000LL;
    }

    // 8) 读取响应体：QueryDataAvailable/ReadData 循环直至响应结束。
    //    未设状态回调时两者为阻塞调用：有数据立即返回，无数据等待至到达/超时/EOF。
    for (;;)
    {
        if (IsAbortRequested())
        {
            ReleaseActiveHandles(item.id, hConnect, hRequest);
            log.Info(logPrefix + " < Cancelled（读取响应体时取消）");
            return MakeFailure(HttpResult::Cancelled, "请求已取消");
        }

        DWORD available = 0;
        if (!::WinHttpQueryDataAvailable(hRequest, &available))
        {
            const int err = static_cast<int>(::GetLastError());
            if (err == static_cast<int>(ERROR_HANDLE_EOF))
            {
                break;    // 响应体正常结束
            }
            ReleaseActiveHandles(item.id, hConnect, hRequest);
            const HttpResponse response = FinalizeFailure(err);
            if (response.result == HttpResult::Cancelled)
            {
                log.Info(logPrefix + " < Cancelled（读取响应体时取消）");
            }
            else
            {
                log.Warn(logPrefix + " < " + ResultTag(response.result) + ": " + response.transportErrorText);
            }
            return response;
        }
        if (available == 0)
        {
            break;    // 无更多数据（响应体已读完）
        }
        if (response.body.size() + available > MAX_RESPONSE_BODY_BYTES)
        {
            ReleaseActiveHandles(item.id, hConnect, hRequest);
            const std::string text = "响应体超过上限（" + std::to_string(MAX_RESPONSE_BODY_BYTES) + " 字节）";
            log.Warn(logPrefix + " < Transport: " + text);
            return MakeFailure(HttpResult::Transport, text, 0);
        }

        const DWORD toRead = (available > kReadChunkBytes) ? kReadChunkBytes : available;
        std::vector<char> buffer(toRead);
        DWORD bytesRead = 0;
        if (!::WinHttpReadData(hRequest, buffer.data(), toRead, &bytesRead))
        {
            const int err = static_cast<int>(::GetLastError());
            if (err == static_cast<int>(ERROR_HANDLE_EOF))
            {
                break;
            }
            ReleaseActiveHandles(item.id, hConnect, hRequest);
            const HttpResponse response = FinalizeFailure(err);
            if (response.result == HttpResult::Cancelled)
            {
                log.Info(logPrefix + " < Cancelled（读取响应体时取消）");
            }
            else
            {
                log.Warn(logPrefix + " < " + ResultTag(response.result) + ": " + response.transportErrorText);
            }
            return response;
        }
        if (bytesRead == 0)
        {
            break;    // 无进展（理论不发生），防死循环
        }
        response.body.append(buffer.data(), bytesRead);
    }

    // 9) 成功
    response.result = HttpResult::Ok;
    ReleaseActiveHandles(item.id, hConnect, hRequest);
    const ULONGLONG elapsed = ::GetTickCount64() - startTick;
    log.Debug(logPrefix + " < " + std::to_string(response.statusCode) + "（" +
              std::to_string(response.body.size()) + " 字节，" + std::to_string(elapsed) + " ms）");
    return response;
}

// ---------------------------------------------------------------------------
// 内部辅助
// ---------------------------------------------------------------------------

bool CHttpClient::IsAbortRequested() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_activeCancelled;
}

void CHttpClient::ReleaseActiveHandles(uint64_t itemId, HANDLE hConnect, HANDLE hRequest)
{
    bool connectOwned = false;
    bool requestOwned = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // 所有权协议：句柄可能已被 Cancel/Shutdown 窃取（对应槽位为 NULL），
        // 此时本线程不得重复关闭（见头文件所有权协议注释）。
        connectOwned = (m_hActiveConnect == hConnect);
        requestOwned = (m_hActiveRequest == hRequest);
        if (connectOwned)
        {
            m_hActiveConnect = NULL;
        }
        if (requestOwned)
        {
            m_hActiveRequest = NULL;
        }
        if (m_activeId == itemId)
        {
            m_activeId = 0;
            m_activeDeadline = 0;      // 尝试结束：看门狗停止跟踪本次截止时刻
            // 注意：此处**不清除** m_activeTimedOut——失败路径上 FinalizeFailure 在
            // ReleaseActiveHandles 之后调用，仍须读到看门狗置位的超时标记。该标记改由
            // 下一次 ExecuteOnce 开头复位（见其配置快照临界区），故不会跨请求串味。
        }
    }
    if (requestOwned && hRequest != NULL)
    {
        ::WinHttpCloseHandle(hRequest);
    }
    if (connectOwned && hConnect != NULL)
    {
        ::WinHttpCloseHandle(hConnect);
    }
}

HttpResponse CHttpClient::MakeFailure(HttpResult result, const std::string& text, int errorCode)
{
    HttpResponse response;
    response.result = result;
    response.statusCode = 0;
    response.transportErrorCode = errorCode;
    response.transportErrorText = text;
    return response;
}

HttpResponse CHttpClient::FinalizeFailure(int errorCode)
{
    // 一次性读取两个中止标记，避免两次加锁之间的状态漂移
    bool timedOut = false;
    bool cancelled = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        timedOut = m_activeTimedOut;
        cancelled = m_activeCancelled;
    }
    // 超时优先：看门狗已对该在途请求触发超时（置位并窃取/关闭句柄），则无论句柄中断
    // 产生何种错误码（可能是 OPERATION_CANCELLED / 无效句柄等），一律归类为 Timeout。
    if (timedOut)
    {
        return MakeFailure(HttpResult::Timeout, "请求超时", errorCode);
    }
    // 取消优先于其他分类：请求已被 Cancel/CancelAll/Shutdown 标记，或句柄被窃取关闭
    // 导致的失败（ERROR_WINHTTP_OPERATION_CANCELLED），一律按 Cancelled 上报
    if (cancelled || errorCode == ERROR_WINHTTP_OPERATION_CANCELLED)
    {
        return MakeFailure(HttpResult::Cancelled, "请求已取消", errorCode);
    }
    return MapFailure(errorCode);
}

HttpResponse CHttpClient::MapFailure(int errorCode)
{
    if (errorCode == ERROR_WINHTTP_TIMEOUT)
    {
        return MakeFailure(HttpResult::Timeout, "请求超时", errorCode);
    }
    if (errorCode == ERROR_WINHTTP_INVALID_URL || errorCode == ERROR_WINHTTP_UNRECOGNIZED_SCHEME)
    {
        return MakeFailure(HttpResult::InvalidUrl, "URL 非法", errorCode);
    }
    if (errorCode == ERROR_WINHTTP_OPERATION_CANCELLED)
    {
        return MakeFailure(HttpResult::Cancelled, "请求已取消", errorCode);
    }
    return MakeFailure(HttpResult::Transport, DescribeWinHttpError(errorCode), errorCode);
}
