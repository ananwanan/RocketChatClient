// Message 模型解析实现（接口约定见 Message.h）。

#include "core/model/Message.h"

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

} // namespace

Message Message::FromJson(const nlohmann::json& messageJson)
{
    Message message;
    if (!messageJson.is_object())
    {
        return message;
    }

    message.messageId = GetStringField(messageJson, "_id");
    message.roomId = GetStringField(messageJson, "rid");
    message.text = GetStringField(messageJson, "msg");

    // 时间戳：数字/ISO 字符串均支持（见 Timestamp.h）；保留原始值（字符串形式）
    const auto tsIt = messageJson.find("ts");
    if (tsIt != messageJson.end())
    {
        message.timestampMs = ParseRocketTimestampToEpochMs(*tsIt);
        message.timestampSec = message.timestampMs / 1000;
        if (tsIt->is_string())
        {
            message.rawTimestamp = tsIt->get<std::string>();
        }
        else if (tsIt->is_number_integer())
        {
            message.rawTimestamp = std::to_string(tsIt->get<long long>());
        }
        else if (tsIt->is_number())
        {
            message.rawTimestamp = tsIt->dump();
        }
    }

    // 发送者（缺失/null/无 _id → 系统消息启发式）
    const auto userIt = messageJson.find("u");
    if (userIt != messageJson.end())
    {
        message.sender = User::FromJson(*userIt);
    }
    message.isSystem = message.sender.userId.empty();

    // 已编辑：editedAt 存在且非空（字符串或对象形态，版本差异宽容）
    const auto editedIt = messageJson.find("editedAt");
    if (editedIt != messageJson.end())
    {
        if (editedIt->is_string())
        {
            message.isEdited = !editedIt->get<std::string>().empty();
        }
        else if (editedIt->is_object())
        {
            message.isEdited = !editedIt->empty();
        }
    }

    // 回复数（仅统计数组长度；回复内容渲染属 F3）
    const auto repliesIt = messageJson.find("replies");
    if (repliesIt != messageJson.end() && repliesIt->is_array())
    {
        message.replyCount = static_cast<int>(repliesIt->size());
    }
    message.threadId = GetStringField(messageJson, "tmid");
    if (messageJson.contains("_updatedAt"))
        message.updatedMs = ParseRocketTimestampToEpochMs(messageJson["_updatedAt"]);
    if (message.updatedMs <= 0) message.updatedMs = message.timestampMs;
    if (messageJson.contains("tcount") && messageJson["tcount"].is_number_integer())
        message.replyCount = messageJson["tcount"].get<int>();
    const auto type = GetStringField(messageJson, "t");
    message.removed = type == "rm";
    message.encrypted = type == "e2e";
    if (message.encrypted) message.text = "（此客户端不支持端到端加密消息）";
    if (messageJson.contains("file"))
        message.attachment = GetStringField(messageJson["file"], "name");
    if (messageJson.contains("attachments") && messageJson["attachments"].is_array())
    {
        for (const auto& a : messageJson["attachments"])
        {
            if (message.attachment.empty()) message.attachment = GetStringField(a, "title");
            if (message.attachment.empty()) message.attachment = GetStringField(a, "text");
            if (message.filePath.empty()) message.filePath = GetStringField(a, "title_link");
            if (message.filePath.empty()) message.filePath = GetStringField(a, "image_url");
        }
    }
    if (message.text.empty() && message.attachment.empty() && !type.empty() && !message.removed)
    {
        message.isSystem = true;
        message.text = message.sender.displayName + " · " + type;
    }
    return message;
}
