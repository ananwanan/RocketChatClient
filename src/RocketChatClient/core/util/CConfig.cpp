#include "CConfig.h"

#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <type_traits>

using nlohmann::json;

namespace
{

/// \brief UTF-8 转 UTF-16
std::wstring Utf8ToWide(const std::string& text)
{
    if (text.empty())
    {
        return std::wstring();
    }
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (len <= 0)
    {
        return std::wstring();
    }
    std::wstring wide(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &wide[0], len);
    return wide;
}

/// \brief UTF-16 转 UTF-8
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

/// \brief 默认配置目录：%APPDATA%\RocketChatClient；APPDATA 不可用时退回临时目录
///        （与 CLogger 的默认目录策略一致，logs/ 在其下）
std::wstring GetDefaultConfigDir()
{
    wchar_t appData[MAX_PATH] = {0};
    if (::GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH) > 0)
    {
        return std::wstring(appData) + L"\\RocketChatClient";
    }
    wchar_t tempPath[MAX_PATH] = {0};
    if (::GetTempPathW(MAX_PATH, tempPath) > 0)
    {
        return std::wstring(tempPath) + L"RocketChatClient";
    }
    return std::wstring();
}

/// \brief 递归创建目录（已存在视为成功）
bool EnsureDirectory(const std::wstring& path)
{
    if (path.empty())
    {
        return false;
    }
    if (::CreateDirectoryW(path.c_str(), nullptr))
    {
        return true;
    }
    const DWORD err = ::GetLastError();
    if (err == ERROR_ALREADY_EXISTS)
    {
        return true;
    }
    if (err != ERROR_PATH_NOT_FOUND && err != ERROR_BAD_PATHNAME)
    {
        return false;
    }
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos || pos == 0)
    {
        return false;
    }
    if (!EnsureDirectory(path.substr(0, pos)))
    {
        return false;
    }
    return ::CreateDirectoryW(path.c_str(), nullptr) || ::GetLastError() == ERROR_ALREADY_EXISTS;
}

/// \brief 去除首尾空白（ASCII 空白字符）
std::string TrimCopy(const std::string& text)
{
    static const char* kWhitespace = " \t\r\n\v\f";
    const size_t begin = text.find_first_not_of(kWhitespace);
    if (begin == std::string::npos)
    {
        return std::string();
    }
    const size_t end = text.find_last_not_of(kWhitespace);
    return text.substr(begin, end - begin + 1);
}

std::string NormalizeFont(std::string name)
{
    name = TrimCopy(name);
    if (name.empty() || name.front() == '@' || name.size() > 4 * LF_FACESIZE ||
        name.find_first_of("\r\n\0", 0, 3) != std::string::npos)
        return {};
    const int size =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0);
    return size > 0 && size < LF_FACESIZE ? name : std::string{};
}

// 房间 ID 不做改写，单行备注与编辑框使用同一长度限制。
void NormalizeRoomNotes(std::map<std::string, std::string>& notes)
{
    auto length = [](const std::string& text) {
        if (text.empty() || text.find_first_of("\r\n\0", 0, 3) != std::string::npos)
            return 0;
        return ::MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    };
    for (auto it = notes.begin(); it != notes.end();)
    {
        const auto& id = it->first;
        auto& note = it->second;
        note = TrimCopy(note);
        const int size = length(note);
        if (size <= 0 || size > CConfig::MAX_ROOM_NOTE_LENGTH || !length(id) || TrimCopy(id) != id)
            it = notes.erase(it);
        else
            ++it;
    }
}

/// \brief 轮询间隔夹取到合法区间
int ClampInterval(int seconds)
{
    if (seconds < CConfig::MIN_POLL_INTERVAL_SEC)
    {
        return CConfig::MIN_POLL_INTERVAL_SEC;
    }
    if (seconds > CConfig::MAX_POLL_INTERVAL_SEC)
    {
        return CConfig::MAX_POLL_INTERVAL_SEC;
    }
    return seconds;
}

