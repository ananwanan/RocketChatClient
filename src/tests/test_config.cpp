// CConfig 单元测试。
// 验证点：文件缺失时用默认值、保存/加载往返持久化（A3 验收）、
// 损坏/截断/空文件回退默认值（A3 验收）、单字段类型错误按字段回退、
// 未知字段与前向版本容忍、UTF-8 BOM 容忍、服务器历史去重/截断/去空白、
// 轮询间隔夹取、重复保存覆盖（原子替换路径）。
// 注意：不触碰真实 %APPDATA% 目录（默认路径由应用运行时验收覆盖）。

#include "test_assert.h"
#include "core/model/Channel.h"
#include "core/util/CConfig.h"

#include <nlohmann/json.hpp>

#include <windows.h>

#include <fstream>
#include <sstream>
#include <string>

namespace
{

/// \brief UTF-16 转 UTF-8（测试侧独立提供，与 core 实现一致）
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

/// \brief 以 UTF-8 读回文件内容
std::string ReadFileUtf8(const std::wstring& path)
{
    std::ifstream file(path.c_str());  // MSVC 支持宽字符路径
    std::ostringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

/// \brief 以 UTF-8 写入文件（二进制，避免换行转译干扰内容比对）
void WriteFileUtf8(const std::wstring& path, const std::string& content)
{
    std::ofstream out(path.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// \brief 断言配置为出厂默认值
void AssertAllDefaults(const CConfig::Settings& s)
{
    TEST_ASSERT(s.serverUrl.empty());
    TEST_ASSERT(s.username.empty());
    TEST_ASSERT(!s.rememberMe);
    TEST_ASSERT_EQ(s.messagePollIntervalSec, 5);
    TEST_ASSERT_EQ(s.unreadPollIntervalSec, 30);
    TEST_ASSERT(s.language == "zh-CN");
    TEST_ASSERT(s.fontFamily.empty());
    TEST_ASSERT(s.serverHistory.empty());
}

/// \brief 文件不存在：Initialize 成功建目录，配置全部为默认值
void TestMissingFileUsesDefaults()
{
    const std::wstring dir = GetTestBaseDir() + L"\\missing";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    std::string error;
    const ConfigLoadResult result = config.Initialize(WideToUtf8(dir), &error);

    TEST_ASSERT(result == ConfigLoadResult::Missing);
    AssertAllDefaults(config.GetSettings());
    const std::wstring filePath = config.GetConfigFilePath();
    TEST_ASSERT(filePath.find(L"config.json") != std::wstring::npos);

    RemoveTree(dir);
}

/// \brief 保存/加载往返：写入磁盘的 JSON 合法且含预期字段，重新加载后值完整恢复
void TestSaveAndLoadRoundTrip()
{
    const std::wstring dir = GetTestBaseDir() + L"\\roundtrip";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);

    CConfig::Settings settings = config.GetSettings();
    settings.serverUrl = "https://chat.example.com";
    settings.username = "测试用户";
    settings.rememberMe = true;
    settings.messagePollIntervalSec = 10;
    settings.unreadPollIntervalSec = 60;
    settings.language = "en-US";
    settings.fontFamily = "  微软雅黑  ";
    settings.chat["first"].mutedRooms.insert("channel");
    settings.chat["first"].mutedUsers.insert("member");
    settings.chat["first"].collapsed = "pd";
    TEST_ASSERT(!settings.chat["first"].messageFolding);
    settings.chat["first"].messageFolding = true;
    settings.chat["first"].soundEnabled = false;
    settings.chat["second"].flashEnabled = false;
    settings.chat["second"].collapsed = "c";
    settings.chat["second"].dark = false;
    settings.chat["first"].pinnedRooms.insert("pinned-room");
    settings.chat["first"].roomNotes = {{"channel", "  交流群 🚀  "}, {"", "无效"}, {"empty", "\t"}};
    settings.chat["second"].roomNotes["channel"] = "项目讨论";
    const std::string limit = std::string(CConfig::MAX_ROOM_NOTE_LENGTH - 2, 'A') + "🚀";
    settings.chat["second"].roomNotes["limit"] = limit;
    settings.chat["second"].roomNotes["too-long"] = limit + "B";
    settings.serverHistory = {"https://chat.example.com", "https://old.example.com"};
    config.SetSettings(settings);

    std::string error;
    TEST_ASSERT(config.Save(&error));

    // 磁盘文件必须是合法 JSON，且字段值正确（含 UTF-8 中文）
    const std::string text = ReadFileUtf8(config.GetConfigFilePath());
    nlohmann::json j;
    bool parsed = false;
    try
    {
        j = nlohmann::json::parse(text);
        parsed = true;
    }
    catch (const nlohmann::json::exception&)
    {
        parsed = false;
    }
    TEST_ASSERT(parsed);
    if (parsed)
    {
        TEST_ASSERT(j["serverUrl"] == "https://chat.example.com");
        TEST_ASSERT(j["username"] == "测试用户");
        TEST_ASSERT(j["rememberMe"] == true);
        TEST_ASSERT(j["chat"]["first"]["soundEnabled"] == false);
        TEST_ASSERT(j["chat"]["second"]["flashEnabled"] == false);
        TEST_ASSERT(j["chat"]["first"]["roomNotes"].size() == 1);
        TEST_ASSERT(j["chat"]["first"]["roomNotes"]["channel"] == "交流群 🚀");
        TEST_ASSERT(!j["chat"]["second"]["roomNotes"].contains("too-long"));
        TEST_ASSERT_EQ(static_cast<int>(j["version"]), CConfig::CONFIG_VERSION);
        TEST_ASSERT_EQ(static_cast<int>(j["serverHistory"].size()), 2);
    }

    // 重新初始化（模拟应用重启）→ 所有值完整恢复（配置可持久化，A3 验收）
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Loaded);
    const CConfig::Settings back = config.GetSettings();
    TEST_ASSERT(back.serverUrl == "https://chat.example.com");
    TEST_ASSERT(back.username == "测试用户");
    TEST_ASSERT(back.rememberMe);
    TEST_ASSERT_EQ(back.messagePollIntervalSec, 10);
    TEST_ASSERT_EQ(back.unreadPollIntervalSec, 60);
    TEST_ASSERT(back.language == "en-US");
    TEST_ASSERT(back.fontFamily == "微软雅黑");
    TEST_ASSERT(back.chat.size() == 2);
    if (back.chat.count("first") && back.chat.count("second"))
    {
        TEST_ASSERT(back.chat.at("first").pinnedRooms.count("pinned-room"));
        TEST_ASSERT(back.chat.at("second").pinnedRooms.empty());
        TEST_ASSERT(back.chat.at("first").roomNotes.at("channel") == "交流群 🚀");
        TEST_ASSERT(back.chat.at("second").roomNotes.at("channel") == "项目讨论");
        TEST_ASSERT(back.chat.at("second").roomNotes.at("limit") == limit);
        TEST_ASSERT(back.chat.at("first").dark && !back.chat.at("second").dark);
        TEST_ASSERT(!back.chat.at("first").soundEnabled && back.chat.at("first").flashEnabled);
        TEST_ASSERT(back.chat.at("second").soundEnabled && !back.chat.at("second").flashEnabled);
        TEST_ASSERT(back.chat.at("first").mutedRooms.count("channel"));
        TEST_ASSERT(back.chat.at("first").mutedUsers.count("member"));
        TEST_ASSERT(back.chat.at("first").collapsed == "pd");
        TEST_ASSERT(back.chat.at("first").messageFolding && !back.chat.at("second").messageFolding);
        TEST_ASSERT(back.chat.at("second").mutedUsers.empty());
        TEST_ASSERT(back.chat.at("second").collapsed == "c");
    }
    TEST_ASSERT_EQ(static_cast<int>(back.serverHistory.size()), 2);
    TEST_ASSERT(back.serverHistory[0] == "https://chat.example.com");
    TEST_ASSERT(back.serverHistory[1] == "https://old.example.com");

    RemoveTree(dir);
}

/// 备注只影响当前账号的公开频道和私有分组，清空后回退到最新服务器名称。
void TestConversationName()
{
    auto room = Channel::FromJson({{"_id", "main"}, {"t", "c"}, {"name", "general"}, {"fname", "General"}});
    CConfig::ChatPreferences prefs;
    TEST_ASSERT(room.ConversationName(prefs.roomNotes) == "General");
    prefs.roomNotes["main"] = "通用";
    TEST_ASSERT(room.ConversationName(prefs.roomNotes) == "通用");
    TEST_ASSERT(room.DisplayName() == "General" && room.name == "general");
    TEST_ASSERT(room.ConversationName({{"other", "其他"}}) == "General");

    room.type = Channel::TYPE_PRIVATE;
    room.title = "新群名";
    TEST_ASSERT(room.ConversationName(prefs.roomNotes) == "通用");
    prefs.roomNotes.erase("main");
    TEST_ASSERT(room.ConversationName(prefs.roomNotes) == "新群名");
    room.title.clear();
    TEST_ASSERT(room.ConversationName({{"main", ""}}) == "general");

    room.type = Channel::TYPE_DIRECT;
    room.title = "联系人";
    prefs.roomNotes["main"] = "忽略";
    TEST_ASSERT(room.ConversationName(prefs.roomNotes) == "联系人");
}

/// \brief 损坏文件（非 JSON 内容）：回退默认值，不崩溃（A3 验收）
void TestCorruptedFileFallsBackToDefaults()
{
    const std::wstring dir = GetTestBaseDir() + L"\\corrupt";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);
    WriteFileUtf8(config.GetConfigFilePath(), "{ this is definitely not valid JSON !!!");

    std::string error;
    const ConfigLoadResult result = config.Initialize(WideToUtf8(dir), &error);
    TEST_ASSERT(result == ConfigLoadResult::Corrupted);
    TEST_ASSERT(!error.empty());
    AssertAllDefaults(config.GetSettings());

    RemoveTree(dir);
}

/// \brief 截断文件（写到一半）：回退默认值
void TestTruncatedFileFallsBackToDefaults()
{
    const std::wstring dir = GetTestBaseDir() + L"\\truncated";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);
    WriteFileUtf8(config.GetConfigFilePath(), R"({"serverUrl": "https://x.example", "username":)");

    std::string error;
    TEST_ASSERT(config.Initialize(WideToUtf8(dir), &error) == ConfigLoadResult::Corrupted);
    AssertAllDefaults(config.GetSettings());

    RemoveTree(dir);
}

/// \brief 空文件：回退默认值
void TestEmptyFileFallsBackToDefaults()
{
    const std::wstring dir = GetTestBaseDir() + L"\\empty";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);
    WriteFileUtf8(config.GetConfigFilePath(), "");

    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Corrupted);
    AssertAllDefaults(config.GetSettings());

    RemoveTree(dir);
}

