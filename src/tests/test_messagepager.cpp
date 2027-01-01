// MessagePager 单元测试（里程碑 C3）。
// 验证点：首次加载整页替换与"旧→新"排序、满页/不满页的 HasMore 判定、
// 上拉前插去重（latest 边界重复消息）、部分页终止翻页、全重复/无效时间戳
// 防死循环护栏、空消息 ID 宽容保留、多页连续前插的顺序与计数。
// MessagePager 为纯 std C++（无 MFC），本测试不依赖任何窗口环境。

#include "test_assert.h"
#include "ui/MessagePager.h"
#include "ui/MessageVersions.h"

#include <algorithm>
#include <string>
#include <vector>

namespace
{

/// \brief 构造测试消息（messageId/timestampSec/timestampMs/sender 齐备）。
Message MakeMessage(
    const std::string& id,
    long long timestampSec,
    const std::string& text = "msg",
    const std::string& userId = "user1")
{
    Message message;
    message.messageId = id;
    message.roomId = "room1";
    message.text = text;
    message.timestampSec = timestampSec;
    message.timestampMs = timestampSec * 1000;
    message.sender.userId = userId;
    message.sender.username = userId;
    return message;
}

/// \brief 构造"最新在前"的服务器返回页：内部按"旧→新"生成（id = prefix+i，
///        ts = startSec + i*100，即 i 越大越新），再反转为服务器语义。
///        经 MessagePager 处理后，Messages() 恢复为 prefix0, prefix1, ...（旧→新）。
std::vector<Message> MakeNewestFirstPage(const std::string& idPrefix, long long startSec, int count)
{
    std::vector<Message> oldestFirst;
    oldestFirst.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        oldestFirst.push_back(MakeMessage(
            idPrefix + std::to_string(i), startSec + static_cast<long long>(i) * 100,
            "msg-" + idPrefix + std::to_string(i)));
    }
    std::reverse(oldestFirst.begin(), oldestFirst.end());
    return oldestFirst;
}

void TestResetAndEmpty()
{
    MessagePager pager;
    TEST_ASSERT(pager.Empty());
    TEST_ASSERT(pager.Size() == 0);
    TEST_ASSERT(!pager.HasMore());
    TEST_ASSERT(pager.OldestTimestampSec() == 0);

    // 加载一页后 Reset 应恢复全空状态
    pager.SetLatestPage(MakeNewestFirstPage("a", 1000, 3), 3);
    TEST_ASSERT(pager.Size() == 3);
    TEST_ASSERT(pager.HasMore());
    pager.Reset();
    TEST_ASSERT(pager.Empty());
    TEST_ASSERT(!pager.HasMore());
    TEST_ASSERT(pager.OldestTimestampSec() == 0);
    TEST_ASSERT(pager.Messages().empty());
}

void TestSetLatestPageOrdering()
{
    MessagePager pager;
    // 服务器返回（最新在前）：m2(ts=1200) → m1(1100) → m0(1000)
    const std::vector<Message> page = MakeNewestFirstPage("m", 1000, 3);
    pager.SetLatestPage(page, /*requestedCount=*/3);

    // 内部保存为"旧→新"：m0, m1, m2
    TEST_ASSERT(pager.Size() == 3);
    TEST_ASSERT(pager.Messages()[0].messageId == "m0");
    TEST_ASSERT(pager.Messages()[1].messageId == "m1");
    TEST_ASSERT(pager.Messages()[2].messageId == "m2");
    TEST_ASSERT(pager.Messages()[0].timestampSec == 1000);
    TEST_ASSERT(pager.Messages()[2].timestampSec == 1200);
    // 满页且最早时间戳有效 → 可能还有更早历史
    TEST_ASSERT(pager.HasMore());
    // 最早消息（序列头部）的时间戳
    TEST_ASSERT(pager.OldestTimestampSec() == 1000);
}

