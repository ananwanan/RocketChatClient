// LoginDlg 实现：登录对话框（里程碑 B2）。
//
// 设计说明（与头文件类注释一致）：
// - 登录经 B1 RocketChatClientApi::Login 全异步发起；回调在 CHttpClient 工作线程
//   触发，回调内仅将结果以堆载荷 PostMessage 回 UI 线程（绝不直接操作 UI，
//   AGENTS.md 线程模型）。对话框若先于结果销毁，PostMessage 失败、载荷即被丢弃，
//   无悬空访问（回调只捕获 HWND，不捕获 this）；
// - 登录期间禁用全部输入与登录按钮（防重复提交）；回车由 DEFPUSHBUTTON 映射为
//   IDOK → OnOK；Esc 由 IDCANCEL 按钮承接（默认行为）；
// - 服务器地址未输入协议前缀时，NormalizeServerUrl 默认补全 http://（内网部署
//   多为明文 HTTP），并在状态栏提示（docs/01-开发步骤.md B1 注释的 UI 提示约定）；
// - "记住我"凭据经 CredentialStore（Windows Credential Manager）持久化：仅登录
//   成功后写入；取消勾选则删除旧凭据；密码绝不落日志。
// - 失败提示文案集中于 ui/LoginErrorText.h（与 B3 自动登录过渡框 CAutoLoginDlg
//   共用，避免文案漂移）；凭据目标名集中于 app/AppConstants.h（B3 自动登录读取）。

#include "pch.h"
#include "Theme.h"
#include "LoginDlg.h"

#include "app/AppConstants.h"
#include "LoginErrorText.h"
#include "TextConv.h"
#include "core/api/RocketChatClientApi.h"
#include "core/util/CConfig.h"
#include "core/util/CLogger.h"
#include "core/util/CredentialStore.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{

/// \brief 自定义消息：登录结果由 CHttpClient 工作线程 PostMessage 回 UI 线程。
constexpr UINT WM_APP_LOGIN_RESULT = WM_APP + 0x200;
constexpr int FIELD_TOP = 96, FIELD_STEP = 74;

// 保留可编辑组合框原有的文本子窗口、历史下拉列表和键盘处理，只替换外围边框与下拉箭头。
LRESULT CALLBACK PaintServerCombo(HWND combo, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR)
{
    if (message == WM_NCDESTROY)
        ::RemoveWindowSubclass(combo, PaintServerCombo, id);
    COMBOBOXINFO info{sizeof(info)};
    if ((message != WM_PAINT && message != WM_PRINTCLIENT) || !::GetComboBoxInfo(combo, &info) || !info.hwndItem)
        return ::DefSubclassProc(combo, message, wp, lp);
    PAINTSTRUCT paint{};
    const auto hdc = message == WM_PAINT ? ::BeginPaint(combo, &paint) : reinterpret_cast<HDC>(wp);
    CRect bounds;
    ::GetClientRect(combo, &bounds);
    const auto saved = ::SaveDC(hdc);
    ::ExcludeClipRect(hdc, info.rcItem.left, info.rcItem.top, info.rcItem.right, info.rcItem.bottom);
    CDC::FromHandle(hdc)->FillSolidRect(bounds, Theme::Panel);
    Theme::Icon(hdc, info.rcButton, L'\uf078', Theme::Secondary);
    ::RestoreDC(hdc, saved);
    if (message == WM_PAINT)
        ::EndPaint(combo, &paint);
    return 0;
}

/// \brief 堆载的登录结果：工作线程 new、UI 线程经消息取出后 delete。
///        PostMessage 失败（对话框已销毁）时由工作线程就地释放，无泄漏/悬空。
struct LoginResultPayload
{
    LoginOutcome outcome;
};

