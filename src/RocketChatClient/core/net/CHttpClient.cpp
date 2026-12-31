#include "CHttpClient.h"
#include "core/util/CLogger.h"
#include <algorithm>
#include <chrono>
#include <future>
#include <roapi.h>
#include <stdexcept>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Security.Cryptography.Certificates.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <winrt/Windows.Web.Http.Filters.h>
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "winhttp.lib")  // WinHttpCrackUrl, DDP

namespace http = winrt::Windows::Web::Http;
namespace filters = http::Filters;
namespace streams = winrt::Windows::Storage::Streams;

namespace
{
struct Cancelled
{
};

struct TimedOut
{
};

// 同一个截止时间覆盖响应头和每次 ReadAsync。迟到的回调只持有完成信号。
template <class Operation, class Stop>
auto Await(const Operation& operation, ULONGLONG deadline, Stop stopped)
{
    auto signal = std::make_shared<std::promise<void>>();
    auto ready = signal->get_future();
    operation.Completed([signal](auto const&, auto) { signal->set_value(); });
    for (;;)
    {
        const auto now = GetTickCount64();
        if (stopped() || now >= deadline)
        {
            try
            {
                operation.Cancel();
            }
            catch (...)
            {
            }
            if (stopped())
                throw Cancelled{};
            throw TimedOut{};
        }
        if (ready.wait_for(std::chrono::milliseconds(std::min<ULONGLONG>(20, deadline - now))) ==
            std::future_status::ready)
            return operation.GetResults();
    }
}

bool InvalidField(const std::string& text)
{
    return text.find_first_of("\r\n\0", 0, 3) != std::string::npos;
}

/// \brief UTF-8 转 UTF-16（与 CLogger 内部实现一致）
std::wstring Utf8ToWide(const std::string& text)
{
    if (text.empty())
    {
        return std::wstring();
    }
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (len <= 0)
    {
        return std::wstring();
    }
    std::wstring wide(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &wide[0], len);
    return wide;
}

/// \brief UTF-16 转 UTF-8（与 CLogger 内部实现一致）
std::string WideToUtf8(const std::wstring& text)
{
    if (text.empty())
    {
        return std::string();
    }
    const int len =
        ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0)
    {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(len), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &utf8[0], len, nullptr, nullptr);
    return utf8;
}

/// \brief 结果分类的可读标签（日志用）
const char* ResultTag(HttpResult result)
{
    switch (result)
    {
    case HttpResult::Ok:
        return "Ok";
    case HttpResult::Timeout:
        return "Timeout";
    case HttpResult::Cancelled:
        return "Cancelled";
    case HttpResult::Transport:
        return "Transport";
    case HttpResult::InvalidUrl:
        return "InvalidUrl";
    case HttpResult::Internal:
        return "Internal";
    default:
        return "Unknown";
    }
}

}  // namespace

// ---------------------------------------------------------------------------

struct CHttpClient::Transport
{
    http::HttpClient client{nullptr};
    bool proxy, ignore;

    Transport(bool useProxy, bool insecure) : proxy(useProxy), ignore(insecure)
    {
        filters::HttpBaseProtocolFilter filter;
        filter.AllowAutoRedirect(false);
        filter.AllowUI(false);
        filter.UseProxy(proxy);
        filter.AutomaticDecompression(true);
        filter.CookieUsageBehavior(filters::HttpCookieUsageBehavior::NoCookies);
        filter.CacheControl().ReadBehavior(filters::HttpCacheReadBehavior::NoCache);
        filter.CacheControl().WriteBehavior(filters::HttpCacheWriteBehavior::NoCache);
        if (ignore)
        {
            using Error = winrt::Windows::Security::Cryptography::Certificates::ChainValidationResult;
            auto errors = filter.IgnorableServerCertificateErrors();
            errors.Append(Error::Untrusted);
            errors.Append(Error::Expired);
            errors.Append(Error::InvalidName);
        }
        client = http::HttpClient(filter);
    }
};

CHttpClient::CHttpClient() = default;

CHttpClient::~CHttpClient()
{
    Shutdown();
}

bool CHttpClient::Initialize(std::string* error)
{
    std::lock_guard lifecycle(m_lifecycleMutex);
    std::lock_guard lock(m_mutex);
    if (m_running)
        return true;
    m_shutdown = false;
    try
    {
        m_worker = std::thread(&CHttpClient::WorkerMain, this);
    }
    catch (...)
    {
        if (error)
            *error = "无法启动 HTTP 工作线程";
        return false;
    }
    m_running = true;
    return true;
}