void TestSetLatestPageHasMoreRules()
{
    // 不满页（返回 2 < 请求 3）→ 无更多历史
    MessagePager partial;
    partial.SetLatestPage(MakeNewestFirstPage("p", 5000, 2), /*requestedCount=*/3);
    TEST_ASSERT(partial.Size() == 2);
    TEST_ASSERT(!partial.HasMore());
    TEST_ASSERT(partial.OldestTimestampSec() == 5000);

    // 空页 → 全空且无更多
    MessagePager empty;
    empty.SetLatestPage(std::vector<Message>(), /*requestedCount=*/3);
    TEST_ASSERT(empty.Empty());
    TEST_ASSERT(!empty.HasMore());
    TEST_ASSERT(empty.OldestTimestampSec() == 0);

    // 满页但最早消息时间戳无效（0）→ 无法构造下次 latest，判定无更多
    MessagePager badTs;
    std::vector<Message> page;
    page.push_back(MakeMessage("b0", 2000));
    page.push_back(MakeMessage("b1", 0));  // 时间戳无法解析
    badTs.SetLatestPage(page, /*requestedCount=*/2);
    TEST_ASSERT(badTs.Size() == 2);
    TEST_ASSERT(!badTs.HasMore());
    TEST_ASSERT(badTs.OldestTimestampSec() == 0);
}

void TestSetLatestPageReplaces()
{
    MessagePager pager;
    pager.SetLatestPage(MakeNewestFirstPage("old", 1000, 3), 3);
    TEST_ASSERT(pager.HasMore());

    // 二次加载（如重新进入频道）：整体替换
    pager.SetLatestPage(MakeNewestFirstPage("new", 9000, 2), 2);
    TEST_ASSERT(pager.Size() == 2);
    TEST_ASSERT(pager.Messages()[0].messageId == "new0");
    TEST_ASSERT(pager.Messages()[1].messageId == "new1");
    // 满页（请求 2 返回 2）且最早时间戳有效 → 仍有更多历史
    TEST_ASSERT(pager.HasMore());

    // 旧页消息 ID 已随替换清出去重集合：前插含旧页 ID 的页按新消息处理
    std::vector<Message> olderPage;
    olderPage.push_back(MakeMessage("old2", 8900));  // 首次加载页中的消息（旧 ID）
    std::vector<Message> prepended;
    const int added = pager.PrependOlderPage(olderPage, 2, &prepended);
    TEST_ASSERT(added == 1);
    TEST_ASSERT(pager.Size() == 3);
    TEST_ASSERT(pager.Messages()[0].messageId == "old2");
    TEST_ASSERT(pager.Messages()[1].messageId == "new0");
}

void TestPrependBasic()
{
    MessagePager pager;
    // 首页（最新在前）：c2(1200) c1(1100) c0(1000) → 内部 c0 c1 c2
    pager.SetLatestPage(MakeNewestFirstPage("c", 1000, 3), 3);
    TEST_ASSERT(pager.HasMore());

    // 上拉一页（全部为新消息）：b2(900) b1(800) b0(700)
    const std::vector<Message> olderPage = MakeNewestFirstPage("b", 700, 3);
    std::vector<Message> prepended;
    const int added = pager.PrependOlderPage(olderPage, 3, &prepended);
    TEST_ASSERT(added == 3);
    TEST_ASSERT(prepended.size() == 3);
    // prependedOut 为"旧→新"：b0 b1 b2
    TEST_ASSERT(prepended[0].messageId == "b0");
    TEST_ASSERT(prepended[2].messageId == "b2");

    // 整体序列仍为"旧→新"：b0 b1 b2 c0 c1 c2
    TEST_ASSERT(pager.Size() == 6);
    TEST_ASSERT(pager.Messages()[0].messageId == "b0");
    TEST_ASSERT(pager.Messages()[2].messageId == "b2");
    TEST_ASSERT(pager.Messages()[3].messageId == "c0");
    TEST_ASSERT(pager.Messages()[5].messageId == "c2");
    // 最早时间戳更新为新页头部
    TEST_ASSERT(pager.OldestTimestampSec() == 700);
    // 满页且时间戳有效 → 仍可继续上拉
    TEST_ASSERT(pager.HasMore());
}

