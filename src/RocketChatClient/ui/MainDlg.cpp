#include "pch.h"
#include "Theme.h"
#include "MainDlg.h"
#include "JoyPixels.h"
#include "TextConv.h"
#include "app/Desktop.h"
#include "core/util/CacheKey.h"
#include <algorithm>
#include <imm.h>
#include <shellapi.h>
#include <chrono>
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "shell32.lib")

namespace
{
UINT TaskbarCreated = ::RegisterWindowMessage(L"TaskbarCreated");
constexpr UINT WorkMessage = WM_APP + 0x250;
constexpr UINT_PTR ClockId = 31;

std::wstring Trim(std::wstring text)
{
    const auto first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos)
        return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}

}

bool CMainDlg::CopyText(HWND owner, const std::wstring& text)
{
    if (text.empty() || !::OpenClipboard(owner))
        return false;
    bool ok = false;
    const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL block = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (auto ptr = block ? GlobalLock(block) : nullptr)
    {
        memcpy(ptr, text.c_str(), bytes);
        GlobalUnlock(block);
        if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, block))
            ok = true;
    }
    if (!ok && block)
        GlobalFree(block);
    CloseClipboard();
    return ok;
}

CMainDlg::CMainDlg(Api* api, CWnd* parent) : CDialogEx(IDD, parent), m_api(api) {}

void CMainDlg::DoDataExchange(CDataExchange* dx)
{
    CDialogEx::DoDataExchange(dx);
    DDX_Control(dx, IDC_CHANNEL_LIST, m_list);
    DDX_Control(dx, IDC_COMPOSE, m_compose);
}

BEGIN_MESSAGE_MAP(CMainDlg, CDialogEx)
    ON_WM_CLOSE()
    ON_WM_PAINT()
    ON_WM_ERASEBKGND()
    ON_WM_NCCALCSIZE()
    ON_WM_NCHITTEST()
    ON_STN_CLICKED(IDC_CURRENT_CHANNEL, &CMainDlg::OnRoomTitle)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_CHATS, IDC_CLEAR_FILTER, &CMainDlg::OnDrawButton)
    ON_CONTROL_RANGE(BN_CLICKED, IDC_CHATS, IDC_CLEAR_FILTER, &CMainDlg::OnButton)
    ON_MESSAGE(WM_APP + 0x251, &CMainDlg::OnTray)
    ON_REGISTERED_MESSAGE(TaskbarCreated, &CMainDlg::OnTaskbarCreated)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_DIRECT, IDC_MENTION, &CMainDlg::OnDrawButton)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_CREATE_GROUP, IDC_CREATE_GROUP, &CMainDlg::OnDrawButton)
    ON_EN_CHANGE(IDC_COMPOSE, &CMainDlg::OnComposeChanged)
    ON_LBN_SELCHANGE(IDC_MEMBER_LIST, &CMainDlg::AcceptMention)
    ON_MESSAGE(WorkMessage, &CMainDlg::OnWork)
    ON_NOTIFY(LVN_ITEMCHANGING, IDC_CHANNEL_LIST, &CMainDlg::OnChanging)
    ON_NOTIFY(LVN_ITEMCHANGED, IDC_CHANNEL_LIST, &CMainDlg::OnChannelChanged)
    ON_NOTIFY(NM_CUSTOMDRAW, IDC_CHANNEL_LIST, &CMainDlg::OnDrawChannel)
    ON_CONTROL_RANGE(BN_CLICKED, IDC_DIRECT, IDC_MENTION, &CMainDlg::OnButton)
    ON_CONTROL_RANGE(BN_CLICKED, IDC_CREATE_GROUP, IDC_CREATE_GROUP, &CMainDlg::OnButton)
    ON_NOTIFY_RANGE(NM_CUSTOMDRAW, IDC_CONTEXT_BACK, IDC_CONTEXT_RELOAD, &CMainDlg::OnDrawButton)
    ON_CONTROL_RANGE(BN_CLICKED, IDC_CONTEXT_BACK, IDC_CONTEXT_RELOAD, &CMainDlg::OnButton)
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
    if (!hwnd)
        return;
    bool wake = queue.empty();
    queue.emplace_back(std::move(task));
    if (wake)
        ::PostMessage(hwnd, WorkMessage, 0, 0);
}

LRESULT CMainDlg::OnWork(WPARAM, LPARAM)
{
    // 预览会进入嵌套消息循环。逐个取出任务，避免后续文件的完成回调越过尚未显示的进度。
    for (unsigned i = 0; i < 64 && m_ready && !m_closing; ++i)
    {
        Task task;
        {
            std::lock_guard<std::mutex> lock(m_box->mutex);
            if (m_box->queue.empty())
                return 0;
            task = std::move(m_box->queue.front());
            m_box->queue.pop_front();
        }
        try
        {
            task(*this);
        }
        catch (CException* error)
        {
            error->Delete();
            Status(L"界面更新失败", true);
        }
        catch (...)
        {
            Status(L"无法处理服务器返回的数据", true);
        }
    }
    if (m_ready && !m_closing)
        PostMessage(WorkMessage);
    return 0;
}

