#pragma once

#include "core/model/Channel.h"
#include "core/model/Message.h"
#include "core/model/User.h"
#include "core/net/CHttpClient.h"

#include <functional>
#include <mutex>
#include <memory>
#include <string>
#include <vector>

/// \brief 登录结果分类（B1）。
///
/// 与 HTTP 状态码的对应关系（对真实 Rocket.Chat 服务器实测）：
/// - Success        ← HTTP 2xx 且响应体 status=success 且 data.userId/authToken 齐全；
/// - BadCredentials ← HTTP 401（用户名或密码错误，服务器返回 Unauthorized）；
/// - ServerError    ← 其他 HTTP 状态码（4xx/5xx），或 2xx 但响应非法
///                    （非 JSON / status 非 success / 缺少 userId、authToken 字段）；
/// - NetworkError   ← 未取得 HTTP 响应（地址错误、连接被拒、超时等，
///                    对应 CHttpClient 的 Timeout/Transport/InvalidUrl/Internal）；
/// - InvalidParameter ← 用户名为空、密码为空或未设置服务器地址（未发起网络请求）。
enum class LoginStatus
{
    Success,           ///< 登录成功，userId/authToken 已保存（覆盖原有会话）
    BadCredentials,    ///< HTTP 401：用户名或密码错误
    ServerError,       ///< 服务器返回其他状态码，或响应内容非法
    NetworkError,      ///< 传输层失败：地址错误/不可达/超时
    InvalidParameter,  ///< 参数或前置条件不满足（未发起请求）
};

/// \brief 用户信息（B1 登录/me 返回值）。C1 引入完整 User 模型
///        （core/model/User.h），本别名保持 B1–B3 既有代码不变。
using UserInfo = User;

/// \brief Login() 的回调结果。
struct LoginOutcome
{
    LoginStatus status = LoginStatus::NetworkError;  ///< 结果分类
    std::string userId;                              ///< 成功时：用户 ID
    std::string
        authToken;  ///< 成功时：认证令牌（**严禁写入日志**；仅内存——B2 凭据库只持久化密码，令牌不落盘，见 core/util/CredentialStore）
    UserInfo user;           ///< 成功时：来自 data.me 的用户信息（服务器未返回时字段为空）
    int httpStatusCode = 0;  ///< 取得 HTTP 响应时的状态码；未取得响应为 0
    std::string message;     ///< 可读原因（UTF-8，供 UI 提示；不含密码等敏感内容）
};

/// \brief 登录完成回调。线程约定见 RocketChatClientApi 类注释。
using LoginCallback = std::function<void(const LoginOutcome&)>;

/// \brief 注销结果分类。
enum class LogoutStatus
{
    Success,      ///< 服务器确认注销（或令牌已先行失效，本地会话已清除）
    NotLoggedIn,  ///< 本就不在登录状态（无需注销）
    Failed,       ///< 网络失败或服务器错误状态码（本地会话仍会被清除，见类注释）
};

/// \brief Logout() 的回调结果。
struct LogoutOutcome
{
    LogoutStatus status = LogoutStatus::Failed;  ///< 结果分类
    int httpStatusCode = 0;                      ///< 取得 HTTP 响应时的状态码；未取得响应为 0
    std::string message;                         ///< 可读原因（UTF-8）
};

/// \brief 注销完成回调。线程约定见 RocketChatClientApi 类注释。
using LogoutCallback = std::function<void(const LogoutOutcome&)>;

/// \brief GetMe() 的结果分类。
enum class MeStatus
{
    Success,       ///< 取得当前用户信息（凭据有效）
    Unauthorized,  ///< HTTP 401 且自动重登亦失败：会话已失效（sessionInvalid=true）
    ServerError,   ///< 服务器返回其他状态码，或响应内容非法
    NetworkError,  ///< 传输层失败
    NotLoggedIn,   ///< 未登录即调用（未发起网络请求）
};

/// \brief GetMe() 的回调结果。
struct MeOutcome
{
    MeStatus status = MeStatus::NetworkError;  ///< 结果分类
    bool sessionInvalid = false;               ///< true 表示会话已失效/被拒绝，B3 应据此回登录框
    UserInfo user;                             ///< Success 时：当前用户信息
    int httpStatusCode = 0;                    ///< 取得 HTTP 响应时的状态码；未取得响应为 0
    std::string message;                       ///< 可读原因（UTF-8）
};

