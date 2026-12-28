#pragma once

#include <mutex>
#include <map>
#include <set>
#include <string>
#include <vector>

/// \brief 配置文件加载结果
enum class ConfigLoadResult
{
    Loaded,          ///< 成功读取并解析 config.json
    Missing,         ///< config.json 不存在，已使用默认值
    Corrupted,       ///< config.json 存在但无法解析（损坏/截断/顶层类型错误），已使用默认值
    NotInitialized,  ///< 尚未调用 Initialize()
};

/// \brief 客户端配置模块：读写 %APPDATA%\RocketChatClient\config.json。
///
/// 特性：
/// - 仅保存非敏感配置：服务器地址、服务器历史、用户名、轮询间隔、语言等；
///   **绝不保存密码/authToken**（凭据走 Windows Credential Manager，
///   见 docs/01-开发步骤.md 1.2 第 7 条与 AGENTS.md 安全条款）；
/// - 容错加载（A3 验收标准）：文件不存在或损坏 → 全部默认值；
///   单字段类型错误 → 仅该字段回退默认值；未知字段忽略（向前兼容）；
/// - 保存为原子写：先写 config.json.tmp 再整体替换，避免崩溃/断电留下半截配置；
/// - 线程安全：内部 std::mutex，可由 UI 线程与工作线程调用；
/// - 消息与配置值均为 UTF-8 编码的 std::string；
/// - 属 core 层：不依赖 MFC 与 pch，可独立编译（见 AGENTS.md 分层铁律）。
///
/// config.json 示例（version 供未来格式迁移使用，当前恒为 1）：
/// \code
/// {
///     "version": 1,
///     "serverUrl": "https://chat.example.com",
///     "serverHistory": ["https://chat.example.com"],
///     "username": "tester",
///     "rememberMe": false,
///     "messagePollIntervalSec": 5,
///     "unreadPollIntervalSec": 30,
///     "language": "zh-CN"
/// }
/// \endcode
class CConfig
{
public:
    /// \brief 轮询间隔下限/上限（秒），防止误配置导致忙循环或失效
    static constexpr int MIN_POLL_INTERVAL_SEC = 1;
    /// \brief 轮询间隔上限（秒）
    static constexpr int MAX_POLL_INTERVAL_SEC = 3600;
    /// \brief 服务器地址历史上限（登录对话框下拉，B2）
    static constexpr int MAX_SERVER_HISTORY = 8;
    /// \brief 每条本地群聊备注的 UTF-16 码元上限，与编辑框长度一致。
    static constexpr int MAX_ROOM_NOTE_LENGTH = 128;
    /// \brief 配置文件格式版本（写入时携带，读取时容忍任意版本）
    static constexpr int CONFIG_VERSION = 1;

    /// \brief 全部可配置项；默认值即出厂值。
    struct Profile
    {
        std::string username;
        bool rememberMe = false;
    };

    /// 附件落盘方式。数值与账号配置中的 attachmentProtection 对应。
    enum class AttachmentProtection
    {
        Plain = 0,
        Content = 1,
        Full = 2
    };

    /// 按服务器与用户 ID 隔离的本机偏好。免打扰不改变服务端订阅。
    struct ChatPreferences
    {
        std::set<std::string> mutedRooms, mutedUsers, pinnedRooms;
        std::map<std::string, std::string> roomNotes;  ///< 房间 ID 对应的本机备注，不上传到服务器。
        std::string collapsed, background;
        bool thumbnails = true;
        bool autoTheme = false, recentDirect = false, recentGrouped = false;
        bool messageFolding = false;            ///< 显示连续发言的展开与收起按钮。
        int nightStart = 1200, dayStart = 420;  ///< 本地时间自午夜起的分钟数。
        std::string attachmentDirectory;
        AttachmentProtection attachmentProtection = AttachmentProtection::Plain;
        int attachmentDays = 30;  ///< 缓存保留天数，0 表示不定时清理。

