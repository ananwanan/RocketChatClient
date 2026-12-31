#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "DraftStore.h"
#include "core/util/CacheKey.h"
#include "core/util/CLogger.h"
#include <wincrypt.h>
#include <dpapi.h>
#include <shlobj.h>
#include <sqlite3.h>
#include <condition_variable>
#include <deque>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")

namespace
{
namespace fs = std::filesystem;
using Result = DraftStore::Result;
using Done = DraftStore::Done;
using Bytes = std::vector<unsigned char>;
constexpr size_t MAX_TEXT_BYTES = 256 * 1024;
constexpr size_t MAX_ROOM_BYTES = 4096;

void Complete(Done& done, Result result)
{
    if (!done)
        return;
    try
    {
        done(std::move(result));
    }
    catch (...)
    {
        // 回调属于调用方，不允许异常终止存储线程或逃出公开接口。
    }
}

void Check(int status)
{
    if (status != SQLITE_OK)
        throw std::runtime_error("draft database operation failed");
}

void Exec(sqlite3* db, const char* sql)
{
    Check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}

class Query
{
public:
    sqlite3_stmt* statement = nullptr;

    Query(sqlite3* db, const char* sql) { Check(sqlite3_prepare_v2(db, sql, -1, &statement, nullptr)); }

    ~Query() { sqlite3_finalize(statement); }

    Query(const Query&) = delete;
    Query& operator=(const Query&) = delete;

    bool Step()
    {
        const int status = sqlite3_step(statement);
        if (status == SQLITE_ROW)
            return true;
        if (status != SQLITE_DONE)
            Check(status);
        return false;
    }

    void Bind(int index, const std::string& value)
    {
        Check(sqlite3_bind_text64(statement, index, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
    }
};

Bytes Protect(const unsigned char* input, size_t size, const std::string& context, bool encode)
{
    DATA_BLOB data{static_cast<DWORD>(size), const_cast<BYTE*>(input)};
    DATA_BLOB entropy{static_cast<DWORD>(context.size()), reinterpret_cast<BYTE*>(const_cast<char*>(context.data()))};
    DATA_BLOB output{};
    const BOOL ok =
        encode ? CryptProtectData(&data, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)
               : CryptUnprotectData(&data, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output);
    if (!ok)
        throw std::runtime_error("draft protection failed");

    struct Buffer
    {
        DATA_BLOB& blob;

        ~Buffer()
        {
            SecureZeroMemory(blob.pbData, blob.cbData);
            LocalFree(blob.pbData);
        }
    } buffer{output};

    return Bytes(output.pbData, output.pbData + output.cbData);
}

bool ValidText(const std::string& text)
{
    return !text.empty() && text.size() <= MAX_TEXT_BYTES && text.find('\0') == std::string::npos &&
           MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0) >
               0;
}

bool ValidRoom(const std::string& room)
{
    return !room.empty() && room.size() <= MAX_ROOM_BYTES && room.find('\0') == std::string::npos;
}

fs::path DefaultRoot()
{
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (length > 1 && length <= 32768)
    {
        std::wstring value(length, L'\0');
        const DWORD copied = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), length);
        if (copied > 0 && copied < length)
        {
            value.resize(copied);
            return fs::path(value) / L"RocketChatClient" / L"drafts";
        }
    }
    PWSTR path = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &path);
    if (FAILED(result))
        throw std::runtime_error("draft folder unavailable");

    struct Folder
    {
        PWSTR path;

        ~Folder() { CoTaskMemFree(path); }
    } folder{path};

    return fs::path(path) / L"RocketChatClient" / L"drafts";
}

class Database
{
    sqlite3* mConnection = nullptr;
    std::string mAccount;

public:
    ~Database()
    {
        if (mConnection)
            sqlite3_close(mConnection);
    }