/// \brief 去除首尾空白（空格/制表符/CR/LF；模式同 RocketChatClientApi.cpp）
std::string TrimCopy(const std::string& text)
{
    const char* ws = " \t\r\n";
    const size_t begin = text.find_first_not_of(ws);
    if (begin == std::string::npos)
    {
        return std::string();
    }
    const size_t end = text.find_last_not_of(ws);
    return text.substr(begin, end - begin + 1);
}

/// \brief 控件文本（UTF-16）→ 去首尾空白的 UTF-8（服务器地址/用户名用；
///        密码不得裁剪，故不经本函数）
std::string TrimmedUtf8Of(CWnd* pControl)
{
    if (pControl == nullptr)
    {
        return std::string();
    }
    CString text;
    pControl->GetWindowText(text);
    return TrimCopy(WideToUtf8(std::wstring(text)));
}

}  // namespace

CLoginDlg::CLoginDlg(RocketChatClientApi* api, CWnd* pParent, const std::wstring& initialNotice)
    : CDialogEx(IDD_ROCKETCHATCLIENT_LOGIN, pParent),
      m_api(api),
      m_initialNotice(initialNotice)
{
}

BEGIN_MESSAGE_MAP(CLoginDlg, CDialogEx)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDOK, IDCANCEL, &CLoginDlg::OnDrawButton)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_REMEMBER_CHECK, IDC_REMEMBER_CHECK, &CLoginDlg::OnDrawButton)
    ON_CONTROL_RANGE(EN_SETFOCUS, IDC_USERNAME_EDIT, IDC_PASSWORD_EDIT, &CLoginDlg::OnFieldFocus)
    ON_CONTROL_RANGE(EN_KILLFOCUS, IDC_USERNAME_EDIT, IDC_PASSWORD_EDIT, &CLoginDlg::OnFieldFocus)
    ON_CONTROL_RANGE(CBN_SETFOCUS, IDC_SERVER_URL_COMBO, IDC_SERVER_URL_COMBO, &CLoginDlg::OnFieldFocus)
    ON_CONTROL_RANGE(CBN_KILLFOCUS, IDC_SERVER_URL_COMBO, IDC_SERVER_URL_COMBO, &CLoginDlg::OnFieldFocus)
    ON_MESSAGE(WM_APP_LOGIN_RESULT, &CLoginDlg::OnLoginResult)
    ON_WM_PAINT()
    ON_WM_CTLCOLOR()
    ON_CBN_SELCHANGE(IDC_SERVER_URL_COMBO, &CLoginDlg::OnServerSelect)
    ON_CBN_EDITCHANGE(IDC_SERVER_URL_COMBO, &CLoginDlg::OnServerEdit)
    ON_EN_CHANGE(IDC_USERNAME_EDIT, &CLoginDlg::OnUserEdit)
END_MESSAGE_MAP()

void CLoginDlg::OnFieldFocus(UINT)
{
    Invalidate(FALSE);
}

void CLoginDlg::OnPaint()
{
    CPaintDC dc(this);
    const auto hdc = dc.GetSafeHdc();
    CRect mark(28, 21, 66, 59);
    Theme::Round(hdc, mark, 11, Theme::Primary);
    mark.DeflateRect(7, 7);
    Theme::Symbol(hdc, mark, IDC_CHATS, RGB(255, 255, 255));
    const auto focus = ::GetFocus();
    int top = FIELD_TOP;
    for (int id : {IDC_SERVER_URL_COMBO, IDC_USERNAME_EDIT, IDC_PASSWORD_EDIT})
    {
        const auto field = GetDlgItem(id)->GetSafeHwnd();
        const bool active = focus == field || ::IsChild(field, focus);
        CRect bounds(28, top, 356, top + 40);
        Theme::Round(hdc, bounds, 9, active ? Theme::Accent : Theme::Panel);
        bounds.DeflateRect(1, 1);
        Theme::Round(hdc, bounds, 8, Theme::Panel);
        top += FIELD_STEP;
    }
}

