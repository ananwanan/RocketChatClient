#pragma once

#include "core/model/User.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

/// \brief Rocket.Chat 消息模型（core 层，C1）。
///
/// 从 channels.history/groups.history/im.history 的消息对象宽容解析：未知字段
/// 忽略、缺失字段回落默认值（对 6.x/7.x 字段差异宽容）。时间戳支持数字
/// （epoch 秒）与 ISO 8601 字符串两种形态（见 core/model/Timestamp.h）。

struct Message
{
    std::string messageId;       ///< 消息 ID（服务器字段 _id）
    std::string roomId;          ///< 所属房间 ID（服务器字段 rid）
    std::string text;            ///< 消息文本（服务器字段 msg）
    long long timestampMs = 0;   ///< 发送时间（epoch 毫秒；0 = 无法解析）
    long long timestampSec = 0;  ///< 发送时间（epoch 秒 = timestampMs / 1000）
    std::string rawTimestamp;    ///< 原始时间戳值（服务器字段 ts 的字符串形式；供调试/回传 latest）
    User sender;                 ///< 发送者（系统消息时为空用户）
    bool isSystem = false;       ///< 系统消息（启发式：发送者无 _id，如"加入频道"类通知）
    bool isEdited = false;       ///< 已编辑（服务器字段 editedAt 存在且非空）
    int replyCount = 0;          ///< 回复数（服务器字段 replies 数组长度；F3 渲染回复用）

    long long updatedMs = 0;
    std::string threadId;
    std::string attachment;
    std::string caption;  ///< 文件说明，与可编辑的 msg 分开保存
    std::string filePath;
    std::string mime;
    std::string quoteId, quoteLink, fileSize;
    std::map<std::string, std::string> mentionNames;
    /// 格式化附件大小，每 1024 进一档。
    static std::string FormatSize(uint64_t bytes);
    /// 去除引用前缀，原文仍用于编辑、复制和导出。
    std::string DisplayBody() const;
    /// 解析正文中的用户名，跳过邮件地址、代码和引用。
    std::vector<std::string> MentionNames() const;
    /// 用已知显示名替换提及，保留未知用户名。可选格式化函数只接收完整的 @显示名。
    static std::string DisplayMentions(
        const std::string& body,
        const std::map<std::string, std::string>& names,
        const std::function<std::string(const std::string&)>& format = {});
    std::string quotedText;  ///< 原生引用附件中的作者与内容
    enum class Media
    {
        File,
        Image,
        Video
    };
    /// 依据附件类型和扩展名决定可用操作，实际解码仍需检查文件内容。
    Media MediaType() const;
    /// 消息正文与不重复的附件说明，保留原始 Markdown 文本。
    std::string Content() const;
    /// 仅返回当前站点的上传路径，不保留查询凭据或片段。
    std::string UploadPath(const std::string& server) const;
    /// 提取可由用户主动打开的 HTTP(S) 链接，保留出现顺序。
    std::vector<std::string> WebLinks() const;
    std::vector<std::pair<std::string, std::string>> mentions;  ///< 服务器提及对象的 _id 和 username
    /// 判断他人消息是否提及当前用户。优先使用服务器标识，缺少提及信息时再检查正文。
    bool Mentions(const std::string& userId, const std::string& username) const;
    bool removed = false;
    bool encrypted = false;

    /// \brief 宽容解析服务器消息对象；非对象时返回空消息（messageId 为空）。
    static Message FromJson(const nlohmann::json& messageJson);

    /// 解析 DDP 用户通知的 payload，缺少消息正文时使用通知预览。
    static Message FromNotification(const nlohmann::json& payload, const std::string& preview);
};
