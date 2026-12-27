#pragma once

#include "resource.h"

#include <string>

class RocketChatClientApi;  // core 层登录 API（app 层持有，见 RocketChatClientApp）

/// \brief 自动登录过渡对话框（里程碑 B3，会话生命周期——启动自动登录）。
///
/// 【用途】启动时若 config.json 勾选了"记住我"且 Credential Manager 存有凭据，
/// app 层（CRocketChatClientApp::TryAutoLogin）以本对话框静默尝试登录：成功则
/// 直接进入主窗口（用户无感知登录框）；失败/取消则关闭，由常规登录对话框
/// （CLoginDlg）接管，GetFailureNotice() 返回失败原因（中文）供登录框状态栏提示。
///
/// 【登录流程】与 CLoginDlg 相同：OnInitDialog 发起 RocketChatClientApi::Login
/// （全异步），回调在 CHttpClient 工作线程触发，回调内只把结果以堆载荷
/// PostMessage 回本对话框线程（绝不直接操作 UI）；本对话框先于结果销毁时，
/// PostMessage 失败、载荷被丢弃，无悬空访问。
///
/// 【取消】"取消"按钮（IDCANCEL）仅关闭本对话框（用户选择手动登录），不会取消
/// 已入队的登录请求——其后若成功，会话仍然有效（退出时 Logout 会按需清理），
/// 若失败则无副作用；HTTP 客户端 FIFO 串行队列保证后续手动登录请求排在本请求
/// 之后，最终会话以最后完成者为准。
///
/// 【安全】密码仅用于发起登录请求，对话框存活期间以成员副本保存、析构时清除，
/// 绝不写入日志（AGENTS.md 安全条款）。
///
/// 【生命周期】m_api 为 app 层持有的裸指针，其生命周期须覆盖本对话框及全部
/// 在途登录请求（app 层在对话框关闭后才 Shutdown HTTP 客户端，满足该约定）。
class CAutoLoginDlg : public CDialogEx
{
public:
    /// \param api 登录 API（不可为空；app 层创建并持有）
    /// \param username 用户名（来自 Credential Manager）
    /// \param password 密码（来自 Credential Manager；仅用于本次登录，绝不落日志）
    /// \param pParent 父窗口（默认无）
    CAutoLoginDlg(
        RocketChatClientApi* api,
        const std::string& username,
        const std::string& password,
        CWnd* pParent = nullptr);
    ~CAutoLoginDlg();  // 基类 CWnd 析构为 virtual，本析构自动为虚函数（无需 override）

    enum
    {
        IDD = IDD_ROCKETCHATCLIENT_AUTOLOGIN
    };

    /// \brief 本次自动登录是否成功（等价于 DoModal 返回 IDOK）。
    bool Succeeded() const { return m_succeeded; }

    /// \brief 失败原因（UTF-16 中文，供登录对话框状态栏提示；成功或用户取消时为空）。
    const std::wstring& GetFailureNotice() const { return m_failureNotice; }

protected:
    virtual BOOL OnInitDialog() override;  ///< 展示账号/服务器并发起异步自动登录

    /// \brief 登录结果处理（WM_APP_AUTOLOGIN_RESULT，UI 线程）。
    ///        成功 → EndDialog(IDOK)；失败 → 记录中文原因后 EndDialog(IDCANCEL)。
    afx_msg LRESULT OnAutoLoginResult(WPARAM wParam, LPARAM lParam);
    afx_msg void OnPaint();
    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* wnd, UINT type);
    afx_msg void OnDrawButton(NMHDR* header, LRESULT* result);

    DECLARE_MESSAGE_MAP()

private:
    RocketChatClientApi* m_api = nullptr;  ///< 登录 API（app 层持有，见类注释）
    std::string m_username;                ///< 本次登录用户名（构造参数副本）
    std::string m_password;                ///< 本次登录密码（构造参数副本；析构时清除，绝不落日志）
    bool m_succeeded = false;              ///< 登录是否成功
    std::wstring m_failureNotice;          ///< 失败原因（中文；成功/取消时为空）
};
