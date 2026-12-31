#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#include <algorithm>

/// REST、媒体与 DDP 共用的代理默认值及传输重试规则。
namespace NetworkPolicy
{
inline constexpr bool USE_SYSTEM_PROXY = true;
inline constexpr int APPLICATION_TRANSPORT_RETRIES = 2;

/// 系统模式包含当前用户代理、PAC/WPAD；直连模式不读取代理配置。
inline DWORD WinHttpAccessType(bool systemProxy)
{
    return systemProxy ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY;
}

/// 仅重试连接故障及未取得有效响应。证书、参数、响应超限和未知错误均不重试。
inline bool TransientError(int code)
{
    const DWORD value = static_cast<DWORD>(code);
    const DWORD error = (value & 0xffff0000u) == 0x80070000u ? HRESULT_CODE(value) : value;
    switch (error)
    {
    case ERROR_TIMEOUT:
    case ERROR_WINHTTP_TIMEOUT:
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
    case ERROR_WINHTTP_CANNOT_CONNECT:
    case ERROR_WINHTTP_CONNECTION_ERROR:
    case ERROR_WINHTTP_RESEND_REQUEST:
    case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:  // WinRT 在收到响应头前遇到 EOF 时返回此错误。
    case 12031:                                  // WinINet ERROR_INTERNET_CONNECTION_RESET（Windows.Web.Http）
        return true;
    default:
        return false;
    }
}

/// 指数退避（毫秒），输入夹取避免移位溢出。
inline int RetryDelayMs(int retry)
{
    return 250 * (1 << (std::max)(0, (std::min)(retry, 4)));
}
}