/// \brief GetMe() 完成回调。线程约定见 RocketChatClientApi 类注释。
using MeCallback = std::function<void(const MeOutcome&)>;

/// \brief GetChannelList() 的结果（C1：channels.list/im.list/groups.list 合并）。
struct ChannelListOutcome
{
    bool success = false;                ///< 至少一个列表端点成功且会话有效（部分失败见 message）
    bool sessionInvalid = false;         ///< true 表示会话不可用（未登录，或 401 且自动重登失败）
    std::vector<Channel> channels;       ///< 合并后的频道列表，按 DisplayName 排序（升序）
    int httpStatusCode = 0;              ///< 最后一个完成请求的 HTTP 状态码；未取得响应为 0
    std::string message;                 ///< 可读原因（UTF-8；部分失败时列出失败的端点）
    bool completeSubscriptions = false;  // 仅由 subscriptions.get 完整快照置位
};

/// \brief GetChannelList() 完成回调。线程约定见 RocketChatClientApi 类注释。
using ChannelListCallback = std::function<void(const ChannelListOutcome&)>;

/// \brief GetChannelHistory() 的结果（C1：频道历史分页）。
struct ChannelHistoryOutcome
{
    long long serverTimeMs = 0;
    std::vector<std::string> deleted;
    bool success = false;           ///< 最终响应为 2xx 且响应体含消息数组（已经过 401 自动重登）
    bool sessionInvalid = false;    ///< true 表示会话不可用（未登录，或 401 且自动重登失败）
    std::vector<Message> messages;  ///< 消息列表（服务器返回顺序：最新在前）
    int httpStatusCode = 0;         ///< 取得 HTTP 响应时的状态码；未取得响应为 0
    std::string message;            ///< 可读原因（UTF-8）
};

/// \brief GetChannelHistory() 完成回调。线程约定见 RocketChatClientApi 类注释。
using ChannelHistoryCallback = std::function<void(const ChannelHistoryOutcome&)>;

/// \brief 带认证请求（AuthedRequest）的结果。
struct AuthedRequestOutcome
{
    bool success = false;         ///< 最终响应为 2xx（已经过 401 自动重登重试）
    bool sessionInvalid = false;  ///< true 表示会话不可用：未登录，或 401 且自动重登失败。
                                  ///< B3 应据此回登录框（重登失败时本地会话已被清除）
    HttpResponse response;        ///< 最终 HTTP 响应（401 重登成功后为重试响应；
                                  ///< 重登失败时为原始 401 响应；未登录/入队失败为合成响应）
    std::string message;          ///< 可读原因（UTF-8）
};

/// \brief 带认证请求完成回调。线程约定见 RocketChatClientApi 类注释。
using AuthedRequestCallback = std::function<void(const AuthedRequestOutcome&)>;

