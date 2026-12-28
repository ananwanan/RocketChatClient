#include "pch.h"
#include "EmojiPicker.h"
#include "ChatLayout.h"
#include "Emoji.h"
#include "JoyPixels.h"
#include "Theme.h"
#include "resource.h"
#include <algorithm>
#include <d2d1.h>
#include <dwrite.h>
#include <imm.h>
#include <set>
#include <wrl/client.h>

namespace
{
using Theme::ChatPx;

// 空格分隔完整的表情序列，不按 UTF-16 码元切割代理对、变体选择符和组合字符。
struct Category
{
    LPCWSTR title;
    LPCWSTR icon;
    std::wstring_view values;
};

constexpr Category CATEGORIES[] = {
    {L"笑脸与心情", L"🙂",
     L"😀 😃 😄 😁 😆 😅 😂 🤣 😊 😇 🙂 🙃 😉 😌 😍 🥰 😘 😗 😙 😚 😋 😛 😝 😜 🤪 🤨 🧐 🤓 😎 🤩 🥳 😏 😒 😞 😔 😟 😕 "
     L"🙁 ☹️ 😣 😖 😫 😩 🥺 😢 😭 😤 😠 😡 🤬 🤯 😳 🥵 🥶 😱 😨 😰 😥 😓 🤗 🤔 🤭 🤫 🤥 😶 😐 😑 😬 🙄 😯 😦 😧 😮 "
     L"😲 🥱 😴 🤤 😪 😵 🤐 🥴 🤢 🤮 🤧 😷 🤒 🤕 🤑 🤠 😈 👿 👻 💀 👽 🤖 🎃 😺 😸 😹 😻 😼 😽 🙀 😿 😾 🙈 🙉 🙊"},
    {L"手势与人物", L"👍",
     L"👋 🤚 🖐️ ✋ 🖖 👌 ✌️ 🤞 🤟 🤘 🤙 👈 👉 👆 👇 ☝️ 👍 👎 ✊ 👊 🤛 🤜 👏 🙌 👐 🤲 🤝 🙏 ✍️ 💅 💪 👂 👃 👀 👁️ 👅 👄 💋 "
     L"👶 👧 👦 👩 👨 👵 👴 👮 👷 💂 🕵️ 🎅 👼 👸 🤴 🙍 🙎 🙅 🙆 💁 🙋 🙇 🤦 🤷 💃 🕺 🏃 🚶"},
    {L"爱心与符号", L"❤️",
     L"❤️ 🧡 💛 💚 💙 💜 🖤 🤍 🤎 💔 ❣️ 💕 💞 💓 💗 💖 💘 💝 💟 💌 💯 💢 💥 💫 💦 💨 💤 💬 💭 🔥 ✨ ⭐ 🌟 ⚡ ✅ ❌ ❎ ⭕ 🚫 "
     L"⚠️ 🚷 🚭 📵 ❗ ❓ ⁉️ 🔔 🔕 🎵 🎶 💲 ♻️ 🔰 🔴 🟠 🟡 🟢 🔵 🟣 ⚫ ⚪ 🟥 🟧 🟨 🟩 🟦 🟪 🔶 🔷 🔺 🔻"},
    {L"动物与自然", L"🐶",
     L"🐶 🐱 🐭 🐹 🐰 🦊 🐻 🐼 🐨 🐯 🦁 🐮 🐷 🐸 🐵 🐔 🐧 🐦 🐤 🦆 🦅 🦉 🦇 🐺 🐗 🐴 🦄 🐝 🐛 🦋 🐌 🐞 🐜 🐢 🐍 🦎 "
     L"🐙 🦑 🦐 🦀 🐡 🐠 🐟 🐬 🐳 🐋 🦈 🐊 🐘 🐫 🦒 🐎 🐑 🐕 🐈 🐾 🐉 🌵 🎄 🌲 🌳 🌴 🌱 🌿 🍀 🍁 🍂 🍃 🌹 🌷 🌸 🌼 🌻 "
     L"🌞 🌝 🌙 ☀️ 🌤️ ⛅ ☁️ 🌧️ ⛈️ 🌈 ❄️ ⛄ ☔ 💧 🌊"},
    {L"美食与饮品", L"🍔",
     L"🍎 🍏 🍐 🍊 🍋 🍌 🍉 🍇 🍓 🍈 🍒 🍑 🥭 🍍 🥥 🥝 🍅 🥑 🍆 🥕 🌽 🌶️ 🥒 🥦 🍄 🥜 🌰 🍞 🥐 🥖 🥨 🧀 🥚 🍳 🥞 🥓 🍖 "
     L"🍗 🍔 🍟 🍕 🌭 🥪 🌮 🍜 🍝 🍲 🍛 🍣 🍱 🥟 🍙 🍚 🍢 🍡 🍦 🍧 🍨 🍩 🍪 🎂 🍰 🧁 🍫 🍬 🍭 🍮 🍯 🍼 🥛 ☕ 🍵 🍶 🍾 🍷 "
     L"🍸 🍹 🍺 🍻 🥂 🥃 🥤 🥢 🍽️"},
    {L"活动与庆祝", L"🎉",
     L"🎉 🎊 🎈 🎂 🎁 🎀 🎆 🎇 🧨 🎐 🎏 🏮 🧧 🎑 🎃 🎄 🎖️ 🏆 🥇 🥈 🥉 🏅 ⚽ 🏀 🏈 ⚾ 🎾 🏐 🏉 🎱 🏓 🏸 🥅 ⛳ 🎣 🎽 🏂 "
     L"🏄 🏊 🚴 🚵 🤸 🧘 🎪 🎭 🎨 🎬 🎤 🎧 🎼 🎹 🥁 🎷 🎺 🎸 🎻 🎲 🎯 🎳 🎮 🎰 🧩 🃏 🀄 ♟️"},
    {L"旅行与交通", L"🚀",
     L"🚗 🚕 🚙 🚌 🚎 🏎️ 🚓 🚑 🚒 🚐 🚚 🚛 🚜 🚲 🛴 🛵 🏍️ 🚨 🚥 🚦 🚧 ⛽ 🚏 🚇 🚉 🚆 🚄 🚅 🚂 🚃 🚋 🚝 🚞 🚡 🚁 ✈️ 🚀 "
     L"🛸 🛰️ ⛵ 🚤 🚢 ⚓ 🗺️ 🌍 🌏 🌎 🌐 🗻 ⛰️ 🌋 ⛺ 🏕️ 🏖️ 🏝️ 🏠 🏡 🏢 🏥 🏦 🏨 🏫 🏰 🗼 🗽 ⛲ 🎡 🎢 🌅 🌇 🌃 🌉 🌌"},
    {L"物品与工具", L"💡",
     L"⌚ 📱 📞 📟 📠 🔋 🔌 💻 🖥️ 🖨️ ⌨️ 🖱️ 💽 💾 💿 📀 🎥 📷 📸 📹 📺 📻 ⏰ ⌛ ⏳ 🕰️ 💡 🔦 🕯️ 📔 📕 📗 📘 📙 📚 📖 📰 "
     L"📑 🔖 💰 💴 💵 💳 ✉️ 📧 📦 📬 📮 ✏️ 📝 💼 📁 📂 📅 📈 📉 📊 📋 📌 📍 📎 📐 📏 ✂️ 🗑️ 🔒 🔓 🔑 🔨 🔧 🛠️ ⚙️ 🧲 🔬 🔭 "
     L"💊 💉 🛏️ 🚪 🛎️ 🧸 🛍️ 👜 👑 💍 💎 👓 🕶️ 👔 👕 👖 👗 👟 👠 🎩 🎓 🎒"}};

constexpr int TAB_COUNT = 1 + _countof(CATEGORIES);
constexpr int SEARCH_ID = 101;
constexpr int RECENT_MAX = 22;
constexpr std::wstring_view COMMON = L"😊 😂 🤣 😅 😍 😘 😎 🤔 🤗 🙃 😭 👍 👋 🙏 👏 💪 ❤️ 🌹 🎉 🔥 ✨ 🚀";

// 再点一次工具栏按钮时，先激活主窗口以收起面板，避免随后 BN_CLICKED 把它重新打开。
LRESULT CALLBACK EmojiButton(HWND button, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR popup)
{
    if (msg == WM_NCDESTROY)
        ::RemoveWindowSubclass(button, EmojiButton, id);
    if (msg == WM_MOUSEACTIVATE && HIWORD(lp) == WM_LBUTTONDOWN && ::IsWindowVisible(reinterpret_cast<HWND>(popup)))
        return MA_ACTIVATEANDEAT;
    return ::DefSubclassProc(button, msg, wp, lp);
}
}

