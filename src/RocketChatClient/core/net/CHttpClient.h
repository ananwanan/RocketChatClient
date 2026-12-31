#pragma once

// WinHTTP 需要 windows.h 先行；LEAN_AND_MEAN 避免引入 winsock 1.0（与
// 测试工程的 winsock2.h 冲突），NOMINMAX 避免 windef.h 的 min/max 宏
// 与 std::min/std::max 冲突。core 层严禁 MFC（见 AGENTS.md 分层铁律）。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#include "NetworkPolicy.h"

#include <condition_variable>
#include <deque>
#include <memory>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

/// \brief 一次 HTTP 请求的结果分类。
///
/// Ok 表示"拿到了 HTTP 响应"，业务成败由 HttpResponse::statusCode 决定；
/// 其余取值表示未取得响应（传输层/控制层失败），statusCode 为 0。
enum class HttpResult
{
    Ok,          ///< 请求完成并取得 HTTP 响应（含 4xx/5xx，由调用方判断）
    Timeout,     ///< 超过请求超时（HttpResponse::transportErrorCode 为 系统错误码）
    Cancelled,   ///< 被取消（Cancel / CancelAll / Shutdown 触发）
    Transport,   ///< 传输层失败：DNS 解析失败、连接被拒/重置、TLS 握手失败、响应超限等
    InvalidUrl,  ///< URL 非法（仅支持 http/https，且必须含主机名）
    Internal,    ///< 内部错误（WinRT 会话创建失败等系统资源问题）
};

/// \brief 附加请求头列表（名称: 值）。名称/值中的 CR/LF 会被拒绝，防止头注入。
using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

/// 下载进度以本次尝试已读取的响应体字节数计，重试时从零开始。
struct DownloadProgress
{
    uint64_t received = 0;
    uint64_t total = 0;  ///< 未知长度或无法按解压后字节数计算时为零。
};

/// 在 HTTP 工作线程上报告读取进度。操作是否成功仍以完成回调为准。
using DownloadProgressCallback = std::function<void(DownloadProgress)>;

/// \brief 一次 HTTP 请求的描述。
struct HttpRequest
{
    std::string method = "GET";  ///< HTTP 方法（GET/POST/PUT/DELETE/PATCH/HEAD/OPTIONS）
    std::string url;             ///< 完整 URL（UTF-8，需已做百分号编码），如 https://chat.example.com/api/v1/login
    std::string body;            ///< 请求体（UTF-8 原始字节；GET 通常为空）
    std::string contentType = "application/json";  ///< 请求体非空时写入的 Content-Type
    HttpHeaders headers;                           ///< 附加请求头（如 X-Auth-Token / X-User-Id，B1 使用）
    int timeoutMs = 0;                             ///< 本次请求总超时（毫秒）；<=0 表示用客户端默认值
    DownloadProgressCallback downloadProgress;     ///< 可选，仅报告 HTTP 200 的响应体读取进度
};

/// \brief 一次 HTTP 请求的结果。
struct HttpResponse
{
    HttpResult result = HttpResult::Ok;  ///< 结果分类
    int statusCode = 0;                  ///< HTTP 状态码（200/401/500...）；result != Ok 时为 0
    std::string body;                    ///< 响应体（UTF-8 原始字节，未做任何解析）
    long long serverTimeMs = 0;          ///< HTTP Date，避免本地时钟偏差导致丢消息
    std::string contentType;             ///< 响应 Content-Type（服务器未提供时为空）
    int transportErrorCode = 0;          ///< result 为 Timeout/Transport 时的 HRESULT/Win32 错误码
    std::string transportErrorText;      ///< 错误可读描述（UTF-8，供 UI 提示与日志）
};

