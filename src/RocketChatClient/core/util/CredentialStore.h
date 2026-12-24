#pragma once

#include <cstddef>
#include <string>

/// \brief CredentialStore::Read 的结果分类。
enum class CredentialReadResult
{
    Success,   ///< 读取成功（UserName/CredentialBlob 可能为空，见各方法说明）
    NotFound,  ///< 该目标名下不存在凭据（正常情况，如未勾选"记住我"）
    Error,     ///< Credential Manager 访问失败（系统/权限问题）
};

/// \brief Windows Credential Manager（凭据管理器）封装（core 层，里程碑 B2）。
///
/// 【职责】为"记住我"提供操作系统级凭据持久化：用户名 + 密码以泛型凭据
/// （CRED_TYPE_GENERIC）写入当前用户的凭据库，由 Windows 加密保护
/// （docs/01-开发步骤.md §1.2-7：config.json 只存服务器地址/历史、用户名与
/// 记住我标志，密码走 Credential Manager；authToken 不落盘——令牌与服务器
/// 绑定且可被撤销，B3 自动登录以已存密码重登即可）。
///
/// 【编码约定】TargetName/UserName/密码均按 UTF-8 字节存储（与 core 层
/// 字符串约定一致）；读取时原样取回字节，由调用方保证编码正确。
///
/// 【持久性】写入使用 CRED_PERSIST_LOCAL_MACHINE：凭据随用户配置文件保存，
/// 注销/重启后仍在，但不随域配置文件漫游（桌面单机客户端的合理默认）。
///
/// 【安全】密码仅作为凭据 blob 交给 Windows 存储，本类绝不将密码写入日志
/// （AGENTS.md 安全条款）；日志只记录目标名与用户名。
///
/// 【线程安全】CredWrite/CredRead/CredDelete 为无状态同步 API（内部自保护），
/// 本类全部为静态方法，可在任意线程调用；调用为本地操作（非网络），耗时极短，
/// 不违反"UI 线程不阻塞"的网络异步铁律。
///
/// 【属 core 层】不依赖 MFC 与 pch，可独立编译与单元测试（见 AGENTS.md 分层铁律）。
class CredentialStore
{
public:
    /// \brief 密码（凭据 blob）字节数上限：Windows Credential Manager 对泛型凭据
    ///        blob 的实测硬限制（2560 字节可写；2561 字节起 CredWriteW 报
    ///        ERROR_BAD_DATA/1783，经诊断程序逐字节测定）。超长密码在 Write 入口
    ///        即拒绝并给出明确中文提示，避免把晦涩的系统错误抛给上层。
    ///        实际用户密码远低于此限；超限仅影响"记住我"，不影响登录本身。
    static constexpr size_t MAX_BLOB_BYTES = 2560;

    /// \brief 写入（或覆盖）一条凭据。密码字节数超过 MAX_BLOB_BYTES 时拒绝
    ///        （返回 false，errorMessage 说明原因；登录本身不受影响）。
    /// \param targetName 凭据目标名（非空；如应用级常量 "RocketChatClient"）
    /// \param userName 用户名（UTF-8，可为空）
    /// \param password 密码（UTF-8，可为空；作为凭据 blob 存储）
    /// \param errorMessage 可选输出参数：失败时写入可读原因（UTF-8）。
    /// \return 成功返回 true。
    static bool Write(const std::string& targetName, const std::string& userName,
                      const std::string& password, std::string* errorMessage = nullptr);

    /// \brief 读取一条凭据。
    /// \param targetName 凭据目标名（非空）
    /// \param userName 可选输出：用户名（Success 时写入，可能为空串）
    /// \param password 可选输出：密码（Success 时写入，可能为空串）
    /// \param errorMessage 可选输出：非 Success 时写入可读原因（UTF-8）。
    /// \return Success/NotFound/Error（NotFound 表示凭据不存在，属正常情况）。
    ///         非 Success 时 userName/password 不被修改。
    static CredentialReadResult Read(const std::string& targetName, std::string* userName = nullptr,
                                     std::string* password = nullptr,
                                     std::string* errorMessage = nullptr);

    /// \brief 删除一条凭据（幂等：目标不存在也视为成功）。
    /// \param targetName 凭据目标名（非空）
    /// \param errorMessage 可选输出参数：失败时写入可读原因（UTF-8）。
    /// \return 删除成功（或本就不存在）返回 true。
    static bool Delete(const std::string& targetName, std::string* errorMessage = nullptr);

    /// \brief 凭据是否存在（读取失败——无论 NotFound 还是 Error——均返回 false）。
    static bool Exists(const std::string& targetName);

    /// \brief 将 Win32 错误码转为可读描述（UTF-8，含错误码数值；格式同
    ///        CHttpClient::DescribeWinHttpError 的风格）。errorCode 为 0 时返回"未知错误"。
    static std::string DescribeError(int errorCode);
};