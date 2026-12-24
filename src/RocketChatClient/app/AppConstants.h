#pragma once
#include <string>
namespace AppConstants
{
    constexpr const char* kCredentialTarget = "RocketChatClient";
    // CredMan 目标名不区分大小写，按地址 UTF-8 原始字节编码，保留子路径的大小写。
    inline std::string Target(const std::string& normalizedServer)
    {
        const char hex[] = "0123456789abcdef";
        std::string name = "RocketChatClient:server:";
        for (unsigned char c : normalizedServer)
        {
            name.push_back(hex[c >> 4]);
            name.push_back(hex[c & 15]);
        }
        return name;
    }
}