/// \brief Rocket.Chat REST 登录/会话/频道 API 封装（core 层，里程碑 B1 + C1）。
///
/// 【职责】基于 CHttpClient（A4）封装 Rocket.Chat REST 接口：
/// - Login(user, password)：POST /api/v1/login，成功后保存 userId/authToken；
/// - Logout()：POST /api/v1/logout（尽力而为），随后清除本地会话；
/// - GetMe()：GET /api/v1/me，校验凭据有效性并取回用户信息；
/// - AuthedRequest(method, apiPath, body)：带认证头的通用请求封装
///   （自动附加 X-User-Id / X-Auth-Token）；
/// - GetChannelList()：4.8 订阅与房间合并，旧三列表用作后备；
/// - GetChannelHistory()：C1，频道历史分页（端点按房间类型自动选择）。
///
/// 【401 自动重登】AuthedRequest/GetMe 收到 401 时，用 Login 时保存在内存中的凭据
/// 静默重登一次，成功后以新令牌重试原请求一次（重试再 401 不再重登，防死循环）；
/// 重登失败则清除本地会话并以 sessionInvalid=true 回调（B3 据此回登录框）。
/// 此即 docs/01-开发步骤.md §1.2-4 "401 自动重登一次由 API 层实现（B1）"。
///
/// 【线程约定】所有公有方法可在任意线程调用（内部互斥量保护），调用立即返回：
/// - 网络路径的回调在 CHttpClient 工作线程触发（同 HttpCallback 约定，回调内
///   严禁直接操作 UI，应经 PostMessage/std::function 投递回主线程）；
/// - 参数校验失败（空回调以外的 InvalidParameter/NotLoggedIn 等）与入队失败的
///   回调在调用线程**同步**触发；
/// - 每次调用恰好回调一次；回调内绝不持有本类内部锁；
/// - callback 为空时调用被忽略（不发请求、不回调，记警告日志），与
///   CHttpClient::Request 对空回调的拒绝语义一致。
///
/// 【会话与安全】
/// - 会话状态（serverUrl/userId/authToken/username/password）仅存内存，由互斥量
///   保护；**密码与 authToken 绝不写入日志**（AGENTS.md 安全条款），日志只记
///   用户名/userId/状态码等；令牌仅存内存——B2 凭据库只持久化密码，
///   见 core/util/CredentialStore；
/// - 登录失败（网络/凭据/服务器错误）**不破坏**已有会话；登录成功则覆盖旧会话；
/// - 切换服务器地址（SetServerUrl 为不同地址）会使原会话失效；
/// - Logout 为"尽力而为"：无论服务器是否确认，本地会话都会被清除
///   （残留已失效令牌比清除更糟）；令牌已先行失效（401）视为注销成功。
///
/// 【生命周期】m_httpClient 由调用方创建/初始化/销毁，本类不持有所有权；调用方
/// 须保证：① httpClient 生命周期覆盖本对象；② 本对象存活至所有在途请求的回调
/// 投递完毕（推荐顺序：client.Shutdown()——它会投递全部 Cancelled 回调——之后再
/// 析构本对象；或在无在途请求时析构）。
///
/// 【属 core 层】不依赖 MFC，可独立编译与单元测试（见 AGENTS.md 分层铁律）。
class RocketChatClientApi
{
public:
    /// \brief 当前会话快照（GetSession 返回）。
    struct SessionInfo
    {
        bool loggedIn = false;  ///< 是否处于已登录状态
        std::string serverUrl;  ///< 规范化后的服务器地址（未设置为空）
        std::string userId;     ///< 当前用户 ID（未登录为空）
        std::string authToken;  ///< 当前认证令牌（**严禁写入日志**；仅内存——B2 凭据库只持久化密码，令牌不落盘）
        std::string username;   ///< 登录用户名（未登录为空）
    };

    /// \brief 构造。
    /// \param httpClient 已（将）被初始化的 HTTP 客户端；**不取所有权**，
    ///        生命周期须覆盖本对象及其全部在途请求（见类注释【生命周期】）。
    explicit RocketChatClientApi(CHttpClient* httpClient);
    ~RocketChatClientApi();

    RocketChatClientApi(const RocketChatClientApi&) = delete;
    RocketChatClientApi& operator=(const RocketChatClientApi&) = delete;

    /// \brief 规范化服务器地址（纯函数，供 B2 登录框预检与单元测试）：
    ///        去首尾空白；无 http:// 或 https:// 前缀时补全 "http://"（内网部署
    ///        多为明文 HTTP，B2 可在 UI 提示）；去掉尾部 '/'。
    ///        例："  192.0.2.10:3000/ " → "http://192.0.2.10:3000"。
    static std::string NormalizeServerUrl(const std::string& serverUrl);

    /// \brief 设置服务器地址（如 http://192.0.2.10:3000）。先规范化再校验：
    ///        协议须为 http/https、主机名非空、不得内嵌凭据、不得含空白。
    ///        与当前地址相同时保留会话；**改为不同地址时清除现有会话**
    ///        （令牌与服务器绑定）。
    /// \param errorMessage 可选输出参数：校验失败原因（UTF-8）。
    /// \return 校验并设置成功返回 true。
    bool SetServerUrl(const std::string& serverUrl, std::string* errorMessage = nullptr);

    /// \brief 当前服务器地址（规范化后；未设置时为空）。
    std::string GetServerUrl() const;

    /// \brief 是否处于已登录状态（已持有有效的 userId/authToken）。
    bool IsLoggedIn() const;

    /// \brief 当前会话快照（线程安全）。authToken 仅存内存（B2 凭据库只持久化
    ///        密码，见 core/util/CredentialStore），**严禁写入日志**。
    SessionInfo GetSession() const;

