#include "test_assert.h"
#include "ui/ChatLayout.h"

/// 在同一 UI 线程上下文中交替排列聊天区、托盘菜单和表情分组。
int RunLayoutTests()
{
    const int before = testutil::FailureCount();
    const auto chat = ArrangeChat(820, 500, 1, 0, 96, 0);
    TEST_ASSERT_EQ(chat.rail.width, 52);
    TEST_ASSERT_EQ(chat.rooms.x, chat.rail.x + chat.rail.width + 1);
    TEST_ASSERT_EQ(chat.heading.x, chat.rooms.x + chat.rooms.width + 1);
    TEST_ASSERT_EQ(chat.messages.x + chat.messages.width, 817);
    TEST_ASSERT_EQ(chat.editor.y + chat.editor.height, 497);

    PopupRow menu[] = {{35, 0}, {35, 16}};
    TEST_ASSERT_EQ(ArrangePopupRows(182, 7, menu, 2), 100);
    TEST_ASSERT_EQ(menu[0].box.x, 7);
    TEST_ASSERT_EQ(menu[0].box.width, 168);
    TEST_ASSERT_EQ(menu[0].box.y, 7);
    TEST_ASSERT_EQ(menu[1].box.y, 58);

    const auto list = ArrangeChat(476, 598, 0, 0, 96, 1);
    TEST_ASSERT_EQ(list.filter.x, chat.rooms.x);
    TEST_ASSERT_EQ(list.rooms.x + list.rooms.width, 473);
    TEST_ASSERT_EQ(list.rooms.y + list.rooms.height, 598 - 3 - 26);
    TEST_ASSERT_EQ(list.messages.width, 0);

    PopupRow groups[] = {{112, 0}, {448, 8}, {280, 8}};
    TEST_ASSERT_EQ(ArrangePopupRows(462, 0, groups, 3), 856);
    TEST_ASSERT_EQ(groups[1].box.y, 120);
    TEST_ASSERT_EQ(groups[2].box.y, 576);
    TEST_ASSERT_EQ(groups[2].box.height, 280);
    TEST_ASSERT_EQ(ArrangePopupRows(462, 0, groups, 1), 112);
    TEST_ASSERT_EQ(ArrangePopupRows(462, 0, nullptr, 0), 0);
    PopupRow rows[64]{};
    for (auto& row : rows)
        row = {20, 3};
    TEST_ASSERT_EQ(ArrangePopupRows(100, 1, rows, 64), 1474);
    TEST_ASSERT_EQ(rows[63].box.y, 1453);
    TEST_ASSERT_EQ(ArrangePopupRows(100, 1, rows, 65), 0);
    TEST_ASSERT_EQ(ArrangePopupRows(100, 50, rows, 1), 0);

    // 小窗口群设置有成员和三行资料。单聊隐藏这四块，并显示联系人免打扰。
    PopupRow drawer[] = {
        {56, 0}, {162, 12}, {62, 12}, {62, 12}, {62, 12}, {38, 12}, {38, 0}, {0, 12}, {38, 12}, {38, 0}};
    TEST_ASSERT_EQ(ArrangePopupRows(328, 13, drawer, 10), 654);
    TEST_ASSERT_EQ(drawer[7].box.height, 0);
    TEST_ASSERT_EQ(drawer[9].box.y + drawer[9].box.height, 641);
    for (int i = 1; i <= 4; ++i)
        drawer[i].height = 0;
    drawer[7].height = 38;
    TEST_ASSERT_EQ(ArrangePopupRows(328, 13, drawer, 10), 308);
    TEST_ASSERT_EQ(drawer[1].box.height, 0);
    TEST_ASSERT_EQ(drawer[5].box.y, 81);
    TEST_ASSERT_EQ(drawer[7].box.y, 169);
    TEST_ASSERT_EQ(drawer[9].box.y + drawer[9].box.height, 295);

    const auto mini = ArrangeChat(476, 598, 1, 1, 120, 1);
    TEST_ASSERT_EQ(mini.rail.width, 65);
    TEST_ASSERT_EQ(mini.rooms.width, 0);
    TEST_ASSERT_EQ(mini.messages.x, mini.rail.x + mini.rail.width + 1);
    TEST_ASSERT_EQ(mini.messages.x + mini.messages.width, 473);
    TEST_ASSERT_EQ(mini.editor.height, 54);
    TEST_ASSERT_EQ(mini.editor.y, mini.messages.y + mini.messages.height);
    ReleaseChatLayout();

    // 切换账号时旧界面会释放 Clay 工作区。
    const auto reopened = ArrangeChat(820, 500, 1, 0, 96, 0);
    TEST_ASSERT_EQ(reopened.messages.width, chat.messages.width);
    ReleaseChatLayout();
    return testutil::FailureCount() - before;
}
