#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include <algorithm>
#include <chrono>

namespace
{
constexpr int Page = 50;

long long WallTime()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
}

void CMainDlg::HistoryPage(bool older)
{
    if (m_room.roomId.empty() || m_loading || (m_search && (older || !m_localSearch)) ||
        (older && (!m_pager.HasMore() || m_pager.Empty())))
        return;
    m_loading = true;
    const auto timestamp = older ? m_pager.Messages().front().timestampMs : 0;
    const auto offset = older ? m_pager.BoundaryCount() : 0;
    // 取同一毫秒内已加载的记录数作为 offset，可翻过时间戳完全相同的整页。
    m_api->History(
        m_room, timestamp, 0, offset, Page, Bind([epoch = m_epoch, older](CMainDlg& ui, const History& out) {
            if (ui.Invalid(out.sessionInvalid) || ui.m_epoch != epoch)
                return;
            ui.m_loading = false;
            if (!out.success)
            {
                if (out.httpStatusCode == 401 || out.httpStatusCode == 403 || out.httpStatusCode == 404)
                {
                    ui.Revoke();
                    return ui.Status(L"暂时无权访问或会话不存在，已清除此会话缓存", true);
                }
                if (!ui.m_search)
                    ui.Status(
                        (ui.m_preview.empty() ? L"读取历史失败  " : L"当前为缓存预览，重试中  ") +
                            Utf8ToWide(out.message),
                        true);
                if (!ui.m_search)
                {
                    if (!older && !ui.m_view.GetRowCount())
                        ui.m_view.SetMessages({});
                    ui.m_view.SetEmptyHint(L"暂时无法读取历史，按 F5 重试");
                }
                ui.m_nextPoll = GetTickCount64() + 5000;
                return;
            }
            const bool follow = !older && (ui.m_view.GetRowCount() == 0 || ui.m_view.AtEnd());
            ui.m_denied = false;
            ui.ResetPreview();
            std::vector<Message> page;
            std::set<std::string> ids;
            for (const auto& m : out.messages)
                if (m.roomId == ui.m_room.roomId && !m.messageId.empty() && ids.insert(m.messageId).second)
                    page.push_back(m);
            std::stable_sort(page.begin(), page.end(), [](const Message& a, const Message& b) {
                return a.timestampMs > b.timestampMs;
            });
            if (older)
            {
                ui.m_pager.PrependOlderPage(page, Page);
                if (ui.CanCache())
                    ui.m_store.Save(ui.m_room.roomId, page);
            }
            else
            {
                // DDP 可能早于首页到达。首页落地后重放这些增量，保留已删除 ID。
                auto early = ui.m_pager.Messages();
                ui.m_pager.SetLatestPage(page, Page);
                ui.m_pager.Merge(early, ui.m_earlyDeleted);
                if (ui.CanCache())
                {
                    auto records = ui.m_pager.Messages();
                    for (const auto& m : page)
                        if (m.removed)
                            ui.m_earlyDeleted.push_back(m.messageId);
                    // Do not infer gaps from a partial or malformed response. Only evict
                    // absent rows in the confirmed range of an unbounded newest page.
                    const auto after = page.empty() ? 0LL : page.back().timestampMs;
                    const auto through =
                        out.serverTimeMs > 0 ? out.serverTimeMs : (page.empty() ? 0LL : page.front().timestampMs);
                    ui.m_store.SaveLatest(
                        ui.m_room.roomId, std::move(records), ui.m_earlyDeleted,
                        page.size() == out.messages.size() ? after : -1LL, through);
                }
                ui.m_earlyDeleted.clear();
                ui.m_initial = true;
                ui.m_needRead = ui.m_room.unreadCount > 0 || !ui.m_pager.Empty();
                const auto reference =
                    out.serverTimeMs
                        ? out.serverTimeMs
                        : (!page.empty() && page.front().timestampMs > 0 ? page.front().timestampMs : WallTime());
                ui.m_since = (std::max)(1LL, reference - 5000);
                ui.m_nextPoll = GetTickCount64() + 1000;
            }
            ui.Avatars(page);
            if (!ui.m_search)
            {
                ui.Render(follow);
                ui.Status(
                    L"已加载 " + std::to_wstring(ui.m_pager.Size()) +
                    (ui.m_pager.HasMore() ? L" 条 · 向上滚动加载更早消息" : L" 条 · 已到最早消息"));
            }
            ui.Controls();
            ui.ReadIfVisible();
        }));
}

