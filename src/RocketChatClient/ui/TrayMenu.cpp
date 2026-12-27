#include "pch.h"
#include "TrayMenu.h"
#include "ToolsMenu.h"
#include "ChatLayout.h"
#include "Theme.h"
#include <algorithm>
#include <array>
#include <gdiplus.h>
#include <span>
#include <type_traits>

namespace
{
using TrayMenu::Command;
constexpr COLORREF BACKGROUND = RGB(34, 34, 34);
constexpr int FIRST_BUTTON = 100;

struct Item
{
    Command command;
    LPCWSTR text;
    bool divider = false;
    bool enabled = true;
};

struct ShortcutEntry
{
    Command command;
    UINT key;
    LPCWSTR text;
};

constexpr ShortcutEntry SHORTCUTS[] = {
    {Command::Screenshot, 'S', L"Ctrl+Alt+S"},
    {Command::Transfer, 'T', L"Ctrl+Alt+T"},
    {Command::Mini, 'E', L"Ctrl+Alt+E"}};

void DrawStatus(HDC dc, Command command, int x, int y, float scale, bool selected, int tick)
{
    using namespace Gdiplus;
    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.TranslateTransform(static_cast<float>(x), static_cast<float>(y));
    g.ScaleTransform(scale, scale);
    const Color red(255, 99, 124);
    SolidBrush fill(Color(180, 185, 196));
    Pen pen(Color(255, 255, 255), 1.6f);
    pen.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
    if (command == Command::Dnd)
    {
        pen.SetColor(red);
        g.DrawEllipse(&pen, -6, -6, 12, 12);
        g.DrawLine(&pen, -4, -4, 4, 4);
    }
    else if (command == Command::More)
    {
        for (int i : {-6, 0, 6})
            g.FillEllipse(&fill, i - 1.5f, -1.5f, 3.0f, 3.0f);
    }
    else
    {
        if (command == Command::Online)
            fill.SetColor(Color(34, 228, 146));
        if (command == Command::Available)
            fill.SetColor(Color(255, 196, 38));
        if (command == Command::Busy)
            fill.SetColor(red);
        if (command == Command::Invisible)
            fill.SetColor(Color(255, 165, 73));
        g.FillEllipse(&fill, -7.5f, -7.5f, 15.0f, 15.0f);
        if (command == Command::Available)
        {
            pen.SetColor(Color(124, 80, 19));
            g.DrawLine(&pen, -3, -3, -3, -2);
            g.DrawLine(&pen, 3, -3, 3, -2);
            g.DrawArc(&pen, -4, -4, 8, 8, 30, 120);
        }
        if (command == Command::Away)
        {
            g.DrawLine(&pen, 0, -4, 0, 0);
            g.DrawLine(&pen, 0, 0, 3, 1);
        }
        if (command == Command::Busy || command == Command::Invisible)
            g.DrawLine(&pen, -3, 0, 3, 0);
    }
    if (selected)
    {
        g.ResetTransform();
        g.TranslateTransform(static_cast<float>(tick), static_cast<float>(y));
        g.ScaleTransform(scale, scale);
        pen.SetColor(Color(230, 234, 241));
        g.DrawLine(&pen, -5, 0, -2, 3);
        g.DrawLine(&pen, -2, 3, 5, -4);
    }
}

// 托盘与主窗口工具菜单共用原生按钮、Clay 排列、焦点和菜单消息循环。
template <class Entry>
class CMenuPopup final : public CWnd
{
    using Action = decltype(Entry::command);
    static constexpr bool TOOLS = std::is_same_v<Entry, ToolsMenu::Item>;
    static constexpr int QUICK = TOOLS ? 3 : 0;
    static constexpr int GAP = TOOLS ? 12 : 16;

public:
    CMenuPopup(std::span<const Entry> items, Command current = Command::None) : m_items(items), m_current(current) {}