void CEmojiPicker::Open(CWnd& owner, CWnd& button, Callback insert)
{
    if (m_hWnd && IsWindowVisible())
        return Close();
    if (!m_hWnd)
    {
        if (!CreateEx(
                WS_EX_TOOLWINDOW, AfxRegisterWndClass(CS_DROPSHADOW, ::LoadCursor(nullptr, IDC_ARROW)), L"选择表情",
                WS_POPUP | WS_CLIPCHILDREN, CRect(0, 0, 0, 0), &owner, 0))
            return;
        if (!m_search.Create(WS_CHILD | ES_AUTOHSCROLL, CRect(0, 0, 0, 0), this, SEARCH_ID))
        {
            DestroyWindow();
            return;
        }
        m_search.LimitText(128);
        m_search.SetCueBanner(L"搜索表情或 JoyPixels 短码，如 smile", TRUE);
        if (m_hint.Create(this, TTS_ALWAYSTIP | TTS_NOPREFIX))
            m_hint.SetDelayTime(TTDT_INITIAL, 400);
        ::SetWindowSubclass(button.m_hWnd, EmojiButton, 1, reinterpret_cast<DWORD_PTR>(m_hWnd));
    }
    m_labelFont.DeleteObject();
    LOGFONT font{};
    if (auto body = Theme::GetBodyFont())
        body->GetLogFont(&font);
    font.lfHeight = -ChatPx(13);
    m_labelFont.CreateFontIndirect(&font);
    m_search.SetFont(&m_labelFont);
    CRect anchor;
    button.GetWindowRect(anchor);
    MONITORINFO info{sizeof(info)};
    if (!::GetMonitorInfo(::MonitorFromRect(anchor, MONITOR_DEFAULTTONEAREST), &info))
        return;
    const CRect work(info.rcWork);
    m_step = ChatPx(42);
    const int pad = ChatPx(14);
    const int bar = ::GetSystemMetricsForDpi(SM_CXVSCROLL, ::GetDpiForWindow(m_hWnd));
    m_columns = std::clamp((work.Width() - 2 * pad - bar) / m_step, 1, 11);
    const int width = m_step * m_columns + 2 * pad + bar;
    const int above = anchor.top - work.top - 3, below = work.bottom - anchor.bottom - 3;
    const bool up = above >= ChatPx(220) || above >= below;
    const int height = (std::min)(ChatPx(374), up ? above : below);
    if (height < ChatPx(120))
        return;
    const int x = std::clamp<int>(anchor.left - pad, work.left, (std::max<int>)(work.left, work.right - width));
    const int y = up ? anchor.top - 3 - height : anchor.bottom + 3;
    m_tabs.SetRect(1, height - ChatPx(51), width - 1, height - 1);
    m_content.SetRect(pad, ChatPx(6), pad + m_columns * m_step, m_tabs.top - 1);
    m_insert = std::move(insert);
    m_wheel = 0;
    m_fallback = false;
    Theme::ApplyScroll(m_hWnd);
    SetWindowPos(&wndTop, x, y, width, height, SWP_NOACTIVATE);
    const auto region = ::CreateRoundRectRgn(0, 0, width + 1, height + 1, ChatPx(16), ChatPx(16));
    if (region && !::SetWindowRgn(m_hWnd, region, FALSE))
        ::DeleteObject(region);
    Search(false);
    if (!m_insert)
        return;
    ShowWindow(SW_SHOW);
    SetFocus();
}

