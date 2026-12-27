#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "HistoryStore.h"
#include "core/util/CacheKey.h"
#include "core/util/CLogger.h"
#include <wincrypt.h>
#include <dpapi.h>
#include <shlobj.h>
#include <sqlite3.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <unordered_set>
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")

namespace
{
namespace fs = std::filesystem;
using Bytes = std::vector<unsigned char>;
using Json = nlohmann::json;
using Result = HistoryStore::Result;
constexpr int MaxPayload = 96 * 1024;

void Check(int status)
{
    if (status != SQLITE_OK)
        throw std::runtime_error("history sqlite " + std::to_string(status));
}

void Exec(sqlite3* db, const char* sql)
{
    Check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}

class Transaction
{
    sqlite3* db;

public:
    explicit Transaction(sqlite3* handle, bool write) : db(handle) { Exec(db, write ? "BEGIN IMMEDIATE" : "BEGIN"); }

    ~Transaction()
    {
        if (db)
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }

    void Commit()
    {
        Exec(db, "COMMIT");
        db = nullptr;
    }

    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
};

class Query
{
    sqlite3_stmt* stmt = nullptr;

public:
    Query(sqlite3* db, const char* sql) { Check(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr)); }

    ~Query() { sqlite3_finalize(stmt); }

    Query(const Query&) = delete;
    Query& operator=(const Query&) = delete;

    void Reset()
    {
        Check(sqlite3_reset(stmt));
        Check(sqlite3_clear_bindings(stmt));
    }

    void Bind(int i, long long n) { Check(sqlite3_bind_int64(stmt, i, n)); }

    void Bind(int i, const std::string& s)
    {
        Check(sqlite3_bind_text64(stmt, i, s.data(), s.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
    }

    void Bind(int i, const Bytes& data)
    {
        Check(sqlite3_bind_blob64(stmt, i, data.data(), data.size(), SQLITE_TRANSIENT));
    }

    bool Step()
    {
        const int r = sqlite3_step(stmt);
        if (r == SQLITE_ROW)
            return true;
        if (r != SQLITE_DONE)
            Check(r);
        return false;
    }

    long long Number(int i) const { return sqlite3_column_int64(stmt, i); }

    std::string Text(int i) const
    {
        const auto* raw = sqlite3_column_text(stmt, i);
        return raw ? std::string(reinterpret_cast<const char*>(raw), sqlite3_column_bytes(stmt, i)) : "";
    }

    Bytes Payload(int i) const
    {
        const auto* p = static_cast<const unsigned char*>(sqlite3_column_blob(stmt, i));
        int n = sqlite3_column_bytes(stmt, i);
        if (!p || n <= 0 || n > MaxPayload + 16384)
            return {};
        return Bytes(p, p + n);
    }
};

// Window of exposed plaintext stays inside this process. The SQLite disk database
// holds only identifiers, times, deletion markers and user-scoped DPAPI blobs.
Bytes Protect(const Bytes& input, const std::string& context, bool encode)
{
    DATA_BLOB data{static_cast<DWORD>(input.size()), const_cast<BYTE*>(input.data())};
    DATA_BLOB entropy{static_cast<DWORD>(context.size()), reinterpret_cast<BYTE*>(const_cast<char*>(context.data()))};
    DATA_BLOB output{};
    const BOOL ok =
        encode ? CryptProtectData(&data, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)
               : CryptUnprotectData(&data, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output);
    if (!ok)
        throw std::runtime_error("history protection failed");

    struct LocalBuffer
    {
        DATA_BLOB& data;

        ~LocalBuffer()
        {
            SecureZeroMemory(data.pbData, data.cbData);
            LocalFree(data.pbData);
        }
    } owner{output};

    return Bytes(output.pbData, output.pbData + output.cbData);
}

Bytes Pack(const Message& m)
{
    // Never serialize a complete REST response, signed file URL or session credentials.
    Json record = Json::array(
        {m.text, m.sender.userId, m.sender.username, m.sender.displayName, m.isSystem, m.isEdited, m.threadId,
         m.replyCount, m.attachment, m.quotedText, m.caption, m.mentions});
    return Json::to_cbor(record);
}

bool Unpack(Message& m, const Bytes& bytes)
{
    auto record = Json::from_cbor(bytes, true, false);
    if (!record.is_array() || (record.size() != 9 && record.size() != 10 && record.size() != 12))
        return false;
    record.at(0).get_to(m.text);
    record.at(1).get_to(m.sender.userId);
    record.at(2).get_to(m.sender.username);
    record.at(3).get_to(m.sender.displayName);
    record.at(4).get_to(m.isSystem);
    record.at(5).get_to(m.isEdited);
    record.at(6).get_to(m.threadId);
    record.at(7).get_to(m.replyCount);
    record.at(8).get_to(m.attachment);
    if (record.size() >= 10)
        record.at(9).get_to(m.quotedText);
    if (record.size() == 12)
    {
        record.at(10).get_to(m.caption);
        record.at(11).get_to(m.mentions);
    }
    return true;
}

fs::path StorePath(const std::string& account)
{
    if (account.empty())
        return {};
    PWSTR dir = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &dir)))
        return {};
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> buffer(dir, CoTaskMemFree);
    return fs::path(dir) / L"RocketChatClient" / L"history" / (account + ".sqlite3");
}

