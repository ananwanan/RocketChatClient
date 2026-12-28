#include "Desktop.h"
#include "core/util/CConfig.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propkey.h>
#include <propvarutil.h>
#include <dbghelp.h>
#include <roerrorapi.h>
#include <windows.ui.notifications.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.UI.Notifications.h>
#include <filesystem>
#include <cwchar>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")

namespace
{
namespace ToastAbi = ABI::Windows::UI::Notifications;
constexpr wchar_t AppId[] = L"RocketChatClient.Win32.Desktop";
wchar_t dumpPath[1024]{};
bool initialized = false;
bool shortcut = false;
LONG writing = 0;

bool RegisterShortcut()
{
    using winrt::check_hresult;
    wchar_t directory[MAX_PATH]{}, exe[32768]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PROGRAMS | CSIDL_FLAG_CREATE, nullptr, SHGFP_TYPE_CURRENT, directory)))
        return false;
    if (!GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe)))
        return false;
    const auto path = std::filesystem::path(directory) / L"RocketChatClient.lnk";
    // 安装包负责写入同名快捷方式。直接运行开发版时也可使用桌面 Toast。
    if (std::filesystem::is_regular_file(path))
        return true;
    winrt::com_ptr<IShellLinkW> link;
    check_hresult(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put())));
    check_hresult(link->SetPath(exe));
    auto props = link.as<IPropertyStore>();
    PROPVARIANT id{};
    check_hresult(InitPropVariantFromString(AppId, &id));
    auto hr = props->SetValue(PKEY_AppUserModel_ID, id);
    PropVariantClear(&id);
    check_hresult(hr);
    check_hresult(props->Commit());
    check_hresult(link.as<IPersistFile>()->Save(path.c_str(), TRUE));
    return true;
}

bool ToastSucceeded(HRESULT hr) noexcept
{
    if (SUCCEEDED(hr))
        return true;
    // 失败由托盘提醒接管，不把 WinRT 错误信息留给 UI 线程上的下一次调用。
    RoClearError();
    return false;
}

std::wstring Line(std::wstring s, size_t limit)
{
    if (s.size() > limit)
    {
        s.resize(limit);
        if (!s.empty() && IS_HIGH_SURROGATE(s.back()))
            s.pop_back();
        s += L"…";
    }
    for (auto& c : s)
        if (c < 32)
            c = L' ';
    return s;
}

LONG WINAPI SaveCrash(EXCEPTION_POINTERS* pointers)
{
    if (!dumpPath[0] || InterlockedExchange(&writing, 1))
        return EXCEPTION_CONTINUE_SEARCH;
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t file[1200]{};
    swprintf_s(
        file, L"%s\\RocketChatClient-%04u%02u%02u-%02u%02u%02u-%lu.dmp", dumpPath, t.wYear, t.wMonth, t.wDay, t.wHour,
        t.wMinute, t.wSecond, GetCurrentProcessId());
    HANDLE fd = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fd != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION exception{GetCurrentThreadId(), pointers, FALSE};
        const BOOL saved = MiniDumpWriteDump(
            GetCurrentProcess(), GetCurrentProcessId(), fd, MiniDumpNormal, &exception, nullptr, nullptr);
        CloseHandle(fd);
        if (!saved)
            DeleteFileW(file);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
}

void Desktop::Initialize()
{
    try
    {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        initialized = true;
        SetCurrentProcessExplicitAppUserModelID(AppId);
    }
    catch (...)
    {
    }
}

void Desktop::Shutdown()
{
    if (initialized)
        winrt::uninit_apartment();
    initialized = false;
}

bool Desktop::Toast(
    const std::wstring& title,
    const std::wstring& body,
    std::function<void()> activate,
    bool soundEnabled,
    std::function<void()>& hide)
{
    if (!initialized)
        return false;
    try
    {
        if (!shortcut)
            shortcut = RegisterShortcut();
        if (!shortcut)
            return false;
        using namespace winrt::Windows::UI::Notifications;
        // 首次通知时，即使快捷方式已存在，查询设置也可能返回 ERROR_NOT_FOUND。
        // 直接检查 ABI 返回值，避免 C++/WinRT 将可恢复的失败转为 hresult_error。
        auto manager =
            winrt::try_get_activation_factory<ToastNotificationManager, ToastAbi::IToastNotificationManagerStatics>();
        if (!manager)
            return false;
        const winrt::hstring id(AppId);
        winrt::com_ptr<ToastAbi::IToastNotifier> notifier;
        if (!ToastSucceeded(
                manager->CreateToastNotifierWithId(static_cast<HSTRING>(winrt::get_abi(id)), notifier.put())) ||
            !notifier)
            return false;
        ToastAbi::NotificationSetting setting{};
        if (!ToastSucceeded(notifier->get_Setting(&setting)) || setting != ToastAbi::NotificationSetting_Enabled)
            return false;

        winrt::Windows::Data::Xml::Dom::XmlDocument xml;
        xml.LoadXml(L"<toast><visual><binding template='ToastGeneric'><text/><text/></binding></visual></toast>");
        if (!soundEnabled)
        {
            auto audio = xml.CreateElement(L"audio");
            audio.SetAttribute(L"silent", L"true");
            xml.DocumentElement().AppendChild(audio);
        }
        auto nodes = xml.GetElementsByTagName(L"text");
        nodes.Item(0).AppendChild(xml.CreateTextNode(Line(title, 64)));
        nodes.Item(1).AppendChild(xml.CreateTextNode(Line(body, 140)));
        ToastNotification toast(xml);
        toast.Activated([activate = std::move(activate)](const auto&, const auto&) noexcept {
            try
            {
                if (activate)
                    activate();
            }
            catch (...)
            {
            }
        });
        auto notification = toast.try_as<ToastAbi::IToastNotification>();
        if (!notification || !ToastSucceeded(notifier->Show(notification.get())))
            return false;
        hide = [notifier, notification] {
            notifier->Hide(notification.get());
        };
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::wstring Desktop::DumpDirectory()
{
    return dumpPath;
}

void Desktop::InstallCrashHandler()
{
    auto config = CConfig::Instance().GetConfigFilePath();
    if (config.empty())
        return;
    auto path = std::filesystem::path(config).parent_path() / L"dumps";
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec || path.native().size() >= ARRAYSIZE(dumpPath))
        return;
    wcscpy_s(dumpPath, path.c_str());
    SetUnhandledExceptionFilter(SaveCrash);
}
