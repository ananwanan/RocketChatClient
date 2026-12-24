// CredentialStore 实现：Windows Credential Manager（凭据管理器）封装（里程碑 B2）。
//
// 设计说明（与头文件类注释一致）：
// - 泛型凭据（CRED_TYPE_GENERIC）：TargetName 定位凭据，UserName 存用户名，
//   CredentialBlob 存密码（UTF-8 原始字节，CredMan 按二进制 blob 处理，天然支持
//   引号/换行/Unicode 等任意字节）；
// - Persist 使用 CRED_PERSIST_LOCAL_MACHINE（CREDENTIALW::Persist 成员，而非
//   CredWriteW 的 dwFlags 参数——后者必须为 0）：随用户配置文件持久保存；
// - 密码绝不落日志：日志只记目标名/用户名/错误码（AGENTS.md 安全条款）；
// - 错误描述用 FormatMessage 取系统文案（随系统语言），附错误码数值便于排查。

#include "CredentialStore.h"

#include "core/util/CLogger.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincred.h>

// CredMan 导入库（Windows 内置 advapi32；经 pragma 链接，不改动工程链接设置，
// 与 CHttpClient 链接 winhttp.lib 的方式一致）
#pragma comment(lib, "advapi32.lib")

#include <vector>

namespace
{

/// \brief UTF-8 转 UTF-16（失败返回空串；模式同 CConfig.cpp）
std::wstring Utf8ToWide(const std::string& text)
{
    if (text.empty())
    {
        return std::wstring();
    }
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                          static_cast<int>(text.size()), nullptr, 0);
    if (len <= 0)
    {
        return std::wstring();
    }
    std::wstring wide(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                          static_cast<int>(text.size()), &wide[0], len);
    return wide;
}

/// \brief UTF-16 转 UTF-8（失败返回空串；模式同 CConfig.cpp）
std::string WideToUtf8(const std::wstring& text)
{
    if (text.empty())
    {
        return std::string();
    }
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                          static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0)
    {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(len), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                          static_cast<int>(text.size()), &utf8[0], len, nullptr, nullptr);
    return utf8;
}

/// \brief 去除字符串尾部空白（CR/LF/空格/制表符）
void TrimTrailingWhitespace(std::string& text)
{
    const char* ws = " \t\r\n";
    const size_t end = text.find_last_not_of(ws);
    if (end == std::string::npos)
    {
        text.clear();
    }
    else
    {
        text.erase(end + 1);
    }
}

} // namespace

bool CredentialStore::Write(const std::string& targetName, const std::string& userName,
                            const std::string& password, std::string* errorMessage)
{
    if (targetName.empty())
    {
        const std::string message = "凭据目标名为空";
        if (errorMessage != nullptr)
        {
            *errorMessage = message;
        }
        CLogger::Instance().Warn("CredentialStore::Write 被拒绝：目标名为空");
        return false;
    }

    // 密码超长快速失败：CredMan 泛型凭据 blob 上限 MAX_BLOB_BYTES 字节（实测
    // 2561 字节起 CredWriteW 报 ERROR_BAD_DATA/1783），入口拦截给出明确提示
    if (password.size() > MAX_BLOB_BYTES)
    {
        const std::string message = "密码过长（" + std::to_string(password.size()) + " 字节，上限 " +
                                    std::to_string(MAX_BLOB_BYTES) + " 字节），无法存入 Credential Manager";
        if (errorMessage != nullptr)
        {
            *errorMessage = message;
        }
        CLogger::Instance().Warn("CredentialStore::Write 被拒绝：密码超长（" +
                                 std::to_string(password.size()) + " 字节）");
        return false;
    }

    // 宽字符串需存活至 CredWriteW 调用结束（CREDENTIALW 持有其指针），故先具名保存
    const std::wstring wideTarget = Utf8ToWide(targetName);
    const std::wstring wideUser = Utf8ToWide(userName);
    if (wideTarget.empty())
    {
        const std::string message = "凭据目标名无法转换为 Unicode";
        if (errorMessage != nullptr)
        {
            *errorMessage = message;
        }
        CLogger::Instance().Warn("CredentialStore::Write 被拒绝：目标名转换失败");
        return false;
    }

    CREDENTIALW credential = {};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = const_cast<LPWSTR>(wideTarget.c_str());
    credential.UserName = const_cast<LPWSTR>(wideUser.c_str());
    credential.Comment = const_cast<LPWSTR>(L"RocketChatClient");
    // 密码作为二进制 blob（UTF-8 字节；空密码 → 空 blob）。CredentialBlob 为
    // LPBYTE（unsigned char*），vector<BYTE>::data() 的 const 指针需 const_cast
    const std::vector<BYTE> blob(password.begin(), password.end());
    credential.CredentialBlob = blob.empty() ? nullptr : const_cast<BYTE*>(blob.data());
    credential.CredentialBlobSize = static_cast<DWORD>(blob.size());
    // 持久性经 CREDENTIALW::Persist 成员指定（CredWriteW 的 dwFlags 参数须为 0）
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;

    if (::CredWriteW(&credential, 0) != FALSE)
    {
        if (errorMessage != nullptr)
        {
            errorMessage->clear();
        }
        CLogger::Instance().Info("凭据已写入 Credential Manager（target=" + targetName +
                                 (userName.empty() ? std::string("）") : "，user=" + userName + "）"));
        return true;
    }

    const int error = static_cast<int>(::GetLastError());
    const std::string message = "写入凭据失败：" + DescribeError(error);
    if (errorMessage != nullptr)
    {
        *errorMessage = message;
    }
    CLogger::Instance().Warn("Credential Manager 写入失败（target=" + targetName + "）：" + message);
    return false;
}

