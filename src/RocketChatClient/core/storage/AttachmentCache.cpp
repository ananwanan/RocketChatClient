#include "AttachmentCache.h"
#include "core/util/CacheKey.h"
#include "core/util/ImageCodec.h"
#include <nlohmann/json.hpp>
#include <wincrypt.h>
#include <dpapi.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <chrono>
#include <vector>
#pragma comment(lib, "crypt32.lib")

namespace
{
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Protection = AttachmentCache::Protection;
using Entry = AttachmentCache::Entry;
constexpr auto INDEX = L".rocket-cache.json";
constexpr unsigned MAX_INDEX = 8 * 1024 * 1024;
constexpr unsigned MAX_STORED = ImageCodec::MAX_FILE_BYTES + 65536;
// 缩略图和下载各有一个队列。只在本地读写时串行，不跨网络请求持锁。
std::mutex cacheMutex;

bool HashName(const std::string& s)
{
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool Regular(const fs::path& path, bool directory = false)
{
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_REPARSE_POINT) &&
           bool(attr & FILE_ATTRIBUTE_DIRECTORY) == directory;
}

bool Expired(const fs::path& file, int days)
{
    if (!days)
        return false;
    std::error_code ec;
    const auto written = fs::last_write_time(file, ec);
    return !ec && written < fs::file_time_type::clock::now() - std::chrono::hours(24LL * days);
}

std::string Load(const fs::path& path, unsigned limit)
{
    if (!Regular(path))
        return {};
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::streamoff>(in.tellg());
    if (size <= 0 || size > limit)
        return {};
    std::string bytes(static_cast<size_t>(size), '\0');
    if (!in.seekg(0).read(bytes.data(), size))
        return {};
    return bytes;
}

// 在支持命名数据流的卷上保留互联网来源标记，不改变原文件字节。
void MarkDownload(const fs::path& path)
{
    const auto stream = path.wstring() + L":Zone.Identifier";
    HANDLE handle = CreateFileW(stream.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    constexpr char zone[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
    DWORD written = 0;
    WriteFile(handle, zone, sizeof(zone) - 1, &written, nullptr);
    CloseHandle(handle);
}

enum class WriteKind
{
    Plain,
    Content,
    Full,
    Index
};

bool Store(const fs::path& path, const std::string& data, WriteKind kind, const fs::file_time_type* modified = nullptr)
{
    auto tmp = path.parent_path() / (L".rocket-" + std::to_wstring(GetCurrentThreadId()) + L".part");
    HANDLE file = CreateFileW(
        tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        kind == WriteKind::Index ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const bool ok =
        WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
    CloseHandle(file);
    if (ok && kind == WriteKind::Plain)
        MarkDownload(tmp);
    std::error_code ec;
    if (ok && modified)
        fs::last_write_time(tmp, *modified, ec);
    const bool replace = kind == WriteKind::Index || (kind == WriteKind::Full && !modified);
    if (ok && !ec && MoveFileExW(tmp.c_str(), path.c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0))
        return true;
    DeleteFileW(tmp.c_str());
    return false;
}

// 延续旧版 DPAPI 附加数据，密文不能在不同账号或上传地址之间互换。
std::string Protect(const std::string& bytes, const std::string& key, bool encode)
{
    if (bytes.empty())
        return {};
    auto blob = [](const std::string& s) {
        return DATA_BLOB{static_cast<DWORD>(s.size()), reinterpret_cast<BYTE*>(const_cast<char*>(s.data()))};
    };
    auto data = blob(bytes), entropy = blob(key);
    DATA_BLOB out{};
    const BOOL ok =
        encode ? CryptProtectData(&data, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)
               : CryptUnprotectData(&data, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out);
    if (!ok)
        return {};
    std::unique_ptr<BYTE, decltype(&LocalFree)> buffer(out.pbData, LocalFree);
    return {reinterpret_cast<char*>(buffer.get()), out.cbData};
}

std::string Utf8(const fs::path& path)
{
    const auto s = path.u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}

// 服务器提供的会话名和文件名必须各自只占一个 Windows 路径分量。
std::wstring SafeName(const std::string& utf8, const wchar_t* fallback)
{
    if (utf8.empty())
        return fallback;
    std::wstring name(utf8.size(), 0);
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), name.data(),
        static_cast<int>(name.size()));
    if (!length)
        return fallback;
    name.resize(length);
    for (auto& c : name)
        if (c < 32 || wcschr(L"\\/:*?\"<>|", c) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069))
            c = L'_';
    name.erase(name.find_last_not_of(L" .") + 1);
    if (name.empty())
        return fallback;
    auto base = name.substr(0, name.find(L'.'));
    base.erase(base.find_last_not_of(L' ') + 1);
    for (auto device : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
        if (!_wcsicmp(base.c_str(), device))
            name.insert(0, L"_");
    if (base.size() == 4 && (!_wcsnicmp(base.c_str(), L"COM", 3) || !_wcsnicmp(base.c_str(), L"LPT", 3)) &&
        wcschr(L"0123456789¹²³", base.back()))
        name.insert(0, L"_");
    if (!_wcsicmp(name.c_str(), INDEX) || !_wcsicmp(name.c_str(), L"desktop.ini"))
        name.insert(0, L"_");
    return name;
}

std::wstring Shorten(std::wstring name, size_t limit)
{
    if (name.size() > limit)
    {
        name.resize(limit);
        if (IS_HIGH_SURROGATE(name.back()))
            name.pop_back();
        name.erase(name.find_last_not_of(L" .") + 1);
    }
    return name;
}

Json LoadIndex(const fs::path& room)
{
    const auto data = Load(room / INDEX, MAX_INDEX);
    auto index = Json::parse(data, nullptr, false);
    if (!index.is_object() || !index["room"].is_string() || !HashName(index["room"].get<std::string>()) ||
        !index["files"].is_object())
        return {};
    return index;
}

bool SaveIndex(const fs::path& room, const Json& index)
{
    const auto bytes = index.dump();
    return bytes.size() <= MAX_INDEX && Store(room / INDEX, bytes, WriteKind::Index);
}

// 保存房间摘要，避免在转换时再次散列已经处理过的房间 ID。
struct Names
{
    std::string id, room, file;
};

Names FromEntry(const Entry& entry)
{
    return {CacheKey(entry.roomId.empty() ? entry.roomName : entry.roomId), entry.roomName, entry.fileName};
}

// 标题相同或经 Windows 字符替换后重名的房间，用房间 ID 的短摘要区分。
fs::path Room(const fs::path& root, const Names& names, Json& index, bool create)
{
    const auto& id = names.id;
    if (id.empty() || root.native().size() > MAX_PATH - 64)
        return {};
    auto name = SafeName(names.room, L"未命名会话");
    name = Shorten(name, (MAX_PATH - root.native().size() - 24) / 2);
    if (name.empty())
        name = L"未命名会话";
    for (int i = 0; i < 2; ++i)
    {
        auto room = root / name;
        if (Regular(room, true))
        {
            index = LoadIndex(room);
            if (index.is_object() && index["room"] == id)
                return room;
        }
        else if (create && CreateDirectoryW(room.c_str(), nullptr))
        {
            index = {{"room", id}, {"files", Json::object()}};
            return room;
        }
        name += L" (" + std::wstring(id.begin(), id.begin() + 10) + L")";
    }
    return {};
}

std::string IndexKey(const std::string& key, Protection protection)
{
    return protection == Protection::Plain ? key : key + ".rcache";
}

fs::path IndexedPath(const fs::path& room, const Json& record)
{
    if (!record.is_object() || !record.contains("name") || !record["name"].is_string() || !record.contains("digest") ||
        !record["digest"].is_string())
        return {};
    const auto original = record["name"].get<std::string>();
    const auto name = SafeName(original, L"");
    if (name.empty() || Utf8(name) != original || !HashName(record["digest"].get<std::string>()))
        return {};
    return room / name;
}

fs::path AvailablePath(const fs::path& room, const std::string& title, Protection protection)
{
    const fs::path original = SafeName(title, L"附件");
    const auto ext = original.extension().wstring();
    std::wstring suffix = protection == Protection::Content ? L".rcache" : L"";
    // 资源管理器可在列出目录时解析快捷方式和外部图标，避免把它们直接作为 Shell 对象保存。
    if (protection == Protection::Plain)
        for (auto special :
             {L".lnk", L".url", L".scf", L".website", L".library-ms", L".search-ms", L".searchconnector-ms"})
            if (!_wcsicmp(ext.c_str(), special))
                suffix = L".download";
    const auto available = MAX_PATH - room.native().size() - 2;
    for (int i = 1; i <= 1000; ++i)
    {
        auto tail = (i == 1 ? L"" : L" (" + std::to_wstring(i) + L")") + ext + suffix;
        if (tail.size() >= available)
            return {};
        auto stem = Shorten(original.stem().wstring(), available - tail.size());
        auto path = room / SafeName(Utf8(stem + tail), L"附件");
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND)
            return path;
    }
    return {};
}

// 旧版散列文件没有原名。使用独立索引，按原附件键查找，仍能离线命中。
Names LegacyNames(const std::string& key)
{
    static const auto id = CacheKey("legacy-attachments");
    return {id, "旧版附件", key + ".bin"};
}

// 新版散列文件将名称与正文放进同一份 DPAPI 密文。单独的附加数据区分两版格式。
constexpr char FULL_HEADER[] = "RCC2\n";

std::string EncodeFull(const Names& names, const std::string& key, const std::string& bytes)
{
    Json header = {
        {"id", names.id},
        {"room", Utf8(Shorten(SafeName(names.room, L"未命名会话"), 255))},
        {"file", Utf8(Shorten(SafeName(names.file, L"附件"), 255))}};
    auto encrypted = Protect(header.dump() + "\n" + bytes, key + FULL_HEADER, true);
    if (!encrypted.empty())
        encrypted.insert(0, FULL_HEADER);
    return encrypted;
}

std::string Decode(std::string data, const std::string& key, Protection mode, Names& names)
{
    if (mode == Protection::Full && data.compare(0, sizeof(FULL_HEADER) - 1, FULL_HEADER) == 0)
    {
        data.erase(0, sizeof(FULL_HEADER) - 1);
        data = Protect(data, key + FULL_HEADER, false);
        const auto end = data.find('\n');
        if (end == std::string::npos || end > 8192)
            return {};
        const auto header = Json::parse(data.begin(), data.begin() + end, nullptr, false);
        if (!header.is_object() || !header.contains("id") || !header["id"].is_string() || !header.contains("room") ||
            !header["room"].is_string() || !header.contains("file") || !header["file"].is_string())
            return {};
        names = {header["id"].get<std::string>(), header["room"].get<std::string>(), header["file"].get<std::string>()};
        if (!HashName(names.id))
            return {};
        data.erase(0, end + 1);
    }
    else if (mode != Protection::Plain)
    {
        if (mode == Protection::Full)
            names = LegacyNames(key);
        data = Protect(data, key, false);
    }
    if (data.size() > ImageCodec::MAX_FILE_BYTES)
        return {};
    return data;
}

std::string ReadNamed(const fs::path& room, const Json& record, const std::string& key, Protection mode, int days)
{
    const auto path = IndexedPath(room, record);
    if (path.empty() || Expired(path, days))
        return {};
    auto data = Load(path, MAX_STORED);
    if (data.empty() || CacheKey(data) != record["digest"].get<std::string>())
        return {};
    Names unused;
    return Decode(std::move(data), key, mode, unused);
}

// 转换时不覆盖已有目标。只有内容完全一致时，才可合并不同保存方式的副本。
bool WriteEntry(
    const AttachmentCache& cache,
    const Names& names,
    const std::string& key,
    const std::string& bytes,
    const fs::file_time_type* modified = nullptr)
{
    const auto mode = cache.protection;
    if (mode == Protection::Full)
    {
        const auto path = cache.directory / (key + ".rcache");
        if (modified && Regular(path))
        {
            Names unused;
            return Decode(Load(path, MAX_STORED), key, mode, unused) == bytes;
        }
        const auto data = EncodeFull(names, key, bytes);
        return !data.empty() && Store(path, data, WriteKind::Full, modified);
    }
    Json index;
    const auto room = Room(cache.directory, names, index, true);
    if (room.empty())
        return false;
    auto& record = index["files"][IndexKey(key, mode)];
    auto path = IndexedPath(room, record);
    if (!path.empty() && Regular(path))
    {
        const auto existing = ReadNamed(room, record, key, mode, 0);
        if (modified)
            return existing == bytes;
        // 用户编辑过的副本保留，另选文件名。
        if (!existing.empty())
        {
            if (!Expired(path, cache.days))
                return true;
            if (!DeleteFileW(path.c_str()))
                return false;
        }
    }
    path = AvailablePath(room, names.file, mode);
    if (path.empty())
        return false;
    std::string encrypted;
    if (mode == Protection::Content)
        encrypted = Protect(bytes, key, true);
    const auto& data = mode == Protection::Plain ? bytes : encrypted;
    const auto digest = CacheKey(data);
    if (data.empty() || digest.empty() ||
        !Store(path, data, mode == Protection::Plain ? WriteKind::Plain : WriteKind::Content, modified))
        return false;
    record = {{"name", Utf8(path.filename())}, {"digest", digest}};
    if (SaveIndex(room, index))
        return true;
    DeleteFileW(path.c_str());
    return false;
}

// 打开后禁止其他进程改写或替换源文件。仅在目标文件和索引都已提交后删除同一文件句柄。
bool ConvertFile(
    const AttachmentCache& target,
    const fs::path& source,
    const std::string& key,
    Protection mode,
    Names names,
    const std::string& digest)
{
    if (!Regular(source))
        return false;
    HANDLE file = CreateFileW(
        source.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    std::unique_ptr<void, decltype(&CloseHandle)> handle(file, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow > MAX_STORED)
        return false;
    std::string data(info.nFileSizeLow, '\0');
    DWORD read = 0;
    if (!ReadFile(file, data.data(), info.nFileSizeLow, &read, nullptr) || read != info.nFileSizeLow ||
        (!digest.empty() && CacheKey(data) != digest))
        return false;
    std::error_code ec;
    const auto modified = fs::last_write_time(source, ec);
    auto bytes = Decode(std::move(data), key, mode, names);
    if (ec || bytes.empty() || !WriteEntry(target, names, key, bytes, &modified))
        return false;
    FILE_DISPOSITION_INFO remove{TRUE};
    return SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove)) != FALSE;
}