std::string Phrase(const std::string& term)
{
    std::string quoted = "\"";
    for (char ch : term)
    {
        if (ch == '"')
            quoted += '"';
        quoted += ch;
    }
    return quoted + '"';
}

struct Database
{
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> connection{nullptr, sqlite3_close_v2};
    fs::path path;
    std::string key, indexedRoom;
    bool disk = false;
    long long indexedVersion = -1;
    unsigned indexWrites = 0;

    sqlite3* Handle() const
    {
        if (!connection)
            throw std::runtime_error("history unavailable");
        return connection.get();
    }

    void Open(bool persistent)
    {
        indexedRoom.clear();
        connection.reset();
        disk = false;
        if (persistent)
        {
            if (path.empty())
                throw std::runtime_error("history directory unavailable");
            fs::create_directories(path.parent_path());
        }
        const auto name = persistent ? path.u8string() : std::u8string(u8":memory:");
        sqlite3* raw = nullptr;
        auto status = sqlite3_open_v2(
            reinterpret_cast<const char*>(name.c_str()), &raw,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_PRIVATECACHE, nullptr);
        decltype(connection) opened(raw, sqlite3_close_v2);
        Check(status);
        Check(sqlite3_busy_timeout(raw, 1200));
        Check(sqlite3_db_config(raw, SQLITE_DBCONFIG_DEFENSIVE, 1, static_cast<int*>(nullptr)));
        sqlite3_limit(raw, SQLITE_LIMIT_LENGTH, 2 * 1024 * 1024);
        Exec(
            raw, "PRAGMA trusted_schema=OFF; PRAGMA temp_store=MEMORY;"
                 "PRAGMA secure_delete=ON; PRAGMA cache_size=-4096;");
        if (persistent)
            Exec(raw, "PRAGMA journal_mode=DELETE; PRAGMA synchronous=NORMAL;");
        {
            Query schema(raw, "PRAGMA user_version");
            if (!schema.Step() || schema.Number(0) > 1)
                throw std::runtime_error("unknown history schema");
        }
        Exec(
            raw,
            "CREATE TABLE IF NOT EXISTS history("
            "id INTEGER PRIMARY KEY AUTOINCREMENT, rid TEXT NOT NULL, mid TEXT NOT NULL,"
            "ts INTEGER NOT NULL, version INTEGER NOT NULL, payload BLOB, UNIQUE(rid,mid)) STRICT;"
            "CREATE INDEX IF NOT EXISTS by_room ON history(rid,ts DESC,mid DESC);"
            "CREATE INDEX IF NOT EXISTS by_time ON history(ts DESC,id DESC);"
            "PRAGMA user_version=1;"
            "CREATE VIRTUAL TABLE temp.terms USING fts5(body,tokenize='trigram');");
        disk = persistent;
        connection = std::move(opened);
    }