/// \brief 顶层不是 JSON 对象（数组/字符串）：回退默认值
void TestNonObjectTopLevelFallsBackToDefaults()
{
    const std::wstring dir = GetTestBaseDir() + L"\\notobject";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);
    WriteFileUtf8(config.GetConfigFilePath(), R"(["serverUrl", "username"])");

    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Corrupted);
    AssertAllDefaults(config.GetSettings());

    RemoveTree(dir);
}

/// \brief 单字段类型错误：仅该字段回退默认值，文件整体仍视为 Loaded
void TestWrongFieldTypesUseFieldDefaults()
{
    const std::wstring dir = GetTestBaseDir() + L"\\wrongtypes";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);
    WriteFileUtf8(config.GetConfigFilePath(), R"({
        "serverUrl": 12345,
        "username": true,
        "rememberMe": "yes",
        "messagePollIntervalSec": "abc",
        "unreadPollIntervalSec": 3.5,
        "language": 9.9,
        "serverHistory": "not-an-array",
        "chat": {
            "first": {"attachmentProtection":1, "roomNotes":{"room":"资料", "":"无效", "empty":" ", "bad":3, "null":null, "nul":"a\u0000b"}},
            "second": {"messageFolding":"true", "attachmentProtection":123, "roomNotes":["无效"], "dark":false, "soundEnabled":"false", "flashEnabled":0},
            "legacy": {"mutedRooms":["room"]}
        }
    })");

    std::string error;
    TEST_ASSERT(config.Initialize(WideToUtf8(dir), &error) == ConfigLoadResult::Loaded);
    AssertAllDefaults(config.GetSettings());
    const auto chat = config.GetSettings().chat;
    TEST_ASSERT(chat.at("first").attachmentProtection == CConfig::AttachmentProtection::Content);
    TEST_ASSERT(chat.at("second").attachmentProtection == CConfig::AttachmentProtection::Plain);
    TEST_ASSERT(!chat.at("second").messageFolding && !chat.at("legacy").messageFolding);
    TEST_ASSERT(chat.at("legacy").attachmentProtection == CConfig::AttachmentProtection::Plain);
    TEST_ASSERT(chat.at("first").roomNotes.size() == 1);
    TEST_ASSERT(chat.at("first").roomNotes.at("room") == "资料");
    TEST_ASSERT(chat.at("second").roomNotes.empty() && !chat.at("second").dark);
    TEST_ASSERT(chat.at("second").soundEnabled && chat.at("second").flashEnabled);
    TEST_ASSERT(chat.at("legacy").soundEnabled && chat.at("legacy").flashEnabled);
    TEST_ASSERT(chat.at("legacy").roomNotes.empty() && chat.at("legacy").mutedRooms.count("room"));

    RemoveTree(dir);
}

