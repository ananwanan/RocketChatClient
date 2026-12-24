#pragma once
#include <string>
namespace Desktop
{
    void Initialize();
    void Shutdown();
    bool Toast(const std::wstring& title, const std::wstring& body);
    std::wstring DumpDirectory();
    void InstallCrashHandler();
}
