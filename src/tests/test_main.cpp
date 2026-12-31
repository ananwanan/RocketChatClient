// RocketChatClientTests：core 层单元测试入口。
// 独立 exe，不依赖 MFC，第三方源码随仓库编译（断言宏见 test_assert.h）。
// 构建：msbuild src\RocketChatClient\RocketChatClient.sln /p:Configuration=Debug /p:Platform=x64
// 运行：build\x64\Debug\RocketChatClientTests.exe（全部通过时退出码为 0）

#include "test_assert.h"
#include "core/util/CLogger.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <roapi.h>

#include <cstdio>
#include <string>

/// \brief 运行 nlohmann/json 相关测试，返回该套件的失败断言数。
int RunJsonTests();

/// \brief 运行 CLogger 相关测试，返回该套件的失败断言数。
int RunLoggerTests();

/// \brief 运行 CConfig 相关测试，返回该套件的失败断言数。
int RunConfigTests();

/// 验证内存与持久化消息缓存的跨会话导出。
int RunHistoryTests();

/// 验证持久化草稿恢复、账号隔离、失败保护及关闭排空。
int RunDraftStoreTests();

/// \brief 运行 CredentialStore 相关测试（里程碑 B2），返回该套件的失败断言数。
int RunCredentialStoreTests();

/// \brief 运行 CHttpClient 相关测试（内置本地 mock HTTP 服务器），返回该套件的失败断言数。
int RunHttpClientTests();
/// 验证真实 WinHTTP WebSocket 传输上的模拟 DDP 断线恢复。
int RunDdpTests();

/// \brief 运行 RocketChatClientApi 相关测试（里程碑 B1；内置 mock Rocket.Chat 服务器，
///        另含环境变量门控的真实服务器验收套件），返回该套件的失败断言数。
int RunApiTests();

/// \brief 运行 MessagePager 相关测试（里程碑 C3；纯 std C++ 分页状态机），
///        返回该套件的失败断言数。
int RunMessagePagerTests();

/// 验证托盘提醒的会话顺序与清除条件。
int RunTrayTests();

/// 图片编解码和缩放测试。
int RunImageTests();

/// 弹出控件布局测试。
int RunLayoutTests();

/// 公式定界、内嵌排版和回退用例。
int RunLatexTests();

/// 表情短码、图片及布局测试。
int RunEmojiTests();

namespace
{

/// \brief 测试进程的日志目录：系统临时目录下的兄弟目录（不污染主程序的 %APPDATA% 日志）。
///        注意：目录名必须避开 test_logger 的 %TEMP%\RocketChatClientTests（该套件
///        结束时会 RemoveTree 删除整个目录树）。CLogger 单例日志写入此处，
///        便于排查 CHttpClient 等 core 模块的测试失败。
std::string TempLogDir()
{
    wchar_t widePath[MAX_PATH] = {0};
    if (::GetTempPathW(MAX_PATH, widePath) == 0)
    {
        return std::string();
    }
    // cchWideChar=-1：返回值与输出均含尾部 '\0'，缓冲区按 len 分配后先弹出它
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, widePath, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1)
    {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(len), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, widePath, -1, &utf8[0], len, nullptr, nullptr);
    utf8.pop_back();  // 去掉 '\0' 结束符
    while (!utf8.empty() && (utf8.back() == '\\' || utf8.back() == '/'))
    {
        utf8.pop_back();  // 去掉 GetTempPath 的尾部 '\'
    }
    return utf8 + "\\RocketChatClientTestLogs";
}

/// \brief （重新）初始化 core 单例日志到测试目录。
void InitTestLogger(const std::string& logDir)
{
    if (logDir.empty())
    {
        return;
    }
    if (!CLogger::Instance().Initialize(logDir))
    {
        std::printf("（警告：测试日志初始化失败，core 日志将不落盘）\n");
    }
}

}  // namespace

int main()
{
    std::printf("==== RocketChatClient core 单元测试 ====\n");

    const std::string logDir = TempLogDir();
    InitTestLogger(logDir);

    std::printf("[test_json]\n");
    const int jsonFailures = RunJsonTests();

    std::printf("[test_logger]\n");
    const int loggerFailures = RunLoggerTests();

    // test_logger 会把 CLogger 单例切换到其自有目录并在结束时清理/关闭，
    // 此处重新初始化，保证后续套件的 core 日志仍落盘
    InitTestLogger(logDir);

    std::printf("[test_config]\n");
    const int configFailures = RunConfigTests();
    std::printf("[test_history]\n");
    const int historyFailures = RunHistoryTests();

    std::printf("[test_draftstore]\n");
    const int draftFailures = RunDraftStoreTests();

    std::printf("[test_credstore]\n");
    const int credstoreFailures = RunCredentialStoreTests();

    // 与客户端一样，在各网络用例反复创建和销毁工作线程期间保持 WinRT 运行。
    if (FAILED(::RoInitialize(RO_INIT_MULTITHREADED)))
    {
        std::fprintf(stderr, "网络测试无法初始化 WinRT\n");
        return 1;
    }
    std::printf("[test_httpclient]\n");
    const int httpFailures = RunHttpClientTests();
    std::printf("[test_ddp]\n");
    const int ddpFailures = RunDdpTests();
    std::printf("DDP failures: %d\n", ddpFailures);

    std::printf("[test_api]\n");
    const int apiFailures = RunApiTests();
    std::printf("[test_image]\n");
    const int imageFailures = RunImageTests();
    ::RoUninitialize();

    std::printf("[test_layout]\n");
    const int layoutFailures = RunLayoutTests();

    std::printf("[test_messagepager]\n");
    const int pagerFailures = RunMessagePagerTests();

    std::printf("[test_tray]\n");
    const int trayFailures = RunTrayTests();

    std::printf("[test_latex]\n");
    const int latexFailures = RunLatexTests();

    std::printf("[test_emoji]\n");
    const int emojiFailures = RunEmojiTests();

    const int total = testutil::AssertionCount();
    const int failed = testutil::FailureCount();
    std::printf(
        "\n汇总：%d 条断言，%d 条失败（json:%d logger:%d config:%d credstore:%d httpclient:%d api:%d pager:%d tray:%d latex:%d image:%d layout:%d history:%d emoji:%d drafts:%d）\n",
        total, failed, jsonFailures, loggerFailures, configFailures, credstoreFailures, httpFailures, apiFailures,
        pagerFailures, trayFailures, latexFailures, imageFailures, layoutFailures, historyFailures, emojiFailures,
        draftFailures);

    return failed == 0 ? 0 : 1;
}
