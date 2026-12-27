#pragma once

#include "resource.h"

#include <string>

class RocketChatClientApi;  // core 层登录 API（app 层持有，见 RocketChatClientApp）

/// \brief 登录对话框（里程碑 B2）。
///
/// 【界面】服务器地址（可编辑下拉框，历史来自 config.json 的 serverHistory）、
/// 用户名、密码、"记住我"复选框；回车或"登录"按钮提交（DEFPUSHBUTTON）；
/// 状态栏内联提示（错误红色、信息灰色），失败提示为中文（B2 验收标准）。
///
/// 【登录流程】提交时先做本地校验（中文提示）并经 RocketChatClientApi::SetServerUrl
/// 规范化/校验服务器地址，随后调用 B1 的 Login（全异步，回调在 CHttpClient 工作
/// 线程触发）。回调内只做一件事：把结果以堆内存载荷 PostMessage 回本对话框线程
/// （AGENTS.md 线程模型：网络回调不直接操作 UI）。对话框已在结果到达前销毁时，
/// PostMessage 失败、载荷被丢弃，无悬空访问。登录期间禁用全部输入与登录按钮
/// （防重复提交），失败后恢复并聚焦密码框。
///
/// 【成功后】EndDialog(IDOK)，由 app 层（InitInstance）转入主窗口；持久化在
/// EndDialog 前完成：config.json 写入服务器地址/用户名/记住我/服务器历史
/// （**不含密码**），"记住我"勾选时经 CredentialStore 将用户名+密码写入 Windows
/// Credential Manager（取消勾选则删除旧凭据）。
///
/// 【预填】OnInitDialog 按 config.json（服务器/历史/用户名/记住我）与
/// Credential Manager（已保存凭据）预填各控件；启动自动登录由 CAutoLoginDlg
/// （B3）完成，本对话框仅预填、不自动提交。
///
/// 【初始提示（B3）】initialNotice 非空时（自动登录失败原因 / 会话失效原因，
/// 由 app 层传入），OnInitDialog 末尾以其覆盖预填提示（红色错误样式），
/// 告知用户为何回到登录框。
///
/// 【生命周期】m_api 为 app 层持有的裸指针，其生命周期须覆盖本对话框及全部
/// 在途登录请求（app 层在对话框关闭后才 Shutdown HTTP 客户端，满足该约定）。
class CLoginDlg : public CDialogEx
{
public:
    /// \param api 登录 API（不可为空；app 层创建并持有）
    /// \param pParent 父窗口（默认无）
    /// \param initialNotice 初始状态栏提示（B3：自动登录失败/会话失效原因；空则无）
    CLoginDlg(RocketChatClientApi* api, CWnd* pParent = nullptr, const std::wstring& initialNotice = std::wstring());

    enum
    {
        IDD = IDD_ROCKETCHATCLIENT_LOGIN
    };

protected:
    virtual BOOL OnInitDialog() override;  ///< 预填控件（配置 + 凭据库）
    virtual void OnOK() override;          ///< 拦截回车/登录按钮：校验并提交登录

    /// \brief 登录结果处理（WM_APP_LOGIN_RESULT，UI 线程）。
    ///        成功 → 持久化并 EndDialog(IDOK)；失败 → 内联中文提示并恢复输入。
    afx_msg LRESULT OnLoginResult(WPARAM wParam, LPARAM lParam);

    /// \brief 状态栏文字着色（错误红色/信息灰色，WM_CTLCOLORSTATIC）。
    afx_msg HBRUSH OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor);

    afx_msg void OnPaint();
    afx_msg void OnFieldFocus(UINT);
    afx_msg void OnDrawButton(UINT, NMHDR*, LRESULT*);
    DECLARE_MESSAGE_MAP()

private:
    /// \brief 收集控件输入并校验（中文提示），通过后发起异步登录。
    afx_msg void OnServerSelect();
    afx_msg void OnServerEdit();
    afx_msg void OnUserEdit();
    bool m_filling = false;
    std::string m_vaultServer;
    std::string m_vaultUser;

    /// \brief 登录成功后的持久化：config.json（服务器/用户名/记住我/历史）与
    ///        Credential Manager（记住我 → 写凭据；否则删除旧凭据）。
    ///        凭据写入失败只记日志，不阻止进入主窗口。
    void PersistSuccess(
        const std::string& serverUrl,
        const std::string& username,
        const std::string& password,
        bool rememberMe);

    /// \brief 设置状态栏文本（isError=true 时以红色渲染）。
    void SetStatus(const std::wstring& text, bool isError);

    /// \brief 启用/禁用全部输入控件与登录按钮（登录期间防重复提交）。
    void SetInputEnabled(bool enabled);

    RocketChatClientApi* m_api = nullptr;  ///< 登录 API（app 层持有，见类注释）
    bool m_loggingIn = false;              ///< 是否有在途登录请求
    bool m_statusIsError = false;          ///< 当前状态文本是否按错误（红色）渲染
    std::wstring m_initialNotice;          ///< 初始状态栏提示（B3，app 层传入；空则无）

    // 本次提交的快照（UI 线程访问；结果回调经消息队列回到 UI 线程后使用）
    std::string m_submitServerUrl;    ///< 规范化后的服务器地址
    std::string m_submitUsername;     ///< 提交的用户名
    std::string m_submitPassword;     ///< 提交的密码（仅内存，绝不落日志）
    bool m_submitRememberMe = false;  ///< 提交的"记住我"状态
};
