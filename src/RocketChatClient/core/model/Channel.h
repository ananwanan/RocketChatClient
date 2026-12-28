#pragma once

#include <nlohmann/json.hpp>

#include <map>
#include <string>
#include <vector>

struct Message;

/// \brief Rocket.Chat 频道/房间模型（core 层，C1）。
///
/// 统一承载三类房间：公开频道（channels.list）、私聊分组（groups.list）、
/// 单聊/群聊（im.list）。从列表条目宽容解析：未知字段忽略、缺失字段回落
/// 默认值（对 6.x/7.x 字段差异宽容）。C2 据此分组渲染频道列表。
struct Channel
{
    /// \brief 房间类型常量（服务器字段 t）。
    static constexpr char TYPE_PUBLIC = 'c';   ///< 公开频道（channels）
    static constexpr char TYPE_PRIVATE = 'p';  ///< 私有分组（private groups）
    static constexpr char TYPE_DIRECT = 'd';   ///< 单聊/群聊（direct messages）

    std::string roomId;                  ///< 房间 ID（服务器字段 _id）
    std::string name;                    ///< 频道标识（服务器字段 name；私聊为空）
    std::string title;                   ///< 显示名（服务器字段 fname；频道缺失时回退 name）
    char type = TYPE_PUBLIC;             ///< 房间类型（t：'c' 公开 / 'p' 私有 / 'd' 私聊；未知值按 'c' 处理）
    std::string peerUsername;            ///< 私聊对方用户名（服务器字段 username；频道为空）
    std::vector<std::string> usernames;  ///< 成员用户名（服务器字段 usernames；可能为空）
    long long lastMessageTsSec = 0;      ///< 最后活动时间，优先 lm 或 lastMessage.ts，其次 l 和创建时间 ts
    long long lastReadMs = 0;            ///< 当前账号订阅的 ls，缺失时不能推断已读位置。
    int unreadCount = 0;                 ///< 未读数（服务器字段 alert：数字→原值、true→1、其余→0）
    int userMentions = 0;                ///< 订阅中的未读个人提及数，不含 @all 和 @here

    std::string peerId;    ///< 单人私聊对方，来自 uids 或订阅
    std::string presence;  ///< online/away/busy/offline，空表示未知
    bool encrypted = false;
    bool subscribed = false;
    bool roomManager = false;  ///< 当前账号在此房间的订阅角色含 owner 或 moderator。
    bool muted = false;
    bool pinned = false;                      ///< 本机置顶，由界面按账号偏好设置
    bool lastMentionsSelf = false;            ///< 订阅提及计数涵盖多条消息，另行核对最后一条的发送者
    std::string lastSenderId, lastMessageId;  ///< 断线轮询时用于免打扰与通知去重
    std::string lastPreview;                  ///< 当前会话的单行摘要，仅留在内存中

    int memberCount = -1;  ///< rooms.get 的 usersCount，未提供时隐藏人数。

    /// 更新列表摘要。未订阅、加密、已删除及房间不匹配时清空内容。
    void SetLastPreview(const Message& message);

    /// \brief 显示名：title → name → "#" + peerUsername → roomId → 空串。
    std::string DisplayName() const;

    /// 会话列表与聊天标题优先显示当前账号的群聊备注，其他位置仍用服务器名称。
    std::string ConversationName(const std::map<std::string, std::string>& roomNotes) const;

    /// \brief 宽容解析服务器列表条目；非对象时返回空频道（roomId 为空）。
    static Channel FromJson(const nlohmann::json& channelJson);
};
