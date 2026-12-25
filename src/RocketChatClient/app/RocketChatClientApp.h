#pragma once

#include <memory>
#include <string>

class CHttpClient;
class RocketChatClientApi;

/// \brief RocketChatClient 应用程序对象
///
/// MFC 应用有且仅有一个 CRocketChatClientApp 实例（theApp），
/// 负责全局初始化与主窗口创建。
/// 分层约定：本类属于 UI/app 层，可包含 MFC 头文件；
/// core/ 层严禁依赖本类（见 AGENTS.md）。
///
/// 【B3 会话生命周期】InitInstance 的启动流程：
/// 1. TryAutoLogin——config.json 勾选"记住我"且 Credential Manager 存有凭据时，
///    经 CAutoLoginDlg 静默自动登录，成功直接进入主窗口；
/// 2. 登录 ↔ 主窗口循环——未登录弹 CLoginDlg（取消即退出）；主窗口会话失效
///    （CMainDlg::ID_SESSION_INVALID：401 且 API 层自动重登失败）则带原因回登录框；
/// 3. LogoutAndShutdown——退出时尽力而为 Logout（令牌即刻失效），再关闭 HTTP 客户端。
class CRocketChatClientApp : public CWinAppEx
{
public:
    CRocketChatClientApp();

    // CWinApp 重写：初始化应用并显示主窗口
    virtual BOOL InitInstance() override;

    /// \brief 主窗口正常关闭时返回成功，避免把触发关闭的消息参数当作退出码。
    int ExitInstance() override;

    DECLARE_MESSAGE_MAP()

private:
    /// \brief B3 启动自动登录：config.json 勾选"记住我"且已配置服务器地址、
    ///        Credential Manager 存有凭据时，经 CAutoLoginDlg 静默尝试登录。
    /// \param failureNotice 输出：自动登录失败时的中文提示（供登录对话框状态栏；
    ///        未尝试/用户取消/成功时为空）。
    /// \return true=自动登录成功（直接进入主窗口）；false=未尝试/失败/取消
    ///         （app 层弹登录对话框）。
    bool TryAutoLogin(std::wstring* failureNotice = nullptr);

    /// \brief B3 退出清理：仍登录时尽力而为 Logout（异步请求，最多等待 5s 回调；
    ///        超时不再阻塞——CHttpClient::Shutdown 返回前会投递完全部在途回调），
    ///        随后关闭 HTTP 客户端并销毁 API。
    void LogoutAndShutdown();

    bool m_bUserExit = false;
    std::unique_ptr<CHttpClient> m_httpClient;    ///< 异步 HTTP 客户端（启动时创建，退出时 Shutdown）
    std::unique_ptr<RocketChatClientApi> m_api;   ///< 登录/会话 API（登录框、自动登录、主窗口会话校验与退出注销共用）
};
