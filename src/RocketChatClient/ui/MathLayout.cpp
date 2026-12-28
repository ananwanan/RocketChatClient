#pragma warning(push, 0)
#include <latex.h>
#include <core/formula.h>
#include <core/macro.h>
#include <fonts/fonts.h>
#include <platform/gdi_win/graphic_win32.h>
#undef TRANSPARENT
#pragma warning(pop)

#include "MathLayout.h"
#include <gdiplus.h>
#include <wrl/implements.h>
#include <cmath>
#include <string_view>

#pragma comment(lib, "gdiplus.lib")

namespace
{
using View = std::wstring_view;

// 仅在 UI 线程第一次排版时创建。使用绝对字体路径，不搜索工作目录、环境变量或外部 XML 字库。
class Engine
{
    ULONG_PTR m_token{};

public:
    Engine()
    {
        std::wstring path(32768, L'\0');
        const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (!length || length >= path.size())
            return;
        path.resize(length);
        path.replace(path.rfind(L'\\') + 1, View::npos, L"microtex");
        tex::RES_BASE = tex::wide2utf8(path);
        Gdiplus::GdiplusStartupInput startup;
        if (Gdiplus::GdiplusStartup(&m_token, &startup, nullptr) != Gdiplus::Ok)
            return;

        // 沿用 LaTeX::init 的内建注册过程，省略可选希腊语、斯拉夫语 XML 扩展。
        tex::NewCommandMacro::_init_();
        tex::DefaultTeXFont::_init_();
        tex::TextRenderingBox::_init_();
    }

    bool Ready() const { return m_token != 0; }

