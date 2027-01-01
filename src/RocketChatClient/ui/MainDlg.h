#pragma once
#include <afxdlgs.h>
#include <shellapi.h>
#include "resource.h"
#include "ChatLayout.h"
#include "EmojiPicker.h"
#include "FormulaPreview.h"
#include "TrayMenu.h"
#include "TrayLock.h"
#include "TrayAlerts.h"
#include "ChannelListCtrl.h"
#include "MessageListCtrl.h"
#include "MessagePager.h"
#include "MessageVersions.h"
#include "core/ddp/DdpClient.h"
#include "core/net/MediaQueue.h"
#include "core/storage/HistoryStore.h"
#include "core/storage/DraftStore.h"
#include "core/util/CConfig.h"
#include <map>
#include <set>
#include <deque>
#include <memory>

class CMainDlg : public CDialogEx
{
public:
    CMainDlg(RocketChatClientApi* api, CWnd* parent = nullptr);

    enum
    {
        IDD = IDD_ROCKETCHATCLIENT_MAIN,
        ID_SESSION_INVALID = 0x0403,
        ID_SWITCH = 0x0404
    };

protected:
    void DoDataExchange(CDataExchange* dx) override;
    BOOL OnInitDialog() override;
    BOOL PreTranslateMessage(MSG* msg) override;

    void OnOK() override {}

    void OnCancel() override;
    afx_msg void OnClose();
    afx_msg LRESULT OnTray(WPARAM, LPARAM);
    afx_msg LRESULT OnTaskbarCreated(WPARAM, LPARAM);
    afx_msg void OnDrawButton(UINT id, NMHDR* header, LRESULT* result);
    afx_msg void OnComposeChanged();
    afx_msg void AcceptMention();
    afx_msg void OnDestroy();
    afx_msg void OnTimer(UINT_PTR id);
    afx_msg void OnSize(UINT type, int cx, int cy);
    afx_msg void OnPaint();
    afx_msg BOOL OnEraseBkgnd(CDC* dc);
    afx_msg void OnNcCalcSize(BOOL calculate, NCCALCSIZE_PARAMS* params);
    afx_msg LRESULT OnNcHitTest(CPoint point);
    afx_msg void OnRoomTitle();
    afx_msg void OnGetMinMaxInfo(MINMAXINFO* info);
    afx_msg void OnDropFiles(HDROP files);
    afx_msg void OnContextMenu(CWnd* window, CPoint point);
    afx_msg void OnChanging(NMHDR* header, LRESULT* result);
    afx_msg void OnChannelChanged(NMHDR* header, LRESULT* result);
    afx_msg void OnDrawChannel(NMHDR* header, LRESULT* result);
    afx_msg HBRUSH OnCtlColor(CDC* dc, CWnd* wnd, UINT type);
    afx_msg LRESULT OnWork(WPARAM, LPARAM);
    afx_msg void OnFilter();
    afx_msg void OnButton(UINT id);
    DECLARE_MESSAGE_MAP()

private:
    using Api = RocketChatClientApi;
    using Action = Api::Action;
    using History = ChannelHistoryOutcome;
    using Event = DdpClient::Event;
    using Task = std::function<void(CMainDlg&)>;

    // 不在窗口消息中存裸指针。关闭时先断开队列，所有迟到回调直接丢弃。
    struct Mailbox
    {
        HWND hwnd = nullptr;
        std::mutex mutex;
        std::deque<Task> queue;
        void Post(Task task);
    };

    template <class F>
    auto Bind(F handler)
    {
        return [weak = std::weak_ptr<Mailbox>(m_box), handler](auto result) {
            if (auto box = weak.lock())
                box->Post([handler, value = std::move(result)](CMainDlg& ui) { handler(ui, value); });
        };
    }

    struct Draft
    {
        std::wstring text, mode, quote;
        std::string edit, reply;
    };

    struct Pending
    {
        std::string room, text, reply, edit;
        std::wstring file, label;
        MediaQueue::PreviewPtr clipboard;
        UINT64 draftVersion = 0;  ///< 仅清除本次实际消费的普通草稿版本。
    };