    void Initialize(const std::string& server, const std::string& user)
    {
        if (!server.empty() && !user.empty())
            key = CacheKey(server + "\n" + user);
        path = StorePath(key);
        Open(!path.empty() && fs::exists(path));
    }

    void Clear(const std::string& room)
    {
        auto db = Handle();
        Transaction tx(db, true);
        indexedRoom.clear();
        Exec(db, "DELETE FROM temp.terms");
        if (room.empty())
            Exec(db, "DELETE FROM history");
        else
        {
            Query q(db, "DELETE FROM history WHERE rid=?");
            q.Bind(1, room);
            q.Step();
        }
        tx.Commit();
    }

    void KeepRooms(const std::vector<std::string>& allowed)
    {
        auto db = Handle();
        Transaction tx(db, true);
        Exec(db, "CREATE TEMP TABLE IF NOT EXISTS allowed(rid TEXT PRIMARY KEY); DELETE FROM temp.allowed");
        Query add(db, "INSERT OR IGNORE INTO temp.allowed(rid) VALUES(?)");
        for (const auto& room : allowed)
        {
            add.Reset();
            add.Bind(1, room);
            add.Step();
        }
        Exec(db, "DELETE FROM history WHERE rid NOT IN (SELECT rid FROM temp.allowed)");
        if (sqlite3_changes(db))
        {
            indexedRoom.clear();
            Exec(db, "DELETE FROM temp.terms");
        }
        tx.Commit();
    }

    void Mode(bool enable)
    {
        if (enable)
        {
            if (!disk)
                Open(true);
            return;
        }
        if (disk)
            Clear({});
        connection.reset();
        disk = false;
        if (!path.empty())
            fs::remove(path);
        Open(false);
    }

    std::string Context(const std::string& rid, const std::string& mid) const { return key + "\n" + rid + "\n" + mid; }

    bool Decode(Query& row, const std::string& rid, Message& m) const
    {
        m.roomId = rid;
        m.messageId = row.Text(1);
        m.timestampMs = row.Number(2);
        m.timestampSec = m.timestampMs / 1000;
        m.updatedMs = row.Number(3);
        try
        {
            auto data = row.Payload(4);
            if (data.empty())
                return false;
            if (disk)
                data = Protect(data, Context(rid, m.messageId), false);
            return Unpack(m, data);
        }
        catch (...)
        {
            return false;
        }
    }

    void Store(
        const std::string& rid,
        const std::vector<Message>& items,
        const std::vector<std::string>& removed,
        long long afterMs = -1,
        long long throughMs = 0);
    void Index(const std::string& rid);
    void Read(const std::string& rid, const std::string& term, int offset, int count, Result& result);
};

void AddTerm(Query& add, long long id, const Message& m)
{
    add.Reset();
    add.Bind(1, id);
    add.Bind(2, m.Content() + "\n" + m.attachment);
    add.Step();
}