    ~Engine()
    {
        if (m_token)
        {
            tex::LaTeX::release();
            Gdiplus::GdiplusShutdown(m_token);
        }
    }
};

constexpr View SPACE = L" \t\n\r";

bool Letter(wchar_t c)
{
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

// 消息不是可信 TeX 文件。只放行无副作用的排版宏，普通符号由 MicroTeX 的严格模式识别。
bool Allowed(View input)
{
    if (input.empty() || input.size() > 1024)
        return false;
    // MicroTeX 将积分符号注册成零参数宏，和普通符号的识别路径不同。
    constexpr View MACROS =
        L" frac dfrac tfrac binom sqrt text mathrm mathbf mathit mathcal mathbb mathsf mathtt operatorname "
        L" overline underline hat widehat tilde widetilde bar vec dot ddot boxed displaystyle textstyle "
        L" left right vdots ddots int oint iint iiint iiiint idotsint ";
    constexpr View MATRICES = L" matrix pmatrix bmatrix Bmatrix vmatrix Vmatrix smallmatrix cases aligned ";
    View matrix;
    size_t cellStart = 0;
    int columns = 0, expectedColumns = 0;
    bool ascii = true, usesDelimiters = false;
    std::vector<std::pair<size_t, const tex::MacroInfo*>> arguments;
    // 只接受完整的矩形表格。空行和不等长的行在不同环境中会得到不同的补齐结果。
    auto finishCell = [&](size_t end, bool last) {
        if (matrix.empty() || input.find_first_not_of(SPACE, cellStart) >= end || ++columns > 16)
            return false;
        if (!last)
            return true;
        if (expectedColumns && expectedColumns != columns)
            return false;
        expectedColumns = columns;
        columns = 0;
        return true;
    };
    int depth = 0, fences = 0, commands = 0, atoms = 0, cells = 0;
    for (size_t i = 0; i < input.size();)
    {
        const auto c = input[i++];
        if (SPACE.find(c) != View::npos)
            continue;
        ascii = ascii && c < 128;
        if (c < 32 || c == L'%' || c == L'$' || c == L'#' || c == L'@' || ++atoms > 256)
            return false;
        if (c == L'{' && ++depth > 16)
            return false;
        if (c == L'}' && --depth < 0)
            return false;
        if (c == L'&')
        {
            if (!finishCell(i - 1, false) || ++cells > 64)
                return false;
            cellStart = i;
        }
        if (c != L'\\')
            continue;
        if (i == input.size() || ++commands > 64)
            return false;
        const auto start = i;
        if (!Letter(input[i]))
        {
            const auto escape = input[i++];
            if (escape == L'\\')
            {
                if (!finishCell(start - 1, true) || ++cells > 64)
                    return false;
                cellStart = i;
            }
            else if (View(L" {}%$_#&|!,;:").find(escape) == View::npos)
                return false;
            continue;
        }
        while (i < input.size() && Letter(input[i]))
            ++i;
        const auto name = input.substr(start, i - start);
        if (name == L"begin" || name == L"end")
        {
            const size_t end = input.find(L'}', i);
            if (end == View::npos || input[i] != L'{' || end <= i + 1)
                return false;
            const std::wstring env(input.substr(i + 1, end - i - 1));
            if (name == L"begin")
            {
                if (!matrix.empty() || !std::all_of(env.begin(), env.end(), Letter) ||
                    MATRICES.find(L" " + env + L" ") == View::npos)
                    return false;
                matrix = input.substr(i + 1, env.size());
                cellStart = end + 1;
                expectedColumns = 0;
                usesDelimiters = true;
            }
            else
            {
                if (matrix != env || !finishCell(start - 1, true) || ++cells > 64)
                    return false;
                matrix = {};
            }
            i = end + 1;
            continue;
        }
        if (name == L"right")
        {
            if (--fences < 0 || input.find_first_not_of(SPACE, i) == View::npos)
                return false;
            usesDelimiters = true;
        }
        auto macro = tex::MacroInfo::get(std::wstring(name));
        if (!macro)
            continue;
        if (MACROS.find(L" " + std::wstring(name) + L" ") == View::npos)
            return false;
        if (name == L"left" && ++fences > 16)
            return false;
        if (macro->_argc)
            arguments.emplace_back(i, macro);
    }
    // 上游对环境和伸缩定界符用窄字符 isalpha 判别边界，非 ASCII 内容留给原文显示。
    if (depth || fences || !matrix.empty() || !atoms || (usesDelimiters && !ascii))
        return false;
    // MicroTeX 会补空参数，消息预览应保留残缺命令的源码。复用其参数读取器，不做宏展开。
    for (const auto& [pos, macro] : arguments)
    {
        tex::Formula scratch;
        tex::TeXParser reader(false, std::wstring(input.substr(pos)), &scratch, false);
        tex::Args args;
        reader.getOptsArgs(macro->_argc, macro->_posOpts, args);
        for (int n = 1; n <= macro->_argc; ++n)
            if (args[n].find_first_not_of(SPACE) == View::npos || args[n] == L"}" || args[n] == L"&")
                return false;
        if (size_t(reader.getPos()) > input.size() - pos)
            return false;
    }
    return true;
}

// Direct2D 不向内嵌对象公开绘制目标。仅在同步 DrawTextLayout 回调期间借用当前目标和主题画刷。
struct Paint
{
    ID2D1RenderTarget* target;
    ID2D1Brush* ink;
};

thread_local Paint paint{};

class InlineFormula final
    : public Microsoft::WRL::
          RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDWriteInlineObject>
{
    std::vector<BYTE> m_mask;
    DWRITE_INLINE_OBJECT_METRICS m_metrics{};

public:
    bool Render(const std::wstring& expression, bool block, float em, float available)
    {
        static Engine engine;
        if (!engine.Ready() || !Allowed(expression))
            return false;

        tex::Formula formula;
        tex::TeXParser parser(false, expression, &formula);
        parser.parse();
        tex::TeXRenderBuilder builder;
        builder.setStyle(block ? tex::TexStyle::display : tex::TexStyle::text);
        builder.setTextSize(em * (block ? 1.3f : 1.08f));
        std::unique_ptr<tex::TeXRender> render(builder.build(formula));

        const auto width = render->getWidth(), height = render->getHeight();
        if (width <= 0 || height <= 0 || width > available || width > 2048 || height > 384 || width * height > 131072)
            return false;

        // 只缓存透明度。缩放时重新排版，切换深浅主题和选择文本时沿用同一份像素。
        std::vector<UINT32> pixels(width * height);
        {
            Gdiplus::Bitmap bitmap(
                width, height, width * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(pixels.data()));
            if (bitmap.GetLastStatus() != Gdiplus::Ok)
                return false;
            Gdiplus::Graphics graphics(&bitmap);
            tex::Graphics2D_win32 canvas(&graphics);
            render->draw(canvas, 0, 0);
            if (graphics.GetLastStatus() != Gdiplus::Ok)
                return false;
        }
        m_mask.resize(pixels.size());
        std::transform(pixels.begin(), pixels.end(), m_mask.begin(), [](UINT32 pixel) { return BYTE(pixel >> 24); });
        if (std::none_of(m_mask.begin(), m_mask.end(), [](BYTE pixel) { return pixel != 0; }))
            return false;
        m_metrics = {float(width), float(height), float(height - render->getDepth()), FALSE};
        return true;
    }

    HRESULT STDMETHODCALLTYPE Draw(void*, IDWriteTextRenderer*, FLOAT x, FLOAT y, BOOL, BOOL rtl, IUnknown*) override
    {
        if (!paint.target || !paint.ink)
            return E_UNEXPECTED;
        const auto size = D2D1::SizeU(UINT32(m_metrics.width), UINT32(m_metrics.height));
        const auto props =
            D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        Microsoft::WRL::ComPtr<ID2D1Bitmap> mask;
        const auto hr = paint.target->CreateBitmap(size, m_mask.data(), size.width, props, &mask);
        if (FAILED(hr))
            return hr;
        if (rtl)
            x -= m_metrics.width;
        // 与目标像素网格对齐，避免小字号字形被二次线性插值。
        x = std::round(x);
        y = std::round(y);
        const auto area = D2D1::RectF(x, y, x + m_metrics.width, y + m_metrics.height);
        const auto mode = paint.target->GetAntialiasMode();
        paint.target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        paint.target->FillOpacityMask(mask.Get(), paint.ink, D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &area);
        paint.target->SetAntialiasMode(mode);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override
    {
        *metrics = m_metrics;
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

HRESULT MathLayout::CreateLayout(
    IDWriteFactory* factory,
    IDWriteTextFormat* format,
    const std::wstring& text,
    const std::vector<Latex::Span>& spans,
    float width,
    IDWriteTextLayout** result) noexcept
{
    auto create = [&](const std::wstring& body) {
        return factory->CreateTextLayout(body.data(), UINT32(body.size()), format, width, 10000000.f, result);
    };
    if (spans.empty())
        return create(text);

    try
    {
        std::wstring body(text);
        std::vector<std::pair<DWRITE_TEXT_RANGE, Microsoft::WRL::ComPtr<InlineFormula>>> objects;
        for (const auto& span : spans)
        {
            const auto [start, length, block, delimiter] = span;
            if (start > body.size() || length > body.size() - start || delimiter > 2 || length <= 2 * delimiter)
                continue;
            try
            {
                auto object = Microsoft::WRL::Make<InlineFormula>();
                auto expression = text.substr(start + delimiter, length - 2 * delimiter);
                if (!object || !object->Render(expression, block, format->GetFontSize(), width))
                    continue;
                objects.emplace_back(DWRITE_TEXT_RANGE{UINT32(start), UINT32(length)}, std::move(object));
                // 内嵌对象不能跨段落。只在成功排版的显示副本中替换换行，保留复制用的原文和 UTF-16 偏移。
                for (size_t i = start; i < start + length; ++i)
                    if (body[i] == L'\r' || body[i] == L'\n')
                        body[i] = L' ';
            }
            catch (...)
            {
                // 缺失字体或语法错误仅影响这一段。
            }
        }

        const auto hr = create(body);
        if (SUCCEEDED(hr))
            for (const auto& [range, object] : objects)
                (*result)->SetInlineObject(object.Get(), range);
        return hr;
    }
    catch (...)
    {
        return create(text);
    }
}

ID2D1RenderTarget* MathLayout::DrawingTarget() noexcept
{
    return paint.target;
}

void MathLayout::DrawTextLayout(
    ID2D1RenderTarget* target,
    D2D1_POINT_2F origin,
    IDWriteTextLayout* layout,
    ID2D1Brush* ink)
{
    const auto saved = paint;
    paint = {target, ink};
    target->DrawTextLayout(origin, layout, ink, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    paint = saved;
}