    /// \brief 登录：POST /api/v1/login {"user":..., "password":...}。
    ///        成功后保存 userId/authToken（覆盖旧会话）并解析 data.me 为 UserInfo；
    ///        失败（含 401 凭据错误）不改变已有会话。使用调用时刻的服务器地址。
    /// \param username 用户名（去首尾空白后不得为空）
    /// \param password 密码（不得为空；仅内存保存用于 401 自动重登，绝不落日志）
    /// \param callback 完成回调（不可为空；线程约定见类注释）
    void Login(const std::string& username, const std::string& password, LoginCallback callback);

    /// \brief 注销：POST /api/v1/logout（携带认证头）。
    ///        未登录时同步回调 NotLoggedIn；已登录时无论服务器结果如何都清除
    ///        本地会话（尽力而为注销）；令牌已失效（401）视为成功。
    /// \param callback 完成回调（不可为空；线程约定见类注释）
    void Logout(LogoutCallback callback);

    /// \brief 取当前用户：GET /api/v1/me（携带认证头；401 时自动重登一次再重试）。
    ///        用于校验凭据有效性（B3 启动自动登录）与取回用户信息。
    ///        未登录时同步回调 NotLoggedIn（不发请求）。
    /// \param callback 完成回调（不可为空；线程约定见类注释）
    void GetMe(MeCallback callback);

    /// \brief 带认证请求封装：向 {serverUrl}/api/v1{apiPath} 发起请求，自动附加
    ///        X-User-Id / X-Auth-Token 请求头；401 时自动重登一次并以新令牌重试
    ///        （详见类注释【401 自动重登】）。C1 的 channels.list/channels.history
    ///        等接口将基于本方法实现。
    /// \param method HTTP 方法（GET/POST/DELETE 等，非空）
    /// \param apiPath 以 '/' 开头的 API 路径（如 "/channels.list"），
    ///        拼接在 "/api/v1" 之后
    /// \param body 请求体（UTF-8，POST/PUT 等使用；GET 传空串）
    /// \param callback 完成回调（不可为空；线程约定见类注释）
    void AuthedRequest(
        const std::string& method,
        const std::string& apiPath,
        const std::string& body,
        AuthedRequestCallback callback);

    /// 兼容 M2 调用入口。默认返回 4.8 当前用户的会话，公开目录用 GetPublicChannels。
    void GetChannelList(ChannelListCallback callback);

    /// \brief 拉取频道历史（C1 分页）：按房间类型自动选择端点
    ///        （'c'→channels.history / 'p'→groups.history / 'd'→im.history，
    ///        未知类型按 channels.history），GET 查询参数：
    ///        roomId（百分号编码）、count（夹取 [1,1000]，<=0 取默认 50）、
    ///        inclusive=true、latest（从 epoch 秒转换为 UTC ISO 8601，返回不晚于该时刻的消息）。
    ///        分页约定：以本页最早消息的 ts 作为下次的 latest 向前翻页；
    ///        返回条数 < count 即无更多历史（C3 上拉加载用）。
    /// \param channel 目标频道（roomId 不得为空；type 决定端点选择）
    /// \param latestEpochSec 最新时间界（epoch 秒；<=0 表示取最新消息）
    /// \param count 期望条数（<=0 → 50；>1000 → 1000）
    /// \param callback 完成回调（不可为空；线程约定见类注释）
    void GetChannelHistory(
        const Channel& channel,
        long long latestEpochSec,
        int count,
        ChannelHistoryCallback callback);

    /// Rocket.Chat 4.8 的成员列表取自订阅，按 rid 合并 rooms.get。
    void GetInbox(ChannelListCallback callback);
    void GetPublicChannels(ChannelListCallback callback);
    void History(
        const Channel& room,
        long long latestMs,
        long long oldestMs,
        int offset,
        int count,
        ChannelHistoryCallback callback);
    void Sync(const std::string& room, long long sinceMs, ChannelHistoryCallback callback);
    void Search(const std::string& room, const std::string& term, int offset, ChannelHistoryCallback callback);

