#pragma once

#include "core/model/User.h"

#include <nlohmann/json.hpp>

#include <string>

/// \brief Rocket.Chat 消息模型（core 层，C1）。
///
/// 从 channels.history/groups.history/im.history 的消息对象宽容解析：未知字段
/// 忽略、缺失字段回落默认值（对 6.x/7.x 字段差异宽容）。时间戳支持数字
/// （epoch 秒）与 ISO 8601 字符串两种形态（见 core/model/Timestamp.h）。

struct Message
{
    std::string messageId;     ///< 消息 ID（服务器字段 _id）
    std::string roomId;        ///< 所属房间 ID（服务器字段 rid）
    std::string text;          ///< 消息文本（服务器字段 msg）
    long long timestampMs = 0; ///< 发送时间（epoch 毫秒；0 = 无法解析）
    long long timestampSec = 0; ///< 发送时间（epoch 秒 = timestampMs / 1000）
    std::string rawTimestamp;  ///< 原始时间戳值（服务器字段 ts 的字符串形式；供调试/回传 latest）
    User sender;               ///< 发送者（系统消息时为空用户）
    bool isSystem = false;     ///< 系统消息（启发式：发送者无 _id，如"加入频道"类通知）
    bool isEdited = false;     ///< 已编辑（服务器字段 editedAt 存在且非空）
    int replyCount = 0;        ///< 回复数（服务器字段 replies 数组长度；F3 渲染回复用）

    long long updatedMs = 0;
    std::string threadId;
    std::string attachment;
    std::string filePath;
    bool removed = false;
    bool encrypted = false;

    /// \brief 宽容解析服务器消息对象；非对象时返回空消息（messageId 为空）。
    static Message FromJson(const nlohmann::json& messageJson);
};