void CMainDlg::Poll()
{
    if (m_polling || m_room.roomId.empty())
        return;
    if (!m_initial)
    {
        HistoryPage(false);
        return;
    }
    m_nextPoll = GetTickCount64() + m_pollSec * 1000ULL;
    m_polling = true;
    if (m_fallback)
    {
        FallbackPage(m_since, 0, 0);
        return;
    }
    m_api->Sync(m_room.roomId, m_since, Bind([epoch = m_epoch](CMainDlg& ui, const History& out) {
                    if (ui.Invalid(out.sessionInvalid) || ui.m_epoch != epoch)
                        return;
                    if (!out.success &&
                        (out.httpStatusCode == 400 || out.httpStatusCode == 403 || out.httpStatusCode == 404 ||
                         out.httpStatusCode == 405 || out.httpStatusCode == 200))
                    {
                        ui.m_fallback = true;
                        ui.FallbackPage(ui.m_since, 0, 0);
                        return;
                    }
                    ui.m_polling = false;
                    if (!out.success)
                    {
                        ui.Status(L"增量同步失败，将自动重试  " + Utf8ToWide(out.message), true);
                        if (out.httpStatusCode == 429)
                            ui.m_nextPoll = GetTickCount64() + 30000;
                        return;
                    }
                    ui.Apply(out.messages, out.deleted, true);
                    // 只让已完成的 REST 窗口推进游标，推送与发送回执不能跳过断线期间的消息。
                    auto through = out.serverTimeMs;
                    if (!through)
                    {
                        for (const auto& m : out.messages)
                            through = (std::max)(through, m.updatedMs);
                    }
                    ui.m_since = (std::max)(ui.m_since, through - 3000);
                }));
}

void CMainDlg::FallbackPage(long long oldest, long long latest, int offset)
{
    m_api->History(
        m_room, latest, oldest, offset, Page,
        Bind([epoch = m_epoch, oldest, latest, offset](CMainDlg& ui, const History& out) {
            if (ui.Invalid(out.sessionInvalid) || ui.m_epoch != epoch)
                return;
            if (!out.success)
            {
                ui.m_polling = false;
                if (out.httpStatusCode == 401 || out.httpStatusCode == 403 || out.httpStatusCode == 404)
                    ui.Revoke();
                ui.Status(L"历史增量暂不可用，将自动重试", true);
                return;
            }
            ui.Apply(out.messages, {}, true);
            const auto high =
                latest ? latest : (out.messages.empty() ? out.serverTimeMs : out.messages.front().timestampMs);
            if (out.messages.size() >= Page && high)
            {
                ui.FallbackPage(oldest, high, offset + static_cast<int>(out.messages.size()));
                return;
            }
            ui.m_since = (std::max)(ui.m_since, high - 3000);
            ui.m_polling = false;
        }));
}

void CMainDlg::Render(bool follow)
{
    if (m_search)
        return;
    m_view.SetEmptyHint(m_room.roomId.empty() ? L"" : m_initial ? L"本会话暂无消息" : L"正在加载…");
    m_view.Update(!m_initial && !m_preview.empty() ? m_preview : m_pager.Messages(), follow);
    if (follow)
        m_unseen = 0;
}