void ConvertRoom(
    const AttachmentCache& target,
    const fs::path& room,
    const std::atomic<bool>& stop,
    AttachmentCache::Conversion& result)
{
    Json index;
    {
        std::lock_guard lock(cacheMutex);
        index = LoadIndex(room);
    }
    if (!index.is_object())
    {
        if (Regular(room / INDEX))
            ++result.skipped;
        return;
    }
    std::vector<std::string> removed;
    for (auto& [item, record] : index["files"].items())
    {
        if (stop)
            break;
        // 按文件释放锁，让另一个队列在两次转换之间读取或写入新格式。
        std::lock_guard lock(cacheMutex);
        if (!Regular(room, true))
        {
            ++result.skipped;
            return;
        }
        const auto key = item.substr(0, 64);
        const auto mode = item == key ? Protection::Plain : Protection::Content;
        if (mode == target.protection)
            continue;
        auto path = IndexedPath(room, record);
        if (!HashName(key) || IndexKey(key, mode) != item || path.empty() ||
            (mode == Protection::Content && path.extension() != L".rcache"))
        {
            ++result.skipped;
            continue;
        }
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND)
        {
            removed.push_back(item);
            continue;
        }
        Names names{
            index["room"].get<std::string>(), Utf8(room.filename()),
            Utf8(mode == Protection::Plain ? path.filename() : path.stem())};
        if (ConvertFile(target, path, key, mode, names, record["digest"].get<std::string>()))
        {
            removed.push_back(item);
            ++result.converted;
        }
        else
            ++result.skipped;
    }
    // 写入新方式可能已经更新了同一份索引，重新读取后再移除旧键。
    if (removed.empty())
        return;
    std::lock_guard lock(cacheMutex);
    if (!Regular(room, true))
    {
        ++result.skipped;
        return;
    }
    index = LoadIndex(room);
    if (!index.is_object())
    {
        ++result.skipped;
        return;
    }
    for (const auto& key : removed)
        index["files"].erase(key);
    if (index["files"].empty())
    {
        if (DeleteFileW((room / INDEX).c_str()))
            RemoveDirectoryW(room.c_str());  // 只移除空目录
        else
            ++result.skipped;
    }
    else if (!SaveIndex(room, index))
        ++result.skipped;
}
}  // namespace

