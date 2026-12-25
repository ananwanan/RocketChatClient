#include "pch.h"
#include "MathLayout.h"
#include <algorithm>
#include <map>
#include <wrl/implements.h>

namespace
{
using Microsoft::WRL::ComPtr;
using Latex::Kind;

struct Piece
{
    ComPtr<IDWriteTextLayout> text;
    float x, y, ruleWidth;
};

// 所有子项使用相对基线的坐标。合并时同时计算升部和降部，供整行布局使用。
struct Box
{
    float width = 0, above = 0, below = 0;
    std::vector<Piece> pieces;

    void Add(Box part, float x, float y)
    {
        if (part.pieces.empty())
            return;
        above = (std::max)(above, part.above - y);
        below = (std::max)(below, part.below + y);
        width = (std::max)(width, x + part.width);
        for (auto& piece : part.pieces)
        {
            piece.x += x;
            piece.y += y;
            pieces.emplace_back(std::move(piece));
        }
    }

    void Rule(float x, float y, float length)
    {
        above = (std::max)(above, 1.f - y);
        below = (std::max)(below, y + 1.f);
        width = (std::max)(width, x + length);
        pieces.push_back({{}, x, y, length});
    }
};

class Builder
{
    IDWriteFactory* m_factory;
    std::map<float, ComPtr<IDWriteTextFormat>> m_formats;
    bool m_ok = true;

    Box Text(const std::wstring& value, float size)
    {
        if (value.empty() || !m_ok)
            return {};
        auto& format = m_formats[size];
        if (!format &&
            FAILED(m_factory->CreateTextFormat(
                L"Cambria Math", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &format)))
        {
            m_ok = false;
            return {};
        }
        ComPtr<IDWriteTextLayout> run;
        DWRITE_TEXT_METRICS metrics{};
        DWRITE_LINE_METRICS line{};
        UINT32 count{};
        if (FAILED(m_factory->CreateTextLayout(
                value.data(), static_cast<UINT32>(value.size()), format.Get(), 65536.f, 65536.f, &run)) ||
            FAILED(run->GetMetrics(&metrics)) || FAILED(run->GetLineMetrics(&line, 1, &count)) || count != 1)
        {
            m_ok = false;
            return {};
        }
        Box result;
        result.width = metrics.widthIncludingTrailingWhitespace;
        result.above = line.baseline;
        result.below = line.height - line.baseline;
        result.pieces.push_back({std::move(run), 0, -line.baseline, 0});
        return result;
    }

public:
    explicit Builder(IDWriteFactory* factory) : m_factory(factory) {}

    bool Ready() const { return m_ok; }

    Box Build(const Latex::Node& node, float em)
    {
        if (node.kind == Kind::Text)
            return Text(node.text, em);
        Box result;
        const auto& children = node.children;
        if (node.kind == Kind::Row)
        {
            for (const auto& child : children)
                result.Add(Build(child, em), result.width, 0);
        }
        else if (node.kind == Kind::Scripts)
        {
            const float scriptSize = (std::max)(8.f, em * .73f);
            result = Build(children[0], em);
            const float x = result.width + .5f;
            const float up = (std::max)(em * .49f, result.above - .4f * em);
            const float down = (std::max)(em * .33f, result.below + .09f * em);
            result.Add(Build(children[1], scriptSize), x, -up);
            result.Add(Build(children[2], scriptSize), x, down);
        }
        else if (node.kind == Kind::Fraction)
        {
            const float fractionSize = (std::max)(9.f, em * .88f);
            auto top = Build(children[0], fractionSize);
            auto bottom = Build(children[1], fractionSize);
            const float width = (std::max)(top.width, bottom.width) + 5.f;
            const float axis = -.26f * em;
            const float leftTop = (width - top.width) / 2.f, leftBottom = (width - bottom.width) / 2.f;
            const float topY = axis - top.below - 1.f, bottomY = axis + bottom.above + 1.f;
            result.Add(std::move(top), leftTop, topY);
            result.Add(std::move(bottom), leftBottom, bottomY);
            result.Rule(0, axis, width);
        }
        else
        {
            auto inside = Build(children[0], em);
            if (node.kind == Kind::Radical)
            {
                const float height = inside.above + inside.below;
                auto root = Text(L"√", (std::max)(em, height * .95f));
                const float left = root.width;
                const float y = inside.below - root.below;
                result.Add(std::move(root), 0, y);
                result.Rule(left - 1.f, -inside.above + 1.f, inside.width + 2.f);
                result.Add(std::move(inside), left, 0);
            }
            else
            {
                const float y = node.kind == Kind::Underline ? inside.below : -inside.above;
                result.Rule(0, y, inside.width);
                result.Add(std::move(inside), 0, 0);
            }
        }
        return result;
    }
};

class Formula final
    : public Microsoft::WRL::
          RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDWriteInlineObject>
{
public:
    Box box;

    HRESULT STDMETHODCALLTYPE
    Draw(void* context, IDWriteTextRenderer* renderer, FLOAT x, FLOAT y, BOOL, BOOL rtl, IUnknown* effect) override
    {
        if (!renderer)
            return E_POINTER;
        if (rtl)
            x -= box.width + 4.f;
        x += 2.f;
        y += box.above + 2.f;
        for (const auto& piece : box.pieces)
        {
            HRESULT hr;
            if (piece.text)
                hr = piece.text->Draw(context, renderer, x + piece.x, y + piece.y);
            else
            {
                DWRITE_UNDERLINE rule{
                    piece.ruleWidth,
                    1.f,
                    0.f,
                    1.f,
                    DWRITE_READING_DIRECTION_LEFT_TO_RIGHT,
                    DWRITE_FLOW_DIRECTION_TOP_TO_BOTTOM,
                    L"zh-CN",
                    DWRITE_MEASURING_MODE_NATURAL};
                hr = renderer->DrawUnderline(context, x + piece.x, y + piece.y, &rule, effect);
            }
            if (FAILED(hr))
                return hr;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override
    {
        *metrics = {box.width + 4.f, box.above + box.below + 4.f, box.above + 2.f, FALSE};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* metrics) override
    {
        *metrics = {};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION* before, DWRITE_BREAK_CONDITION* after) override
    {
        *before = *after = DWRITE_BREAK_CONDITION_CAN_BREAK;
        return S_OK;
    }
};
}

void MathLayout::Attach(
    IDWriteFactory* factory,
    IDWriteTextLayout* layout,
    const Latex::Span& span,
    float fontSize,
    float available)
{
    auto object = Microsoft::WRL::Make<Formula>();
    if (!object)
        return;
    Builder builder(factory);
    object->box = builder.Build(span.root, fontSize * (span.block ? 1.3f : 1.08f));
    if (!builder.Ready() || object->box.width <= 0 || object->box.width + 4.f > available)
        return;
    layout->SetInlineObject(object.Get(), {static_cast<UINT32>(span.start), static_cast<UINT32>(span.length)});
}
