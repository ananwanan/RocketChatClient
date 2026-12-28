#pragma once
#include <vector>
#include <string>

/// 聊天窗口、登录及个人信息页共享的进程私有字体与配色。
namespace Theme
{
inline COLORREF Surface = RGB(245, 248, 252);
inline COLORREF Accent = RGB(31, 93, 207);
inline COLORREF Ink = RGB(30, 46, 71);
inline COLORREF Secondary = RGB(90, 108, 132);
inline COLORREF Selected = RGB(225, 237, 255);
inline COLORREF Highlight = RGB(144, 197, 255);
inline COLORREF Panel = RGB(255, 255, 255), Border = RGB(224, 231, 241), Self = RGB(223, 237, 255);
inline COLORREF Bubble = Panel, SelfInk = Ink, Primary = Accent, Caption = Panel, Drawer = Surface;
inline bool Dark = false;
/// 主聊天区按系统 DPI 放大，限制控件在小窗口下的最小可用空间。
int ChatPx(int value);
void SetDark(bool dark);
HBRUSH ControlColor(CDC* dc, UINT type, HBRUSH fallback);
void Initialize();
/// 按配置创建全局正文字体与标题字体。空名称恢复默认。
void SetFontFamily(const std::wstring& family);
void Shutdown();
CFont* GetBodyFont();
void Apply(CDialogEx& dialog);
/// 为动态创建的控件同步原生滚动条配色。
void ApplyScroll(HWND hwnd);
void Icon(HDC dc, const RECT& rect, wchar_t glyph, COLORREF color);
/// 在指定像素范围内绘制抗锯齿圆角底色。
void Round(HDC dc, const CRect& rect, int radius, COLORREF fill);
/// 绘制 MediaQueue 解码的自顶向下 BGRX 圆形头像。
void Avatar(HDC dc, const CRect& rect, const std::vector<unsigned char>& pixels);
/// 同一账号的文字头像在不同视图使用相同底色。
COLORREF AvatarColor(const std::string& id);
/// 绘制主窗口的线条图标，保留按钮本身的中文名称供辅助技术读取。
void Symbol(HDC dc, const CRect& rect, int id, COLORREF color, bool active = false);
LRESULT DrawButton(const NMCUSTOMDRAW& draw);
/// 绘制深色主题下的原生复选按钮。
LRESULT DrawCheck(const NMCUSTOMDRAW& draw);
/// 保留水平滑块的原生命中、键盘和捕获，只绘制主题轨道和当前位置。
LRESULT DrawSlider(const NMCUSTOMDRAW& draw);
}