void Database::Store(
    const std::string& rid,
    const std::vector<Message>& items,
    const std::vector<std::string>& removed,
    long long afterMs,
    long long throughMs)
{
    auto db = Handle();
    Transaction tx(db, true);
    Query old(db, "SELECT id,version,payload IS NULL FROM history WHERE rid=? AND mid=?");
    Query write(
        db, "INSERT INTO history(rid,mid,ts,version,payload) VALUES(?,?,?,?,?)"
            " ON CONFLICT(rid,mid) DO UPDATE SET ts=excluded.ts,version=excluded.version,"
            " payload=excluded.payload RETURNING id");
    Query remove(
        db, "INSERT INTO history(rid,mid,ts,version,payload) VALUES(?,?,?,0,NULL)"
            " ON CONFLICT(rid,mid) DO UPDATE SET payload=NULL,ts=excluded.ts RETURNING id");
    Query drop(db, "DELETE FROM temp.terms WHERE rowid=?");
    Query add(db, "INSERT INTO temp.terms(rowid,body) VALUES(?,?)");
    const auto now =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    bool changed = false;
    auto updateIndex = [&](long long row, const Message* item) {
        changed = true;
        if (indexedRoom != rid)
            return;
        drop.Reset();
        drop.Bind(1, row);
        drop.Step();
        if (item)
            AddTerm(add, row, *item);
        ++indexWrites;
    };
    // Tombstones prevent an older REST response from resurrecting a deletion received via DDP.
    auto erase = [&](const std::string& id) {
        if (id.empty())
            return;
        remove.Reset();
        remove.Bind(1, rid);
        remove.Bind(2, id);
        remove.Bind(3, now);
        if (remove.Step())
            updateIndex(remove.Number(0), nullptr);
        remove.Reset();
    };

    auto discardPayload = [&](const std::string& mid) {
        Query discard(db, "DELETE FROM history WHERE rid=? AND mid=? RETURNING id");
        discard.Bind(1, rid);
        discard.Bind(2, mid);
        if (discard.Step())
            updateIndex(discard.Number(0), nullptr);
        discard.Reset();
    };
    if (afterMs >= 0 && throughMs > afterMs)
    {
        std::unordered_set<std::string> seen;
        for (const auto& m : items)
            if (m.roomId == rid)
                seen.insert(m.messageId);
        std::vector<std::string> stale;
        Query window(db, "SELECT mid FROM history WHERE rid=? AND ts>? AND ts<=? AND payload IS NOT NULL");
        window.Bind(1, rid);
        window.Bind(2, afterMs);
        window.Bind(3, throughMs);
        while (window.Step())
        {
            auto id = window.Text(0);
            if (!seen.count(id))
                stale.emplace_back(std::move(id));
        }
        for (const auto& id : stale)
            erase(id);
    }
    for (const auto& m : items)
    {
        if (m.roomId != rid || m.messageId.empty())
            continue;
        if (m.removed)
        {
            erase(m.messageId);
            continue;
        }
        if (m.encrypted)
        {
            // Never cache even the placeholder body of an encrypted message.
            discardPayload(m.messageId);
            continue;
        }
        auto version = (std::max)(m.updatedMs, m.timestampMs);
        old.Reset();
        old.Bind(1, rid);
        old.Bind(2, m.messageId);
        const bool skip =
            old.Step() &&
            (old.Number(2) != 0 || old.Number(1) > version || (old.Number(1) == version && version > 0 && !m.isEdited));
        old.Reset();
        if (skip)
            continue;
        auto data = Pack(m);
        if (data.size() > MaxPayload)
        {
            discardPayload(m.messageId);
            continue;
        }
        if (disk)
            data = Protect(data, Context(rid, m.messageId), true);
        write.Reset();
        write.Bind(1, rid);
        write.Bind(2, m.messageId);
        write.Bind(3, m.timestampMs);
        write.Bind(4, version);
        write.Bind(5, data);
        if (write.Step())
            updateIndex(write.Number(0), &m);
        write.Reset();
    }
    for (const auto& mid : removed)
        erase(mid);

    if (changed)
    {
        Query trim(
            db, "DELETE FROM history WHERE id IN (SELECT id FROM history WHERE rid=?"
                " ORDER BY ts DESC,mid DESC LIMIT -1 OFFSET 1500)");
        trim.Bind(1, rid);
        trim.Step();
        const bool trimmedRoom = sqlite3_changes(db) != 0;
        bool pruned = trimmedRoom;
        auto scalar = [&](const char* sql) {
            Query q(db, sql);
            return q.Step() ? q.Number(0) : 0LL;
        };
        const auto total = scalar("SELECT count(*) FROM history");
        if (total > 25000)
        {
            Exec(db, "DELETE FROM history WHERE id IN (SELECT id FROM history ORDER BY ts,id LIMIT 512)");
            pruned = true;
        }
        // A room of long pasted logs should not consume gigabytes. Count live pages
        // rather than physical file size, since released pages are reused by SQLite.
        const auto bytes =
            (scalar("PRAGMA main.page_count") - scalar("PRAGMA main.freelist_count")) * scalar("PRAGMA main.page_size");
        if (bytes > 64LL * 1024 * 1024)
        {
            Exec(
                db, "DELETE FROM history WHERE id IN (SELECT id FROM ("
                    "SELECT id, sum(coalesce(length(payload),0)) OVER (ORDER BY ts DESC,id DESC) used"
                    " FROM history) WHERE used>50331648)");
            pruned = true;
        }
        if (!indexedRoom.empty() && pruned)
        {
            Query clean(
                db, "DELETE FROM temp.terms WHERE rowid NOT IN "
                    "(SELECT id FROM history WHERE rid=? AND payload IS NOT NULL)");
            clean.Bind(1, indexedRoom);
            clean.Step();
        }
    }
    tx.Commit();
}

