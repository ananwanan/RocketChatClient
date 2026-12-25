#ifndef NOMINMAX
#define NOMINMAX
#endif
#define SPDLOG_FMT_EXTERNAL
#define FMT_HEADER_ONLY
#define SPDLOG_WCHAR_FILENAMES
#define SPDLOG_WCHAR_TO_UTF8_SUPPORT
#define SPDLOG_LEVEL_NAMES {"TRACE", "DEBUG", "INFO ", "WARN ", "ERROR", "CRIT ", "OFF  "}

#include "CLogger.h"
#include <fmt/xchar.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/daily_file_sink.h>
#include <spdlog/sinks/msvc_sink.h>
#include <windows.h>
#include <filesystem>
#include <vector>

namespace
{
std::wstring Directory(const std::string& provided)
{
    if (!provided.empty())
    {
        int n = MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, provided.data(), static_cast<int>(provided.size()), nullptr, 0);
        if (!n)
            return {};
        std::wstring result(n, L'\0');
        if (!MultiByteToWideChar(
                CP_UTF8, MB_ERR_INVALID_CHARS, provided.data(), static_cast<int>(provided.size()), result.data(), n))
            return {};
        return result;
    }
    wchar_t root[MAX_PATH]{};
    DWORD size = GetEnvironmentVariableW(L"APPDATA", root, MAX_PATH);
    if (!size || size >= MAX_PATH)
        size = GetTempPathW(MAX_PATH, root);
    if (!size || size >= MAX_PATH)
        return {};
    return (std::filesystem::path(root) / L"RocketChatClient" / L"logs").wstring();
}

struct DailyName
{
    static spdlog::filename_t calc_filename(const spdlog::filename_t& base, const std::tm& when)
    {
        return fmt::format(L"{}_{:04}{:02}{:02}.log", base, when.tm_year + 1900, when.tm_mon + 1, when.tm_mday);
    }
};
}

struct CLogger::Backend
{
    std::unique_ptr<spdlog::logger> output;
};

CLogger& CLogger::Instance()
{
    static CLogger logger;
    return logger;
}

CLogger::CLogger() = default;
CLogger::~CLogger() = default;

bool CLogger::OpenLocked()
{
    m_backend.reset();
    try
    {
        std::vector<spdlog::sink_ptr> sinks;
        sinks.emplace_back(std::make_shared<spdlog::sinks::msvc_sink_mt>(false));
        bool hasFile = false;
        if (!m_logDir.empty())
        {
            try
            {
                using Daily = spdlog::sinks::daily_file_sink<std::mutex, DailyName>;
                auto base = std::filesystem::path(m_logDir) / L"RocketChatClient";
                sinks.emplace_back(std::make_shared<Daily>(base.wstring(), 0, 0));
                hasFile = true;
            }
            catch (...)
            {
                OutputDebugStringW(L"RocketChatClient: log directory unavailable.\n");
            }
        }
        auto backend = std::make_unique<Backend>();
        auto logger = std::make_unique<spdlog::logger>("rocket", sinks.begin(), sinks.end());
        logger->set_pattern("%Y-%m-%d %H:%M:%S.%e [%l] [%6t] %v");
        logger->set_level(spdlog::level::trace);
        // Preserve immediate visibility for diagnostic messages. Batch debug/trace writes.
        logger->flush_on(spdlog::level::info);
        logger->set_error_handler([](const std::string&) {
            OutputDebugStringW(L"RocketChatClient: log write failed.\n");
        });
        backend->output = std::move(logger);
        m_backend = std::move(backend);
        return hasFile;
    }
    catch (...)
    {
        return false;
    }
}

bool CLogger::Initialize(const std::string& logDir)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_logDir = Directory(logDir);
    return OpenLocked();
}

void CLogger::Shutdown()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_backend.reset();
}

void CLogger::SetLevel(LogLevel level)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_level = level;
}

LogLevel CLogger::GetLevel() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_level;
}

void CLogger::Write(LogLevel level, const std::string& message)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (level < m_level || level >= LogLevel::Off)
        return;
    if (!m_backend)
        OpenLocked();
    if (!m_backend)
        return;
    // Both enums start with trace, debug, info, warn, error. Treat braces as data.
    const auto severity = static_cast<spdlog::level::level_enum>(level);
    m_backend->output->log(severity, spdlog::string_view_t(message.data(), message.size()));
}

void CLogger::Trace(const std::string& text)
{
    Write(LogLevel::Trace, text);
}

void CLogger::Debug(const std::string& text)
{
    Write(LogLevel::Debug, text);
}

void CLogger::Info(const std::string& text)
{
    Write(LogLevel::Info, text);
}

void CLogger::Warn(const std::string& text)
{
    Write(LogLevel::Warn, text);
}

void CLogger::Error(const std::string& text)
{
    Write(LogLevel::Error, text);
}