void CLoginDlg::OnDrawButton(UINT id, NMHDR* header, LRESULT* result)
{
    const auto& draw = *reinterpret_cast<NMCUSTOMDRAW*>(header);
    if (id != IDC_REMEMBER_CHECK)
    {
        *result = Theme::DrawButton(draw);
        return;
    }
    *result = CDRF_DODEFAULT;
    if (!Theme::Dark || draw.dwDrawStage != CDDS_PREPAINT)
        return;
    const bool checked = IsDlgButtonChecked(id) == BST_CHECKED;
    const bool enabled = !!::IsWindowEnabled(header->hwndFrom);
    const auto ink = enabled ? Theme::Ink : Theme::Secondary;
    const auto edge = draw.uItemState & (CDIS_HOT | CDIS_FOCUS) ? Theme::Accent : Theme::Secondary;
    auto dc = CDC::FromHandle(draw.hdc);
    const int saved = dc->SaveDC();
    dc->FillSolidRect(&draw.rc, Theme::Surface);
    CRect box(0, 5, 16, 21);
    Theme::Round(draw.hdc, box, 5, checked && enabled ? Theme::Primary : edge);
    if (checked)
        Theme::Icon(draw.hdc, box, L'\uf00c', RGB(255, 255, 255));
    else
    {
        box.DeflateRect(1, 1);
        Theme::Round(draw.hdc, box, 4, Theme::Surface);
    }
    CRect text(draw.rc);
    text.left += 24;
    CString label;
    GetDlgItemText(id, label);
    dc->SetBkMode(TRANSPARENT);
    dc->SelectObject(GetFont());
    dc->SetTextColor(ink);
    dc->DrawText(label, text, DT_SINGLELINE | DT_VCENTER);
    dc->RestoreDC(saved);
    *result = CDRF_SKIPDEFAULT;
}

