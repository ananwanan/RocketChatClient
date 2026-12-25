#pragma once

#include "core/model/Message.h"
#include "Emoji.h"
#include "core/net/MediaQueue.h"

#include <cstddef>
#include <map>
#include <set>
#include <functional>
#include <string>
#include <vector>

/// 变高消息气泡。行高前缀和用于定位可见行，折叠行高度视为零。
/// 普通行复用布局，线程回复根据已加载的父消息更新。数据与绘制都在 UI 线程。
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

    /// 设置当前登录站点，只有同站上传附件才显示下载或预览入口。
    void SetServerUrl(const std::string& url) { m_server = url; }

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

    /// 切换到搜索视图前保存阅读位置及折叠状态，回到会话时按消息 ID 定位。
    struct ReadingPosition
    {
        std::string id, tail;
        int inset = 0;
        std::set<std::string> folded;
    };

    ReadingPosition Remember() const;
    void Restore(const ReadingPosition& position);

    bool AtEnd() const { return MaxScroll() - m_scrollPos < 12; }

    void ToEnd();
    void RefreshDate();
    /// 只为可见消息加载，按路径缓存有限数量的缩略图。
    std::string NextThumbnail() const;
    void Thumbnail(const std::string& path, MediaQueue::PreviewPtr data);

    void Background(MediaQueue::PreviewPtr data)
    {
        m_background = std::move(data);
        Invalidate(FALSE);
    }

    void RefreshTheme();
    void ShowThumbnails(bool enabled);
    /// 已选中的显示文本，跨气泡用 CRLF 分隔。
    std::wstring SelectedText() const;
    void Update(const std::vector<Message>& messages, bool follow);
    void Avatar(const std::string& id, std::vector<unsigned char> pixels);
    enum class Part
    {
        None,
        Body,
        Avatar,
        Group,
        Attachment,
        Links
    };
    /// 将屏幕坐标定位到气泡、头像、分组开关或操作区域。
    std::string Hit(CPoint screen, Part* part = nullptr) const;

    /// 用户主动点击附件或链接时回调父窗口。
    void SetActivateCallback(std::function<void(const std::string&, bool)> fn) { m_activate = std::move(fn); }

protected:
    afx_msg void OnPaint();
    afx_msg void OnLButtonDown(UINT flags, CPoint point);
    afx_msg void OnMouseMove(UINT flags, CPoint point);
    afx_msg void OnCaptureChanged(CWnd* window);
    afx_msg void OnLButtonUp(UINT flags, CPoint point);
    afx_msg BOOL OnSetCursor(CWnd* window, UINT hit, UINT message);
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
        std::string sourceText, attachment, senderLabel, quotedText, filePath;
        std::wstring fileAction, linkAction;
        std::shared_ptr<Emoji::Layout> emoji;
        std::vector<Latex::Span> formulas;

        void PrependQuote(const std::wstring& quote)
        {
            text.insert(0, quote);
            for (auto& formula : formulas)
                formula.start += quote.size();
        }

        Message::Media media = Message::Media::File;
        bool hidden = false, folded = false;
        size_t groupSize = 1;
        bool thumbnails = true;

        int PreviewHeight() const
        {
            return thumbnails && !fileAction.empty() && media != Message::Media::File ? 154 : 0;
        }

        int ActionHeight() const { return fileAction.empty() && linkAction.empty() ? 0 : 26; }

        int replyCount = 0;
        bool wasReply = false, encrypted = false;
        std::string senderId;       ///< 发送者 userId（系统消息为空）
        long long timestampMs = 0;  ///< 发送时间（epoch 毫秒；0 = 未知）
        bool isSystem = false;      ///< 系统消息（居中灰色文本）
        bool isSelf = false;        ///< 本人消息（靠右）
        bool edited = false;        ///< 已编辑（头行附标记）
        // ---- 绘制缓存（插入时构建一次，避免逐帧 UTF-8→UTF-16 转换）----
        std::wstring text;       ///< 正文（UTF-16）
        std::wstring nickname;   ///< 昵称（UTF-16；系统消息为空）
        std::wstring timeText;   ///< 时间文本（UTF-16；时间未知为空）
        wchar_t initial = L'?';  ///< 头像占位字母（昵称首字符大写）
        int colorIndex = 0;      ///< 头像/昵称配色索引（userId 哈希）
        // ---- 布局结果（WM_SIZE 宽度变化/前插边界时重算）----
        bool grouped = false;  ///< 与上一行合并显示（省略头像/头行）
        int height = 0;        ///< 行高（像素）
        int bubbleX = 0;       ///< 气泡左边界（系统消息不用）
        int bubbleW = 0;       ///< 气泡宽度（系统消息不用）
        int bubbleH = 0;       ///< 气泡高度（系统消息不用）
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

    using Cursor = std::pair<size_t, UINT32>;
    Cursor m_anchor{}, m_caret{};
    bool m_dragging = false;
    bool TextCursor(CPoint pt, Cursor& cursor, bool start) const;
    std::pair<UINT32, UINT32> Selection(size_t index) const;
    void ClearSelection();
    CRect GroupRect(const RowLayout& row, int top, int width) const;
    void ToggleMessages(const std::string& id);
    void RevealNewTail(const std::string& previousTail);
    std::function<void(const std::string&, bool)> m_activate;
    std::set<std::string> m_folded;
    int m_lastClientHeight = 0;
    std::map<std::string, std::vector<unsigned char>> m_images;
    std::map<std::string, MediaQueue::PreviewPtr> m_thumbnails;
    MediaQueue::PreviewPtr m_background;
    bool m_showThumbnails = true;
    std::vector<RowLayout> m_rows;  ///< 行布局（旧→新，与显示顺序一致）
    std::vector<int> m_prefix;      ///< 行高前缀和（size = 行数 + 1）
    std::wstring m_emptyHint;       ///< 空列表提示文本
    std::string m_server;
    std::string m_selfUserId;  ///< 当前登录用户 ID（本人消息判定）
    int m_scrollPos = 0;       ///< 当前滚动偏移（像素，0 = 顶部）
    int m_displayDate = 0;
    int m_lastClientWidth = 0;  ///< 上次布局所用客户区宽度（重布局判定）

    mutable std::function<void()> m_loadMoreCallback;  ///< 到顶加载回调（见 SetLoadMoreCallback）

    // ---- 绘制资源（惰性创建，析构释放；见 EnsureDrawResources）----
    mutable CFont m_nicknameFont;       ///< 昵称粗体字体
    mutable CBrush m_bubbleBrushOther;  ///< 他人气泡底色
    mutable CBrush m_bubbleBrushSelf;   ///< 本人气泡底色
    mutable CPen m_bubblePenOther;      ///< 他人气泡描边
    mutable CPen m_bubblePenSelf;       ///< 本人气泡描边
    mutable CPen m_nullPen;             ///< 空笔（头像圆填充无描边；惰性创建）
    // 头像占位配色画刷（固定数组：CBrush 不可复制/移动，不能用 vector::resize）
    mutable CBrush m_avatarBrushes[kAvatarColorCount];
};