        /// 跨午夜时夜间区间由两段组成，切换时刻归入新主题。
        bool NightAt(int minute) const
        {
            if (!autoTheme || nightStart == dayStart)
                return dark;
            return nightStart < dayStart
                       ? minute >= nightStart && minute < dayStart
                       : minute >= nightStart || minute < dayStart;
        }

        bool notifications = true, previews = true, directOnly = false, dark = true;
        bool soundEnabled = true;  ///< 消息通知播放系统提示音。
        bool flashEnabled = true;  ///< 新消息到达时闪动托盘头像。
    };

    struct Settings
    {
        std::map<std::string, Profile> profiles;
        std::map<std::string, ChatPreferences> chat;
        std::string serverUrl;                   ///< 最近使用的服务器地址（空 = 未设置）
        std::vector<std::string> serverHistory;  ///< 服务器地址历史（最新在前，供登录下拉）
        std::string username;                    ///< 记住的用户名（密码不存于此，见 Credential Manager）
        bool rememberMe = false;                 ///< 是否记住登录凭据（B2）
        int messagePollIntervalSec = 5;          ///< 当前频道消息轮询间隔（秒，D2）
        int unreadPollIntervalSec = 30;          ///< 未读角标轮询间隔（秒，D2）
        std::string fontFamily;                  ///< 全局界面字体，空值使用内置字体或系统回退字体。
        std::string language = "zh-CN";          ///< 界面语言（zh-CN / en-US ...）
    };

    /// \brief 获取全局单例（首次调用时构造）。
    static CConfig& Instance();

    /// \brief 设置配置目录并加载 config.json（可重复调用以切换目录/重新加载）。
    /// \param configDir 配置目录（UTF-8）；为空时使用 %APPDATA%\RocketChatClient
    ///        （APPDATA 不可用时退回 %TEMP%\RocketChatClient）。目录按需递归创建。
    /// \param errorMessage 可选输出参数：非正常加载时写入可读原因（UTF-8）。
    /// \return 加载结果；Missing/Corrupted 表示已回退默认值。
    ConfigLoadResult Initialize(const std::string& configDir = std::string(), std::string* errorMessage = nullptr);

    /// \brief 从磁盘重新读取 config.json，覆盖内存当前值（先重置为默认值）。
    ConfigLoadResult Load(std::string* errorMessage = nullptr);

    /// \brief 将当前配置序列化并落盘（原子写：先 .tmp 再替换）。
    /// \param errorMessage 可选输出参数：失败原因（UTF-8）。
    /// \return 写入成功返回 true；未初始化或写入失败返回 false。
    bool Save(std::string* errorMessage = nullptr);

    /// \brief 获取当前配置的快照副本（线程安全）。
    Settings GetSettings() const;

    /// \brief 覆盖当前配置。会做规范化：字符串去首尾空白、轮询间隔夹取到
    ///        [MIN_POLL_INTERVAL_SEC, MAX_POLL_INTERVAL_SEC]、语言为空回退 zh-CN、
    ///        服务器历史截断到 MAX_SERVER_HISTORY 条。不自动落盘，需调用 Save()。
    void SetSettings(const Settings& settings);

    /// \brief 将服务器地址加入历史：去空白、去重、最新在前；超过 MAX_SERVER_HISTORY 截断最旧。
    void AddServerToHistory(const std::string& serverUrl);

    /// \brief 当前 config.json 完整路径（UTF-16；未初始化时为空）。
    std::wstring GetConfigFilePath() const;

    CConfig(const CConfig&) = delete;
    CConfig& operator=(const CConfig&) = delete;

private:
    CConfig();
    ~CConfig();

    /// \brief Load 的实际实现；调用方必须已持有 m_mutex。
    ConfigLoadResult LoadLocked(std::string* errorMessage);

    mutable std::mutex m_mutex;  // 保护以下所有成员
    std::wstring m_configDir;    // 配置目录（UTF-16）
    std::wstring m_filePath;     // config.json 完整路径（UTF-16）
    Settings m_settings;         // 当前配置
};