    Action Track(HWND owner, CRect anchor)
    {
        MONITORINFO info{sizeof(info)};
        if (!::GetMonitorInfo(::MonitorFromPoint(anchor.CenterPoint(), MONITOR_DEFAULTTONEAREST), &info))
            return {};
        auto parent = CWnd::FromHandlePermanent(owner);
        if (!parent ||
            !CreateEx(
                WS_EX_TOOLWINDOW | WS_EX_TOPMOST, AfxRegisterWndClass(CS_DROPSHADOW, ::LoadCursor(nullptr, IDC_ARROW)),
                TOOLS ? L"Rocket.Chat 工具菜单" : L"Rocket.Chat 托盘菜单", WS_POPUP | WS_CLIPCHILDREN,
                CRect(anchor.CenterPoint(), CSize(1, 1)), parent, 0))
            return {};
        if (Layout(anchor, info.rcWork))
        {
            // 菜单打开时继续派发托盘定时器、网络回调和登录窗口消息。会话失效也要退出本层循环。
            const bool modal = parent->ContinueModal() != FALSE;
            SetForegroundWindow();
            SetFocus();
            while (m_hWnd && !m_done && (!modal || parent->ContinueModal()))
            {
                if (!AfxPumpMessage())
                {
                    AfxPostQuitMessage(0);
                    break;
                }
            }
        }
        if (m_hWnd)
            DestroyWindow();
        return m_result;
    }

private:
    std::span<const Entry> m_items;
    Command m_current;
    Action m_result{};
    bool m_done = false;
    int m_dpi = 96, m_hot = -1;
    CFont m_font, m_caption, m_icon, m_largeIcon;

    int Px(int value) const { return ::MulDiv(value, m_dpi, 96); }

    int Count() const { return static_cast<int>(m_items.size()); }

    COLORREF Background() const { return TOOLS ? (Theme::Dark ? RGB(38, 38, 38) : Theme::Panel) : BACKGROUND; }

    bool Layout(CRect anchor, CRect work)
    {
        constexpr int WIDTH = TOOLS ? 248 : 182, PAD = 7, ROW = TOOLS ? 34 : 35;
        std::array<PopupRow, 64> rows{};
        if (m_items.size() > rows.size() || Count() < QUICK)
            return false;
        if constexpr (TOOLS)
            rows[0] = {62, 0};
        for (int i = QUICK; i < Count(); ++i)
            rows[i] = {ROW, m_items[i].divider ? GAP : 0};
        // 先排逻辑坐标，再按工作区统一缩放相邻行的边界，避免小屏幕逐行取整截掉退出按钮。
        const int height = ArrangePopupRows(WIDTH, PAD, rows.data(), Count());
        if (!height)
            return false;
        const int dpi = static_cast<int>(::GetDpiForWindow(m_hWnd));
        m_dpi = (std::min)({dpi, work.Height() * 96 / height, work.Width() * 96 / WIDTH});
        if (m_dpi <= 0)
            return false;
        LOGFONT font{};
        if (auto body = Theme::GetBodyFont())
            body->GetLogFont(&font);
        font.lfHeight = -Px(15);
        if (!m_font.CreateFontIndirect(&font))
            return false;
        if constexpr (TOOLS)
        {
            font.lfHeight = -Px(14);
            if (!m_caption.CreateFontIndirect(&font))
                return false;
            wcscpy_s(font.lfFaceName, L"Segoe MDL2 Assets");
            font.lfHeight = -Px(16);
            if (!m_icon.CreateFontIndirect(&font))
                return false;
            font.lfHeight = -Px(20);
            if (!m_largeIcon.CreateFontIndirect(&font))
                return false;
            const auto header = rows[0].box;
            for (int col = 0; col < QUICK; ++col)
                rows[col].box = {header.x + col * header.width / QUICK, header.y, header.width / QUICK, header.height};
        }
        for (int i = 0; i < Count(); ++i)
        {
            const auto& item = m_items[i];
            const auto& box = rows[i].box;
            // 保留原生按钮名称和点击语义，绘制时仅接管其外观。
            CString name(item.text);
            if constexpr (TOOLS)
                if (item.checked.has_value())
                    name += *item.checked ? L"，已开启" : L"，已关闭";
            const DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW | (item.enabled ? 0 : WS_DISABLED);
            if (!::CreateWindowEx(
                    0, L"BUTTON", name, style, Px(box.x), Px(box.y), Px(box.x + box.width) - Px(box.x),
                    Px(box.y + box.height) - Px(box.y), m_hWnd,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(FIRST_BUTTON + i)), AfxGetInstanceHandle(), nullptr))
                return false;
        }
        const int w = Px(WIDTH), h = Px(height);
        auto screen = anchor.BottomRight();
        if constexpr (TOOLS)
        {
            screen.x += Px(5);
            if (screen.x + w > work.right && anchor.left - Px(5) - w >= work.left)
                screen.x = anchor.left - Px(5) - w;
            screen.y -= h;
        }
        const int x = std::clamp<int>(screen.x, work.left, work.right - w);
        const int y = std::clamp<int>(screen.y, work.top, work.bottom - h);
        auto region = ::CreateRoundRectRgn(0, 0, w + 1, h + 1, Px(18), Px(18));
        if (region && !::SetWindowRgn(m_hWnd, region, FALSE))
            ::DeleteObject(region);
        return SetWindowPos(&wndTopMost, x, y, w, h, SWP_SHOWWINDOW) != FALSE;
    }