/// \brief 部分字段缺失 + 未知字段 + 高版本号：缺失用默认值，未知字段忽略（向前兼容）
void TestPartialJsonAndUnknownKeys()
{
    const std::wstring dir = GetTestBaseDir() + L"\\partial";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);
    WriteFileUtf8(config.GetConfigFilePath(), R"({
        "version": 99,
        "serverUrl": "https://only.example.com",
        "someFutureKey": { "nested": [1, 2, 3] }
    })");

    std::string error;
    TEST_ASSERT(config.Initialize(WideToUtf8(dir), &error) == ConfigLoadResult::Loaded);
    const CConfig::Settings s = config.GetSettings();
    TEST_ASSERT(s.serverUrl == "https://only.example.com");
    TEST_ASSERT(s.username.empty());
    TEST_ASSERT_EQ(s.messagePollIntervalSec, 5);
    TEST_ASSERT(s.language == "zh-CN");
    TEST_ASSERT(s.serverHistory.empty());

    RemoveTree(dir);
}

/// \brief UTF-8 BOM 前缀（记事本手工编辑常见）：仍可正常解析
void TestUtf8BomTolerated()
{
    const std::wstring dir = GetTestBaseDir() + L"\\bom";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);
    WriteFileUtf8(
        config.GetConfigFilePath(), std::string("\xEF\xBB\xBF") + R"({"serverUrl": "https://bom.example.com"})");

    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Loaded);
    TEST_ASSERT(config.GetSettings().serverUrl == "https://bom.example.com");

    RemoveTree(dir);
}