void CEmojiPicker::Close()
{
    m_insert = {};
    if (m_hWnd && IsWindowVisible())
    {
        if (::GetCapture() == m_hWnd)
            SendMessage(WM_CANCELMODE);
        if (m_hint.GetSafeHwnd())
            m_hint.Pop();
        ShowWindow(SW_HIDE);
    }
}

void CEmojiPicker::Search(bool show)
{
    if (show)
        m_search.ShowWindow(SW_SHOWNA);
    else
    {
        if (IsWindowVisible())
            SetFocus();
        m_search.ShowWindow(SW_HIDE);
        m_search.SetWindowText(L"");
    }
    LayoutGrid();
    if (show)
        m_search.SetFocus();
}

void CEmojiPicker::LayoutGrid()
{
    CString filter;
    m_search.GetWindowText(filter);
    filter.Trim(L" :");
    filter.MakeLower();
    const std::wstring_view query(filter.GetString());
    m_cells.clear();
    m_sections.clear();
    auto add = [&](std::wstring_view symbol) {
        m_cells.push_back({symbol, CRect(0, 0, 0, 0)});
        ++m_sections.back().count;
    };
    auto group = [&](std::wstring_view symbols) {
        while (!symbols.empty())
        {
            auto end = symbols.find(L' ');
            add(symbols.substr(0, end));
            if (end == symbols.npos)
                break;
            symbols.remove_prefix(end + 1);
        }
    };
    if (!query.empty())
    {
        m_sections.push_back({L"搜索结果"});
        std::set<std::wstring_view> seen;
        // 让短码的精确匹配始终是回车选中的第一项。
        for (auto [name, symbol] : Emoji::Aliases())
            if (name == query || symbol == query)
            {
                add(symbol);
                seen.insert(symbol);
                break;
            }
        for (auto [name, symbol] : Emoji::Aliases())
            if (name.find(query) != name.npos && seen.insert(symbol).second)
                add(symbol);
        for (const auto& category : CATEGORIES)
            if (std::wstring_view(category.title).find(query) != query.npos)
                group(category.values);
        if (m_cells.empty())
            m_sections.front().title = L"没有找到表情，试试英文短码或分类名称";
    }
    else
    {
        m_sections.push_back({m_recent.empty() ? L"常用表情" : L"最近表情"});
        if (m_recent.empty())
            group(COMMON);
        else
            for (auto symbol : m_recent)
                add(symbol);
        for (const auto& category : CATEGORIES)
        {
            m_sections.push_back({category.title});
            group(category.values);
        }
    }
    const int label = ChatPx(28);
    PopupRow groups[TAB_COUNT]{};
    const int count = static_cast<int>(m_sections.size());
    for (int i = 0; i < count; ++i)
    {
        const int lines = (m_sections[i].count + m_columns - 1) / m_columns;
        groups[i] = {label + lines * m_step, i ? ChatPx(8) : 0};
    }
    const int width = m_columns * m_step;
    const int height = ArrangePopupRows(width, 0, groups, count);
    if (!height)
        return Close();
    // 原生非客户区滚动条负责显隐、拖动、捕获及范围约束，搜索结果减少后重新居中。
    SCROLLINFO info{sizeof(info),           SIF_RANGE | SIF_PAGE | SIF_POS,        0,
                    height + ChatPx(7) - 1, static_cast<UINT>(m_content.Height()), 0};
    SetScrollInfo(SB_VERT, &info);
    CRect client;
    GetClientRect(client);
    m_content.MoveToX((client.Width() - width) / 2);
    m_tabs.right = client.right - 1;
    if (m_search.IsWindowVisible())
    {
        const int h = ChatPx(19);
        m_search.SetWindowPos(
            &wndTop, m_tabs.left + ChatPx(43), m_tabs.CenterPoint().y - h / 2, m_tabs.Width() - ChatPx(86), h,
            SWP_NOACTIVATE);
    }
    int cell = 0;
    for (int i = 0; i < count; ++i)
    {
        const auto& box = groups[i].box;
        m_sections[i].top = box.y;
        for (int j = 0; j < m_sections[i].count; ++j)
        {
            const int x = m_content.left + j % m_columns * m_step;
            const int y = box.y + label + j / m_columns * m_step;
            m_cells[cell++].box.SetRect(x, y, x + m_step, y + m_step);
        }
    }
    m_hotTab = -1;
    Scroll(0);
    if (!query.empty() && !m_cells.empty())
    {
        m_hot = 0;
        UpdateHint();
    }
}

