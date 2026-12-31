#pragma once

#include "core/model/Channel.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

/// 会话列表可按最近活动混排或按类型分组。刷新时保留视口和选中会话。
class CChannelListCtrl : public CListCtrl
{
public:
    /// 复用消息列表的头像缓存，返回的像素只在单次绘制中使用。
    using AvatarLookup = std::function<const std::vector<unsigned char>*(const std::string&)>;

    void SetAvatarLookup(AvatarLookup lookup) { m_avatarLookup = std::move(lookup); }

    /// 刷新列表底色及标题、摘要、角标字体。
    void RefreshTheme();

    /// 就地更新显示行。仅用户主动定位会话时滚动到选中项。
    int SetChannels(
        std::vector<Channel> channels,
        const std::string& collapsed,
        const std::string& selected,
        bool reveal,
        bool resetTop,
        bool selectFirst,
        bool grouped,
        bool recent);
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

    /// \brief 当前频道标题、通知与辅助功能使用带 '#'/'@' 前缀的会话名。
    static std::wstring FormatName(const Channel& channel);

    /// \brief NM_CUSTOMDRAW 入口（父窗口收到通知后转发调用）：
    ///        CDDS_PREPAINT → 请求逐项通知；CDDS_ITEMPREPAINT → 整行自绘
    ///        （CDRF_SKIPDEFAULT 跳过默认绘制）。
    /// \return CDRF_* 返回值（原样交回列表视图）。
    LRESULT CustomDrawRow(LPNMLVCUSTOMDRAW pCustomDraw);

protected:
    LRESULT WindowProc(UINT msg, WPARAM wp, LPARAM lp) override;
    virtual void PreSubclassWindow() override;  ///< 句柄就绪时设扩展样式与列

    afx_msg void OnRButtonDown(UINT, CPoint) {}

    afx_msg void OnRButtonUp(UINT flags, CPoint point);
    afx_msg void OnMouseMove(UINT flags, CPoint point);
    afx_msg void OnMouseLeave();
    afx_msg BOOL OnMouseWheel(UINT flags, short delta, CPoint point);
    DECLARE_MESSAGE_MAP()

private:
    /// \brief 列表行模型：分组标题行（isHeader=true，title 为组名）或
    ///        频道行（channelIndex 为 m_channels 下标）。
    struct RowInfo
    {
        bool isHeader = false;
        char type = 0;
        bool collapsed = false;
        std::wstring title;     ///< 标题行：分组标题
        int channelIndex = -1;  ///< 频道行：m_channels 下标（标题行为 -1）
    };

    /// 绘制分类标题或带头像、时间与消息摘要的双行会话。
    void DrawRow(HDC hdc, int row, const RECT& rowRect, bool selected);
    void PaintRows(CDC& target);
    void DrawAvatar(HDC dc, const CRect& area, const Channel& channel, const std::wstring& name, COLORREF background);
    void EnsureDrawResources(int height);
    void SetHover(int row);

    std::vector<Channel> m_channels;
    std::vector<RowInfo> m_rows;
    AvatarLookup m_avatarLookup;
    CFont m_nameFont, m_previewFont, m_timeFont, m_avatarFont, m_badgeFont;
    int m_fontHeight = 0;
    int m_hover = -1;
};