    static bool CopyText(HWND owner, const std::wstring& text);
    void Layout();
    void SetupShell();
    void CreateShellFonts();
    void UpdateRoomTitle();
    void OpenSearch();
    void SelectSection(int id);
    void Pin(const std::string& id);
    void ShowContactCard(User peer = {}, const CRect* anchor = nullptr);
    std::shared_ptr<CDialogEx> m_hoverCard;
    CEmojiPicker m_emojiPicker;
    void ShowDrawer(bool open);
    void PickNewRoom();
    bool SingleDirect() const;
    ChatLayout m_layout{};
    CToolTipCtrl m_tooltips;
    CBrush m_captionBrush, m_searchBrush, m_editorBrush;
    CFont m_editFont, m_smallFont, m_chatTitle, m_labelFont;

    struct PaneState
    {
        bool selected, searchBar, results, retry, cancel, singleDirect, writable;
        bool operator==(const PaneState&) const = default;
    } m_panes{};

    PaneState Panes() const;
    int m_section = IDC_CHATS;
    bool m_searchBar = false, m_inboxStatus = false;
    UINT64 m_catalogRequest = 0;

    // 面板使用原生按钮处理焦点和键盘；覆盖聊天区，不触发历史消息重排。
    class CRoomDrawer final : public CWnd
    {
    public:
        bool IsOpen() const { return m_hWnd && ::IsWindowVisible(m_hWnd); }

        /// 打开当前会话的资料，切换会话和收起时使异步请求失效。
        void Open(CMainDlg& owner);
        void Close();
        void Arrange();
        void Refresh();
        bool Key(MSG* msg);

    private:
        enum
        {
            Identity = 200,
            Share,
            Members,
            Tile,
            Announcement = Tile + 15,
            PinRoom,
            QuietRoom,
            QuietUser,
            Files,
            Export,
            ClearScreen,
            LeaveRoom,
            DeleteRoom,
            Back,
            Submit,
            More,
            End
        };

        static constexpr UINT_PTR HOVER_TIMER = 1, SEARCH_TIMER = 2;
        enum class Page
        {
            Overview,
            Roster,
            Details,
            Bulletin
        };
        Page m_page = Page::Overview;
        CMainDlg* m_owner = nullptr;
        CButton m_rows[End - Identity];

        CButton& Row(int id) { return m_rows[id - Identity]; }

        CEdit m_note, m_filter, m_details;
        CListBox m_list;
        CBrush m_fieldBrush, m_listBrush;
        CRect m_grid{}, m_noteBox{}, m_searchBox{}, m_nickname{}, m_announcement{};
        int m_scroll = 0, m_maxScroll = 0, m_wheel = 0, m_tiles = 0;
        int m_hot = -1;
        UINT64 m_hoverDue = 0, m_leaveDue = 0;
        std::string m_roomId;
        Api::GroupResult m_info;
        std::vector<User> m_preview, m_users;
        std::set<std::string> m_seen;
        long long m_count = -1;
        int m_offset = 0;
        bool m_fetching = false, m_more = false, m_writing = false;
        bool m_savingAnnouncement = false;
        std::wstring m_notice, m_announcementError;
        std::string m_query;
        UINT64 m_request = 0, m_searchTicket = 0;
        LRESULT WindowProc(UINT msg, WPARAM wp, LPARAM lp) override;
        void Paint(CDC& dc, CRect area);
        void Draw(const DRAWITEMSTRUCT& item);
        void Activate(int id);
        void Navigate(Page page);
        void Scroll(int position);
        void SaveNote();
        bool CanEditAnnouncement() const;
        void ShowAnnouncement();
        void SaveAnnouncement();
        void ShowDetails();
        void Search();
        void LoadMembers();
        void Invite();
        void Remove(int index);
        void FinishChange(const Action& result);
        void Menu(CPoint point);
        void Hover();
        void DismissCard();
        void Visit(const User& user);
        int MemberAt(CPoint screen);
        bool CanManage() const;
        bool CanDeleteRoom() const;
        bool Active(UINT64 ticket) const;
        std::wstring Count(bool header = false) const;
        std::wstring Input() const;
    } m_drawer;