/// \brief 请求完成回调。
///
/// 【线程约定】回调在工作线程上触发（非调用者/UI 线程）。回调内严禁直接操作
/// UI（AGENTS.md 线程模型）：UI 层应捕获 HWND/weak_ptr 等，经 PostMessage 或
/// std::function 投递回主线程处理。回调内抛出的异常会被客户端捕获并记录日志，
/// 不会影响后续请求。
using HttpCallback = std::function<void(const HttpResponse&)>;

/// Windows.Web.Http 工作线程。队列按 FIFO 串行完成，每项只回调一次。
/// 超时覆盖发送、响应头和分块读取。只为 GET / HEAD 允许显式传输重试。
/// 禁止自动重定向、共享 Cookie 和 HTTP 磁盘缓存。凭据由 API 层逐请求添加。
class CHttpClient
{
public:
    /// \brief 默认请求总超时（毫秒）
    static constexpr int DEFAULT_TIMEOUT_MS = 30000;
    /// \brief 排队 + 在途请求数上限（防止调用方失控导致内存无限增长）
    static constexpr size_t MAX_PENDING_REQUESTS = 256;
    /// \brief 传输失败自动重试次数上限（SetTransportRetryCount 的夹取范围）
    static constexpr int MAX_TRANSPORT_RETRIES = 5;
    /// \brief 单个响应体大小上限（64MB，超限以 Transport 失败处理，防恶意/异常超大响应）
    static constexpr size_t MAX_RESPONSE_BODY_BYTES = 64ull * 1024 * 1024;

    CHttpClient();
    ~CHttpClient();

    CHttpClient(const CHttpClient&) = delete;
    CHttpClient& operator=(const CHttpClient&) = delete;

    /// \brief 启动 HTTP 工作线程（可重复调用；已初始化时直接返回 true）。
    ///        Shutdown() 之后可再次 Initialize()。
    /// \param errorMessage 可选输出参数：失败原因（UTF-8）。
    /// \return 成功返回 true；线程启动失败返回 false。
    bool Initialize(std::string* errorMessage = nullptr);

    /// \brief 关闭客户端：中断在途请求、标记全部排队请求取消，等待工作线程
    ///        投递完所有 Cancelled 回调后退出，并释放全部句柄。可重复调用（幂等）。
    ///        Shutdown 返回后不会再有回调投递（契约见类注释【Shutdown 语义】）。
    void Shutdown();

    /// \brief 是否已初始化（Initialize 成功且未 Shutdown）。
    bool IsInitialized() const;

    /// \brief 入队一个请求（FIFO，串行执行）。立即返回，不阻塞调用线程。
    /// \param request 请求描述（url 必填；method 缺省 GET）。
    /// \param callback 完成回调（在工作线程触发，见 HttpCallback 线程约定）；不可为空。
    /// \return 请求 ID（>0，进程内单调递增）；返回 0 表示入队失败
    ///         （未初始化 / 正在关闭 / 回调为空 / 队列已满），此时**不会**有任何回调。
    ///         URL 非法不在入队阶段拦截：仍分配 ID 并入队，由回调返回 InvalidUrl，
    ///         保证"入队成功 ⇒ 必有一次回调"（Shutdown 前入队的请求亦然，
    ///         其回调在 Shutdown 返回前投递完毕）。
    uint64_t Request(const HttpRequest& request, HttpCallback callback);

    /// \brief 入队一个 GET 请求（便捷封装）。语义同 Request。
    uint64_t Get(const std::string& url, HttpCallback callback, const HttpHeaders& headers = HttpHeaders());

    /// \brief 入队一个 POST 请求（便捷封装），请求体按 UTF-8 发送，
    ///        Content-Type 默认 application/json。语义同 Request。
    uint64_t Post(
        const std::string& url,
        const std::string& body,
        HttpCallback callback,
        const HttpHeaders& headers = HttpHeaders());

    /// \brief 取消指定请求（排队中或在途均可）。
    /// \return true 表示请求存在并已标记取消（在途请求会被立即中断）；
    ///         false 表示请求不存在（已完成/已出队/ID 无效）。
    ///         被取消的请求仍会以 result=Cancelled 回调恰好一次。
    bool Cancel(uint64_t requestId);