/// \brief 服务器历史：去重、最新在前、去空白、超限截断
void TestServerHistoryRules()
{
    const std::wstring dir = GetTestBaseDir() + L"\\history";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);

    config.AddServerToHistory("https://a.example.com");
    config.AddServerToHistory("https://b.example.com");
    config.AddServerToHistory("https://a.example.com");  // 重复 → 移到最前且不重复
    CConfig::Settings s = config.GetSettings();
    TEST_ASSERT_EQ(static_cast<int>(s.serverHistory.size()), 2);
    TEST_ASSERT(s.serverHistory[0] == "https://a.example.com");
    TEST_ASSERT(s.serverHistory[1] == "https://b.example.com");

    config.AddServerToHistory("   ");  // 纯空白 → 忽略
    TEST_ASSERT_EQ(static_cast<int>(config.GetSettings().serverHistory.size()), 2);

    config.AddServerToHistory("  https://c.example.com  ");  // 去空白后入列
    TEST_ASSERT(config.GetSettings().serverHistory[0] == "https://c.example.com");

    for (int i = 0; i < CConfig::MAX_SERVER_HISTORY + 2; ++i)
    {
        config.AddServerToHistory("https://s" + std::to_string(i) + ".example.com");
    }
    s = config.GetSettings();
    TEST_ASSERT_EQ(static_cast<int>(s.serverHistory.size()), CConfig::MAX_SERVER_HISTORY);
    TEST_ASSERT(s.serverHistory[0] == "https://s" + std::to_string(CConfig::MAX_SERVER_HISTORY + 1) + ".example.com");

    RemoveTree(dir);
}