BOOL CMainDlg::OnInitDialog()
{
    CDialogEx::OnInitDialog();
    Theme::Apply(*this);
    JoyPixels::LoadPack(CConfig::Instance().GetConfigFilePath());
    m_box->hwnd = m_hWnd;
    auto icon = AfxGetApp()->LoadIcon(IDR_MAINFRAME);
    SetIcon(icon, TRUE);
    SetIcon(icon, FALSE);
    m_members.Create(
        WS_BORDER | WS_CHILD | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_HASSTRINGS, CRect(0, 0, 0, 0), this,
        IDC_MEMBER_LIST);
    m_members.SetFont(GetFont());
    m_view.CreateEx(
        0, AfxRegisterWndClass(CS_DBLCLKS, ::LoadCursor(nullptr, IDC_ARROW)), L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | WS_CLIPSIBLINGS, CRect(0, 0, 10, 10), this, IDC_MESSAGE_LIST);
    m_view.SetFont(GetFont());
    m_view.SetEmptyHint(L"");
    m_view.SetLoadMoreCallback([this] {
        if (m_context)
            return;
        if (m_search)
        {
            if (m_attachmentList && m_more && !m_searching)
                Attachments(true);
            else if (m_localSearch && m_more && !m_searching)
                Search(true);
        }
        else
            HistoryPage(true);
    });
    m_view.SetAvatarCallback([this](const std::string& id) {
        if (id == m_self.userId)
            return EditProfile();
        if (SingleDirect())
            return OnRoomTitle();
        const auto& messages = VisibleMessages();
        const auto from = std::find_if(messages.rbegin(), messages.rend(), [&](const Message& message) {
            return !message.removed && !message.encrypted && message.sender.userId == id;
        });
        if (from != messages.rend())
            ShowContactCard(from->sender);
    });
    m_view.SetActivateCallback([this](const std::string& id, bool links) { ActivateMessage(id, links); });
    if (m_spacing.Create(1, Theme::ChatPx(64) - 1, ILC_COLOR32, 1, 1))
        m_list.SetImageList(&m_spacing, LVSIL_SMALL);
    m_list.SetAvatarLookup([this](const std::string& id) { return m_view.FindAvatar(id); });
    SetupShell();
    SendDlgItemMessage(IDC_FILTER, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"搜索"));
    SendDlgItemMessage(IDC_SEARCH_TERM, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"搜索聊天记录"));

    SendDlgItemMessage(IDC_COMPOSE, EM_SETLIMITTEXT, 65535);
    const auto settings = CConfig::Instance().GetSettings();
    m_pollSec = settings.messagePollIntervalSec;
    m_refreshSec = settings.unreadPollIntervalSec;
    const auto session = m_api->GetSession();
    m_view.SetServerUrl(session.serverUrl);
    m_account = CacheKey(session.serverUrl + "\n" + session.userId);
    if (const auto it = settings.chat.find(m_account); it != settings.chat.end())
        m_preferences = it->second;
    m_view.SetMessageFolding(m_preferences.messageFolding);
    ConfigureAttachments();
    SYSTEMTIME local{};
    GetLocalTime(&local);
    m_preferences.dark = m_preferences.NightAt(local.wHour * 60 + local.wMinute);
    ApplyTheme();
    if (!m_preferences.background.empty())
        SetBackground(Utf8ToWide(m_preferences.background), false);
    SendDlgItemMessage(IDC_SEARCH_TERM, EM_SETLIMITTEXT, 512);
    m_draftStore.Start(
        session.serverUrl, session.userId,
        Bind([](CMainDlg& ui, const DraftStore::Result& result) { ui.RestoreDrafts(result); }));
    m_store.Start(session.serverUrl, session.userId, Bind([](CMainDlg& ui, const HistoryStore::Result& result) {
                      ui.m_persistent = result.persistent;
                      ui.m_canPersist = result.canPersist;
                      ui.m_cacheBusy = false;
                      if (!result.success)
                          ui.Status(L"本地历史初始化失败，在线会话仍可用", true);
                      ui.Controls();
                  }));
    m_self.userId = session.userId;
    m_self.username = session.username;
    m_view.SetSelfUser(session.userId, session.username);
    m_ready = true;
    CRect area;
    SystemParametersInfo(SPI_GETWORKAREA, 0, &area, 0);
    SetWindowPos(
        nullptr, 0, 0, (std::min)(Theme::ChatPx(1056), area.Width()), (std::min)(Theme::ChatPx(760), area.Height()),
        SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
    Layout();
    CenterWindow();
    DragAcceptFiles(TRUE);
    SetWindowText(Utf8ToWide("Rocket.Chat  ·  " + session.username + "  @  " + session.serverUrl).c_str());
    Set(IDC_CONNECTION, L"正在连接实时服务…");
    Controls();
    Status(L"正在同步会话…");
    m_inboxStatus = true;
    m_api->GetMe(Bind([](CMainDlg& ui, const MeOutcome& me) {
        if (ui.Invalid(me.sessionInvalid) || me.status != MeStatus::Success)
            return;
        if (!me.user.userId.empty())
        {
            const auto loginName = ui.m_self.username;
            ui.m_self = me.user;
            ui.ReconcileFlashes();
            if (ui.m_self.username.empty())
                ui.m_self.username = loginName;
            ui.m_view.SetSelfUser(ui.m_self.userId, ui.m_self.username);
            ui.GetDlgItem(IDC_PROFILE)->Invalidate(FALSE);
            Message item;
            item.sender = ui.m_self;
            ui.Avatars({item});
            if (ui.m_self.username != loginName && ui.m_view.GetRowCount())
                ui.Render(ui.m_view.AtEnd());
        }
        ui.SetWindowText(
            Utf8ToWide("Rocket.Chat  ·  " + ui.m_self.displayName + "  @  " + ui.m_api->GetServerUrl()).c_str());
    }));
    m_ddp.Start(session, Bind([](CMainDlg& ui, const Event& event) { ui.Receive(event); }));
    Refresh();
    AddTray();
    SetTimer(ClockId, 200, nullptr);
    return TRUE;
}

void CMainDlg::OnDestroy()
{
    CloseContext(false);
    CaptureDraft();
    FlushDrafts();
    m_closing = true;
    m_emojiPicker.Close();
    m_drawer.Close();
    if (AfxGetApp()->m_pMainWnd == this)
        AfxGetApp()->m_pMainWnd = nullptr;
    m_ready = false;
    for (auto& [room, hide] : m_hideToast)
        hide();
    m_hideToast.clear();
    CancelExport();
    KillTimer(ClockId);
    if (m_tray)
    {
        NOTIFYICONDATA icon{sizeof(icon)};
        icon.hWnd = m_hWnd;
        icon.uID = 1;
        ::Shell_NotifyIcon(NIM_DELETE, &icon);
        m_tray = false;
    }
    {
        std::lock_guard<std::mutex> lock(m_box->mutex);
        m_box->hwnd = nullptr;
        m_box->queue.clear();
    }
    m_store.Stop();
    m_draftStore.Stop();
    m_ddp.Stop();
    m_thumbnails.Stop();
    m_files.Stop();
    m_images.Stop();
    if (m_list.GetSafeHwnd())
        m_list.SetImageList(nullptr, LVSIL_SMALL);
    CDialogEx::OnDestroy();
    ReleaseChatLayout();
    Theme::SetDark(false);
}

void CMainDlg::OnGetMinMaxInfo(MINMAXINFO* info)
{
    CDialogEx::OnGetMinMaxInfo(info);
    info->ptMinTrackSize.x = m_mini ? 454 : 820;
    info->ptMinTrackSize.y = 500;
}

void CMainDlg::OnSize(UINT type, int cx, int cy)
{
    CDialogEx::OnSize(type, cx, cy);
    if (m_ready && type != SIZE_MINIMIZED)
        Layout();
}

void CMainDlg::Set(int id, const std::wstring& value)
{
    SetDlgItemText(id, value.c_str());
}

std::wstring CMainDlg::Text(int id) const
{
    CString value;
    GetDlgItemText(id, value);
    return std::wstring(value.GetString(), value.GetLength());
}

void CMainDlg::Status(const std::wstring& text, bool error)
{
    m_inboxStatus = false;
    m_error = error;
    Set(IDC_MAIN_STATUS, text);
    GetDlgItem(IDC_MAIN_STATUS)->Invalidate(FALSE);
}

bool CMainDlg::Invalid(bool invalid)
{
    if (invalid && !m_closing)
    {
        m_closing = true;
        EndDialog(ID_SESSION_INVALID);
    }
    return invalid || m_closing;
}

bool CMainDlg::Focused() const
{
    return IsWindowVisible() && !IsIconic() && ::GetForegroundWindow() == m_hWnd;
}

void CMainDlg::OnTimer(UINT_PTR id)
{
    if (id != ClockId || m_closing || !m_ready)
        return;
    OnWork(0, 0);
    if (m_closing)
        return;
    const auto now = GetTickCount64();
    if (m_draftDue && now >= m_draftDue)
        FlushDrafts();
    if (JoyPixels::TakePack())
    {
        m_view.RefreshTheme(true);
        if (m_emojiPicker.GetSafeHwnd())
            m_emojiPicker.Invalidate(FALSE);
    }
    if (m_preferences.autoTheme && IsWindowEnabled() && !m_menuOpen)
        CheckSchedule();
    if (now >= m_nextCleanup)
        ConfigureAttachments();
    if (m_flashIcon && now >= m_nextFlash)
        ShowFlashFrame(!m_flashVisible);
    if (IsWindowVisible() && !IsIconic())
        LoadThumbnail();
    ResolveMention();
    if (m_memberDue && now >= m_memberDue)
        FetchMembers(0);
    m_ddp.Select(m_api->GetSession(), m_room.roomId);
    if (now >= m_nextRefresh)
        Refresh();
    if (now >= m_nextPoll)
        Poll();
    if (IsWindowVisible() && !m_refreshing && now >= m_nextProfile)
    {
        m_view.RefreshDate();
        m_nextProfile = now + 1400;
        const int first = (std::max)(0, m_list.GetTopIndex());
        for (int i = first; i < first + m_list.GetCountPerPage() + 1; ++i)
        {
            Channel c;
            if (m_list.GetChannelAtRow(i, &c) && c.type == Channel::TYPE_DIRECT && m_profileDue[c.roomId] <= now)
            {
                Profile(c);
                break;
            }
        }
    }
    if (!m_search && m_view.AtEnd() && m_unseen)
    {
        m_unseen = 0;
        Controls();
    }
    ReadIfVisible();
}

