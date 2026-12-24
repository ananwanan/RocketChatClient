#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include "app/Desktop.h"
#include "core/util/CConfig.h"
#include <algorithm>
#include <imm.h>
#include <shellapi.h>
#include <chrono>
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "shell32.lib")

namespace
{
constexpr UINT WorkMessage = WM_APP + 0x250;
constexpr UINT_PTR ClockId = 31;

std::wstring Trim(std::wstring text)
{
    const auto first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}


bool CopyText(HWND owner, const std::wstring& text)
{
    if (text.empty() || !::OpenClipboard(owner)) return false;
    bool ok = false;
    const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL block = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (auto ptr = block ? GlobalLock(block) : nullptr)
    {
        memcpy(ptr, text.c_str(), bytes);
        GlobalUnlock(block);
        if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, block)) ok = true;
    }
    if (!ok && block) GlobalFree(block);
    CloseClipboard();
    return ok;
}
}

CMainDlg::CMainDlg(Api* api, CWnd* parent) : CDialogEx(IDD, parent), m_api(api) {}

void CMainDlg::DoDataExchange(CDataExchange* dx)
{
    CDialogEx::DoDataExchange(dx);
    DDX_Control(dx, IDC_CHANNEL_LIST, m_list);
}

BEGIN_MESSAGE_MAP(CMainDlg, CDialogEx)
    ON_MESSAGE(WorkMessage, &CMainDlg::OnWork)
    ON_NOTIFY(LVN_ITEMCHANGING, IDC_CHANNEL_LIST, &CMainDlg::OnChanging)
    ON_NOTIFY(LVN_ITEMCHANGED, IDC_CHANNEL_LIST, &CMainDlg::OnChannelChanged)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_CHANNEL_LIST, &CMainDlg::OnDrawChannel)
    ON_CONTROL_RANGE(BN_CLICKED, IDC_DIRECT, IDC_LOCAL_SEARCH, &CMainDlg::OnButton)
    ON_EN_CHANGE(IDC_FILTER, &CMainDlg::OnFilter)
    ON_WM_TIMER()
    ON_WM_GETMINMAXINFO()
    ON_WM_SIZE()
    ON_WM_CTLCOLOR()
    ON_WM_DROPFILES()
    ON_WM_CONTEXTMENU()
    ON_WM_DESTROY()
END_MESSAGE_MAP()

void CMainDlg::Mailbox::Post(Task task)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!hwnd) return;
    bool wake = queue.empty();
    queue.emplace_back(std::move(task));
    if (wake) ::PostMessage(hwnd, WorkMessage, 0, 0);
}

LRESULT CMainDlg::OnWork(WPARAM, LPARAM)
{
    std::deque<Task> tasks;
    {
        std::lock_guard<std::mutex> lock(m_box->mutex);
        tasks.swap(m_box->queue);
    }
    for (auto& task : tasks)
    {
        if (m_closing || !m_ready) break;
        try { task(*this); }
        catch (CException* error) { error->Delete(); Status(L"界面更新失败", true); }
        catch (...) { Status(L"无法处理服务器返回的数据", true); }
    }
    return 0;
}

BOOL CMainDlg::OnInitDialog()
{
    CDialogEx::OnInitDialog();
    m_box->hwnd = m_hWnd;
    auto icon = AfxGetApp()->LoadIcon(IDR_MAINFRAME);
    SetIcon(icon, TRUE);
    SetIcon(icon, FALSE);
    m_view.CreateEx(WS_EX_CLIENTEDGE, AfxRegisterWndClass(CS_DBLCLKS, ::LoadCursor(nullptr, IDC_ARROW)),
        L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | WS_CLIPSIBLINGS,
        CRect(0, 0, 10, 10), this, IDC_MESSAGE_LIST);
    m_view.SetFont(GetFont());
    m_view.SetEmptyHint(L"选择左侧会话，或输入用户名发起私聊");
    m_view.SetLoadMoreCallback([this] { HistoryPage(true); });
    if (m_spacing.Create(1, 30, ILC_COLOR32, 1, 1)) m_list.SetImageList(&m_spacing, LVSIL_SMALL);
    SendDlgItemMessage(IDC_FILTER, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"筛选会话或输入用户名"));
    SendDlgItemMessage(IDC_SEARCH_TERM, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"在当前会话搜索"));
    SendDlgItemMessage(IDC_COMPOSE, EM_SETLIMITTEXT, 65535);
    const auto settings = CConfig::Instance().GetSettings();
    m_pollSec = settings.messagePollIntervalSec;
    m_refreshSec = settings.unreadPollIntervalSec;
    const auto session = m_api->GetSession();
    SendDlgItemMessage(IDC_SEARCH_TERM, EM_SETLIMITTEXT, 512);
    m_store.Start(session.serverUrl, session.userId, Bind([](CMainDlg& ui, const HistoryStore::Result& result) {
        ui.m_persistent = result.persistent;
        ui.m_canPersist = result.canPersist;
        ui.m_cacheBusy = false;
        if (!result.success) ui.Status(L"本地历史初始化失败，在线会话仍可用", true);
        ui.Controls();
    }));
    m_self.userId = session.userId;
    m_self.username = session.username;
    m_view.SetSelfUserId(session.userId);
    m_ready = true;
    CRect area;
    SystemParametersInfo(SPI_GETWORKAREA, 0, &area, 0);
    SetWindowPos(nullptr, 0, 0, (std::min)(1090, area.Width()), (std::min)(735, area.Height()),
                 SWP_NOMOVE | SWP_NOZORDER);
    Layout();
    CenterWindow();
    DragAcceptFiles(TRUE);
    SetWindowText(Utf8ToWide("Rocket.Chat  ·  " + session.username + "  @  " + session.serverUrl).c_str());
    Set(IDC_CONNECTION, L"正在连接实时服务…");
    Controls();
    Status(L"正在同步会话…");
    m_api->GetMe(Bind([](CMainDlg& ui, const MeOutcome& me) {
        if (ui.Invalid(me.sessionInvalid) || me.status != MeStatus::Success) return;
        if (!me.user.userId.empty()) ui.m_self = me.user;
        ui.SetWindowText(Utf8ToWide("Rocket.Chat  ·  " + ui.m_self.displayName + "  @  " +
                                    ui.m_api->GetServerUrl()).c_str());
    }));
    m_ddp.Start(session, Bind([](CMainDlg& ui, const Event& event) { ui.Receive(event); }));
    Refresh();
    SetTimer(ClockId, 250, nullptr);
    return TRUE;
}

