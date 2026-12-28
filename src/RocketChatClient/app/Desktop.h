#pragma once
#include <string>
#include <functional>

namespace Desktop
{
void Initialize();
void Shutdown();
/// 显示可点击的消息通知。关闭声音时只静音这条通知，失败时返回 false 供调用方改用托盘提醒。
bool Toast(
    const std::wstring& title,
    const std::wstring& body,
    std::function<void()> activate,
    bool soundEnabled,
    std::function<void()>& hide);
std::wstring DumpDirectory();
void InstallCrashHandler();
}