void CMainDlg::Apply(const std::vector<Message>& items, const std::vector<std::string>& removed, bool notify)
{
    if (m_denied)
        return;
    std::vector<Message> valid;
    for (auto& m : items)
    {
        if (m.roomId != m_room.roomId)
            continue;
        valid.push_back(m);
        if (!m_initial && m.removed)
            m_earlyDeleted.push_back(m.messageId);
    }
    // 变更记录随房间保留，保护尚未加载的搜索页以及返回后再次打开的上下文。
    m_messageVersions.Observe(valid, removed);
    ApplyContext(valid, removed);
    if (!m_initial)
        m_earlyDeleted.insert(m_earlyDeleted.end(), removed.begin(), removed.end());
    if (CanCache())
        m_store.Save(m_room.roomId, valid, removed);
    if (!m_initial && (!valid.empty() || !removed.empty()))
    {
        // 首页响应之前的推送只修订正在显示的快照，不能让单条推送清空整个缓存视口。
        ++m_previewTicket;
        if (!m_preview.empty())
        {
            std::erase_if(m_preview, [&](const Message& m) {
                return std::find(removed.begin(), removed.end(), m.messageId) != removed.end();
            });
            for (const auto& m : valid)
            {
                auto same = [&](const Message& old) {
                    return old.messageId == m.messageId;
                };
                auto it = std::find_if(m_preview.begin(), m_preview.end(), same);
                if (m.removed || m.encrypted)
                {
                    if (it != m_preview.end())
                        m_preview.erase(it);
                }
                else if (it == m_preview.end())
                    m_preview.push_back(m);
                else if (it->updatedMs <= m.updatedMs)
                    *it = m;
            }
            std::stable_sort(m_preview.begin(), m_preview.end(), [](const auto& a, const auto& b) {
                return a.timestampMs < b.timestampMs;
            });
            if (!m_search)
                m_view.Update(m_preview, m_view.AtEnd());
        }
    }
    bool follow = !m_search && m_view.AtEnd();
    const auto diff = m_pager.Merge(valid, removed);
    if (m_search)
    {
        // A cache read may already have finished on the worker while the UI
        // received a more recent delete or edit. Never append that stale page.
        if (m_localSearch && m_searching &&
            (!removed.empty() || std::any_of(valid.begin(), valid.end(), [](const Message& m) {
                return m.removed || m.isEdited || m.encrypted;
            })))
        {
            ++m_query;
            m_searching = m_more = false;
            if (!m_context)
            {
                m_view.SetEmptyHint(L"消息有变化，请重新搜索");
                Status(L"消息已更新，请再次点击本地搜索");
            }
            Controls();
        }
        bool changed = false;
        auto last = std::remove_if(m_results.begin(), m_results.end(), [&](Message& old) {
            if (std::find(removed.begin(), removed.end(), old.messageId) != removed.end())
                return true;
            for (const auto& m : valid)
            {
                if (m.messageId != old.messageId || m.updatedMs < old.updatedMs)
                    continue;
                if (m.removed || m.encrypted)
                    return true;
                if (m_localSearch && (m.text != old.text || m.caption != old.caption || m.attachment != old.attachment))
                    return true;
                if (m.text != old.text || m.caption != old.caption || m.mentions != old.mentions ||
                    m.isEdited != old.isEdited)
                {
                    old = m;
                    changed = true;
                }
            }
            return false;
        });
        if (changed || last != m_results.end())
        {
            m_results.erase(last, m_results.end());
            if (!m_context)
                m_view.Update(m_results, false);
        }
    }
    if (!diff.changed)
        return;
    for (const auto& m : diff.added)
    {
        if (m.sender.userId == m_self.userId || m.isSystem || m.removed ||
            (m.timestampMs > 0 && m.timestampMs <= m_readThrough[m.roomId]))
            continue;
        m_needRead = true;
        if (!follow)
            ++m_unseen;
        if (notify && m_initial && !m.isEdited)
        {
            auto title = CChannelListCtrl::FormatName(m_room);
            if (m_room.type != Channel::TYPE_DIRECT)
                title += L"  ·  " + Utf8ToWide(m.sender.displayName);
            const bool mentioned = m.Mentions(m_self.userId, m_self.username);
            auto body = m.DisplayBody();
            if (body.empty())
                body = m.caption.empty() ? m.attachment : m.caption;
            Alert(m.roomId, m.sender.userId, m.messageId, title, Utf8ToWide(body), mentioned, m.sender.username);
        }
    }
    if (m_initial && CanCache())
    {
        for (auto& room : m_rooms)
            if (room.roomId == m_room.roomId)
            {
                if (!m_pager.Empty())
                {
                    const auto& latest = m_pager.Messages().back();
                    room.SetLastPreview(latest);
                    room.lastMessageTsSec = latest.timestampMs / 1000;
                }
                else
                    room.lastPreview.clear();
                ShowRooms();
                break;
            }
    }
    Avatars(diff.added);
    Render(follow);
    Controls();
    ReadIfVisible();
}

