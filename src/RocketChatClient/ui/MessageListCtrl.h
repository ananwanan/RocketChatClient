#pragma once

#include "core/model/Message.h"

#include <cstddef>
#include <map>
#include <functional>
#include <string>
#include <vector>

// 依赖预编译头 pch.h 提供的 MFC 头（afxwin.h：CWnd / CDC 等），与
// MainDlg.h / ChannelListCtrl.h 的约定一致。

/// \brief 消息列表控件（里程碑 C3）：主窗口右侧的聊天气泡消息列表。
///
/// 【为什么不是 CListCtrl + LVS_OWNERDATA】docs/01 原规划用报表模式列表视图 +
/// LVS_OWNERDATA 虚拟化，但经实测核实（SDK 10.0.26100.0 commctrl.h 无任何
/// LVM_*HEIGHT* 消息；MFC CListCtrl 无 SetItemHeight），Win32 列表视图**不支持
/// 设置行高**（报表模式行高统一由内部字体度量决定），无法承载"变高消息气泡"
/// （单行短消息与多行长消息必须不同行高）。故本控件为自绘 CWnd，以等价方式
/// 实现 LVS_OWNERDATA 的虚拟化目标：
/// - **仅可见行参与布局与绘制**：行高前缀和 + 二分查找定位可见区间，1000+
///   消息滚动时绘制成本恒为"可见行数"，与总量无关；
/// - **消息数据不整表物化到控件**：每行仅缓存绘制所需的 UTF-16 文本与布局
///   结果（原始 Message 由 MessagePager 持有）；
/// - 原生滚动条（WS_VSCROLL + SetScrollInfo）+ 自管理滚动偏移：前插更早历史
///   时偏移量精确补偿，视口内容零跳动。
///
/// 【气泡布局】每行一条消息，行高按内容计算：
/// - 普通消息：头像占位（34px 圆形 + 显示名首字母，颜色按 userId 哈希确定性
///   取色；真实头像拉取归 F1）+ 昵称/时间头行 + 圆角气泡内自动换行正文；
///   他人消息靠左、本人消息（sender.userId == SetSelfUserId 注入值）靠右；
/// - 连续同发送者且间隔 ≤5 分钟的消息合并显示（grouped）：省略头像与头行，
///   气泡与上一条对齐；
/// - 系统消息（Message::isSystem）：居中灰色文本，无气泡无头像；
/// - 已编辑消息（Message::isEdited）：头行时间后附"· 已编辑"灰色标记；
/// - 空文本消息（如纯附件，F2 渲染附件前）：气泡内灰色"（附件）"占位。
///
/// 【上拉加载历史】用户滚动（滚轮/滚动条/键盘）使偏移到达顶部阈值内时，经
/// SetLoadMoreCallback 注入的回调通知父窗口（CMainDlg 据此调 GetChannelHistory
/// 拉更早一页）；结果经 PrependMessages 前插并保位。控件不感知"是否还有更多"
/// （由 MessagePager 与父窗口把关），只负责"到顶了"这一事件。
///
/// 【线程/重入】所有方法仅 UI 线程调用；加载回调在滚轮/滚动条/按键处理中
/// 同步触发（父窗口回调内不得再做阻塞操作——实际仅发起异步请求）。
///
/// 【用法】CMainDlg::OnInitDialog 经 AfxRegisterWndClass + CreateEx 动态创建
/// （本控件无对话框模板资源），SetFont 继承对话框字体；布局由 CMainDlg::
/// LayoutControls 的 MoveWindow 完成。
class CMessageListCtrl : public CWnd
{
public:
    /// \brief 头像占位配色条目数（与 .cpp 的 kAvatarColors 一致；userId 哈希
    ///        取模索引，见 EnsureDrawResources 的 static_assert）。
    static constexpr std::size_t kAvatarColorCount = 8;

    CMessageListCtrl();
    virtual ~CMessageListCtrl();

    /// \brief 设置当前登录用户 ID（本人消息靠右显示的判定依据；空串表示
    ///        全部消息按"他人"靠左渲染）。需在 SetMessages 之前调用。
    void SetSelfUserId(const std::string& userId);

    /// \brief 设置空列表提示文本（无消息时居中灰色显示；空串 = 不显示）。
    void SetEmptyHint(const std::wstring& text);

