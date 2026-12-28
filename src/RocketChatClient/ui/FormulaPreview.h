#pragma once
#include "Emoji.h"

/// 输入栏上方的只读公式预览，保留原生编辑框作为唯一的消息来源。
class CFormulaPreview final : public CWnd
{
public:
    /// 只提取已闭合的公式。返回 true 时需要重新分配消息列表和预览区的高度。
    bool SetDraft(std::wstring text);
    /// 复用气泡排版，按可用空间限制高度，过长时启用系统垂直滚动条。
    int Measure(int width, int limit);

    /// 下次布局以当前全局字体重新测量。
    void ResetFont() { m_layout.reset(); }

private:
    std::wstring m_text;
    std::vector<Latex::Span> m_spans;
    std::shared_ptr<Emoji::Layout> m_layout;
    int m_wrap = 0, m_height = 0, m_wheel = 0;
    LRESULT WindowProc(UINT message, WPARAM wp, LPARAM lp) override;
    void Paint(CDC& dc);
};
