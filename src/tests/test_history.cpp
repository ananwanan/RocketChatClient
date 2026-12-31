#include "test_assert.h"
#include "core/storage/HistoryStore.h"
#include <windows.h>
#include <sqlite3.h>
#include <fstream>
#include <future>

namespace
{
namespace fs = std::filesystem;

template <class F>
bool Success(F submit)
{
    std::promise<HistoryStore::Result> promise;
    auto result = promise.get_future();
    submit([&](HistoryStore::Result data) { promise.set_value(std::move(data)); });
    return result.get().success;
}

void TestExport(bool disk)
{
    const auto id = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
    const auto dir = fs::temp_directory_path() / ("RocketExport-" + id);
    if (!fs::create_directory(dir))
    {
        TEST_ASSERT(false);
        return;
    }
    HistoryStore store;
    const auto start = [&](auto done) {
        store.Start("https://export.invalid", id, done);
    };
    TEST_ASSERT(Success(start));
    if (disk)
        TEST_ASSERT(Success([&](auto done) { store.SetPersistent(true, done); }));

    Message a;
    a.roomId = "group";
    a.messageId = "same";
    a.timestampMs = 1700000000000;
    a.text = "@alice\n第二行";
    a.attachment = "图.png";
    a.caption = "配文";
    a.filePath = "/file-upload/file/private";
    a.mentionNames["alice"] = "张三";
    auto b = a;
    b.roomId = "direct";
    b.text = "私聊";
    auto hidden = b;
    hidden.messageId = "hidden";
    hidden.encrypted = true;
    auto deleted = b;
    deleted.messageId = "deleted";
    store.Save(a.roomId, {a, a});
    store.Save(b.roomId, {b, hidden, deleted}, {deleted.messageId});
    if (disk)
    {
        store.Stop();
        TEST_ASSERT(Success(start));
    }

    auto run = [&](const fs::path& file, size_t expected, bool cancel = false, const std::string& room = {}) {
        auto job = std::make_shared<HistoryStore::ExportJob>();
        job->target = file;
        job->roomId = room;
        job->roomNames["group"] = "群聊";
        if (cancel)
            TEST_ASSERT(job->Cancel());
        bool ok = Success([&](auto done) { store.ExportAll(job, done); });
        if (ok)
            TEST_ASSERT_EQ(job->written, expected);
        return ok;
    };
    const auto dbFile = dir / L"聊天记录.sqlite3";
    TEST_ASSERT(run(dbFile, 2));
    sqlite3* db = nullptr;
    TEST_ASSERT(sqlite3_open_v2(dbFile.u8string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* query = nullptr;
    if (sqlite3_prepare_v2(
            db, "SELECT roomId,roomName,text,caption,mentionNames FROM messages ORDER BY roomId", -1, &query,
            nullptr) == SQLITE_OK)
    {
        auto column = [&](int i) {
            const auto* text = sqlite3_column_text(query, i);
            return text ? std::string(reinterpret_cast<const char*>(text)) : "";
        };
        TEST_ASSERT(sqlite3_step(query) == SQLITE_ROW && column(0) == "direct" && column(2) == b.text);
        TEST_ASSERT(
            sqlite3_step(query) == SQLITE_ROW && column(1) == "群聊" && column(2) == a.text && column(3) == a.caption &&
            column(4).find("张三") != std::string::npos);
        TEST_ASSERT(sqlite3_step(query) == SQLITE_DONE);
        sqlite3_finalize(query);
    }
    else
        TEST_ASSERT(false);
    sqlite3_close(db);
    const auto txt = dir / "export.txt", jsonl = dir / "export.jsonl";
    TEST_ASSERT(run(txt, 2) && run(jsonl, 2));
    auto content = [](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    TEST_ASSERT(content(txt).find("群聊") != std::string::npos && content(txt).find("私聊") != std::string::npos);
    const auto original = content(jsonl);
    TEST_ASSERT(original.find("private") == std::string::npos && original.find("配文") != std::string::npos);
    // 同毫秒、同消息 ID 的群聊与私聊不能串入单房间导出。
    for (const auto& room : {std::string("group"), std::string("direct")})
    {
        TEST_ASSERT(run(jsonl, 1, false, room));
        const auto item = nlohmann::json::parse(content(jsonl));
        TEST_ASSERT(item["roomId"] == room);
        TEST_ASSERT(run(txt, 1, false, room));
        TEST_ASSERT((content(txt).find("私聊") != std::string::npos) == (room == "direct"));
        TEST_ASSERT(run(dbFile, 1, false, room));
        sqlite3* scoped = nullptr;
        TEST_ASSERT(sqlite3_open_v2(dbFile.u8string().c_str(), &scoped, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        sqlite3_stmt* row = nullptr;
        TEST_ASSERT(sqlite3_prepare_v2(scoped, "SELECT roomId FROM messages", -1, &row, nullptr) == SQLITE_OK);
        TEST_ASSERT(sqlite3_step(row) == SQLITE_ROW);
        TEST_ASSERT(room == reinterpret_cast<const char*>(sqlite3_column_text(row, 0)));
        TEST_ASSERT(sqlite3_step(row) == SQLITE_DONE);
        sqlite3_finalize(row);
        sqlite3_close(scoped);
    }
    const auto previous = content(jsonl);
    TEST_ASSERT(run(jsonl, 0, false, "missing-room") && content(jsonl) == previous);
    TEST_ASSERT(run(jsonl, 0, true, "group") && content(jsonl) == previous);
    TEST_ASSERT(run(jsonl, 2));
    store.KeepRooms({"group"});
    TEST_ASSERT(run(jsonl, 0, true) && original == content(jsonl));
    TEST_ASSERT(run(txt, 1) && content(txt).find("私聊") == std::string::npos);
    std::vector<Message> batch;
    for (int i = 0; i < 120; ++i)
    {
        auto m = a;
        m.messageId = std::to_string(i);
        batch.emplace_back(std::move(m));
    }
    store.Save(a.roomId, std::move(batch));
    TEST_ASSERT(run(dbFile, 121));
    TEST_ASSERT(!run(dir / "missing" / "test.sqlite", 0));
    TEST_ASSERT(Success([&](auto done) { store.Clear(done); }));
    TEST_ASSERT(run(jsonl, 0) && original == content(jsonl));
    if (disk)
        TEST_ASSERT(Success([&](auto done) { store.SetPersistent(false, done); }));
    store.Stop();
    for (const auto& file : {txt, jsonl, dbFile, dir})
        TEST_ASSERT(fs::remove(file));
}
}  // namespace

int RunHistoryTests()
{
    const auto before = testutil::FailureCount();
    TestExport(false);
    TestExport(true);
    return testutil::FailureCount() - before;
}
