// MessagePager 实现：消息分页状态机（里程碑 C3；接口约定见 MessagePager.h）。
//
// 分页约定来源（C1 RocketChatClientApi::GetChannelHistory 文档）：
// - 服务器历史按时间倒序（最新在前）返回；
// - 以本页最早消息的 ts 作为下次请求的 latest 向前翻页（inclusive=1，
//   即边界消息可能被重复返回，需按 messageId 去重）；
// - 返回条数 < 请求条数即无更多历史。

#include "MessagePager.h"

#include <algorithm>
#include <unordered_map>

void MessagePager::Reset()
{
    m_deleted.clear();
    m_messages.clear();
    m_loadedIds.clear();
    m_hasMore = false;
    m_oldestTsSec = 0;
}

void MessagePager::SetLatestPage(const std::vector<Message>& newestFirst, int requestedCount)
{
    Reset();
    if (newestFirst.empty())
    {
        return;  // 空页：无消息、无更多历史
    }

    // 服务器"最新在前" → 内部保存"旧→新"（显示顺序）
    m_messages.assign(newestFirst.rbegin(), newestFirst.rend());
    for (const Message& message : m_messages)
    {
        if (!message.messageId.empty())
        {
            m_loadedIds.insert(message.messageId);
        }
    }

    RecomputeOldest();
    // 满页且最早时间戳有效 → 可能还有更早历史；不满页/无法解析 → 无更多
    m_hasMore = static_cast<int>(m_messages.size()) >= requestedCount && m_oldestTsSec > 0;
}

int MessagePager::PrependOlderPage(
    const std::vector<Message>& newestFirst,
    int requestedCount,
    std::vector<Message>* prependedOut)
{
    if (prependedOut != nullptr)
    {
        prependedOut->clear();
    }
    if (newestFirst.empty())
        m_hasMore = false;
    if (!m_hasMore)
    {
        return 0;
    }

    // 服务器"最新在前" → 本页内部顺序"旧→新"
    std::vector<Message> olderFirst(newestFirst.rbegin(), newestFirst.rend());

    // 按 messageId 去重：latest 边界消息（inclusive=1）会被服务器重复返回；
    // messageId 为空的条目无法去重，宽容保留（真实服务器 _id 恒存在）
    std::vector<Message> fresh;
    fresh.reserve(olderFirst.size());
    for (const Message& message : olderFirst)
    {
        if (m_deleted.count(message.messageId) ||
            (!message.messageId.empty() && m_loadedIds.count(message.messageId) != 0))
        {
            continue;  // 已加载：跳过（边界重复）
        }
        if (!message.messageId.empty())
        {
            m_loadedIds.insert(message.messageId);
        }
        fresh.push_back(message);
    }

    if (fresh.empty())
    {
        // 整页均为重复消息：判定无更多历史，防止上拉循环反复请求同一页
        m_hasMore = false;
        return 0;
    }

    // 前插到序列头部（fresh 已是旧→新，且均早于原头部 → 整体仍为旧→新）
    m_messages.insert(m_messages.begin(), fresh.begin(), fresh.end());
    RecomputeOldest();

    if (m_oldestTsSec <= 0)
    {
        // 最早消息时间戳无法解析：无法构造下次 latest，停止翻页（防死循环）
        m_hasMore = false;
    }
    else if (static_cast<int>(newestFirst.size()) < requestedCount)
    {
        // C1 分页约定：原始返回条数 < 请求条数 → 无更多历史
        m_hasMore = false;
    }
    // 否则 HasMore 维持 true（满页，可能还有更早）

    if (prependedOut != nullptr)
    {
        *prependedOut = fresh;  // 旧→新，供控件增量前插
    }
    return static_cast<int>(fresh.size());
}

void MessagePager::RecomputeOldest()
{
    m_oldestTsSec = m_messages.empty() ? 0 : m_messages.front().timestampSec;
}

int MessagePager::BoundaryCount() const
{
    if (Empty())
        return 0;
    int count = 0;
    for (auto& m : m_messages)
    {
        if (m.timestampMs != m_messages.front().timestampMs)
            break;
        ++count;
    }
    return count;
}

MessagePager::Changes MessagePager::Merge(const std::vector<Message>& incoming, const std::vector<std::string>& deleted)
{
    Changes diff;
    if (incoming.empty() && deleted.empty())
        return diff;
    for (const auto& id : deleted)
        if (!id.empty())
            m_deleted.insert(id);
    for (const auto& m : incoming)
        if (m.removed && !m.messageId.empty())
            m_deleted.insert(m.messageId);
    if (!m_deleted.empty())
    {
        auto last = std::remove_if(m_messages.begin(), m_messages.end(), [&](const Message& m) {
            if (!m_deleted.count(m.messageId))
                return false;
            m_loadedIds.erase(m.messageId);
            return true;
        });
        diff.changed = last != m_messages.end();
        m_messages.erase(last, m_messages.end());
    }
    std::unordered_map<std::string, size_t> indices;
    for (size_t i = 0; i < m_messages.size(); ++i)
        indices[m_messages[i].messageId] = i;
    for (const auto& m : incoming)
    {
        if (m.messageId.empty() || m_deleted.count(m.messageId))
            continue;
        const auto found = indices.find(m.messageId);
        if (found != indices.end())
        {
            Message& old = m_messages[found->second];
            if (m.updatedMs < old.updatedMs)
                continue;
            if (old.fileSize == m.fileSize && old.mentionNames == m.mentionNames && old.quoteId == m.quoteId &&
                old.quoteLink == m.quoteLink && old.text == m.text && old.caption == m.caption &&
                old.mentions == m.mentions && old.attachment == m.attachment && old.threadId == m.threadId &&
                old.isEdited == m.isEdited && old.filePath == m.filePath && old.replyCount == m.replyCount &&
                old.timestampMs == m.timestampMs && old.mime == m.mime && old.quotedText == m.quotedText &&
                old.sender.username == m.sender.username && old.sender.displayName == m.sender.displayName)
            {
                old.updatedMs = m.updatedMs;
                continue;
            }
            old = m;
        }
        else
        {
            // 旧消息被编辑时不要跨过未加载的历史区间，破坏上拉游标。
            if (m_hasMore && !m_messages.empty() && m.timestampMs < m_messages.front().timestampMs)
                continue;
            indices.emplace(m.messageId, m_messages.size());
            m_loadedIds.insert(m.messageId);
            m_messages.push_back(m);
            diff.added.push_back(m);
        }
        diff.changed = true;
    }
    if (diff.changed)
    {
        std::stable_sort(m_messages.begin(), m_messages.end(), [](const Message& a, const Message& b) {
            return a.timestampMs < b.timestampMs;
        });
        RecomputeOldest();
    }
    return diff;
}