    void Status(const std::wstring& text, bool error = false);
    bool Invalid(bool invalid);
    bool Focused() const;
    std::wstring Text(int id) const;
    void Set(int id, const std::wstring& value);
    void Refresh();
    void ShowRooms(const std::string& select = {}, bool resetTop = false);
    void ToggleGroup(char type);
    bool SavePreferences();
    void Mute(const std::string& id, bool contact);
    bool Muted(const Channel& c) const;
    bool AddTray();
    void RunTrayCommand(TrayMenu::Command cmd);
    void SetTrayStatus(TrayMenu::Command cmd);
    void ToggleMini();
    void Screenshot();
    void ShowFlashFrame(bool avatar);
    void UpdateFlashIcon();
    void ReconcileFlashes(bool inbox = false);
    void DismissFlash(const std::string& room);
    void FlashMessage(
        const std::string& room,
        const std::string& sender,
        const std::string& id,
        const std::string& username);
    bool CanAlert(const std::string& room, const std::string& sender) const;
    void HideToTray();
    void RestoreWindow(std::string room = {});
    void ChannelMenu(CPoint screen);
    void ExitClient();
    void Switch(const Channel& room);
    void StartDirect(std::wstring name = {});
    class CGroupDlg;
    void CreateGroup();
    class CInviteDlg;
    /// 打开双栏成员选择窗口，使用当前房间快照异步邀请。
    void InviteMembers();
    void ChangeMembership(bool dissolve);
    void ClearScreen();
    std::set<std::string> m_roomActions;
    UINT64 m_roomRevision = 0;
    void Browse();
    void HistoryPage(bool older);
    void Poll();
    void FallbackPage(long long oldest, long long latest, int offset);
    void Apply(const std::vector<Message>& items, const std::vector<std::string>& removed, bool notify);
    void Render(bool follow);
    void ReadIfVisible();
    void Receive(const Event& e);
    void MarkMention(const std::string& room);
    void Alert(
        const std::string& room,
        const std::string& sender,
        const std::string& id,
        std::wstring title,
        std::wstring body,
        bool mentioned,
        const std::string& username = {});
    void Avatars(const std::vector<Message>& items);
    void Profile(const Channel& room);
    void Search(bool next, bool local = false);
    void SearchPage(const std::vector<Message>& messages, bool more);
    void Tools();
    void Attachments(bool next);
    std::shared_ptr<HistoryStore::ExportJob> m_export;
    void ExportHistory(bool allRooms = false);
    void CancelExport();
    bool m_attachmentList = false;
    void Preview();
    void Revoke();
    void ResetPreview();
    bool CanCache() const;
    void CancelSearch();
    void OpenContext(const std::string& messageId);
    void CloseContext(bool restore = true);
    void ApplyContext(const std::vector<Message>& messages, const std::vector<std::string>& removed);
    std::vector<Message> ReconcileSearchMessages(const std::vector<Message>& source) const;
    const std::vector<Message>& VisibleMessages() const;
    void Controls();
    void Send();
    void CaptureDraft();
    void QueueDraft(const std::string& room, std::string text);
    void FlushDrafts();
    void FinishDraft(const Pending& pending);
    void RestoreDrafts(const DraftStore::Result& result);
    void Submit(Pending pending);
    void Complete(const Pending& pending, const Action& result);
    void Upload(const std::wstring& path, bool dump);
    void ConfirmImage(Pending pending);
    void Choose(bool dump, bool images = false);
    void Save(const Message& msg);
    DownloadProgressCallback DownloadStatus(const Message& msg, bool preview);
    void ViewAttachment(Message msg);
    void OpenMedia(const Message& msg);
    void ActivateMessage(const std::string& id, bool links);
    const Message* FindMessage(const std::string& id) const;
    bool IsSnapshot() const;
    void Emoji();
    void EditProfile();
    void Mention(const std::string& username);
    void Insert(const std::wstring& value);
    void CloseMembers();
    bool MentionToken(int& start, int& end, std::wstring& filter) const;
    void FetchMembers(int offset);
    void PositionMembers();

    Api* m_api;
    std::shared_ptr<Mailbox> m_box = std::make_shared<Mailbox>();

    class ComposeEdit final : public CEdit
    {
        LRESULT WindowProc(UINT message, WPARAM wp, LPARAM lp) override;
    } m_compose;