void TestPrependDeduplicatesBoundary()
{
    MessagePager pager;
    pager.SetLatestPage(MakeNewestFirstPage("c", 1000, 3), 3);  // c0(1000) c1(1100) c2(1200)

    // 更早页包含边界重复消息 c0（inclusive=1 语义：latest=1000 会被重复返回）：
    // 服务器返回（最新在前）：c0(1000) b1(900) b0(800)
    std::vector<Message> olderPage;
    olderPage.push_back(MakeMessage("c0", 1000));
    olderPage.push_back(MakeMessage("b1", 900));
    olderPage.push_back(MakeMessage("b0", 800));

    std::vector<Message> prepended;
    const int added = pager.PrependOlderPage(olderPage, 3, &prepended);
    TEST_ASSERT(added == 2);  // c0 重复被去重
    TEST_ASSERT(prepended.size() == 2);
    TEST_ASSERT(prepended[0].messageId == "b0");
    TEST_ASSERT(prepended[1].messageId == "b1");

    // 序列：b0 b1 c0 c1 c2（无重复 c0）
    TEST_ASSERT(pager.Size() == 5);
    TEST_ASSERT(pager.Messages()[0].messageId == "b0");
    TEST_ASSERT(pager.Messages()[2].messageId == "c0");
    TEST_ASSERT(pager.OldestTimestampSec() == 800);
    TEST_ASSERT(pager.HasMore());
}

void TestPrependPartialPageStops()
{
    MessagePager pager;
    pager.SetLatestPage(MakeNewestFirstPage("c", 1000, 3), 3);

    // 返回 2 < 请求 3 → 新消息仍前插，但无更多历史
    std::vector<Message> olderPage;
    olderPage.push_back(MakeMessage("b1", 900));
    olderPage.push_back(MakeMessage("b0", 800));
    std::vector<Message> prepended;
    const int added = pager.PrependOlderPage(olderPage, 3, &prepended);
    TEST_ASSERT(added == 2);
    TEST_ASSERT(pager.Size() == 5);
    TEST_ASSERT(pager.OldestTimestampSec() == 800);
    TEST_ASSERT(!pager.HasMore());

    // HasMore=false 后再上拉：直接返回 0，状态不变
    std::vector<Message> again = MakeNewestFirstPage("x", 100, 2);
    std::vector<Message> staleOut{MakeMessage("stale", 1)};  // 预置脏数据验证被清空
    const int added2 = pager.PrependOlderPage(again, 3, &staleOut);
    TEST_ASSERT(added2 == 0);
    TEST_ASSERT(staleOut.empty());
    TEST_ASSERT(pager.Size() == 5);
}

void TestPrependGuards()
{
    // 护栏 1：整页均为重复消息 → 返回 0、HasMore=false（防上拉死循环）
    {
        MessagePager pager;
        pager.SetLatestPage(MakeNewestFirstPage("c", 1000, 3), 3);
        std::vector<Message> duplicatePage;  // 与首页完全相同的三条
        duplicatePage.push_back(MakeMessage("c2", 1200));
        duplicatePage.push_back(MakeMessage("c1", 1100));
        duplicatePage.push_back(MakeMessage("c0", 1000));
        std::vector<Message> prepended;
        const int added = pager.PrependOlderPage(duplicatePage, 3, &prepended);
        TEST_ASSERT(added == 0);
        TEST_ASSERT(prepended.empty());
        TEST_ASSERT(!pager.HasMore());
        TEST_ASSERT(pager.Size() == 3);  // 序列不变
    }

    // 护栏 2：前插后最早消息时间戳无效（0）→ 无法构造下次 latest，停止翻页
    {
        MessagePager pager;
        pager.SetLatestPage(MakeNewestFirstPage("c", 1000, 3), 3);
        std::vector<Message> olderPage;
        olderPage.push_back(MakeMessage("b1", 0));  // 时间戳无法解析
        std::vector<Message> prepended;
        const int added = pager.PrependOlderPage(olderPage, 2, &prepended);
        TEST_ASSERT(added == 1);
        TEST_ASSERT(pager.Size() == 4);
        TEST_ASSERT(pager.OldestTimestampSec() == 0);
        TEST_ASSERT(!pager.HasMore());
    }

    // 护栏 3：空输入页 → 保留已有消息，停止加载更早历史
    {
        MessagePager pager;
        pager.SetLatestPage(MakeNewestFirstPage("c", 1000, 3), 3);
        std::vector<Message> prepended{MakeMessage("dirty", 1)};
        const int added = pager.PrependOlderPage(std::vector<Message>(), 3, &prepended);
        TEST_ASSERT(added == 0);
        TEST_ASSERT(prepended.empty());
        TEST_ASSERT(pager.Size() == 3);
        TEST_ASSERT(!pager.HasMore());
    }
}

