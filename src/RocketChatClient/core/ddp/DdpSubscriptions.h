#pragma once
#include <string>
#include <utility>

/// 一条 DDP 连接中，用户通知订阅常驻，房间消息订阅随选择变化。
class DdpSubscriptions
{
public:
    /// 切换到新的消息订阅。空 ID 表示已退订，之后忽略旧订阅的 ready 和 nosub。
    void Select(std::string subscription)
    {
        mMessages = std::move(subscription);
        mMessagesReady = false;
    }

    /// 当前房间的消息订阅 ID，用于发送 sub 和 unsub。
    const std::string& Messages() const { return mMessages; }

    /// 只有当前消息订阅的 nosub 表示该房间的实时消息流中断。
    bool IsCurrent(const std::string& id) const { return !mMessages.empty() && id == mMessages; }

    /// 记录已就绪的订阅；房间打开期间也需记住 alerts 的状态。
    void Ready(const std::string& id)
    {
        if (id == "alerts")
            mAlertsReady = true;
        else if (IsCurrent(id))
            mMessagesReady = true;
    }

    /// 未选房间时由用户通知决定在线状态，进入房间后须等待对应的消息流。
    bool Online() const { return mMessages.empty() ? mAlertsReady : mMessagesReady; }

private:
    std::string mMessages;
    bool mAlertsReady = false, mMessagesReady = false;
};
