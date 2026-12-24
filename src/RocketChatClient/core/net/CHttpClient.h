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

#include <deque>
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
    Ok,           ///< 请求完成并取得 HTTP 响应（含 4xx/5xx，由调用方判断）
    Timeout,      ///< 超过请求超时（HttpResponse::transportErrorCode 为 WinHTTP 错误码）
    Cancelled,    ///< 被取消（Cancel / CancelAll / Shutdown 触发）
    Transport,    ///< 传输层失败：DNS 解析失败、连接被拒/重置、TLS 握手失败、响应超限等
    InvalidUrl,   ///< URL 非法（仅支持 http/https，且必须含主机名）
    Internal,     ///< 内部错误（WinHTTP 句柄创建失败等系统资源问题）
};

/// \brief 附加请求头列表（名称: 值）。名称/值中的 CR/LF 会被拒绝，防止头注入。
using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

/// \brief 一次 HTTP 请求的描述。
struct HttpRequest
{
    std::string method = "GET";              ///< HTTP 方法（GET/POST/PUT/DELETE/PATCH/HEAD/OPTIONS）
    std::string url;                         ///< 完整 URL（UTF-8，需已做百分号编码），如 https://chat.example.com/api/v1/login
    std::string body;                        ///< 请求体（UTF-8 原始字节；GET 通常为空）
    std::string contentType = "application/json"; ///< 请求体非空时写入的 Content-Type
    HttpHeaders headers;                     ///< 附加请求头（如 X-Auth-Token / X-User-Id，B1 使用）
    int timeoutMs = 0;                       ///< 本次请求总超时（毫秒）；<=0 表示用客户端默认值
};

/// \brief 一次 HTTP 请求的结果。
struct HttpResponse
{
    HttpResult result = HttpResult::Ok;      ///< 结果分类
    int statusCode = 0;                      ///< HTTP 状态码（200/401/500...）；result != Ok 时为 0
    std::string body;                        ///< 响应体（UTF-8 原始字节，未做任何解析）
    long long serverTimeMs = 0;  ///< HTTP Date，避免本地时钟偏差导致丢消息
    std::string contentType;                 ///< 响应 Content-Type（服务器未提供时为空）
    int transportErrorCode = 0;              ///< result 为 Timeout/Transport 时的 WinHTTP/Win32 错误码
    std::string transportErrorText;          ///< 错误可读描述（UTF-8，供 UI 提示与日志）
};

/// \brief 请求完成回调。
///
/// 【线程约定】回调在工作线程上触发（非调用者/UI 线程）。回调内严禁直接操作
/// UI（AGENTS.md 线程模型）：UI 层应捕获 HWND/weak_ptr 等，经 PostMessage 或
/// std::function 投递回主线程处理。回调内抛出的异常会被客户端捕获并记录日志，
/// 不会影响后续请求。
using HttpCallback = std::function<void(const HttpResponse&)>;