void CMainDlg::ReadIfVisible()
{
    if (!m_initial || m_search || !m_view.AtEnd() || !Focused())
        return;
    DismissFlash(m_room.roomId);
    if (!m_needRead || !m_room.subscribed)
        return;
    // 历史页可能先于同一批 DDP 通知到达。离开会话后也要忽略已读消息的迟到提醒。
    const auto& records = m_pager.Messages();
    auto& through = m_readThrough[m_room.roomId];
    if (!records.empty())
        through = (std::max)(through, records.back().timestampMs);
    if (m_reading || GetTickCount64() < m_nextRead)
        return;
    for (size_t i = records.size() > 100 ? records.size() - 100 : 0; i < records.size(); ++i)
        RememberNotification(records[i].messageId);
    m_needRead = false;
    m_reading = true;
    m_nextRead = GetTickCount64() + 1500;
    m_api->Read(m_room.roomId, Bind([epoch = m_epoch](CMainDlg& ui, const Action& result) {
                    if (ui.Invalid(result.sessionInvalid) || ui.m_epoch != epoch)
                        return;
                    ui.m_reading = false;
                    if (!result.success)
                    {
                        ui.m_nextRead = GetTickCount64() + 15000;
                        ui.m_needRead = true;
                        return;
                    }
                    if (ui.m_needRead || !ui.m_room.unreadCount)
                        return;
                    for (auto& c : ui.m_rooms)
                        if (c.roomId == ui.m_room.roomId)
                            c.unreadCount = c.userMentions = 0;
                    ui.m_room.unreadCount = ui.m_room.userMentions = 0;
                    ui.ShowRooms();
                }));
}

void CMainDlg::MarkMention(const std::string& room)
{
    if (room.empty() || (room == m_room.roomId && Focused() && !m_search && m_view.AtEnd()))
        return;
    // DDP 常比订阅刷新先到。只标记存在提及，实际数量以下一次 subscriptions.get 为准。
    for (auto& c : m_rooms)
    {
        if (c.roomId != room || c.userMentions)
            continue;
        c.userMentions = 1;
        c.unreadCount = (std::max)(1, c.unreadCount);
        if (room == m_room.roomId)
        {
            m_room.userMentions = c.userMentions;
            m_room.unreadCount = c.unreadCount;
        }
        ShowRooms();
        break;
    }
}

void CMainDlg::Receive(const Event& e)
{
    switch (e.kind)
    {
    case Event::Online:
        if (e.room != m_room.roomId)
            break;
        m_live = true;
        Set(IDC_CONNECTION, L"●  实时在线");
        m_nextPoll = 0;
        break;
    case Event::Offline:
        m_live = false;
        Set(IDC_CONNECTION, L"○  轮询同步 · 自动重连中");
        break;
    case Event::Refresh:
        m_nextRefresh = (std::min<UINT64>)(m_nextRefresh, GetTickCount64() + 1600);
        break;
    case Event::Incoming:
        if (e.room == m_room.roomId)
            Apply({e.message}, {}, true);
        break;
    case Event::Deleted:
        if (!e.id.empty() &&
            m_flashes.RemoveIf([&](const auto& entry) { return entry.room == e.room && entry.id == e.id; }))
            UpdateFlashIcon();
        if (e.room == m_room.roomId && !e.id.empty())
            Apply({}, {e.id}, false);
        else if (!e.id.empty() && std::binary_search(m_authorized.begin(), m_authorized.end(), e.room))
            m_store.Save(e.room, {}, {e.id});
        break;
    case Event::Notification:
        // 比较服务端时间，避免本机时钟偏差。缺少时间戳时依然按消息 ID 去重。
        if (auto seen = m_readThrough.find(e.room);
            seen != m_readThrough.end() && e.message.timestampMs > 0 && e.message.timestampMs <= seen->second)
            break;
        if (e.room == m_room.roomId && m_initial && Focused() && !m_search && m_view.AtEnd())
            RememberNotification(e.id);
        else if (e.room != m_room.roomId || !m_initial)
        {
            const bool mentioned = e.message.Mentions(m_self.userId, m_self.username);
            if (mentioned || !e.title.empty() || !e.body.empty())
                Alert(
                    e.room, e.sender, e.id, Utf8ToWide(e.title), Utf8ToWide(e.body), mentioned,
                    e.message.sender.username);
        }
        break;
    }
}

void CMainDlg::ResolveMention()
{
    // 每次只发一个缺失资料请求，同一登录期间不反复查询不存在的用户。
    if (m_lookupPending || m_pendingNames.empty())
        return;
    auto name = std::move(m_pendingNames.front());
    m_pendingNames.pop_front();
    if (m_view.HasName(name))
        return;
    m_lookupPending = true;
    m_api->Profile({}, name, Bind([](CMainDlg& ui, const Action& result) {
                       ui.m_lookupPending = false;
                       if (ui.Invalid(result.sessionInvalid) || !result.success ||
                           !ui.m_view.RememberName(result.user.username, result.user.displayName))
                           return;
                       if (ui.m_context)
                           ui.m_view.Update(ui.m_contextPager.Messages(), false);
                       else if (ui.m_search)
                           ui.m_view.Update(ui.m_results, false);
                       else
                           ui.Render(ui.m_view.AtEnd());
                   }));
}