void CEmojiPicker::Scroll(int offset)
{
    SetScrollPos(SB_VERT, offset);
    m_offset = GetScrollPos(SB_VERT);
    m_hot = -1;
    if (m_hint.GetSafeHwnd())
        m_hint.DelTool(this, 1);
    Invalidate(FALSE);
}

int CEmojiPicker::CellAt(CPoint pt) const
{
    if (!m_content.PtInRect(pt))
        return -1;
    pt.y += m_offset - m_content.top;
    for (int i = 0; i < static_cast<int>(m_cells.size()); ++i)
        if (m_cells[i].box.PtInRect(pt))
            return i;
    return -1;
}

int CEmojiPicker::TabAt(CPoint pt) const
{
    return m_tabs.PtInRect(pt) ? (pt.x - m_tabs.left) * TAB_COUNT / m_tabs.Width() : -1;
}

void CEmojiPicker::Pick(int index)
{
    if (!m_insert || index < 0 || index >= static_cast<int>(m_cells.size()))
        return;
    const auto symbol = m_cells[index].symbol;
    std::erase(m_recent, symbol);
    m_recent.insert(m_recent.begin(), symbol);
    if (m_recent.size() > RECENT_MAX)
        m_recent.pop_back();
    auto insert = std::move(m_insert);
    Close();
    insert(std::wstring(symbol));
}