    /// 按消息 ID 读取本房间的原消息及最近前后文，返回最新在前，始终保留已核验的原消息。
    /// 每侧默认 20 条，最多 100 条；同毫秒消息合并去重，不依赖服务器的同时间 ID 顺序。
    /// 任一请求失败、原消息不可访问或响应越过房间边界时整体失败，不返回部分上下文。
    void MessageContext(
        const Channel& room,
        const std::string& messageId,
        int countEachSide,
        ChannelHistoryCallback callback);

    struct Action
    {
        bool success = false, sessionInvalid = false;
        std::string error;
        int status = 0;
        Message message;
        Channel room;
        User user;
    };

    using ActionCallback = std::function<void(const Action&)>;
    void SendText(const std::string& room, const std::string& text, const std::string& parent, ActionCallback done);
    void Edit(const std::string& room, const std::string& id, const std::string& text, ActionCallback done);
    void Remove(const std::string& room, const std::string& id, ActionCallback done);
    void Read(const std::string& room, ActionCallback done);
    void Direct(const std::string& username, ActionCallback done);
    void Profile(const std::string& id, const std::string& name, ActionCallback done);

    /// 群资料不进入会话缓存。-1 表示服务器没有提供人数。
    struct GroupResult
    {
        bool success = false, sessionInvalid = false;
        std::string error, topic, description, announcement, creator, creatorId;
        Channel room;
        long long memberCount = -1;
        bool readOnly = false, archived = false;

        /// 按创建者 ID 判断，仅在资料缺失 ID 时回退到登录名。
        bool IsCreator(const User& user) const;
        /// 根据当前账号和对应房间的订阅角色判断是否显示公告编辑入口，保存时由服务器鉴权。
        bool CanEditAnnouncement(const User& self, const Channel& current) const;
    };

    using GroupCallback = std::function<void(const GroupResult&)>;
    /// 创建私有分组、公开频道或多人私聊。成员使用登录名。
    void CreateGroup(char type, const std::string& name, const std::vector<std::string>& members, GroupCallback done);
    /// 查询指定私有分组或公开频道的信息，拒绝与请求房间不符的响应。
    void GetGroupInfo(const Channel& room, GroupCallback done);
    /// 修改公开频道或私有分组的公告，传空字符串可清空公告。
    void SetAnnouncement(const Channel& room, const std::string& announcement, ActionCallback done);
    /// 使用服务器用户 ID 邀请成员进入指定分组或频道。
    void InviteMember(const Channel& room, const std::string& userId, ActionCallback done);
    /// 从指定分组或频道移除成员，不允许移除当前账号。
    void RemoveMember(const Channel& room, const std::string& userId, ActionCallback done);
    /// 退出频道或私有群；最后一位群主、禁退房间等限制由服务器检查。
    void LeaveRoom(const Channel& room, ActionCallback done);
    /// 4.8 不支持退出多人私聊，仅可关闭（隐藏）会话，成员身份不变。
    void CloseDirect(const Channel& room, ActionCallback done);
    /// 解散会话，按房间类型调用 4.8 对应接口，服务器最终鉴权。
    void DeleteRoom(const Channel& room, ActionCallback done);

    struct FilePage
    {
        bool success = false, sessionInvalid = false, more = false;
        int nextOffset = 0;
        std::vector<Message> files;
    };

    /// 读取当前会话上传列表。条目使用独立 ID，不能用于消息操作。
    void Files(const Channel& room, int offset, std::function<void(FilePage)> done);
    /// 将 4.8 上传记录转换为仅供显示与下载的条目。
    static Message FileEntry(const nlohmann::json& file, const std::string& room);

    struct MemberPage
    {
        bool success = false, sessionInvalid = false;
        std::vector<User> users;
        int nextOffset = 0;
        bool more = false;
        long long total = -1;
        std::string error;
    };

    /// 按房间类型查询成员，支持按显示名或登录名过滤及分页。
    void Members(const Channel& room, const std::string& filter, int offset, std::function<void(MemberPage)> done);
    /// 分页读取服务器允许当前账号查看的用户目录，每页 50 人，按用户名稳定排序。
    void UserDirectory(int offset, std::function<void(MemberPage)> done);
    /// 更新当前用户的在线状态及签名，空签名表示删除。
    void SetStatus(const std::string& status, const std::string& signature, ActionCallback done);
    static std::string Escape(const std::string& value);
    static Action DecodeAction(const HttpResponse& response);

private:
    void Command(const std::string& path, const nlohmann::json& data, ActionCallback done);
    void Delta(const std::string& path, bool sync, ChannelHistoryCallback done);
    struct ContextRequest;
    void FetchContextSide(std::shared_ptr<ContextRequest> request, bool newer);
    std::vector<LoginCallback> m_refreshWaiters;
    /// \brief 清除会话（userId/authToken/username/password/loggedIn）。
    ///        调用方必须已持有 m_mutex。
    void ClearSessionLocked();