void CMainDlg::Avatars(const std::vector<Message>& items)
{
    const auto now = GetTickCount64();
    const auto session = m_api->GetSession();
    for (const auto& m : items)
    {
        const auto& u = m.sender;
        m_view.RememberName(u.username, u.displayName);
        if (!m.isSystem && !m.removed && !m.encrypted)
        {
            for (const auto& [name, display] : m.mentionNames)
                m_view.RememberName(name, display);
            for (const auto& name : m.MentionNames())
                if (!m_view.HasName(name) && m_pendingNames.size() < 64 && m_requestedNames.size() < 4096 &&
                    m_requestedNames.insert(name).second)
                    m_pendingNames.push_back(name);
        }
        if (u.userId.empty() || u.username.empty() || m_avatarDue[u.userId] > now)
            continue;
        m_avatarDue[u.userId] = now + 24 * 3600000ULL;
        m_images.Avatar(
            session, u.userId, u.username, Bind([id = u.userId](CMainDlg& ui, const MediaQueue::Pixels& data) {
                if (!data.empty())
                {
                    ui.m_view.Avatar(id, data);
                    if (const auto latest = ui.m_flashes.Latest();
                        latest && latest->sender == id && ui.m_preferences.previews)
                        ui.UpdateFlashIcon();
                    ui.m_list.Invalidate(FALSE);
                    if (id == ui.m_self.userId)
                        ui.GetDlgItem(IDC_PROFILE)->Invalidate(FALSE);
                    ui.m_drawer.Refresh();
                }
                else
                    ui.m_avatarDue[id] = GetTickCount64() + 60000;
            }));
    }
}

void CMainDlg::Profile(const Channel& room)
{
    const auto now = GetTickCount64();
    if (m_profileDue[room.roomId] > now)
        return;
    m_profileDue[room.roomId] = now + 90000;
    if (room.peerId.empty() && room.peerUsername.empty())
        return;
    m_api->Profile(room.peerId, room.peerUsername, Bind([id = room.roomId](CMainDlg& ui, const Action& a) {
                       if (ui.Invalid(a.sessionInvalid) || !a.success || a.user.userId.empty())
                           return;
                       ui.m_presence[id] = a.user.status;
                       for (auto& target : ui.m_rooms)
                           if (target.roomId == id && target.peerId.empty() && !target.peerUsername.empty() &&
                               target.peerUsername == a.user.username && target.usernames.size() <= 2)
                           {
                               target.peerId = a.user.userId;
                               if (id == ui.m_room.roomId)
                                   ui.m_room.peerId = target.peerId;
                               ui.ShowRooms();
                               break;
                           }
                       if (!ui.m_browsing)
                           ui.m_list.SetPresence(id, a.user.status);
                       Message item;
                       item.sender = a.user;
                       ui.Avatars({item});
                   }));
}

