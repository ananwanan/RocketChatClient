#include "ChatLayout.h"
#include <stdlib.h>
#pragma warning(push, 0)
#define CLAY_IMPLEMENTATION
#include <clay.h>
#pragma warning(pop)

static void* arenaMemory;

static ChatBox Bounds(Clay_ElementId id)
{
    const Clay_BoundingBox b = Clay_GetElementData(id).boundingBox;
    return (ChatBox){(int)b.x, (int)b.y, (int)b.width, (int)b.height};
}

static int BeginLayout(int width, int height)
{
    const Clay_Dimensions dimensions = {(float)width, (float)height};
    if (!arenaMemory)
    {
        // Clay 在布局间保留元素 ID。弹窗、托盘菜单与聊天分栏共用一套有界的 ID。
        Clay_SetMaxElementCount(256);
        const uint32_t bytes = Clay_MinMemorySize();
        arenaMemory = malloc(bytes);
        if (!arenaMemory)
            return 0;
        Clay_Initialize(Clay_CreateArenaWithCapacityAndMemory(bytes, arenaMemory), dimensions, (Clay_ErrorHandler){0});
    }
    Clay_SetLayoutDimensions(dimensions);
    Clay_BeginLayout();
    return 1;
}

int ArrangePopupRows(int width, int padding, PopupRow* rows, int count)
{
    if (!rows || count < 1 || count > 64 || padding < 0 || padding > UINT16_MAX || width <= 2 * padding)
        return 0;
    for (int i = 0; i < count; ++i)
        if (rows[i].height < 0 || rows[i].gap < 0)
            return 0;
    if (!BeginLayout(width, 1))
        return 0;
    // 由内容决定总高度，滚动窗口只需要保留各组的边界，无需为每个表情创建布局节点。
    const Clay_SizingAxis stretch = CLAY_SIZING_GROW(0);
    CLAY(
        {.id = CLAY_ID("popup"),
         .layout = {
             .sizing = {stretch, CLAY_SIZING_FIT(0)},
             .padding = CLAY_PADDING_ALL((uint16_t)padding),
             .layoutDirection = CLAY_TOP_TO_BOTTOM}})
    {
        for (int i = 0; i < count; ++i)
        {
            if (!rows[i].height)
                continue;
            if (rows[i].gap)
                CLAY({.id = CLAY_IDI("gap", i), .layout = {.sizing = {stretch, CLAY_SIZING_FIXED((float)rows[i].gap)}}})
                {
                }
            CLAY({.id = CLAY_IDI("row", i), .layout = {.sizing = {stretch, CLAY_SIZING_FIXED((float)rows[i].height)}}})
            {
            }
        }
    }
    Clay_EndLayout();
    for (int i = 0; i < count; ++i)
        rows[i].box = rows[i].height ? Bounds(CLAY_IDI("row", i)) : (ChatBox){0};
    return Bounds(CLAY_ID("popup")).height;
}

ChatLayout ArrangeChat(int width, int height, int selected, int searching, int dpi, int mini)
{
    if (!BeginLayout(width, height))
        return (ChatLayout){0};
    const Clay_SizingAxis stretch = CLAY_SIZING_GROW(0);
    const int preferred = 312 * dpi / 96;
    const int adaptive = width * 31 / 100;
    const float sidebar = (float)(adaptive < 248 ? 248 : adaptive > preferred ? preferred : adaptive);
    const float toolbar = (float)(52 * dpi / 96);
    const float composer =
        !selected       ? 0.0f
        : searching     ? 54.0f
        : height < 610  ? 132.0f
        : height > 1000 ? 208.0f
                        : (float)(height / 5 + 8);
    const float heading = selected ? toolbar : 0.0f;
    const Clay_SizingAxis listWidth = !mini ? CLAY_SIZING_FIXED(sidebar) : selected ? CLAY_SIZING_FIXED(0) : stretch;
    const Clay_SizingAxis chatWidth = mini && !selected ? CLAY_SIZING_FIXED(0) : stretch;
    CLAY({.layout = {.sizing = {stretch, stretch}, .layoutDirection = CLAY_TOP_TO_BOTTOM}})
    {
        CLAY({.id = CLAY_ID("caption"), .layout = {.sizing = {stretch, CLAY_SIZING_FIXED((float)(40 * dpi / 96))}}}) {}
        CLAY({.layout = {.sizing = {stretch, stretch}, .padding = {3, 3, 0, 3}, .childGap = 1}})
        {
            CLAY({.id = CLAY_ID("rail"), .layout = {.sizing = {CLAY_SIZING_FIXED(toolbar), stretch}}}) {}
            CLAY({.layout = {.sizing = {stretch, stretch}, .childGap = (uint16_t)(mini ? 0 : 1)}})
            {
                CLAY(
                    {.layout = {
                         .sizing = {listWidth, stretch},
                         .padding = {.bottom = (uint16_t)(mini && !selected ? 26 : 0)},
                         .layoutDirection = CLAY_TOP_TO_BOTTOM}})
                {
                    CLAY({.id = CLAY_ID("filter"), .layout = {.sizing = {stretch, CLAY_SIZING_FIXED(toolbar)}}}) {}
                    CLAY({.id = CLAY_ID("rooms"), .layout = {.sizing = {stretch, stretch}}}) {}
                }
                CLAY({.layout = {.sizing = {chatWidth, stretch}, .layoutDirection = CLAY_TOP_TO_BOTTOM}})
                {
                    CLAY({.id = CLAY_ID("heading"), .layout = {.sizing = {stretch, CLAY_SIZING_FIXED(heading)}}}) {}
                    CLAY({.id = CLAY_ID("messages"), .layout = {.sizing = {stretch, stretch}}}) {}
                    CLAY({.id = CLAY_ID("editor"), .layout = {.sizing = {stretch, CLAY_SIZING_FIXED(composer)}}}) {}
                }
            }
        }
    }
    Clay_EndLayout();
    return (ChatLayout){
        Bounds(CLAY_ID("caption")), Bounds(CLAY_ID("rail")),     Bounds(CLAY_ID("filter")), Bounds(CLAY_ID("rooms")),
        Bounds(CLAY_ID("heading")), Bounds(CLAY_ID("messages")), Bounds(CLAY_ID("editor"))};
}

void ReleaseChatLayout(void)
{
    Clay_SetCurrentContext(NULL);
    free(arenaMemory);
    arenaMemory = NULL;
}
