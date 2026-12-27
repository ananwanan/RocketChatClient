#include "test_assert.h"
#include "ui/TrayAlerts.h"

/// 仅测试托盘的待查看会话，不依赖 Windows 通知区。
int RunTrayTests()
{
    const int before = testutil::FailureCount();
    TrayAlerts pending;
    auto dismiss = [&](const std::string& room) {
        return pending.RemoveIf([&](const auto& e) { return e.room == room; });
    };
    TEST_ASSERT(!pending.Latest());
    pending.Push("dev", "alice", "1", true);
    pending.Push("dm", "bob", "2", true);
    TEST_ASSERT(pending.Latest()->room == "dm");
    pending.Push("dev", "casey", "3", true);
    TEST_ASSERT(pending.Latest()->sender == "casey");
    TEST_ASSERT(pending.HasSender("bob"));
    TEST_ASSERT(!pending.HasSender("alice"));
    TEST_ASSERT(!pending.RemoveIf([](const auto& e) { return e.id == "1"; }));
    TEST_ASSERT(dismiss("dev"));
    TEST_ASSERT(pending.Latest() && pending.Latest()->room == "dm");
    TEST_ASSERT(dismiss("dm"));
    TEST_ASSERT(!pending.Latest());

    // 新私聊可能先推送、再出现在列表中。远端读完后恢复上一个会话的提醒。
    pending.Push("dev", "alice", "4", true);
    pending.Push("new", "bob", "5", false);
    auto sync = [&](bool subscribed, bool unread) {
        return pending.RemoveIf([&](auto& e) { return e.room == "new" && e.ClearedByInbox(subscribed, unread); });
    };
    TEST_ASSERT(!sync(false, false));
    TEST_ASSERT(!sync(true, false));
    TEST_ASSERT(!sync(true, true));
    TEST_ASSERT(sync(true, false));
    TEST_ASSERT(pending.Latest() && pending.Latest()->room == "dev");
    pending.Push("new", "bob", "6", true);
    TEST_ASSERT(!dismiss("dev"));
    TEST_ASSERT(sync(false, false));
    TEST_ASSERT(!pending.Latest());
    return testutil::FailureCount() - before;
}