void CMainDlg::Refresh()
{
    if (m_refreshing)
        return;
    m_refreshing = true;
    m_nextRefresh = GetTickCount64() + m_refreshSec * 1000ULL;
    m_api->GetInbox(Bind([revision = m_roomRevision](CMainDlg& ui, const ChannelListOutcome& out) {
        ui.m_refreshing = false;
        if (ui.Invalid(out.sessionInvalid))
            return;
        // 建群前发出的订阅快照不能覆盖刚打开的新群。
        if (revision != ui.m_roomRevision)
        {
            ui.m_nextRefresh = 0;
            return;
        }
        std::string notification;
        notification.swap(ui.m_pendingToast);
        if (!out.success)
        {
            ui.Status(L"会话同步失败，将自动重试。按 F5 立即刷新。", true);
            ui.m_inboxStatus = true;
            ui.m_nextRefresh = GetTickCount64() + 5000;
            return;
        }
        if (ui.m_hasInbox && !ui.m_live && out.completeSubscriptions)
        {
            for (auto& c : out.channels)
            {
                if (!c.unreadCount || ui.Muted(c) || c.roomId == ui.m_room.roomId)
                    continue;
                auto old = std::find_if(ui.m_rooms.begin(), ui.m_rooms.end(), [&](const Channel& item) {
                    return c.roomId == item.roomId;
                });
                // 未读提及可能来自更早的消息。启用联系人免打扰时，不能把它归给最后一位发言人。
                const bool newMention =
                    c.userMentions > (old == ui.m_rooms.end() ? 0 : old->userMentions) &&
                    (c.lastMentionsSelf || ui.m_preferences.mutedUsers.empty());
                if (old == ui.m_rooms.end() || old->unreadCount < c.unreadCount || newMention)
                    ui.Alert(
                        c.roomId, c.lastSenderId.empty() ? c.peerId : c.lastSenderId, c.lastMessageId,
                        CChannelListCtrl::FormatName(c), L"收到新消息", newMention);
            }
        }
        if (out.completeSubscriptions)
        {
            std::vector<std::string> allowed;
            for (const auto& c : out.channels)
            {
                if (c.subscribed && !c.encrypted)
                    allowed.push_back(c.roomId);
                if (c.subscribed && c.lastReadMs > 0)
                {
                    auto& through = ui.m_readThrough[c.roomId];
                    through = (std::max)(through, c.lastReadMs);
                }
            }
            std::sort(allowed.begin(), allowed.end());
            if (!ui.m_checkedSubscriptions || allowed != ui.m_authorized)
            {
                if (!ui.m_checkedSubscriptions ||
                    !std::includes(allowed.begin(), allowed.end(), ui.m_authorized.begin(), ui.m_authorized.end()))
                    ui.CancelExport();
                ui.m_checkedSubscriptions = true;
                ui.m_authorized = allowed;
                ui.m_store.KeepRooms(std::move(allowed));
            }
        }
        if (ui.m_inboxStatus)
            ui.Status(L"");
        if (out.completeSubscriptions && (!ui.m_hideToast.empty() || !ui.m_balloonRoom.empty()))
        {
            for (const auto& c : out.channels)
                if (!c.unreadCount && (ui.m_hideToast.contains(c.roomId) || c.roomId == ui.m_balloonRoom) &&
                    std::any_of(ui.m_rooms.begin(), ui.m_rooms.end(), [&](const Channel& previous) {
                        return c.roomId == previous.roomId && previous.unreadCount;
                    }))
                    ui.DismissFlash(c.roomId);
        }
        ui.m_rooms = out.channels;
        ui.ReconcileFlashes(out.completeSubscriptions);
        ui.m_hasInbox = true;
        auto current = std::find_if(ui.m_rooms.begin(), ui.m_rooms.end(), [&](const Channel& c) {
            return c.roomId == ui.m_room.roomId;
        });
        if (current != ui.m_rooms.end())
        {
            const bool wasSubscribed = ui.m_room.subscribed;
            // A rooms-only fallback has no membership information. Do not treat a
            // transient failure of subscriptions.get as a confirmed revocation.
            if (!out.completeSubscriptions)
            {
                current->subscribed = wasSubscribed;
                current->roomManager = ui.m_room.roomManager;
                current->encrypted = current->encrypted || ui.m_room.encrypted;
            }
            if (current->encrypted != ui.m_room.encrypted ||
                (out.completeSubscriptions && wasSubscribed && !current->subscribed))
            {
                ui.CancelExport();
                ui.m_store.Forget(current->roomId);
                ui.Switch(*current);
            }
            ui.m_room = *current;
            if (!wasSubscribed && ui.CanCache() && ui.m_initial)
                ui.m_store.Save(ui.m_room.roomId, ui.m_pager.Messages());
            ui.UpdateRoomTitle();
            ui.Controls();
            if (current->unreadCount && ui.m_initial)
                ui.m_needRead = true;
        }
        else if (ui.m_room.subscribed && out.completeSubscriptions)
        {
            ui.m_store.Forget(ui.m_room.roomId);
            ui.Switch({});
        }
        if (!notification.empty() && std::any_of(ui.m_rooms.begin(), ui.m_rooms.end(), [&](const Channel& c) {
                return c.roomId == notification;
            }))
            ui.RestoreWindow(notification);
        else
            ui.ShowRooms();
        if (ui.m_room.roomId.empty() && ui.m_rooms.empty())
            ui.Status(L"暂无会话。输入用户名发起私聊，或浏览频道目录。");
        if (!out.message.empty() && out.message != "OK")
            ui.Status(Utf8ToWide(out.message), true);
    }));
}

void CMainDlg::ShowRooms(const std::string& select, bool resetTop)
{
    if (!select.empty() && !m_browsing)
    {
        ++m_catalogRequest;
        m_catalogLoading = false;
        if (m_section == IDC_CONTACTS)
            m_section = IDC_CHATS;
    }
    CString needle(Trim(Text(IDC_FILTER)).c_str());
    needle.MakeLower();
    std::vector<Channel> rows;
    for (auto c : (m_browsing ? m_catalog : m_rooms))
    {
        if (!m_browsing && m_section == IDC_CONTACTS && c.type != Channel::TYPE_DIRECT)
            continue;
        c.pinned = !m_browsing && m_preferences.pinnedRooms.contains(c.roomId);
        if (m_browsing || !m_preferences.previews || (m_denied && m_room.roomId == c.roomId))
            c.lastPreview.clear();
        auto name = c.ConversationName(m_preferences.roomNotes);
        if (!needle.IsEmpty())
        {
            const auto original = c.DisplayName();
            auto terms = original + " " + c.name + " " + c.peerUsername;
            if (name != original)
                terms += " " + name;
            CString haystack(Utf8ToWide(terms).c_str());
            haystack.MakeLower();
            if (haystack.Find(needle) < 0)
                continue;
        }
        // 只替换列表副本的标题，群资料和复制操作继续使用服务器名称。
        if (c.type != Channel::TYPE_DIRECT)
            c.title = std::move(name);
        if (auto it = m_presence.find(c.roomId); it != m_presence.end())
            c.presence = it->second;
        c.muted = Muted(c);
        if (!select.empty() && c.roomId == select)
            std::erase(m_preferences.collapsed, c.type);
        rows.emplace_back(std::move(c));
    }
    m_filling = true;
    const bool normal = !m_browsing && needle.IsEmpty();
    const auto& collapsed = normal ? m_preferences.collapsed : m_filteredCollapse;
    const auto& desired = select.empty() ? m_room.roomId : select;
    const bool recent =
        m_browsing || m_section == IDC_CHATS ||
        (m_section == IDC_CONTACTS ? m_preferences.recentDirect : m_preferences.recentGrouped);
    const int row = m_list.SetChannels(
        std::move(rows), collapsed, desired, !select.empty(), resetTop, false, !m_browsing && m_section == IDC_GROUPED,
        recent);
    for (int id : {IDC_CHATS, IDC_CONTACTS, IDC_GROUPED, IDC_CATALOG})
        GetDlgItem(id)->Invalidate(FALSE);
    m_drawer.Refresh();
    m_filling = false;
    Channel chosen;
    if ((normal || !select.empty()) && m_list.GetChannelAtRow(row, &chosen) && chosen.roomId != m_room.roomId)
    {
        // 控件里的免打扰图标包含本机设置，业务层始终使用服务器原始值。
        auto it =
            std::find_if(m_rooms.begin(), m_rooms.end(), [&](const Channel& c) { return c.roomId == chosen.roomId; });
        if (it != m_rooms.end())
            Switch(*it);
    }
}