std::string AttachmentCache::Read(const Entry& entry) const
{
    std::lock_guard lock(cacheMutex);
    if (!HashName(entry.key) || !Regular(directory, true))
        return {};
    if (protection == Protection::Full)
    {
        const auto path = directory / (entry.key + ".rcache");
        Names unused;
        return Expired(path, days) ? std::string{} : Decode(Load(path, MAX_STORED), entry.key, protection, unused);
    }
    for (const auto& names : {FromEntry(entry), LegacyNames(entry.key)})
    {
        Json index;
        const auto room = Room(directory, names, index, false);
        if (!room.empty())
        {
            const auto& record = index["files"][IndexKey(entry.key, protection)];
            if (!record.is_null())
            {
                auto bytes = ReadNamed(room, record, entry.key, protection, days);
                if (!bytes.empty())
                    return bytes;
            }
        }
    }
    return {};
}

void AttachmentCache::Write(const Entry& entry, const std::string& bytes) const
{
    if (bytes.empty() || bytes.size() > ImageCodec::MAX_FILE_BYTES || !HashName(entry.key))
        return;
    std::lock_guard lock(cacheMutex);
    if (Regular(directory, true))
        WriteEntry(*this, FromEntry(entry), entry.key, bytes);
}

AttachmentCache::Conversion AttachmentCache::Convert(const std::atomic<bool>& stop) const
{
    Conversion result;
    std::error_code ec;
    if (stop || !Regular(directory, true))
        return result;
    std::vector<Path> sources;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end && !stop; it.increment(ec))
        sources.push_back(it->path());
    if (ec)
        return result;
    for (const auto& path : sources)
    {
        if (stop)
            break;
        if (Regular(path, true))
            ConvertRoom(*this, path, stop, result);
        else if (protection != Protection::Full && path.extension() == L".rcache" && HashName(Utf8(path.stem())))
        {
            std::lock_guard lock(cacheMutex);
            if (ConvertFile(*this, path, Utf8(path.stem()), Protection::Full, {}, {}))
                ++result.converted;
            else
                ++result.skipped;
        }
    }
    result.complete = !stop;
    return result;
}

