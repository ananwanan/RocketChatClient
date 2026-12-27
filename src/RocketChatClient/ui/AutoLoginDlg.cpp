// AutoLoginDlg 实现：自动登录过渡对话框（里程碑 B3，会话生命周期）。
//
// 设计说明（与头文件类注释一致）：
// - 登录经 RocketChatClientApi::Login 全异步发起；回调在 CHttpClient 工作线程
//   触发，回调内仅将结果以堆载荷 PostMessage 回 UI 线程（绝不直接操作 UI）；
//   本对话框若先于结果销毁，PostMessage 失败、载荷即被丢弃，无悬空访问
//   （回调只捕获 HWND，不捕获 this，模式同 CLoginDlg）；
// - 成功 → EndDialog(IDOK)，app 层直接进入主窗口；失败 → 记录中文原因
//   （复用 UiLoginText::BuildLoginErrorText，与登录对话框文案一致）后
//   EndDialog(IDCANCEL)，app 层在登录对话框状态栏展示该原因；
// - "取消"按钮只关闭本对话框（转手动登录），不取消已入队的登录请求（见类注释）；
// - 密码仅用于发起登录请求，析构时清除成员副本，绝不落日志。

#include "pch.h"
#include "Theme.h"
#include "AutoLoginDlg.h"

#include "LoginErrorText.h"
#include "TextConv.h"
#include "core/api/RocketChatClientApi.h"
#include "core/util/CLogger.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{

/// \brief 自定义消息：登录结果由 CHttpClient 工作线程 PostMessage 回 UI 线程。
constexpr UINT WM_APP_AUTOLOGIN_RESULT = WM_APP + 0x220;

/// \brief 堆载的登录结果：工作线程 new、UI 线程经消息取出后 delete。
///        PostMessage 失败（对话框已销毁）时由工作线程就地释放，无泄漏/悬空。
struct AutoLoginResultPayload
{
    LoginOutcome outcome;
};

}  // namespace

CAutoLoginDlg::CAutoLoginDlg(
    RocketChatClientApi* api,
    const std::string& username,
    const std::string& password,
    CWnd* pParent)
    : CDialogEx(IDD_ROCKETCHATCLIENT_AUTOLOGIN, pParent),
      m_api(api),
      m_username(username),
      m_password(password)
{
}

CAutoLoginDlg::~CAutoLoginDlg()
{
    m_password.clear();  // 密码不多保留一刻（绝不落日志）
    m_username.clear();
}

BEGIN_MESSAGE_MAP(CAutoLoginDlg, CDialogEx)
    ON_MESSAGE(WM_APP_AUTOLOGIN_RESULT, &CAutoLoginDlg::OnAutoLoginResult)
    ON_WM_PAINT()
    ON_WM_CTLCOLOR()
    ON_NOTIFY(NM_CUSTOMDRAW, IDCANCEL, &CAutoLoginDlg::OnDrawButton)
END_MESSAGE_MAP()

void CAutoLoginDlg::OnPaint()
{
    CPaintDC dc(this);
    CRect mark(28, 21, 66, 59);
    Theme::Round(dc.GetSafeHdc(), mark, 11, Theme::Primary);
    mark.DeflateRect(7, 7);
    Theme::Symbol(dc.GetSafeHdc(), mark, IDC_CHATS, RGB(255, 255, 255));
}

HBRUSH CAutoLoginDlg::OnCtlColor(CDC* dc, CWnd* wnd, UINT type)
{
    const auto brush = Theme::ControlColor(dc, type, CDialogEx::OnCtlColor(dc, wnd, type));
    if (wnd && wnd->GetDlgCtrlID() == IDC_AUTOLOGIN_TARGET)
        dc->SetTextColor(Theme::Secondary);
    return brush;
}

void CAutoLoginDlg::OnDrawButton(NMHDR* header, LRESULT* result)
{
    *result = Theme::DrawButton(*reinterpret_cast<NMCUSTOMDRAW*>(header));
}