    void Finish(Action command = {})
    {
        if (m_done)
            return;
        m_done = true;
        m_result = command;
        PostMessage(WM_NULL);
    }

    void Activate(int index)
    {
        if (index >= 0 && index < Count() && m_items[index].enabled)
            Finish(m_items[index].command);
    }

    void Select(int index)
    {
        if (index == m_hot)
            return;
        if (m_hot >= 0)
            GetDlgItem(FIRST_BUTTON + m_hot)->Invalidate(FALSE);
        m_hot = index;
        if (m_hot >= 0)
            GetDlgItem(FIRST_BUTTON + m_hot)->Invalidate(FALSE);
    }

    BOOL PreTranslateMessage(MSG* msg) override
    {
        if constexpr (!TOOLS)
        {
            if (const auto action = TrayMenu::Shortcut(*msg); action != Command::None)
            {
                if (!(msg->lParam & (1L << 30)) &&
                    std::any_of(m_items.begin(), m_items.end(), [action](const Item& item) {
                        return item.command == action;
                    }))
                    Finish(action);
                return TRUE;
            }
        }
        if (msg->message == WM_KEYDOWN)
        {
            switch (msg->wParam)
            {
            case VK_HOME:
            case VK_END:
            case VK_LEFT:
            case VK_RIGHT:
            case VK_UP:
            case VK_DOWN:
            case VK_TAB:
            {
                const auto key = msg->wParam;
                if (!TOOLS && (key == VK_LEFT || key == VK_RIGHT))
                    break;
                const bool back =
                    key == VK_END || key == VK_UP || key == VK_LEFT || (key == VK_TAB && ::GetKeyState(VK_SHIFT) < 0);
                auto from = (key == VK_HOME || key == VK_END || m_hot < 0) ? nullptr : GetDlgItem(FIRST_BUTTON + m_hot);
                // 系统从空起点只支持正向查找，反向首次移动须先取首项再回绕。
                if (!from && back)
                    from = GetNextDlgTabItem(static_cast<CWnd*>(nullptr));
                if (auto button = GetNextDlgTabItem(from, back))
                {
                    Select(button->GetDlgCtrlID() - FIRST_BUTTON);
                    button->SetFocus();
                }
                break;
            }
            case VK_RETURN:
            case VK_SPACE:
                Activate(m_hot);
                break;
            case VK_ESCAPE:
                Finish();
                break;
            }
            return TRUE;
        }
        if (msg->hwnd != m_hWnd)
        {
            const int index = ::GetDlgCtrlID(msg->hwnd) - FIRST_BUTTON;
            if (index < 0 || index >= Count() || !m_items[index].enabled)
                return CWnd::PreTranslateMessage(msg);
            if (msg->message == WM_MOUSEMOVE && index != m_hot)
            {
                Select(index);
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, msg->hwnd, 0};
                ::TrackMouseEvent(&track);
            }
            if (msg->message == WM_MOUSELEAVE && m_hot == index)
                Select(-1);
            if (msg->message == WM_RBUTTONUP)
            {
                Activate(index);
                return TRUE;
            }
        }
        return CWnd::PreTranslateMessage(msg);
    }

    void Draw(const DRAWITEMSTRUCT& button)
    {
        const int index = static_cast<int>(button.CtlID) - FIRST_BUTTON;
        if (index < 0 || index >= Count())
            return;
        const auto& item = m_items[index];
        CRect r(button.rcItem);
        CMemDC buffer(*CDC::FromHandle(button.hDC), r);
        auto& dc = buffer.GetDC();
        const int saved = dc.SaveDC();
        dc.FillSolidRect(r, Background());
        if (item.enabled && (index == m_hot || (button.itemState & ODS_SELECTED)))
            Theme::Round(dc, r, Px(5), TOOLS ? (Theme::Dark ? RGB(57, 57, 57) : Theme::Selected) : RGB(48, 48, 48));
        dc.SetBkMode(TRANSPARENT);
        if constexpr (TOOLS)
            DrawTool(dc, r, item, index < QUICK);
        else
            DrawTrayItem(dc, r, item);
        dc.RestoreDC(saved);
    }

    void DrawTool(CDC& dc, CRect r, const ToolsMenu::Item& item, bool quick)
    {
        const auto disabled = Theme::Dark ? RGB(137, 137, 137) : RGB(149, 158, 172);
        const auto icon = Theme::Dark ? RGB(212, 212, 212) : RGB(67, 81, 101);
        constexpr UINT FORMAT = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
        CRect glyph = r;
        if (quick)
        {
            glyph.top += Px(4);
            glyph.bottom = r.top + Px(34);
            r.top += Px(32);
            r.bottom -= Px(4);
        }
        else
        {
            glyph.left += Px(10);
            glyph.right = glyph.left + Px(20);
            r.left += Px(39);
            r.right -= Px(11);
            if (item.checked.has_value())
            {
                const bool on = *item.checked;
                const auto trackColor =
                    !item.enabled ? Theme::Border
                    : on          ? Theme::Accent
                    : Theme::Dark ? RGB(89, 89, 89)
                                  : RGB(188, 196, 208);
                const int size = Px(16), top = r.CenterPoint().y - size / 2;
                CRect track(r.right - Px(30), top, r.right, top + size);
                Theme::Round(dc, track, size / 2, trackColor);
                track.DeflateRect(Px(2), Px(2));
                if (on)
                    track.left = track.right - track.Height();
                else
                    track.right = track.left + track.Height();
                Theme::Round(dc, track, size / 2, item.enabled ? RGB(255, 255, 255) : disabled);
                r.right -= Px(38);
            }
        }
        dc.SelectObject(quick ? &m_largeIcon : &m_icon);
        dc.SetTextColor(item.enabled ? icon : disabled);
        dc.DrawText(&item.glyph, 1, glyph, FORMAT | DT_CENTER);
        dc.SelectObject(quick ? &m_caption : &m_font);
        dc.SetTextColor(item.enabled ? Theme::Ink : disabled);
        dc.DrawText(
            item.caption ? item.caption : item.text, -1, r, FORMAT | DT_END_ELLIPSIS | (quick ? DT_CENTER : DT_LEFT));
    }

    void DrawTrayItem(CDC& dc, CRect r, const Item& item)
    {
        r.DeflateRect(Px(12), 0);
        if (item.command <= Command::More)
        {
            DrawStatus(
                dc, item.command, r.left + Px(10), r.CenterPoint().y, m_dpi / 96.0f, item.command == m_current,
                r.right - Px(6));
            r.left += Px(30);
        }
        dc.SelectObject(&m_font);
        dc.SetTextColor(RGB(248, 248, 248));
        constexpr UINT FORMAT = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
        dc.DrawText(item.text, -1, r, FORMAT);
        for (const auto& shortcut : SHORTCUTS)
            if (item.command == shortcut.command)
            {
                dc.SetTextColor(RGB(159, 163, 172));
                dc.DrawText(shortcut.text, -1, r, FORMAT | DT_RIGHT);
            }
    }

    void Paint(CDC& dc)
    {
        CRect r;
        GetClientRect(r);
        const COLORREF border = TOOLS ? (Theme::Dark ? RGB(78, 78, 78) : Theme::Border) : RGB(58, 58, 58);
        const COLORREF rule = TOOLS ? (Theme::Dark ? RGB(56, 56, 56) : Theme::Border) : RGB(48, 48, 48);
        dc.FillSolidRect(r, border);
        r.DeflateRect(1, 1);
        Theme::Round(dc, r, Px(9), Background());
        for (int i = 0; i < Count(); ++i)
            if (m_items[i].divider)
            {
                CRect box;
                GetDlgItem(FIRST_BUTTON + i)->GetWindowRect(box);
                ScreenToClient(box);
                dc.FillSolidRect(Px(19), box.top - Px(GAP / 2), r.Width() - 2 * Px(19), 1, rule);
            }
    }

    LRESULT WindowProc(UINT msg, WPARAM wp, LPARAM lp) override
    {
        switch (msg)
        {
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE)
                Finish();
            break;
        case WM_CLOSE:
        case WM_CANCELMODE:
            Finish();
            return 0;
        case WM_COMMAND:
            if (HIWORD(wp) == BN_CLICKED && LOWORD(wp) >= FIRST_BUTTON && LOWORD(wp) < FIRST_BUTTON + Count())
                Activate(LOWORD(wp) - FIRST_BUTTON);
            return 0;
        case WM_DRAWITEM:
            Draw(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_ERASEBKGND:
            return TRUE;
        case WM_PRINTCLIENT:
            Paint(*CDC::FromHandle(reinterpret_cast<HDC>(wp)));
            return 0;
        case WM_PAINT:
        {
            CPaintDC dc(this);
            Paint(dc);
            return 0;
        }
        }
        return CWnd::WindowProc(msg, wp, lp);
    }
};
}