    /// \brief 执行登录请求（Login 与 401 自动重登共用）。
    /// \param serverUrl 目标服务器地址（Login 用调用时刻快照；重登用当前值）
    /// \param isRelogin 是否为 401 自动重登（仅影响日志）
    /// \param done 完成回调（不可为空）
    void PerformLogin(
        const std::string& serverUrl,
        const std::string& username,
        const std::string& password,
        bool isRelogin,
        const std::function<void(const LoginOutcome&)>& done);

    /// \brief 解析登录响应；成功时保存会话。不持有锁时调用。
    LoginOutcome ProcessLoginResponse(
        const HttpResponse& response,
        const std::string& username,
        const std::string& password,
        bool isRelogin);

    /// \brief 带认证请求的统一入口：快照会话后发起一次 SendAuthedOnce。
    ///        未登录/未设置地址时以合成 401 响应 + sessionInvalid=true 回调。
    /// \param onResult 最终结果回调：(响应, 会话是否失效, 可读原因)。不持有锁时调用。
    void SendAuthed(
        const std::string& method,
        const std::string& apiPath,
        const std::string& body,
        const std::function<void(const HttpResponse&, bool, const std::string&)>& onResult);

    /// \brief 发起一次带认证请求；allowRelogin 为 true 且收到 401 时自动重登一次
    ///        并重试（重试时 allowRelogin=false）。不持有锁时调用。
    void SendAuthedOnce(
        const std::string& method,
        const std::string& serverUrl,
        const std::string& apiPath,
        const std::string& body,
        const std::string& userId,
        const std::string& authToken,
        const std::function<void(const HttpResponse&, bool, const std::string&)>& onResult,
        bool allowRelogin);

    /// \brief 单个房间列表端点的拉取结果（GetChannelList 内部聚合用）。
    struct RoomListFetchResult
    {
        bool success = false;           ///< 取得 2xx 且响应体含频道数组
        bool sessionInvalid = false;    ///< 会话不可用（未登录，或 401 且自动重登失败）
        std::vector<Channel> channels;  ///< 解析出的频道（roomId 为空的条目已跳过）
        int httpStatusCode = 0;         ///< 取得 HTTP 响应时的状态码；未取得响应为 0
        std::string message;            ///< 可读原因（UTF-8）
    };

    /// \brief 拉取单个房间列表端点（GET /api/v1{apiPath}，携带认证头；401 自动
    ///        重登一次由 SendAuthed 保证）。响应体宽容解析：业务成败看 status/
    ///        success 字段，频道数组按 channels/ims/groups/updateDetails/result
    ///        键名依次探测（亦接受顶层数组），逐条经 Channel::FromJson 解析。
    /// \param apiPath 以 '/' 开头的 API 路径（如 "/channels.list"）
    /// \param onResult 完成回调（不可为空；不持有锁时调用）
    void FetchRoomList(const std::string& apiPath, const std::function<void(const RoomListFetchResult&)>& onResult);

    void GetLegacyLists(ChannelListCallback callback);
    void FetchPublicPage(int offset, std::shared_ptr<ChannelListOutcome> state, ChannelListCallback done);

    CHttpClient* m_httpClient;  ///< HTTP 客户端（不持有所有权，见类注释【生命周期】）

    // ---- 会话状态（m_mutex 保护；凭据仅存内存，绝不落日志）----
    mutable std::mutex m_mutex;
    std::string m_serverUrl;  ///< 规范化后的服务器地址
    std::string m_userId;     ///< 当前用户 ID
    std::string m_authToken;  ///< 当前认证令牌
    std::string m_username;   ///< 登录用户名（401 自动重登用）
    std::string m_password;   ///< 登录密码（401 自动重登用；仅内存，绝不落日志）
    bool m_loggedIn = false;  ///< 是否已登录
};
