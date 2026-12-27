#pragma once

#ifdef __cplusplus
extern "C"
{
#endif

    /// Clay 的整像素布局结果，坐标基于主窗口客户区。
    typedef struct ChatBox
    {
        int x, y, width, height;
    } ChatBox;

    typedef struct ChatLayout
    {
        ChatBox caption, rail, filter, rooms, heading, messages, editor;
    } ChatLayout;

    /// 主界面线程调用。迷你窗按会话选择状态只给当前面板分配宽度。
    ChatLayout ArrangeChat(int width, int height, int selected, int searching, int dpi, int mini);

    /// 弹窗中的一个原生控件或内容块。行高为 0 时连同上方间距一起隐藏，box 返回空矩形。
    typedef struct PopupRow
    {
        int height, gap;
        ChatBox box;
    } PopupRow;

    /// 用 Clay 排列最多 64 行，返回含上下内边距的总高度。参数单位为像素，失败返回 0。
    int ArrangePopupRows(int width, int padding, PopupRow* rows, int count);

    /// 释放界面线程的 Clay 内存池。
    void ReleaseChatLayout(void);

#ifdef __cplusplus
}
#endif