BOOL CLoginDlg::OnInitDialog()
{
    CDialogEx::OnInitDialog();
    Theme::SetDark(true);
    Theme::Apply(*this);
    m_filling = true;
    ModifyStyle(0, WS_CLIPCHILDREN);
    CRect frame(0, 0, 384, 444);
    ::AdjustWindowRectEx(&frame, GetStyle(), FALSE, GetExStyle());
    SetWindowPos(nullptr, 0, 0, frame.Width(), frame.Height(), SWP_NOMOVE | SWP_NOZORDER);
    GetDlgItem(IDC_STATIC_TITLE)->MoveWindow(78, 28, 278, 28);
    int top = FIELD_TOP;
    for (auto child = GetWindow(GW_CHILD); child; child = child->GetNextWindow())
    {
        if (LOWORD(child->GetDlgCtrlID()) == 0xffff)
        {
            child->MoveWindow(28, top - 23, 328, 20);
            top += FIELD_STEP;
        }
    }
    auto server = GetDlgItem(IDC_SERVER_URL_COMBO);
    server->MoveWindow(38, FIELD_TOP + 8, 308, 188);
    if (Theme::Dark)
        ::SetWindowSubclass(server->GetSafeHwnd(), PaintServerCombo, 1, 0);
    top = FIELD_TOP;
    for (int id : {IDC_USERNAME_EDIT, IDC_PASSWORD_EDIT})
    {
        auto field = GetDlgItem(id);
        field->ModifyStyleEx(WS_EX_CLIENTEDGE, 0, SWP_FRAMECHANGED);
        field->ModifyStyle(WS_BORDER, 0, SWP_FRAMECHANGED);
        top += FIELD_STEP;
        field->MoveWindow(40, top + 10, 304, 22);
    }
    GetDlgItem(IDC_REMEMBER_CHECK)->MoveWindow(28, 296, 110, 26);
    GetDlgItem(IDC_STATUS_TEXT)->MoveWindow(28, 330, 328, 46);
    GetDlgItem(IDCANCEL)->MoveWindow(28, 378, 100, 40);
    GetDlgItem(IDOK)->MoveWindow(138, 378, 218, 40);

    // 窗口图标与主窗口一致（任务栏显示）
    HICON hIcon = ::LoadIcon(AfxGetInstanceHandle(), MAKEINTRESOURCE(IDR_MAINFRAME));
    if (hIcon != nullptr)
    {
        SetIcon(hIcon, TRUE);
        SetIcon(hIcon, FALSE);
    }
    CenterWindow();

    // ---- 预填：config.json（服务器/历史/用户名/记住我）----
    const CConfig::Settings settings = CConfig::Instance().GetSettings();

    CComboBox* pServerCombo = static_cast<CComboBox*>(GetDlgItem(IDC_SERVER_URL_COMBO));
    if (pServerCombo != nullptr)
    {
        pServerCombo->ResetContent();
        for (const std::string& historyUrl : settings.serverHistory)
        {
            const std::wstring wideUrl = Utf8ToWide(historyUrl);
            if (!wideUrl.empty())
            {
                pServerCombo->AddString(wideUrl.c_str());
            }
        }
        for (const auto& pair : settings.profiles)
        {
            auto value = Utf8ToWide(pair.first);
            if (pServerCombo->FindStringExact(-1, value.c_str()) == CB_ERR)
                pServerCombo->AddString(value.c_str());
        }
        if (!settings.serverUrl.empty())
        {
            // 可编辑下拉框：SetWindowText 写入编辑区文本
            pServerCombo->SetWindowText(Utf8ToWide(settings.serverUrl).c_str());
        }
    }

    CWnd* pUsername = GetDlgItem(IDC_USERNAME_EDIT);
    if (pUsername != nullptr && !settings.username.empty())
    {
        pUsername->SetWindowText(Utf8ToWide(settings.username).c_str());
    }

    CButton* pRemember = static_cast<CButton*>(GetDlgItem(IDC_REMEMBER_CHECK));
    if (pRemember != nullptr)
    {
        pRemember->SetCheck(settings.rememberMe ? BST_CHECKED : BST_UNCHECKED);
    }

    // ---- 预填：Credential Manager（"记住我"时取回已存凭据；密码框掩码显示）----
    bool prefilledFromVault = false;
    if (settings.rememberMe)
    {
        std::string credUser;
        std::string credPass;
        std::string credError;
        const CredentialReadResult readResult =
            CredentialStore::Read(AppConstants::Target(settings.serverUrl), &credUser, &credPass, &credError);
        if (readResult == CredentialReadResult::Success && credUser == settings.username)
        {
            // 凭据库为准（与 config 同源写入，正常一致；不一致时凭据库更可信）
            if (!credUser.empty() && pUsername != nullptr)
            {
                pUsername->SetWindowText(Utf8ToWide(credUser).c_str());
            }
            CWnd* pPassword = GetDlgItem(IDC_PASSWORD_EDIT);
            if (pPassword != nullptr && !credPass.empty())
            {
                pPassword->SetWindowText(Utf8ToWide(credPass).c_str());
                prefilledFromVault = true;
                m_vaultServer = settings.serverUrl;
                m_vaultUser = credUser;
            }
        }
        else if (readResult == CredentialReadResult::Error)
        {
            // 凭据库访问异常：不阻止登录（用户重新输入即可），仅记日志
            CLogger::Instance().Warn("预填凭据失败：" + credError);
        }
        // NotFound：勾了"记住我"但无已存凭据（如被外部清理）→ 密码留空由用户输入
    }

    // ---- 焦点策略：第一个空缺字段；均已填时保持框架默认（登录按钮）----
    CWnd* pFocus = nullptr;
    if (pServerCombo != nullptr && TrimmedUtf8Of(pServerCombo).empty())
    {
        pFocus = pServerCombo;
    }
    else if (pUsername != nullptr && TrimmedUtf8Of(pUsername).empty())
    {
        pFocus = pUsername;
    }
    else
    {
        CWnd* pPassword = GetDlgItem(IDC_PASSWORD_EDIT);
        if (pPassword != nullptr && TrimmedUtf8Of(pPassword).empty())
        {
            pFocus = pPassword;
        }
    }
    if (pFocus != nullptr)
    {
        pFocus->SetFocus();
    }

    if (prefilledFromVault)
    {
        SetStatus(L"已填入保存的登录凭据，按回车或点击“登录”即可", false);
    }

    // B3：初始提示（自动登录失败原因 / 会话失效原因，app 层传入）——比预填提示
    // 更重要，以其覆盖（红色错误样式）
    if (!m_initialNotice.empty())
    {
        SetStatus(m_initialNotice, true);
    }
    m_filling = false;
    return pFocus == nullptr;
}