    /// \brief 取消全部排队与在途请求（各自以 Cancelled 回调一次）。
    void CancelAll();

    /// \brief 当前排队 + 在途请求数。
    size_t PendingCount() const;

    /// \brief 设置默认请求总超时（毫秒，<=0 视为 DEFAULT_TIMEOUT_MS）。默认 30000。
    void SetDefaultTimeoutMs(int timeoutMs);

    /// \brief 设置传输失败（Timeout/Transport）自动重试次数，夹取到
    ///        [0, MAX_TRANSPORT_RETRIES]。默认 0（关闭）。仅 GET/HEAD 瞬态错误重试，
    ///        退避与所有尝试共用请求总超时；POST 等写操作从不自动重放。
    void SetTransportRetryCount(int count);

    /// \brief 设置 User-Agent（UTF-8）。须在 Initialize 之前调用（会话创建时固化）。
    void SetUserAgent(const std::string& userAgent);

    /// \brief 是否使用系统代理（Windows 系统代理设置）。默认 true。
    ///        单元测试/纯内网直连可设 false。运行时修改从下次尝试开始生效。
    void SetUseSystemProxy(bool useSystemProxy);

    /// \brief 是否忽略 TLS 证书错误（自签/过期/主机名不匹配）。默认 false。
    ///        **仅供内网测试环境**；开启后中间人风险由使用方承担。可运行时切换。
    void SetIgnoreCertificateErrors(bool ignore);

    /// \brief 将 HRESULT/Win32 错误码转为可读描述（UTF-8，含错误码数值）。
    static std::string DescribeWinHttpError(int errorCode);

private:
    /// \brief 队列项（仅工作线程与入队/取消路径在互斥量下访问）。
    struct QueueItem
    {
        uint64_t id = 0;         ///< 请求 ID
        HttpRequest request;     ///< 请求描述
        HttpCallback callback;   ///< 完成回调
        bool cancelled = false;  ///< 排队期间被 Cancel/CancelAll 标记
    };

    /// \brief 工作线程主体：串行消费队列直至 Shutdown。
    void WorkerMain();

    /// \brief 执行单个请求（含传输失败自动重试）。
    HttpResponse ExecuteWithRetry(QueueItem& item);

    /// \brief 执行单次请求尝试（解析 URL → 连接 → 发送 → 收响应 → 读体）。
    HttpResponse ExecuteOnce(QueueItem& item, ULONGLONG deadline);
    bool IsAbortRequested() const;

    /// \brief 构造一个失败结果（result + 可读文本，可选 系统错误码）。
    static HttpResponse MakeFailure(HttpResult result, const std::string& text, int errorCode = 0);

    // ---- 配置项（m_mutex 保护）----
    std::wstring m_userAgent = L"RocketChatClient/2.0";
    bool m_useSystemProxy = NetworkPolicy::USE_SYSTEM_PROXY;
    bool m_ignoreCertificateErrors = false;
    int m_defaultTimeoutMs = DEFAULT_TIMEOUT_MS;
    int m_transportRetryCount = 0;

    // ---- 运行时状态（m_mutex 保护）----
    struct Transport;
    std::unique_ptr<Transport> m_transport;  // 仅工作线程访问，先于 WinRT apartment 释放
    std::condition_variable m_wake;
    std::thread m_worker;
    bool m_running = false, m_shutdown = false, m_activeCancelled = false;
    std::deque<QueueItem> m_queue;
    uint64_t m_nextId = 1, m_activeId = 0;

    mutable std::mutex m_mutex;   ///< 保护以上全部成员
    std::mutex m_lifecycleMutex;  ///< 生命周期锁：串行化 Initialize/Shutdown（含工作线程 join），
                                  ///< 加锁顺序固定为 m_lifecycleMutex → m_mutex，无死锁风险
};