/// \brief SetSettings 规范化：去空白、间隔夹取、空语言回退、历史截断
void TestSetSettingsClampsAndTrims()
{
    const std::wstring dir = GetTestBaseDir() + L"\\clamp";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);

    CConfig::Settings s;
    s.serverUrl = "  https://trim.example.com  ";
    s.messagePollIntervalSec = 0;      // 低于下限 → 夹取
    s.unreadPollIntervalSec = 999999;  // 高于上限 → 夹取
    s.fontFamily = std::string(32, 'x');
    s.language = "   ";                                   // 去空白后为空 → zh-CN
    s.serverHistory.assign(20, "https://x.example.com");  // 超限 → 截断
    config.SetSettings(s);

    const CConfig::Settings back = config.GetSettings();
    TEST_ASSERT(back.serverUrl == "https://trim.example.com");
    TEST_ASSERT_EQ(back.messagePollIntervalSec, CConfig::MIN_POLL_INTERVAL_SEC);
    TEST_ASSERT_EQ(back.unreadPollIntervalSec, CConfig::MAX_POLL_INTERVAL_SEC);
    TEST_ASSERT(back.language == "zh-CN");
    TEST_ASSERT(back.fontFamily.empty());
    TEST_ASSERT_EQ(static_cast<int>(back.serverHistory.size()), CConfig::MAX_SERVER_HISTORY);

    s.messagePollIntervalSec = -5;  // 负值同样夹取
    config.SetSettings(s);
    TEST_ASSERT_EQ(config.GetSettings().messagePollIntervalSec, CConfig::MIN_POLL_INTERVAL_SEC);

    RemoveTree(dir);
}

/// \brief 重复保存：第二次保存覆盖旧内容（验证 .tmp 原子替换路径）
void TestSaveTwiceOverwrites()
{
    const std::wstring dir = GetTestBaseDir() + L"\\overwrite";
    RemoveTree(dir);

    CConfig& config = CConfig::Instance();
    TEST_ASSERT(config.Initialize(WideToUtf8(dir)) == ConfigLoadResult::Missing);

    CConfig::Settings s;
    s.serverUrl = "https://first.example.com";
    config.SetSettings(s);
    TEST_ASSERT(config.Save());

    s.serverUrl = "https://second.example.com";
    auto& chat = s.chat["account"];
    chat.mutedRooms.insert("quiet");
    chat.notifications = chat.previews = false;
    chat.dark = chat.directOnly = true;
    TEST_ASSERT(!chat.autoTheme && !chat.recentDirect && !chat.recentGrouped && chat.attachmentDays == 30);
    chat.autoTheme = chat.recentDirect = true;
    chat.dayStart = 390;
    chat.nightStart = 1230;
    chat.attachmentDirectory = "D:\\附件缓存";
    TEST_ASSERT(chat.attachmentProtection == CConfig::AttachmentProtection::Plain);
    chat.attachmentProtection = CConfig::AttachmentProtection::Full;
    chat.attachmentDays = 7;
    chat.background = "D:/聊天背景.jpg";
    config.SetSettings(s);
    TEST_ASSERT(config.Save());  // 覆盖已存在文件

    TEST_ASSERT(config.Load() == ConfigLoadResult::Loaded);
    TEST_ASSERT(config.GetSettings().serverUrl == "https://second.example.com");
    auto saved = config.GetSettings().chat.at("account");
    TEST_ASSERT(!saved.notifications && !saved.previews && saved.dark && saved.directOnly);
    TEST_ASSERT(saved.autoTheme && saved.recentDirect && !saved.recentGrouped);
    TEST_ASSERT(saved.attachmentProtection == CConfig::AttachmentProtection::Full);
    TEST_ASSERT(saved.attachmentDirectory == chat.attachmentDirectory && saved.attachmentDays == 7);
    TEST_ASSERT(saved.NightAt(389) && !saved.NightAt(390) && !saved.NightAt(1229) && saved.NightAt(1230));
    std::swap(saved.dayStart, saved.nightStart);
    TEST_ASSERT(!saved.NightAt(389) && saved.NightAt(390) && saved.NightAt(1229) && !saved.NightAt(1230));
    TEST_ASSERT(saved.background == chat.background && saved.mutedRooms.count("quiet"));

    RemoveTree(dir);
    RemoveTree(GetTestBaseDir());  // 清理全部测试目录
}

}  // namespace

int RunConfigTests()
{
    const int before = testutil::FailureCount();

    TestMissingFileUsesDefaults();
    TestSaveAndLoadRoundTrip();
    TestConversationName();
    TestCorruptedFileFallsBackToDefaults();
    TestTruncatedFileFallsBackToDefaults();
    TestEmptyFileFallsBackToDefaults();
    TestNonObjectTopLevelFallsBackToDefaults();
    TestWrongFieldTypesUseFieldDefaults();
    TestPartialJsonAndUnknownKeys();
    TestUtf8BomTolerated();
    TestServerHistoryRules();
    TestSetSettingsClampsAndTrims();
    TestSaveTwiceOverwrites();

    return testutil::FailureCount() - before;
}