void CMainDlg::OnDestroy()
{
    m_closing = true;
    if (AfxGetApp()->m_pMainWnd == this) AfxGetApp()->m_pMainWnd = nullptr;
    m_ready = false;
    KillTimer(ClockId);
    {
        std::lock_guard<std::mutex> lock(m_box->mutex);
        m_box->hwnd = nullptr;
        m_box->queue.clear();
    }
    m_store.Stop();
    m_ddp.Stop();
    m_files.Stop();
    m_images.Stop();
    if (m_list.GetSafeHwnd()) m_list.SetImageList(nullptr, LVSIL_SMALL);
    CDialogEx::OnDestroy();
}

void CMainDlg::OnGetMinMaxInfo(MINMAXINFO* info)
{
    CDialogEx::OnGetMinMaxInfo(info);
    info->ptMinTrackSize.x = 820;
    info->ptMinTrackSize.y = 500;
}

void CMainDlg::OnSize(UINT type, int cx, int cy)
{
    CDialogEx::OnSize(type, cx, cy);
    if (m_ready && type != SIZE_MINIMIZED) Layout();
}

void CMainDlg::Layout()
{
    CRect rc;
    GetClientRect(&rc);
    const int w = rc.Width(), h = rc.Height();
    if (w < 550 || h < 300) return;
    const int left = std::clamp(w / 4, 228, 310), x = left + 24, right = w - 12;
    const int bottom = h - 42;
    auto place = [this](int id, int l, int t, int width, int height) {
        if (auto wnd = GetDlgItem(id)) wnd->MoveWindow(l, t, (std::max)(width, 1), height);
    };
    place(IDC_FILTER, 12, 12, left - 77, 29);
    place(IDC_DIRECT, left - 58, 12, 70, 29);
    place(IDC_CHANNEL_LIST, 12, 49, left, bottom - 87);
    CRect list;
    m_list.GetClientRect(&list);
    m_list.SetColumnWidth(0, (std::max)(1, list.Width() - 1));
    place(IDC_SERVER, 12, bottom - 30, left / 2 - 3, 30);
    place(IDC_CATALOG, 16 + left / 2, bottom - 30, left / 2 - 4, 30);
    const int searchWidth = std::clamp((right - x) / 4, 116, 225);
    place(IDC_CURRENT_CHANNEL, x, 17, right - x - 246 - searchWidth, 23);
    place(IDC_SEARCH_TERM, right - 240 - searchWidth, 12, searchWidth, 29);
    place(IDC_SEARCH, right - 234, 12, 54, 29);
    place(IDC_LOCAL_SEARCH, right - 174, 12, 54, 29);
    place(IDC_NEXT_PAGE, right - 114, 12, 54, 29);
    place(IDC_RETURN_CHAT, right - 54, 12, 54, 29);
    place(IDC_MESSAGE_LIST, x, 49, right - x, bottom - 185);
    place(IDC_MODE, x, bottom - 123, right - x - 164, 22);
    place(IDC_CANCEL_MODE, right - 158, bottom - 130, 62, 28);
    place(IDC_LATEST, right - 90, bottom - 130, 90, 28);
    place(IDC_COMPOSE, x, bottom - 96, right - x - 90, 96);
    place(IDC_ATTACH, right - 82, bottom - 96, 82, 28);
    place(IDC_RETRY, right - 82, bottom - 63, 82, 28);
    place(IDC_SEND, right - 82, bottom - 30, 82, 30);
    place(IDC_CONNECTION, 14, h - 30, left - 2, 21);
    place(IDC_MAIN_STATUS, x, h - 30, right - x - 86, 21);
    place(IDC_DIAGNOSTICS, right - 76, h - 36, 76, 29);
}