void AttachmentCache::Cleanup(const std::atomic<bool>& stop) const
{
    if (!days || !Regular(directory, true))
        return;
    std::error_code ec;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end && !stop; it.increment(ec))
    {
        std::lock_guard lock(cacheMutex);
        const auto& room = it->path();
        if (!Regular(room, true))
        {
            if (room.extension() == L".rcache" && HashName(Utf8(room.stem())) && Regular(room) && Expired(room, days))
                DeleteFileW(room.c_str());
            continue;
        }
        auto index = LoadIndex(room);
        if (!index.is_object())
            continue;
        auto& files = index["files"];
        const auto before = files.size();
        for (auto f = files.begin(); f != files.end() && !stop;)
        {
            const auto path = IndexedPath(room, f.value());
            if (path.empty() ||
                (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND))
            {
                f = files.erase(f);
                continue;
            }
            if (!Expired(path, days) || !Regular(path))
            {
                ++f;
                continue;
            }
            const auto bytes = Load(path, MAX_STORED);
            // 用户编辑后只解除索引关联，不删除副本。
            if (!bytes.empty() && (f.value()["digest"] != CacheKey(bytes) || DeleteFileW(path.c_str())))
                f = files.erase(f);
            else
                ++f;
        }
        if (files.size() != before)
            SaveIndex(room, index);
    }
}
