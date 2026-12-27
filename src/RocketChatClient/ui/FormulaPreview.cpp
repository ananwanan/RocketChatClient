#include "pch.h"
#include "FormulaPreview.h"
#include "Theme.h"
#include <afxcontrolbarutil.h>
#include <algorithm>

using Theme::ChatPx;

bool CFormulaPreview::SetDraft(std::wstring text)
{
    if (!m_hWnd)
        return false;
    // 复用气泡的定界符、代码块和长度规则。每个公式单列一行，不让前面的长段文字挤走预览。
    auto spans = Latex::Preview(text, [](std::wstring&) {});
    std::wstring formulas;
    for (auto& span : spans)
    {
        if (!formulas.empty())
            formulas += L'\n';
        const auto start = formulas.size();
        formulas.append(text, span.start, span.length);
        span.start = start;
    }
    if (formulas == m_text)
        return false;
    m_text = std::move(formulas);
    m_spans = std::move(spans);
    m_layout.reset();
    m_wheel = 0;
    return true;
}

int CFormulaPreview::Measure(int width, int limit)
{
    if (!m_hWnd || m_text.empty() || limit < ChatPx(32))
        return 0;
    const int bar = ::GetSystemMetricsForDpi(SM_CXVSCROLL, ::GetDpiForWindow(m_hWnd));
    const int wrap = (std::min)(ChatPx(460), width - ChatPx(98) - bar);
    if (wrap < 40)
        return 0;
    if (!m_layout || m_wrap != wrap)
    {
        m_wrap = wrap;
        int measured = 0;
        m_layout = Emoji::Measure(m_text, wrap, measured, m_height, m_spans);
        if (!m_layout)
            return 0;
    }
    const int padding = ChatPx(10);
    const int content = m_height + 2 * padding;
    const int height = (std::min)({content, limit, ChatPx(156)});
    const int pos = GetScrollPos(SB_VERT);
    const bool follow = pos >= GetScrollLimit(SB_VERT);
    SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS, 0,
                    content - 1,  static_cast<UINT>(height),      follow ? content - height : pos};
    SetScrollInfo(SB_VERT, &info);
    return height;
}

void CFormulaPreview::Paint(CDC& dc)
{
    CRect client;
    GetClientRect(client);
    CMemDC frame(dc, client);
    auto& canvas = frame.GetDC();
    canvas.FillSolidRect(client, Theme::Panel);
    canvas.FillSolidRect(0, 0, client.Width(), 1, Theme::Border);
    if (!m_layout)
        return;
    const int saved = canvas.SaveDC();
    canvas.SetBkMode(TRANSPARENT);
    canvas.SetTextColor(Theme::Secondary);
    if (auto font = Theme::GetBodyFont())
        canvas.SelectObject(font);
    CRect label(0, 0, ChatPx(76), client.Height());
    canvas.DrawText(L"公式预览", label, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    canvas.FillSolidRect(label.right, ChatPx(10), 1, client.Height() - ChatPx(20), Theme::Border);
    const int top = ChatPx(10) - GetScrollPos(SB_VERT);
    const int x = ChatPx(88);
    CRect body(x, top, x + m_wrap, top + m_height);
    canvas.IntersectClipRect(x, 1, client.right, client.bottom);
    if (!Emoji::Draw(*m_layout, canvas.GetSafeHdc(), body, Theme::Panel, Theme::Ink, 0, 0))
    {
        canvas.SetTextColor(Theme::Ink);
        canvas.DrawText(m_text.c_str(), body, DT_WORDBREAK | DT_NOPREFIX);
    }
    canvas.RestoreDC(saved);
}

LRESULT CFormulaPreview::WindowProc(UINT message, WPARAM wp, LPARAM lp)
{
    if (message == WM_ERASEBKGND)
        return TRUE;
    if (message == WM_PAINT)
    {
        CPaintDC dc(this);
        Paint(dc);
        return 0;
    }
    if (message == WM_VSCROLL || message == WM_MOUSEWHEEL)
    {
        SCROLLINFO info{sizeof(info)};
        if (!GetScrollInfo(SB_VERT, &info, SIF_ALL))
            return 0;
        const int step = ChatPx(24);
        int pos = info.nPos;
        if (message == WM_MOUSEWHEEL)
        {
            m_wheel += GET_WHEEL_DELTA_WPARAM(wp);
            pos -= m_wheel / WHEEL_DELTA * step * 2;
            m_wheel %= WHEEL_DELTA;
        }
        else
        {
            switch (LOWORD(wp))
            {
            case SB_LINEUP:
                pos -= step;
                break;
            case SB_LINEDOWN:
                pos += step;
                break;
            case SB_PAGEUP:
                pos -= static_cast<int>(info.nPage);
                break;
            case SB_PAGEDOWN:
                pos += static_cast<int>(info.nPage);
                break;
            case SB_TOP:
                pos = 0;
                break;
            case SB_BOTTOM:
                pos = info.nMax;
                break;
            case SB_THUMBPOSITION:
            case SB_THUMBTRACK:
                pos = info.nTrackPos;
                break;
            }
        }
        SetScrollPos(SB_VERT, pos);
        Invalidate(FALSE);
        return 0;
    }
    return CWnd::WindowProc(message, wp, lp);
}