    /// \brief 整体替换消息并滚动到底部（切换频道/首次加载）。
    /// \param oldestFirst 消息序列（旧→新，MessagePager::Messages 语义）
    void SetMessages(const std::vector<Message>& oldestFirst);

    /// \brief 前插一批更早的消息并保持当前视口位置（上拉分页结果落地）。
    ///        行高/前缀和/滚动偏移同步更新：偏移 += 新插入行总高，视口内容
    ///        零跳动；同时重算原首行（索引 0）的合并显示布局（前插后它可能
    ///        与新的前一行构成 grouped）。
    /// \param oldestFirstOlder 更早的消息（旧→新；均早于现有首行）
    void PrependMessages(const std::vector<Message>& oldestFirstOlder);

    /// \brief 当前行数（调试/状态用）。
    size_t GetRowCount() const { return m_rows.size(); }

    /// \brief 注入"滚动到顶需加载更早历史"回调（UI 线程同步触发；回调生命周期
    ///        须覆盖本控件——典型用法：CMainDlg 以捕获 this 的 lambda 注入）。
    void SetLoadMoreCallback(std::function<void()> callback);

    bool AtEnd() const { return MaxScroll() - m_scrollPos < 12; }
    void ToEnd();
    void RefreshDate();
    void Update(const std::vector<Message>& messages, bool follow);
    void Avatar(const std::string& id, std::vector<unsigned char> pixels);
    std::string Hit(CPoint screen) const;

protected:
    afx_msg void OnPaint();
    afx_msg BOOL OnEraseBkgnd(CDC* pDC);
    afx_msg void OnSize(UINT nType, int cx, int cy);
    afx_msg void OnVScroll(UINT nSBCode, UINT nPos, CScrollBar* pScrollBar);
    afx_msg BOOL OnMouseWheel(UINT nFlags, short zDelta, CPoint pt);
    afx_msg void OnKeyDown(UINT nChar, UINT nRepCnt, UINT nFlags);

    DECLARE_MESSAGE_MAP()

private:
    /// \brief 单行布局 + 绘制缓存（与 m_rows 一一对应；不持有原始 Message，
    ///        仅保留重布局/分组判定所需字段与绘制用 UTF-16 缓存）。
    struct RowLayout
    {
        // ---- 源数据（宽度变化重布局、相邻行分组判定用）----
        std::string id;
        std::string sourceText, attachment, senderLabel;
        int replyCount = 0;
        bool wasReply = false;
        std::string senderId;        ///< 发送者 userId（系统消息为空）
        long long timestampMs = 0;   ///< 发送时间（epoch 毫秒；0 = 未知）
        bool isSystem = false;       ///< 系统消息（居中灰色文本）
        bool isSelf = false;         ///< 本人消息（靠右）
        bool edited = false;         ///< 已编辑（头行附标记）
        // ---- 绘制缓存（插入时构建一次，避免逐帧 UTF-8→UTF-16 转换）----
        std::wstring text;           ///< 正文（UTF-16）
        std::wstring nickname;       ///< 昵称（UTF-16；系统消息为空）
        std::wstring timeText;       ///< 时间文本（UTF-16；时间未知为空）
        wchar_t initial = L'?';      ///< 头像占位字母（昵称首字符大写）
        int colorIndex = 0;          ///< 头像/昵称配色索引（userId 哈希）
        // ---- 布局结果（WM_SIZE 宽度变化/前插边界时重算）----
        bool grouped = false;        ///< 与上一行合并显示（省略头像/头行）
        int height = 0;              ///< 行高（像素）
        int bubbleX = 0;             ///< 气泡左边界（系统消息不用）
        int bubbleW = 0;             ///< 气泡宽度（系统消息不用）
        int bubbleH = 0;             ///< 气泡高度（系统消息不用）
    };

    /// \brief 由 Message 构建行布局（源数据 + 绘制缓存；grouped/height 等
    ///        几何字段由 ComputeRowGeometry 按宽度与相邻行计算）。
    static bool Grouped(const RowLayout& row, const RowLayout* prev);
    static bool CanReuse(const RowLayout& row, const Message& message);
    RowLayout BuildRowLayout(const Message& message) const;

    /// \brief 按当前客户区宽度重算全部行布局（grouped/height/bubbleX/bubbleW）
    ///        与前缀和；m_scrollPos 夹取到新范围。
    void RecomputeAllRows();