    void Open(const std::string& server, const std::string& user, fs::path root, Result& result)
    {
        if (server.empty() || user.empty() || server.find('\0') != std::string::npos ||
            user.find('\0') != std::string::npos)
            throw std::runtime_error("draft account unavailable");
        mAccount = CacheKey(server + "\n" + user);
        if (mAccount.empty())
            throw std::runtime_error("draft account unavailable");
        if (root.empty())
            root = DefaultRoot();
        fs::create_directories(root);
        const auto path = root / (mAccount + ".sqlite3");
        sqlite3* connection = nullptr;
        const auto encodedPath = path.u8string();
        const int opened = sqlite3_open_v2(
            reinterpret_cast<const char*>(encodedPath.c_str()), &connection, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
            nullptr);

        struct Connection
        {
            sqlite3* db;

            ~Connection()
            {
                if (db)
                    sqlite3_close(db);
            }
        } owner{connection};

        Check(opened);
        Check(sqlite3_busy_timeout(connection, 1000));
        {
            Query version(connection, "PRAGMA user_version");
            if (!version.Step() || sqlite3_column_int(version.statement, 0) > 1)
                throw std::runtime_error("unsupported draft format");
        }
        Exec(connection, "PRAGMA synchronous=FULL; PRAGMA secure_delete=ON");
        Exec(connection, "BEGIN IMMEDIATE");
        try
        {
            Exec(connection, "CREATE TABLE IF NOT EXISTS drafts(room TEXT PRIMARY KEY, payload BLOB NOT NULL)");
            Exec(connection, "PRAGMA user_version=1");
            Exec(connection, "COMMIT");
        }
        catch (...)
        {
            sqlite3_exec(connection, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
        mConnection = connection;
        owner.db = nullptr;
        result.success = true;
        Query query(mConnection, "SELECT room,payload FROM drafts");
        while (query.Step())
        {
            try
            {
                const auto* roomData = sqlite3_column_text(query.statement, 0);
                const int roomSize = sqlite3_column_bytes(query.statement, 0);
                if (!roomData || roomSize <= 0 || roomSize > static_cast<int>(MAX_ROOM_BYTES))
                    throw std::runtime_error("invalid draft room");
                std::string room(reinterpret_cast<const char*>(roomData), static_cast<size_t>(roomSize));
                const auto* bytes = static_cast<const unsigned char*>(sqlite3_column_blob(query.statement, 1));
                const int size = sqlite3_column_bytes(query.statement, 1);
                if (!ValidRoom(room) || !bytes || size <= 0 || size > static_cast<int>(MAX_TEXT_BYTES + 16384))
                    throw std::runtime_error("invalid draft record");
                auto decoded = Protect(bytes, static_cast<size_t>(size), mAccount + "\n" + room, false);
                std::string text(decoded.begin(), decoded.end());
                SecureZeroMemory(decoded.data(), decoded.size());
                if (!ValidText(text))
                    throw std::runtime_error("invalid draft text");
                result.drafts.emplace(std::move(room), std::move(text));
            }
            catch (...)
            {
                result.success = false;
            }
        }
    }

    void Save(const std::string& room, const std::string& text)
    {
        if (!mConnection || !ValidRoom(room) || (!text.empty() && !ValidText(text)))
            throw std::runtime_error("draft save unavailable");
        if (text.empty())
        {
            Query query(mConnection, "DELETE FROM drafts WHERE room=?");
            query.Bind(1, room);
            query.Step();
            return;
        }
        const auto encoded =
            Protect(reinterpret_cast<const unsigned char*>(text.data()), text.size(), mAccount + "\n" + room, true);
        // 单个 UPSERT 是 SQLite 原子事务。失败时原草稿保持不变，正文从不进入数据库明文页。
        Query query(
            mConnection,
            "INSERT INTO drafts(room,payload) VALUES(?,?) ON CONFLICT(room) DO UPDATE SET payload=excluded.payload");
        query.Bind(1, room);
        Check(sqlite3_bind_blob64(query.statement, 2, encoded.data(), encoded.size(), SQLITE_TRANSIENT));
        query.Step();
    }
};
}

struct DraftStore::Worker
{
    struct Work
    {
        std::function<void(Database&, Result&)> run;
        Done done;
    };

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Work> queue;
    bool stopping = false;
    std::thread thread;

    void Post(Work work)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!stopping)
            {
                queue.push_back(std::move(work));
                wake.notify_one();
                return;
            }
        }
        Complete(work.done, {});
    }

    void Run()
    {
        Database database;
        for (;;)
        {
            Work work;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [this] { return stopping || !queue.empty(); });
                if (queue.empty())
                    return;
                work = std::move(queue.front());
                queue.pop_front();
            }
            Result result;
            try
            {
                work.run(database, result);
            }
            catch (...)
            {
                result.success = false;
            }
            if (!result.success)
                CLogger::Instance().Warn("Local draft operation failed. Existing draft data is retained.");
            Complete(work.done, std::move(result));
        }
    }
};

DraftStore::DraftStore() = default;

DraftStore::~DraftStore()
{
    Stop();
}

void DraftStore::Start(const std::string& server, const std::string& user, Done onReady, fs::path root)
{
    Stop();
    auto worker = std::make_shared<Worker>();
    worker->Post(
        {[server, user, root = std::move(root)](Database& db, Result& result) { db.Open(server, user, root, result); },
         onReady});
    try
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mWorker = worker;
        worker->thread = std::thread([worker] { worker->Run(); });
    }
    catch (...)
    {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mWorker.reset();
        }
        Complete(onReady, {});
    }
}

void DraftStore::Save(std::string room, std::string text, Done done)
{
    std::shared_ptr<Worker> worker;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        worker = mWorker;
    }
    if (!worker)
        return Complete(done, {});
    worker->Post(
        {[room = std::move(room), text = std::move(text)](Database& db, Result& result) {
             db.Save(room, text);
             result.success = true;
         },
         std::move(done)});
}

void DraftStore::Stop()
{
    std::shared_ptr<Worker> worker;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        worker.swap(mWorker);
    }
    if (!worker)
        return;
    {
        std::lock_guard<std::mutex> lock(worker->mutex);
        worker->stopping = true;
    }
    worker->wake.notify_one();
    if (worker->thread.joinable())
        worker->thread.join();
}
