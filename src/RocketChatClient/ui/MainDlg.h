#pragma once
#include <afxdlgs.h>
#include <shellapi.h>
#include "resource.h"
#include "ChannelListCtrl.h"
#include "MessageListCtrl.h"
#include "MessagePager.h"
#include "core/ddp/DdpClient.h"
#include "core/net/MediaQueue.h"
#include "core/storage/HistoryStore.h"
#include <map>
#include <set>
#include <deque>
#include <memory>

class CMainDlg : public CDialogEx
{
public:
    CMainDlg(RocketChatClientApi* api, CWnd* parent = nullptr);
    enum { IDD = IDD_ROCKETCHATCLIENT_MAIN, ID_SESSION_INVALID = 0x0403, ID_SWITCH = 0x0404 };

protected:
    void DoDataExchange(CDataExchange* dx) override;
    BOOL OnInitDialog() override;
    BOOL PreTranslateMessage(MSG* msg) override;
    void OnOK() override {}
    afx_msg void OnDestroy();
    afx_msg void OnTimer(UINT_PTR id);
    afx_msg void OnSize(UINT type, int cx, int cy);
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
    template<class F> auto Bind(F handler)
    {
        return [weak = std::weak_ptr<Mailbox>(m_box), handler](auto result) {
            if (auto box = weak.lock())
                box->Post([handler, value = std::move(result)](CMainDlg& ui) { handler(ui, value); });
        };
    }
    struct Draft
    {
        std::wstring text, mode;
        std::string edit, reply;
    };
    struct Pending
    {
        std::string room, text, reply, edit;
        std::wstring file, label;
    };
    void Layout();
    void Status(const std::wstring& text, bool error = false);
    bool Invalid(bool invalid);
    bool Focused() const;
    std::wstring Text(int id) const;
    void Set(int id, const std::wstring& value);
    void Refresh();
    void ShowRooms(const std::string& select = {});
    void Switch(const Channel& room);
    void StartDirect();
    void Browse();
    void HistoryPage(bool older);
    void Poll();
    void FallbackPage(long long oldest, long long latest, int offset);
    void Apply(const std::vector<Message>& items, const std::vector<std::string>& removed, bool notify);
    void Render(bool follow);
    void ReadIfVisible();
    void Receive(const Event& e);
    void Alert(const std::string& id, std::wstring title, std::wstring body);
    void Avatars(const std::vector<Message>& items);
    void Profile(const Channel& room);
    void Search(bool next, bool local = false);
    void SearchPage(const std::vector<Message>& messages, bool more);
    void Tools();
    void Preview();
    void Revoke();
    void ResetPreview();
    bool CanCache() const;
    void CancelSearch();
    void Controls();
    void Send();
    void Submit(Pending pending);
    void Complete(const Pending& pending, const Action& result);
    void Upload(const std::wstring& path, bool dump);
    void Choose(bool dump);
    void Save(const Message& msg);

    Api* m_api;
    std::shared_ptr<Mailbox> m_box = std::make_shared<Mailbox>();
    CChannelListCtrl m_list;
    CMessageListCtrl m_view;
    CImageList m_spacing;
    MediaQueue m_images, m_files;
    DdpClient m_ddp;
    HistoryStore m_store;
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
    UINT64 m_nextPoll = 0, m_nextProfile = 0, m_lastAlert = 0;
    int m_pollSec = 5, m_refreshSec = 30;
    long long m_since = 0;
    Channel m_room;
    MessagePager m_pager;
    std::vector<Message> m_results;
    std::vector<std::string> m_earlyDeleted;
    std::string m_term;
    std::map<std::string, Draft> m_drafts;
    std::map<std::string, std::deque<Pending>> m_failed;
    std::map<std::string, unsigned> m_sending;
    std::map<std::string, UINT64> m_avatarDue, m_profileDue;
    std::map<std::string, std::string> m_presence;
    std::set<std::string> m_notified;
};
