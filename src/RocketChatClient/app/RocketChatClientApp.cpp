// RocketChatClientApp 实现：应用对象与会话生命周期编排（里程碑 B3）。
//
// 启动流程（B3）：
// 1. 日志/配置/公共控件/HTTP 客户端/登录 API 初始化（A2/A3/B2）；
// 2. TryAutoLogin——"记住我"且凭据库有凭据时经 CAutoLoginDlg 静默自动登录；
// 3. 登录 ↔ 主窗口循环——未登录弹 CLoginDlg（取消即退出）；主窗口返回
//    ID_SESSION_INVALID（401 且自动重登失败，API 层已清本地会话）则带原因回登录框；
// 4. LogoutAndShutdown——退出时尽力而为 Logout，随后关闭 HTTP 客户端并销毁 API。

#include "pch.h"
#include "RocketChatClientApp.h"
#include "AppConstants.h"
#include "Desktop.h"
#include <wincred.h>
#include "core/api/RocketChatClientApi.h"
#include "core/net/CHttpClient.h"
#include "core/util/CConfig.h"
#include "core/util/CLogger.h"
#include "core/util/CredentialStore.h"
#include "ui/AutoLoginDlg.h"
#include "ui/LoginDlg.h"
#include "ui/MainDlg.h"
#include "ui/TextConv.h"
#include "ui/Theme.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

BEGIN_MESSAGE_MAP(CRocketChatClientApp, CWinAppEx)
END_MESSAGE_MAP()

CRocketChatClientApp::CRocketChatClientApp() = default;