void CMainDlg::Set(int id, const std::wstring& value) { SetDlgItemText(id, value.c_str()); }
std::wstring CMainDlg::Text(int id) const
{
    CString value;
    GetDlgItemText(id, value);
    return std::wstring(value.GetString(), value.GetLength());
}

void CMainDlg::Status(const std::wstring& text, bool error)
{
    m_error = error;
    Set(IDC_MAIN_STATUS, text);
}

HBRUSH CMainDlg::OnCtlColor(CDC* dc, CWnd* wnd, UINT type)
{
    auto brush = CDialogEx::OnCtlColor(dc, wnd, type);
    if (wnd && type == CTLCOLOR_STATIC)
    {
        auto id = wnd->GetDlgCtrlID();
        if (id == IDC_MAIN_STATUS) dc->SetTextColor(m_error ? RGB(183, 45, 49) : RGB(67, 85, 106));
        if (id == IDC_CONNECTION) dc->SetTextColor(m_live ? RGB(8, 110, 76) : RGB(142, 86, 10));
        if (id == IDC_CURRENT_CHANNEL) dc->SetTextColor(RGB(22, 59, 94));
    }
    return brush;
}

bool CMainDlg::Invalid(bool invalid)
{
    if (invalid && !m_closing) { m_closing = true; EndDialog(ID_SESSION_INVALID); }
    return invalid || m_closing;
}

bool CMainDlg::Focused() const { return !IsIconic() && ::GetForegroundWindow() == m_hWnd; }

void CMainDlg::OnTimer(UINT_PTR id)
{
    if (id != ClockId || m_closing || !m_ready) return;
    OnWork(0, 0);
    if (m_closing) return;
    const auto now = GetTickCount64();
    m_ddp.Select(m_api->GetSession(), m_room.roomId);
    if (now >= m_nextRefresh) Refresh();
    if (now >= m_nextPoll) Poll();
    if (!m_refreshing && now >= m_nextProfile)
    {
        m_view.RefreshDate();
        m_nextProfile = now + 1400;
        const int first = (std::max)(0, m_list.GetTopIndex());
        for (int i = first; i < first + m_list.GetCountPerPage() + 1; ++i)
        {
            Channel c;
            if (m_list.GetChannelAtRow(i, &c) && c.type == Channel::TYPE_DIRECT &&
                m_profileDue[c.roomId] <= now)
            {
                Profile(c);
                break;
            }
        }
    }
    if (!m_search && m_view.AtEnd() && m_unseen) { m_unseen = 0; Controls(); }
    ReadIfVisible();
}

void CMainDlg::Refresh()
{
    if (m_refreshing) return;
    m_refreshing = true;
    m_nextRefresh = GetTickCount64() + m_refreshSec * 1000ULL;
    m_api->GetInbox(Bind([](CMainDlg& ui, const ChannelListOutcome& out) {
        ui.m_refreshing = false;
        if (ui.Invalid(out.sessionInvalid)) return;
        if (!out.success)
        {
            ui.Status(L"会话同步失败，将自动重试。按 F5 立即刷新。", true);
            ui.m_nextRefresh = GetTickCount64() + 5000;
            return;
        }
        if (ui.m_hasInbox && !ui.Focused() && !ui.m_live)
        {
            for (auto& c : out.channels)
            {
                if (!c.unreadCount || c.muted || c.roomId == ui.m_room.roomId) continue;
                auto old = std::find_if(ui.m_rooms.begin(), ui.m_rooms.end(),
                    [&](const Channel& item) { return c.roomId == item.roomId; });
                if (old != ui.m_rooms.end() && old->unreadCount < c.unreadCount)
                    ui.Alert("", CChannelListCtrl::FormatName(c), L"收到新消息");
            }
        }
        if (out.completeSubscriptions)
        {
            std::vector<std::string> allowed;
            for (const auto& c : out.channels)
                if (c.subscribed && !c.encrypted) allowed.push_back(c.roomId);
            std::sort(allowed.begin(), allowed.end());
            if (!ui.m_checkedSubscriptions || allowed != ui.m_authorized)
            {
                ui.m_checkedSubscriptions = true;
                ui.m_authorized = allowed;
                ui.m_store.KeepRooms(std::move(allowed));
            }
        }
        ui.m_rooms = out.channels;
        ui.m_hasInbox = true;
        auto current = std::find_if(ui.m_rooms.begin(), ui.m_rooms.end(),
            [&](const Channel& c) { return c.roomId == ui.m_room.roomId; });
        if (current != ui.m_rooms.end())
        {
            const bool wasSubscribed = ui.m_room.subscribed;
            // A rooms-only fallback has no membership information. Do not treat a
            // transient failure of subscriptions.get as a confirmed revocation.
            if (!out.completeSubscriptions)
            {
                current->subscribed = wasSubscribed;
                current->encrypted = current->encrypted || ui.m_room.encrypted;
            }
            if (current->encrypted != ui.m_room.encrypted ||
                (out.completeSubscriptions && wasSubscribed && !current->subscribed))
            {
                ui.m_store.Forget(current->roomId);
                ui.Switch(*current);
            }
            ui.m_room = *current;
            if (!wasSubscribed && ui.CanCache() && ui.m_initial)
                ui.m_store.Save(ui.m_room.roomId, ui.m_pager.Messages());
            ui.Set(IDC_CURRENT_CHANNEL, CChannelListCtrl::FormatName(*current));
            ui.Controls();
            if (current->unreadCount && ui.m_initial) ui.m_needRead = true;
        }
        else if (ui.m_room.subscribed && out.completeSubscriptions)
        {
            ui.m_store.Forget(ui.m_room.roomId);
            ui.Switch({});
        }
        ui.ShowRooms();
        if (ui.m_room.roomId.empty() && ui.m_rooms.empty())
            ui.Status(L"暂无会话。输入用户名发起私聊，或浏览频道目录。");
        if (!out.message.empty() && out.message != "OK") ui.Status(Utf8ToWide(out.message), true);
    }));
}