void Database::Index(const std::string& rid)
{
    auto db = Handle();
    Query version(db, "PRAGMA main.data_version");
    version.Step();
    auto revision = version.Number(0);
    if (indexedRoom == rid && indexedVersion == revision && indexWrites < 4096)
        return;
    indexedRoom.clear();
    Exec(db, "DELETE FROM temp.terms");
    Query rows(db, "SELECT id,mid,ts,version,payload FROM history WHERE rid=? AND payload IS NOT NULL");
    rows.Bind(1, rid);
    Query add(db, "INSERT INTO temp.terms(rowid,body) VALUES(?,?)");
    while (rows.Step())
    {
        Message m;
        if (Decode(rows, rid, m))
            AddTerm(add, rows.Number(0), m);
    }
    indexedRoom = rid;
    indexedVersion = revision;
    indexWrites = 0;
}

void Database::Read(const std::string& rid, const std::string& term, int offset, int count, Result& result)
{
    auto db = Handle();
    Transaction tx(db, false);
    const bool search = !term.empty();
    auto chars = std::count_if(term.begin(), term.end(), [](unsigned char ch) { return (ch & 0xc0) != 0x80; });
    const bool useIndex = chars >= 3 && term.find('\0') == std::string::npos;
    std::string sql = "SELECT h.id,h.mid,h.ts,h.version,h.payload FROM history h ";
    if (search)
    {
        Index(rid);
        sql += "JOIN temp.terms t ON t.rowid=h.id ";
    }
    sql += "WHERE h.rid=?1 AND h.payload IS NOT NULL ";
    if (search)
        sql += useIndex ? "AND t.body MATCH ?4 " : "AND instr(lower(t.body),lower(?4))>0 ";
    sql += "ORDER BY h.ts DESC,h.mid DESC LIMIT ?2 OFFSET ?3";
    Query rows(db, sql.c_str());
    rows.Bind(1, rid);
    rows.Bind(2, count + 1);
    rows.Bind(3, offset);
    if (search)
        rows.Bind(4, useIndex ? Phrase(term) : term);
    while (rows.Step())
    {
        if (result.messages.size() >= static_cast<size_t>(count))
        {
            result.more = true;
            break;
        }
        Message m;
        if (Decode(rows, rid, m))
            result.messages.emplace_back(std::move(m));
    }
    rows.Reset();
    tx.Commit();
}
}  // namespace

struct HistoryStore::Worker
{
    using Job = std::function<void(Database&, Result&)>;

    struct Work
    {
        Job job;
        Done done;
        bool readOnly;
    };

    std::mutex lock;
    std::condition_variable wake;
    std::deque<Work> pending;
    bool stopping = false;
    std::thread thread;

    void Post(Job job, Done done = {}, bool readOnly = false)
    {
        {
            std::lock_guard<std::mutex> guard(lock);
            if (stopping)
                return;
            if (readOnly)
            {
                // Only the last room preview or search can still reach the UI.
                std::erase_if(pending, [](const Work& w) { return w.readOnly; });
            }
            pending.push_back({std::move(job), std::move(done), readOnly});
        }
        wake.notify_one();
    }