/// \brief 宽容读取 JSON 字段：键缺失或类型不符时返回 fallback（不抛异常）。
///        这是"损坏文件回退默认值"验收标准在字段级的实现。
template <typename T>
T FieldValue(const json& j, const char* key, T fallback)
{
    if (!j.is_object() || !j.contains(key))
    {
        return fallback;
    }
    const json& value = j.at(key);
    if constexpr (std::is_same_v<T, std::string>)
    {
        if (!value.is_string())
        {
            return fallback;
        }
        return value.get<std::string>();
    }
    else if constexpr (std::is_same_v<T, bool>)
    {
        if (!value.is_boolean())
        {
            return fallback;
        }
        return value.get<bool>();
    }
    else if constexpr (std::is_same_v<T, int>)
    {
        if (!value.is_number_integer())
        {
            return fallback;
        }
        return value.get<int>();
    }
    else
    {
        return fallback;
    }
}

}  // namespace

CConfig::CConfig() = default;

CConfig::~CConfig() = default;

CConfig& CConfig::Instance()
{
    static CConfig config;
    return config;
}

ConfigLoadResult CConfig::Initialize(const std::string& configDir, std::string* errorMessage)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    std::wstring dir = configDir.empty() ? GetDefaultConfigDir() : Utf8ToWide(configDir);
    if (dir.empty())
    {
        if (errorMessage)
        {
            *errorMessage = "无法确定配置目录（APPDATA 与临时目录均不可用）";
        }
        return ConfigLoadResult::Corrupted;
    }
    if (!EnsureDirectory(dir))
    {
        if (errorMessage)
        {
            *errorMessage = "无法创建配置目录: " + WideToUtf8(dir);
        }
        return ConfigLoadResult::Corrupted;
    }

    m_configDir = std::move(dir);
    m_filePath = m_configDir + L"\\config.json";
    return LoadLocked(errorMessage);
}

ConfigLoadResult CConfig::Load(std::string* errorMessage)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return LoadLocked(errorMessage);
}