void TestPrependEmptyMessageIdKept()
{
    // messageId 为空的条目无法去重：宽容保留（真实服务器 _id 恒存在）
    MessagePager pager;
    pager.SetLatestPage(MakeNewestFirstPage("c", 1000, 3), 3);

    std::vector<Message> olderPage;
    olderPage.push_back(MakeMessage("", 900));  // 空 ID
    std::vector<Message> prepended;
    const int added = pager.PrependOlderPage(olderPage, 2, &prepended);
    TEST_ASSERT(added == 1);
    TEST_ASSERT(pager.Size() == 4);
    TEST_ASSERT(pager.Messages()[0].messageId.empty());
    TEST_ASSERT(pager.OldestTimestampSec() == 900);
}

void TestCaptionAndMentionUpdates()
{
    MessagePager pager;
    auto photo = MakeMessage("photo", 1000, "原文");
    photo.attachment = "picture.png";
    pager.SetLatestPage({photo}, 50);
    photo.caption = "图片说明";
    TEST_ASSERT(pager.Merge({photo}, {}).changed);
    TEST_ASSERT_EQ(pager.Messages().front().Content(), std::string("原文\n图片说明"));
    photo.mentions.emplace_back("other", "ananwanan");
    const auto diff = pager.Merge({photo}, {});
    TEST_ASSERT(diff.changed && diff.added.empty());
    TEST_ASSERT(pager.Messages().front().Mentions("other", "ananwanan"));
    TEST_ASSERT(!pager.Merge({photo}, {}).changed);
}

void TestMultiplePrepends()
{
    MessagePager pager;
    // 页 1（最新）：ts 2900..3100（3 条）
    pager.SetLatestPage(MakeNewestFirstPage("p1", 2900, 3), 3);
    TEST_ASSERT(pager.Size() == 3);
    TEST_ASSERT(pager.HasMore());

    // 页 2：ts 2600..2800（满页，含边界重复 p1 最早一条 ts=2900? 否——用独立 ID）
    const int added2 = pager.PrependOlderPage(MakeNewestFirstPage("p2", 2600, 3), 3);
    TEST_ASSERT(added2 == 3);
    TEST_ASSERT(pager.Size() == 6);
    TEST_ASSERT(pager.OldestTimestampSec() == 2600);
    TEST_ASSERT(pager.HasMore());

    // 页 3：只返回 2 条（末尾页）→ 前插后无更多
    std::vector<Message> lastPage;
    lastPage.push_back(MakeMessage("p3a", 2500));
    lastPage.push_back(MakeMessage("p3b", 2400));
    const int added3 = pager.PrependOlderPage(lastPage, 3);
    TEST_ASSERT(added3 == 2);
    TEST_ASSERT(pager.Size() == 8);
    TEST_ASSERT(!pager.HasMore());
    TEST_ASSERT(pager.OldestTimestampSec() == 2400);

    // 最终序列（旧→新）：p3b(2400) p3a(2500) p2 页(2600,2700,2800) p1 页(2900,3000,3100)
    TEST_ASSERT(pager.Messages()[0].messageId == "p3b");
    TEST_ASSERT(pager.Messages()[1].messageId == "p3a");
    TEST_ASSERT(pager.Messages()[2].messageId == "p20");
    TEST_ASSERT(pager.Messages()[5].messageId == "p10");
    TEST_ASSERT(pager.Messages()[7].messageId == "p12");
}

