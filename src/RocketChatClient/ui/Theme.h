#pragma once

/// 聊天窗口、登录及个人信息页共享的进程私有字体与配色。
namespace Theme
{
    constexpr COLORREF Surface = RGB(245, 248, 252);
    constexpr COLORREF Accent = RGB(31, 93, 207);
    constexpr COLORREF Ink = RGB(30, 46, 71);
    constexpr COLORREF Secondary = RGB(90, 108, 132);
    constexpr COLORREF Selected = RGB(225, 237, 255);
    inline COLORREF Highlight = RGB(144, 197, 255);
    void Initialize();
    void Shutdown();
    CFont* GetBodyFont();
    void Apply(CDialogEx& dialog);
    void Icon(HDC dc, const RECT& rect, wchar_t glyph, COLORREF color);
    LRESULT DrawButton(const NMCUSTOMDRAW& draw);
}
