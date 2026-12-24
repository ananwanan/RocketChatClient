#pragma once

// 登录结果的共享 UI 文案（B2/B3）：CLoginDlg 与 CAutoLoginDlg（B3 启动自动登录）
// 对同一 LoginOutcome 需向用户呈现一致的中文提示，故集中于此，避免两处文案漂移。
//
// 仅供 UI/app 层使用（依赖 TextConv.h 与 core 层 LoginOutcome；core 层严禁
// include 本文件，见 AGENTS.md 分层铁律）。

#include "TextConv.h"
#include "core/api/RocketChatClientApi.h"

#include <string>

namespace UiLoginText
{

/// \brief 截取过长错误详情（状态栏仅两行高度，避免溢出不可读）
inline std::wstring TruncateForStatus(const std::wstring& text, size_t maxChars)
{
    if (text.size() <= maxChars)
    {
        return text;
    }
    return text.substr(0, maxChars) + L"…";
}

/// \brief LoginStatus → 面向用户的中文错误提示（B2 验收：失败有明确中文提示）。
///        NetworkError/ServerError 的 outcome.message 已是含细节的中文（B1 生成），
///        在其基础上补充行动建议；BadCredentials/InvalidParameter 用固定文案。
inline std::wstring BuildLoginErrorText(const LoginOutcome& outcome)
{
    switch (outcome.status)
    {
    case LoginStatus::InvalidParameter:
        return L"登录信息不完整，请检查服务器地址、用户名和密码";
    case LoginStatus::BadCredentials:
        return L"用户名或密码错误，请重试";
    case LoginStatus::NetworkError:
    {
        // B1 的 NetworkError 消息形如"网络请求失败：<传输层细节>（错误码 N）"：
        // 去掉冗余前缀后附在建议之后
        std::wstring detail = Utf8ToWide(outcome.message);
        const std::wstring prefix = L"网络请求失败：";
        if (detail.size() >= prefix.size() &&
            detail.compare(0, prefix.size(), prefix) == 0)
        {
            detail = detail.substr(prefix.size());
        }
        std::wstring text = L"无法连接服务器，请检查服务器地址与网络";
        if (!detail.empty())
        {
            text += L"：" + TruncateForStatus(detail, 60);
        }
        return text;
    }
    case LoginStatus::ServerError:
        return L"登录失败：" + TruncateForStatus(Utf8ToWide(outcome.message), 80);
    default:
        return L"登录失败，请重试";
    }
}

} // namespace UiLoginText
