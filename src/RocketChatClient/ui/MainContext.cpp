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
        const auto& source = VisibleMessages();
        m_contextPager.SetLatestPage(std::vector<Message>(source.rbegin(), source.rend()), INT_MAX);
        m_contextEdits.clear();
        m_contextDeleted.clear();
        m_contextHasPage = false;
        m_context = true;
        // 上下文是独立的只读视图，不能因滚到此窗口底部上报整间会话已读。
        m_search = true;
    }
    ShowDrawer(false);
    m_contextLoading = true;
    m_contextTarget = messageId;
    // 连续定位也保留已见的新版本，返回先前页面时不能被旧响应覆盖。
    for (const auto& message : m_contextPager.Messages())
    {
        auto it = m_contextEdits.find(message.messageId);
        if (it == m_contextEdits.end() || it->second.updatedMs <= message.updatedMs)
            m_contextEdits[message.messageId] = message;
    }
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
            page.SetLatestPage(out.messages, INT_MAX);
            std::vector<Message> updates;
            for (const auto& [id, message] : ui.m_contextEdits)
                if (page.Contains(id))
                    updates.push_back(message);
            // 请求期间的变更覆盖迟到响应；独立分页器不会在主历史中制造未加载的空洞。
            page.Merge(updates, std::vector<std::string>(ui.m_contextDeleted.begin(), ui.m_contextDeleted.end()));
            if (!page.Contains(messageId))
                return failed(L"原消息已删除或不可访问");
            ui.m_contextPager = std::move(page);
            ui.m_contextHasPage = true;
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
    m_contextEdits.clear();
    m_contextDeleted.clear();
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
        m_view.Restore(m_contextReturnPosition);
        UpdateRoomTitle();
        Controls();
        Layout();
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
            // 页外编辑也保留到退出上下文；之后定位该消息仍须使用最新版本。
            auto it = m_contextEdits.find(message.messageId);
            if (it == m_contextEdits.end() || it->second.updatedMs <= message.updatedMs)
                m_contextEdits[message.messageId] = message;
            if (m_contextPager.Contains(message.messageId))
                updates.push_back(message);
        }
    }
    // 当前上下文期间保留删除标记，重新加载也不能让服务端的旧副本复活已撤回内容。
    m_contextDeleted.insert(deleted.begin(), deleted.end());
    const auto changes = m_contextPager.Merge(updates, deleted);
    if (changes.changed)
    {
        m_view.Update(m_contextPager.Messages(), false);
        if (std::find(deleted.begin(), deleted.end(), m_contextTarget) != deleted.end())
            Status(L"正在查看的原消息已删除或不可访问", true);
    }
}