void CMainDlg::Search(bool next, bool local)
{
    if (m_context)
        CloseContext();
    if (next && m_attachmentList)
    {
        Attachments(true);
        return;
    }
    if (next)
        local = m_localSearch;
    if (m_room.roomId.empty() || m_room.encrypted || m_searching || m_denied)
        return;
    if (local ? (!CanCache() || m_cacheBusy) : !m_initial)
        return;
    CString term(Text(IDC_SEARCH_TERM).c_str());
    term.Trim();
    if (term.IsEmpty() && !local && !next)
    {
        if (m_search)
            CancelSearch();
        return;
    }
    if (!m_search)
        m_returnPosition = m_view.Remember();
    m_attachmentList = false;
    const auto query = next ? m_term : WideToUtf8(term.GetString());
    if (!next || local != m_localSearch || query != m_term)
    {
        m_term = query;
        m_offset = 0;
        m_results.clear();
        m_searchSeen.clear();
        m_more = false;
        m_view.SetMessages({});
    }
    m_localSearch = local;
    m_searching = m_search = true;
    m_view.SetEmptyHint(m_term.empty() ? L"正在读取本地缓存…" : L"正在搜索…");
    Controls();
    const auto number = ++m_query;
    if (local)
    {
        Status(m_term.empty() ? L"正在读取本地缓存…" : L"正在搜索当前会话的本地缓存…");
        m_store.Read(
            m_room.roomId, m_term, m_offset, Page, Bind([number](CMainDlg& ui, const HistoryStore::Result& out) {
                if (ui.m_query != number)
                    return;
                ui.m_searching = false;
                if (!out.success)
                {
                    if (!ui.m_context)
                    {
                        ui.m_view.SetEmptyHint(L"本地缓存暂不可用");
                        ui.Status(L"本地搜索失败，可改用在线搜索", true);
                    }
                    ui.Controls();
                    return;
                }
                ui.SearchPage(out.messages, out.more);
            }));
        return;
    }

    Status(L"正在搜索服务器历史…");
    m_api->Search(m_room.roomId, m_term, m_offset, Bind([number](CMainDlg& ui, const History& out) {
                      if (ui.Invalid(out.sessionInvalid) || ui.m_query != number)
                          return;
                      ui.m_searching = false;
                      if (!out.success)
                      {
                          if (!ui.m_context)
                          {
                              ui.m_view.SetEmptyHint(L"搜索失败，可修改关键字重试");
                              ui.Status(L"搜索失败  " + Utf8ToWide(out.message), true);
                          }
                          ui.Controls();
                          return;
                      }
                      ui.SearchPage(out.messages, out.messages.size() >= Page);
                  }));
}

std::vector<Message> CMainDlg::ReconcileSearchMessages(const std::vector<Message>& source) const
{
    auto messages = m_messageVersions.Reconcile(source);
    if (m_localSearch)
    {
        std::map<std::string, const Message*> previous;
        for (const auto& message : source)
            previous.emplace(message.messageId, &message);
        // 缓存搜索只保留查询时匹配的正文，已改变的内容交给下一次查询重新匹配。
        std::erase_if(messages, [&](const Message& message) {
            const auto& old = *previous.at(message.messageId);
            return old.text != message.text || old.caption != message.caption || old.attachment != message.attachment;
        });
    }
    return messages;
}

void CMainDlg::SearchPage(const std::vector<Message>& page, bool more)
{
    const bool first = m_offset == 0;
    // 服务端偏移按原始返回条数推进，不能因撤回过滤而重复请求同一页。
    m_offset += static_cast<int>(page.size());
    std::vector<Message> currentRoom;
    for (const auto& message : page)
        if (message.roomId == m_room.roomId)
            currentRoom.push_back(message);
    const auto messages = ReconcileSearchMessages(currentRoom);
    m_messageVersions.Observe(messages);
    m_results = ReconcileSearchMessages(m_results);
    if (!m_localSearch && CanCache())
        m_store.Save(m_room.roomId, messages);
    std::set<std::string> existing;
    for (const auto& m : m_results)
        existing.insert(m.messageId);
    // 整页可能都已撤回；用原始 ID 判断分页是否推进，不能因此丢失后续页。
    bool advanced = false;
    for (const auto& message : currentRoom)
        if (!message.messageId.empty() && m_searchSeen.insert(message.messageId).second)
            advanced = true;
    for (const auto& m : messages)
        if (existing.insert(m.messageId).second)
            m_results.push_back(m);
    m_more = more && advanced;
    std::stable_sort(m_results.begin(), m_results.end(), [](const auto& a, const auto& b) {
        return a.timestampMs < b.timestampMs;
    });
    Avatars(messages);
    if (m_context)
    {
        Controls();
        return;
    }
    m_view.SetEmptyHint(
        m_term.empty() ? L"当前会话尚无本地记录"
                       : (m_localSearch ? L"本地缓存没有匹配记录，可使用在线搜索" : L"没有找到匹配的消息"));
    m_view.Update(m_results, first);
    Status(
        std::wstring(m_localSearch ? L"本地缓存" : L"在线搜索") + L" · 找到 " + std::to_wstring(m_results.size()) +
        L" 条消息，按 Esc 返回会话");
    Controls();
}

void CMainDlg::CancelSearch()
{
    if (m_context)
        return CloseContext();
    m_searchBar = false;
    ++m_query;
    m_attachmentList = m_searching = m_search = m_localSearch = m_more = false;
    m_results.clear();
    m_searchSeen.clear();
    Set(IDC_SEARCH_TERM, L"");
    Render(false);
    m_view.Restore(m_returnPosition);
    m_returnPosition = {};
    Controls();
    Status(L"已返回会话");
}
