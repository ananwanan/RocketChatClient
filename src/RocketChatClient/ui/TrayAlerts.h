#pragma once

#include <algorithm>
#include <list>
#include <string>

/// 每个待查看的会话只保留最后一条提醒，不存正文或头像。
class TrayAlerts
{
public:
    struct Entry
    {
        std::string room, sender, id;
        bool known = false, unreadSeen = false;

        /// 收到完整订阅列表后，确认是否已退出会话，或已在其他设备读完。
        bool ClearedByInbox(bool subscribed, bool unread)
        {
            if (!subscribed)
                return known;
            known = true;
            if (unread)
                unreadSeen = true;
            return unreadSeen && !unread;
        }
    };

    /// 新推送可早于会话订阅快照，不能用旧的零未读立即消掉提醒。
    void Push(const std::string& room, const std::string& sender, const std::string& id, bool known)
    {
        RemoveIf([&](const Entry& entry) { return entry.room == room; });
        if (m_entries.size() >= 64)
            m_entries.pop_front();
        m_entries.push_back({room, sender, id, known});
    }

    /// 点击托盘优先进入最近有新消息的会话。
    const Entry* Latest() const { return m_entries.empty() ? nullptr : &m_entries.back(); }

    /// 异步查找返回时，只为仍有提醒的发送者下载头像。
    bool HasSender(const std::string& sender) const
    {
        return std::any_of(m_entries.begin(), m_entries.end(), [&](const Entry& e) { return e.sender == sender; });
    }

    /// 按本地阅读、免打扰或服务器订阅状态撤销提醒。返回当前显示的提醒是否被撤销。
    template <class Predicate>
    bool RemoveIf(Predicate remove)
    {
        for (auto it = m_entries.begin(); it != m_entries.end();)
        {
            if (!remove(*it))
                ++it;
            else if ((it = m_entries.erase(it)) == m_entries.end())
                return true;
        }
        return false;
    }

private:
    std::list<Entry> m_entries;
};