void CMainDlg::ShowRooms(const std::string& select)
{
    CString needle(Trim(Text(IDC_FILTER)).c_str());
    needle.MakeLower();
    std::vector<Channel> rows;
    for (auto c : (m_browsing ? m_catalog : m_rooms))
    {
        CString haystack(Utf8ToWide(c.DisplayName() + " " + c.name + " " + c.peerUsername).c_str());
        haystack.MakeLower();
        if (!needle.IsEmpty() && haystack.Find(needle) < 0) continue;
        if (auto it = m_presence.find(c.roomId); it != m_presence.end()) c.presence = it->second;
        rows.emplace_back(std::move(c));
    }
    m_filling = true;
    m_list.SetRedraw(FALSE);
    int top = m_list.GetTopIndex();
    m_list.SetChannels(rows);
    CRect content;
    m_list.GetClientRect(&content);
    m_list.SetColumnWidth(0, (std::max)(1, content.Width() - 1));
    int row = -1;
    auto desired = select.empty() ? m_room.roomId : select;
    Channel chosen;
    for (int i = 0; i < m_list.GetItemCount(); ++i)
    {
        if (m_list.GetChannelAtRow(i, &chosen) && chosen.roomId == desired) { row = i; break; }
    }
    if (row < 0 && desired.empty() && needle.IsEmpty() && !m_browsing) row = m_list.FirstChannelRow();
    if (row >= 0) m_list.SetItemState(row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    if (!select.empty() && row >= 0) m_list.EnsureVisible(row, FALSE);
    else if (top > 0 && top < m_list.GetItemCount())
    {
        CRect bounds;
        if (m_list.GetItemRect(0, &bounds, LVIR_BOUNDS))
            m_list.Scroll(CSize(0, (top - m_list.GetTopIndex()) * bounds.Height()));
    }
    m_list.SetRedraw(TRUE);
    m_list.Invalidate(FALSE);
    m_filling = false;
    if (row >= 0 && m_list.GetChannelAtRow(row, &chosen) && chosen.roomId != m_room.roomId) Switch(chosen);
}

void CMainDlg::OnFilter() { if (m_ready && !m_filling) ShowRooms(); }

void CMainDlg::OnChanging(NMHDR* header, LRESULT* result)
{
    auto item = reinterpret_cast<LPNMLISTVIEW>(header);
    *result = m_ready && !m_filling && (item->uChanged & LVIF_STATE) &&
        (item->uNewState & LVIS_SELECTED) && m_list.IsHeaderRow(item->iItem);
}

void CMainDlg::OnChannelChanged(NMHDR* header, LRESULT* result)
{
    *result = 0;
    auto item = reinterpret_cast<LPNMLISTVIEW>(header);
    if (!m_ready || m_filling || !(item->uChanged & LVIF_STATE) ||
        !(item->uNewState & LVIS_SELECTED) || (item->uOldState & LVIS_SELECTED)) return;
    Channel selected;
    if (m_list.GetChannelAtRow(item->iItem, &selected))
    {
        if (selected.roomId != m_room.roomId) Switch(selected);
    }
}

void CMainDlg::OnDrawChannel(NMHDR* header, LRESULT* result)
{
    *result = m_list.CustomDrawRow(reinterpret_cast<LPNMLVCUSTOMDRAW>(header));
}

void CMainDlg::Switch(const Channel& next)
{
    if (!m_room.roomId.empty()) m_drafts[m_room.roomId].text = Text(IDC_COMPOSE);
    ++m_epoch;
    ++m_query;
    ResetPreview();
    m_localSearch = m_denied = false;
    m_room = next;
    m_pager.Reset();
    m_earlyDeleted.clear();
    m_results.clear();
    m_live = m_initial = m_loading = m_polling = m_reading = m_needRead = m_fallback = false;
    m_searching = m_search = m_more = false;
    m_unseen = 0;
    m_since = m_nextRead = 0;
    m_nextPoll = GetTickCount64() + 5000;
    Set(IDC_SEARCH_TERM, L"");
    Set(IDC_COMPOSE, m_drafts[next.roomId].text);
    Set(IDC_CURRENT_CHANNEL, CChannelListCtrl::FormatName(next));
    Set(IDC_CONNECTION, L"轮询同步 · 正在订阅");
    m_view.SetMessages({});
    m_view.SetEmptyHint(next.roomId.empty() ? L"请选择会话" : L"正在加载历史消息…");
    Controls();
    m_ddp.Select(m_api->GetSession(), next.roomId);
    if (next.roomId.empty()) return;
    Status(L"正在加载历史消息…");
    Preview();
    HistoryPage(false);
    if (next.type == Channel::TYPE_DIRECT) Profile(next);
}

void CMainDlg::Browse()
{
    if (m_catalogLoading) return;
    Set(IDC_FILTER, L"");
    if (m_browsing)
    {
        m_browsing = false;
        Set(IDC_CATALOG, L"频道目录");
        ShowRooms();
        return;
    }
    m_catalogLoading = true;
    Status(L"正在读取频道目录…");
    m_api->GetPublicChannels(Bind([](CMainDlg& ui, const ChannelListOutcome& out) {
        ui.m_catalogLoading = false;
        if (ui.Invalid(out.sessionInvalid)) return;
        if (!out.success) return ui.Status(L"无法获取频道目录", true);
        ui.m_catalog.clear();
        for (const auto& c : out.channels)
            if (c.type == Channel::TYPE_PUBLIC) ui.m_catalog.push_back(c);
        ui.m_browsing = true;
        ui.Set(IDC_CATALOG, L"我的会话");
        ui.ShowRooms();
        ui.Status(L"公开频道目录。点击“我的会话”返回。");
    }));
}

void CMainDlg::StartDirect()
{
    auto name = Trim(Text(IDC_FILTER));
    if (!name.empty() && name.front() == L'@') name.erase(0, 1);
    if (name.empty())
    {
        GetDlgItem(IDC_FILTER)->SetFocus();
        return Status(L"请在左上角输入对方的登录用户名，再点击“新私聊”");
    }
    if (m_starting) return;
    m_starting = true;
    m_api->Direct(WideToUtf8(name), Bind([name](CMainDlg& ui, const Action& a) {
        ui.m_starting = false;
        if (ui.Invalid(a.sessionInvalid)) return;
        if (!a.success || a.room.roomId.empty()) return ui.Status(L"无法发起私聊 " + Utf8ToWide(a.error), true);
        Channel c = a.room;
        c.type = Channel::TYPE_DIRECT;
        c.peerUsername = c.title = WideToUtf8(name);
        c.subscribed = false; // 首条私聊发出前，4.8 可能仍返回 open=false。
        auto it = std::find_if(ui.m_rooms.begin(), ui.m_rooms.end(), [&](const Channel& other) {
            return other.roomId == c.roomId;
        });
        if (it == ui.m_rooms.end()) ui.m_rooms.push_back(c);
        ui.m_browsing = false;
        ui.Set(IDC_CATALOG, L"频道目录");
        ui.Set(IDC_FILTER, L"");
        ui.ShowRooms(c.roomId);
        ui.GetDlgItem(IDC_COMPOSE)->SetFocus();
        ui.m_nextRefresh = GetTickCount64() + 2000;
    }));
}

BOOL CMainDlg::PreTranslateMessage(MSG* msg)
{
    if (msg->message == WM_KEYDOWN && m_ready && !m_closing)
    {
        const int id = ::GetDlgCtrlID(msg->hwnd);
        const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (msg->wParam == VK_F5) { Refresh(); Poll(); return TRUE; }
        if (ctrl && msg->wParam == 'F') { GetDlgItem(IDC_SEARCH_TERM)->SetFocus(); return TRUE; }
        if (msg->wParam == VK_ESCAPE)
        {
            if (m_search) CancelSearch();
            else if (!m_drafts[m_room.roomId].mode.empty()) OnButton(IDC_CANCEL_MODE);
            else if (!Text(IDC_FILTER).empty()) Set(IDC_FILTER, L"");
            return TRUE;
        }
        if (msg->wParam == VK_RETURN || (ctrl && msg->wParam == 'A'))
        {
            if (id == IDC_COMPOSE || id == IDC_SEARCH_TERM || id == IDC_FILTER)
            {
                HIMC context = ::ImmGetContext(msg->hwnd);
                const bool composing = context && ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0) > 0;
                if (context) ::ImmReleaseContext(msg->hwnd, context);
                if (composing) return FALSE;
                if (ctrl && msg->wParam == 'A') { ::SendMessage(msg->hwnd, EM_SETSEL, 0, -1); return TRUE; }
                if (id == IDC_COMPOSE)
                {
                    if (::GetKeyState(VK_SHIFT) & 0x8000)
                        SendDlgItemMessage(id, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"\r\n"));
                    else if (!(msg->lParam & (1L << 30))) Send();
                }
                else if (id == IDC_SEARCH_TERM) Search(false, ctrl);
                else
                {
                    const int first = m_list.FirstChannelRow();
                    if (first >= 0) m_list.SetItemState(first, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                    else StartDirect();
                }
                return TRUE;
            }
        }
    }
    return CDialogEx::PreTranslateMessage(msg);
}