/// \brief 异步 HTTP 客户端（WinHTTP 封装，里程碑 A4）。
///
/// 【架构】WinHTTP 原生异步为状态回调模型（WinHttpSendRequest 无等待句柄参数），
/// 直接封装回调状态机复杂且易错。CHttpClient 采用更简单可控的方案：
/// **每个实例一条专用工作线程 + FIFO 串行请求队列**（同一时刻最多一个在途请求）：
/// - Request/Get/Post 入队后立即返回请求 ID，调用方（UI 线程）永不阻塞；
/// - 工作线程串行执行请求（WinHttpSendRequest → ReceiveResponse → 读响应体），
///   完成后在工作线程触发回调（每个入队请求恰好回调一次）；
/// - 该客户端面向 Rocket.Chat REST 的低并发场景（登录、5s 轮询等），串行队列
///   足够且保证请求顺序；高并发需求出现时可再引入多工作线程。
///
/// 【超时】每次尝试有总超时（默认 30s，可按请求覆盖），超时回调 result=Timeout。
/// 实现要点：WinHTTP 的 WinHttpSetTimeouts 对**短超时不可靠**（实测 WinHttpSendRequest
/// 会阻塞至服务器响应，设定的毫秒级超时常被忽略，且延迟不确定），故不能单纯依赖它。
/// 本类采用**截止时间看门狗线程**（kWatchdogIntervalMs 轮询）：在途请求到达截止时间时，
/// 按与 Cancel 相同的所有权协议"窃取并关闭请求句柄"，中断工作线程阻塞中的 WinHTTP 调用
/// （该机制已被取消测试验证可立即打断），再依 m_activeTimedOut 标记将结果归类为 Timeout。
/// WinHttpSetTimeouts 仍作为长超时的兜底保留。
///
/// 【取消】Cancel(id)/CancelAll()：排队中的请求出队时直接以 Cancelled 回调；
/// 在途请求通过"互斥量下转移请求句柄所有权 + WinHttpCloseHandle"中断阻塞中的
/// WinHTTP 调用（失败错误码 ERROR_WINHTTP_OPERATION_CANCELLED），随即以 Cancelled 回调。
///
/// 【重试】SetTransportRetryCount(n)（默认 0=关闭）：仅对 Timeout/Transport 类失败
/// 自动重试。**POST 带请求体时请保持关闭**（超时重试可能造成消息重复发送）；
/// 幂等 GET（轮询/拉历史）可开启 1~2 次。HTTP 状态码响应（4xx/5xx）一律不重试。
///
/// 【401 重登】本类不感知登录语义：401 会以 result=Ok、statusCode=401 回调，
/// 由 B1 的 RocketChatClientApi 决定"自动重登一次再重放"。
///
/// 【Shutdown 语义】Shutdown() 返回前保证：在途请求与其前所有已入队请求均恰好
/// 投递一次回调（在途/排队 → Cancelled）。Shutdown 开始后才发起的入队被拒绝
/// （Request 返回 0）。调用方须保证回调引用的对象存活至 Shutdown 返回。
///
/// 【安全】日志只记录方法/URL/状态码/字节数/耗时，绝不记录请求体、响应体与
/// 请求头（防止密码/authToken 落日志，见 AGENTS.md 安全条款）。默认启用 TLS 1.2+；
/// SetIgnoreCertificateErrors(true) 仅供内网自签证书测试环境，生产勿开。
///
/// 【线程安全】所有公有方法均可在任意线程调用（内部互斥量保护）；回调在工作
/// 线程触发且绝不持有内部锁（回调可安全地再调用本客户端的其他方法）。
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

private:
    /// \brief 截止时间看门狗的轮询间隔（毫秒）。越短超时打断越及时，但唤醒更频繁；
    ///        20ms 在"400ms 级超时的打断精度"与"空闲开销"间取得平衡。
    static constexpr ULONGLONG kWatchdogIntervalMs = 20;