BOOL CEmojiPicker::PreTranslateMessage(MSG* msg)
{
    if (msg->message != WM_KEYDOWN)
        return CWnd::PreTranslateMessage(msg);
    const auto key = msg->wParam;
    const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (msg->hwnd == m_search.m_hWnd)
    {
        HIMC context = ::ImmGetContext(msg->hwnd);
        const bool composing = context && ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0) > 0;
        if (context)
            ::ImmReleaseContext(msg->hwnd, context);
        if (composing)
            return FALSE;
        if (ctrl && key == 'A')
        {
            m_search.SetSel(0, -1);
            return TRUE;
        }
        if (key == VK_LEFT || key == VK_RIGHT || key == VK_HOME || key == VK_END)
            return FALSE;
    }
    if (key == VK_ESCAPE)
    {
        auto owner = GetOwner();
        Close();
        if (owner && owner->IsWindowVisible())
            if (auto edit = owner->GetDlgItem(IDC_COMPOSE); edit && edit->IsWindowEnabled())
                edit->SetFocus();
    }
    else if (key == VK_RETURN || (key == VK_SPACE && msg->hwnd == m_hWnd))
    {
        int first = 0;
        while (first < static_cast<int>(m_cells.size()) && m_cells[first].box.top < m_offset)
            ++first;
        Pick(m_hot < 0 ? first : m_hot);
    }
    else if (key == VK_TAB)
        Search(!m_search.IsWindowVisible());
    else if (ctrl && key == 'F')
        Search(true);
    else if (key == VK_PRIOR || key == VK_NEXT)
        SendMessage(WM_VSCROLL, key == VK_PRIOR ? SB_PAGEUP : SB_PAGEDOWN);
    else if (key == VK_UP || key == VK_DOWN || key == VK_LEFT || key == VK_RIGHT || key == VK_HOME || key == VK_END)
    {
        if (m_cells.empty())
            return TRUE;
        const int last = static_cast<int>(m_cells.size()) - 1;
        const int dx = key == VK_LEFT ? -1 : key == VK_RIGHT ? 1 : 0;
        const int dy = key == VK_UP ? -1 : key == VK_DOWN ? 1 : 0;
        int next = std::clamp(m_hot + dx + dy * m_columns, 0, last);
        if (m_hot < 0)
        {
            next = 0;
            while (next < last && m_cells[next].box.top < m_offset)
                ++next;
        }
        if (key == VK_HOME || key == VK_END)
            next = key == VK_HOME ? 0 : last;
        const auto& rect = m_cells[next].box;
        Scroll(std::clamp<int>(m_offset, rect.bottom - m_content.Height(), rect.top));
        m_hot = next;
        UpdateHint();
    }
    else
        return CWnd::PreTranslateMessage(msg);
    return TRUE;
}

