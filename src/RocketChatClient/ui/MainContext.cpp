#include "pch.h"
#include "MainDlg.h"
#include "TextConv.h"
#include <algorithm>
#include <climits>

void CMainDlg::OpenContext(const std::string& messageId)
{
    if (messageId.empty() || m_room.roomId.empty() || m_closing || m_denied || m_room.encrypted)
        return;
    if (!m_context)
    {
        m_contextReturnPosition = m_view.Remember();
        m_contextCleared = m_view.ClearedMessages();
        m_contextWasSearch = m_search;
        const auto source = m_messageVersions.Reconcile(VisibleMessages());
        m_messageVersions.Observe(source);
        m_contextPager.SetLatestPage(std::vector<Message>(source.rbegin(), source.rend()), INT_MAX);
        m_contextHasPage = false;
        m_context = true;
        // 上下文是独立的只读视图，不能因滚到此窗口底部上报整间会话已读。
        m_search = true;
    }
    ShowDrawer(false);
    m_contextLoading = true;
    m_contextTarget = messageId;
    const auto ticket = ++m_contextTicket;
    UpdateRoomTitle();
    Controls();
    Layout();
    Status(L"正在加载原消息及前后文… · 按 Esc 取消");
    m_api->MessageContext(
        m_room, messageId, 20, Bind([epoch = m_epoch, ticket, messageId](CMainDlg& ui, const History& out) {
            if (ui.m_closing || ui.m_epoch != epoch || !ui.m_context || ui.m_contextTicket != ticket)
                return;
            if (ui.Invalid(out.sessionInvalid))
                return;
            ui.m_contextLoading = false;
            auto failed = [&](const std::wstring& reason) {
                if (!ui.m_contextHasPage)
                    ui.CloseContext();
                else
                    ui.Controls();
                ui.Status(reason + L"，可再次右键定位重试", true);
            };
            if (!out.success)
                return failed(L"无法加载上下文：" + Utf8ToWide(out.message));
            MessagePager page;
            // 与搜索页共用房间内的版本记录，返回再跳转也不能复活撤回或回退正文。
            const auto messages = ui.m_messageVersions.Reconcile(out.messages);
            ui.m_messageVersions.Observe(messages);
            page.SetLatestPage(messages, INT_MAX);
            if (!page.Contains(messageId))
                return failed(L"原消息已删除或不可访问");
            ui.m_contextPager = std::move(page);
            ui.m_contextHasPage = true;
            // 原来源中已有的消息同步采用上下文发现的新版本，不补入页外消息或推进主历史游标。
            std::vector<Message> updates;
            for (const auto& message : ui.m_contextPager.Messages())
                if (ui.m_pager.Contains(message.messageId))
                    updates.push_back(message);
            ui.m_pager.Merge(updates);
            ui.m_results = ui.ReconcileSearchMessages(ui.m_results);
            if (ui.CanCache())
                ui.m_store.Save(ui.m_room.roomId, ui.m_contextPager.Messages());
            ui.m_view.SetMessages({});
            ui.m_view.Update(ui.m_contextPager.Messages(), false);
            ui.m_view.FocusMessage(messageId);
            ui.m_view.SetFocus();
            ui.Avatars(ui.m_contextPager.Messages());
            ui.Controls();
            ui.Status(L"已定位原消息 · 显示附近 " + std::to_wstring(ui.m_contextPager.Size()) + L" 条消息");
        }));
}

void CMainDlg::CloseContext(bool restore)
{
    ++m_contextTicket;
    if (!m_context)
        return;
    m_context = m_contextLoading = m_contextHasPage = false;
    m_search = m_contextWasSearch;
    m_contextTarget.clear();
    m_contextPager.Reset();
    if (restore)
    {
        m_view.SetMessages({});
        m_view.SetClearedMessages(m_contextCleared);
        if (m_search)
        {
            m_view.SetEmptyHint(L"没有匹配的消息");
            m_view.Update(m_results, false);
        }
        else
            Render(false);
        UpdateRoomTitle();
        Controls();
        Layout();
        m_view.Restore(m_contextReturnPosition);
        m_view.SetFocus();
        Status(m_search ? L"已返回搜索结果" : L"已返回会话原位置");
    }
    m_contextCleared.clear();
    m_contextReturnPosition = {};
}

void CMainDlg::ApplyContext(const std::vector<Message>& messages, const std::vector<std::string>& removed)
{
    if (!m_context)
        return;
    std::vector<Message> updates;
    auto deleted = removed;
    for (const auto& message : messages)
    {
        if (message.roomId != m_room.roomId || message.messageId.empty())
            continue;
        if (message.removed || message.encrypted)
            deleted.push_back(message.messageId);
        else
        {
            if (m_contextPager.Contains(message.messageId))
                updates.push_back(message);
        }
    }
    const auto changes = m_contextPager.Merge(updates, deleted);
    if (changes.changed)
    {
        m_view.Update(m_contextPager.Messages(), false);
        if (std::find(deleted.begin(), deleted.end(), m_contextTarget) != deleted.end())
            Status(L"正在查看的原消息已删除或不可访问", true);
    }
}
