#pragma once

#include <memory>
#include <mutex>
#include <string>

/// \brief 日志级别（数值由低到高；Off 表示完全不记录）
enum class LogLevel
{
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4,
    Off = 5,
};

/// \brief 文件 + 调试输出日志器。
///
/// 特性：
/// - 日志文件写入 %APPDATA%\RocketChatClient\logs\（可用 Initialize 指定其他目录），
///   按天滚动：RocketChatClient_yyyyMMdd.log，跨天自动切换新文件；
/// - 每条日志同时输出到调试器（OutputDebugString，DebugView/VS 输出窗口可见）；
/// - 线程安全：内部 std::mutex，可由网络线程/工作线程调用；
/// - 消息为 UTF-8 编码的 std::string；
/// - 属 core 层：不依赖 MFC，可独立编译（见 AGENTS.md 分层铁律）。
///
/// 日志行格式：`2026-12-22 14:30:00.123 [INFO ] [  8324] 消息内容`
class CLogger
{
public:
    /// \brief 获取全局单例（首次调用时构造）。
    static CLogger& Instance();

    /// \brief 初始化日志器（可重复调用以重新初始化/切换目录）。
    /// \param logDir 日志目录（UTF-8）；为空时使用 %APPDATA%\RocketChatClient\logs。
    ///        目录按需递归创建；失败返回 false，此后日志仅输出到调试器。
    /// \return 初始化并成功打开当日日志文件返回 true。
    bool Initialize(const std::string& logDir = std::string());

    /// \brief 关闭日志文件。之后的 Write 会自动重新打开当日文件。
    void Shutdown();

    /// \brief 设置允许写入的最低级别（Debug 构建默认 Debug，Release 构建默认 Error）。
    void SetLevel(LogLevel level);

    /// \brief 获取当前最低写入级别。
    LogLevel GetLevel() const;

    /// \brief 写入一条日志；低于当前级别的条目被忽略。
    /// \param level 日志级别。
    /// \param message 日志内容（UTF-8）。
    void Write(LogLevel level, const std::string& message);

    void Trace(const std::string& message);
    void Debug(const std::string& message);
    void Info(const std::string& message);
    void Warn(const std::string& message);
    void Error(const std::string& message);

    CLogger(const CLogger&) = delete;
    CLogger& operator=(const CLogger&) = delete;

private:
    CLogger();
    ~CLogger();

    struct Backend;
    bool OpenLocked();

    mutable std::mutex m_mutex;
#ifdef _DEBUG
    LogLevel m_level = LogLevel::Debug;
#else
    LogLevel m_level = LogLevel::Error;
#endif
    std::wstring m_logDir;
    std::unique_ptr<Backend> m_backend;
};