public:

    CHttpClient();
    ~CHttpClient();

    CHttpClient(const CHttpClient&) = delete;
    CHttpClient& operator=(const CHttpClient&) = delete;

    /// \brief 创建 WinHTTP 会话并启动工作线程（可重复调用；已初始化时直接返回 true）。
    ///        Shutdown() 之后可再次 Initialize()。
    /// \param errorMessage 可选输出参数：失败原因（UTF-8）。
    /// \return 成功返回 true；WinHttpOpen/CreateEvent 失败返回 false。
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
    uint64_t Post(const std::string& url, const std::string& body, HttpCallback callback,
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
    ///        [0, MAX_TRANSPORT_RETRIES]。默认 0（关闭）。POST 带体请求勿开启。
    void SetTransportRetryCount(int count);

    /// \brief 设置 User-Agent（UTF-8）。须在 Initialize 之前调用（会话创建时固化）。
    void SetUserAgent(const std::string& userAgent);

    /// \brief 是否使用系统代理（WinHTTP 默认代理设置）。默认 true。
    ///        须在 Initialize 之前调用。单元测试/纯内网直连可设 false。
    void SetUseSystemProxy(bool useSystemProxy);

    /// \brief 是否忽略 TLS 证书错误（自签/过期/主机名不匹配）。默认 false。
    ///        **仅供内网测试环境**；开启后中间人风险由使用方承担。可运行时切换。
    void SetIgnoreCertificateErrors(bool ignore);

    /// \brief 将 WinHTTP/Win32 错误码转为可读描述（UTF-8，含错误码数值）。
    static std::string DescribeWinHttpError(int errorCode);

private:
    /// \brief 队列项（仅工作线程与入队/取消路径在互斥量下访问）。
    struct QueueItem
    {
        uint64_t id = 0;             ///< 请求 ID
        HttpRequest request;         ///< 请求描述
        HttpCallback callback;       ///< 完成回调
        bool cancelled = false;      ///< 排队期间被 Cancel/CancelAll 标记
    };

    /// \brief 工作线程主体：串行消费队列直至 Shutdown。
    void WorkerMain();

    /// \brief 执行单个请求（含传输失败自动重试）。
    HttpResponse ExecuteWithRetry(QueueItem& item);

    /// \brief 执行单次请求尝试（解析 URL → 连接 → 发送 → 收响应 → 读体）。
    ///        调用前工作线程已持有 m_mutex 之外的全部局部状态；句柄所有权协议见
    ///        m_hActiveRequest 注释。
    HttpResponse ExecuteOnce(QueueItem& item);

    /// \brief 截止时间看门狗线程主体：轮询在途请求的截止时间（m_activeDeadline），
    ///        到期且尚未取消/超时时，按 Cancel 的所有权协议窃取并关闭请求句柄以中断
    ///        工作线程阻塞中的 WinHTTP 调用，并置 m_activeTimedOut 供结果归类。
    ///        Shutdown 置位 m_shutdown 后于下一次轮询退出（Initialize 启动 / Shutdown join）。
    void WatchdogMain();

    /// \brief 当前在途请求是否已被取消（Cancel/CancelAll/Shutdown 标记）。
    bool IsAbortRequested() const;

    /// \brief 将 WinHTTP 失败错误码映射为 HttpResponse（取消优先于其他分类）。
    HttpResponse FinalizeFailure(int errorCode);

    /// \brief 将 WinHTTP 失败错误码映射为 HttpResponse（不检查取消标记）。
    static HttpResponse MapFailure(int errorCode);

    /// \brief 尝试结束后的句柄清理（所有权协议：只关闭仍归自己所有的句柄）。
    void ReleaseActiveHandles(uint64_t itemId, HANDLE hConnect, HANDLE hRequest);

    /// \brief 构造一个失败结果（result + 可读文本，可选 WinHTTP 错误码）。
    static HttpResponse MakeFailure(HttpResult result, const std::string& text, int errorCode = 0);

    // ---- 配置项（m_mutex 保护；SetUserAgent/SetUseSystemProxy 须在 Initialize 前设置）----
    std::wstring m_userAgent = L"RocketChatClient/2.0";
    bool m_useSystemProxy = true;
    bool m_ignoreCertificateErrors = false;
    int m_defaultTimeoutMs = DEFAULT_TIMEOUT_MS;
    int m_transportRetryCount = 0;

    // ---- 运行时状态（m_mutex 保护）----
    HINTERNET m_hSession = NULL;          ///< WinHTTP 会话（Initialize 创建 / Shutdown 关闭）
    HANDLE m_hQueueEvent = NULL;          ///< 手动重置事件：队列有任务 / Shutdown 唤醒工作线程
    std::thread m_worker;                 ///< 工作线程（Initialize 启动 / Shutdown join）
    std::thread m_watchdog;               ///< 截止时间看门狗线程（Initialize 启动 / Shutdown join）
    bool m_shutdown = false;              ///< Shutdown 标志
    std::deque<QueueItem> m_queue;        ///< FIFO 请求队列
    uint64_t m_nextId = 1;                ///< 下一个请求 ID（从 1 开始）
    uint64_t m_activeId = 0;              ///< 在途请求 ID（0 = 无在途）
    bool m_activeCancelled = false;       ///< 在途请求取消标记（Cancel/Shutdown 置位；出队领取时复位）
    ULONGLONG m_activeDeadline = 0;       ///< 在途请求本次尝试的截止时刻（GetTickCount64 基准；0 = 无）。
                                          ///< 与 m_hActiveRequest 同于"领取所有权"时置位/登记、于
                                          ///< ReleaseActiveHandles 清除；看门狗线程据此打断超时请求。
    bool m_activeTimedOut = false;        ///< 看门狗已对该在途请求触发超时（置位并窃取句柄）；
                                          ///< FinalizeFailure 依此把失败归类为 Timeout（优先于 Cancelled）。

    // 在途请求句柄所有权协议：
    // - 工作线程在 WinHttpOpenRequest 成功后、WinHttpSendRequest 之前，于互斥量下
    //   将句柄登记到 m_hActiveConnect/m_hActiveRequest（"领取所有权"）；
    // - Cancel/CancelAll/Shutdown 若在登记后发现 m_activeId 匹配，则在互斥量下把
    //   m_hActiveRequest 置 NULL（"窃取所有权"）并在锁外 WinHttpCloseHandle，
    //   以此中断工作线程阻塞中的 WinHTTP 调用（调用将失败并返回
    //   ERROR_WINHTTP_OPERATION_CANCELLED / 无效句柄类错误）；
    // - 工作线程收尾时按"m_hActiveRequest 仍等于自己的句柄"判断所有权，
    //   只关闭仍属于自己的句柄，杜绝双重关闭；connect 句柄始终归工作线程所有。
    HINTERNET m_hActiveConnect = NULL;
    HINTERNET m_hActiveRequest = NULL;

    mutable std::mutex m_mutex;           ///< 保护以上全部成员
    std::mutex m_lifecycleMutex;          ///< 生命周期锁：串行化 Initialize/Shutdown（含工作线程 join），
                                          ///< 加锁顺序固定为 m_lifecycleMutex → m_mutex，无死锁风险
};