ConfigLoadResult CConfig::LoadLocked(std::string* errorMessage)
{
    // 调用方必须已持有 m_mutex。
    // 先重置为默认值：任何失败路径（文件缺失/损坏/类型错误）都保证"回退默认值"。
    m_settings = Settings{};

    if (m_filePath.empty())
    {
        if (errorMessage)
        {
            *errorMessage = "CConfig 尚未初始化（请先调用 Initialize）";
        }
        return ConfigLoadResult::NotInitialized;
    }

    if (::GetFileAttributesW(m_filePath.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        if (errorMessage)
        {
            *errorMessage = "配置文件不存在，使用默认值";
        }
        return ConfigLoadResult::Missing;
    }

    std::ifstream in(m_filePath.c_str(), std::ios::in | std::ios::binary);
    if (!in)
    {
        if (errorMessage)
        {
            *errorMessage = "无法打开配置文件（错误 " + std::to_string(::GetLastError()) + "）";
        }
        return ConfigLoadResult::Corrupted;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string content = ss.str();

    // 容忍 UTF-8 BOM（记事本等编辑器手工保存 config.json 时常见）
    if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF)
    {
        content.erase(0, 3);
    }

    json j;
    try
    {
        j = json::parse(content);
    }
    catch (const json::exception& e)
    {
        if (errorMessage)
        {
            *errorMessage = std::string("配置 JSON 解析失败: ") + e.what();
        }
        return ConfigLoadResult::Corrupted;
    }
    if (!j.is_object())
    {
        if (errorMessage)
        {
            *errorMessage = "配置文件顶层不是 JSON 对象";
        }
        return ConfigLoadResult::Corrupted;
    }

    // 逐字段宽容解析：缺失/类型错误 → 该字段默认值；未知字段自然忽略
    m_settings.serverUrl = TrimCopy(FieldValue<std::string>(j, "serverUrl", std::string()));
    m_settings.username = TrimCopy(FieldValue<std::string>(j, "username", std::string()));
    m_settings.rememberMe = FieldValue<bool>(j, "rememberMe", false);
    if (j.contains("profiles") && j["profiles"].is_array())
    {
        for (const auto& item : j["profiles"])
        {
            if (!item.is_object())
                continue;
            auto url = TrimCopy(FieldValue<std::string>(item, "serverUrl", {}));
            if (url.empty())
                continue;
            m_settings.profiles[url] =
                Profile{FieldValue<std::string>(item, "username", {}), FieldValue<bool>(item, "rememberMe", false)};
        }
    }
    if (j.contains("chat") && j["chat"].is_object())
    {
        for (const auto& [key, entry] : j["chat"].items())
        {
            if (key.empty() || !entry.is_object())
                continue;
            auto& prefs = m_settings.chat[key];
            auto ids = [&](const char* field, std::set<std::string>& output) {
                if (!entry.contains(field) || !entry[field].is_array())
                    return;
                for (const auto& id : entry[field])
                    if (id.is_string() && id != "")
                        output.insert(id.get<std::string>());
            };
            ids("pinnedRooms", prefs.pinnedRooms);
            ids("mutedRooms", prefs.mutedRooms);
            ids("mutedUsers", prefs.mutedUsers);
            if (const auto notes = entry.find("roomNotes"); notes != entry.end() && notes->is_object())
            {
                for (const auto& [id, note] : notes->items())
                    if (note.is_string())
                        prefs.roomNotes.emplace(id, note.get<std::string>());
                NormalizeRoomNotes(prefs.roomNotes);
            }
            auto bounded = [&](const char* field, int fallback, int maximum) {
                const auto it = entry.find(field);
                return it != entry.end() && it->is_number_integer() && *it >= 0 && *it <= maximum
                           ? it->get<int>()
                           : fallback;
            };
            prefs.autoTheme = FieldValue<bool>(entry, "autoTheme", false);
            prefs.nightStart = bounded("nightStart", 1200, 1439);
            prefs.dayStart = bounded("dayStart", 420, 1439);
            prefs.recentDirect = FieldValue<bool>(entry, "recentDirect", false);
            prefs.recentGrouped = FieldValue<bool>(entry, "recentGrouped", false);
            prefs.messageFolding = FieldValue<bool>(entry, "messageFolding", false);
            prefs.attachmentDirectory = FieldValue<std::string>(entry, "attachmentDirectory", {});
            prefs.attachmentProtection = static_cast<AttachmentProtection>(bounded("attachmentProtection", 0, 2));
            prefs.attachmentDays = bounded("attachmentDays", 30, 3650);
            prefs.thumbnails = FieldValue<bool>(entry, "thumbnails", true);
            prefs.background = FieldValue<std::string>(entry, "background", {});
            prefs.notifications = FieldValue<bool>(entry, "notifications", true);
            prefs.soundEnabled = FieldValue<bool>(entry, "soundEnabled", true);
            prefs.flashEnabled = FieldValue<bool>(entry, "flashEnabled", true);
            prefs.previews = FieldValue<bool>(entry, "previews", true);
            prefs.directOnly = FieldValue<bool>(entry, "directOnly", false);
            prefs.dark = FieldValue<bool>(entry, "dark", true);
            prefs.collapsed = FieldValue<std::string>(entry, "collapsed", {});
        }
    }
    m_settings.messagePollIntervalSec =
        ClampInterval(FieldValue<int>(j, "messagePollIntervalSec", m_settings.messagePollIntervalSec));
    m_settings.unreadPollIntervalSec =
        ClampInterval(FieldValue<int>(j, "unreadPollIntervalSec", m_settings.unreadPollIntervalSec));
    m_settings.fontFamily = NormalizeFont(FieldValue<std::string>(j, "fontFamily", std::string{}));
    m_settings.language = FieldValue<std::string>(j, "language", std::string("zh-CN"));
    if (m_settings.language.empty())
    {
        m_settings.language = "zh-CN";
    }

    // 服务器历史：仅保留字符串元素，去重、截断到上限
    if (j.contains("serverHistory") && j.at("serverHistory").is_array())
    {
        for (const json& item : j.at("serverHistory"))
        {
            if (!item.is_string())
            {
                continue;
            }
            const std::string url = TrimCopy(item.get<std::string>());
            if (url.empty() || std::find(m_settings.serverHistory.begin(), m_settings.serverHistory.end(), url) !=
                                   m_settings.serverHistory.end())
            {
                continue;
            }
            m_settings.serverHistory.push_back(url);
            if (static_cast<int>(m_settings.serverHistory.size()) >= MAX_SERVER_HISTORY)
            {
                break;
            }
        }
    }

    return ConfigLoadResult::Loaded;
}

bool CConfig::Save(std::string* errorMessage)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_filePath.empty())
    {
        if (errorMessage)
        {
            *errorMessage = "CConfig 尚未初始化（请先调用 Initialize）";
        }
        return false;
    }
    if (!EnsureDirectory(m_configDir))
    {
        if (errorMessage)
        {
            *errorMessage = "无法创建配置目录: " + WideToUtf8(m_configDir);
        }
        return false;
    }

    json j;
    j["version"] = CONFIG_VERSION;
    j["serverUrl"] = m_settings.serverUrl;
    j["serverHistory"] = m_settings.serverHistory;
    j["profiles"] = json::array();
    for (auto& pair : m_settings.profiles)
        j["profiles"].push_back(
            {{"serverUrl", pair.first}, {"username", pair.second.username}, {"rememberMe", pair.second.rememberMe}});
    j["username"] = m_settings.username;
    j["rememberMe"] = m_settings.rememberMe;
    j["messagePollIntervalSec"] = m_settings.messagePollIntervalSec;
    j["unreadPollIntervalSec"] = m_settings.unreadPollIntervalSec;
    j["fontFamily"] = m_settings.fontFamily;
    j["language"] = m_settings.language;
    for (const auto& [key, prefs] : m_settings.chat)
        j["chat"][key] = {
            {"pinnedRooms", prefs.pinnedRooms},
            {"mutedRooms", prefs.mutedRooms},
            {"mutedUsers", prefs.mutedUsers},
            {"roomNotes", prefs.roomNotes},
            {"collapsed", prefs.collapsed},
            {"background", prefs.background},
            {"notifications", prefs.notifications},
            {"previews", prefs.previews},
            {"soundEnabled", prefs.soundEnabled},
            {"flashEnabled", prefs.flashEnabled},
            {"directOnly", prefs.directOnly},
            {"dark", prefs.dark},
            {"autoTheme", prefs.autoTheme},
            {"nightStart", prefs.nightStart},
            {"dayStart", prefs.dayStart},
            {"recentDirect", prefs.recentDirect},
            {"recentGrouped", prefs.recentGrouped},
            {"messageFolding", prefs.messageFolding},
            {"attachmentDirectory", prefs.attachmentDirectory},
            {"attachmentDays", prefs.attachmentDays},
            {"attachmentProtection", static_cast<int>(prefs.attachmentProtection)},
            {"thumbnails", prefs.thumbnails}};
    const std::string text = j.dump(4) + "\n";

    // 原子写：先写 .tmp 再整体替换（MoveFileExW），避免崩溃/断电产生半截配置
    const std::wstring tmpPath = m_filePath + L".tmp";
    {
        std::ofstream out(tmpPath.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
        if (!out)
        {
            if (errorMessage)
            {
                *errorMessage = "无法创建配置临时文件（错误 " + std::to_string(::GetLastError()) + "）";
            }
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out)
        {
            if (errorMessage)
            {
                *errorMessage = "写入配置临时文件失败（错误 " + std::to_string(::GetLastError()) + "）";
            }
            return false;
        }
        out.close();
    }

    if (::MoveFileExW(tmpPath.c_str(), m_filePath.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        return true;
    }
    const DWORD err = ::GetLastError();
    ::DeleteFileW(tmpPath.c_str());
    if (errorMessage)
    {
        *errorMessage = "替换配置文件失败（错误 " + std::to_string(err) + "）";
    }
    return false;
}

CConfig::Settings CConfig::GetSettings() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_settings;
}