void TestContextVersionsSurviveReturn()
{
    MessageVersions versions;
    auto original = MakeMessage("a", 1000, "原正文");
    original.updatedMs = 1000;
    auto edited = original;
    edited.updatedMs = 2000;
    edited.text = "编辑后的正文";
    edited.caption = "更新后的配文";
    edited.quoteId = "quote";
    edited.isEdited = true;
    edited.mentions.emplace_back("user2", "ananwanan");
    auto other = MakeMessage("b", 2000, "另一页");

    versions.Observe({original});
    versions.Observe({edited});
    // A → B → 返回搜索 → 再打开 A，版本记录独立于每个可见分页器。
    MessagePager context;
    context.SetLatestPage(versions.Reconcile({other}), 50);
    TEST_ASSERT_EQ(context.Size(), size_t(1));
    TEST_ASSERT_EQ(context.Messages().front().messageId, std::string("b"));
    context.Reset();
    versions.Observe(versions.Reconcile({original}));
    context.SetLatestPage(versions.Reconcile({original}), 50);
    TEST_ASSERT_EQ(context.Size(), size_t(1));
    const auto& restored = context.Messages().front();
    TEST_ASSERT_EQ(restored.text, edited.text);
    TEST_ASSERT_EQ(restored.caption, edited.caption);
    TEST_ASSERT_EQ(restored.quoteId, edited.quoteId);
    TEST_ASSERT(restored.isEdited);
    TEST_ASSERT(restored.mentions == edited.mentions);
    TEST_ASSERT_EQ(restored.updatedMs, 2000LL);

    // 已在页外收到的编辑仍能修订之后加载的页，不会污染当前页。
    edited.updatedMs = 3000;
    edited.text = "页外编辑";
    versions.Observe({edited});
    auto page = versions.Reconcile({other});
    TEST_ASSERT_EQ(page.size(), size_t(1));
    TEST_ASSERT_EQ(page.front().messageId, std::string("b"));
    page = versions.Reconcile({original});
    TEST_ASSERT_EQ(page.size(), size_t(1));
    TEST_ASSERT_EQ(page.front().text, edited.text);
    TEST_ASSERT_EQ(page.front().updatedMs, 3000LL);
}

void TestSnapshotVersionOrdering()
{
    MessageVersions versions;
    auto original = MakeMessage("a", 1000, "原文");
    original.updatedMs = 1000;
    auto known = original;
    known.updatedMs = 2000;
    known.text = "已知编辑";
    known.isEdited = true;
    versions.Observe({known});
    versions.Observe({original});
    auto page = versions.Reconcile({original});
    TEST_ASSERT_EQ(page.front().text, known.text);

    auto equal = known;
    equal.text = "等版本旧副本";
    page = versions.Reconcile({equal});
    TEST_ASSERT_EQ(page.front().text, known.text);
    versions.Observe(versions.Reconcile({equal}));
    page = versions.Reconcile({original});
    TEST_ASSERT_EQ(page.front().text, known.text);

    auto newer = known;
    newer.updatedMs = 3000;
    newer.text = "服务器较新版本";
    page = versions.Reconcile({newer});
    TEST_ASSERT_EQ(page.front().text, newer.text);
    TEST_ASSERT_EQ(page.front().updatedMs, 3000LL);
    versions.Observe(page);
    page = versions.Reconcile({original});
    TEST_ASSERT_EQ(page.front().text, newer.text);

    // 同毫秒推送修订可以更新已知完整正文，随后等版本快照使用该修订。
    auto pushed = newer;
    pushed.caption = "同毫秒配文修订";
    versions.Observe({pushed});
    page = versions.Reconcile({newer});
    TEST_ASSERT_EQ(page.front().caption, pushed.caption);

    auto before = MakeMessage("before", 100, "前一条");
    auto after = MakeMessage("after", 3000, "后一条");
    versions.Observe({before, after});
    page = versions.Reconcile({after, original, before});
    TEST_ASSERT_EQ(page.size(), size_t(3));
    TEST_ASSERT_EQ(page[0].messageId, std::string("after"));
    TEST_ASSERT_EQ(page[1].messageId, std::string("a"));
    TEST_ASSERT_EQ(page[2].messageId, std::string("before"));
    TEST_ASSERT(versions.Reconcile({}).empty());
}