void CMainDlg::OnFilter()
{
    if (!m_ready)
        return;
    GetDlgItem(IDC_CLEAR_FILTER)
        ->ShowWindow((m_mini && !m_room.roomId.empty()) || Text(IDC_FILTER).empty() ? SW_HIDE : SW_SHOWNA);
    if (m_filling)
        return;
    m_filteredCollapse.clear();
    ShowRooms({}, true);
}

void CMainDlg::ToggleGroup(char type)
{
    const bool local = m_browsing || !Trim(Text(IDC_FILTER)).empty();
    auto& folded = local ? m_filteredCollapse : m_preferences.collapsed;
    if (!std::erase(folded, type))
        folded += type;
    ShowRooms();
    if (!local)
        SavePreferences();
}

void CMainDlg::OnChanging(NMHDR* header, LRESULT* result)
{
    auto item = reinterpret_cast<LPNMLISTVIEW>(header);
    *result = m_ready && !m_filling && (item->uChanged & LVIF_STATE) && (item->uNewState & LVIS_SELECTED) &&
              m_list.IsHeaderRow(item->iItem);
}

void CMainDlg::OnChannelChanged(NMHDR* header, LRESULT* result)
{
    *result = 0;
    auto item = reinterpret_cast<LPNMLISTVIEW>(header);
    if (!m_ready || m_filling || !(item->uChanged & LVIF_STATE) || !(item->uNewState & LVIS_SELECTED) ||
        (item->uOldState & LVIS_SELECTED))
        return;
    Channel selected;
    if (m_list.GetChannelAtRow(item->iItem, &selected))
    {
        if (selected.roomId == m_room.roomId)
            return;
        const auto& source = m_browsing ? m_catalog : m_rooms;
        auto it =
            std::find_if(source.begin(), source.end(), [&](const Channel& c) { return c.roomId == selected.roomId; });
        if (it != source.end())
            Switch(*it);
    }
}

void CMainDlg::OnDrawChannel(NMHDR* header, LRESULT* result)
{
    *result = m_list.CustomDrawRow(reinterpret_cast<LPNMLVCUSTOMDRAW>(header));
}

void CMainDlg::UpdateRoomTitle()
{
    auto title = Utf8ToWide(m_room.ConversationName(m_preferences.roomNotes));
    if (m_context)
        title = L"消息上下文 · " + title;
    if (!SingleDirect() && m_room.memberCount >= 0)
        title += L"  (" + std::to_wstring(m_room.memberCount) + L")";
    Set(IDC_CURRENT_CHANNEL, title);
    const auto settings = m_room.type == Channel::TYPE_DIRECT ? L"私聊设置" : L"群聊设置";
    Set(IDC_ROOM_DRAWER, settings);
    m_tooltips.UpdateTipText(settings, GetDlgItem(IDC_ROOM_DRAWER));
    m_tooltips.UpdateTipText(SingleDirect() ? L"查看联系人名片" : settings, GetDlgItem(IDC_CURRENT_CHANNEL));
}

void CMainDlg::Switch(const Channel& next)
{
    CloseContext(false);
    m_pendingToast.clear();
    m_emojiPicker.Close();
    ShowDrawer(false);
    m_searchBar = false;
    CaptureDraft();
    FlushDrafts();
    ++m_epoch;
    ++m_query;
    ResetPreview();
    m_attachmentList = m_localSearch = m_denied = false;
    m_room = next;
    // 公开目录不带个人订阅，从已同步的会话中补上本人的房间管理角色。
    if (m_browsing && next.type == Channel::TYPE_PUBLIC)
    {
        const auto known =
            std::find_if(m_rooms.begin(), m_rooms.end(), [&](const Channel& c) { return c.roomId == next.roomId; });
        if (known != m_rooms.end())
            m_room.roomManager = known->roomManager;
    }
    m_pager.Reset();
    m_messageVersions.Reset();
    m_earlyDeleted.clear();
    m_results.clear();
    m_searchSeen.clear();
    m_live = m_initial = m_loading = m_polling = m_reading = m_needRead = m_fallback = false;
    m_searching = m_search = m_more = false;
    m_unseen = 0;
    m_since = m_nextRead = 0;
    m_nextPoll = GetTickCount64() + 5000;
    Set(IDC_SEARCH_TERM, L"");
    Set(IDC_COMPOSE, m_drafts[next.roomId].text);
    CloseMembers();
    UpdateRoomTitle();
    Set(IDC_CONNECTION, next.roomId.empty() ? L"未选择会话" : L"轮询同步 · 正在订阅");
    m_view.SetMessages({}, !next.roomId.empty());
    m_returnPosition = {};
    m_view.SetEmptyHint(next.roomId.empty() ? L"" : L"正在加载历史消息…");
    Controls();
    m_ddp.Select(m_api->GetSession(), next.roomId);
    if (next.roomId.empty())
        return;
    Status(L"正在加载历史消息…");
    Preview();
    HistoryPage(false);
    if (next.type == Channel::TYPE_DIRECT)
        Profile(next);
    if (m_mini && m_compose.IsWindowEnabled())
        m_compose.SetFocus();
}

void CMainDlg::Browse()
{
    if (m_catalogLoading)
        return;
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
    m_api->GetPublicChannels(Bind([request = ++m_catalogRequest](CMainDlg& ui, const ChannelListOutcome& out) {
        if (ui.Invalid(out.sessionInvalid) || request != ui.m_catalogRequest)
            return;
        ui.m_catalogLoading = false;
        if (!out.success)
            return ui.Status(L"无法获取频道目录", true);
        ui.m_catalog.clear();
        for (const auto& c : out.channels)
            if (c.type == Channel::TYPE_PUBLIC)
                ui.m_catalog.push_back(c);
        ui.m_browsing = true;
        ui.Set(IDC_CATALOG, L"我的会话");
        ui.ShowRooms();
        ui.Status(L"公开频道目录。点击左侧气泡图标返回全部会话。");
    }));
}