void CHttpClient::Shutdown()
{
    std::lock_guard lifecycle(m_lifecycleMutex);
    {
        std::lock_guard lock(m_mutex);
        if (!m_running)
            return;
        m_shutdown = true;
        for (auto& item : m_queue)
            item.cancelled = true;
    }
    m_wake.notify_all();
    m_worker.join();
    std::lock_guard lock(m_mutex);
    m_running = false;
}

bool CHttpClient::IsInitialized() const
{
    std::lock_guard lock(m_mutex);
    return m_running && !m_shutdown;
}

uint64_t CHttpClient::Request(const HttpRequest& request, HttpCallback callback)
{
    if (!callback)
    {
        return 0;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_running)
    {
        return 0;  // 未初始化
    }
    if (m_shutdown)
    {
        return 0;  // 正在关闭：拒绝新请求（保证已入队请求的回调契约）
    }
    const size_t pending = m_queue.size() + (m_activeId != 0 ? 1 : 0);
    if (pending >= MAX_PENDING_REQUESTS)
    {
        CLogger::Instance().Warn("HTTP 请求队列已满（上限 " + std::to_string(MAX_PENDING_REQUESTS) + "），拒绝新请求");
        return 0;
    }

    QueueItem item;
    item.id = m_nextId++;
    item.request = request;
    item.callback = std::move(callback);
    const uint64_t id = item.id;
    m_queue.push_back(std::move(item));
    m_wake.notify_one();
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

uint64_t CHttpClient::Post(
    const std::string& url,
    const std::string& body,
    HttpCallback callback,
    const HttpHeaders& headers)
{
    HttpRequest request;
    request.method = "POST";
    request.url = url;
    request.body = body;
    request.headers = headers;
    return Request(request, std::move(callback));
}

bool CHttpClient::Cancel(uint64_t id)
{
    std::lock_guard lock(m_mutex);
    if (!id || m_shutdown)
        return false;
    if (id == m_activeId)
    {
        m_activeCancelled = true;
        m_wake.notify_all();
        return true;
    }
    for (auto& item : m_queue)
        if (item.id == id)
            return item.cancelled = true;
    return false;
}

void CHttpClient::CancelAll()
{
    std::lock_guard lock(m_mutex);
    if (m_activeId)
        m_activeCancelled = true;
    for (auto& item : m_queue)
        item.cancelled = true;
    m_wake.notify_all();
}

bool CHttpClient::IsAbortRequested() const
{
    std::lock_guard lock(m_mutex);
    return m_activeCancelled || m_shutdown;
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
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL,
        static_cast<DWORD>(errorCode), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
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

    std::string result = "HTTP 传输错误 " + std::to_string(errorCode);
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
    const auto hr = ::RoInitialize(RO_INIT_MULTITHREADED);
    for (;;)
    {
        QueueItem item;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this] { return m_shutdown || !m_queue.empty(); });
            if (m_queue.empty())
                break;
            item = std::move(m_queue.front());
            m_queue.pop_front();
            m_activeId = item.id;
            m_activeCancelled = item.cancelled;
        }
        const auto started = GetTickCount64();
        HttpResponse response;
        try
        {
            response = FAILED(hr) ? MakeFailure(HttpResult::Internal, "WinRT 初始化失败", hr) : ExecuteWithRetry(item);
        }
        catch (...)
        {
            response = MakeFailure(HttpResult::Internal, "HTTP 处理失败");
        }
        {
            std::lock_guard lock(m_mutex);
            if (m_activeCancelled || m_shutdown)
                response = MakeFailure(HttpResult::Cancelled, "请求已取消");
            m_activeId = 0;
        }
        // 不记录 URL（查询、路径可能含令牌）、头、正文或来自服务端的异常文本。
        CLogger::Instance().Write(
            response.result == HttpResult::Cancelled
                ? LogLevel::Debug
                : (response.result != HttpResult::Ok || response.statusCode >= 400 ? LogLevel::Error : LogLevel::Debug),
            "HTTP[" + std::to_string(item.id) + "] complete result=" + ResultTag(response.result) + " status=" +
                std::to_string(response.statusCode) + " code=" + std::to_string(response.transportErrorCode) +
                " bytes=" + std::to_string(response.body.size()) +
                " elapsed_ms=" + std::to_string(GetTickCount64() - started));
        try
        {
            item.callback(response);
        }
        catch (...)
        {
            CLogger::Instance().Error("HTTP 回调异常");
        }
    }
    m_transport.reset();
    if (SUCCEEDED(hr))
        ::RoUninitialize();
}

