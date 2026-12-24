#pragma once

#include "core/model/Channel.h"

#include <string>
#include <vector>

// 依赖预编译头 pch.h 提供的 MFC 头（afxcmn.h：CListCtrl / commctrl.h：
// NMLVCUSTOMDRAW 等），与 MainDlg.h / LoginDlg.h 的约定一致。

/// \brief 频道列表控件（里程碑 C2）：主窗口左侧的频道/私聊列表。
///
/// 【功能】
/// - 渲染 RocketChatClientApi::GetChannelList（C1）返回的频道：按房间类型
///   分组显示——公开频道 → 私有分组 → 私聊，每组上方有一条不可选中的分组
///   标题行；组内保持 API 返回顺序（按 DisplayName 升序）；
/// - 未读角标：unreadCount > 0 的频道在行右侧绘制红色胶囊角标（白色粗体
///   数字；>=100 显示 "99+"），经 NM_CUSTOMDRAW 自绘实现；
/// - 切换频道：行选中状态变化（鼠标点击 / 方向键）时，父窗口收到
///   LVN_ITEMCHANGED 通知，经 GetChannelAtRow 取得频道并切换当前频道
///   （挂接见 CMainDlg::OnChannelListChanged）。
///
/// 【绘制】报表模式 + NM_CUSTOMDRAW 整行自绘：列表视图的通知发往父窗口，
/// 故父窗口以 ON_NOTIFY(NM_CUSTOMDRAW, IDC_CHANNEL_LIST, ...) 接收后经
/// CustomDrawRow 转发至本控件——自绘行背景（选中 → 系统高亮色）、频道名
/// （'#'/'@' 前缀 + 显示名，超宽省略号）与未读角标，字体取控件自身字体、
/// 颜色取系统颜色，与原生外观一致。若自定义绘制因故未生效，InsertItem
/// 写入的文本仍按默认绘制兜底显示（无角标）。
///
/// 【在线状态】私聊按 users.info 的状态绘制在线、忙碌、离开及未知状态标记。
///
/// 【用法】对话框模板放置 SysListView32（IDC_CHANNEL_LIST），DDX_Control
/// 绑定；父窗口处理 LVN_ITEMCHANGED / NM_CUSTOMDRAW 并转发（列表视图通知
/// 一律发往父窗口，控件自身消息映射收不到）。
class CChannelListCtrl : public CListCtrl
{
public:
    CChannelListCtrl();
    virtual ~CChannelListCtrl();

    /// \brief 重建列表内容：按类型分组（公开 → 私有 → 私聊，空组不生成
    ///        标题行）插入标题行与频道行。旧选中状态随之清除；如需默认
    ///        选中，调用方在填充后对 FirstChannelRow() 行 SetItemState。
    void SetChannels(const std::vector<Channel>& channels);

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