void CMainDlg::StartDirect(std::wstring name)
{
    if (name.empty())
        name = Trim(Text(IDC_FILTER));
    if (!name.empty() && name.front() == L'@')
        name.erase(0, 1);
    if (name.empty())
    {
        GetDlgItem(IDC_FILTER)->SetFocus();
        return Status(L"请在左上角输入对方的登录用户名，再点击 + → 发起私聊");
    }
    if (m_starting)
        return;
    m_starting = true;
    m_api->Direct(WideToUtf8(name), Bind([name](CMainDlg& ui, const Action& a) {
                      ui.m_starting = false;
                      if (ui.Invalid(a.sessionInvalid))
                          return;
                      if (!a.success || a.room.roomId.empty())
                          return ui.Status(L"无法发起私聊 " + Utf8ToWide(a.error), true);
                      Channel c = a.room;
                      c.type = Channel::TYPE_DIRECT;
                      c.peerUsername = c.title = WideToUtf8(name);
                      c.subscribed = false;  // 首条私聊发出前，4.8 可能仍返回 open=false。
                      auto it = std::find_if(ui.m_rooms.begin(), ui.m_rooms.end(), [&](const Channel& other) {
                          return other.roomId == c.roomId;
                      });
                      if (it == ui.m_rooms.end())
                          ui.m_rooms.push_back(c);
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
    if (const auto cmd = TrayMenu::Shortcut(*msg); m_ready && !m_closing && cmd != TrayMenu::Command::None)
    {
        if (!(msg->lParam & (1L << 30)))
            RunTrayCommand(cmd);
        return TRUE;
    }
    if (m_ready && m_tooltips.GetSafeHwnd())
        m_tooltips.RelayEvent(msg);
    if (m_ready && m_drawer.IsOpen() &&
        (msg->message == WM_LBUTTONDOWN || msg->message == WM_RBUTTONDOWN || msg->message == WM_NCLBUTTONDOWN) &&
        msg->hwnd != m_drawer.m_hWnd && !m_drawer.IsChild(CWnd::FromHandle(msg->hwnd)) &&
        msg->hwnd != GetDlgItem(IDC_ROOM_DRAWER)->m_hWnd &&
        (!m_hoverCard || (msg->hwnd != m_hoverCard->m_hWnd && !::IsChild(m_hoverCard->m_hWnd, msg->hwnd))))
        ShowDrawer(false);
    if (m_ready && m_drawer.IsOpen() && msg->message == WM_KEYDOWN)
    {
        if (m_drawer.Key(msg))
            return TRUE;
        if (::IsChild(m_drawer.m_hWnd, msg->hwnd) && (msg->wParam == VK_ESCAPE || msg->wParam == VK_RETURN))
            return FALSE;
    }
    if (m_ready && (msg->message == WM_LBUTTONDOWN || msg->message == WM_RBUTTONDOWN) && msg->hwnd != m_members.m_hWnd)
        CloseMembers();
    if (m_ready && !m_closing && msg->hwnd == m_list.m_hWnd &&
        (msg->message == WM_LBUTTONDOWN || msg->message == WM_LBUTTONDBLCLK))
    {
        CPoint pt(msg->pt);
        m_list.ScreenToClient(&pt);
        if (char type = m_list.HeaderType(m_list.HitTest(pt)))
        {
            if (msg->message == WM_LBUTTONDOWN)
                ToggleGroup(type);
            return TRUE;
        }
    }
    if (msg->message == WM_KEYDOWN && m_ready && !m_closing)
    {
        const int id = ::GetDlgCtrlID(msg->hwnd);
        const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (id == IDC_COMPOSE &&
            ((ctrl && msg->wParam == 'V') || (msg->wParam == VK_INSERT && (::GetKeyState(VK_SHIFT) & 0x8000))) &&
            PasteAttachment())
            return TRUE;
        if (ctrl && id == IDC_MESSAGE_LIST && msg->wParam == 'C')
        {
            const auto text = m_view.SelectedText();
            if (!text.empty() && !CopyText(m_hWnd, text))
                Status(L"无法复制到剪贴板", true);
            return TRUE;
        }
        if (id == IDC_COMPOSE && m_members.IsWindowVisible())
        {
            if (msg->wParam == VK_UP || msg->wParam == VK_DOWN || msg->wParam == VK_RETURN || msg->wParam == VK_TAB ||
                msg->wParam == VK_ESCAPE)
            {
                HIMC context = ::ImmGetContext(msg->hwnd);
                const bool composing = context && ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0) > 0;
                if (context)
                    ::ImmReleaseContext(msg->hwnd, context);
                if (composing)
                    return FALSE;
                if (msg->wParam == VK_ESCAPE)
                    CloseMembers();
                else if (msg->wParam == VK_TAB || msg->wParam == VK_RETURN)
                    AcceptMention();
                else
                {
                    const int n = m_members.GetCount();
                    if (n > 0)
                        m_members.SetCurSel((m_members.GetCurSel() + n + (msg->wParam == VK_UP ? -1 : 1)) % n);
                }
                return TRUE;
            }
            if (msg->wParam == VK_LEFT || msg->wParam == VK_RIGHT || msg->wParam == VK_HOME || msg->wParam == VK_END ||
                ctrl)
                CloseMembers();
        }
        if (msg->wParam == VK_F5)
        {
            Refresh();
            Poll();
            return TRUE;
        }
        if (ctrl && msg->wParam == 'F')
        {
            OpenSearch();
            return TRUE;
        }
        if (msg->wParam == VK_ESCAPE)
        {
            if (m_memberDue || m_memberFetching)
                CloseMembers();
            else if (m_search || m_searchBar)
                OnButton(IDC_RETURN_CHAT);
            else if (!m_drafts[m_room.roomId].mode.empty())
                OnButton(IDC_CANCEL_MODE);
            else if (!Text(IDC_FILTER).empty())
                Set(IDC_FILTER, L"");
            else if (!m_room.roomId.empty())
            {
                Switch({});
                ShowRooms();
                Status(L"");
                m_list.SetFocus();
            }
            return TRUE;
        }
        if (msg->wParam == VK_RETURN || (ctrl && msg->wParam == 'A'))
        {
            if (id == IDC_COMPOSE || id == IDC_SEARCH_TERM || id == IDC_FILTER)
            {
                HIMC context = ::ImmGetContext(msg->hwnd);
                const bool composing = context && ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0) > 0;
                if (context)
                    ::ImmReleaseContext(msg->hwnd, context);
                if (composing)
                    return FALSE;
                if (ctrl && msg->wParam == 'A')
                {
                    ::SendMessage(msg->hwnd, EM_SETSEL, 0, -1);
                    return TRUE;
                }
                if (id == IDC_COMPOSE)
                {
                    if (::GetKeyState(VK_SHIFT) & 0x8000)
                        SendDlgItemMessage(id, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"\r\n"));
                    else if (m_memberDue || m_memberFetching)
                    {
                        // 候选尚未返回时，第一次回车只触发查询，避免将未完成的提及发出。
                        if (m_memberDue)
                            FetchMembers(0);
                    }
                    else if (!(msg->lParam & (1L << 30)))
                        Send();
                }
                else if (id == IDC_SEARCH_TERM)
                    Search(false, ctrl);
                else
                {
                    const int first = m_list.FirstChannelRow();
                    if (first >= 0)
                        m_list.SetItemState(first, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                    else
                        StartDirect();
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
    auto enable = [&](int item, bool active) {
        GetDlgItem(item)->EnableWindow(active ? TRUE : FALSE);
    };
    enable(IDC_PROFILE, !m_profileBusy);
    enable(IDC_EMOJI, canWrite);
    enable(IDC_MENTION, canWrite && (m_room.type != Channel::TYPE_DIRECT || m_room.usernames.size() > 2));
    if (!canWrite)
    {
        m_emojiPicker.Close();
        CloseMembers();
    }
    enable(IDC_ATTACH, canWrite);
    enable(IDC_IMAGE_PICK, canWrite);
    enable(IDC_ROOM_FILES, m_initial && !m_denied && !m_room.encrypted);
    enable(IDC_ROOM_INFO, SingleDirect() && !m_denied);
    enable(IDC_ROOM_DRAWER, !m_denied);
    enable(IDC_SEND, canWrite);
    enable(IDC_COMPOSE, canWrite);
    enable(IDC_RETRY, canWrite && failed > 0);
    enable(IDC_SEARCH, m_initial && !m_searching && !m_room.encrypted);
    enable(IDC_LOCAL_SEARCH, CanCache() && !m_searching && !m_cacheBusy);
    enable(IDC_NEXT_PAGE, m_search && m_more && !m_searching);
    enable(IDC_RETURN_CHAT, true);
    enable(IDC_CONTEXT_BACK, true);
    enable(IDC_CONTEXT_RELOAD, m_context && !m_contextLoading);
    Set(IDC_CONTEXT_BACK, m_contextWasSearch ? L"返回搜索结果" : L"返回会话");
    m_tooltips.UpdateTipText(m_contextWasSearch ? L"返回搜索结果" : L"返回会话", GetDlgItem(IDC_CONTEXT_BACK));
    enable(IDC_LATEST, !id.empty());
    enable(IDC_CANCEL_MODE, canWrite && !draft.mode.empty());
    Set(IDC_LATEST, m_unseen ? std::to_wstring(m_unseen) + L" 条新消息" : L"回到最新");
    Set(IDC_SEND, draft.edit.empty() ? L"发送" : L"保存编辑");
    Set(IDC_RETRY, failed ? L"重试 (" + std::to_wstring(failed) + L")" : L"重试");
    std::wstring mode =
        m_search ? L"搜索结果 · 按 Esc 返回会话"
                 : (!draft.mode.empty() ? draft.mode : L"Enter 发送    Shift + Enter 换行");
    if (m_attachmentList)
        mode = L"会话附件 · 向上滚动加载更多 · Esc 返回";
    if (m_search && m_localSearch)
        mode = m_more ? L"本地缓存 · 向上滚动加载更多 · Esc 返回" : L"本地缓存 · Esc 返回";
    if (m_context)
        mode = m_contextLoading ? L"正在加载上下文 · Esc 取消" : L"消息上下文 · 右键其他消息可查看其前后文 · Esc 返回";
    if (!m_search && !m_initial && !m_preview.empty())
        mode = L"本地缓存预览 · 正在等待服务器更新";
    if (m_denied)
        mode = L"会话暂不可访问，按 F5 重试";
    if (m_room.encrypted)
        mode = L"加密会话不支持收发，请使用支持端到端加密的客户端";
    if (m_unseen && !m_search)
        mode = std::to_wstring(m_unseen) + L" 条新消息";
    if (sending)
        mode = L"正在发送 " + std::to_wstring(sending) + L" 条  ·  " + mode;
    if (failed)
        mode = L"有 " + std::to_wstring(failed) + L" 条发送失败  ·  " + mode;
    Set(IDC_MODE, mode);
    if (m_ready && m_panes != Panes())
        Layout();
    if (m_denied)
        ShowDrawer(false);
    m_drawer.Refresh();
}

void CMainDlg::OnButton(UINT id)
{
    if (!m_ready || m_closing)
        return;
    if (id == IDC_CREATE_GROUP)
        return CreateGroup();
    if (m_mini && !m_room.roomId.empty() &&
        (id == IDC_CHATS || id == IDC_CONTACTS || id == IDC_GROUPED || id == IDC_CATALOG))
        Switch({});
    switch (id)
    {
    case IDC_CONTEXT_BACK:
        return CloseContext();
    case IDC_CONTEXT_RELOAD:
        return OpenContext(m_contextTarget);
    case IDC_CHATS:
    case IDC_GROUPED:
    case IDC_CONTACTS:
        return SelectSection(id);
    case IDC_ADD_ROOM:
        return PickNewRoom();
    case IDC_CLEAR_FILTER:
        Set(IDC_FILTER, L"");
        GetDlgItem(IDC_FILTER)->SetFocus();
        return;
    case IDC_THEME:
        m_preferences.autoTheme = false;
        m_preferences.dark = !m_preferences.dark;
        ApplyTheme();
        SavePreferences();
        return;
    case IDC_MINIMIZE:
        ShowWindow(SW_MINIMIZE);
        return;
    case IDC_MAXIMIZE:
        if (m_mini)
            return ToggleMini();
        ShowWindow(IsZoomed() ? SW_RESTORE : SW_MAXIMIZE);
        return;
    case IDC_CLOSE_WINDOW:
        return HideToTray();
    case IDC_TOGGLE_SEARCH:
        return OpenSearch();
    case IDC_ROOM_FILES:
        return Attachments(false);
    case IDC_ROOM_INFO:
        return OnRoomTitle();
    case IDC_ROOM_DRAWER:
        return ShowDrawer(!m_drawer.IsOpen());
    case IDC_IMAGE_PICK:
        return Choose(false, true);
    case IDC_SERVER:
        if (MessageBox(
                L"将结束当前会话。普通文字草稿会保留；编辑、引用、线程回复及文件传输任务不会保留。继续吗？",
                L"切换服务器或账号", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES)
        {
            m_closing = true;
            EndDialog(ID_SWITCH);
        }
        break;
    case IDC_PROFILE:
        EditProfile();
        break;
    case IDC_EMOJI:
        Emoji();
        break;
    case IDC_MENTION:
        Mention({});
        break;
    case IDC_DIRECT:
        StartDirect();
        break;
    case IDC_CATALOG:
        Browse();
        break;
    case IDC_SEARCH:
        Search(false);
        break;
    case IDC_LOCAL_SEARCH:
        Search(false, true);
        break;
    case IDC_NEXT_PAGE:
        if (m_attachmentList)
            Attachments(true);
        else
            Search(true);
        break;
    case IDC_RETURN_CHAT:
        if (m_context)
            return CloseContext();
        m_searchBar = false;
        if (m_search)
            CancelSearch();
        else
            Layout();
        if (m_compose.IsWindowEnabled())
            m_compose.SetFocus();
        break;
    case IDC_SEND:
        Send();
        break;
    case IDC_ATTACH:
        Choose(false);
        break;
    case IDC_DIAGNOSTICS:
        Tools();
        break;
    case IDC_CANCEL_MODE:
    {
        auto& draft = m_drafts[m_room.roomId];
        if (!draft.edit.empty())
            Set(IDC_COMPOSE, L"");
        draft = {};
        CaptureDraft();
        Controls();
        break;
    }
    case IDC_LATEST:
        if (m_context)
            CloseContext();
        if (m_search)
            CancelSearch();
        m_view.ToEnd();
        m_unseen = 0;
        ReadIfVisible();
        Controls();
        break;
    case IDC_RETRY:
    {
        auto& queue = m_failed[m_room.roomId];
        if (queue.empty())
            break;
        const auto p = queue.front();
        const auto epoch = m_epoch;
        auto preview = Utf8ToWide(p.text).substr(0, 140);
        if (!p.file.empty())
            preview = p.file + (preview.empty() ? L"" : L"\n" + preview);
        std::wstring question =
            L"重试发送到 " + p.label + L"？\n\n" + preview +
            L"\n\n若上次超时，请先确认对方没有收到。选择“否”会丢弃此项，“取消”保留待重试。";
        auto choice = MessageBox(question.c_str(), L"重试发送", MB_YESNOCANCEL | MB_DEFBUTTON3);
        if (queue.empty() || m_closing || epoch != m_epoch || p.room != m_room.roomId)
            break;
        if (choice != IDNO && (choice != IDYES || m_denied || m_room.encrypted || m_search))
            break;
        queue.pop_front();
        if (choice == IDYES)
            Submit(p);
        else
            FinishDraft(p);
        Controls();
        break;
    }
    }
}

void CMainDlg::Send()
{
    if (m_room.roomId.empty() || m_search || m_closing || m_denied || m_room.encrypted)
        return;
    auto value = Text(IDC_COMPOSE);
    if (Trim(value).empty())
        return;
    CaptureDraft();
    auto& draft = m_drafts[m_room.roomId];
    Pending p;
    p.room = m_room.roomId;
    p.text = WideToUtf8(draft.quote + value);
    p.reply = draft.reply;
    p.edit = draft.edit;
    p.label = CChannelListCtrl::FormatName(m_room);
    if (draft.mode.empty())
    {
        p.draftVersion = m_savedDrafts[p.room].version;
        FlushDrafts();
    }
    for (size_t at = 0; (at = p.text.find("\r\n", at)) != std::string::npos;)
        p.text.erase(at, 1);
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
    if (p.clipboard)
        m_files.UploadImage(m_api->GetSession(), p.room, p.clipboard, done, p.text);
    else if (!p.file.empty())
        m_files.Upload(m_api->GetSession(), p.room, p.file, done, p.text);
    else if (!p.edit.empty())
        m_api->Edit(p.room, p.edit, p.text, done);
    else
        m_api->SendText(p.room, p.text, p.reply, done);
}

void CMainDlg::Complete(const Pending& p, const Action& a)
{
    if (a.success)
        FinishDraft(p);
    if (Invalid(a.sessionInvalid))
        return;
    auto& count = m_sending[p.room];
    if (count)
        --count;
    if (!a.success)
    {
        m_failed[p.room].push_back(p);
        Status(p.label + L" 发送失败，可在该会话重试  " + Utf8ToWide(a.error), true);
        if (a.status == 401)
            m_nextPoll = 0;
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
        if (!a.message.messageId.empty() && a.message.roomId == p.room && (p.edit.empty() || m_pager.Contains(p.edit)))
            Apply({a.message}, {}, false);
        else
            m_nextPoll = 0;
        if (!m_search && p.edit.empty())
            m_view.ToEnd();
        Status(p.edit.empty() ? L"已发送" : L"编辑已保存");
    }
    Controls();
}

void CMainDlg::OnContextMenu(CWnd* window, CPoint point)
{
    if (window && window->GetSafeHwnd() == m_list.GetSafeHwnd())
    {
        ChannelMenu(point);
        return;
    }
    if (!window || window->GetSafeHwnd() != m_view.GetSafeHwnd())
    {
        CDialogEx::OnContextMenu(window, point);
        return;
    }
    CMessageListCtrl::Part part;
    auto id = m_view.Hit(point, &part);
    const bool readOnly = IsSnapshot() || m_denied || m_room.encrypted;
    const auto* found = FindMessage(id);
    if (!found)
        return;
    const Message m = *found;
    const auto epoch = m_epoch;

    enum
    {
        Copy = 1,
        Reply,
        Edit,
        Remove,
        Download,
        Quote,
        At,
        Quiet,
        Media,
        Link,
        Jump,
        CopySelection,
        Context
    };

    CMenu menu;
    menu.CreatePopupMenu();
    if (!m.isSystem && !m.sender.userId.empty() && m.sender.userId != m_self.userId)
    {
        if (!m_context && !readOnly && !m.sender.username.empty() &&
            (m_room.type != Channel::TYPE_DIRECT || m_room.usernames.size() > 2))
        {
            CString label((L"@ " + Utf8ToWide(m.sender.username)).c_str());
            label.Replace(L"&", L"&&");
            menu.AppendMenu(MF_STRING, At, label);
            if (part == CMessageListCtrl::Part::Avatar)
                menu.SetDefaultItem(At);
        }
        menu.AppendMenu(
            MF_STRING | (m_preferences.mutedUsers.count(m.sender.userId) ? MF_CHECKED : 0), Quiet,
            L"此联系人免打扰（含群聊）");
        menu.AppendMenu(MF_SEPARATOR);
    }
    const auto selection = m_view.SelectedText();
    if (!selection.empty())
        menu.AppendMenu(MF_STRING, CopySelection, L"复制选中文字\tCtrl+C");
    menu.AppendMenu(MF_STRING, Copy, L"复制原文");
    if (!m_attachmentList && !m_denied && !m_room.encrypted && m_search)
        menu.AppendMenu(MF_STRING, Context, L"查看上下文");
    if (!m.quoteId.empty() && !m_denied && !m_room.encrypted)
        menu.AppendMenu(MF_STRING, Jump, L"跳转到引用消息");
    if (!m.WebLinks().empty())
        menu.AppendMenu(MF_STRING, Link, L"打开链接…");
    if (!m_context && !m_attachmentList && !readOnly && !m.isSystem)
        menu.AppendMenu(MF_STRING, Quote, L"引用消息");
    if (!m_context && !m_attachmentList && !readOnly && !m.isSystem && !m_room.encrypted)
        menu.AppendMenu(MF_STRING, Reply, L"在线程中回复");
    if (!readOnly && !m.UploadPath(m_api->GetServerUrl()).empty())
    {
        if (m.MediaType() != Message::Media::File)
            menu.AppendMenu(MF_STRING, Media, m.MediaType() == Message::Media::Image ? L"预览图片" : L"播放视频");
        else
            menu.AppendMenu(MF_STRING, Media, L"查看附件…");
        menu.AppendMenu(MF_STRING, Download, L"附件另存为…");
    }
    if (!m_context && !m_attachmentList && !readOnly && !m.isSystem && !m_room.encrypted &&
        m.sender.userId == m_self.userId)
    {
        if (!m.text.empty())
            menu.AppendMenu(MF_STRING, Edit, L"编辑");
        menu.AppendMenu(MF_STRING, Remove, L"删除…");
    }
    auto action = menu.TrackPopupMenu(TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, point.x, point.y, this);
    if (m_closing || epoch != m_epoch)
        return;
    if (action == Jump)
    {
        OpenContext(m.quoteId);
    }
    else if (action == Context)
        OpenContext(m.messageId);
    else if (action == CopySelection)
    {
        if (!CopyText(m_hWnd, selection))
            Status(L"无法复制到剪贴板", true);
    }
    else if (action == Copy)
    {
        if (!CopyText(m_hWnd, Utf8ToWide(m.text.empty() && m.caption.empty() ? m.attachment : m.Content())))
            Status(L"无法复制到剪贴板", true);
    }
    else if (action == At)
        Mention(m.sender.username);
    else if (action == Quiet)
        Mute(m.sender.userId, true);
    else if (action == Link)
        ActivateMessage(id, true);
    else if (action == Media)
        ViewAttachment(m);
    else if (action == Download)
        Save(m);
    else if (action == Reply || action == Edit || action == Quote)
    {
        if (m_search)
            CancelSearch();
        auto& draft = m_drafts[m_room.roomId];
        if ((action == Edit || !draft.edit.empty()) && !Text(IDC_COMPOSE).empty() &&
            MessageBox(L"替换输入框中的内容？", L"当前草稿", MB_YESNO | MB_DEFBUTTON2) != IDYES)
            return;
        if (m_closing || m_epoch != epoch)
            return;
        QueueDraft(m_room.roomId, {});
        FlushDrafts();
        if (action == Quote)
        {
            if (!draft.edit.empty())
                Set(IDC_COMPOSE, L"");
            draft = {};
            const auto body = m.DisplayBody();
            auto excerpt = Utf8ToWide(body.empty() ? (m.caption.empty() ? m.attachment : m.caption) : body);
            if (excerpt.size() > 220)
            {
                excerpt.resize(220);
                if (IS_HIGH_SURROGATE(excerpt.back()))
                    excerpt.pop_back();
                excerpt += L"…";
            }
            const auto label = Utf8ToWide(m.sender.displayName.empty() ? m.sender.username : m.sender.displayName);
            excerpt = label + L" · " + excerpt;
            for (auto& ch : excerpt)
            {
                if (ch < 32)
                    ch = L' ';
                if (ch == L'@')
                    ch = L'＠';  // 摘录不应再次通知原文中的成员。
            }
            draft.quote = L"> " + excerpt + L"\n\n";
            auto slug = m_room.type == Channel::TYPE_DIRECT ? m_room.peerUsername : m_room.name;
            if (slug.empty())
                slug = m_room.roomId;
            if (!m.messageId.empty() && !slug.empty())
            {
                const auto route =
                    m_room.type == Channel::TYPE_DIRECT ? "/direct/"
                    : m_room.type == Channel::TYPE_PRIVATE
                        ? "/group/"
                        : "/channel/";
                draft.quote = Utf8ToWide(
                    "[ ](" + m_api->GetServerUrl() + route + Api::Escape(slug) + "?msg=" + Api::Escape(m.messageId) +
                    ") ");
            }
            draft.mode = L"引用 " + excerpt;
        }
        else if (action == Reply)
        {
            if (!draft.edit.empty())
                Set(IDC_COMPOSE, L"");
            draft = {};
            draft.reply = m.threadId.empty() ? id : m.threadId;
            draft.mode = L"回复 " + Utf8ToWide(m.sender.displayName) + L"  ·  " + Utf8ToWide(m.Content());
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
        if (MessageBox(L"从服务器删除这条消息？", L"确认删除", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES ||
            epoch != m_epoch || m_closing)
            return;
        m_api->Remove(m.roomId, id, Bind([epoch, id, room = m.roomId](CMainDlg& ui, const Action& a) {
                          if (ui.Invalid(a.sessionInvalid))
                              return;
                          if (ui.m_epoch != epoch)
                          {
                              if (a.success && std::binary_search(ui.m_authorized.begin(), ui.m_authorized.end(), room))
                                  ui.m_store.Save(room, {}, {id});
                              return;
                          }
                          if (!a.success)
                              return ui.Status(L"删除失败  " + Utf8ToWide(a.error), true);
                          ui.Apply({}, {id}, false);
                          ui.Status(L"消息已删除");
                      }));
    }
}

void CMainDlg::Choose(bool dump, bool images)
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
        if (MessageBox(
                (L"本地崩溃转储目录\n" + folder +
                 L"\n\n转储可能含账号、消息和令牌。仅在你信任的支持会话中分享。要选择文件吗？")
                    .c_str(),
                L"诊断", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
            return;
    }
    std::vector<wchar_t> paths;
    DWORD flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!dump)
        flags |= OFN_ALLOWMULTISELECT | OFN_EXPLORER;
    CFileDialog dialog(
        TRUE, nullptr, nullptr, flags,
        dump     ? L"小型转储 (*.dmp)|*.dmp||"
        : images ? L"图片|*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp||"
                 : L"所有文件 (*.*)|*.*||",
        this);
    if (dump)
        dialog.m_ofn.lpstrInitialDir = folder.c_str();
    else
    {
        paths.resize(65536);
        dialog.m_ofn.lpstrFile = paths.data();
        dialog.m_ofn.nMaxFile = static_cast<DWORD>(paths.size());
    }
    if (dialog.DoModal() != IDOK || m_closing || epoch != m_epoch)
        return;
    if (dump)
        return Upload(dialog.GetPathName().GetString(), true);
    auto position = dialog.GetStartPosition();
    while (position && !m_closing && epoch == m_epoch)
        Upload(dialog.GetNextPathName(position).GetString(), false);
}

void CMainDlg::Upload(const std::wstring& path, bool dump)
{
    if (m_closing)
        return;
    if (m_denied)
        return Status(L"会话暂不可访问", true);
    if (m_room.encrypted)
        return Status(L"该会话使用端到端加密，不能上传明文文件", true);
    if (m_room.roomId.empty() || m_search)
        return Status(L"请先选择目标会话", true);
    Pending p;
    p.room = m_room.roomId;
    p.label = CChannelListCtrl::FormatName(m_room);
    p.file = path;
    Message file;
    file.attachment = WideToUtf8(std::filesystem::path(path).filename().wstring());
    if (!dump && file.MediaType() == Message::Media::Image)
        return ConfirmImage(std::move(p));
    auto text = L"将文件发送到 " + p.label + L"？\n\n" + path;
    if (dump || !_wcsicmp(std::filesystem::path(path).extension().c_str(), L".dmp"))
        text += L"\n\n转储可能包含敏感数据，会话内的成员均可访问。";
    if (MessageBox(text.c_str(), L"发送文件", MB_YESNO | MB_DEFBUTTON2) == IDYES && !m_closing && !m_room.encrypted &&
        !m_search && !m_denied && p.room == m_room.roomId)
        Submit(p);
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
        if (epoch != m_epoch || m_closing)
            break;
        Upload(path, false);
    }
}

DownloadProgressCallback CMainDlg::DownloadStatus(const Message& msg, bool preview)
{
    const auto type = msg.MediaType();
    const auto label =
        type == Message::Media::Video ? L"正在下载视频"
        : type == Message::Media::Image
            ? L"正在下载图片"
            : L"正在下载附件";
    return Bind([preview, epoch = m_epoch, query = m_query, label,
                 name = Utf8ToWide(msg.attachment)](CMainDlg& ui, DownloadProgress progress) {
        if (preview && (epoch != ui.m_epoch || query != ui.m_query || ui.m_denied || ui.m_room.encrypted))
            return;
        auto size = [](uint64_t bytes) {
            return Utf8ToWide(Message::FormatSize(bytes));
        };
        std::wstring text = label;
        if (progress.total)
            text += L" " + std::to_wstring(progress.received * 100 / progress.total) + L"%";
        text += L"  ·  " + size(progress.received);
        if (progress.total)
            text += L" / " + size(progress.total);
        ui.Status(text + L"  ·  " + name);
    });
}

void CMainDlg::Save(const Message& msg)
{
    std::wstring safe = Utf8ToWide(msg.attachment);
    for (auto& c : safe)
        if (c < 32 || wcschr(L"\\/:*?\"<>|", c))
            c = L'_';
    if (safe.empty() || safe.size() > 160 || safe == L"." || safe == L"..")
        safe = L"attachment";
    auto session = m_api->GetSession();
    const auto path = msg.UploadPath(session.serverUrl);
    if (path.empty())
        return Status(L"仅可下载本站的上传文件", true);
    const auto epoch = m_epoch;
    CFileDialog dialog(
        FALSE, nullptr, safe.c_str(), OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
        L"所有文件 (*.*)|*.*||", this);
    if (dialog.DoModal() != IDOK || m_closing || epoch != m_epoch || m_denied)
        return;
    Status(L"正在下载附件…");
    m_files.Download(
        session, msg, m_room.ConversationName(m_preferences.roomNotes), std::wstring(dialog.GetPathName().GetString()),
        Bind([](CMainDlg& ui, const Action& a) {
            ui.Status(a.success ? std::wstring(L"附件已保存") : Utf8ToWide(a.error), !a.success);
        }),
        DownloadStatus(msg, false));
}