void CLoginDlg::OnUserEdit()
{
    if (m_filling || m_vaultServer.empty())
        return;
    SetDlgItemText(IDC_PASSWORD_EDIT, L"");
    m_vaultServer.clear();
}

void CLoginDlg::OnServerEdit()
{
    if (m_filling)
        return;
    m_vaultServer.clear();
    SetDlgItemText(IDC_PASSWORD_EDIT, L"");
    CheckDlgButton(IDC_REMEMBER_CHECK, BST_UNCHECKED);
}

void CLoginDlg::OnServerSelect()
{
    auto combo = static_cast<CComboBox*>(GetDlgItem(IDC_SERVER_URL_COMBO));
    const int index = combo->GetCurSel();
    if (index == CB_ERR)
        return;
    CString wide;
    combo->GetLBText(index, wide);
    auto url = WideToUtf8(wide.GetString());
    const auto settings = CConfig::Instance().GetSettings();
    auto it = settings.profiles.find(url);
    m_filling = true;
    m_vaultServer.clear();
    SetDlgItemText(IDC_PASSWORD_EDIT, L"");
    SetDlgItemText(IDC_USERNAME_EDIT, L"");
    CheckDlgButton(IDC_REMEMBER_CHECK, BST_UNCHECKED);
    if (it != settings.profiles.end())
    {
        const auto& profile = it->second;
        SetDlgItemText(IDC_USERNAME_EDIT, Utf8ToWide(profile.username).c_str());
        CheckDlgButton(IDC_REMEMBER_CHECK, profile.rememberMe ? BST_CHECKED : BST_UNCHECKED);
        std::string user, pass;
        if (profile.rememberMe &&
            CredentialStore::Read(AppConstants::Target(url), &user, &pass) == CredentialReadResult::Success &&
            user == profile.username)
        {
            SetDlgItemText(IDC_PASSWORD_EDIT, Utf8ToWide(pass).c_str());
            m_vaultServer = url;
            m_vaultUser = user;
        }
    }
    m_filling = false;
    SetStatus(L"请确认服务器地址和账号", false);
}