BOOL CRocketChatClientApp::InitInstance()
{
    // A2：初始化日志器（%APPDATA%\RocketChatClient\logs，按天滚动），并写启动日志
    if (m_lpCmdLine && _wcsicmp(m_lpCmdLine, L"--clear-credentials") == 0)
    {
        DWORD count = 0;
        PCREDENTIALW* items = nullptr;
        if (CredEnumerateW(L"RocketChatClient:server:*", 0, &count, &items))
        {
            for (DWORD i = 0; i < count; ++i)
                if (items[i]->Type == CRED_TYPE_GENERIC)
                    CredDeleteW(items[i]->TargetName, CRED_TYPE_GENERIC, 0);
            CredFree(items);
        }
        CredDeleteW(L"RocketChatClient", CRED_TYPE_GENERIC, 0);
        return FALSE;
    }
    CLogger::Instance().Initialize();
    CLogger::Instance().Info("RocketChatClient 启动（B3：会话生命周期——自动登录/401 失效回登录框/退出 Logout）");

    // A3：加载客户端配置（%APPDATA%\RocketChatClient\config.json；
    // 文件不存在或损坏时自动回退默认值，B2 登录框据此预填、B3 自动登录据此判断）
    std::string configError;
    const ConfigLoadResult configResult = CConfig::Instance().Initialize(std::string(), &configError);
    switch (configResult)
    {
    case ConfigLoadResult::Loaded:
        CLogger::Instance().Info("已加载客户端配置 config.json");
        break;
    case ConfigLoadResult::Missing:
        CLogger::Instance().Info("配置文件不存在，使用默认配置");
        break;
    case ConfigLoadResult::Corrupted:
        CLogger::Instance().Warn("配置文件损坏，已回退默认配置: " + configError);
        break;
    case ConfigLoadResult::NotInitialized:
        CLogger::Instance().Error("配置初始化失败: " + configError);
        break;
    }

    // 初始化公共控件（Common Controls 6.0 清单依赖见 pch.h）
    INITCOMMONCONTROLSEX initCtrls;
    initCtrls.dwSize = sizeof(initCtrls);
    initCtrls.dwICC = ICC_WIN95_CLASSES | ICC_DATE_CLASSES;
    InitCommonControlsEx(&initCtrls);

    CWinAppEx::InitInstance();

    Theme::Initialize();
    Desktop::Initialize();
    Desktop::InstallCrashHandler();
    std::wstring loginNotice;
    bool first = true;
    for (;;)
    {
        // 每次切换服务器均销毁并排空旧客户端，旧请求不会拿到新服务器的认证信息。
        m_httpClient = std::make_unique<CHttpClient>();
        m_httpClient->SetTransportRetryCount(NetworkPolicy::APPLICATION_TRANSPORT_RETRIES);
        std::string error;
        if (!m_httpClient->Initialize(&error))
        {
            AfxMessageBox(Utf8ToWide("HTTP 初始化失败 " + error).c_str());
            break;
        }
        m_api = std::make_unique<RocketChatClientApi>(m_httpClient.get());
        if (first)
        {
            first = false;
            // 迁移早期版本与当前配置一 致的单条凭据。只在尚无 profile 时迁移。
            auto cfg = CConfig::Instance().GetSettings();
            if (cfg.profiles.empty() && !cfg.serverUrl.empty())
            {
                std::string user, pass;
                if (cfg.rememberMe &&
                    CredentialStore::Read(AppConstants::kCredentialTarget, &user, &pass) ==
                        CredentialReadResult::Success &&
                    user == cfg.username && CredentialStore::Write(AppConstants::Target(cfg.serverUrl), user, pass))
                    CredentialStore::Delete(AppConstants::kCredentialTarget);
                cfg.profiles[cfg.serverUrl] = {cfg.username, cfg.rememberMe};
                CConfig::Instance().SetSettings(cfg);
                CConfig::Instance().Save();
            }
            if (!TryAutoLogin(&loginNotice))
            {
                // 用户可能取消了仍在执行的自动登录，不能让其迟到的结果覆盖手动选择。
                m_httpClient->Shutdown();
                m_api.reset();
                if (!m_httpClient->Initialize(&error))
                {
                    AfxMessageBox(L"无法重新初始化网络");
                    break;
                }
                m_api = std::make_unique<RocketChatClientApi>(m_httpClient.get());
            }
        }
        if (!m_api->IsLoggedIn())
        {
            CLoginDlg loginDlg(m_api.get(), nullptr, loginNotice);
            auto result = loginDlg.DoModal();
            m_pMainWnd = nullptr;
            if (result != IDOK)
                break;
        }
        INT_PTR result;
        {
            CMainDlg mainDlg(m_api.get());
            m_pMainWnd = &mainDlg;
            result = mainDlg.DoModal();
            m_pMainWnd = nullptr;
        }
        if (result != CMainDlg::ID_SWITCH && result != CMainDlg::ID_SESSION_INVALID)
        {
            m_bUserExit = (result == IDCANCEL);
            break;
        }
        loginNotice = result == CMainDlg::ID_SWITCH ? L"" : L"登录状态已失效，请重新登录";
        LogoutAndShutdown();
    }

    // 3) 退出清理：尽力而为注销 + 关闭 HTTP 客户端（见 LogoutAndShutdown）
    LogoutAndShutdown();

    CLogger::Instance().Info("RocketChatClient 退出");
    Desktop::Shutdown();
    Theme::Shutdown();
    CLogger::Instance().Shutdown();

    // 返回 FALSE：对话框应用退出 DoModal 后直接结束，不再进入默认消息循环
    return FALSE;
}

int CRocketChatClientApp::ExitInstance()
{
    // 模态对话框结束后没有外层消息循环，MFC 默认会返回最后一条消息的 wParam。
    const int result = CWinAppEx::ExitInstance();
    return m_bUserExit ? 0 : result;
}

