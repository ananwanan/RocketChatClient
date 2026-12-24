#pragma once

// UI 层文本转换辅助：core 层消息/配置/日志均为 UTF-8 std::string，
// MFC 控件（Unicode 工程）为 UTF-16 wchar_t；本头文件提供两者互转。
// 仅供 UI/app 层使用（core 层严禁 include 本文件，见 AGENTS.md 分层铁律）。

#include <string>

/// \brief UTF-8 → UTF-16（输入为空或转换失败时返回空串）。
inline std::wstring Utf8ToWide(const std::string& utf8)
{
    if (utf8.empty())
    {
        return std::wstring();
    }
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                          static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0)
    {
        return std::wstring();
    }
    std::wstring wide(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                          static_cast<int>(utf8.size()), &wide[0], len);
    return wide;
}

/// \brief UTF-16 → UTF-8（输入为空或转换失败时返回空串）。
inline std::string WideToUtf8(const std::wstring& wide)
{
    if (wide.empty())
    {
        return std::string();
    }
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                                          static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0)
    {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(len), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                          static_cast<int>(wide.size()), &utf8[0], len, nullptr, nullptr);
    return utf8;
}