CredentialReadResult CredentialStore::Read(const std::string& targetName, std::string* userName,
                                           std::string* password, std::string* errorMessage)
{
    if (targetName.empty())
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "凭据目标名为空";
        }
        return CredentialReadResult::Error;
    }

    const std::wstring wideTarget = Utf8ToWide(targetName);
    if (wideTarget.empty())
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "凭据目标名无法转换为 Unicode";
        }
        return CredentialReadResult::Error;
    }

    PCREDENTIALW credential = nullptr;
    if (::CredReadW(wideTarget.c_str(), CRED_TYPE_GENERIC, 0, &credential) != FALSE)
    {
        // 成功：取回用户名与密码字节（CredMan 返回的内存须用 CredFree 释放）
        if (userName != nullptr)
        {
            *userName = (credential->UserName != nullptr) ? WideToUtf8(credential->UserName) : std::string();
        }
        if (password != nullptr)
        {
            if (credential->CredentialBlob != nullptr && credential->CredentialBlobSize > 0)
            {
                // blob 为写入时的 UTF-8 原始字节（LPBYTE → const char* 需 reinterpret_cast）
                password->assign(reinterpret_cast<const char*>(credential->CredentialBlob),
                                 credential->CredentialBlobSize);
            }
            else
            {
                password->clear();
            }
        }
        ::CredFree(credential);
        if (errorMessage != nullptr)
        {
            errorMessage->clear();
        }
        return CredentialReadResult::Success;
    }

    const int error = static_cast<int>(::GetLastError());
    ::CredFree(credential);    // 失败时为 nullptr，调用安全（防御性保留）

    if (error == ERROR_NOT_FOUND)
    {
        // 凭据不存在：正常情况（如未勾选"记住我"），不记警告日志
        if (errorMessage != nullptr)
        {
            *errorMessage = "凭据不存在";
        }
        return CredentialReadResult::NotFound;
    }

    const std::string message = "读取凭据失败：" + DescribeError(error);
    if (errorMessage != nullptr)
    {
        *errorMessage = message;
    }
    CLogger::Instance().Warn("Credential Manager 读取失败（target=" + targetName + "）：" + message);
    return CredentialReadResult::Error;
}

bool CredentialStore::Delete(const std::string& targetName, std::string* errorMessage)
{
    if (targetName.empty())
    {
        const std::string message = "凭据目标名为空";
        if (errorMessage != nullptr)
        {
            *errorMessage = message;
        }
        CLogger::Instance().Warn("CredentialStore::Delete 被拒绝：目标名为空");
        return false;
    }

    const std::wstring wideTarget = Utf8ToWide(targetName);
    if (wideTarget.empty())
    {
        const std::string message = "凭据目标名无法转换为 Unicode";
        if (errorMessage != nullptr)
        {
            *errorMessage = message;
        }
        return false;
    }

    if (::CredDeleteW(wideTarget.c_str(), CRED_TYPE_GENERIC, 0) != FALSE)
    {
        if (errorMessage != nullptr)
        {
            errorMessage->clear();
        }
        CLogger::Instance().Debug("凭据已从 Credential Manager 删除（target=" + targetName + "）");
        return true;
    }

    const int error = static_cast<int>(::GetLastError());
    if (error == ERROR_NOT_FOUND)
    {
        // 幂等：本就不存在视为成功（如未勾选"记住我"时清除旧凭据）
        if (errorMessage != nullptr)
        {
            errorMessage->clear();
        }
        return true;
    }

    const std::string message = "删除凭据失败：" + DescribeError(error);
    if (errorMessage != nullptr)
    {
        *errorMessage = message;
    }
    CLogger::Instance().Warn("Credential Manager 删除失败（target=" + targetName + "）：" + message);
    return false;
}

bool CredentialStore::Exists(const std::string& targetName)
{
    std::string userName;
    std::string password;
    std::string errorMessage;
    // NotFound 与 Error 均返回 false（调用方只关心"是否可直接使用已存凭据"）
    return Read(targetName, &userName, &password, &errorMessage) == CredentialReadResult::Success;
}

std::string CredentialStore::DescribeError(int errorCode)
{
    if (errorCode == 0)
    {
        return "未知错误";
    }

    wchar_t buffer[512] = {};
    const DWORD length = ::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                          nullptr, static_cast<DWORD>(errorCode),
                                          MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                                          buffer, static_cast<DWORD>(_countof(buffer) - 1), nullptr);
    std::string description;
    if (length > 0)
    {
        description = WideToUtf8(std::wstring(buffer, length));
        TrimTrailingWhitespace(description);    // 系统文案尾部常带 CRLF
    }
    if (description.empty())
    {
        description = "未知错误";
    }
    return description + "（错误码 " + std::to_string(errorCode) + "）";
}