bool CRocketChatClientApp::TryAutoLogin(std::wstring* failureNotice)
{
    if (failureNotice != nullptr)
    {
        failureNotice->clear();
    }
    if (m_api == nullptr)
    {
        return false;
    }

    // ---- 资格检查："记住我"已勾选 + 已配置服务器地址 + 凭据库存有凭据 ----
    // （与 B2 登录框预填同源：config.json 存服务器/用户名/记住我标志，密码在
    //  Credential Manager；authToken 不落盘，自动登录以已存密码重登即可）
    const CConfig::Settings settings = CConfig::Instance().GetSettings();
    if (!settings.rememberMe)
    {
        CLogger::Instance().Info("未尝试自动登录：未勾选“记住我”");
        return false;
    }
    if (settings.serverUrl.empty())
    {
        CLogger::Instance().Info("未尝试自动登录：未配置服务器地址");
        return false;
    }

    std::string credUser;
    std::string credPass;
    std::string credError;
    const CredentialReadResult readResult =
        CredentialStore::Read(AppConstants::Target(settings.serverUrl), &credUser, &credPass, &credError);
    if (readResult == CredentialReadResult::Error)
    {
        CLogger::Instance().Warn("未尝试自动登录：凭据库读取失败：" + credError);
        return false;
    }
    if (readResult == CredentialReadResult::NotFound || credUser.empty() || credPass.empty() ||
        credUser != settings.username)
    {
        // 无已存凭据（如被外部清理）：由用户在登录框手动输入密码
        CLogger::Instance().Info("未尝试自动登录：凭据库无已存凭据");
        return false;
    }

    // ---- 设置服务器地址（SetServerUrl 校验 + 规范化；非法则放弃自动登录，
    //      登录框提交时会再次校验并提示）----
    std::string urlError;
    if (!m_api->SetServerUrl(settings.serverUrl, &urlError))
    {
        CLogger::Instance().Warn("未尝试自动登录：服务器地址非法：" + urlError);
        return false;
    }

    // ---- 展示自动登录过渡框（静默登录；用户可取消转手动登录）----
    CLogger::Instance().Info("尝试自动登录（user=" + credUser + "，server=" + m_api->GetServerUrl() + "）");
    CAutoLoginDlg dlg(m_api.get(), credUser, credPass);
    credUser.clear();
    credPass.clear();  // 明文密码不多保留（对话框内部另存副本，析构时清除）
    if (dlg.DoModal() == IDOK)
    {
        return true;
    }

    // 失败或用户取消：失败原因（主动取消时为空）交 app 层在登录框状态栏展示
    if (failureNotice != nullptr)
    {
        *failureNotice = dlg.GetFailureNotice();
    }
    return false;
}

void CRocketChatClientApp::LogoutAndShutdown()
{
    // ---- B3：退出注销（尽力而为）----
    // Logout 为异步请求（回调在工作线程触发）：此刻模态对话框均已关闭、无消息
    // 循环运行，不存在阻塞 UI 的问题；最多等待 kLogoutWaitMs 让注销优雅完成。
    // 超时不再阻塞——CHttpClient::Shutdown 返回前会投递完全部在途回调（含本
    // 注销请求，届时结果记入日志），故无需担心 API 销毁后仍有回调。
    // 无论服务器结果如何，Logout 都会清除本地会话（B1 语义：残留已失效令牌比
    // 清除更糟），因此超时路径也不会遗留"假装在线"的会话。
    if (m_httpClient)
        m_httpClient->CancelAll();
    HANDLE doneEvent = nullptr;  // 注销完成事件（Shutdown 之后才关闭，见下）

    if (m_api != nullptr && m_api->IsLoggedIn())
    {
        constexpr DWORD kLogoutWaitMs = 5000;
        doneEvent = ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr);
        if (doneEvent == nullptr)
        {
            CLogger::Instance().Warn("退出注销：等待事件创建失败，转为不等待（Shutdown 仍会投递回调）");
        }

        m_api->Logout([doneEvent](const LogoutOutcome& outcome) {
            // 工作线程：只记日志（消息不含敏感信息），不碰 UI
            CLogger::Instance().Info("退出注销完成：" + outcome.message);
            if (doneEvent != nullptr)
            {
                ::SetEvent(doneEvent);
            }
        });

        if (doneEvent != nullptr && ::WaitForSingleObject(doneEvent, kLogoutWaitMs) != WAIT_OBJECT_0)
        {
            CLogger::Instance().Warn(
                "退出注销等待超时（" + std::to_string(kLogoutWaitMs) + "ms），注销请求仍在途；Shutdown 将投递其回调");
        }
    }
    else if (m_api != nullptr)
    {
        CLogger::Instance().Info("退出：未处于登录状态，无需注销");
    }

    // ---- 关闭 HTTP 客户端并销毁 API ----
    // Shutdown 返回前投递完全部在途/排队回调（含可能仍在途的退出注销），之后
    // 销毁 API 安全；事件句柄必须在 Shutdown 之后关闭（注销回调届时仍可能投递）。
    if (m_httpClient != nullptr)
    {
        m_httpClient->Shutdown();
    }
    if (doneEvent != nullptr)
    {
        ::CloseHandle(doneEvent);
    }
    m_api.reset();
    m_httpClient.reset();
}

// 应用唯一实例（MFC 框架约定）
CRocketChatClientApp theApp;