TrayMenu::Command TrayMenu::Shortcut(const MSG& msg)
{
    if ((msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) && ::GetKeyState(VK_CONTROL) < 0 &&
        ::GetKeyState(VK_MENU) < 0 && ::GetKeyState(VK_SHIFT) >= 0)
        for (const auto& shortcut : SHORTCUTS)
            if (msg.wParam == shortcut.key)
                return shortcut.command;
    return Command::None;
}

TrayMenu::Command TrayMenu::Show(
    HWND owner,
    POINT screen,
    Command current,
    bool soundEnabled,
    bool flashEnabled,
    bool miniActive,
    bool locked)
{
    const Item items[] = {
        {Command::Online, L"我在线上"},
        {Command::Available, L"Q我吧"},
        {Command::Away, L"离开"},
        {Command::Busy, L"忙碌"},
        {Command::Dnd, L"请勿打扰"},
        {Command::Invisible, L"隐身"},
        {Command::Offline, L"离线"},
        {Command::More, L"更多状态"},
        {Command::Sound, soundEnabled ? L"关闭所有声音" : L"开启所有声音", true},
        {Command::Flash, flashEnabled ? L"关闭头像闪动" : L"开启头像闪动"},
        {Command::Lock, L"锁定", true},
        {Command::Screenshot, L"截图", true},
        {Command::Transfer, L"闪传"},
        {Command::Mini, miniActive ? L"还原窗口" : L"迷你窗"},
        {Command::Open, locked ? L"解锁 Rocket.Chat" : L"打开 Rocket.Chat", !locked},
        {Command::Exit, L"退出", true}};
    std::span<const Item> rows(items);
    if (locked)
        rows = rows.last(2);
    try
    {
        CMenuPopup<Item> popup(rows, current);
        return popup.Track(owner, CRect(screen, screen));
    }
    catch (CException* error)
    {
        error->Delete();
        return Command::None;
    }
}

UINT ToolsMenu::Show(HWND owner, CRect button, std::span<const Item> items)
{
    try
    {
        CMenuPopup<ToolsMenu::Item> popup(items);
        return popup.Track(owner, button);
    }
    catch (CException* error)
    {
        error->Delete();
        return 0;
    }
}
