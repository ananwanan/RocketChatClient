#include "test_assert.h"
#include "core/storage/DraftStore.h"
#include "core/util/CacheKey.h"
#include <sqlite3.h>
#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <iterator>
#include <stdexcept>
#include <thread>

namespace
{
namespace fs = std::filesystem;
using Result = DraftStore::Result;
const std::string Server = "https://draft-tests.invalid";
const std::string User = "draft-user";

struct Directory
{
    fs::path root;

    Directory()
    {
        static unsigned sequence = 0;
        root = fs::temp_directory_path() /
               ("RocketDraftTests-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()) +
                "-" + std::to_string(++sequence));
        if (!fs::create_directory(root))
            throw std::runtime_error("cannot create isolated draft test directory");
    }

    ~Directory()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    fs::path File(const std::string& server = Server, const std::string& user = User) const
    {
        return root / (CacheKey(server + "\n" + user) + ".sqlite3");
    }
};

template <class F>
Result Wait(F submit)
{
    auto promise = std::make_shared<std::promise<Result>>();
    auto future = promise->get_future();
    submit([promise](Result result) { promise->set_value(std::move(result)); });
    const bool ready = future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    TEST_ASSERT(ready);
    return ready ? future.get() : Result{};
}

Result Open(
    DraftStore& store,
    const Directory& directory,
    const std::string& server = Server,
    const std::string& user = User)
{
    return Wait([&](auto done) { store.Start(server, user, done, directory.root); });
}

bool Save(DraftStore& store, const std::string& room, const std::string& text)
{
    return Wait([&](auto done) { store.Save(room, text, done); }).success;
}

std::string Bytes(const fs::path& file)
{
    std::ifstream input(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

struct Database
{
    sqlite3* handle = nullptr;

    explicit Database(const fs::path& path)
    {
        if (sqlite3_open_v2(path.u8string().c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
        {
            sqlite3_close(handle);
            handle = nullptr;
        }
    }

    ~Database() { sqlite3_close(handle); }

    bool Exec(const char* sql) const
    {
        return handle && sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    }
};

void TestRoundTrip()
{
    Directory dir;
    DraftStore store;
    const auto initial = Open(store, dir);
    TEST_ASSERT(initial.success && initial.drafts.empty());
    const std::string text = "草稿第一行 🙂\r\n第二行\n  保留空格  \nDRAFT_PRIVATE_MARKER_93571";
    std::string large;
    for (int i = 0; i < 65535; ++i)
        large += "稿";
    TEST_ASSERT(Save(store, "group-room", text));
    TEST_ASSERT(Save(store, "direct-room", large));
    store.Stop();
    TEST_ASSERT(fs::exists(dir.File()));
    for (const auto& entry : fs::directory_iterator(dir.root))
        if (entry.is_regular_file())
            TEST_ASSERT(Bytes(entry.path()).find("DRAFT_PRIVATE_MARKER_93571") == std::string::npos);
    auto restored = Open(store, dir);
    TEST_ASSERT(restored.success && restored.drafts.size() == 2);
    TEST_ASSERT(restored.drafts["group-room"] == text);
    TEST_ASSERT(restored.drafts["direct-room"] == large);
    TEST_ASSERT(Save(store, "group-room", ""));
    TEST_ASSERT(Save(store, "missing-room", ""));
    store.Stop();
    restored = Open(store, dir);
    TEST_ASSERT(restored.success && restored.drafts.count("group-room") == 0);
    TEST_ASSERT(restored.drafts["direct-room"] == large);
    store.Stop();
}

void TestAccountIsolation()
{
    Directory dir;
    DraftStore store;
    TEST_ASSERT(Open(store, dir).success);
    TEST_ASSERT(Save(store, "same-room", "first-account"));
    store.Stop();
    auto other = Open(store, dir, Server, "another-user");
    TEST_ASSERT(other.success && other.drafts.empty());
    TEST_ASSERT(Save(store, "same-room", "second-account"));
    store.Stop();
    other = Open(store, dir, "https://other-draft-tests.invalid", User);
    TEST_ASSERT(other.success && other.drafts.empty());
    TEST_ASSERT(Save(store, "same-room", "another-server"));
    store.Stop();
    TEST_ASSERT(Open(store, dir).drafts["same-room"] == "first-account");
    store.Stop();
    TEST_ASSERT(Open(store, dir, Server, "another-user").drafts["same-room"] == "second-account");
    store.Stop();
    TEST_ASSERT(Open(store, dir, "https://other-draft-tests.invalid", User).drafts["same-room"] == "another-server");
    store.Stop();
}

void TestQueueAndStop()
{
    Directory dir;
    DraftStore store;
    std::atomic<int> completed{0};
    std::atomic<int> failed{0};
    std::atomic<DWORD> callbackThread{0};
    store.Start(
        Server, User,
        [&](Result result) {
            callbackThread = GetCurrentThreadId();
            if (!result.success)
                ++failed;
            ++completed;
        },
        dir.root);
    for (int i = 0; i < 32; ++i)
        store.Save("room", "version-" + std::to_string(i), [&](Result result) {
            if (!result.success)
                ++failed;
            ++completed;
        });
    store.Save("deleted-room", "discard");
    store.Save("deleted-room", "");
    store.Stop();
    TEST_ASSERT_EQ(completed.load(), 33);
    TEST_ASSERT_EQ(failed.load(), 0);
    TEST_ASSERT(callbackThread.load() != 0 && callbackThread.load() != GetCurrentThreadId());
    store.Stop();
    auto restored = Open(store, dir);
    TEST_ASSERT(restored.success && restored.drafts.size() == 1);
    TEST_ASSERT(restored.drafts["room"] == "version-31");
    store.Stop();
    TEST_ASSERT(!Save(store, "room", "after-stop"));
    TEST_ASSERT(Open(store, dir).drafts["room"] == "version-31");
    store.Stop();
}

void TestFailedWritesPreserveDraft()
{
    Directory dir;
    DraftStore store;
    TEST_ASSERT(Open(store, dir).success);
    TEST_ASSERT(Save(store, "room", "original"));
    TEST_ASSERT(!Save(store, "room", std::string(300 * 1024, 'x')));
    TEST_ASSERT(!Save(store, "", "invalid-room"));
    {
        Database db(dir.File());
        TEST_ASSERT(db.Exec("BEGIN IMMEDIATE"));
        TEST_ASSERT(!Save(store, "room", "blocked-update"));
        TEST_ASSERT(db.Exec("ROLLBACK"));
    }
    store.Stop();
    auto restored = Open(store, dir);
    TEST_ASSERT(restored.success && restored.drafts["room"] == "original");
    TEST_ASSERT(Save(store, "room", "recovered"));
    store.Stop();
    TEST_ASSERT(Open(store, dir).drafts["room"] == "recovered");
    store.Stop();

    const auto blockedRoot = dir.root / "regular-file";
    {
        std::ofstream output(blockedRoot);
        output << "not-a-directory";
    }
    TEST_ASSERT(!Wait([&](auto done) { store.Start(Server, User, done, blockedRoot); }).success);
    TEST_ASSERT(!Save(store, "room", "must-not-be-written"));
    store.Stop();
    TEST_ASSERT_EQ(Bytes(blockedRoot), std::string("not-a-directory"));
}

void TestDamagedRecordAndCallback()
{
    Directory dir;
    DraftStore store;
    TEST_ASSERT(Open(store, dir).success);
    TEST_ASSERT(Save(store, "good", "recoverable"));
    TEST_ASSERT(Save(store, "damaged", "original damaged draft"));
    store.Stop();
    {
        Database db(dir.File());
        TEST_ASSERT(db.Exec("UPDATE drafts SET payload=x'0102030405' WHERE room='damaged'"));
    }
    auto restored = Open(store, dir);
    TEST_ASSERT(!restored.success);
    TEST_ASSERT(restored.drafts.size() == 1 && restored.drafts["good"] == "recoverable");
    store.Save("callback", "first", [](Result) { throw std::runtime_error("test callback"); });
    TEST_ASSERT(Save(store, "callback", "second"));
    store.Stop();
    restored = Open(store, dir);
    TEST_ASSERT(!restored.success && restored.drafts["callback"] == "second");
    TEST_ASSERT(restored.drafts["good"] == "recoverable");
    TEST_ASSERT(Save(store, "damaged", ""));
    store.Stop();
    restored = Open(store, dir);
    TEST_ASSERT(restored.success && restored.drafts.size() == 2);
    store.Stop();
}
}

int RunDraftStoreTests()
{
    const auto before = testutil::FailureCount();
    TestRoundTrip();
    TestAccountIsolation();
    TestQueueAndStop();
    TestFailedWritesPreserveDraft();
    TestDamagedRecordAndCallback();
    return testutil::FailureCount() - before;
}
