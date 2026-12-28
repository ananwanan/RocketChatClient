// Channel 模型解析实现（接口约定见 Channel.h）。

#include "core/model/Channel.h"

#include "core/model/Message.h"
#include "core/model/Timestamp.h"
#include <algorithm>
#include <limits>

namespace
{

/// \brief 宽容取字符串字段；缺失或非字符串时返回空串。
std::string GetStringField(const nlohmann::json& obj, const char* key)
{
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string())
    {
        return it->get<std::string>();
    }
    return std::string();
}

/// \brief 宽容解析时间戳字段（l/ts）为 epoch 秒；缺失/无法解析返回 0。
long long GetTimestampFieldSec(const nlohmann::json& obj, const char* key)
{
    const auto it = obj.find(key);
    if (it == obj.end())
    {
        return 0;
    }
    return ParseRocketTimestampToEpochMs(*it) / 1000;
}

}  // namespace

Channel Channel::FromJson(const nlohmann::json& channelJson)
{
    Channel channel;
    if (!channelJson.is_object())
    {
        return channel;
    }

    if (channelJson.contains("ls"))
        channel.lastReadMs = ParseRocketTimestampToEpochMs(channelJson["ls"]);
    channel.encrypted = channelJson.contains("encrypted") && channelJson["encrypted"] == true;
    channel.roomId = GetStringField(channelJson, "_id");
    channel.name = GetStringField(channelJson, "name");
    channel.title = GetStringField(channelJson, "fname");
    channel.peerUsername = GetStringField(channelJson, "username");
    if (auto count = channelJson.find("usersCount");
        count != channelJson.end() && count->is_number_integer() && *count >= 0 &&
        *count <= (std::numeric_limits<int>::max)())
        channel.memberCount = count->get<int>();

    // 房间类型 t：仅 c/p/d 有效；缺失或未知值 → 默认 'c'（公开频道）
    const auto typeIt = channelJson.find("t");
    if (typeIt != channelJson.end() && typeIt->is_string())
    {
        const std::string type = typeIt->get<std::string>();
        if (type == "c")
        {
            channel.type = TYPE_PUBLIC;
        }
        else if (type == "p")
        {
            channel.type = TYPE_PRIVATE;
        }
        else if (type == "d")
        {
            channel.type = TYPE_DIRECT;
        }
    }

    // 成员用户名（仅收集字符串项，非字符串项跳过）
    const auto usernamesIt = channelJson.find("usernames");
    if (usernamesIt != channelJson.end() && usernamesIt->is_array())
    {
        for (const auto& item : *usernamesIt)
        {
            if (item.is_string())
            {
                channel.usernames.push_back(item.get<std::string>());
            }
        }
    }

    // 未读数 alert：数字 → 原值（负数夹取为 0）；true → 1；缺失/false/其他 → 0
    const auto alertIt = channelJson.find("alert");
    if (alertIt != channelJson.end())
    {
        if (alertIt->is_number())
        {
            const int alert = alertIt->get<int>();
            channel.unreadCount = (alert > 0) ? alert : 0;
        }
        else if (alertIt->is_boolean() && alertIt->get<bool>())
        {
            channel.unreadCount = 1;
        }
    }

    // 最后消息时间：优先 l（last message），回落 ts（创建时间）
    channel.lastMessageTsSec = GetTimestampFieldSec(channelJson, "l");
    if (channel.lastMessageTsSec == 0)
    {
        channel.lastMessageTsSec = GetTimestampFieldSec(channelJson, "ts");
    }
    if (channelJson.contains("unread") && channelJson["unread"].is_number_integer())
    {
        const int n = channelJson["unread"].get<int>();
        if (n > 0)
            channel.unreadCount = n;
    }
    // 订阅可能仅返回个人提及数，不让缺失的 unread 遮住 @ 角标。
    const auto mentions = channelJson.find("userMentions");
    if (mentions != channelJson.end() && mentions->is_number_integer() && *mentions > 0 &&
        *mentions <= (std::numeric_limits<int>::max)())
    {
        channel.userMentions = mentions->get<int>();
        channel.unreadCount = (std::max)(channel.unreadCount, channel.userMentions);
    }
    const auto lm = GetTimestampFieldSec(channelJson, "lm");
    if (lm > 0)
        channel.lastMessageTsSec = lm;
    if (channelJson.contains("lastMessage"))
    {
        const auto& last = channelJson["lastMessage"];
        if (const auto sent = GetTimestampFieldSec(last, "ts"); lm <= 0 && sent > 0)
            channel.lastMessageTsSec = sent;
        channel.lastMessageId = GetStringField(last, "_id");
        if (last.contains("u"))
            channel.lastSenderId = GetStringField(last["u"], "_id");
    }
    return channel;
}

void Channel::SetLastPreview(const Message& message)
{
    lastPreview.clear();
    if (!subscribed || encrypted || message.encrypted || message.removed ||
        (!message.roomId.empty() && message.roomId != roomId))
        return;

    std::string label;
    if (!message.attachment.empty() || !message.filePath.empty())
    {
        const auto media = message.MediaType();
        label = media == Message::Media::Image ? "[图片]" : media == Message::Media::Video ? "[视频]" : "[文件]";
    }
    auto text = message.DisplayBody();
    if (text.empty())
        text = message.caption;
    if (text.empty() && label.empty())
        return;
    // 按 UTF-8 码点边界截断，合并换行与控制字符。长消息不会在会话列表里再保留一份全文。
    constexpr size_t LIMIT = 240;
    bool space = false;
    const auto append = [&](const std::string& part) {
        for (unsigned char byte : part)
        {
            if (byte <= ' ' || byte == 0x7f)
            {
                space = !lastPreview.empty();
                continue;
            }
            if (lastPreview.size() >= LIMIT && (byte & 0xc0) != 0x80)
                break;
            if (space)
                lastPreview += ' ';
            space = false;
            lastPreview += static_cast<char>(byte);
        }
    };
    if (type != TYPE_DIRECT && !message.isSystem && !message.sender.displayName.empty())
    {
        append(message.sender.displayName);
        append("：");
    }
    append(label);
    append(text);
}

std::string Channel::ConversationName(const std::map<std::string, std::string>& roomNotes) const
{
    if (type == TYPE_PUBLIC || type == TYPE_PRIVATE)
    {
        const auto note = roomNotes.find(roomId);
        if (note != roomNotes.end() && !note->second.empty())
            return note->second;
    }
    return DisplayName();
}

std::string Channel::DisplayName() const
{
    if (!title.empty())
    {
        return title;
    }
    if (!name.empty())
    {
        return name;
    }
    if (!peerUsername.empty())
    {
        return "#" + peerUsername;  // 私聊无显示名时的约定（与服务器 UI 一致）
    }
    return roomId;
}
