#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <vector>

/// 输入工具栏的非模态表情面板。最近使用记录仅保留在当前登录窗口内。
class CEmojiPicker final : public CWnd
{
public:
    using Callback = std::function<void(const std::wstring&)>;

    /// 紧贴工具栏按钮显示，选择后将完整的 Unicode 序列交给当前会话。
    void Open(CWnd& owner, CWnd& button, Callback insert);
    /// 放弃当前选择，不改变输入区的文本和选区。
    void Close();

private:
    BOOL PreTranslateMessage(MSG* msg) override;
    LRESULT WindowProc(UINT msg, WPARAM wp, LPARAM lp) override;
    void Search(bool show);
    void LayoutGrid();
    void Paint();
    void UpdateHint();
    void Pick(int index);
    void Scroll(int offset);
    int CellAt(CPoint pt) const;
    int TabAt(CPoint pt) const;

    struct Cell
    {
        std::wstring_view symbol;
        CRect box;
    };

    struct Section
    {
        LPCWSTR title;
        int count = 0;
        int top = 0;
    };

    // 字符串均来自常量分类表或 gemoji，不引用编辑框的临时文本。
    std::vector<std::wstring_view> m_recent;
    std::vector<Cell> m_cells;
    std::vector<Section> m_sections;
    Callback m_insert;
    CEdit m_search;
    CToolTipCtrl m_hint;
    CFont m_labelFont;
    CRect m_content, m_tabs;
    bool m_fallback = false;
    int m_step = 0, m_columns = 0, m_offset = 0, m_wheel = 0;
    int m_hot = -1, m_hotTab = -1;
};