void CLoginDlg::OnOK()
{
    if (m_loggingIn)
    {
        return;  // 登录在途：忽略重复提交（回车/登录按钮）
    }
    if (m_api == nullptr)
    {
        SetStatus(L"登录接口未就绪，请重启程序", true);
        return;
    }

    // ---- 收集输入（服务器/用户名裁剪空白；密码原样保留）----
    CWnd* pServerCombo = GetDlgItem(IDC_SERVER_URL_COMBO);
    CWnd* pUsername = GetDlgItem(IDC_USERNAME_EDIT);
    CWnd* pPassword = GetDlgItem(IDC_PASSWORD_EDIT);
    CButton* pRemember = static_cast<CButton*>(GetDlgItem(IDC_REMEMBER_CHECK));

    const std::string serverInput = TrimmedUtf8Of(pServerCombo);
    const std::string username = TrimmedUtf8Of(pUsername);
    std::string password;
    if (pPassword != nullptr)
    {
        CString passwordWide;
        pPassword->GetWindowText(passwordWide);
        password = WideToUtf8(std::wstring(passwordWide));  // 密码不裁剪（首尾空格可能是密码的一部分）
    }
    const bool rememberMe = (pRemember != nullptr && pRemember->GetCheck() == BST_CHECKED);

    // ---- 本地校验（中文提示，B2 验收）----
    if (serverInput.empty())
    {
        SetStatus(L"请输入服务器地址", true);
        if (pServerCombo != nullptr)
            pServerCombo->SetFocus();
        return;
    }
    if (username.empty())
    {
        SetStatus(L"请输入用户名", true);
        if (pUsername != nullptr)
            pUsername->SetFocus();
        return;
    }
    if (password.empty())
    {
        SetStatus(L"请输入密码", true);
        if (pPassword != nullptr)
            pPassword->SetFocus();
        return;
    }

    // ---- 服务器地址规范化/校验（B1 SetServerUrl；错误消息已是中文）----
    const std::string normalized = RocketChatClientApi::NormalizeServerUrl(serverInput);
    if (!m_vaultServer.empty() && (m_vaultServer != normalized || m_vaultUser != username))
    {
        OnServerEdit();
        SetStatus(L"服务器或用户名已变更，请重新输入密码", true);
        return;
    }
    const bool schemeAdded = (serverInput.find("://") == std::string::npos) && !normalized.empty();

    std::string urlError;
    if (!m_api->SetServerUrl(serverInput, &urlError))
    {
        SetStatus(Utf8ToWide(urlError).c_str(), true);
        CLogger::Instance().Warn("登录未发起：服务器地址非法：" + urlError);
        if (pServerCombo != nullptr)
            pServerCombo->SetFocus();
        return;
    }
    const std::string serverUrl = m_api->GetServerUrl();

    // ---- 发起异步登录（回调在工作线程触发，仅 PostMessage 回本线程）----
    m_submitServerUrl = serverUrl;
    m_submitUsername = username;
    m_submitPassword = password;
    m_submitRememberMe = rememberMe;
    m_loggingIn = true;
    SetInputEnabled(false);
    SetStatus(schemeAdded ? L"正在登录…（未输入协议前缀，已默认使用 http://）" : L"正在登录…", false);
    CLogger::Instance().Info(
        "登录对话框提交（user=" + username + "，server=" + serverUrl + (rememberMe ? "，记住我）" : "）"));

    const HWND hwnd = GetSafeHwnd();
    m_api->Login(username, password, [hwnd](const LoginOutcome& outcome) {
        // 工作线程：只投递结果，不碰 UI（回调不捕获 this，对话框先销毁也安全）
        auto* payload = new LoginResultPayload();
        payload->outcome = outcome;
        if (::PostMessage(hwnd, WM_APP_LOGIN_RESULT, 0, reinterpret_cast<LPARAM>(payload)) == FALSE)
        {
            delete payload;  // 对话框已销毁：丢弃结果，无泄漏
        }
    });
}

LRESULT CLoginDlg::OnLoginResult(WPARAM /*wParam*/, LPARAM lParam)
{
    std::unique_ptr<LoginResultPayload> payload(reinterpret_cast<LoginResultPayload*>(lParam));
    const LoginOutcome& outcome = payload->outcome;
    m_loggingIn = false;

    if (outcome.status == LoginStatus::Success)
    {
        // 持久化（config + Credential Manager）后关闭对话框，app 层转入主窗口
        PersistSuccess(m_submitServerUrl, m_submitUsername, m_submitPassword, m_submitRememberMe);
        m_submitPassword.clear();
        EndDialog(IDOK);
        return 0;
    }

    // ---- 失败：恢复输入，内联中文提示（B2 验收），并记日志（不含密码）----
    SetInputEnabled(true);
    SetStatus(UiLoginText::BuildLoginErrorText(outcome), true);
    CLogger::Instance().Warn(
        "登录失败（status=" + std::to_string(static_cast<int>(outcome.status)) +
        "，http=" + std::to_string(outcome.httpStatusCode) + "）");

    // 凭据错误：聚焦密码框并全选，便于直接重试
    if (outcome.status == LoginStatus::BadCredentials)
    {
        if (CEdit* pPassword = dynamic_cast<CEdit*>(GetDlgItem(IDC_PASSWORD_EDIT)))
        {
            pPassword->SetFocus();
            pPassword->SetSel(0, -1);
        }
    }
    return 0;
}

