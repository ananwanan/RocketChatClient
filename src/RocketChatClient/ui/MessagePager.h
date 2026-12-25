#pragma once

#include "core/model/Message.h"

#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

// 纯逻辑组件（无 MFC/pch 依赖）：消息分页缓存。主工程编译时禁用预编译头
// （见 RocketChatClient.vcxproj），以便单元测试工程直接复用本文件。

/// \brief 消息列表的分页状态机（里程碑 C3，纯 std C++，可独立单元测试）。
///
/// 【职责】维护消息列表控件（CMessageListCtrl）所需的"显示顺序（旧→新）"
/// 消息序列与上拉分页状态，把 C1 GetChannelHistory 的分页约定收敛到一处：
/// - 服务器返回顺序为**最新在前**（newest-first）；本类内部保存为**旧→新**
///   （oldest-first），与聊天气泡"最新在底部"的显示习惯一致；
/// - 首次加载 SetLatestPage：整体替换（倒序保存），返回条数 == 请求条数
///   且最早消息时间戳有效时判定"可能还有更早历史"（HasMore）；
/// - 上拉加载 PrependOlderPage：以当前最早消息的 epoch 秒作为下次请求的
///   latest（C1 分页约定），本页按 messageId 去重后**前插**到序列头部；
///   服务器原始返回条数 < 请求条数 → 无更多历史（HasMore=false）；
/// - 防死循环护栏：前插去重后 0 条新消息、或最早消息时间戳无法解析（<=0，
///   无法构造下次 latest）时，一律判定无更多历史。
///
/// 【线程】仅供 UI 线程使用（CMainDlg 持有）；无锁。
class MessagePager
{
public:
    /// \brief 清空全部状态（切换频道/重建列表时调用）。
    void Reset();

    /// \brief 首次加载（或重新加载）最近一页：整体替换当前序列。
    /// \param newestFirst 服务器返回的消息（最新在前，C1 GetChannelHistory 语义）
    /// \param requestedCount 本次请求的条数（用于"返回条数 < 请求条数即无更多"判定）
    void SetLatestPage(const std::vector<Message>& newestFirst, int requestedCount);

    /// \brief 前插一页更早的历史（上拉加载）。
    ///
    /// 按 messageId 去重（latest 边界消息会被服务器重复返回，inclusive=1）；
    /// 去重后的新消息按"旧→新"顺序经 prependedOut 输出（供控件增量前插，
    /// 避免整表重建）；序列头部前插后重算最早时间戳与 HasMore。
    ///
    /// \param newestFirst 服务器返回的更早一页（最新在前）
    /// \param requestedCount 本次请求的条数（原始返回条数 < 该值 → 无更多历史）
    /// \param prependedOut 可选输出：实际前插的消息（旧→新；全为重复时为空）
    /// \return 实际前插的消息条数（0 = 无新消息，HasMore 已被置为 false）
    int PrependOlderPage(
        const std::vector<Message>& newestFirst,
        int requestedCount,
        std::vector<Message>* prependedOut = nullptr);

    /// \brief 当前消息序列（旧→新，即控件显示顺序）。
    const std::vector<Message>& Messages() const { return m_messages; }

    /// \brief 是否可能还有更早历史（上拉加载的准入条件之一）。
    bool HasMore() const { return m_hasMore; }

    /// \brief 已加载最早消息的 epoch 秒（下次上拉请求的 latest 参数；
    ///        序列为空或无法解析时为 0）。
    long long OldestTimestampSec() const { return m_oldestTsSec; }

    /// \brief 已加载消息条数。
    size_t Size() const { return m_messages.size(); }

    /// \brief 序列是否为空。
    bool Empty() const { return m_messages.empty(); }

    struct Changes
    {
        bool changed = false;
        std::vector<Message> added;
    };

    Changes Merge(const std::vector<Message>& incoming, const std::vector<std::string>& deleted = {});
    int BoundaryCount() const;

    bool Contains(const std::string& id) const { return m_loadedIds.count(id) != 0; }

private:
    std::unordered_set<std::string> m_deleted;

    /// \brief 重算最早时间戳（序列头部消息的 timestampSec；空序列为 0）。
    void RecomputeOldest();

    std::vector<Message> m_messages;              ///< 消息序列（旧→新，显示顺序）
    std::unordered_set<std::string> m_loadedIds;  ///< 已加载消息 ID 集合（messageId 非空者；去重用）
    bool m_hasMore = false;                       ///< 是否可能还有更早历史
    long long m_oldestTsSec = 0;                  ///< 最早消息 epoch 秒（0 = 未知）
};