LRESULT CEmojiPicker::WindowProc(UINT msg, WPARAM wp, LPARAM lp)
{
    const CPoint pt(lp);
    switch (msg)
    {
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE)
            Close();
        break;
    case WM_CLOSE:
        Close();
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == SEARCH_ID && HIWORD(wp) == EN_CHANGE && m_search.IsWindowVisible())
            LayoutGrid();
        return 0;
    case WM_CTLCOLOREDIT:
        return reinterpret_cast<LRESULT>(Theme::ControlColor(
            CDC::FromHandle(reinterpret_cast<HDC>(wp)), CTLCOLOR_EDIT,
            reinterpret_cast<HBRUSH>(CWnd::WindowProc(msg, wp, lp))));
    case WM_MOUSEWHEEL:
        m_wheel += GET_WHEEL_DELTA_WPARAM(wp);
        Scroll(m_offset - m_wheel / WHEEL_DELTA * m_step * 2);
        m_wheel %= WHEEL_DELTA;
        return 0;
    case WM_VSCROLL:
    {
        SCROLLINFO info{sizeof(info)};
        if (!GetScrollInfo(SB_VERT, &info, SIF_ALL))
            return 0;
        switch (LOWORD(wp))
        {
        case SB_TOP:
            Scroll(info.nMin);
            break;
        case SB_BOTTOM:
            Scroll(info.nMax);
            break;
        case SB_LINEUP:
            Scroll(info.nPos - m_step);
            break;
        case SB_LINEDOWN:
            Scroll(info.nPos + m_step);
            break;
        case SB_PAGEUP:
            Scroll(info.nPos - m_content.Height());
            break;
        case SB_PAGEDOWN:
            Scroll(info.nPos + m_content.Height());
            break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION:
            Scroll(info.nTrackPos);
            break;
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
    {
        const int tab = TabAt(pt);
        if (tab < 0)
            Pick(CellAt(pt));
        else if (m_search.IsWindowVisible())
        {
            if (tab == TAB_COUNT - 1)
                Search(false);
            else
                m_search.SetFocus();
        }
        else if (tab == 0)
            Search(true);
        else
            Scroll(tab == 1 ? 0 : m_sections[tab].top);
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, m_hWnd};
        ::TrackMouseEvent(&track);
        const int hot = CellAt(pt), tab = TabAt(pt);
        if (hot != m_hot || tab != m_hotTab)
        {
            m_hot = hot;
            m_hotTab = tab;
            UpdateHint();
            Invalidate(FALSE);
        }
        if (m_hint.GetSafeHwnd())
        {
            auto event = *GetCurrentMessage();
            m_hint.RelayEvent(&event);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        m_hot = m_hotTab = -1;
        UpdateHint();
        Invalidate(FALSE);
        return 0;
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT:
        Paint();
        return 0;
    }
    return CWnd::WindowProc(msg, wp, lp);
}

void CEmojiPicker::Paint()
{
    CPaintDC screen(this);
    CRect r;
    GetClientRect(r);
    if (r.IsRectEmpty() || !m_step)
        return;
    CDC dc;
    CBitmap frame;
    if (!dc.CreateCompatibleDC(&screen) || !frame.CreateCompatibleBitmap(&screen, r.Width(), r.Height()))
        return;
    auto bitmap = dc.SelectObject(&frame);
    const int saved = dc.SaveDC();
    const bool search = m_search.IsWindowVisible();
    const auto bg = Theme::Dark ? Theme::Surface : Theme::Panel;
    const auto border = Theme::Dark ? RGB(78, 78, 78) : Theme::Border;
    const int offset = m_content.top - m_offset;
    int active = 1;
    const int limit = GetScrollLimit(SB_VERT);
    for (int i = 2; i < static_cast<int>(m_sections.size()); ++i)
        if (m_offset >= m_sections[i].top || m_offset == limit)
            active = i;
    const auto tabBox = [&](int i) {
        const int x = m_tabs.left + m_tabs.Width() * (2 * i + 1) / (2 * TAB_COUNT);
        const int y = m_tabs.CenterPoint().y;
        return CRect(x - m_step / 2, y - m_step / 2, x + m_step / 2, y + m_step / 2);
    };

    // 一次绑定和提交所有可见字形，避免滚动时给每个表情单独创建绘制目标。
    using Microsoft::WRL::ComPtr;
    static ComPtr<ID2D1Factory> factory;
    static ComPtr<IDWriteFactory> write;
    static ComPtr<ID2D1DCRenderTarget> target;
    if (!factory)
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf());
    if (!write)
        DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(write.GetAddressOf()));
    if (factory && !target)
    {
        auto props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.f, 96.f);
        factory->CreateDCRenderTarget(&props, &target);
    }
    const auto color = [](COLORREF rgb) {
        return D2D1::ColorF(GetRValue(rgb) / 255.f, GetGValue(rgb) / 255.f, GetBValue(rgb) / 255.f);
    };
    const auto bounds = [](const CRect& box) {
        return D2D1::RectF(float(box.left), float(box.top), float(box.right), float(box.bottom));
    };
    ComPtr<IDWriteTextFormat> format;
    ComPtr<ID2D1SolidColorBrush> ink;
    const bool direct =
        !m_fallback && target && write && SUCCEEDED(target->BindDC(dc, r)) &&
        SUCCEEDED(target->CreateSolidColorBrush(color(Theme::Ink), &ink)) &&
        SUCCEEDED(write->CreateTextFormat(
            L"Segoe UI Emoji", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            float(ChatPx(25)), L"zh-CN", &format));
    if (direct)
    {
        format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        target->BeginDraw();
        target->Clear(color(bg));
        target->PushAxisAlignedClip(bounds(m_content), D2D1_ANTIALIAS_MODE_ALIASED);
    }
    else
        dc.FillSolidRect(r, bg);
    CFont fallback;
    if (!direct)
    {
        fallback.CreateFont(
            -ChatPx(25), 0, 0, 0, FW_NORMAL, FALSE, FALSE, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
            L"Segoe UI Emoji");
        dc.SelectObject(&fallback);
        dc.SetTextColor(Theme::Ink);
    }
    dc.SetBkMode(TRANSPARENT);
    auto symbol = [&](std::wstring_view text, CRect box, bool hot) {
        box.DeflateRect(1, 1);
        if (direct)
        {
            const auto area = bounds(box);
            if (hot)
            {
                ink->SetColor(color(Theme::Selected));
                target->FillRoundedRectangle(D2D1::RoundedRect(area, 8.f, 8.f), ink.Get());
                ink->SetColor(color(Theme::Ink));
            }
            if (JoyPixels::Draw(target.Get(), text, area, float(ChatPx(27))))
                return;
            target->DrawText(
                text.data(), static_cast<UINT32>(text.size()), format.Get(), area, ink.Get(),
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        else
        {
            if (hot)
                Theme::Round(dc, box, 8, Theme::Selected);
            dc.DrawText(text.data(), static_cast<int>(text.size()), box, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        }
    };
    const auto clip = dc.SaveDC();
    dc.IntersectClipRect(m_content);
    for (int i = 0; i < static_cast<int>(m_cells.size()); ++i)
    {
        auto box = m_cells[i].box;
        box.OffsetRect(0, offset);
        if (box.top >= m_content.bottom)
            break;
        if (box.bottom > m_content.top)
            symbol(m_cells[i].symbol, box, i == m_hot);
    }
    dc.RestoreDC(clip);
    if (direct)
        target->PopAxisAlignedClip();
    if (!search)
        for (int i = 1; i < TAB_COUNT; ++i)
            symbol(CATEGORIES[i - 1].icon, tabBox(i), active == i || m_hotTab == i);
    if (direct && FAILED(target->EndDraw()))
    {
        target.Reset();
        m_fallback = true;
        Invalidate(FALSE);
        dc.RestoreDC(saved);
        dc.SelectObject(bitmap);
        return;
    }
    dc.SelectObject(&m_labelFont);
    dc.SetTextColor(Theme::Secondary);
    const auto clipTitles = dc.SaveDC();
    dc.IntersectClipRect(m_content);
    for (const auto& s : m_sections)
    {
        const int y = s.top + offset;
        CRect line(m_content.left + 2, y, m_content.right, y + ChatPx(28));
        dc.DrawText(s.title, line, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }
    dc.RestoreDC(clipTitles);
    dc.FillSolidRect(1, m_tabs.top, m_tabs.Width(), 1, Theme::Border);
    if (search)
    {
        auto box = m_tabs;
        box.DeflateRect(ChatPx(9), ChatPx(8));
        Theme::Round(dc, box, 8, Theme::Dark ? Theme::Panel : Theme::Surface);
        auto clear = tabBox(TAB_COUNT - 1);
        clear.DeflateRect(ChatPx(12), ChatPx(12));
        Theme::Symbol(dc, clear, IDC_CLEAR_FILTER, Theme::Secondary);
    }
    auto lens = tabBox(0);
    if (!search && m_hotTab == 0)
        Theme::Round(dc, lens, 8, Theme::Selected);
    lens.DeflateRect(ChatPx(11), ChatPx(11));
    Theme::Symbol(dc, lens, IDC_FILTER, Theme::Secondary);
    dc.Draw3dRect(r, border, border);
    screen.BitBlt(0, 0, r.Width(), r.Height(), &dc, 0, 0, SRCCOPY);
    dc.RestoreDC(saved);
    dc.SelectObject(bitmap);
}

void CEmojiPicker::UpdateHint()
{
    if (!m_hint.GetSafeHwnd())
        return;
    m_hint.DelTool(this, 1);
    CString text;
    CRect bounds = m_tabs;
    if (m_hot >= 0)
    {
        const auto& cell = m_cells[m_hot];
        bounds = cell.box;
        bounds.OffsetRect(0, m_content.top - m_offset);
        bounds &= m_content;
        for (auto [name, symbol] : Emoji::Aliases())
            if (symbol == cell.symbol)
            {
                text.Format(L":%.*s:", static_cast<int>(name.size()), name.data());
                break;
            }
    }
    else if (m_hotTab >= 0 && !m_search.IsWindowVisible())
        text = m_hotTab == 0 ? L"搜索表情  Ctrl+F" : CATEGORIES[m_hotTab - 1].title;
    if (!text.IsEmpty())
        m_hint.AddTool(this, text, &bounds, 1);
}