    void Run()
    {
        Database database;
        for (;;)
        {
            Work work;
            {
                std::unique_lock<std::mutex> guard(lock);
                wake.wait(guard, [this] { return stopping || !pending.empty(); });
                if (pending.empty())
                    return;
                work = std::move(pending.front());
                pending.pop_front();
            }
            Result result;
            try
            {
                work.job(database, result);
                result.success = true;
            }
            catch (...)
            {
                database.indexedRoom.clear();
                result.messages.clear();
                CLogger::Instance().Warn("Local history operation failed. The remote session stays active.");
                if (!database.connection)
                {
                    try
                    {
                        database.Open(false);
                    }
                    catch (...)
                    {
                    }
                }
            }
            std::error_code ec;
            // Keep the opt-out action accessible even if an existing file failed
            // to open and this session had to fall back to the in-memory store.
            result.persistent =
                database.disk || (!result.success && !database.path.empty() && fs::exists(database.path, ec));
            result.canPersist = !database.path.empty();
            if (work.done)
            {
                try
                {
                    work.done(std::move(result));
                }
                catch (...)
                {
                }
            }
        }
    }
};

HistoryStore::HistoryStore() = default;

HistoryStore::~HistoryStore()
{
    Stop();
}

void HistoryStore::Start(const std::string& server, const std::string& user, Done onReady)
{
    Stop();
    auto worker = std::make_unique<Worker>();
    try
    {
        worker->thread = std::thread([ptr = worker.get()] { ptr->Run(); });
    }
    catch (...)
    {
        if (onReady)
            onReady({});
        return;
    }
    m_worker = std::move(worker);
    m_worker->Post([server, user](Database& db, Result&) { db.Initialize(server, user); }, std::move(onReady));
}

void HistoryStore::Stop()
{
    if (!m_worker)
        return;
    {
        std::lock_guard<std::mutex> guard(m_worker->lock);
        m_worker->stopping = true;
        std::erase_if(m_worker->pending, [](const Worker::Work& w) { return w.readOnly; });
    }
    m_worker->wake.notify_one();
    if (m_worker->thread.joinable())
        m_worker->thread.join();
    m_worker.reset();
}

void HistoryStore::SetPersistent(bool enable, Done done)
{
    if (!m_worker)
    {
        if (done)
            done({});
        return;
    }
    m_worker->Post([enable](Database& db, Result&) { db.Mode(enable); }, std::move(done));
}

void HistoryStore::Save(std::string room, std::vector<Message> items, std::vector<std::string> deleted)
{
    if (!m_worker || room.empty() || (items.empty() && deleted.empty()))
        return;
    m_worker->Post([room = std::move(room), items = std::move(items),
                    deleted = std::move(deleted)](Database& db, Result&) { db.Store(room, items, deleted); });
}

void HistoryStore::SaveLatest(
    std::string room,
    std::vector<Message> items,
    std::vector<std::string> deleted,
    long long afterMs,
    long long throughMs)
{
    if (!m_worker || room.empty())
        return;
    m_worker->Post([room = std::move(room), items = std::move(items), deleted = std::move(deleted), afterMs,
                    throughMs](Database& db, Result&) { db.Store(room, items, deleted, afterMs, throughMs); });
}

void HistoryStore::Read(std::string room, std::string term, int offset, int count, Done done)
{
    if (!m_worker || room.empty() || count < 1 || count > 100 || offset < 0)
    {
        if (done)
            done({});
        return;
    }
    m_worker->Post(
        [room = std::move(room), term = std::move(term), offset, count](Database& db, Result& out) {
            db.Read(room, term, offset, count, out);
        },
        std::move(done), true);
}

void HistoryStore::Forget(std::string room)
{
    if (!m_worker || room.empty())
        return;
    m_worker->Post([room = std::move(room)](Database& db, Result&) { db.Clear(room); });
}

void HistoryStore::Clear(Done done)
{
    if (!m_worker)
    {
        if (done)
            done({});
        return;
    }
    m_worker->Post([](Database& db, Result&) { db.Clear({}); }, std::move(done));
}

void HistoryStore::KeepRooms(std::vector<std::string> allowed)
{
    if (!m_worker)
        return;
    m_worker->Post([allowed = std::move(allowed)](Database& db, Result&) { db.KeepRooms(allowed); });
}
