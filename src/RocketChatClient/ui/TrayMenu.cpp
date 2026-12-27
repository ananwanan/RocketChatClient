#include "pch.h"
#include "TrayMenu.h"
#include "ChatLayout.h"
#include "Theme.h"
#include <algorithm>
#include <array>
#include <gdiplus.h>
#include <span>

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

class CTrayPopup final : public CWnd
{
public:
    CTrayPopup(std::span<const Item> items, Command current) : m_items(items), m_current(current) {}

    Command Track(HWND owner, POINT screen)
    {
        MONITORINFO info{sizeof(info)};
        if (!::GetMonitorInfo(::MonitorFromPoint(screen, MONITOR_DEFAULTTONEAREST), &info))
            return Command::None;
        auto parent = CWnd::FromHandlePermanent(owner);
        if (!parent ||
            !CreateEx(
                WS_EX_TOOLWINDOW | WS_EX_TOPMOST, AfxRegisterWndClass(CS_DROPSHADOW, ::LoadCursor(nullptr, IDC_ARROW)),
                L"Rocket.Chat 托盘菜单", WS_POPUP | WS_CLIPCHILDREN, CRect(screen, CSize(1, 1)), parent, 0))
            return Command::None;
        if (Layout(screen, info.rcWork))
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
    std::span<const Item> m_items;
    Command m_current, m_result = Command::None;
    bool m_done = false;
    int m_dpi = 96, m_hot = -1;
    CFont m_font;

    int Px(int value) const { return ::MulDiv(value, m_dpi, 96); }

    int Count() const { return static_cast<int>(m_items.size()); }

    bool Layout(POINT screen, CRect work)
    {
        constexpr int WIDTH = 182, PAD = 7, ROW = 35, GAP = 16;
        std::array<PopupRow, static_cast<size_t>(Command::Exit)> rows{};
        if (m_items.size() > rows.size())
            return false;
        for (int i = 0; i < Count(); ++i)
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
        for (int i = 0; i < Count(); ++i)
        {
            const auto& item = m_items[i];
            const auto& box = rows[i].box;
            // 保留原生按钮名称和点击语义，绘制时仅接管其外观。
            if (!::CreateWindowEx(
                    0, L"BUTTON", item.text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, Px(box.x), Px(box.y),
                    Px(box.x + box.width) - Px(box.x), Px(box.y + box.height) - Px(box.y), m_hWnd,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(FIRST_BUTTON + i)), AfxGetInstanceHandle(), nullptr))
                return false;
        }
        const int w = Px(WIDTH), h = Px(height);
        const int x = std::clamp<int>(screen.x, work.left, work.right - w);
        const int y = std::clamp<int>(screen.y, work.top, work.bottom - h);
        auto region = ::CreateRoundRectRgn(0, 0, w + 1, h + 1, Px(18), Px(18));
        if (region && !::SetWindowRgn(m_hWnd, region, FALSE))
            ::DeleteObject(region);
        return SetWindowPos(&wndTopMost, x, y, w, h, SWP_SHOWWINDOW) != FALSE;
    }

    void Finish(Command command = Command::None)
    {
        if (m_done)
            return;
        m_done = true;
        m_result = command;
        PostMessage(WM_NULL);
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
        if (const auto action = TrayMenu::Shortcut(*msg); action != Command::None)
        {
            if (!(msg->lParam & (1L << 30)) && std::any_of(m_items.begin(), m_items.end(), [action](const Item& item) {
                    return item.command == action;
                }))
                Finish(action);
            return TRUE;
        }
        if (msg->message == WM_KEYDOWN)
        {
            switch (msg->wParam)
            {
            case VK_HOME:
            case VK_END:
            case VK_UP:
            case VK_DOWN:
            case VK_TAB:
            {
                const auto key = msg->wParam;
                const bool back = key == VK_END || key == VK_UP || (key == VK_TAB && ::GetKeyState(VK_SHIFT) < 0);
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
                if (m_hot >= 0)
                    Finish(m_items[m_hot].command);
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
            if (index < 0 || index >= Count())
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
                Finish(m_items[index].command);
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
        dc.FillSolidRect(r, BACKGROUND);
        if (index == m_hot || (button.itemState & ODS_SELECTED))
            Theme::Round(dc, r, Px(5), RGB(48, 48, 48));
        r.DeflateRect(Px(12), 0);
        if (item.command <= Command::More)
        {
            DrawStatus(
                dc, item.command, r.left + Px(10), r.CenterPoint().y, m_dpi / 96.0f, item.command == m_current,
                r.right - Px(6));
            r.left += Px(30);
        }
        dc.SelectObject(&m_font);
        dc.SetBkMode(TRANSPARENT);
        dc.SetTextColor(RGB(248, 248, 248));
        constexpr UINT FORMAT = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
        dc.DrawText(item.text, -1, r, FORMAT);
        for (const auto& shortcut : SHORTCUTS)
            if (item.command == shortcut.command)
            {
                dc.SetTextColor(RGB(159, 163, 172));
                dc.DrawText(shortcut.text, -1, r, FORMAT | DT_RIGHT);
            }
        dc.RestoreDC(saved);
    }

    void Paint(CDC& dc)
    {
        CRect r;
        GetClientRect(r);
        dc.FillSolidRect(r, RGB(58, 58, 58));
        r.DeflateRect(1, 1);
        Theme::Round(dc, r, Px(9), BACKGROUND);
        for (int i = 0; i < Count(); ++i)
            if (m_items[i].divider)
            {
                CRect box;
                GetDlgItem(FIRST_BUTTON + i)->GetWindowRect(box);
                ScreenToClient(box);
                dc.FillSolidRect(Px(19), box.top - Px(8), r.Width() - 2 * Px(19), 1, RGB(48, 48, 48));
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
                Finish(m_items[LOWORD(wp) - FIRST_BUTTON].command);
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
        CTrayPopup popup(rows, current);
        return popup.Track(owner, screen);
    }
    catch (CException* error)
    {
        error->Delete();
        return Command::None;
    }
}