void CConfig::SetSettings(const Settings& settings)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    m_settings = settings;
    for (auto& entry : m_settings.chat)
        NormalizeRoomNotes(entry.second.roomNotes);
    m_settings.serverUrl = TrimCopy(m_settings.serverUrl);
    m_settings.username = TrimCopy(m_settings.username);
    m_settings.fontFamily = NormalizeFont(m_settings.fontFamily);
    m_settings.language = TrimCopy(m_settings.language);
    if (m_settings.language.empty())
    {
        m_settings.language = "zh-CN";
    }
    m_settings.messagePollIntervalSec = ClampInterval(m_settings.messagePollIntervalSec);
    m_settings.unreadPollIntervalSec = ClampInterval(m_settings.unreadPollIntervalSec);
    if (static_cast<int>(m_settings.serverHistory.size()) > MAX_SERVER_HISTORY)
    {
        m_settings.serverHistory.resize(MAX_SERVER_HISTORY);
    }
}

void CConfig::AddServerToHistory(const std::string& serverUrl)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    const std::string url = TrimCopy(serverUrl);
    if (url.empty())
    {
        return;
    }
    std::vector<std::string>& history = m_settings.serverHistory;
    history.erase(std::remove(history.begin(), history.end(), url), history.end());
    history.insert(history.begin(), url);
    if (static_cast<int>(history.size()) > MAX_SERVER_HISTORY)
    {
        history.resize(MAX_SERVER_HISTORY);
    }
}

std::wstring CConfig::GetConfigFilePath() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_filePath;
}