HttpResponse CHttpClient::ExecuteWithRetry(QueueItem& item)
{
    int maxRetries = 0;
    int timeout = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        maxRetries = std::max(0, std::min(m_transportRetryCount, MAX_TRANSPORT_RETRIES));
        timeout = item.request.timeoutMs > 0 ? item.request.timeoutMs : m_defaultTimeoutMs;
    }
    const auto deadline = GetTickCount64() + (timeout > 0 ? timeout : DEFAULT_TIMEOUT_MS);

    CLogger& log = CLogger::Instance();
    for (int attempt = 0;; ++attempt)
    {
        if (IsAbortRequested())
        {
            return MakeFailure(HttpResult::Cancelled, "请求已取消");
        }

        HttpResponse response = ExecuteOnce(item, deadline);
        if (response.result == HttpResult::Ok || response.result == HttpResult::Cancelled)
        {
            return response;  // 终态：成功 / 已取消
        }
        // 取消优先：尝试失败（含 InvalidUrl/超限等不重试错误）期间请求被取消，
        // 一律以 Cancelled 上报，兑现"被取消的请求必以 Cancelled 回调"契约。
        // （成功响应不受此影响：Cancel 对已完成请求返回 false，不会误判。）
        if (IsAbortRequested())
        {
            return MakeFailure(HttpResult::Cancelled, "请求已取消", response.transportErrorCode);
        }
        if (response.result == HttpResult::InvalidUrl || response.result == HttpResult::Internal)
        {
            return response;  // 终态：不可重试错误
        }

        // 仅 Timeout / Transport 可重试（4xx/5xx 是有效 HTTP 响应，一律不重试）
        if (attempt >= maxRetries || (item.request.method != "GET" && item.request.method != "HEAD") ||
            !NetworkPolicy::TransientError(response.transportErrorCode))
        {
            return response;
        }
        const auto now = GetTickCount64();
        if (now >= deadline)
            return MakeFailure(HttpResult::Timeout, "请求总超时", ERROR_TIMEOUT);
        const auto delay = (std::min<ULONGLONG>)(NetworkPolicy::RetryDelayMs(attempt), deadline - now);
        log.Warn(
            "HTTP[" + std::to_string(item.id) + "] retry=" + std::to_string(attempt + 1) +
            " code=" + std::to_string(response.transportErrorCode) + " delay_ms=" + std::to_string(delay));
        std::unique_lock lock(m_mutex);
        if (m_wake.wait_for(lock, std::chrono::milliseconds(delay), [this] { return m_shutdown || m_activeCancelled; }))
            return MakeFailure(HttpResult::Cancelled, "请求已取消");
        if (GetTickCount64() >= deadline)
            return MakeFailure(HttpResult::Timeout, "请求总超时", ERROR_TIMEOUT);
    }
}