void CMainDlg::Controls()
{
    const auto& id = m_room.roomId;
    const bool canWrite = !id.empty() && !m_search && !m_room.encrypted && !m_denied;
    auto& draft = m_drafts[id];
    const size_t failed = m_failed[id].size();
    const unsigned sending = m_sending[id];
    auto enable = [&](int item, bool active) { GetDlgItem(item)->EnableWindow(active ? TRUE : FALSE); };
    enable(IDC_ATTACH, canWrite);
    enable(IDC_SEND, canWrite);
    enable(IDC_COMPOSE, canWrite);
    enable(IDC_RETRY, canWrite && failed > 0);
    enable(IDC_SEARCH, m_initial && !m_searching && !m_room.encrypted);
    enable(IDC_LOCAL_SEARCH, CanCache() && !m_searching && !m_cacheBusy);
    enable(IDC_NEXT_PAGE, m_search && m_more && !m_searching);
    enable(IDC_RETURN_CHAT, m_search);
    enable(IDC_LATEST, !id.empty());
    enable(IDC_CANCEL_MODE, canWrite && !draft.mode.empty());
    Set(IDC_LATEST, m_unseen ? std::to_wstring(m_unseen) + L" 条新消息" : L"回到最新");
    Set(IDC_SEND, draft.edit.empty() ? L"发送" : L"保存编辑");
    Set(IDC_RETRY, failed ? L"重试 (" + std::to_wstring(failed) + L")" : L"重试");
    std::wstring mode = m_search ? L"搜索结果 · 按 Esc 返回会话" :
        (!draft.mode.empty() ? draft.mode : L"Enter 发送    Shift + Enter 换行    右键消息可操作");
    if (m_search && m_localSearch) mode = L"本地缓存 · 仅供查看和复制 · Esc 返回";
    if (!m_search && !m_initial && !m_preview.empty()) mode = L"本地缓存预览 · 正在等待服务器更新";
    if (m_denied) mode = L"会话暂不可访问，按 F5 重试";
    if (m_room.encrypted) mode = L"加密会话不支持收发，请使用支持端到端加密的客户端";
    if (sending) mode = L"正在发送 " + std::to_wstring(sending) + L" 条  ·  " + mode;
    if (failed) mode = L"有 " + std::to_wstring(failed) + L" 条发送失败  ·  " + mode;
    Set(IDC_MODE, mode);
}

