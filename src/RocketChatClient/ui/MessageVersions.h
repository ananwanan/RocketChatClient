#pragma once

#include "core/model/Message.h"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// \brief 当前房间已观察到的消息版本和撤回记录；只在 UI 线程使用，不依赖 MFC。
/// 返回搜索或关闭上下文不应重置，切换房间或撤销访问权限时由调用方清空。
class MessageVersions
{
public:
    /// \brief 清空当前房间的消息版本和撤回记录。
    void Reset()
    {
        mMessages.clear();
        mDeleted.clear();
    }

    /// \brief 记录推送或已协调的快照；同版本以最近观察为准，撤回和加密标记保留至 Reset。
    /// 调用方负责房间过滤；REST 快照须先 Reconcile，避免旧的等版本响应覆盖已知正文。
    void Observe(const std::vector<Message>& messages, const std::vector<std::string>& removed = {})
    {
        for (const auto& id : removed)
            if (!id.empty())
            {
                mDeleted.insert(id);
                mMessages.erase(id);
            }
        for (const auto& message : messages)
        {
            if (message.messageId.empty())
                continue;
            if (message.removed || message.encrypted)
            {
                mDeleted.insert(message.messageId);
                mMessages.erase(message.messageId);
                continue;
            }
            if (mDeleted.count(message.messageId))
                continue;
            const auto it = mMessages.find(message.messageId);
            if (it == mMessages.end() || it->second.updatedMs <= message.updatedMs)
                mMessages[message.messageId] = message;
        }
    }

    /// \brief 用已知版本修订快照，保留输入顺序和分页范围，过滤撤回、加密及空 ID 的记录。
    /// 仅替换快照已有的消息；同版本优先已知正文，较新服务端版本仍可进入结果。
    std::vector<Message> Reconcile(const std::vector<Message>& snapshot) const
    {
        std::vector<Message> messages;
        messages.reserve(snapshot.size());
        for (const auto& message : snapshot)
        {
            if (message.messageId.empty() || message.removed || message.encrypted || mDeleted.count(message.messageId))
                continue;
            const auto it = mMessages.find(message.messageId);
            messages.push_back(
                it != mMessages.end() && it->second.updatedMs >= message.updatedMs ? it->second : message);
        }
        return messages;
    }

private:
    std::unordered_map<std::string, Message> mMessages;
    std::unordered_set<std::string> mDeleted;
};