void TestSnapshotDeletionAndReset()
{
    MessageVersions versions;
    const auto original = MakeMessage("a", 1000, "随后撤回的正文");
    const auto other = MakeMessage("b", 2000);
    versions.Observe({original, other});
    versions.Observe({}, {"a", ""});
    // 迟到搜索页和重新打开的上下文都不能复活撤回消息。
    auto page = versions.Reconcile({original, other});
    TEST_ASSERT_EQ(page.size(), size_t(1));
    TEST_ASSERT_EQ(page.front().messageId, std::string("b"));
    TEST_ASSERT(versions.Reconcile({original}).empty());
    auto newer = original;
    newer.updatedMs = 100000;
    versions.Observe({newer});
    TEST_ASSERT(versions.Reconcile({newer}).empty());

    auto removed = other;
    removed.removed = true;
    versions.Observe({removed});
    TEST_ASSERT(versions.Reconcile({other}).empty());
    auto encrypted = MakeMessage("secret", 3000, "不应显示的内容");
    auto plaintext = encrypted;
    encrypted.encrypted = true;
    versions.Observe({encrypted});
    versions.Observe({plaintext});
    TEST_ASSERT(versions.Reconcile({plaintext}).empty());
    auto emptyId = MakeMessage("", 4000);
    versions.Observe({emptyId});
    TEST_ASSERT(versions.Reconcile({emptyId}).empty());

    versions.Reset();
    TEST_ASSERT(versions.Reconcile({removed, encrypted, emptyId}).empty());
    // 新房间使用相同 ID 时，不继承前一房间的墓碑或正文版本。
    auto nextRoom = original;
    nextRoom.roomId = "room2";
    nextRoom.text = "另一个房间的正文";
    nextRoom.updatedMs = 1;
    versions.Observe({nextRoom});
    page = versions.Reconcile({nextRoom, plaintext});
    TEST_ASSERT_EQ(page.size(), size_t(2));
    TEST_ASSERT_EQ(page.front().roomId, std::string("room2"));
    TEST_ASSERT_EQ(page.front().text, nextRoom.text);
    TEST_ASSERT_EQ(page.front().updatedMs, 1LL);
    TEST_ASSERT_EQ(page.back().messageId, std::string("secret"));

    versions.Observe({nextRoom}, {nextRoom.messageId});
    TEST_ASSERT(versions.Reconcile({nextRoom}).empty());
}

}  // namespace

/// \brief 运行 MessagePager 测试套件，返回该套件的失败断言数。
int RunMessagePagerTests()
{
    const int before = testutil::FailureCount();
    TestResetAndEmpty();
    TestSetLatestPageOrdering();
    TestSetLatestPageHasMoreRules();
    TestSetLatestPageReplaces();
    TestPrependBasic();
    TestPrependDeduplicatesBoundary();
    TestPrependPartialPageStops();
    TestPrependGuards();
    TestPrependEmptyMessageIdKept();
    TestCaptionAndMentionUpdates();
    TestMultiplePrepends();
    TestContextVersionsSurviveReturn();
    TestSnapshotVersionOrdering();
    TestSnapshotDeletionAndReset();
    return testutil::FailureCount() - before;
}