void CLoginDlg::PersistSuccess(
    const std::string& serverUrl,
    const std::string& username,
    const std::string& password,
    bool rememberMe)
{
    // 1) config.json：服务器地址/用户名/记住我/服务器历史（绝不存密码，AGENTS.md 安全条款）
    {
        CConfig::Settings settings = CConfig::Instance().GetSettings();
        settings.serverUrl = serverUrl;
        settings.username = username;
        settings.rememberMe = rememberMe;
        settings.profiles[serverUrl] = CConfig::Profile{username, rememberMe};
        CConfig::Instance().SetSettings(settings);
        CConfig::Instance().AddServerToHistory(serverUrl);
        std::string saveError;
        if (!CConfig::Instance().Save(&saveError))
        {
            CLogger::Instance().Warn("登录成功但保存配置失败：" + saveError);
        }
    }

    // 2) Credential Manager：记住我 → 写入凭据；否则删除旧凭据。
    //    凭据写入失败不阻止进入主窗口（下次登录重新输入密码即可），仅记日志。
    std::string credError;
    if (rememberMe)
    {
        if (!CredentialStore::Write(AppConstants::Target(serverUrl), username, password, &credError))
        {
            CredentialStore::Delete(AppConstants::Target(serverUrl));
            CLogger::Instance().Warn("登录成功但写入 Credential Manager 失败：" + credError + "（不影响本次登录）");
        }
    }
    else if (!CredentialStore::Delete(AppConstants::Target(serverUrl), &credError))
    {
        CLogger::Instance().Warn("清除已保存凭据失败：" + credError);
    }
}

HBRUSH CLoginDlg::OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor)
{
    const auto fallback = CDialogEx::OnCtlColor(pDC, pWnd, nCtlColor);
    const int id = pWnd ? pWnd->GetDlgCtrlID() : 0;
    const bool field = id == IDC_SERVER_URL_COMBO || id == IDC_USERNAME_EDIT || id == IDC_PASSWORD_EDIT;
    const auto hbr = Theme::ControlColor(pDC, field ? CTLCOLOR_EDIT : nCtlColor, fallback);
    if (id == IDC_STATUS_TEXT)
    {
        const auto error = Theme::Dark ? RGB(255, 131, 126) : RGB(179, 38, 38);
        pDC->SetTextColor(m_statusIsError ? error : Theme::Secondary);
    }
    else if (Theme::Dark && (LOWORD(id) == 0xffff || (field && !pWnd->IsWindowEnabled())))
        pDC->SetTextColor(Theme::Secondary);
    return hbr;
}

void CLoginDlg::SetStatus(const std::wstring& text, bool isError)
{
    m_statusIsError = isError;
    if (CWnd* pStatus = GetDlgItem(IDC_STATUS_TEXT))
    {
        pStatus->SetWindowText(text.c_str());
    }
}

void CLoginDlg::SetInputEnabled(bool enabled)
{
    const int ids[] = {IDC_SERVER_URL_COMBO, IDC_USERNAME_EDIT, IDC_PASSWORD_EDIT, IDC_REMEMBER_CHECK, IDOK};
    for (const int id : ids)
    {
        if (CWnd* pControl = GetDlgItem(id))
        {
            pControl->EnableWindow(enabled);
        }
    }
}