BOOL CAutoLoginDlg::OnInitDialog()
{
    CDialogEx::OnInitDialog();
    Theme::SetDark(true);
    ModifyStyle(0, WS_CLIPCHILDREN);
    CRect frame(0, 0, 384, 194);
    ::AdjustWindowRectEx(&frame, GetStyle(), FALSE, GetExStyle());
    SetWindowPos(nullptr, 0, 0, frame.Width(), frame.Height(), SWP_NOMOVE | SWP_NOZORDER);
    auto title = GetWindow(GW_CHILD);
    title->SetDlgCtrlID(IDC_STATIC_TITLE);
    title->SetWindowText(L"正在自动登录…");
    title->MoveWindow(78, 28, 278, 28);
    auto target = GetDlgItem(IDC_AUTOLOGIN_TARGET);
    target->ModifyStyle(0, SS_NOPREFIX | SS_ENDELLIPSIS);
    target->MoveWindow(28, 74, 328, 45);
    SetDlgItemText(IDCANCEL, L"取消自动登录");
    GetDlgItem(IDCANCEL)->MoveWindow(28, 132, 328, 36);
    Theme::Apply(*this);

    // 窗口图标与主窗口一致（任务栏显示）
    HICON hIcon = ::LoadIcon(AfxGetInstanceHandle(), MAKEINTRESOURCE(IDR_MAINFRAME));
    if (hIcon != nullptr)
    {
        SetIcon(hIcon, TRUE);
        SetIcon(hIcon, FALSE);
    }
    CenterWindow();

    // 防御：app 层保证 m_api 非空；万一为空，按失败关闭并给出原因
    if (m_api == nullptr)
    {
        m_failureNotice = L"自动登录未发起：登录接口未就绪";
        const HWND hwnd = GetSafeHwnd();
        ::PostMessage(hwnd, WM_CLOSE, 0, 0);  // 经消息循环安全关闭（OnInitDialog 内不直接 EndDialog）
        return TRUE;
    }

    // 显示正在自动登录的账号与服务器（帮助用户确认没有登错账号）
    if (CWnd* pTarget = GetDlgItem(IDC_AUTOLOGIN_TARGET))
    {
        const std::wstring account = L"@" + Utf8ToWide(m_username) + L"\r\n" + Utf8ToWide(m_api->GetServerUrl());
        pTarget->SetWindowText(account.c_str());
    }

    // 发起异步登录（模式同 CLoginDlg::OnOK：回调只 PostMessage 回本线程）
    const HWND hwnd = GetSafeHwnd();
    m_api->Login(m_username, m_password, [hwnd](const LoginOutcome& outcome) {
        // 工作线程：只投递结果，不碰 UI（回调不捕获 this，对话框先销毁也安全）
        auto* payload = new AutoLoginResultPayload();
        payload->outcome = outcome;
        if (::PostMessage(hwnd, WM_APP_AUTOLOGIN_RESULT, 0, reinterpret_cast<LPARAM>(payload)) == FALSE)
        {
            delete payload;  // 对话框已销毁：丢弃结果，无泄漏
        }
    });
    return TRUE;
}

LRESULT CAutoLoginDlg::OnAutoLoginResult(WPARAM /*wParam*/, LPARAM lParam)
{
    std::unique_ptr<AutoLoginResultPayload> payload(reinterpret_cast<AutoLoginResultPayload*>(lParam));
    const LoginOutcome& outcome = payload->outcome;

    if (outcome.status == LoginStatus::Success)
    {
        m_succeeded = true;
        CLogger::Instance().Info("自动登录成功（user=" + m_username + "）");
        EndDialog(IDOK);
        return 0;
    }

    // 失败：记录中文原因（与登录对话框同一文案函数），app 层在登录框状态栏展示
    m_failureNotice = L"自动登录失败：" + UiLoginText::BuildLoginErrorText(outcome);
    CLogger::Instance().Warn(
        "自动登录失败（status=" + std::to_string(static_cast<int>(outcome.status)) +
        "，http=" + std::to_string(outcome.httpStatusCode) + "）");
    EndDialog(IDCANCEL);
    return 0;
}
