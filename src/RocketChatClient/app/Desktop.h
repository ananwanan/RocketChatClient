#pragma once
#include <string>
#include <functional>
namespace Desktop
{
    void Initialize();
    void Shutdown();
    bool Toast(const std::wstring& title, const std::wstring& body,
               std::function<void()> activate);
    std::wstring DumpDirectory();
    void InstallCrashHandler();
}
