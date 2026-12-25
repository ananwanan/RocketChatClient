#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <string>
#pragma comment(lib, "bcrypt.lib")

// Keep server and user identifiers out of local filenames.
inline std::string CacheKey(const std::string& s)
{
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        return {};
    BYTE raw[32]{};
    auto status = BCryptHash(
        alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(s.data())), static_cast<ULONG>(s.size()), raw,
        sizeof(raw));
    BCryptCloseAlgorithmProvider(alg, 0);
    if (status < 0)
        return {};
    const char hex[] = "0123456789abcdef";
    std::string key;
    for (BYTE x : raw)
    {
        key += hex[x >> 4];
        key += hex[x & 15];
    }
    return key;
}
