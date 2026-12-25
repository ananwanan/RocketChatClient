// CLogger 单元测试。
// 验证点：写入指定目录并按天命名文件、级别过滤、重复初始化切换目录。
// 注意：不触碰真实 %APPDATA% 目录（默认路径由应用运行时验收覆盖）。

#include "test_assert.h"
#include "core/util/CLogger.h"

#include <windows.h>

#include <fstream>
#include <sstream>
#include <string>

namespace
{

/// \brief UTF-16 转 UTF-8（与 CLogger 内部实现一致，测试侧独立提供）
std::string WideToUtf8(const std::wstring& text)
{
    if (text.empty())
    {
        return std::string();
    }
    const int len =
        ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0)
    {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(len), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &utf8[0], len, nullptr, nullptr);
    return utf8;
}

/// \brief 测试专用临时根目录：%TEMP%\RocketChatClientTests
std::wstring GetTestBaseDir()
{
    wchar_t tempPath[MAX_PATH] = {0};
    ::GetTempPathW(MAX_PATH, tempPath);
    return std::wstring(tempPath) + L"RocketChatClientTests";
}

/// \brief 递归删除目录（不存在时静默忽略）
void RemoveTree(const std::wstring& path)
{
    WIN32_FIND_DATAW fd;
    const HANDLE h = ::FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..")
            {
                continue;
            }
            const std::wstring full = path + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                RemoveTree(full);
            }
            else
            {
                ::DeleteFileW(full.c_str());
            }
        } while (::FindNextFileW(h, &fd));
        ::FindClose(h);
    }
    ::RemoveDirectoryW(path.c_str());
}

/// \brief 当日日志文件路径（与 CLogger 命名规则一致：RocketChatClient_yyyyMMdd.log）
std::wstring TodayLogFile(const std::wstring& dir)
{
    SYSTEMTIME st;
    ::GetLocalTime(&st);
    wchar_t name[64] = {0};
    ::swprintf_s(name, L"RocketChatClient_%04d%02d%02d.log", st.wYear, st.wMonth, st.wDay);
    return dir + L"\\" + name;
}

/// \brief 以 UTF-8 读回文件内容
std::string ReadFileUtf8(const std::wstring& path)
{
    std::ifstream file(path.c_str());  // MSVC 支持宽字符路径
    std::ostringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

/// \brief 基本写入：文件创建、命名规则、内容完整
void TestWriteAndReadBack()
{
    const std::wstring dir = GetTestBaseDir() + L"\\write";
    RemoveTree(dir);

    CLogger& logger = CLogger::Instance();
    TEST_ASSERT(logger.Initialize(WideToUtf8(dir)));

    const auto defaultLevel = logger.GetLevel();
#ifdef _DEBUG
    TEST_ASSERT(defaultLevel == LogLevel::Debug);
#else
    TEST_ASSERT(defaultLevel == LogLevel::Error);
    logger.Warn("DEFAULT_WARN");
    logger.Error("DEFAULT_ERROR");
    const auto output = ReadFileUtf8(TodayLogFile(dir));
    TEST_ASSERT(output.find("DEFAULT_WARN") == std::string::npos);
    TEST_ASSERT(output.find("DEFAULT_ERROR") != std::string::npos);
#endif
    logger.SetLevel(LogLevel::Debug);
    logger.Info("logger 测试 info 行");
    logger.Warn("logger 测试 warn 行");

    const std::string content = ReadFileUtf8(TodayLogFile(dir));
    TEST_ASSERT(content.find("[INFO") != std::string::npos);
    TEST_ASSERT(content.find("[WARN") != std::string::npos);
    TEST_ASSERT(content.find("logger 测试 info 行") != std::string::npos);
    TEST_ASSERT(content.find("logger 测试 warn 行") != std::string::npos);

    logger.SetLevel(defaultLevel);
    logger.Shutdown();
}

/// \brief 级别过滤：低于 SetLevel 的条目不写入文件
void TestLevelFiltering()
{
    const std::wstring dir = GetTestBaseDir() + L"\\levels";
    RemoveTree(dir);

    CLogger& logger = CLogger::Instance();
    TEST_ASSERT(logger.Initialize(WideToUtf8(dir)));

    const auto previousLevel = logger.GetLevel();
    logger.SetLevel(LogLevel::Warn);
    logger.Trace("TRACE_SHOULD_NOT_APPEAR");
    logger.Debug("DEBUG_SHOULD_NOT_APPEAR");
    logger.Info("INFO_SHOULD_NOT_APPEAR");
    logger.Warn("WARN_SHOULD_APPEAR");
    logger.Error("ERROR_SHOULD_APPEAR");

    const std::string content = ReadFileUtf8(TodayLogFile(dir));
    TEST_ASSERT(content.find("SHOULD_NOT_APPEAR") == std::string::npos);
    TEST_ASSERT(content.find("WARN_SHOULD_APPEAR") != std::string::npos);
    TEST_ASSERT(content.find("ERROR_SHOULD_APPEAR") != std::string::npos);

    logger.SetLevel(previousLevel);
    logger.Shutdown();
}

/// \brief 重复初始化：切换到新目录后旧目录内容不再增长
void TestReInitializeSwitchesDirectory()
{
    const std::wstring dir1 = GetTestBaseDir() + L"\\reinit1";
    const std::wstring dir2 = GetTestBaseDir() + L"\\reinit2";
    RemoveTree(dir1);
    RemoveTree(dir2);

    CLogger& logger = CLogger::Instance();
    TEST_ASSERT(logger.Initialize(WideToUtf8(dir1)));
    logger.Error("first-dir-log-line");
    TEST_ASSERT(logger.Initialize(WideToUtf8(dir2)));
    logger.Error("second-dir-log-line");

    const std::string first = ReadFileUtf8(TodayLogFile(dir1));
    const std::string second = ReadFileUtf8(TodayLogFile(dir2));
    TEST_ASSERT(first.find("first-dir-log-line") != std::string::npos);
    TEST_ASSERT(second.find("second-dir-log-line") != std::string::npos);
    TEST_ASSERT(first.find("second-dir-log-line") == std::string::npos);

    logger.Shutdown();
    RemoveTree(GetTestBaseDir());  // 清理全部测试目录
}

}  // namespace

int RunLoggerTests()
{
    const int before = testutil::FailureCount();

    TestWriteAndReadBack();
    TestLevelFiltering();
    TestReInitializeSwitchesDirectory();

    return testutil::FailureCount() - before;
}