HttpResponse CHttpClient::ExecuteOnce(QueueItem& item, ULONGLONG deadline)
{
    const auto& req = item.request;
    std::wstring agent;
    bool proxy, ignore;
    {
        std::lock_guard lock(m_mutex);
        proxy = m_useSystemProxy;
        ignore = m_ignoreCertificateErrors;
        agent = m_userAgent;
    }
    CLogger::Instance().Debug("HTTP[" + std::to_string(item.id) + "] attempt proxy=" + (proxy ? "system" : "direct"));
    const auto stop = [this] {
        return IsAbortRequested();
    };
    winrt::Windows::Foundation::Uri uri{nullptr};
    try
    {
        if (InvalidField(req.url) || req.url.find('\\') != std::string::npos ||
            req.url.find("://") == std::string::npos)
            throw std::invalid_argument("url");
        uri = winrt::Windows::Foundation::Uri(winrt::to_hstring(req.url));
        if ((uri.SchemeName() != L"http" && uri.SchemeName() != L"https") || uri.Host().empty() ||
            !uri.UserName().empty() || !uri.Password().empty())
            return MakeFailure(HttpResult::InvalidUrl, "仅允许不含凭据的 HTTP(S) 地址");
    }
    catch (...)
    {
        return MakeFailure(HttpResult::InvalidUrl, "URL 无效");
    }

    try
    {
        if (!m_transport || m_transport->proxy != proxy || m_transport->ignore != ignore)
            m_transport = std::make_unique<Transport>(proxy, ignore);
        http::HttpRequestMessage message{http::HttpMethod(winrt::to_hstring(req.method)), uri};
        auto headers = message.Headers();
        if (agent.find_first_of(L"\r\n\0", 0, 3) != std::wstring::npos ||
            !headers.TryAppendWithoutValidation(L"User-Agent", agent))
            return MakeFailure(HttpResult::Internal, "User-Agent 无效");
        for (const auto& [key, value] : req.headers)
        {
            if (key.empty() || InvalidField(key) || InvalidField(value) ||
                !headers.TryAppendWithoutValidation(winrt::to_hstring(key), winrt::to_hstring(value)))
                return MakeFailure(HttpResult::Internal, "请求头无效");
        }
        if (!req.body.empty())
        {
            if (req.body.size() > UINT32_MAX || InvalidField(req.contentType))
                return MakeFailure(HttpResult::Internal, "请求体参数无效");
            const auto n = static_cast<UINT32>(req.body.size());
            streams::Buffer buffer(n);
            buffer.Length(n);
            memcpy(buffer.data(), req.body.data(), n);
            http::HttpBufferContent content(buffer);
            if (!req.contentType.empty())
                content.Headers().ContentType(
                    http::Headers::HttpMediaTypeHeaderValue::Parse(winrt::to_hstring(req.contentType)));
            message.Content(content);
        }
        if (stop())
            throw Cancelled{};
        if (GetTickCount64() >= deadline)
            throw TimedOut{};
        auto response = Await(
            m_transport->client.SendRequestAsync(message, http::HttpCompletionOption::ResponseHeadersRead), deadline,
            stop);
        HttpResponse result;
        result.statusCode = static_cast<int>(response.StatusCode());
        if (auto date = response.Headers().Date())
            result.serverTimeMs = date.Value().time_since_epoch().count() / 10000 - 11644473600000LL;
        auto content = response.Content();
        if (!content || req.method == "HEAD" || result.statusCode == 204 || result.statusCode == 304)
            return result;
        if (auto mime = content.Headers().ContentType())
            result.contentType = winrt::to_string(mime.ToString());
        const auto length = content.Headers().ContentLength();
        const uint64_t size = length ? length.Value() : 0;
        if (size > MAX_RESPONSE_BODY_BYTES)
            return MakeFailure(HttpResult::Transport, "响应超过 64 MiB");
        // 自动解压后的字节数可能与传输长度不同。各次尝试分别计数，避免重试时累加。
        bool tracking = req.downloadProgress && result.statusCode == 200;
        const uint64_t total = tracking && !content.Headers().HasKey(L"Content-Encoding") ? size : 0;
        uint64_t nextReport = 0, reported = 0;
        const auto report = [&](bool finished) {
            if (!tracking || (finished && reported == result.body.size()))
                return;
            const auto now = GetTickCount64();
            if (!finished && now < nextReport)
                return;
            if (stop())
                throw Cancelled{};
            nextReport = now + 100;
            reported = result.body.size();
            try
            {
                req.downloadProgress({reported, reported <= total ? total : 0});
            }
            catch (...)
            {
                tracking = false;
                CLogger::Instance().Warn("下载进度回调异常");
            }
        };
        report(false);
        auto stream = Await(content.ReadAsInputStreamAsync(), deadline, stop);
        streams::Buffer block(65536);
        for (;;)
        {
            block.Length(0);
            auto data =
                Await(stream.ReadAsync(block, block.Capacity(), streams::InputStreamOptions::Partial), deadline, stop);
            if (!data.Length())
                break;
            if (data.Length() > MAX_RESPONSE_BODY_BYTES - result.body.size())
                return MakeFailure(HttpResult::Transport, "响应超过 64 MiB");
            result.body.append(reinterpret_cast<const char*>(data.data()), data.Length());
            report(false);
        }
        report(true);
        return result;
    }
    catch (Cancelled&)
    {
        return MakeFailure(HttpResult::Cancelled, "请求已取消");
    }
    catch (TimedOut&)
    {
        return MakeFailure(HttpResult::Timeout, "请求超时", ERROR_TIMEOUT);
    }
    catch (const winrt::hresult_error& e)
    {
        const HRESULT hr = e.code();
        if (HRESULT_CODE(hr) == ERROR_WINHTTP_TIMEOUT || hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT))
            return MakeFailure(HttpResult::Timeout, "请求超时", hr);
        return MakeFailure(HttpResult::Transport, DescribeWinHttpError(hr), hr);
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