    CFormulaPreview m_formulaPreview;
    CChannelListCtrl m_list;
    CMessageListCtrl m_view;
    CMessageListCtrl::ReadingPosition m_returnPosition;
    CMessageListCtrl::ReadingPosition m_contextReturnPosition;
    std::set<std::string> m_contextCleared;
    CImageList m_spacing;
    CListBox m_members;
    std::vector<std::string> m_memberNames;
    std::wstring m_memberFilter;
    UINT64 m_memberTicket = 0, m_memberDue = 0;
    int m_memberMore = 0;
    bool m_memberFetching = false, m_mediaBusy = false, m_profileBusy = false;
    bool m_tray = false, m_menuOpen = false, m_mini = false;
    WINDOWPLACEMENT m_beforeMini{sizeof(WINDOWPLACEMENT)};
    CTrayLock m_trayLock;
    TrayMenu::Command m_statusAlias = TrayMenu::Command::None;
    TrayAlerts m_flashes;
    std::unique_ptr<std::remove_pointer_t<HICON>, decltype(&::DestroyIcon)> m_flashIcon{nullptr, ::DestroyIcon};
    std::string m_flashSender;
    bool m_flashVisible = false;
    UINT64 m_nextFlash = 0;
    std::string m_account, m_filteredCollapse, m_balloonRoom, m_pendingToast;
    CConfig::ChatPreferences m_preferences;
    void LoadThumbnail();
    void SetBackground(std::wstring path, bool remember);
    void ApplyTheme(bool fontChanged = false);
    void CheckSchedule();
    void ConfigureAttachments(bool convert = false);
    bool m_converting = false;
    ULONGLONG m_nextCleanup = 0;
    void SystemSettings();
    bool PasteAttachment();
    bool m_thumbnailBusy = false;
    UINT64 m_backgroundTicket = 0;
    MediaQueue m_images, m_files, m_thumbnails;
    DdpClient m_ddp;
    HistoryStore m_store;
    DraftStore m_draftStore;
    bool m_persistent = false, m_canPersist = false, m_cacheBusy = true;
    bool m_localSearch = false, m_denied = false;
    UINT64 m_previewTicket = 0;
    std::vector<Message> m_preview;
    std::vector<std::string> m_authorized;
    bool m_checkedSubscriptions = false;
    User m_self;
    std::vector<Channel> m_rooms, m_catalog;
    bool m_browsing = false, m_catalogLoading = false, m_filling = false, m_refreshing = false;
    bool m_error = false, m_closing = false, m_ready = false, m_live = false;
    bool m_loading = false, m_initial = false, m_polling = false, m_reading = false;
    bool m_needRead = false, m_fallback = false, m_search = false, m_searching = false;
    bool m_more = false, m_starting = false, m_hasInbox = false;
    int m_unseen = 0, m_offset = 0;
    UINT64 m_epoch = 0, m_query = 0, m_nextRefresh = 0, m_nextRead = 0;
    UINT64 m_nextPoll = 0, m_nextProfile = 0;
    int m_pollSec = 5, m_refreshSec = 30;
    long long m_since = 0;
    Channel m_room;
    MessagePager m_pager;
    MessagePager m_contextPager;
    bool m_context = false, m_contextLoading = false, m_contextHasPage = false, m_contextWasSearch = false;
    UINT64 m_contextTicket = 0;
    std::string m_contextTarget;
    MessageVersions m_messageVersions;
    std::vector<Message> m_results;
    std::set<std::string> m_searchSeen;
    std::vector<std::string> m_earlyDeleted;
    std::string m_term;
    std::map<std::string, Draft> m_drafts;

    struct SavedDraft
    {
        std::string text;
        UINT64 version = 0;
    };

    std::map<std::string, SavedDraft> m_savedDrafts;
    std::set<std::string> m_touchedDrafts, m_dirtyDrafts;
    UINT64 m_draftSequence = 0, m_draftDue = 0;
    bool m_draftSaveError = false;
    std::map<std::string, std::deque<Pending>> m_failed;
    std::map<std::string, unsigned> m_sending;
    std::map<std::string, UINT64> m_avatarDue, m_profileDue;
    std::map<std::string, std::string> m_presence;
    void ResolveMention();
    std::deque<std::string> m_pendingNames;
    std::set<std::string> m_requestedNames;
    bool m_lookupPending = false;
    std::map<std::string, std::function<void()>> m_hideToast;
    std::map<std::string, long long> m_readThrough;
    bool RememberNotification(const std::string& id);
    std::deque<std::string> m_notificationOrder;
    std::set<std::string> m_notified;
    std::map<std::string, std::pair<UINT64, bool>> m_lastAlert;  // 上次提示的时间及是否为个人提及
};
