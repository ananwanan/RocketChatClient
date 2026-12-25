#pragma once

#include "core/model/Channel.h"

#include <string>
#include <vector>

/// 公开频道、私有分组和私聊按类型分组。分组可折叠，刷新时保留视口和选中会话。
class CChannelListCtrl : public CListCtrl
{
public:
    CChannelListCtrl();
    void RefreshTheme();
    virtual ~CChannelListCtrl();

    /// 就地更新显示行。仅用户主动定位会话时滚动到选中项。
    int SetChannels(std::vector<Channel> channels, const std::string& collapsed,
                    const std::string& selected, bool reveal, bool resetTop, bool selectFirst);
    /// 更新一个可见联系人的在线标记，不重置选择、焦点或滚动位置。
    void SetPresence(const std::string& id, const std::string& value);
    /// 返回分组标题的类型，非标题返回空字符。
    char HeaderType(int row) const;

    /// \brief 频道总数（不含分组标题行）。
    int GetChannelCount() const { return static_cast<int>(m_channels.size()); }

    /// \brief 给定行是否为分组标题行（越界返回 false）。
    bool IsHeaderRow(int row) const;

    /// \brief 第一个频道行（跳过标题行）；无频道行时返回 -1。
    int FirstChannelRow() const;

    /// \brief 取给定行的频道（仅频道行有效；标题行/越界返回 false，
    ///        outChannel 保持不变）。
    bool GetChannelAtRow(int row, Channel* outChannel) const;

    /// \brief 行显示名：'#'/'@' 前缀 + Channel::DisplayName（自绘与"当前频道"
    ///        标题共用，保证两处一致）。
    static std::wstring FormatName(const Channel& channel);

    /// \brief NM_CUSTOMDRAW 入口（父窗口收到通知后转发调用）：
    ///        CDDS_PREPAINT → 请求逐项通知；CDDS_ITEMPREPAINT → 整行自绘
    ///        （CDRF_SKIPDEFAULT 跳过默认绘制）。
    /// \return CDRF_* 返回值（原样交回列表视图）。
    LRESULT CustomDrawRow(LPNMLVCUSTOMDRAW pCustomDraw);

protected:
    virtual void PreSubclassWindow() override;    ///< 句柄就绪时设扩展样式与列

private:
    /// \brief 列表行模型：分组标题行（isHeader=true，title 为组名）或
    ///        频道行（channelIndex 为 m_channels 下标）。
    struct RowInfo
    {
        bool isHeader = false;
        char type = 0;
        bool collapsed = false;
        std::wstring title;        ///< 标题行：分组标题
        int channelIndex = -1;     ///< 频道行：m_channels 下标（标题行为 -1）
    };

    /// \brief 自绘一行：背景（标题行浅灰/频道行按选中态）+ 频道名 + 未读角标。
    void DrawRow(HDC hdc, int row, const RECT& rowRect, bool selected);

    /// \brief 确保自绘资源已创建（标题粗体字体/角标字体/角标画刷/标题行分隔线笔）。
    void EnsureDrawResources();

    std::vector<Channel> m_channels;     ///< 频道数据（输入顺序；API 已按显示名排序）
    std::vector<RowInfo> m_rows;         ///< 行模型（标题行 + 频道行）

    CFont m_headerFont;                  ///< 分组标题粗体字体（惰性创建）
    CFont m_badgeFont;                   ///< 未读角标数字字体（惰性创建，粗体）
    CBrush m_badgeBrush;                 ///< 未读角标背景（红色，惰性创建）
    CPen m_badgePen;                     ///< 未读角标描边（与角标同色，惰性创建）
    CPen m_headerPen;                    ///< 标题行底部分隔线（惰性创建）
};