    /// \brief 重算单行布局（grouped/height/bubbleX/bubbleW；源数据与缓存不变）。
    ///        非 const：内部 MeasureText 需 GetDC（MFC 声明为非 const）。
    void ComputeRowGeometry(RowLayout& row, const RowLayout* prev, int clientWidth);

    /// \brief 重建行高前缀和（m_prefix[i] = 前 i 行高度之和；m_prefix[n] = 总高）。
    void RebuildPrefixSums();

    /// \brief 可见行区间 [first, last)（二分查找；无可见行时返回 {0, 0}）。
    void VisibleRange(int* first, int* last) const;

    /// \brief 总高度（m_prefix 末项；空表为 0）。
    int TotalHeight() const;

    /// \brief 最大滚动偏移（max(0, 总高 - 客户区高)）。
    int MaxScroll() const;

    /// \brief 同步垂直滚动条（范围/页大小/当前位置；SIF_DISABLENOSCROLL 恒显示，
    ///        避免历史加载前后布局跳动）。
    void UpdateScrollbar();

    /// \brief 应用一次滚动（用户输入路径）：夹取偏移、必要时重绘，并在到达
    ///        顶部阈值时触发加载回调（仅用户滚动触发；程序性 SetMessages/
    ///        PrependMessages 不触发，防自动连环拉取）。
    void ScrollByPixels(int deltaPixels);

    /// \brief 绘制整个客户区内容（白底 + 可见行/空态提示；OnPaint 双缓冲
    ///        的内存 DC 与直接绘制兜底路径共用）。
    void DrawContent(CDC* pDC) const;

    /// \brief 绘制单行（气泡/头像/头行/系统消息；见类注释【气泡布局】）。
    void DrawRow(CDC* pDC, size_t index, int rowTop, int clientWidth) const;

    /// \brief 滚动偏移处于顶部阈值内且存在加载回调时，同步通知父窗口
    ///        （重入防护由父窗口的"加载中"标志承担）。
    void NotifyLoadMoreAtTop() const;

    /// \brief 居中绘制空列表提示（OnPaint 空表路径）。
    void DrawEmptyHint(CDC* pDC) const;

    /// \brief 确保绘制资源已创建（昵称粗体字体/气泡画刷与描边/头像配色画刷）。
    void EnsureDrawResources() const;

    /// \brief 文本测量（DT_CALCRECT + DT_WORDBREAK，控件字体）：返回换行后
    ///        的宽/高；客户区句柄不可用时返回保守估计。
    ///        非 const：GetDC/ReleaseDC 在 MFC 中声明为非 const。
    void MeasureText(const std::wstring& text, int wrapWidth, int* outWidth, int* outHeight);

    std::map<std::string, std::vector<unsigned char>> m_images;
    std::vector<RowLayout> m_rows;       ///< 行布局（旧→新，与显示顺序一致）
    std::vector<int> m_prefix;           ///< 行高前缀和（size = 行数 + 1）
    std::wstring m_emptyHint;            ///< 空列表提示文本
    std::string m_selfUserId;            ///< 当前登录用户 ID（本人消息判定）
    int m_scrollPos = 0;                 ///< 当前滚动偏移（像素，0 = 顶部）
    int m_displayDate = 0;
    int m_lastClientWidth = 0;           ///< 上次布局所用客户区宽度（重布局判定）

    mutable std::function<void()> m_loadMoreCallback;   ///< 到顶加载回调（见 SetLoadMoreCallback）

    // ---- 绘制资源（惰性创建，析构释放；见 EnsureDrawResources）----
    mutable CFont m_nicknameFont;        ///< 昵称粗体字体
    mutable CBrush m_bubbleBrushOther;   ///< 他人气泡底色
    mutable CBrush m_bubbleBrushSelf;    ///< 本人气泡底色
    mutable CPen m_bubblePenOther;       ///< 他人气泡描边
    mutable CPen m_bubblePenSelf;        ///< 本人气泡描边
    mutable CPen m_nullPen;              ///< 空笔（头像圆填充无描边；惰性创建）
    // 头像占位配色画刷（固定数组：CBrush 不可复制/移动，不能用 vector::resize）
    mutable CBrush m_avatarBrushes[kAvatarColorCount];
};
