// Channel 模型解析实现（接口约定见 Channel.h）。

#include "core/model/Channel.h"

#include "core/model/Timestamp.h"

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

    channel.encrypted = channelJson.contains("encrypted") && channelJson["encrypted"] == true;
    channel.roomId = GetStringField(channelJson, "_id");
    channel.name = GetStringField(channelJson, "name");
    channel.title = GetStringField(channelJson, "fname");
    channel.peerUsername = GetStringField(channelJson, "username");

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
    const auto lm = GetTimestampFieldSec(channelJson, "lm");
    if (lm > 0)
        channel.lastMessageTsSec = lm;
    if (channelJson.contains("lastMessage"))
    {
        const auto& last = channelJson["lastMessage"];
        channel.lastMessageId = GetStringField(last, "_id");
        if (last.contains("u"))
            channel.lastSenderId = GetStringField(last["u"], "_id");
    }
    return channel;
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
