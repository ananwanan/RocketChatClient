#pragma once

/// 聊天窗口、登录及个人信息页共享的进程私有字体与配色。
namespace Theme
{
    inline COLORREF Surface = RGB(245, 248, 252);
    inline COLORREF Accent = RGB(31, 93, 207);
    inline COLORREF Ink = RGB(30, 46, 71);
    inline COLORREF Secondary = RGB(90, 108, 132);
    inline COLORREF Selected = RGB(225, 237, 255);
    inline COLORREF Highlight = RGB(144, 197, 255);
    inline COLORREF Panel = RGB(255,255,255), Border = RGB(224,231,241), Self = RGB(223,237,255);
    inline bool Dark = false;
    void SetDark(bool dark);
    HBRUSH ControlColor(CDC* dc, UINT type, HBRUSH fallback);
    void Initialize();
    void Shutdown();
    CFont* GetBodyFont();
    void Apply(CDialogEx& dialog);
    void Icon(HDC dc, const RECT& rect, wchar_t glyph, COLORREF color);
    LRESULT DrawButton(const NMCUSTOMDRAW& draw);
}