void CMainDlg::OnButton(UINT id)
{
    if (!m_ready || m_closing) return;
    switch (id)
    {
    case IDC_SERVER:
        if (MessageBox(L"将结束当前会话。未发送的草稿、失败队列及正在传输的文件不会保留。继续吗？",
                       L"切换服务器或账号", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES)
        {
            m_closing = true;
            EndDialog(ID_SWITCH);
        }
        break;
    case IDC_DIRECT: StartDirect(); break;
    case IDC_CATALOG: Browse(); break;
    case IDC_SEARCH: Search(false); break;
    case IDC_LOCAL_SEARCH: Search(false, true); break;
    case IDC_NEXT_PAGE: Search(true); break;
    case IDC_RETURN_CHAT: CancelSearch(); break;
    case IDC_SEND: Send(); break;
    case IDC_ATTACH: Choose(false); break;
    case IDC_DIAGNOSTICS: Tools(); break;
    case IDC_CANCEL_MODE:
    {
        auto& draft = m_drafts[m_room.roomId];
        if (!draft.edit.empty()) Set(IDC_COMPOSE, L"");
        draft = {};
        Controls();
        break;
    }
    case IDC_LATEST:
        if (m_search) CancelSearch();
        m_view.ToEnd();
        m_unseen = 0;
        ReadIfVisible();
        Controls();
        break;
    case IDC_RETRY:
    {
        auto& queue = m_failed[m_room.roomId];
        if (queue.empty()) break;
        const auto p = queue.front();
        const auto preview = p.file.empty() ? Utf8ToWide(p.text).substr(0, 140) : p.file;
        std::wstring question = L"重试发送到 " + p.label + L"？\n\n" + preview +
            L"\n\n若上次超时，请先确认对方没有收到。选择“否”会丢弃此项，“取消”保留待重试。";
        auto choice = MessageBox(question.c_str(), L"重试发送", MB_YESNOCANCEL | MB_DEFBUTTON3);
        if (choice == IDCANCEL || queue.empty()) break;
        queue.pop_front();
        if (choice == IDYES && !m_denied && !m_room.encrypted && p.room == m_room.roomId) Submit(p);
        Controls();
        break;
    }
    }
}

void CMainDlg::Send()
{
    if (m_room.roomId.empty() || m_search || m_closing || m_denied || m_room.encrypted) return;
    auto value = Text(IDC_COMPOSE);
    if (Trim(value).empty()) return;
    auto& draft = m_drafts[m_room.roomId];
    Pending p;
    p.room = m_room.roomId;
    p.text = WideToUtf8(value);
    p.reply = draft.reply;
    p.edit = draft.edit;
    p.label = CChannelListCtrl::FormatName(m_room);
    for (size_t at = 0; (at = p.text.find("\r\n", at)) != std::string::npos;) p.text.erase(at, 1);
    draft = {};
    Set(IDC_COMPOSE, L"");
    Submit(p);
    GetDlgItem(IDC_COMPOSE)->SetFocus();
}

void CMainDlg::Submit(Pending p)
{
    ++m_sending[p.room];
    auto done = Bind([p](CMainDlg& ui, const Action& result) { ui.Complete(p, result); });
    Status(p.file.empty() ? L"正在发送…" : L"正在上传文件…");
    Controls();
    if (!p.file.empty()) m_files.Upload(m_api->GetSession(), p.room, p.file, done);
    else if (!p.edit.empty()) m_api->Edit(p.room, p.edit, p.text, done);
    else m_api->SendText(p.room, p.text, p.reply, done);
}

void CMainDlg::Complete(const Pending& p, const Action& a)
{
    if (Invalid(a.sessionInvalid)) return;
    auto& count = m_sending[p.room];
    if (count) --count;
    if (!a.success)
    {
        m_failed[p.room].push_back(p);
        Status(p.label + L" 发送失败，可在该会话重试  " + Utf8ToWide(a.error), true);
        if (a.status == 401) m_nextPoll = 0;
    }
    else if (p.room != m_room.roomId)
    {
        const auto room = std::find_if(m_rooms.begin(), m_rooms.end(), [&](const Channel& c) {
            return c.roomId == p.room && c.subscribed && !c.encrypted;
        });
        if (room != m_rooms.end() && !a.message.messageId.empty() && a.message.roomId == p.room)
            m_store.Save(p.room, {a.message});
    }
    else if (p.room == m_room.roomId)
    {
        if (!a.message.messageId.empty() && a.message.roomId == p.room &&
            (p.edit.empty() || m_pager.Contains(p.edit))) Apply({a.message}, {}, false);
        else m_nextPoll = 0;
        if (!m_search && p.edit.empty()) m_view.ToEnd();
        Status(p.edit.empty() ? L"已发送" : L"编辑已保存");
    }
    Controls();
}

void CMainDlg::OnContextMenu(CWnd* window, CPoint point)
{
    if (!window || window->GetSafeHwnd() != m_view.GetSafeHwnd())
    {
        CDialogEx::OnContextMenu(window, point);
        return;
    }
    auto id = m_view.Hit(point);
    const bool preview = !m_search && !m_initial && !m_preview.empty();
    const bool readOnly = preview || (m_search && m_localSearch);
    const auto& source = m_search ? m_results : (preview ? m_preview : m_pager.Messages());
    auto it = std::find_if(source.begin(), source.end(), [&](const Message& m) { return m.messageId == id; });
    if (it == source.end() || it->removed || id.empty()) return;
    const Message m = *it;
    const auto epoch = m_epoch;
    enum { Copy = 1, Reply, Edit, Remove, Download };
    CMenu menu;
    menu.CreatePopupMenu();
    menu.AppendMenu(MF_STRING, Copy, L"复制原文");
    if (!readOnly && !m.isSystem && !m_room.encrypted) menu.AppendMenu(MF_STRING, Reply, L"在线程中回复");
    if (!readOnly && !m.filePath.empty()) menu.AppendMenu(MF_STRING, Download, L"附件另存为…");
    if (!readOnly && !m.isSystem && !m_room.encrypted && m.sender.userId == m_self.userId)
    {
        if (!m.text.empty()) menu.AppendMenu(MF_STRING, Edit, L"编辑");
        menu.AppendMenu(MF_STRING, Remove, L"删除…");
    }
    auto action = menu.TrackPopupMenu(TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                      point.x, point.y, this);
    if (m_closing || epoch != m_epoch) return;
    if (action == Copy)
    {
        if (!CopyText(m_hWnd, Utf8ToWide(m.text.empty() ? m.attachment : m.text))) Status(L"无法复制到剪贴板", true);
    }
    else if (action == Download) Save(m);
    else if (action == Reply || action == Edit)
    {
        if (m_search) CancelSearch();
        auto& draft = m_drafts[m_room.roomId];
        if ((action == Edit || !draft.edit.empty()) && !Text(IDC_COMPOSE).empty() &&
            MessageBox(L"替换输入框中的内容？", L"当前草稿", MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
        if (m_closing || m_epoch != epoch) return;
        if (action == Reply)
        {
            if (!draft.edit.empty()) Set(IDC_COMPOSE, L"");
            draft = {};
            draft.reply = m.threadId.empty() ? id : m.threadId;
            draft.mode = L"回复 " + Utf8ToWide(m.sender.displayName) + L"  ·  " + Utf8ToWide(m.text);
        }
        else
        {
            draft = {};
            draft.edit = id;
            draft.mode = L"编辑消息 · Enter 保存，Esc 取消";
            CString text(Utf8ToWide(m.text).c_str());
            text.Replace(L"\r\n", L"\n");
            text.Replace(L"\n", L"\r\n");
            SetDlgItemText(IDC_COMPOSE, text);
        }
        Controls();
        GetDlgItem(IDC_COMPOSE)->SetFocus();
        SendDlgItemMessage(IDC_COMPOSE, EM_SETSEL, -1, -1);
    }
    else if (action == Remove)
    {
        if (MessageBox(L"从服务器删除这条消息？", L"确认删除", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2)
            != IDYES || epoch != m_epoch || m_closing) return;
        m_api->Remove(m.roomId, id, Bind([epoch, id, room = m.roomId](CMainDlg& ui, const Action& a) {
            if (ui.Invalid(a.sessionInvalid)) return;
            if (ui.m_epoch != epoch)
            {
                if (a.success && std::binary_search(ui.m_authorized.begin(), ui.m_authorized.end(), room))
                    ui.m_store.Save(room, {}, {id});
                return;
            }
            if (!a.success) return ui.Status(L"删除失败  " + Utf8ToWide(a.error), true);
            ui.Apply({}, {id}, false);
            ui.Status(L"消息已删除");
        }));
    }
}

void CMainDlg::Choose(bool dump)
{
    const auto epoch = m_epoch;
    const auto folder = Desktop::DumpDirectory();
    if (dump)
    {
        if (m_room.roomId.empty() || m_denied || m_search || m_room.encrypted)
        {
            MessageBox((L"崩溃转储存放在\n" + folder + L"\n选择会话后可以手动发送。").c_str(), L"诊断", MB_OK);
            return;
        }
        if (MessageBox((L"本地崩溃转储目录\n" + folder +
            L"\n\n转储可能含账号、消息和令牌。仅在你信任的支持会话中分享。要选择文件吗？").c_str(),
            L"诊断", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    }
    CFileDialog dialog(TRUE, nullptr, nullptr, OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
                       dump ? L"小型转储 (*.dmp)|*.dmp||" : L"所有文件 (*.*)|*.*||", this);
    if (dump) dialog.m_ofn.lpstrInitialDir = folder.c_str();
    if (dialog.DoModal() == IDOK && epoch == m_epoch) Upload(dialog.GetPathName().GetString(), dump);
}

void CMainDlg::Upload(const std::wstring& path, bool dump)
{
    if (m_closing) return;
    if (m_denied) return Status(L"会话暂不可访问", true);
    if (m_room.encrypted) return Status(L"该会话使用端到端加密，不能上传明文文件", true);
    if (m_room.roomId.empty() || m_search) return Status(L"请先选择目标会话", true);
    Pending p;
    p.room = m_room.roomId;
    p.label = CChannelListCtrl::FormatName(m_room);
    p.file = path;
    auto text = L"将文件发送到 " + p.label + L"？\n\n" + path;
    if (dump || !_wcsicmp(std::filesystem::path(path).extension().c_str(), L".dmp"))
        text += L"\n\n转储可能包含敏感数据，会话内的成员均可访问。";
    if (MessageBox(text.c_str(), L"发送文件", MB_YESNO | MB_DEFBUTTON2) == IDYES &&
        !m_closing && p.room == m_room.roomId) Submit(p);
}

void CMainDlg::OnDropFiles(HDROP files)
{
    const auto count = DragQueryFileW(files, 0xffffffff, nullptr, 0);
    std::vector<std::wstring> paths;
    for (UINT i = 0; i < count; ++i)
    {
        const auto size = DragQueryFileW(files, i, nullptr, 0);
        std::wstring path(size + 1, 0);
        DragQueryFileW(files, i, path.data(), size + 1);
        path.resize(size);
        paths.emplace_back(std::move(path));
    }
    DragFinish(files);
    const auto epoch = m_epoch;
    for (auto& path : paths)
    {
        if (epoch != m_epoch || m_closing) break;
        Upload(path, false);
    }
}

void CMainDlg::Save(const Message& msg)
{
    std::wstring safe = Utf8ToWide(msg.attachment);
    for (auto& c : safe)
        if (c < 32 || wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    if (safe.empty() || safe.size() > 160 || safe == L"." || safe == L"..") safe = L"attachment";
    auto session = m_api->GetSession();
    std::string path = msg.filePath;
    if (path.rfind(session.serverUrl + "/", 0) == 0) path.erase(0, session.serverUrl.size());
    CFileDialog dialog(FALSE, nullptr, safe.c_str(), OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
                       L"所有文件 (*.*)|*.*||", this);
    if (dialog.DoModal() != IDOK || m_closing) return;
    Status(L"正在下载附件…");
    m_files.Download(session, path, std::wstring(dialog.GetPathName().GetString()),
        Bind([](CMainDlg& ui, const Action& a) {
            ui.Status(a.success ? std::wstring(L"附件已保存") : Utf8ToWide(a.error), !a.success);
        }));
}
