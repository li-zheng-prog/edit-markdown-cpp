// ============================================================================
// preview_view.cpp —— Markdown Direct2D 实时预览视图与 PDF 导出引擎
// ----------------------------------------------------------------------------
// 核心流水线：
// 1. 解析层：先提取 LaTeX 公式并扫描围栏代码块，再通过 md4c 构建包含标题、段落、
//    嵌套引用/GitHub Callout、列表/任务框、语法高亮代码块、表格、思维导图与流程图的 AST。
// 2. 预构建层（rebuildBlocks）：仅在文档/主题/字号/DPI 变更时创建与宽度无关的
//    DirectWrite 文本布局、行内代码胶囊/数学内联对象及图表节点排版，避免拖拽卡顿。
// 3. 重排与渲染层（reflowForWidth / paintToDc）：零 COM 分配完成宽度重排，通过可复用
//    32bpp DIB 后备缓冲与 Direct2D 渲染可视区图元，支持文本划选、复制、平滑滚动以及
//    思维导图/流程图画布的平移、缩放、节点折叠和源码行联动跳转。
// 4. PDF 导出层（PdfExportHelper / exportMarkdownToPdf）：智能分页避免跨页腰斩与孤立标题，
//    优先通过 Direct2D 1.1 + Microsoft Print to PDF 导出矢量 PDF，不可用时自动降级为
//    192 DPI WIC JPEG 多页 PDF 1.4 写入器。
// ============================================================================

#include "preview_view.h"
#include "document.h"
#include "dx_loader.h"
#include "flowchart.h"
#include "markdown.h"
#include "math_ast.h"
#include "math_render.h"
#include "mindmap.h"
#include "pixel_draw.h"
#include "syntax.h"
#include "md4c.h"
extern "C" {
#include "entity.h"
}

#include <d2d1_1.h>
#include <d3d11.h>
#include <documenttarget.h>
#include <dwrite.h>
#include <dxgi.h>
#include <ocidl.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <uxtheme.h>
#include <wincodec.h>
#include <windowsx.h>
#include <winspool.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define MOYING_HAS_SSE2 1
#else
#define MOYING_HAS_SSE2 0
#endif
#include <limits>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace moying {
namespace {

constexpr wchar_t kPreviewClass[] = L"MoyingD2DPreview";
constexpr wchar_t kInlineObjectChar = L'\uFFFC';

// ---------------------------------------------------------------------------
// 基础 COM 智能指针、Direct2D 连续曲率几何与文本/剪贴板工具
// ---------------------------------------------------------------------------

// 轻量级 COM 智能指针，自动管理 IUnknown 引用计数
template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr& other) : ptr_(other.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    ComPtr& operator=(const ComPtr& other) {
        if (this != &other) {
            if (other.ptr_) other.ptr_->AddRef();
            reset();
            ptr_ = other.ptr_;
        }
        return *this;
    }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }
    void reset(T* p = nullptr) {
        if (ptr_) ptr_->Release();
        ptr_ = p;
    }
    T* get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }
    T** put() {
        reset();
        return &ptr_;
    }

private:
    T* ptr_ = nullptr;
};

D2D1_COLOR_F toD2dColor(COLORREF c, float alpha = 1.0f) {
    return D2D1_COLOR_F{
        GetRValue(c) / 255.0f,
        GetGValue(c) / 255.0f,
        GetBValue(c) / 255.0f,
        alpha,
    };
}

D2D1_RECT_F makeRectF(float l, float t, float r, float b) {
    return D2D1_RECT_F{l, t, r, b};
}

D2D1_ROUNDED_RECT makeRoundedRect(float l, float t, float r, float b, float rad) {
    return D2D1_ROUNDED_RECT{D2D1_RECT_F{l, t, r, b}, rad, rad};
}

D2D1_POINT_2F makePointF(float x, float y) {
    return D2D1_POINT_2F{x, y};
}

// 使用 Apple 连续曲率圆角算法构造 Direct2D 路径几何体（支持按四角独立开关圆角）
ComPtr<ID2D1PathGeometry> buildContinuousRectGeometry(
    ID2D1Factory* factory, float l, float t, float r, float b, float radius,
    bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    apple::emitContinuousRoundRect(
        l, t, r - l, b - t, radius,
        roundTL, roundTR, roundBR, roundBL,
        [&](apple::Point2F p) { sink->BeginFigure(makePointF(p.x, p.y), D2D1_FIGURE_BEGIN_FILLED); },
        [&](apple::Point2F p) { sink->AddLine(makePointF(p.x, p.y)); },
        [&](apple::Point2F c1, apple::Point2F c2, apple::Point2F end) {
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                makePointF(c1.x, c1.y), makePointF(c2.x, c2.y), makePointF(end.x, end.y)});
        },
        [&]() { sink->EndFigure(D2D1_FIGURE_END_CLOSED); });
    if (FAILED(sink->Close())) return {};
    return geom;
}

void fillContinuousRect(
    ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1Brush* brush,
    float l, float t, float r, float b, float radius,
    bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
    if (!rt || !brush || r <= l || b <= t) return;
    if (auto geom = buildContinuousRectGeometry(factory, l, t, r, b, radius, roundTL, roundTR, roundBR, roundBL)) {
        rt->FillGeometry(geom.get(), brush);
    } else {
        const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, radius);
        rt->FillRoundedRectangle(&rr, brush);
    }
}

void drawContinuousRect(
    ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1Brush* brush,
    float l, float t, float r, float b, float radius, float strokeWidth,
    bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
    if (!rt || !brush || r <= l || b <= t || strokeWidth <= 0.0f) return;
    if (auto geom = buildContinuousRectGeometry(factory, l, t, r, b, radius, roundTL, roundTR, roundBR, roundBL)) {
        rt->DrawGeometry(geom.get(), brush, strokeWidth);
    } else {
        const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, radius);
        rt->DrawRoundedRectangle(&rr, brush, strokeWidth);
    }
}

D2D1_MATRIX_3X2_F identityMatrix() {
    D2D1_MATRIX_3X2_F m{};
    m._11 = 1.0f;
    m._22 = 1.0f;
    return m;
}

bool ptInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

void appendCodepointUtf16(std::wstring& out, unsigned cp) {
    if ((cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff || cp == 0) cp = 0xfffd;
    if (cp > 0xffff) {
        const unsigned pair = cp - 0x10000;
        out.push_back(static_cast<wchar_t>(0xd800 + (pair >> 10)));
        out.push_back(static_cast<wchar_t>(0xdc00 + (pair & 0x3ff)));
    } else {
        out.push_back(static_cast<wchar_t>(cp));
    }
}

// 解码 HTML 数字字符引用（&#123; / &#x1A;）及命名实体（如 &nbsp;、&mdash;）为 UTF-16
std::wstring decodeEntity(std::string_view t) {
    std::wstring out;
    if (t.size() > 3 && t[1] == '#') {
        const bool hex = t[2] == 'x' || t[2] == 'X';
        unsigned cp = 0;
        const char* end = t.data() + t.size() - 1;
        const auto res = std::from_chars(t.data() + (hex ? 3 : 2), end, cp, hex ? 16 : 10);
        if (res.ec == std::errc{} && res.ptr == end) {
            appendCodepointUtf16(out, cp);
        } else {
            appendCodepointUtf16(out, 0xfffd);
        }
        return out;
    }
    if (const auto* item = entity_lookup(t.data(), t.size())) {
        appendCodepointUtf16(out, item->codepoints[0]);
        if (item->codepoints[1]) appendCodepointUtf16(out, item->codepoints[1]);
        return out;
    }
    return toWide(t);
}

bool isHtmlBreakTag(std::string_view html) {
    size_t s = 0, e = html.size();
    while (s < e && (html[s] == ' ' || html[s] == '\t')) ++s;
    while (e > s && (html[e - 1] == ' ' || html[e - 1] == '\t')) --e;
    if (e - s < 4 || html[s] != '<' || html[e - 1] != '>') return false;
    ++s;
    --e;
    while (s < e && (html[s] == ' ' || html[s] == '\t')) ++s;
    if (e - s < 2) return false;
    char c0 = html[s];
    char c1 = html[s + 1];
    if (c0 >= 'A' && c0 <= 'Z') c0 = static_cast<char>(c0 - 'A' + 'a');
    if (c1 >= 'A' && c1 <= 'Z') c1 = static_cast<char>(c1 - 'A' + 'a');
    if (c0 != 'b' || c1 != 'r') return false;
    s += 2;
    while (s < e && (html[s] == ' ' || html[s] == '\t')) ++s;
    if (s < e && html[s] == '/') ++s;
    while (s < e && (html[s] == ' ' || html[s] == '\t')) ++s;
    return s == e;
}

void copyTextToClipboard(HWND hwnd, const std::wstring& text) {
    if (!hwnd || text.empty()) return;
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        if (void* dst = GlobalLock(mem)) {
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(mem);
        }
        SetClipboardData(CF_UNICODETEXT, mem);
    }
    CloseClipboard();
}

// 可复用的 32bpp Top-Down DIB 后备缓冲：供 ID2D1DCRenderTarget 绑定实现无撕裂离屏渲染，
// 按 64px 步进对齐分配并在窗口缩小时释放多余内存
// Reusable 32bpp top-down GDI DIB section for zero-tear, zero-stall DC Direct2D rendering
class DibBackbuffer {
public:
    DibBackbuffer() = default;
    ~DibBackbuffer() { reset(); }
    DibBackbuffer(const DibBackbuffer&) = delete;
    DibBackbuffer& operator=(const DibBackbuffer&) = delete;

    HDC ensure(HDC targetDc, int width, int height) {
        const int reqW = std::max(1, width);
        const int reqH = std::max(1, height);
        if (!memDc_ || !bitmap_ || reqW > capW_ || reqH > capH_ ||
            (capW_ > 512 && reqW * 3 < capW_ * 2) || (capH_ > 512 && reqH * 3 < capH_ * 2)) {
            reset();
            memDc_ = CreateCompatibleDC(targetDc);
            if (!memDc_) return nullptr;
            const int allocW = ((reqW + 63) / 64) * 64;
            const int allocH = ((reqH + 63) / 64) * 64;
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = allocW;
            bmi.bmiHeader.biHeight = -allocH; // top-down 32bpp B8G8R8A8
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            bitmap_ = CreateDIBSection(memDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (!bitmap_ || !bits) {
                if (bitmap_) { DeleteObject(bitmap_); bitmap_ = nullptr; }
                DeleteDC(memDc_);
                memDc_ = nullptr;
                return nullptr;
            }
            oldBitmap_ = static_cast<HBITMAP>(SelectObject(memDc_, bitmap_));
            bits_ = bits;
            capW_ = allocW;
            capH_ = allocH;
        }
        return memDc_;
    }

    void makeOpaque(int width, int height) {
        if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
        const int w = std::min(width, capW_);
        const int h = std::min(height, capH_);
        if (w <= 0 || h <= 0) return;
        GdiFlush();
        auto* pixels = static_cast<uint32_t*>(bits_);
#if MOYING_HAS_SSE2
        const __m128i alphaOr = _mm_set1_epi32(static_cast<int>(0xFF000000u));
#endif
        for (int y = 0; y < h; ++y) {
            uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
            int x = 0;
#if MOYING_HAS_SSE2
            for (; x + 4 <= w; x += 4) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(row + x), _mm_or_si128(v, alphaOr));
            }
#endif
            for (; x < w; ++x) {
                row[x] |= 0xFF000000u;
            }
        }
    }

    void fillSolidOpaque(int width, int height, COLORREF color) {
        if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
        const int w = std::min(width, capW_);
        const int h = std::min(height, capH_);
        if (w <= 0 || h <= 0) return;
        GdiFlush();
        const uint32_t px = 0xFF000000u |
            (static_cast<uint32_t>(GetRValue(color)) << 16) |
            (static_cast<uint32_t>(GetGValue(color)) << 8) |
            static_cast<uint32_t>(GetBValue(color));
        auto* pixels = static_cast<uint32_t*>(bits_);
#if MOYING_HAS_SSE2
        const __m128i v = _mm_set1_epi32(static_cast<int>(px));
#endif
        for (int y = 0; y < h; ++y) {
            uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
            int x = 0;
#if MOYING_HAS_SSE2
            for (; x + 4 <= w; x += 4) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(row + x), v);
            }
#endif
            for (; x < w; ++x) {
                row[x] = px;
            }
        }
    }

    void reset() {
        if (memDc_) {
            if (oldBitmap_) {
                SelectObject(memDc_, oldBitmap_);
                oldBitmap_ = nullptr;
            }
            DeleteDC(memDc_);
            memDc_ = nullptr;
        }
        if (bitmap_) {
            DeleteObject(bitmap_);
            bitmap_ = nullptr;
        }
        bits_ = nullptr;
        capW_ = 0;
        capH_ = 0;
    }

    void* bits() const { return bits_; }
    int strideBytes() const { return capW_ * 4; }
    HDC dc() const { return memDc_; }
    int capW() const { return capW_; }
    int capH() const { return capH_; }

private:
    HDC memDc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HBITMAP oldBitmap_ = nullptr;
    void* bits_ = nullptr;
    int capW_ = 0;
    int capH_ = 0;
};

// 自定义 DirectWrite 绘制效果、文本渲染器、行内代码胶囊与行内数学公式对象
// ---------------------------------------------------------------------------
// Custom DirectWrite drawing effect, renderer, Code Pill, and Inline Math
// ---------------------------------------------------------------------------

// {76F8278E-3B2F-49A1-978F-48A6D628B6D1}
static const GUID IID_MoyingColorEffect = {
    0x76f8278e, 0x3b2f, 0x49a1, {0x97, 0x8f, 0x48, 0xa6, 0xd6, 0x28, 0xb6, 0xd1}
};

// 附加到 DirectWrite 文本区间的颜色效果对象，用于在单段布局中区分链接、弱化文字及代码高亮颜色
class ColorDrawingEffect final : public IUnknown {
public:
    explicit ColorDrawingEffect(D2D1_COLOR_F c) : color(c) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == IID_MoyingColorEffect) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) delete this;
        return n;
    }

    D2D1_COLOR_F color;

private:
    std::atomic<ULONG> refCount_{1};
};

// 贯穿 DirectWrite 渲染回调的共享绘制上下文（屏幕渲染与 PDF 矢量打印共用）
struct DrawContext {
    ID2D1Factory* d2dFactory = nullptr;
    ID2D1RenderTarget* rt = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;
    D2D1_COLOR_F defaultColor{};
    float strokeScale = 1.0f;
};

// 行内短代码胶囊内联对象（实现 IDWriteInlineObject）：
// 将较短的 `code` 作为原子内联单元嵌入文本流，首次绘制时缓存局部原点连续圆角路径并复用
class CodePillInlineObject final : public IDWriteInlineObject {
public:
    CodePillInlineObject(
        ComPtr<IDWriteTextLayout> innerLayout,
        float innerTextW,
        float pillHeight,
        float pillBaseline,
        float pillRadius,
        float padX,
        float marginX,
        float borderWidth,
        D2D1_COLOR_F bgColor,
        D2D1_COLOR_F borderColor,
        D2D1_COLOR_F fgColor)
        : innerLayout_(std::move(innerLayout)),
          innerTextW_(innerTextW),
          pillHeight_(pillHeight),
          pillBaseline_(pillBaseline),
          pillRadius_(pillRadius),
          padX_(padX),
          marginX_(marginX),
          borderWidth_(borderWidth),
          bgColor_(bgColor),
          borderColor_(borderColor),
          fgColor_(fgColor) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteInlineObject)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE Draw(
        void* clientDrawingContext,
        IDWriteTextRenderer* renderer,
        FLOAT originX,
        FLOAT originY,
        WINBOOL,
        WINBOOL,
        IUnknown*) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush || !innerLayout_) return S_OK;

        const float pillLeft = std::round(originX + marginX_);
        const float pillW = std::round(innerTextW_ + padX_ * 2.0f);
        const float pillTop = std::round(originY);
        const float pillH = std::round(pillHeight_);

        // 首次绘制时按局部原点 (0,0) 构建并缓存连续圆角几何体，避免每帧重复创建/销毁 COM 路径对象
        if (!fillGeom_ && ctx->d2dFactory && pillW > 0.0f && pillH > 0.0f) {
            fillGeom_ = buildContinuousRectGeometry(ctx->d2dFactory, 0.0f, 0.0f, pillW, pillH, pillRadius_);
            const float half = borderWidth_ * 0.5f;
            strokeGeom_ = buildContinuousRectGeometry(ctx->d2dFactory,
                half, half, pillW - half, pillH - half, std::max(0.5f, pillRadius_ - half));
        }

        if (fillGeom_ && strokeGeom_) {
            D2D1_MATRIX_3X2_F savedMat{};
            ctx->rt->GetTransform(&savedMat);
            D2D1_MATRIX_3X2_F pillMat = savedMat;
            pillMat._31 += pillLeft * savedMat._11 + pillTop * savedMat._21;
            pillMat._32 += pillLeft * savedMat._12 + pillTop * savedMat._22;
            ctx->rt->SetTransform(pillMat);
            ctx->brush->SetColor(bgColor_);
            ctx->rt->FillGeometry(fillGeom_.get(), ctx->brush);
            ctx->brush->SetColor(borderColor_);
            ctx->rt->DrawGeometry(strokeGeom_.get(), ctx->brush, borderWidth_);
            ctx->rt->SetTransform(savedMat);
        } else {
            const float pillRight = pillLeft + pillW;
            const float pillBottom = pillTop + pillH;
            ctx->brush->SetColor(bgColor_);
            fillContinuousRect(ctx->d2dFactory, ctx->rt, ctx->brush, pillLeft, pillTop, pillRight, pillBottom, pillRadius_);

            const float half = borderWidth_ * 0.5f;
            ctx->brush->SetColor(borderColor_);
            drawContinuousRect(ctx->d2dFactory, ctx->rt, ctx->brush,
                pillLeft + half, pillTop + half, pillRight - half, pillBottom - half,
                std::max(0.5f, pillRadius_ - half), borderWidth_);
        }

        const D2D1_COLOR_F savedColor = ctx->defaultColor;
        ctx->defaultColor = fgColor_;
        innerLayout_->Draw(ctx, renderer, pillLeft + padX_, pillTop);
        ctx->defaultColor = savedColor;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override {
        if (!metrics) return E_POINTER;
        metrics->width = innerTextW_ + padX_ * 2.0f + marginX_ * 2.0f;
        metrics->height = pillHeight_;
        metrics->baseline = pillBaseline_;
        metrics->supportsSideways = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* overhangs) override {
        if (!overhangs) return E_POINTER;
        *overhangs = DWRITE_OVERHANG_METRICS{0.0f, 0.0f, 0.0f, 0.0f};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetBreakConditions(
        DWRITE_BREAK_CONDITION* before,
        DWRITE_BREAK_CONDITION* after) override {
        if (before) *before = DWRITE_BREAK_CONDITION_NEUTRAL;
        if (after) *after = DWRITE_BREAK_CONDITION_NEUTRAL;
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    ComPtr<IDWriteTextLayout> innerLayout_;
    ComPtr<ID2D1PathGeometry> fillGeom_;
    ComPtr<ID2D1PathGeometry> strokeGeom_;
    float innerTextW_ = 0.0f;
    float pillHeight_ = 22.0f;
    float pillBaseline_ = 16.5f;
    float pillRadius_ = 6.0f;
    float padX_ = 7.0f;
    float marginX_ = 2.5f;
    float borderWidth_ = 1.0f;
    D2D1_COLOR_F bgColor_{};
    D2D1_COLOR_F borderColor_{};
    D2D1_COLOR_F fgColor_{};
};

// 行内 LaTeX 公式内联对象（实现 IDWriteInlineObject）：
// 将已排版的 MathBox 按基线对齐嵌入 DirectWrite 段落行内
class MathInlineObject final : public IDWriteInlineObject {
public:
    MathInlineObject(std::shared_ptr<MathBox> box, float padX, D2D1_COLOR_F fgColor)
        : box_(std::move(box)), padX_(padX), fgColor_(fgColor) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteInlineObject)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE Draw(
        void* clientDrawingContext,
        IDWriteTextRenderer*,
        FLOAT originX,
        FLOAT originY,
        WINBOOL,
        WINBOOL,
        IUnknown*) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush || !box_) return S_OK;
        box_->draw(ctx->rt, ctx->brush, originX + padX_, originY + box_->ascent, fgColor_);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override {
        if (!metrics) return E_POINTER;
        if (!box_) {
            *metrics = DWRITE_INLINE_OBJECT_METRICS{0, 0, 0, FALSE};
            return S_OK;
        }
        metrics->width = box_->width + padX_ * 2.0f;
        metrics->height = box_->height();
        metrics->baseline = box_->ascent;
        metrics->supportsSideways = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* overhangs) override {
        if (!overhangs) return E_POINTER;
        *overhangs = DWRITE_OVERHANG_METRICS{0.0f, 0.0f, 0.0f, 0.0f};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetBreakConditions(
        DWRITE_BREAK_CONDITION* before,
        DWRITE_BREAK_CONDITION* after) override {
        if (before) *before = DWRITE_BREAK_CONDITION_NEUTRAL;
        if (after) *after = DWRITE_BREAK_CONDITION_NEUTRAL;
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    std::shared_ptr<MathBox> box_;
    float padX_ = 2.0f;
    D2D1_COLOR_F fgColor_{};
};

// 自定义 DirectWrite 文本渲染器（IDWriteTextRenderer）：
// 负责解析 ColorDrawingEffect 局部着色，并绘制字形 Run、下划线、删除线及各类内联对象
class D2DTextRenderer final : public IDWriteTextRenderer {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) ||
            riid == __uuidof(IDWriteTextRenderer)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, WINBOOL* disabled) override {
        if (!disabled) return E_POINTER;
        *disabled = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void* clientDrawingContext, DWRITE_MATRIX* transform) override {
        if (!transform) return E_POINTER;
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (ctx && ctx->rt) {
            D2D1_MATRIX_3X2_F m{};
            ctx->rt->GetTransform(&m);
            transform->m11 = m._11;
            transform->m12 = m._12;
            transform->m21 = m._21;
            transform->m22 = m._22;
            transform->dx = m._31;
            transform->dy = m._32;
        } else {
            *transform = DWRITE_MATRIX{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixelsPerDip) override {
        if (!pixelsPerDip) return E_POINTER;
        *pixelsPerDip = 1.0f;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(
        void* clientDrawingContext,
        FLOAT baselineOriginX,
        FLOAT baselineOriginY,
        DWRITE_MEASURING_MODE mode,
        const DWRITE_GLYPH_RUN* glyphRun,
        const DWRITE_GLYPH_RUN_DESCRIPTION*,
        IUnknown* drawingEffect) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush) return S_OK;
        ctx->brush->SetColor(resolveColor(ctx, drawingEffect));
        ctx->rt->DrawGlyphRun(makePointF(baselineOriginX, baselineOriginY), glyphRun, ctx->brush, mode);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(
        void* clientDrawingContext,
        FLOAT baselineOriginX,
        FLOAT baselineOriginY,
        const DWRITE_UNDERLINE* underline,
        IUnknown* drawingEffect) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush || !underline) return S_OK;
        ctx->brush->SetColor(resolveColor(ctx, drawingEffect));
        const float thick = std::max(1.0f, underline->thickness);
        const D2D1_RECT_F r = makeRectF(
            baselineOriginX,
            baselineOriginY + underline->offset,
            baselineOriginX + underline->width,
            baselineOriginY + underline->offset + thick);
        ctx->rt->FillRectangle(&r, ctx->brush);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawStrikethrough(
        void* clientDrawingContext,
        FLOAT baselineOriginX,
        FLOAT baselineOriginY,
        const DWRITE_STRIKETHROUGH* strikethrough,
        IUnknown* drawingEffect) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush || !strikethrough) return S_OK;
        ctx->brush->SetColor(resolveColor(ctx, drawingEffect));
        const float thick = std::max(1.0f, strikethrough->thickness);
        const D2D1_RECT_F r = makeRectF(
            baselineOriginX,
            baselineOriginY + strikethrough->offset,
            baselineOriginX + strikethrough->width,
            baselineOriginY + strikethrough->offset + thick);
        ctx->rt->FillRectangle(&r, ctx->brush);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawInlineObject(
        void* clientDrawingContext,
        FLOAT originX,
        FLOAT originY,
        IDWriteInlineObject* object,
        WINBOOL isSideways,
        WINBOOL isRtl,
        IUnknown* drawingEffect) override {
        if (!object) return S_OK;
        return object->Draw(clientDrawingContext, this, originX, originY, isSideways, isRtl, drawingEffect);
    }

private:
    static D2D1_COLOR_F resolveColor(DrawContext* ctx, IUnknown* effect) {
        if (effect) {
            void* raw = nullptr;
            if (SUCCEEDED(effect->QueryInterface(IID_MoyingColorEffect, &raw)) && raw) {
                auto* ce = static_cast<ColorDrawingEffect*>(raw);
                const D2D1_COLOR_F c = ce->color;
                ce->Release();
                return c;
            }
        }
        return ctx->defaultColor;
    }

    std::atomic<ULONG> refCount_{1};
};

// Markdown 文档 AST 与 md4c 解析回调（每次 setMarkdown 执行一次）
// ---------------------------------------------------------------------------
// Parsed Markdown Document AST (built once per setMarkdown call via md4c)
// ---------------------------------------------------------------------------

// GitHub 风格引用提示块类型（[!NOTE] / [!TIP] / [!IMPORTANT] / [!WARNING] / [!CAUTION]）
enum class CalloutKind : unsigned char {
    None = 0,
    Note,
    Tip,
    Important,
    Warning,
    Caution,
};

struct InlineRun {
    std::wstring text;
    bool bold = false;
    bool italic = false;
    bool strike = false;
    bool code = false;
    bool math = false;
    bool mathDisplay = false;
    bool link = false;
    bool muted = false;
    std::wstring href;
};

struct TableCellAst {
    bool isHeader = false;
    MD_ALIGN align = MD_ALIGN_DEFAULT;
    std::vector<InlineRun> runs;
};

struct TableRowAst {
    bool isHeader = false;
    std::vector<TableCellAst> cells;
};

enum class BlockKind {
    Heading,
    Paragraph,
    CodeBlock,
    MathBlock,
    MindmapBlock,
    FlowchartBlock,
    Hr,
    BlankSpacer,
    Table,
};

struct BlockAst {
    BlockKind kind = BlockKind::Paragraph;
    int headingLevel = 1;
    int blankLines = 0;
    int quoteDepth = 0;
    std::vector<uint32_t> quoteIds; // Active blockquote container IDs from outer to inner
    int listDepth = 0;
    bool isListItemStart = false;
    bool listOrdered = false;
    unsigned listIndex = 1;
    bool isTask = false;
    bool taskChecked = false;
    std::string codeLangUtf8;
    std::wstring codeLangDisplay;
    std::string codeUtf8;
    std::wstring codeText;
    std::wstring mathLatex;
    MindmapDoc mindmap;
    FlowGraph flowchart;
    int codeBodyStartLine = 0;
    std::vector<InlineRun> runs;
    int tableCols = 0;
    std::vector<TableRowAst> tableRows;
};

struct ParsedDocument {
    std::vector<BlockAst> blocks;
    std::unordered_map<uint32_t, CalloutKind> quoteCallouts;
    std::unordered_map<uint32_t, int> quoteOuterListDepth;
};

// md4c 流式解析状态机：维护嵌套引用栈、列表计数器栈、行内样式深度及数学占位符还原
struct ParseState {
    const std::vector<ExtractedMath>* mathItems = nullptr;
    const std::vector<ScannedFenceBlock>* scannedFences = nullptr;
    size_t nextFenceCursor = 0;
    ParsedDocument doc;

    struct ListFrame {
        bool ordered = false;
        unsigned nextIndex = 1;
    };
    std::vector<ListFrame> lists;
    std::vector<uint32_t> activeQuoteIds;
    uint32_t nextQuoteId = 1;

    bool pendingListMarker = false;
    bool pendingOrdered = false;
    unsigned pendingIndex = 1;
    bool pendingTask = false;
    bool pendingTaskChecked = false;

    bool inHeading = false;
    bool inParagraph = false;
    bool inCode = false;
    bool inTable = false;
    bool inThead = false;
    bool inCell = false;

    int boldDepth = 0;
    int italicDepth = 0;
    int strikeDepth = 0;
    int codeSpanDepth = 0;
    int imageDepth = 0;
    bool imageHadAlt = false;
    bool englishUi = false;
    std::vector<std::wstring> linkStack;

    void attachContext(BlockAst& b) {
        b.quoteIds = activeQuoteIds;
        b.quoteDepth = static_cast<int>(activeQuoteIds.size());
        b.listDepth = static_cast<int>(lists.size());
        if (pendingListMarker) {
            b.isListItemStart = true;
            b.listOrdered = pendingOrdered;
            b.listIndex = pendingIndex;
            b.isTask = pendingTask;
            b.taskChecked = pendingTaskChecked;
            pendingListMarker = false;
        }
    }

    std::vector<InlineRun>* activeRuns() {
        auto& blocks = doc.blocks;
        if (inCell && !blocks.empty() && blocks.back().kind == BlockKind::Table &&
            !blocks.back().tableRows.empty() && !blocks.back().tableRows.back().cells.empty()) {
            return &blocks.back().tableRows.back().cells.back().runs;
        }
        if ((inParagraph || inHeading) && !blocks.empty()) {
            return &blocks.back().runs;
        }
        return nullptr;
    }

    void ensureParagraphForInline() {
        if (inCell || inParagraph || inHeading || inCode) return;
        BlockAst b{};
        b.kind = BlockKind::Paragraph;
        attachContext(b);
        doc.blocks.push_back(std::move(b));
        inParagraph = true;
    }

    void appendInlineRun(const std::wstring& s, bool isMath = false, bool isMathDisplay = false) {
        if (s.empty()) return;
        ensureParagraphForInline();
        auto* runs = activeRuns();
        if (!runs) return;

        if (imageDepth > 0) imageHadAlt = true;

        InlineRun r{};
        r.text = s;
        r.bold = boldDepth > 0;
        r.italic = italicDepth > 0;
        r.strike = strikeDepth > 0;
        r.code = !isMath && (codeSpanDepth > 0);
        r.math = isMath;
        r.mathDisplay = isMathDisplay;
        r.link = !linkStack.empty();
        r.muted = imageDepth > 0;
        if (r.link) r.href = linkStack.back();

        if (!isMath && !runs->empty()) {
            auto& prev = runs->back();
            if (!prev.math && prev.bold == r.bold && prev.italic == r.italic && prev.strike == r.strike &&
                prev.code == r.code && prev.link == r.link && prev.muted == r.muted && prev.href == r.href) {
                prev.text += r.text;
                return;
            }
        }
        runs->push_back(std::move(r));
    }

    void pushTextWithMathSentinels(const std::wstring& s) {
        if (s.empty()) return;
        if (inCode) {
            if (!doc.blocks.empty() && doc.blocks.back().kind == BlockKind::CodeBlock) {
                doc.blocks.back().codeText += s;
            }
            return;
        }

        if (codeSpanDepth > 0 || !mathItems || s.find(kMathSentinelStart) == std::wstring::npos) {
            appendInlineRun(s, false, false);
            return;
        }

        size_t pos = 0;
        while (pos < s.size()) {
            const size_t open = s.find(kMathSentinelStart, pos);
            if (open == std::wstring::npos) {
                appendInlineRun(s.substr(pos), false, false);
                break;
            }
            if (open > pos) {
                appendInlineRun(s.substr(pos, open - pos), false, false);
            }
            const size_t close = s.find(kMathSentinelEnd, open + 1);
            if (close != std::wstring::npos && open + 2 < close && s[open + 1] == L'M') {
                size_t idx = 0;
                bool valid = true;
                for (size_t k = open + 2; k < close; ++k) {
                    if (s[k] < L'0' || s[k] > L'9') { valid = false; break; }
                    idx = idx * 10 + static_cast<size_t>(s[k] - L'0');
                }
                if (valid && idx < mathItems->size()) {
                    const auto& item = (*mathItems)[idx];
                    appendInlineRun(toWide(item.latex), true, item.display);
                    pos = close + 1;
                    continue;
                }
            }
            appendInlineRun(s.substr(open, 1), false, false);
            pos = open + 1;
        }
    }

    void pushCodeUtf8(std::string_view chunk) {
        if (!doc.blocks.empty() && doc.blocks.back().kind == BlockKind::CodeBlock) {
            doc.blocks.back().codeUtf8.append(chunk);
            doc.blocks.back().codeText += toWide(chunk);
        }
    }

    void closeParagraphIfOpen() {
        inParagraph = false;
        inHeading = false;
    }
};

template <class F>
int mdSafe(void* userdata, F&& fn) noexcept {
    try {
        fn(*static_cast<ParseState*>(userdata));
        return 0;
    } catch (...) {
        return 1;
    }
}

// md4c 块级进入回调：建立引用/列表上下文并压入标题、段落、代码块、分隔线或表格 AST 节点
int mdEnterBlock(MD_BLOCKTYPE type, void* detail, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        switch (type) {
        case MD_BLOCK_QUOTE: {
            st.closeParagraphIfOpen();
            const uint32_t qid = st.nextQuoteId++;
            st.doc.quoteOuterListDepth[qid] = static_cast<int>(st.lists.size());
            st.activeQuoteIds.push_back(qid);
            break;
        }
        case MD_BLOCK_UL:
            st.closeParagraphIfOpen();
            st.lists.push_back({false, 1});
            break;
        case MD_BLOCK_OL: {
            st.closeParagraphIfOpen();
            const auto* d = static_cast<const MD_BLOCK_OL_DETAIL*>(detail);
            st.lists.push_back({true, d ? d->start : 1u});
            break;
        }
        case MD_BLOCK_LI: {
            st.closeParagraphIfOpen();
            const auto* d = static_cast<const MD_BLOCK_LI_DETAIL*>(detail);
            st.pendingListMarker = true;
            if (!st.lists.empty()) {
                auto& frame = st.lists.back();
                st.pendingOrdered = frame.ordered;
                st.pendingIndex = frame.nextIndex;
                if (frame.ordered) ++frame.nextIndex;
            } else {
                st.pendingOrdered = false;
                st.pendingIndex = 1;
            }
            st.pendingTask = d && d->is_task != 0;
            st.pendingTaskChecked = d && d->is_task != 0 && d->task_mark != ' ';
            break;
        }
        case MD_BLOCK_H: {
            st.closeParagraphIfOpen();
            const auto* d = static_cast<const MD_BLOCK_H_DETAIL*>(detail);
            BlockAst b{};
            b.kind = BlockKind::Heading;
            b.headingLevel = static_cast<int>(std::clamp(d ? d->level : 1u, 1u, 6u));
            st.attachContext(b);
            st.doc.blocks.push_back(std::move(b));
            st.inHeading = true;
            break;
        }
        case MD_BLOCK_P: {
            st.closeParagraphIfOpen();
            BlockAst b{};
            b.kind = BlockKind::Paragraph;
            st.attachContext(b);
            st.doc.blocks.push_back(std::move(b));
            st.inParagraph = true;
            break;
        }
        case MD_BLOCK_HR: {
            st.closeParagraphIfOpen();
            BlockAst b{};
            b.kind = BlockKind::Hr;
            st.attachContext(b);
            st.doc.blocks.push_back(std::move(b));
            break;
        }
        case MD_BLOCK_CODE: {
            st.closeParagraphIfOpen();
            const auto* d = static_cast<const MD_BLOCK_CODE_DETAIL*>(detail);
            const bool isBlankSpacer = d && d->lang.text && d->lang.size > 0 &&
                std::string_view(d->lang.text, d->lang.size) == kBlankSpacerFenceLang;
            if (isBlankSpacer && st.pendingListMarker) {
                st.ensureParagraphForInline();
                st.closeParagraphIfOpen();
            }
            BlockAst b{};
            b.kind = BlockKind::CodeBlock;
            if (isBlankSpacer) {
                b.quoteIds = st.activeQuoteIds;
                b.quoteDepth = static_cast<int>(st.activeQuoteIds.size());
                b.listDepth = static_cast<int>(st.lists.size());
            } else {
                st.attachContext(b);
            }
            if (d && d->lang.text && d->lang.size > 0) {
                b.codeLangUtf8.assign(d->lang.text, d->lang.size);
                if (!isBlankSpacer) {
                    b.codeLangDisplay = displayCodeLang(b.codeLangUtf8);
                }
            } else {
                b.codeLangDisplay = L"Code";
            }
            st.doc.blocks.push_back(std::move(b));
            st.inCode = true;
            break;
        }
        case MD_BLOCK_TABLE: {
            st.closeParagraphIfOpen();
            const auto* d = static_cast<const MD_BLOCK_TABLE_DETAIL*>(detail);
            BlockAst b{};
            b.kind = BlockKind::Table;
            st.attachContext(b);
            b.tableCols = std::max(1, static_cast<int>(d ? d->col_count : 1u));
            st.doc.blocks.push_back(std::move(b));
            st.inTable = true;
            break;
        }
        case MD_BLOCK_THEAD:
            st.inThead = true;
            break;
        case MD_BLOCK_TR:
            if (st.inTable && !st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::Table) {
                TableRowAst row{};
                row.isHeader = st.inThead;
                st.doc.blocks.back().tableRows.push_back(std::move(row));
            }
            break;
        case MD_BLOCK_TH:
        case MD_BLOCK_TD:
            if (st.inTable && !st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::Table &&
                !st.doc.blocks.back().tableRows.empty()) {
                const auto* d = static_cast<const MD_BLOCK_TD_DETAIL*>(detail);
                TableCellAst cell{};
                cell.isHeader = (type == MD_BLOCK_TH);
                cell.align = d ? d->align : MD_ALIGN_DEFAULT;
                st.doc.blocks.back().tableRows.back().cells.push_back(std::move(cell));
                st.inCell = true;
            }
            break;
        default:
            break;
        }
    });
}

// md4c 块级退出回调：将仅含单个块级公式的段落提升为 MathBlock，并识别思维导图/流程图围栏代码块
int mdLeaveBlock(MD_BLOCKTYPE type, void*, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        switch (type) {
        case MD_BLOCK_QUOTE:
            st.closeParagraphIfOpen();
            if (!st.activeQuoteIds.empty()) st.activeQuoteIds.pop_back();
            break;
        case MD_BLOCK_UL:
        case MD_BLOCK_OL:
            st.closeParagraphIfOpen();
            if (!st.lists.empty()) st.lists.pop_back();
            break;
        case MD_BLOCK_LI:
            if (st.pendingListMarker) {
                st.ensureParagraphForInline();
            }
            st.closeParagraphIfOpen();
            break;
        case MD_BLOCK_H:
            st.inHeading = false;
            break;
        case MD_BLOCK_P: {
            st.inParagraph = false;
            // Promote paragraph containing ONLY a single display math run into BlockKind::MathBlock
            if (!st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::Paragraph) {
                auto& b = st.doc.blocks.back();
                int displayMathIdx = -1;
                bool onlyDisplayMath = true;
                for (size_t i = 0; i < b.runs.size(); ++i) {
                    const auto& r = b.runs[i];
                    if (r.math && r.mathDisplay) {
                        if (displayMathIdx >= 0) { onlyDisplayMath = false; break; }
                        displayMathIdx = static_cast<int>(i);
                    } else {
                        for (wchar_t ch : r.text) {
                            if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') {
                                onlyDisplayMath = false;
                                break;
                            }
                        }
                        if (!onlyDisplayMath) break;
                    }
                }
                if (onlyDisplayMath && displayMathIdx >= 0) {
                    b.kind = BlockKind::MathBlock;
                    b.mathLatex = std::move(b.runs[static_cast<size_t>(displayMathIdx)].text);
                    b.runs.clear();
                }
            }
            break;
        }
        case MD_BLOCK_CODE:
            if (!st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::CodeBlock) {
                auto& b = st.doc.blocks.back();
                while (!b.codeText.empty() && (b.codeText.back() == L'\n' || b.codeText.back() == L'\r')) {
                    b.codeText.pop_back();
                }
                while (!b.codeUtf8.empty() && (b.codeUtf8.back() == '\n' || b.codeUtf8.back() == '\r')) {
                    b.codeUtf8.pop_back();
                }
                if (b.codeLangUtf8 == kMathBlockFenceLang && st.mathItems) {
                    size_t idx = 0;
                    const char* s = b.codeUtf8.data();
                    const char* e = s + b.codeUtf8.size();
                    while (s < e && (*s == ' ' || *s == '\t')) ++s;
                    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) --e;
                    const auto res = std::from_chars(s, e, idx);
                    if (res.ec == std::errc{} && res.ptr == e && idx < st.mathItems->size()) {
                        b.kind = BlockKind::MathBlock;
                        b.mathLatex = toWide((*st.mathItems)[idx].latex);
                        b.codeText.clear();
                        b.codeUtf8.clear();
                    }
                } else if (b.codeLangUtf8 == kBlankSpacerFenceLang) {
                    int extraLines = 0;
                    const char* s = b.codeUtf8.data();
                    const char* e = s + b.codeUtf8.size();
                    while (s < e && (*s == ' ' || *s == '\t')) ++s;
                    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) --e;
                    const auto res = std::from_chars(s, e, extraLines);
                    if (res.ec == std::errc{} && res.ptr == e && extraLines > 0) {
                        b.kind = BlockKind::BlankSpacer;
                        b.blankLines = std::min(extraLines, 1000);
                        b.codeText.clear();
                        b.codeUtf8.clear();
                        b.codeLangUtf8.clear();
                        b.codeLangDisplay.clear();
                    } else {
                        st.doc.blocks.pop_back();
                    }
                } else if (isMathFenceLang(b.codeLangUtf8)) {
                    // Advance fence cursor for explicit ```math / ```katex fenced blocks
                    if (st.scannedFences) {
                        const std::string wantLang = normalizeCodeLang(b.codeLangUtf8);
                        for (size_t fi = st.nextFenceCursor; fi < st.scannedFences->size(); ++fi) {
                            if ((*st.scannedFences)[fi].normLang == wantLang) {
                                st.nextFenceCursor = fi + 1;
                                break;
                            }
                        }
                    }
                    b.kind = BlockKind::MathBlock;
                    b.mathLatex = std::move(b.codeText);
                    b.codeUtf8.clear();
                } else {
                    int bodyStartLine = 0;
                    if (st.scannedFences && !b.codeLangUtf8.empty()) {
                        const std::string wantLang = normalizeCodeLang(b.codeLangUtf8);
                        for (size_t fi = st.nextFenceCursor; fi < st.scannedFences->size(); ++fi) {
                            if ((*st.scannedFences)[fi].normLang == wantLang) {
                                bodyStartLine = (*st.scannedFences)[fi].bodyStartLine;
                                st.nextFenceCursor = fi + 1;
                                break;
                            }
                        }
                    }
                    b.codeBodyStartLine = bodyStartLine;
                    if (isMindmapFenceBlock(b.codeLangUtf8, b.codeUtf8)) {
                        MindmapDoc mm = parseMindmap(b.codeUtf8, b.codeLangUtf8, bodyStartLine);
                        if (mm.valid) {
                            if (mm.syntheticRoot) {
                                mm.root.text = st.englishUi ? L"Mind Map" : L"\u601D\u7EF4\u5BFC\u56FE";
                            }
                            b.kind = BlockKind::MindmapBlock;
                            b.mindmap = std::move(mm);
                        }
                    } else if (isFlowchartFenceBlock(b.codeLangUtf8, b.codeUtf8)) {
                        FlowGraph fg = parseFlowchart(b.codeUtf8, b.codeLangUtf8, bodyStartLine);
                        if (fg.valid) {
                            b.kind = BlockKind::FlowchartBlock;
                            b.flowchart = std::move(fg);
                        }
                    }
                }
            }
            st.inCode = false;
            break;
        case MD_BLOCK_TH:
        case MD_BLOCK_TD:
            st.inCell = false;
            break;
        case MD_BLOCK_THEAD:
            st.inThead = false;
            break;
        case MD_BLOCK_TABLE:
            st.inTable = false;
            break;
        default:
            break;
        }
    });
}

int mdEnterSpan(MD_SPANTYPE type, void* detail, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        switch (type) {
        case MD_SPAN_STRONG: ++st.boldDepth; break;
        case MD_SPAN_EM: ++st.italicDepth; break;
        case MD_SPAN_DEL: ++st.strikeDepth; break;
        case MD_SPAN_CODE: ++st.codeSpanDepth; break;
        case MD_SPAN_A: {
            const auto* d = static_cast<const MD_SPAN_A_DETAIL*>(detail);
            std::wstring href;
            if (d && d->href.text && d->href.size > 0) {
                href = toWide(std::string_view(d->href.text, d->href.size));
            }
            st.linkStack.push_back(std::move(href));
            break;
        }
        case MD_SPAN_IMG:
            ++st.imageDepth;
            st.imageHadAlt = false;
            st.appendInlineRun(st.englishUi ? L"[Image" : L"[\u56FE\u7247", false, false);
            break;
        default:
            break;
        }
    });
}

int mdLeaveSpan(MD_SPANTYPE type, void*, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        switch (type) {
        case MD_SPAN_STRONG: if (st.boldDepth > 0) --st.boldDepth; break;
        case MD_SPAN_EM: if (st.italicDepth > 0) --st.italicDepth; break;
        case MD_SPAN_DEL: if (st.strikeDepth > 0) --st.strikeDepth; break;
        case MD_SPAN_CODE: if (st.codeSpanDepth > 0) --st.codeSpanDepth; break;
        case MD_SPAN_A: if (!st.linkStack.empty()) st.linkStack.pop_back(); break;
        case MD_SPAN_IMG:
            st.appendInlineRun(L"]", false, false);
            if (st.imageDepth > 0) --st.imageDepth;
            break;
        default:
            break;
        }
    });
}

int mdText(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        if (st.inCode) {
            if (type == MD_TEXT_NULLCHAR) {
                st.pushCodeUtf8("\xEF\xBF\xBD");
            } else if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR) {
                st.pushCodeUtf8("\n");
            } else if (text && size > 0) {
                st.pushCodeUtf8(std::string_view(text, size));
            }
            return;
        }
        if (st.imageDepth > 0 && !st.imageHadAlt && text && size > 0) {
            st.appendInlineRun(st.englishUi ? L": " : L"\uFF1A", false, false);
        }
        switch (type) {
        case MD_TEXT_NULLCHAR: {
            std::wstring rep;
            appendCodepointUtf16(rep, 0xfffd);
            st.pushTextWithMathSentinels(rep);
            break;
        }
        case MD_TEXT_BR:
            st.appendInlineRun(L"\n", false, false);
            break;
        case MD_TEXT_SOFTBR:
            st.appendInlineRun(L" ", false, false);
            break;
        case MD_TEXT_ENTITY:
            st.appendInlineRun(decodeEntity(std::string_view(text, size)), false, false);
            break;
        case MD_TEXT_HTML:
            if (text && size > 0) {
                const std::string_view sv(text, size);
                if (isHtmlBreakTag(sv)) {
                    st.appendInlineRun(L"\n", false, false);
                } else {
                    st.pushTextWithMathSentinels(toWide(sv));
                }
            }
            break;
        default:
            if (text && size > 0) {
                st.pushTextWithMathSentinels(toWide(std::string_view(text, size)));
            }
            break;
        }
    });
}

CalloutKind matchCalloutPrefix(std::wstring_view text, size_t& consumedLen) {
    struct Spec { std::wstring_view tag; CalloutKind kind; };
    static constexpr Spec kSpecs[] = {
        {L"[!NOTE]", CalloutKind::Note},
        {L"[!TIP]", CalloutKind::Tip},
        {L"[!IMPORTANT]", CalloutKind::Important},
        {L"[!WARNING]", CalloutKind::Warning},
        {L"[!CAUTION]", CalloutKind::Caution},
    };
    for (const auto& sp : kSpecs) {
        if (text.size() >= sp.tag.size()) {
            bool eq = true;
            for (size_t i = 0; i < sp.tag.size(); ++i) {
                wchar_t c = text[i];
                if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
                if (c != sp.tag[i]) { eq = false; break; }
            }
            if (eq) {
                size_t next = sp.tag.size();
                if (next < text.size() && (text[next] == L'+' || text[next] == L'-')) ++next;
                if (next == text.size() || text[next] == L' ' || text[next] == L'\t' || text[next] == L'\n') {
                    consumedLen = next;
                    while (consumedLen < text.size() &&
                           (text[consumedLen] == L' ' || text[consumedLen] == L'\t' || text[consumedLen] == L'\n')) {
                        ++consumedLen;
                    }
                    return sp.kind;
                }
            }
        }
    }
    return CalloutKind::None;
}

// 后处理扫描各引用容器的首段，识别 GitHub Callout 标记（[!NOTE] 等）并剥离标签前缀
void detectQuoteCallouts(ParsedDocument& doc) {
    std::unordered_map<uint32_t, bool> seenQuote;
    std::vector<size_t> removeIndices;

    for (size_t i = 0; i < doc.blocks.size(); ++i) {
        auto& b = doc.blocks[i];
        if (b.quoteIds.empty()) continue;
        const uint32_t qid = b.quoteIds.back();
        if (seenQuote[qid]) continue;
        seenQuote[qid] = true;

        if (b.kind == BlockKind::Paragraph && b.listDepth == 0 && !b.runs.empty() && !b.runs[0].code && !b.runs[0].math) {
            size_t consumed = 0;
            const CalloutKind ck = matchCalloutPrefix(b.runs[0].text, consumed);
            if (ck != CalloutKind::None) {
                doc.quoteCallouts[qid] = ck;
                b.runs[0].text.erase(0, consumed);
                if (b.runs[0].text.empty()) {
                    b.runs.erase(b.runs.begin());
                }
                if (b.runs.empty()) {
                    // Only remove if another block still belongs to this same quote container
                    if (i + 1 < doc.blocks.size() &&
                        std::find(doc.blocks[i + 1].quoteIds.begin(), doc.blocks[i + 1].quoteIds.end(), qid) !=
                            doc.blocks[i + 1].quoteIds.end()) {
                        removeIndices.push_back(i);
                    }
                }
            }
        }
    }

    for (auto it = removeIndices.rbegin(); it != removeIndices.rend(); ++it) {
        doc.blocks.erase(doc.blocks.begin() + static_cast<ptrdiff_t>(*it));
    }
}

// 规范化空行占位块：合并因不可见节点（如链接定义）而相邻的空行块，并剔除文档或引用容器首尾孤立空行
void normalizeBlankSpacers(ParsedDocument& doc) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i + 1 < doc.blocks.size();) {
            auto& a = doc.blocks[i];
            const auto& b = doc.blocks[i + 1];
            if (a.kind == BlockKind::BlankSpacer && b.kind == BlockKind::BlankSpacer && a.quoteIds == b.quoteIds) {
                a.blankLines = std::min(1000, a.blankLines + b.blankLines);
                doc.blocks.erase(doc.blocks.begin() + static_cast<ptrdiff_t>(i + 1));
                changed = true;
            } else {
                ++i;
            }
        }
        auto hasQuoteId = [](const BlockAst& blk, uint32_t qid) {
            return std::find(blk.quoteIds.begin(), blk.quoteIds.end(), qid) != blk.quoteIds.end();
        };
        for (size_t i = 0; i < doc.blocks.size();) {
            const auto& b = doc.blocks[i];
            if (b.kind != BlockKind::BlankSpacer) {
                ++i;
                continue;
            }
            bool remove = (b.blankLines <= 0);
            if (!remove) {
                if (b.quoteIds.empty()) {
                    const bool hasPrev = (i > 0);
                    const bool hasNext = (i + 1 < doc.blocks.size());
                    if (!hasPrev || !hasNext) remove = true;
                } else {
                    const uint32_t qid = b.quoteIds.back();
                    const bool isCallout = doc.quoteCallouts.find(qid) != doc.quoteCallouts.end();
                    const bool hasPrev = isCallout || (i > 0 && hasQuoteId(doc.blocks[i - 1], qid));
                    const bool hasNext = (i + 1 < doc.blocks.size() && hasQuoteId(doc.blocks[i + 1], qid));
                    if (!hasPrev || !hasNext) remove = true;
                }
            }
            if (remove) {
                doc.blocks.erase(doc.blocks.begin() + static_cast<ptrdiff_t>(i));
                changed = true;
            } else {
                ++i;
            }
        }
    }
}

// 解析完整 Markdown 文本：先抽取公式与代码块围栏行号、保留连续多余空行，再运行 md4c 解析并识别 Callout
ParsedDocument parseMarkdownDoc(std::string_view utf8, bool englishUi = false) {
    const MathPreprocessResult pre = extractMarkdownMath(utf8);
    const std::string withSpacers = preserveExtraBlankLines(pre.markdown);
    const std::vector<ScannedFenceBlock> scannedFences = scanFencedCodeBlocks(utf8);
    ParseState st{};
    st.mathItems = &pre.items;
    st.scannedFences = &scannedFences;
    st.englishUi = englishUi;
    MD_PARSER parser{};
    // Keep MD_FLAG_NOHTMLBLOCKS for safety, allow inline HTML tags so <br>/<br/> works cleanly in tables & paragraphs.
    parser.flags = MD_DIALECT_GITHUB | MD_FLAG_NOHTMLBLOCKS;
    parser.enter_block = mdEnterBlock;
    parser.leave_block = mdLeaveBlock;
    parser.enter_span = mdEnterSpan;
    parser.leave_span = mdLeaveSpan;
    parser.text = mdText;
    if (withSpacers.size() <= std::numeric_limits<MD_SIZE>::max()) {
        md_parse(withSpacers.empty() ? "" : withSpacers.data(), static_cast<MD_SIZE>(withSpacers.size()), &parser, &st);
    }
    detectQuoteCallouts(st.doc);
    normalizeBlankSpacers(st.doc);
    return std::move(st.doc);
}

// 预构建的 DirectWrite 排版块与快速重排图元
// ---------------------------------------------------------------------------
// Prepared DirectWrite Blocks & Fast Reflow Primitives
// ---------------------------------------------------------------------------

struct InlineReplacement {
    uint32_t pos = 0;
    std::wstring text;
    float marginX = 0.0f;
    float radius = 4.0f;
};

struct WrappedCodeSpan {
    uint32_t start = 0;
    uint32_t length = 0;
    float pillHeight = 22.0f;
    float pillRadius = 6.0f;
};

struct LinkHitSpan {
    uint32_t start = 0;
    uint32_t length = 0;
    std::wstring href;
};

uint32_t countExplicitLines(std::wstring_view text) {
    uint32_t lines = 1;
    for (wchar_t ch : text) {
        if (ch == L'\n') ++lines;
    }
    return lines;
}

// 单个可重排、可划选的文本盒子：封装 IDWriteTextLayout、链接命中区间及内联对象原始文本映射；
// reflowWidth() 针对未折行的左对齐文本做快速短路，extractRange() 复制时将占位符还原为代码/LaTeX 源码
struct LaidOutTextBox {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float minLineHeight = 20.0f;
    float firstLineBaseline = 16.0f;
    float lastMaxWidth = -1.0f;
    uint32_t explicitLineCount = 1;
    DWRITE_TEXT_ALIGNMENT textAlign = DWRITE_TEXT_ALIGNMENT_LEADING;
    bool hasTallInlineMath = false;
    bool hasMeasuredOnce = false;
    bool didSoftWrap = true;
    float unwrappedWidth = 0.0f;
    D2D1_COLOR_F defaultColor{};
    ComPtr<IDWriteTextLayout> layout;
    std::wstring displayText;
    std::vector<InlineReplacement> inlineReplacements;
    std::vector<WrappedCodeSpan> wrappedCodeSpans;
    std::vector<LinkHitSpan> links;
    bool sameRowNext = false;
    bool isTableCell = false;
    bool isTableRowEnd = false;
    bool isMathBlock = false;
    bool hasClipRect = false;
    D2D1_RECT_F clipRect{};
    bool hasHitRect = false;
    D2D1_RECT_F hitRect{};

    void reflowWidth(float newWidth) {
        width = std::max(20.0f, newWidth);
        if (!layout) {
            height = minLineHeight;
            return;
        }
        // 左对齐且未发生自动折行的文本块（如标题、短表格单元格、未超宽代码块），
        // 只要新旧宽度均大于内容自然宽度，排版结果完全一致，可直接跳过 DirectWrite 重排。
        if (hasMeasuredOnce && !didSoftWrap && textAlign == DWRITE_TEXT_ALIGNMENT_LEADING &&
            width >= unwrappedWidth + 1.0f && lastMaxWidth >= unwrappedWidth + 1.0f) {
            return;
        }
        if (std::abs(lastMaxWidth - width) > 0.5f) {
            layout->SetMaxWidth(width);
            lastMaxWidth = width;
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                height = std::max(minLineHeight, tm.height);
                didSoftWrap = (tm.lineCount > explicitLineCount);
                if (!didSoftWrap) {
                    unwrappedWidth = tm.widthIncludingTrailingWhitespace;
                }
            } else {
                height = minLineHeight;
                didSoftWrap = true;
            }
            if (!hasMeasuredOnce || hasTallInlineMath) {
                DWRITE_LINE_METRICS lm{};
                UINT32 lc = 0;
                if (SUCCEEDED(layout->GetLineMetrics(&lm, 1, &lc)) && lc > 0 && lm.baseline > 0.0f) {
                    firstLineBaseline = lm.baseline;
                }
            }
            hasMeasuredOnce = true;
        }
    }

    std::wstring extractRange(uint32_t from, uint32_t to) const {
        from = std::min(from, static_cast<uint32_t>(displayText.size()));
        to = std::min(to, static_cast<uint32_t>(displayText.size()));
        if (to <= from) return {};

        std::wstring out;
        out.reserve(to - from + 16);
        size_t repIdx = 0;
        while (repIdx < inlineReplacements.size() && inlineReplacements[repIdx].pos < from) {
            ++repIdx;
        }
        for (uint32_t i = from; i < to; ++i) {
            if (repIdx < inlineReplacements.size() && inlineReplacements[repIdx].pos == i) {
                out += inlineReplacements[repIdx].text;
                ++repIdx;
            } else {
                out.push_back(displayText[i]);
            }
        }
        return out;
    }
};

struct PreparedTableRow {
    bool isHeader = false;
    std::vector<size_t> cellBoxIndices;
};

// 与容器宽度无关的预构建块级对象（承载 DirectWrite 文本索引、公式盒、表格列宽指标及图表节点排版）
struct PreparedBlock {
    BlockKind kind = BlockKind::Paragraph;
    int headingLevel = 1;
    int blankLines = 0;
    int quoteDepth = 0;
    std::vector<uint32_t> quoteIds;
    int listDepth = 0;
    bool isListItemStart = false;
    bool listOrdered = false;
    unsigned listIndex = 1;
    bool isTask = false;
    bool taskChecked = false;
    size_t textBoxIndex = 0;
    std::wstring codeLangDisplay;
    std::wstring rawCodeCopyText;
    std::shared_ptr<MathBox> mathBox;
    std::wstring mathLatex;
    size_t mindmapIndex = 0;
    MindmapDoc mindmap;
    std::unordered_map<uint32_t, ComPtr<IDWriteTextLayout>> mindmapNodeLayouts;
    std::unordered_map<uint32_t, MindmapSizeF> mindmapNodeSizes;
    std::unordered_map<uint32_t, MindmapSizeF> mindmapNodeTextSizes;
    std::unordered_map<uint32_t, float> mindmapNodePadX;
    std::unordered_map<uint32_t, float> mindmapNodePadY;
    size_t flowchartIndex = 0;
    FlowGraph flowchart;
    std::vector<ComPtr<IDWriteTextLayout>> flowNodeLayouts;
    std::vector<FlowSizeF> flowNodeSizes;
    std::vector<FlowSizeF> flowNodeTextSizes;
    std::vector<ComPtr<IDWriteTextLayout>> flowEdgeLabelLayouts;
    std::vector<FlowSizeF> flowEdgeLabelSizes;
    std::vector<FlowSizeF> flowEdgeLabelTextSizes;
    int tableCols = 0;
    std::vector<float> tableColIdeal;
    std::vector<float> tableColMin;
    std::vector<PreparedTableRow> tableRows;
};

// 重排阶段产出的扁平化视觉绘制项，按绘制顺序排列（引用卡片、表格框架、代码/公式/图表卡片、文本盒等）
struct VisualItem {
    enum class Kind {
        HeadingRule,
        HrLine,
        ListBullet,
        ListNumber,
        TaskBox,
        QuoteCard,
        CalloutHeader,
        CodeBlockCard,
        MathBlockCard,
        MindmapCard,
        FlowchartCard,
        TableFrame,
        TextBoxRef,
    };

    Kind kind = Kind::TextBoxRef;
    D2D1_RECT_F rect{};
    float radius = 0.0f;
    size_t textBoxIndex = 0;
    size_t blockIndex = 0;
    size_t mindmapIndex = 0;
    size_t flowchartIndex = 0;
    int listDepth = 0;
    int quoteDepth = 0;
    CalloutKind callout = CalloutKind::None;
    bool checked = false;
    bool isHeading = false;
    std::wstring label;
    float headerBottomY = 0.0f;
    D2D1_RECT_F copyBtnRect{};
    float copyBtnRadius = 0.0f;
    std::shared_ptr<MathBox> mathBox;
    float mathScale = 1.0f;
    float mathOriginX = 0.0f;
    float mathBaselineY = 0.0f;
    std::vector<float> colXs;
    std::vector<float> rowYs;

    static VisualItem make(Kind k, D2D1_RECT_F r, float rad = 0.0f, size_t tbIdx = 0) {
        VisualItem v{};
        v.kind = k;
        v.rect = r;
        v.radius = rad;
        v.textBoxIndex = tbIdx;
        return v;
    }
};

struct CopyButtonHit {
    D2D1_RECT_F rect{};
    size_t blockIndex = 0;
    std::wstring text;
};

struct TextPos {
    int box = -1;
    uint32_t pos = 0;
};

bool posLess(const TextPos& a, const TextPos& b) {
    return a.box != b.box ? a.box < b.box : a.pos < b.pos;
}

bool posEqual(const TextPos& a, const TextPos& b) {
    return a.box == b.box && a.pos == b.pos;
}

struct CalloutStyleInfo {
    const wchar_t* title;
    COLORREF accent;
};

CalloutStyleInfo calloutStyle(CalloutKind kind, bool dark, COLORREF fallbackPrimary) {
    switch (kind) {
    case CalloutKind::Note:
        return {L"NOTE", dark ? RGB(0x58, 0xA6, 0xFF) : RGB(0x09, 0x69, 0xDA)};
    case CalloutKind::Tip:
        return {L"TIP", dark ? RGB(0x3F, 0xB9, 0x50) : RGB(0x1A, 0x7F, 0x37)};
    case CalloutKind::Important:
        return {L"IMPORTANT", dark ? RGB(0xA3, 0x71, 0xF7) : RGB(0x82, 0x50, 0xDF)};
    case CalloutKind::Warning:
        return {L"WARNING", dark ? RGB(0xD2, 0x99, 0x22) : RGB(0x9A, 0x67, 0x00)};
    case CalloutKind::Caution:
        return {L"CAUTION", dark ? RGB(0xF8, 0x51, 0x49) : RGB(0xCF, 0x22, 0x2E)};
    default:
        return {L"", fallbackPrimary};
    }
}

COLORREF mindmapBranchColor(int branchIndex, bool dark, COLORREF fallbackPrimary) {
    static constexpr COLORREF kDarkBranches[] = {
        RGB(0x6C, 0xB4, 0xFF), // Sky Blue
        RGB(0x56, 0xD3, 0x99), // Mint Emerald
        RGB(0xF5, 0xB8, 0x56), // Warm Amber
        RGB(0xF6, 0x7D, 0x92), // Coral Rose
        RGB(0xB5, 0x92, 0xFF), // Lavender Violet
        RGB(0x4E, 0xCF, 0xD6), // Cyan Teal
        RGB(0xF5, 0x98, 0x67), // Peach Orange
        RGB(0x98, 0xD4, 0x64), // Lime Sage
    };
    static constexpr COLORREF kLightBranches[] = {
        RGB(0x1D, 0x6F, 0xD8), // Cobalt Blue
        RGB(0x14, 0x82, 0x55), // Forest Emerald
        RGB(0xC0, 0x76, 0x04), // Ochre Amber
        RGB(0xC9, 0x3A, 0x56), // Crimson Rose
        RGB(0x76, 0x4B, 0xE8), // Royal Violet
        RGB(0x0D, 0x7E, 0x88), // Ocean Teal
        RGB(0xC6, 0x58, 0x18), // Terracotta
        RGB(0x4C, 0x7D, 0x10), // Olive Green
    };
    if (branchIndex < 0) return fallbackPrimary;
    const size_t idx = static_cast<size_t>(branchIndex) % 8u;
    return dark ? kDarkBranches[idx] : kLightBranches[idx];
}

ComPtr<ID2D1PathGeometry> buildHexagonGeometry(
    ID2D1Factory* factory, float l, float t, float r, float b, float chamfer) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    const float w = r - l;
    const float h = b - t;
    const float c = std::clamp(chamfer, 4.0f, std::min(w * 0.28f, h * 0.5f));
    const float cy = (t + b) * 0.5f;
    sink->BeginFigure(makePointF(l + c, t), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(makePointF(r - c, t));
    sink->AddLine(makePointF(r, cy));
    sink->AddLine(makePointF(r - c, b));
    sink->AddLine(makePointF(l + c, b));
    sink->AddLine(makePointF(l, cy));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

ComPtr<ID2D1PathGeometry> buildCloudGeometry(ID2D1Factory* factory, float l, float t, float r, float b) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    const float w = r - l;
    const float h = b - t;
    const float bulgeY = std::min(h * 0.22f, 8.0f);
    const float bulgeX = std::min(w * 0.10f, 8.0f);
    const float mx = (l + r) * 0.5f;
    const float cy = (t + b) * 0.5f;
    const float qx1 = l + w * 0.25f;
    const float qx3 = l + w * 0.75f;
    sink->BeginFigure(makePointF(l + bulgeX, t + bulgeY * 0.5f), D2D1_FIGURE_BEGIN_FILLED);
    // Top double lobe
    sink->AddBezier({makePointF(qx1 - w * 0.08f, t - bulgeY * 0.55f),
                     makePointF(mx - w * 0.04f, t - bulgeY * 0.55f),
                     makePointF(mx, t + bulgeY * 0.15f)});
    sink->AddBezier({makePointF(mx + w * 0.04f, t - bulgeY * 0.55f),
                     makePointF(qx3 + w * 0.08f, t - bulgeY * 0.55f),
                     makePointF(r - bulgeX, t + bulgeY * 0.5f)});
    // Right cap
    sink->AddBezier({makePointF(r + bulgeX * 0.65f, t + h * 0.22f),
                     makePointF(r + bulgeX * 0.65f, b - h * 0.22f),
                     makePointF(r - bulgeX, b - bulgeY * 0.5f)});
    // Bottom double lobe
    sink->AddBezier({makePointF(qx3 + w * 0.08f, b + bulgeY * 0.55f),
                     makePointF(mx + w * 0.04f, b + bulgeY * 0.55f),
                     makePointF(mx, b - bulgeY * 0.15f)});
    sink->AddBezier({makePointF(mx - w * 0.04f, b + bulgeY * 0.55f),
                     makePointF(qx1 - w * 0.08f, b + bulgeY * 0.55f),
                     makePointF(l + bulgeX, b - bulgeY * 0.5f)});
    // Left cap
    sink->AddBezier({makePointF(l - bulgeX * 0.65f, b - h * 0.22f),
                     makePointF(l - bulgeX * 0.65f, t + h * 0.22f),
                     makePointF(l + bulgeX, t + bulgeY * 0.5f)});
    (void)cy;
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

struct MindmapToolbarHit {
    D2D1_RECT_F layoutBtnRect{};
    D2D1_RECT_F zoomOutBtnRect{};
    D2D1_RECT_F zoomPctRect{};
    D2D1_RECT_F zoomInBtnRect{};
    D2D1_RECT_F fitBtnRect{};
};

// 思维导图交互运行时状态：持久化布局模式、节点折叠集合、画布平移/缩放相机、工具栏热区与几何缓存
struct MindmapRuntimeState {
    MindmapLayoutMode layoutMode = MindmapLayoutMode::RightTree;
    std::unordered_set<uint32_t> collapsedIds;
    std::wstring lastRootText;
    MindmapLayout layout;
    bool layoutDirty = true;
    // 缓存世界坐标系下的连线与节点路径几何体，拖拽/缩放画布时直接复用
    std::vector<ComPtr<ID2D1PathGeometry>> edgeGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> nodeGeoms;
    float geomScale = 0.0f;
    bool geomsDirty = true;

    // Camera transform: docX = canvasRect.left + panX + worldX * zoom
    //                   docY = canvasRect.top  + panY + worldY * zoom
    float panX = 0.0f;
    float panY = 0.0f;
    float zoom = 1.0f;
    bool userModifiedView = false;

    size_t blockIndex = 0;
    D2D1_RECT_F cardRect{};
    D2D1_RECT_F headerRect{};
    D2D1_RECT_F canvasRect{};
    float cardRadius = 12.0f;
    float btnRadius = 6.0f;
    MindmapToolbarHit toolbar{};

    uint32_t hoveredNodeId = 0;
    uint32_t hoveredToggleNodeId = 0;
    uint32_t activeNodeId = 0;
    int hoveredBtn = -1; // 0=layout, 1=zoomOut, 2=zoomIn, 3=fit
};

ComPtr<ID2D1PathGeometry> buildDiamondGeometry(
    ID2D1Factory* factory, float l, float t, float r, float b) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    const float mx = (l + r) * 0.5f;
    const float my = (t + b) * 0.5f;
    sink->BeginFigure(makePointF(mx, t), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(makePointF(r, my));
    sink->AddLine(makePointF(mx, b));
    sink->AddLine(makePointF(l, my));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

ComPtr<ID2D1PathGeometry> buildSlantedQuadGeometry(
    ID2D1Factory* factory, float l, float t, float r, float b,
    float tlDx, float trDx, float brDx, float blDx) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    sink->BeginFigure(makePointF(l + tlDx, t), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(makePointF(r + trDx, t));
    sink->AddLine(makePointF(r + brDx, b));
    sink->AddLine(makePointF(l + blDx, b));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

ComPtr<ID2D1PathGeometry> buildArrowheadGeometry(
    ID2D1Factory* factory, FlowPointF tip, FlowPointF dir, float len, float halfW) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    const float bx = tip.x - dir.x * len;
    const float by = tip.y - dir.y * len;
    const float px = -dir.y * halfW;
    const float py = dir.x * halfW;
    sink->BeginFigure(makePointF(tip.x, tip.y), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(makePointF(bx + px, by + py));
    sink->AddLine(makePointF(bx + dir.x * (len * 0.22f), by + dir.y * (len * 0.22f)));
    sink->AddLine(makePointF(bx - px, by - py));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

// 流程图交互运行时状态：持久化布局结果、画布平移/缩放相机、工具栏热区、悬停/激活节点及几何缓存
struct FlowchartRuntimeState {
    FlowLayout layout;
    bool layoutDirty = true;
    std::string lastSignature;
    // 缓存世界坐标系下的子图、连线、箭头、标签胶囊与节点路径几何体
    std::vector<ComPtr<ID2D1PathGeometry>> subgraphGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> edgeGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> arrowEndGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> arrowStartGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> edgeLabelGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> nodeGeoms;
    float geomScale = 0.0f;
    bool geomsDirty = true;

    float panX = 0.0f;
    float panY = 0.0f;
    float zoom = 1.0f;
    bool userModifiedView = false;

    size_t blockIndex = 0;
    D2D1_RECT_F cardRect{};
    D2D1_RECT_F headerRect{};
    D2D1_RECT_F canvasRect{};
    float cardRadius = 12.0f;
    float btnRadius = 6.0f;
    MindmapToolbarHit toolbar{};

    int hoveredNodeIdx = -1;
    int activeNodeIdx = -1;
    int hoveredBtn = -1; // 1=zoomOut, 2=zoomIn, 3=fit
};

} // namespace

// ---------------------------------------------------------------------------
// MarkdownPreview::Impl —— 预览控件核心实现（渲染资源、布局重排、交互与消息循环）
// ---------------------------------------------------------------------------

// 封装预览视图的全部状态与管线：
// - Direct2D / DirectWrite 工厂与设备相关渲染目标、画刷、DibBackbuffer；
// - 解析 AST（parsed）、预构建块（preparedBlocks / textBoxes）与重排图元（visuals）；
// - 垂直平滑滚动、划词选择、链接/复制按钮反馈以及思维导图/流程图画布交互状态。
struct MarkdownPreview::Impl {
    HWND hwnd = nullptr;
    HINSTANCE instance = nullptr;
    MaterialPalette palette{};
    int baseFontPt = 12;
    ResolvedFonts fonts{};
    bool englishUi = false;
    bool limitLineWidth = true;
    std::string sourceUtf8;
    bool hasParsedSource = false;
    bool astBlocksLoaded = false;
    bool loadingPlaceholder = false;
    ParsedDocument parsed;
    std::function<void()> scrollCallback;
    std::function<void(bool)> scrollMetricsCallback;
    std::function<void(int)> sourceLineCallback;

    ComPtr<ID2D1Factory> d2dFactory;
    ComPtr<IDWriteFactory> dwriteFactory;
    ComPtr<ID2D1DCRenderTarget> dcTarget;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1BitmapBrush> dotGridBrush;
    int cachedDotStepPx = 0;
    float cachedDotRadius = 0.0f;
    COLORREF cachedDotColor = 0;
    BYTE cachedDotAlpha = 0;
    ComPtr<ID2D1StrokeStyle> dashedStrokeStyle;
    ComPtr<D2DTextRenderer> textRenderer;
    DibBackbuffer backbuffer;
    bool backbufferValid = false;
    bool backbufferOpaque = false;
    bool requireOpaqueAlpha = false;
    int backbufferW = 0;
    int backbufferH = 0;
    float backbufferScrollY = -1.0f;

    // Cached formats rebuilt only when font size or DPI changes
    ComPtr<IDWriteTextFormat> listNumFmt;
    ComPtr<IDWriteTextFormat> codeLangFmt;
    ComPtr<IDWriteTextFormat> copyBtnFmt;
    ComPtr<IDWriteTextFormat> calloutTitleFmt;
    ComPtr<IDWriteTextFormat> mindmapBadgeFmt;
    ComPtr<IDWriteTextFormat> mindmapHintFmt;

    std::vector<LaidOutTextBox> textBoxes;
    std::vector<PreparedBlock> preparedBlocks;
    std::vector<VisualItem> visuals;
    std::vector<CopyButtonHit> copyButtons;
    std::vector<MindmapRuntimeState> mindmapStates;
    std::vector<FlowchartRuntimeState> flowchartStates;

    int builtDpi = 0;
    int dpiOverride = 0;
    bool printMode = false;
    int layoutWidthPx = 0;
    int viewHeightPx = 1;
    float contentHeightPx = 0.0f;
    float scrollYPx = 0.0f;
    bool suppressScrollCb = false;
    bool blocksDirty = true;
    bool reflowDirty = true;
    bool inLayoutSync = false;
    bool deferLayoutSync = false;
    int lastSbMax = -1;
    int lastSbPage = -1;
    int lastSbPos = -1;

    // Smooth vertical scrolling + Copy feedback timer + Bounded paint recovery retry timer
    static constexpr UINT_PTR kSmoothTimerId = 1;
    static constexpr UINT_PTR kCopyFeedbackTimerId = 2;
    static constexpr UINT_PTR kPaintRetryTimerId = 3;
    static constexpr int kMaxPaintRetries = 3;
    int paintRetryCount = 0;
    uint64_t committedPaintSeq = 0;
    int lastPaintedW = 0;
    int lastPaintedH = 0;
    bool lastPaintCommitted = false;
    bool lastPaintFallback = false;
    bool smoothActive = false;
    bool smoothFast = false;
    bool smoothNotify = true;
    double smoothCurrentY = 0.0;
    double smoothTargetY = 0.0;
    LARGE_INTEGER smoothLastTick{};
    LARGE_INTEGER qpcFreq{};
    LONGLONG lastWheelQpc = 0;
    UINT cachedFrameIntervalMs = 0;

    // Selection, link, and copy-button interaction
    bool selecting = false;
    bool movedDuringPress = false;
    POINT pressClientPt{};
    TextPos selAnchor{};
    TextPos selFocus{};
    std::wstring hoveredHref;
    int hoveredCopyBlock = -1;
    int copiedBlock = -1;

    // Interactive Mind Map & Flowchart canvas state
    int activeMindmapBlock = -1;
    int hoveredMindmapIdx = -1;
    int hoveredFlowchartIdx = -1;
    bool trackingMouseLeave = false;
    bool panningMindmap = false;
    bool panningIsFlowchart = false;
    bool movedDuringPan = false;
    size_t panMindmapIdx = 0;
    POINT panStartClientPt{};
    float panStartX = 0.0f;
    float panStartY = 0.0f;
    uint32_t pressedMindmapNodeId = 0;
    int pressedFlowNodeIdx = -1;
    int pressedMindmapSourceLine = -1;

    Impl() {
        QueryPerformanceFrequency(&qpcFreq);
    }

    int currentDpi() const {
        if (dpiOverride > 0) return dpiOverride;
        return std::max(96, px::windowDpi(hwnd));
    }

    UINT frameIntervalMs() {
        if (cachedFrameIntervalMs != 0) return cachedFrameIntervalMs;
        double hz = 60.0;
        if (hwnd) {
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (mon && GetMonitorInfoW(mon, &mi) &&
                EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 360) {
                hz = static_cast<double>(dm.dmDisplayFrequency);
            }
        }
        hz = std::clamp(hz, 60.0, 144.0);
        cachedFrameIntervalMs = std::clamp(static_cast<UINT>(std::lround(1000.0 / hz)), 7u, 16u);
        return cachedFrameIntervalMs;
    }

    float maxScrollPx() const {
        return std::max(0.0f, contentHeightPx - static_cast<float>(viewHeightPx));
    }

    // 初始化设备无关工厂（ID2D1Factory、虚线描边样式、IDWriteFactory 与自定义文本渲染器）
    bool initFactories() {
        if (!d2dFactory) {
            const HRESULT hr = createD2D1FactoryDynamic(
                D2D1_FACTORY_TYPE_SINGLE_THREADED,
                __uuidof(ID2D1Factory),
                nullptr,
                reinterpret_cast<void**>(d2dFactory.put()));
            if (FAILED(hr)) return false;
        }
        if (!dashedStrokeStyle && d2dFactory) {
            D2D1_STROKE_STYLE_PROPERTIES props{};
            props.startCap = D2D1_CAP_STYLE_ROUND;
            props.endCap = D2D1_CAP_STYLE_ROUND;
            props.dashCap = D2D1_CAP_STYLE_ROUND;
            props.lineJoin = D2D1_LINE_JOIN_ROUND;
            props.miterLimit = 10.0f;
            props.dashStyle = D2D1_DASH_STYLE_CUSTOM;
            props.dashOffset = 0.0f;
            static constexpr FLOAT kDashes[] = {4.5f, 3.5f};
            d2dFactory->CreateStrokeStyle(&props, kDashes, 2, dashedStrokeStyle.put());
        }
        if (!dwriteFactory) {
            const HRESULT hr = createDWriteFactoryDynamic(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwriteFactory.put()));
            if (FAILED(hr)) return false;
        }
        if (!textRenderer) {
            textRenderer.reset(new D2DTextRenderer());
        }
        return true;
    }

    void discardDeviceResources() {
        dotGridBrush.reset();
        cachedDotStepPx = 0;
        brush.reset();
        dcTarget.reset();
    }

    // 按需创建设备相关 DC 渲染目标与主画刷（在设备丢失或窗口重建后自动恢复）
    bool ensureDeviceResources() {
        if (!initFactories()) return false;
        if (dcTarget && brush) return true;

        D2D1_RENDER_TARGET_PROPERTIES props{};
        props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
        props.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
        props.dpiX = 96.0f;
        props.dpiY = 96.0f;
        props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
        props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;

        HRESULT hr = d2dFactory->CreateDCRenderTarget(&props, dcTarget.put());
        if (FAILED(hr) || !dcTarget) return false;

        dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);

        hr = dcTarget->CreateSolidColorBrush(toD2dColor(palette.onSurface), brush.put());
        if (FAILED(hr)) {
            discardDeviceResources();
            return false;
        }
        return true;
    }

    const wchar_t* bodyEnFont() const {
        return fonts.en.empty() ? px::systemDefaultFontFamily() : fonts.en.c_str();
    }
    const wchar_t* bodyZhFont() const {
        return fonts.zh.empty() ? px::systemDefaultFontFamily() : fonts.zh.c_str();
    }
    const wchar_t* monoCodeFont() const {
        return fonts.code.empty() ? defaultCodeFontFamily() : fonts.code.c_str();
    }

    ComPtr<IDWriteTextFormat> createTextFormat(
        const wchar_t* family,
        float fontPx,
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
        bool attachCjkFallback = false) {
        ComPtr<IDWriteTextFormat> fmt;
        if (!dwriteFactory) return fmt;
        HRESULT hr = dwriteFactory->CreateTextFormat(
            family,
            nullptr,
            weight,
            style,
            DWRITE_FONT_STRETCH_NORMAL,
            fontPx,
            px::systemDefaultLocaleName(),
            fmt.put());
        if (FAILED(hr) || !fmt) return fmt;
        // EMERGENCY_BREAK wraps cleanly on words and breaks super-long unbroken tokens before they overflow containers!
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        fmt->SetTextAlignment(align);
        if (attachCjkFallback) {
            applyFontFallback(dwriteFactory.get(), fmt.get(), bodyZhFont());
        }
        return fmt;
    }

    // 一次性构造与宽度无关的富文本盒子：处理行内公式（MathInlineObject）、短代码原子胶囊
    // （CodePillInlineObject）、超长可折行代码段、中英混排字体回退以及链接/斜体/删除线样式
    // Build a DirectWrite rich-text box ONCE (independent of container width).
    size_t buildRichTextBox(
        const std::vector<InlineRun>& runs,
        float fontPx,
        float lineSpacingPx,
        float lineBaselinePx,
        float pillHeightPx,
        float pillRadiusPx,
        float codeFontPx,
        float scale,
        D2D1_COLOR_F defaultColor,
        bool defaultBold,
        bool defaultItalic,
        DWRITE_TEXT_ALIGNMENT align,
        bool isTableCell,
        bool sameRowNext,
        bool isTableRowEnd) {

        LaidOutTextBox box{};
        box.minLineHeight = lineSpacingPx;
        box.firstLineBaseline = lineBaselinePx;
        box.textAlign = align;
        box.defaultColor = defaultColor;
        box.isTableCell = isTableCell;
        box.sameRowNext = sameRowNext;
        box.isTableRowEnd = isTableRowEnd;

        const wchar_t* bodyFont = bodyEnFont();
        const wchar_t* zhFont = bodyZhFont();
        const wchar_t* monoFont = monoCodeFont();

        const float padX = std::round(fontPx * 0.42f);
        const float marginX = std::round(fontPx * 0.15f);
        const float borderW = std::max(1.0f, std::round(0.85f * scale));
        const float innerBaseline = pillHeightPx * 0.5f + 0.355f * codeFontPx;
        const float pillBaseline = pillHeightPx * 0.5f + 0.355f * fontPx;
        const float maxAtomicPillW = isTableCell ? (135.0f * scale) : (320.0f * scale);
        const size_t maxAtomicChars = isTableCell ? 18u : 42u;

        const D2D1_COLOR_F pillBg = toD2dColor(palette.codeSurface);
        const D2D1_COLOR_F pillBorder = toD2dColor(palette.outlineVariant, palette.dark ? 0.45f : 0.58f);
        const D2D1_COLOR_F pillFg = toD2dColor(palette.syntaxCode);
        const D2D1_COLOR_F linkColor = toD2dColor(palette.primary);
        const D2D1_COLOR_F mutedColor = toD2dColor(palette.onSurfaceVariant);

        // 仅当本块含行内代码时才创建等宽字体格式，避免无代码的段落/标题白白构建字体回退链
        bool blockHasInlineCode = false;
        for (const auto& cr : runs) {
            if (cr.code && !cr.text.empty()) {
                blockHasInlineCode = true;
                break;
            }
        }
        ComPtr<IDWriteTextFormat> codeFmt;
        if (blockHasInlineCode) {
            codeFmt = createTextFormat(monoFont, codeFontPx, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING, true);
            if (codeFmt) codeFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        struct SpanStyle {
            uint32_t start = 0;
            uint32_t len = 0;
            bool bold = false;
            bool italic = false;
            bool strike = false;
            bool link = false;
            bool muted = false;
            bool wrappedCode = false;
        };
        struct InlineAttachment {
            uint32_t pos = 0;
            ComPtr<IDWriteInlineObject> obj;
        };

        std::vector<SpanStyle> spanStyles;
        std::vector<InlineAttachment> inlineObjects;
        bool hasTallInlineMath = false;

        for (const auto& r : runs) {
            if (r.text.empty()) continue;

            // Inline LaTeX Math ($...$ or inline $$...$$)
            if (r.math && dwriteFactory) {
                auto mbox = layoutLatexMath(r.text, dwriteFactory.get(), fontPx * 1.04f, r.mathDisplay, scale, &fonts);
                if (mbox) {
                    if (mbox->height() > lineSpacingPx * 0.94f || mbox->ascent > lineBaselinePx * 0.94f) {
                        hasTallInlineMath = true;
                    }
                    const float mathPadX = std::max(1.5f * scale, fontPx * 0.12f);
                    const uint32_t pos = static_cast<uint32_t>(box.displayText.size());
                    box.displayText.push_back(kInlineObjectChar);
                    const std::wstring copyTex = (r.mathDisplay ? L"$$" : L"$") + r.text + (r.mathDisplay ? L"$$" : L"$");
                    box.inlineReplacements.push_back({pos, copyTex, 0.0f, 4.0f * scale});
                    if (r.link && !r.href.empty()) {
                        box.links.push_back({pos, 1, r.href});
                    }
                    ComPtr<IDWriteInlineObject> mobj;
                    mobj.reset(new MathInlineObject(std::move(mbox), mathPadX, r.link ? linkColor : defaultColor));
                    inlineObjects.push_back({pos, std::move(mobj)});
                    continue;
                }
            }

            // Inline Code Pill (atomic only if short and safely narrower than container/table cell)
            const bool canTryAtomicPill = r.code && codeFmt && dwriteFactory &&
                r.text.size() <= maxAtomicChars && r.text.find(L'\n') == std::wstring::npos;

            if (canTryAtomicPill) {
                ComPtr<IDWriteTextLayout> innerLayout;
                const HRESULT hr = dwriteFactory->CreateTextLayout(
                    r.text.c_str(),
                    static_cast<UINT32>(r.text.size()),
                    codeFmt.get(),
                    20000.0f,
                    pillHeightPx,
                    innerLayout.put());
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(hr) && innerLayout) {
                    applyMixedScriptFonts(innerLayout.get(), r.text, 0, monoFont, zhFont);
                }
                if (SUCCEEDED(hr) && innerLayout && SUCCEEDED(innerLayout->GetMetrics(&tm)) &&
                    (tm.widthIncludingTrailingWhitespace + (padX + marginX) * 2.0f) <= maxAtomicPillW) {
                    innerLayout->SetMaxWidth(tm.widthIncludingTrailingWhitespace + 2.0f);
                    innerLayout->SetMaxHeight(pillHeightPx);
                    innerLayout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, pillHeightPx, innerBaseline);
                    const DWRITE_TEXT_RANGE fullRange{0, static_cast<UINT32>(r.text.size())};
                    if (r.bold || defaultBold) innerLayout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, fullRange);
                    if (r.strike) innerLayout->SetStrikethrough(TRUE, fullRange);
                    if (r.link) innerLayout->SetUnderline(TRUE, fullRange);

                    const uint32_t pos = static_cast<uint32_t>(box.displayText.size());
                    box.displayText.push_back(kInlineObjectChar);
                    box.inlineReplacements.push_back({pos, r.text, marginX, pillRadiusPx});
                    if (r.link && !r.href.empty()) {
                        box.links.push_back({pos, 1, r.href});
                    }

                    ComPtr<IDWriteInlineObject> pill;
                    pill.reset(new CodePillInlineObject(
                        std::move(innerLayout),
                        tm.widthIncludingTrailingWhitespace,
                        pillHeightPx,
                        pillBaseline,
                        pillRadiusPx,
                        padX,
                        marginX,
                        borderW,
                        pillBg,
                        pillBorder,
                        r.link ? linkColor : pillFg));
                    inlineObjects.push_back({pos, std::move(pill)});
                    continue;
                }
            }

            if (r.code) {
                const uint32_t start = static_cast<uint32_t>(box.displayText.size());
                box.displayText += r.text;
                const uint32_t len = static_cast<uint32_t>(r.text.size());
                spanStyles.push_back({start, len, r.bold || defaultBold, false, r.strike, r.link, false, true});
                box.wrappedCodeSpans.push_back({start, len, pillHeightPx, pillRadiusPx});
                if (r.link && !r.href.empty()) {
                    box.links.push_back({start, len, r.href});
                }
                continue;
            }

            const uint32_t start = static_cast<uint32_t>(box.displayText.size());
            box.displayText += r.text;
            const uint32_t len = static_cast<uint32_t>(r.text.size());
            spanStyles.push_back({start, len, r.bold || defaultBold, r.italic || defaultItalic, r.strike, r.link, r.muted, false});
            if (r.link && !r.href.empty()) {
                box.links.push_back({start, len, r.href});
            }
        }

        if (dwriteFactory) {
            auto fmt = createTextFormat(
                bodyFont,
                fontPx,
                defaultBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                defaultItalic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                align,
                true);
            if (fmt) {
                // Allow DirectWrite to auto-expand lines containing tall inline fractions/sums without overlap
                if (!hasTallInlineMath) {
                    fmt->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineSpacingPx, lineBaselinePx);
                }
                const HRESULT hr = dwriteFactory->CreateTextLayout(
                    box.displayText.c_str(),
                    static_cast<UINT32>(box.displayText.size()),
                    fmt.get(),
                    1000.0f,
                    200000.0f,
                    box.layout.put());
                if (SUCCEEDED(hr) && box.layout) {
                    applyMixedScriptFonts(box.layout.get(), box.displayText, 0, bodyFont, zhFont);

                    ComPtr<ColorDrawingEffect> linkEffect;
                    linkEffect.reset(new ColorDrawingEffect(linkColor));
                    ComPtr<ColorDrawingEffect> mutedEffect;
                    mutedEffect.reset(new ColorDrawingEffect(mutedColor));
                    ComPtr<ColorDrawingEffect> codeEffect;
                    codeEffect.reset(new ColorDrawingEffect(pillFg));

                    for (const auto& sp : spanStyles) {
                        const DWRITE_TEXT_RANGE range{sp.start, sp.len};
                        if (sp.wrappedCode) {
                            box.layout->SetFontFamilyName(monoFont, range);
                            applyMixedScriptFonts(box.layout.get(),
                                std::wstring_view(box.displayText).substr(sp.start, sp.len),
                                sp.start, monoFont, zhFont);
                            box.layout->SetFontSize(codeFontPx, range);
                            box.layout->SetDrawingEffect(sp.link ? linkEffect.get() : codeEffect.get(), range);
                        }
                        if (sp.bold) box.layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, range);
                        if (sp.italic) box.layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
                        if (sp.strike) box.layout->SetStrikethrough(TRUE, range);
                        if (sp.link) {
                            box.layout->SetUnderline(TRUE, range);
                            box.layout->SetDrawingEffect(linkEffect.get(), range);
                        } else if (sp.muted) {
                            box.layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
                            box.layout->SetDrawingEffect(mutedEffect.get(), range);
                        }
                    }

                    for (const auto& ia : inlineObjects) {
                        box.layout->SetInlineObject(ia.obj.get(), DWRITE_TEXT_RANGE{ia.pos, 1});
                    }
                }
            }
        }

        box.hasTallInlineMath = hasTallInlineMath;
        box.explicitLineCount = countExplicitLines(box.displayText);
        const size_t idx = textBoxes.size();
        textBoxes.push_back(std::move(box));
        return idx;
    }

    struct CellWidthMetrics {
        float minW = 48.0f;
        float idealW = 64.0f;
    };

    // 逐行测量表格单元格的自然理想宽度（idealW）与最长不可断词宽（minW），供列宽平衡分配使用
    CellWidthMetrics measureCellWidths(const TableCellAst& cell, float fontPx, float codeFontPx, float scale) {
        CellWidthMetrics out{48.0f * scale, 56.0f * scale};
        if (!dwriteFactory) return out;
        const wchar_t* bodyFont = bodyEnFont();
        const wchar_t* zhFont = bodyZhFont();
        const wchar_t* monoFont = monoCodeFont();
        const float padX = std::round(fontPx * 0.42f);
        const float marginX = std::round(fontPx * 0.15f);

        auto bodyFmt = createTextFormat(bodyFont, fontPx,
            cell.isHeader ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        // 仅当单元格含行内代码时才创建等宽字体格式，避免无代码单元格白白构建字体回退链
        bool cellHasInlineCode = false;
        for (const auto& cr : cell.runs) {
            if (cr.code && !cr.text.empty()) {
                cellHasInlineCode = true;
                break;
            }
        }
        ComPtr<IDWriteTextFormat> codeFmt;
        if (cellHasInlineCode) {
            codeFmt = createTextFormat(monoFont, codeFontPx,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        }
        if (bodyFmt) bodyFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (codeFmt) codeFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        auto measurePiece = [&](std::wstring_view piece, IDWriteTextFormat* fmt, const wchar_t* primaryFam) -> float {
            if (piece.empty() || !fmt) return 0.0f;
            ComPtr<IDWriteTextLayout> tl;
            if (SUCCEEDED(dwriteFactory->CreateTextLayout(piece.data(), static_cast<UINT32>(piece.size()),
                    fmt, 20000.0f, 200.0f, tl.put())) && tl) {
                applyMixedScriptFonts(tl.get(), piece, 0, primaryFam, zhFont);
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) return tm.widthIncludingTrailingWhitespace;
            }
            return 0.0f;
        };

        // Measure line-by-line (split on \n / <br>) so multi-line cells report accurate max line width!
        float curLineW = 0.0f;
        float maxLineW = 0.0f;
        float maxTokenW = 48.0f * scale;

        for (const auto& r : cell.runs) {
            if (r.text.empty()) continue;
            if (r.math) {
                auto mbox = layoutLatexMath(r.text, dwriteFactory.get(), fontPx * 1.04f, r.mathDisplay, scale, &fonts);
                const float mw = mbox ? (mbox->width + fontPx * 0.3f) : (fontPx * 2.0f);
                curLineW += mw;
                maxTokenW = std::max(maxTokenW, std::min(mw, 120.0f * scale));
                continue;
            }

            IDWriteTextFormat* fmt = r.code ? codeFmt.get() : bodyFmt.get();
            const wchar_t* primaryFam = r.code ? monoFont : bodyFont;
            size_t start = 0;
            while (start <= r.text.size()) {
                const size_t nl = r.text.find(L'\n', start);
                const std::wstring_view seg = (nl == std::wstring::npos)
                    ? std::wstring_view(r.text).substr(start)
                    : std::wstring_view(r.text).substr(start, nl - start);
                if (!seg.empty()) {
                    const float sw = measurePiece(seg, fmt, primaryFam);
                    curLineW += sw + (r.code && seg.size() <= 18 ? (padX + marginX) * 2.0f : 0.0f);
                    // Track widest short unbreakable word for sensible min column floor
                    size_t ws = 0;
                    while (ws < seg.size()) {
                        while (ws < seg.size() && (seg[ws] == L' ' || seg[ws] == L'\t')) ++ws;
                        size_t we = ws;
                        while (we < seg.size() && seg[we] != L' ' && seg[we] != L'\t' && seg[we] < 0x3000) ++we;
                        if (we > ws) {
                            const float tw = measurePiece(seg.substr(ws, std::min<size_t>(we - ws, 16)), fmt, primaryFam);
                            maxTokenW = std::max(maxTokenW, std::min(tw, 110.0f * scale));
                            ws = we;
                        } else if (ws < seg.size()) {
                            ++ws;
                        }
                    }
                }
                if (nl == std::wstring::npos) break;
                maxLineW = std::max(maxLineW, curLineW);
                curLineW = 0.0f;
                start = nl + 1;
            }
        }
        maxLineW = std::max(maxLineW, curLineW);
        out.minW = std::clamp(maxTokenW, 44.0f * scale, 120.0f * scale);
        out.idealW = std::max(out.minW, maxLineW);
        return out;
    }

    // 重建全部预构建块（创建 DirectWrite 排版、语法高亮着色、公式盒与图表节点测量），
    // 仅在文档内容、主题、字号、字体或 DPI 变化时触发，并尽量保留已有思维导图/流程图的视口与折叠状态
    // Expensive COM object construction: ONLY runs when Markdown, theme, font size, or DPI changes!
    void rebuildBlocks() {
        blocksDirty = false;
        reflowDirty = true;
        lastSbMax = -1;
        lastSbPage = -1;
        lastSbPos = -1;
        textBoxes.clear();
        preparedBlocks.clear();
        visuals.clear();
        copyButtons.clear();

        if (loadingPlaceholder) {
            builtDpi = currentDpi();
            mindmapStates.clear();
            flowchartStates.clear();
            activeMindmapBlock = -1;
            return;
        }

        if (!astBlocksLoaded && parsed.blocks.empty() && !sourceUtf8.empty()) {
            parsed = parseMarkdownDoc(sourceUtf8, englishUi);
            astBlocksLoaded = !parsed.blocks.empty();
        }

        if (parsed.blocks.empty()) {
            builtDpi = currentDpi();
            mindmapStates.clear();
            flowchartStates.clear();
            activeMindmapBlock = -1;
            std::vector<BlockAst>().swap(parsed.blocks);
            astBlocksLoaded = false;
            return;
        }

        if (!initFactories()) return;

        const int dpi = currentDpi();
        builtDpi = dpi;
        const float s = dpi / 96.0f;
        const float baseFontPx = std::clamp(baseFontPt, 9, 22) * (dpi / 72.0f);
        const float bodyLineSpacing = std::ceil(baseFontPx * 1.72f);
        const float bodyLineBaseline = std::round(bodyLineSpacing * 0.72f);
        const float unifiedCodeFontPx = baseFontPx * 0.88f;
        const float unifiedPillHeight = std::ceil(baseFontPx * 1.42f);
        const float unifiedPillRadius = std::clamp(std::round(unifiedPillHeight * 0.24f), 4.0f * s, 6.0f * s);

        listNumFmt = createTextFormat(bodyEnFont(), baseFontPx,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, true);
        if (listNumFmt) listNumFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        codeLangFmt = createTextFormat(bodyEnFont(), std::max(10.5f * s, baseFontPx * 0.74f),
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        if (codeLangFmt) {
            codeLangFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            codeLangFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        copyBtnFmt = createTextFormat(englishUi ? bodyEnFont() : bodyZhFont(), std::max(10.0f * s, baseFontPx * 0.72f),
            DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        if (copyBtnFmt) {
            copyBtnFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            copyBtnFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        calloutTitleFmt = createTextFormat(bodyEnFont(), std::max(11.0f * s, baseFontPx * 0.82f),
            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        if (calloutTitleFmt) {
            calloutTitleFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            calloutTitleFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        mindmapBadgeFmt = createTextFormat(bodyEnFont(), std::max(9.0f * s, baseFontPx * 0.68f),
            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        if (mindmapBadgeFmt) {
            mindmapBadgeFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            mindmapBadgeFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        mindmapHintFmt = createTextFormat(englishUi ? bodyEnFont() : bodyZhFont(), std::max(9.5f * s, baseFontPx * 0.68f),
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        if (mindmapHintFmt) {
            mindmapHintFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            mindmapHintFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        // Pre-build reusable VS Code token color effects for code blocks
        const VsCodePalette vsPal = vscodeCodePalette(palette.dark);
        std::array<ComPtr<ColorDrawingEffect>, kCodeTokenCount> tokenEffects;
        for (size_t t = 0; t < kCodeTokenCount; ++t) {
            tokenEffects[t].reset(new ColorDrawingEffect(toD2dColor(vsPal.tokens[t])));
        }

        preparedBlocks.reserve(parsed.blocks.size());
        size_t mindmapCount = 0;
        size_t flowchartCount = 0;

        for (const auto& b : parsed.blocks) {
            PreparedBlock pb{};
            pb.kind = b.kind;
            pb.headingLevel = b.headingLevel;
            pb.blankLines = b.blankLines;
            pb.quoteDepth = b.quoteDepth;
            pb.quoteIds = b.quoteIds;
            pb.listDepth = b.listDepth;
            pb.isListItemStart = b.isListItemStart;
            pb.listOrdered = b.listOrdered;
            pb.listIndex = b.listIndex;
            pb.isTask = b.isTask;
            pb.taskChecked = b.taskChecked;
            pb.codeLangDisplay = b.codeLangDisplay;
            pb.tableCols = b.tableCols;

            switch (b.kind) {
            case BlockKind::Heading: {
                static constexpr float kScales[6] = {1.82f, 1.42f, 1.22f, 1.08f, 1.00f, 0.94f};
                const int lvl = std::clamp(b.headingLevel, 1, 6);
                const float hFont = baseFontPx * kScales[lvl - 1];
                const float hLine = std::ceil(hFont * 1.42f);
                const float hBase = std::round(hLine * 0.76f);
                const float hPillH = std::ceil(hFont * 1.32f);
                const float hPillR = std::clamp(std::round(hPillH * 0.22f), 4.5f * s, 8.0f * s);
                const D2D1_COLOR_F hColor = (lvl == 6)
                    ? toD2dColor(palette.onSurfaceVariant)
                    : toD2dColor(palette.onSurface);

                pb.textBoxIndex = buildRichTextBox(
                    b.runs, hFont, hLine, hBase, hPillH, hPillR, hFont * 0.85f, s,
                    hColor, true, false, DWRITE_TEXT_ALIGNMENT_LEADING, false, false, false);
                break;
            }
            case BlockKind::Paragraph: {
                const bool inQuote = b.quoteDepth > 0;
                // Upright typography inside blockquotes (no faux-oblique CJK!), preserving *italic* distinction
                const D2D1_COLOR_F pColor = inQuote
                    ? toD2dColor(palette.onSurfaceVariant)
                    : toD2dColor(palette.onSurface);
                pb.textBoxIndex = buildRichTextBox(
                    b.runs, baseFontPx, bodyLineSpacing, bodyLineBaseline,
                    unifiedPillHeight, unifiedPillRadius, unifiedCodeFontPx, s,
                    pColor, false, false, DWRITE_TEXT_ALIGNMENT_LEADING, false, false, false);
                break;
            }
            case BlockKind::CodeBlock: {
                const float codeFontPx = baseFontPx * 0.90f;
                const float codeLine = std::ceil(codeFontPx * 1.54f);
                const float codeBase = std::round(codeLine * 0.74f);

                LaidOutTextBox box{};
                box.minLineHeight = codeLine;
                box.firstLineBaseline = codeBase;
                box.textAlign = DWRITE_TEXT_ALIGNMENT_LEADING;
                box.defaultColor = toD2dColor(vsPal.tokens[static_cast<size_t>(CodeToken::Plain)]);
                box.displayText = b.codeText;
                box.explicitLineCount = countExplicitLines(box.displayText);
                pb.rawCodeCopyText = b.codeText;

                if (dwriteFactory) {
                    const wchar_t* cFont = monoCodeFont();
                    const wchar_t* zFont = bodyZhFont();
                    auto fmt = createTextFormat(cFont, codeFontPx,
                        DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
                    if (fmt) {
                        fmt->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, codeLine, codeBase);
                        fmt->SetIncrementalTabStop(codeFontPx * 2.4f); // Clean 4-space monospace tab stops
                        if (SUCCEEDED(dwriteFactory->CreateTextLayout(
                                box.displayText.c_str(),
                                static_cast<UINT32>(box.displayText.size()),
                                fmt.get(),
                                1000.0f,
                                200000.0f,
                                box.layout.put())) && box.layout) {
                            applyMixedScriptFonts(box.layout.get(), box.displayText, 0, cFont, zFont);
                            const std::string normLang = normalizeCodeLang(b.codeLangUtf8);
                            if (!normLang.empty() && normLang != "text") {
                                const auto spans = tokenizeCodeForUtf16(b.codeUtf8, normLang);
                                const uint32_t maxLen = static_cast<uint32_t>(box.displayText.size());
                                for (const auto& sp : spans) {
                                    if (sp.start >= maxLen || sp.length == 0) continue;
                                    const uint32_t clampedLen = std::min(sp.length, maxLen - sp.start);
                                    const DWRITE_TEXT_RANGE range{sp.start, clampedLen};
                                    const size_t ti = static_cast<size_t>(sp.token);
                                    if (sp.token != CodeToken::Plain && ti < kCodeTokenCount && tokenEffects[ti]) {
                                        box.layout->SetDrawingEffect(tokenEffects[ti].get(), range);
                                    }
                                    if (sp.token == CodeToken::Comment) {
                                        box.layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
                                    }
                                }
                            }
                        }
                    }
                }
                pb.textBoxIndex = textBoxes.size();
                textBoxes.push_back(std::move(box));
                break;
            }
            case BlockKind::MathBlock: {
                pb.mathLatex = b.mathLatex;
                pb.rawCodeCopyText = b.mathLatex;
                pb.mathBox = layoutLatexMath(b.mathLatex, dwriteFactory.get(), baseFontPx * 1.18f, true, s, &fonts);

                // Register a hidden selectable textBox holding `$$...$$` so Ctrl+A / Ctrl+C copies original LaTeX
                LaidOutTextBox box{};
                box.minLineHeight = pb.mathBox ? pb.mathBox->height() : bodyLineSpacing;
                box.defaultColor = toD2dColor(palette.onSurface);
                box.displayText = L"$$\n" + b.mathLatex + L"\n$$";
                box.isMathBlock = true;
                pb.textBoxIndex = textBoxes.size();
                textBoxes.push_back(std::move(box));
                break;
            }
            case BlockKind::MindmapBlock: {
                const size_t mmIdx = mindmapCount++;
                pb.mindmapIndex = mmIdx;
                pb.mindmap = b.mindmap;
                pb.rawCodeCopyText = b.codeText;

                prepareMindmapNodeLayouts(pb, baseFontPx, s);

                if (mindmapStates.size() <= mmIdx) {
                    mindmapStates.resize(mmIdx + 1);
                }
                auto& st = mindmapStates[mmIdx];
                // Preserve layoutMode / collapsedIds / camera while editing the same mind map;
                // prune invalid node IDs and reset if switched to a completely different root.
                if (!st.lastRootText.empty() && st.lastRootText != pb.mindmap.root.text) {
                    st.collapsedIds.clear();
                    st.userModifiedView = false;
                    st.activeNodeId = 0;
                }
                st.lastRootText = pb.mindmap.root.text;
                for (auto it = st.collapsedIds.begin(); it != st.collapsedIds.end();) {
                    if (pb.mindmapNodeSizes.find(*it) == pb.mindmapNodeSizes.end()) {
                        it = st.collapsedIds.erase(it);
                    } else {
                        ++it;
                    }
                }
                st.layoutDirty = true;
                st.hoveredNodeId = 0;
                st.hoveredToggleNodeId = 0;
                st.hoveredBtn = -1;

                // Register a hidden textBox so Ctrl+A / Ctrl+C includes mind map source cleanly
                LaidOutTextBox box{};
                box.minLineHeight = bodyLineSpacing;
                box.defaultColor = toD2dColor(palette.onSurface);
                box.displayText = b.codeText;
                box.isMathBlock = true;
                pb.textBoxIndex = textBoxes.size();
                textBoxes.push_back(std::move(box));
                break;
            }
            case BlockKind::FlowchartBlock: {
                const size_t fcIdx = flowchartCount++;
                pb.flowchartIndex = fcIdx;
                pb.flowchart = b.flowchart;
                pb.rawCodeCopyText = b.codeText;

                prepareFlowchartLayouts(pb, baseFontPx, s);

                if (flowchartStates.size() <= fcIdx) {
                    flowchartStates.resize(fcIdx + 1);
                }
                auto& st = flowchartStates[fcIdx];
                const std::string sig = std::to_string(static_cast<int>(pb.flowchart.direction)) + ":" +
                    (pb.flowchart.nodes.empty() ? std::string{} : pb.flowchart.nodes[0].id);
                if (!st.lastSignature.empty() && st.lastSignature != sig) {
                    st.userModifiedView = false;
                    st.activeNodeIdx = -1;
                }
                st.lastSignature = sig;
                st.layoutDirty = true;
                st.hoveredNodeIdx = -1;
                st.hoveredBtn = -1;

                LaidOutTextBox box{};
                box.minLineHeight = bodyLineSpacing;
                box.defaultColor = toD2dColor(palette.onSurface);
                box.displayText = b.codeText;
                box.isMathBlock = true;
                pb.textBoxIndex = textBoxes.size();
                textBoxes.push_back(std::move(box));
                break;
            }
            case BlockKind::Hr:
            case BlockKind::BlankSpacer:
                break;

            case BlockKind::Table: {
                if (b.tableRows.empty()) break;
                const int cols = std::clamp(b.tableCols, 1, 24);
                pb.tableCols = cols;
                const float cellPadX = std::round(12.0f * s);
                pb.tableColIdeal.assign(static_cast<size_t>(cols), 64.0f * s);
                pb.tableColMin.assign(static_cast<size_t>(cols), 52.0f * s);

                for (const auto& row : b.tableRows) {
                    PreparedTableRow pr{};
                    pr.isHeader = row.isHeader;
                    pr.cellBoxIndices.reserve(static_cast<size_t>(cols));

                    for (int c = 0; c < cols; ++c) {
                        const bool hasCell = c < static_cast<int>(row.cells.size());
                        const auto& cell = hasCell ? row.cells[static_cast<size_t>(c)] : TableCellAst{};
                        if (hasCell) {
                            const auto m = measureCellWidths(cell, baseFontPx, unifiedCodeFontPx, s);
                            pb.tableColIdeal[static_cast<size_t>(c)] =
                                std::max(pb.tableColIdeal[static_cast<size_t>(c)], m.idealW + cellPadX * 2.0f);
                            pb.tableColMin[static_cast<size_t>(c)] =
                                std::max(pb.tableColMin[static_cast<size_t>(c)], m.minW + cellPadX * 2.0f);
                        }

                        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING;
                        if (cell.align == MD_ALIGN_CENTER) align = DWRITE_TEXT_ALIGNMENT_CENTER;
                        else if (cell.align == MD_ALIGN_RIGHT) align = DWRITE_TEXT_ALIGNMENT_TRAILING;

                        const size_t tbIdx = buildRichTextBox(
                            cell.runs, baseFontPx, bodyLineSpacing, bodyLineBaseline,
                            unifiedPillHeight, unifiedPillRadius, unifiedCodeFontPx, s,
                            toD2dColor(palette.onSurface),
                            row.isHeader || cell.isHeader,
                            false,
                            align,
                            true,
                            c + 1 < cols,
                            c + 1 == cols);
                        pr.cellBoxIndices.push_back(tbIdx);
                    }
                    pb.tableRows.push_back(std::move(pr));
                }
                break;
            }
            }

            preparedBlocks.push_back(std::move(pb));
        }

        mindmapStates.resize(mindmapCount);
        flowchartStates.resize(flowchartCount);
        if (activeMindmapBlock >= static_cast<int>(preparedBlocks.size()) ||
            (activeMindmapBlock >= 0 &&
             preparedBlocks[static_cast<size_t>(activeMindmapBlock)].kind != BlockKind::MindmapBlock &&
             preparedBlocks[static_cast<size_t>(activeMindmapBlock)].kind != BlockKind::FlowchartBlock)) {
            activeMindmapBlock = -1;
        }
        std::vector<BlockAst>().swap(parsed.blocks);
        astBlocksLoaded = false;
    }

    // 为思维导图的所有节点预构建 DirectWrite 文本布局并按形状计算外框尺寸与内边距
    void prepareMindmapNodeLayouts(PreparedBlock& pb, float baseFontPx, float s) {
        pb.mindmapNodeLayouts.clear();
        pb.mindmapNodeSizes.clear();
        pb.mindmapNodeTextSizes.clear();
        pb.mindmapNodePadX.clear();
        pb.mindmapNodePadY.clear();
        if (!dwriteFactory || !pb.mindmap.valid) return;

        const wchar_t* enFont = bodyEnFont();
        const wchar_t* zhFont = bodyZhFont();

        auto rootFmt = createTextFormat(enFont, baseFontPx * 1.04f,
            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        auto branchFmt = createTextFormat(enFont, baseFontPx * 0.94f,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        auto leafFmt = createTextFormat(enFont, baseFontPx * 0.88f,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);

        const float maxRootW = std::round(230.0f * s);
        const float maxBranchW = std::round(210.0f * s);

        auto buildNode = [&](auto&& self, const MindmapNode& node) -> void {
            IDWriteTextFormat* fmt = (node.depth == 0) ? rootFmt.get()
                : (node.depth == 1 ? branchFmt.get() : leafFmt.get());
            const float maxTextW = (node.depth == 0) ? maxRootW : maxBranchW;
            const std::wstring& label = node.text.empty() ? L" " : node.text;

            float textW = 48.0f * s;
            float textH = baseFontPx * 1.35f;
            ComPtr<IDWriteTextLayout> tl;
            if (fmt && SUCCEEDED(dwriteFactory->CreateTextLayout(
                    label.c_str(), static_cast<UINT32>(label.size()),
                    fmt, maxTextW, 1000.0f, tl.put())) && tl) {
                applyMixedScriptFonts(tl.get(), label, 0, enFont, zhFont);
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) {
                    textW = std::max(12.0f * s, std::ceil(tm.widthIncludingTrailingWhitespace));
                    textH = std::max(baseFontPx * 1.25f, std::ceil(tm.height));
                    tl->SetMaxWidth(textW + 2.0f);
                    tl->SetMaxHeight(textH + 2.0f);
                }
            }

            float padX = (node.depth == 0 ? 18.0f : (node.depth == 1 ? 14.0f : 12.0f)) * s;
            float padY = (node.depth == 0 ? 10.0f : (node.depth == 1 ? 7.5f : 6.0f)) * s;
            switch (node.shape) {
            case MindmapNodeShape::Hexagon:
                padX += 10.0f * s;
                break;
            case MindmapNodeShape::Circle:
            case MindmapNodeShape::DoubleCircle:
                padX += 8.0f * s;
                padY += 4.5f * s;
                break;
            case MindmapNodeShape::Cloud:
                padX += 8.0f * s;
                padY += 5.0f * s;
                break;
            default:
                break;
            }
            if (node.depth >= 2 && node.shape == MindmapNodeShape::Auto) {
                padX += 3.0f * s; // Extra room for sleek color accent bar
            }

            pb.mindmapNodeLayouts[node.id] = std::move(tl);
            pb.mindmapNodeSizes[node.id] = {std::ceil(textW + padX * 2.0f), std::ceil(textH + padY * 2.0f)};
            pb.mindmapNodeTextSizes[node.id] = {textW, textH};
            pb.mindmapNodePadX[node.id] = padX;
            pb.mindmapNodePadY[node.id] = padY;

            for (const auto& child : node.children) {
                self(self, child);
            }
        };
        buildNode(buildNode, pb.mindmap.root);
    }

    void ensureMindmapLayout(const PreparedBlock& pb, MindmapRuntimeState& st, float s) {
        if (!st.layoutDirty) return;
        MindmapLayoutMetrics m{};
        m.hGap = std::round(44.0f * s);
        m.rootHGap = std::round(56.0f * s);
        m.vGap = std::round(11.0f * s);
        m.toggleRadius = std::round(7.5f * s);
        m.toggleOffset = std::round(10.0f * s);
        st.layout = layoutMindmap(
            pb.mindmap,
            st.layoutMode,
            st.collapsedIds,
            [&](const MindmapNode& node) -> MindmapSizeF {
                auto it = pb.mindmapNodeSizes.find(node.id);
                return (it != pb.mindmapNodeSizes.end()) ? it->second : MindmapSizeF{80.0f * s, 30.0f * s};
            },
            m);
        st.layoutDirty = false;
        st.geomsDirty = true;
    }

    // 按当前思维导图布局一次性构建世界坐标系下的连线与节点路径缓存，避免每帧重复构造 COM 几何体
    void ensureMindmapGeoms(MindmapRuntimeState& st, float s) {
        if (!d2dFactory) return;
        if (!st.geomsDirty && std::abs(st.geomScale - s) < 1e-3f &&
            st.edgeGeoms.size() == st.layout.edges.size() &&
            st.nodeGeoms.size() == st.layout.nodes.size()) {
            return;
        }
        st.edgeGeoms.clear();
        st.edgeGeoms.resize(st.layout.edges.size());
        for (size_t i = 0; i < st.layout.edges.size(); ++i) {
            const auto& edge = st.layout.edges[i];
            ComPtr<ID2D1PathGeometry> path;
            if (FAILED(d2dFactory->CreatePathGeometry(path.put())) || !path) continue;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(path->Open(sink.put())) || !sink) continue;
            sink->BeginFigure(makePointF(edge.x0, edge.y0), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                makePointF(edge.cx1, edge.cy1),
                makePointF(edge.cx2, edge.cy2),
                makePointF(edge.x1, edge.y1),
            });
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close())) {
                st.edgeGeoms[i] = std::move(path);
            }
        }
        st.nodeGeoms.clear();
        st.nodeGeoms.resize(st.layout.nodes.size());
        for (size_t i = 0; i < st.layout.nodes.size(); ++i) {
            const auto& n = st.layout.nodes[i];
            const float l = n.x;
            const float t = n.y;
            const float r = n.x + n.width;
            const float b = n.y + n.height;
            switch (n.shape) {
            case MindmapNodeShape::Hexagon:
                st.nodeGeoms[i] = buildHexagonGeometry(d2dFactory.get(), l, t, r, b, 12.0f * s);
                break;
            case MindmapNodeShape::Cloud:
                st.nodeGeoms[i] = buildCloudGeometry(d2dFactory.get(), l, t, r, b);
                break;
            case MindmapNodeShape::Rect:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, 3.5f * s);
                break;
            case MindmapNodeShape::Rounded:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, std::min(n.height * 0.5f, 14.0f * s));
                break;
            case MindmapNodeShape::Auto: {
                const bool isRoot = (n.depth == 0);
                const bool isPrimary = (n.depth == 1);
                const float rad = isRoot ? std::min(n.height * 0.5f, 12.0f * s)
                    : (isPrimary ? 9.0f * s : 7.0f * s);
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, rad);
                break;
            }
            default:
                break;
            }
        }
        st.geomScale = s;
        st.geomsDirty = false;
    }

    // 将思维导图自动缩放并居中适配至画布可视区域
    void fitMindmapToCanvas(size_t mmIdx, float s) {
        if (mmIdx >= mindmapStates.size()) return;
        auto& st = mindmapStates[mmIdx];
        const float canvasW = std::max(40.0f, st.canvasRect.right - st.canvasRect.left);
        const float canvasH = std::max(40.0f, st.canvasRect.bottom - st.canvasRect.top);
        const float margin = 22.0f * s;
        const float availW = std::max(24.0f, canvasW - margin * 2.0f);
        const float availH = std::max(24.0f, canvasH - margin * 2.0f);
        const float worldW = std::max(1.0f, st.layout.width());
        const float worldH = std::max(1.0f, st.layout.height());
        const float fitZoom = std::clamp(std::min(availW / worldW, availH / worldH), 0.25f, 1.12f);
        const float worldCx = (st.layout.minX + st.layout.maxX) * 0.5f;
        const float worldCy = (st.layout.minY + st.layout.maxY) * 0.5f;
        st.zoom = fitZoom;
        st.panX = canvasW * 0.5f - worldCx * st.zoom;
        st.panY = canvasH * 0.5f - worldCy * st.zoom;
    }

    void zoomMindmapAt(size_t mmIdx, float docX, float docY, float factor) {
        if (mmIdx >= mindmapStates.size()) return;
        auto& st = mindmapStates[mmIdx];
        const float localX = docX - st.canvasRect.left;
        const float localY = docY - st.canvasRect.top;
        const float worldX = (localX - st.panX) / std::max(0.01f, st.zoom);
        const float worldY = (localY - st.panY) / std::max(0.01f, st.zoom);
        st.zoom = std::clamp(st.zoom * factor, 0.22f, 3.0f);
        st.panX = localX - worldX * st.zoom;
        st.panY = localY - worldY * st.zoom;
        st.userModifiedView = true;
    }

    // 切换指定思维导图节点的折叠/展开态，并在用户手动缩放过视角时锚定当前节点位置不跳动
    void toggleMindmapNodeCollapse(size_t mmIdx, uint32_t nodeId) {
        if (mmIdx >= mindmapStates.size() || nodeId == 0) return;
        auto& st = mindmapStates[mmIdx];
        if (st.blockIndex >= preparedBlocks.size()) return;
        const auto& pb = preparedBlocks[st.blockIndex];
        if (pb.kind != BlockKind::MindmapBlock) return;

        float oldX = 0.0f, oldY = 0.0f;
        bool hadOld = false;
        for (const auto& n : st.layout.nodes) {
            if (n.id == nodeId) {
                oldX = n.x;
                oldY = n.y + n.height * 0.5f;
                hadOld = true;
                break;
            }
        }

        if (st.collapsedIds.find(nodeId) != st.collapsedIds.end()) {
            st.collapsedIds.erase(nodeId);
        } else {
            st.collapsedIds.insert(nodeId);
        }
        st.layoutDirty = true;
        const float s = currentDpi() / 96.0f;
        ensureMindmapLayout(pb, st, s);

        if (!st.userModifiedView) {
            fitMindmapToCanvas(mmIdx, s);
        } else if (hadOld) {
            for (const auto& n : st.layout.nodes) {
                if (n.id == nodeId) {
                    const float newX = n.x;
                    const float newY = n.y + n.height * 0.5f;
                    st.panX += (oldX - newX) * st.zoom;
                    st.panY += (oldY - newY) * st.zoom;
                    break;
                }
            }
        }
    }

    int hitTestMindmapToolbar(size_t mmIdx, float docX, float docY) const {
        if (mmIdx >= mindmapStates.size()) return -1;
        const auto& tb = mindmapStates[mmIdx].toolbar;
        if (tb.layoutBtnRect.right > tb.layoutBtnRect.left && ptInRectF(tb.layoutBtnRect, docX, docY)) return 0;
        if (tb.zoomOutBtnRect.right > tb.zoomOutBtnRect.left && ptInRectF(tb.zoomOutBtnRect, docX, docY)) return 1;
        if (tb.zoomInBtnRect.right > tb.zoomInBtnRect.left && ptInRectF(tb.zoomInBtnRect, docX, docY)) return 2;
        if (tb.fitBtnRect.right > tb.fitBtnRect.left && ptInRectF(tb.fitBtnRect, docX, docY)) return 3;
        return -1;
    }

    // 思维导图画布命中测试：将文档坐标反变换至世界坐标，优先命中折叠徽章，其次命中节点主体并返回源码行号
    void hitTestMindmapCanvas(
        size_t mmIdx, float docX, float docY,
        uint32_t& outToggleNodeId, uint32_t& outNodeId, int& outSourceLine) const {
        outToggleNodeId = 0;
        outNodeId = 0;
        outSourceLine = -1;
        if (mmIdx >= mindmapStates.size()) return;
        const auto& st = mindmapStates[mmIdx];
        if (!ptInRectF(st.canvasRect, docX, docY)) return;

        const float worldX = (docX - st.canvasRect.left - st.panX) / std::max(0.01f, st.zoom);
        const float worldY = (docY - st.canvasRect.top - st.panY) / std::max(0.01f, st.zoom);
        const float extraHit = 4.0f / std::max(0.25f, st.zoom);

        // 1. Toggle badges first (higher click priority than node edge)
        for (const auto& n : st.layout.nodes) {
            if (!n.hasToggle) continue;
            const float halfW = (n.collapsed && n.hiddenDescendantCount >= 10)
                ? (n.toggleRadius * 1.45f)
                : n.toggleRadius;
            const float dx = worldX - n.toggleCx;
            const float dy = worldY - n.toggleCy;
            if (std::abs(dx) <= halfW + extraHit && std::abs(dy) <= n.toggleRadius + extraHit) {
                outToggleNodeId = n.id;
                return;
            }
        }

        // 2. Node bodies
        for (const auto& n : st.layout.nodes) {
            if (worldX >= n.x && worldX <= n.x + n.width && worldY >= n.y && worldY <= n.y + n.height) {
                outNodeId = n.id;
                outSourceLine = n.sourceLine;
                return;
            }
        }
    }

    int findMindmapAtDocPoint(float docX, float docY, bool canvasOnly) const {
        for (size_t i = 0; i < mindmapStates.size(); ++i) {
            const auto& r = canvasOnly ? mindmapStates[i].canvasRect : mindmapStates[i].cardRect;
            if (r.right > r.left && r.bottom > r.top && ptInRectF(r, docX, docY)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // 为流程图所有节点及带文本连线预构建 DirectWrite 文本布局，并依据节点形状预留外框安全尺寸
    void prepareFlowchartLayouts(PreparedBlock& pb, float baseFontPx, float s) {
        pb.flowNodeLayouts.clear();
        pb.flowNodeSizes.clear();
        pb.flowNodeTextSizes.clear();
        pb.flowEdgeLabelLayouts.clear();
        pb.flowEdgeLabelSizes.clear();
        pb.flowEdgeLabelTextSizes.clear();
        if (!dwriteFactory || !pb.flowchart.valid) return;

        const wchar_t* enFont = bodyEnFont();
        const wchar_t* zhFont = bodyZhFont();

        auto nodeFmt = createTextFormat(enFont, baseFontPx * 0.92f,
            DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        auto edgeFmt = createTextFormat(enFont, std::max(10.0f * s, baseFontPx * 0.78f),
            DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);

        const float maxNodeTextW = std::round(190.0f * s);
        const float maxEdgeTextW = std::round(140.0f * s);

        pb.flowNodeLayouts.resize(pb.flowchart.nodes.size());
        pb.flowNodeSizes.resize(pb.flowchart.nodes.size());
        pb.flowNodeTextSizes.resize(pb.flowchart.nodes.size());
        for (size_t i = 0; i < pb.flowchart.nodes.size(); ++i) {
            const auto& node = pb.flowchart.nodes[i];
            const std::wstring& lbl = node.label.empty() ? L" " : node.label;
            float tw = 52.0f * s;
            float th = baseFontPx * 1.32f;
            ComPtr<IDWriteTextLayout> tl;
            if (nodeFmt && SUCCEEDED(dwriteFactory->CreateTextLayout(
                    lbl.c_str(), static_cast<UINT32>(lbl.size()),
                    nodeFmt.get(), maxNodeTextW, 600.0f, tl.put())) && tl) {
                applyMixedScriptFonts(tl.get(), lbl, 0, enFont, zhFont);
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) {
                    tw = std::max(16.0f * s, std::ceil(tm.widthIncludingTrailingWhitespace));
                    th = std::max(baseFontPx * 1.25f, std::ceil(tm.height));
                    tl->SetMaxWidth(tw + 2.0f);
                    tl->SetMaxHeight(th + 2.0f);
                }
            }

            float boxW = tw + 28.0f * s;
            float boxH = th + 16.0f * s;
            switch (node.shape) {
            case FlowNodeShape::Diamond:
                // Generous diamond proportions so label never clips sloped edges
                boxW = std::ceil(tw * 1.42f + th * 0.90f + 26.0f * s);
                boxH = std::ceil(th * 1.65f + tw * 0.28f + 20.0f * s);
                break;
            case FlowNodeShape::Hexagon:
                boxW = std::ceil(tw + 44.0f * s);
                boxH = std::ceil(th + 18.0f * s);
                break;
            case FlowNodeShape::Stadium:
                boxW = std::ceil(tw + 34.0f * s);
                boxH = std::ceil(th + 16.0f * s);
                break;
            case FlowNodeShape::Circle:
            case FlowNodeShape::DoubleCircle: {
                const float d = std::ceil(std::max(tw + 28.0f * s, th + 24.0f * s));
                boxW = std::min(d, tw + 40.0f * s);
                boxH = std::max(th + 22.0f * s, std::min(d, 74.0f * s));
                break;
            }
            case FlowNodeShape::Cylinder:
                boxW = std::ceil(tw + 32.0f * s);
                boxH = std::ceil(th + 26.0f * s);
                break;
            case FlowNodeShape::Subroutine:
            case FlowNodeShape::Parallelogram:
            case FlowNodeShape::ParallelogramAlt:
            case FlowNodeShape::Trapezoid:
            case FlowNodeShape::TrapezoidAlt:
                boxW = std::ceil(tw + 40.0f * s);
                boxH = std::ceil(th + 16.0f * s);
                break;
            default:
                break;
            }
            pb.flowNodeLayouts[i] = std::move(tl);
            pb.flowNodeSizes[i] = {boxW, boxH};
            pb.flowNodeTextSizes[i] = {tw, th};
        }

        pb.flowEdgeLabelLayouts.resize(pb.flowchart.edges.size());
        pb.flowEdgeLabelSizes.resize(pb.flowchart.edges.size());
        pb.flowEdgeLabelTextSizes.resize(pb.flowchart.edges.size());
        for (size_t i = 0; i < pb.flowchart.edges.size(); ++i) {
            const auto& lbl = pb.flowchart.edges[i].label;
            if (lbl.empty()) continue;
            float tw = 22.0f * s;
            float th = baseFontPx * 1.10f;
            ComPtr<IDWriteTextLayout> tl;
            if (edgeFmt && SUCCEEDED(dwriteFactory->CreateTextLayout(
                    lbl.c_str(), static_cast<UINT32>(lbl.size()),
                    edgeFmt.get(), maxEdgeTextW, 300.0f, tl.put())) && tl) {
                applyMixedScriptFonts(tl.get(), lbl, 0, enFont, zhFont);
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) {
                    tw = std::max(10.0f * s, std::ceil(tm.widthIncludingTrailingWhitespace));
                    th = std::max(baseFontPx * 1.05f, std::ceil(tm.height));
                    tl->SetMaxWidth(tw + 2.0f);
                    tl->SetMaxHeight(th + 2.0f);
                }
            }
            pb.flowEdgeLabelLayouts[i] = std::move(tl);
            pb.flowEdgeLabelSizes[i] = {std::ceil(tw + 14.0f * s), std::ceil(th + 6.0f * s)};
            pb.flowEdgeLabelTextSizes[i] = {tw, th};
        }
    }

    void ensureFlowchartLayout(const PreparedBlock& pb, FlowchartRuntimeState& st, float s) {
        if (!st.layoutDirty) return;
        FlowLayoutMetrics m{};
        m.rankGap = std::round(62.0f * s);
        m.crossGap = std::round(28.0f * s);
        m.loopMargin = std::round(34.0f * s);
        m.loopTrackStep = std::round(24.0f * s);
        m.subgraphPadX = std::round(18.0f * s);
        m.subgraphPadY = std::round(16.0f * s);
        m.subgraphHeaderH = std::round(24.0f * s);

        size_t edgeMeasureCursor = 0;
        st.layout = layoutFlowchart(
            pb.flowchart,
            [&](const FlowNode& node) -> FlowSizeF {
                return (node.index < pb.flowNodeSizes.size())
                    ? pb.flowNodeSizes[node.index]
                    : FlowSizeF{100.0f * s, 36.0f * s};
            },
            [&](std::wstring_view) -> FlowSizeF {
                while (edgeMeasureCursor < pb.flowchart.edges.size() &&
                       pb.flowchart.edges[edgeMeasureCursor].label.empty()) {
                    ++edgeMeasureCursor;
                }
                if (edgeMeasureCursor < pb.flowEdgeLabelSizes.size()) {
                    return pb.flowEdgeLabelSizes[edgeMeasureCursor++];
                }
                return {36.0f * s, 20.0f * s};
            },
            m);
        st.layoutDirty = false;
        st.geomsDirty = true;
    }

    // 按当前流程图布局一次性构建世界坐标系下的几何体缓存（子图/连线/箭头/标签/节点），
    // 拖拽分栏、平移和缩放时直接复用，不再每帧分配与三角化 PathGeometry。
    void ensureFlowchartGeoms(FlowchartRuntimeState& st, float s) {
        if (!d2dFactory) return;
        if (!st.geomsDirty && std::abs(st.geomScale - s) < 1e-3f &&
            st.subgraphGeoms.size() == st.layout.subgraphs.size() &&
            st.edgeGeoms.size() == st.layout.edges.size() &&
            st.nodeGeoms.size() == st.layout.nodes.size()) {
            return;
        }
        st.subgraphGeoms.clear();
        st.subgraphGeoms.resize(st.layout.subgraphs.size());
        for (size_t i = 0; i < st.layout.subgraphs.size(); ++i) {
            const auto& sg = st.layout.subgraphs[i];
            st.subgraphGeoms[i] = buildContinuousRectGeometry(
                d2dFactory.get(), sg.x, sg.y, sg.x + sg.width, sg.y + sg.height, 10.0f * s);
        }

        const size_t ec = st.layout.edges.size();
        st.edgeGeoms.clear();
        st.arrowEndGeoms.clear();
        st.arrowStartGeoms.clear();
        st.edgeLabelGeoms.clear();
        st.edgeGeoms.resize(ec);
        st.arrowEndGeoms.resize(ec);
        st.arrowStartGeoms.resize(ec);
        st.edgeLabelGeoms.resize(ec);
        for (size_t ei = 0; ei < ec; ++ei) {
            const auto& e = st.layout.edges[ei];
            if (e.segments.empty()) continue;
            ComPtr<ID2D1PathGeometry> path;
            if (SUCCEEDED(d2dFactory->CreatePathGeometry(path.put())) && path) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(path->Open(sink.put())) && sink) {
                    sink->BeginFigure(makePointF(e.start.x, e.start.y), D2D1_FIGURE_BEGIN_HOLLOW);
                    for (const auto& seg : e.segments) {
                        sink->AddBezier(D2D1_BEZIER_SEGMENT{
                            makePointF(seg.c1.x, seg.c1.y),
                            makePointF(seg.c2.x, seg.c2.y),
                            makePointF(seg.end.x, seg.end.y),
                        });
                    }
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) {
                        st.edgeGeoms[ei] = std::move(path);
                    }
                }
            }
            const float arrLen = (e.style == FlowEdgeStyle::Thick ? 10.5f : 8.5f) * s;
            const float arrHalfW = (e.style == FlowEdgeStyle::Thick ? 5.2f : 4.2f) * s;
            if (e.arrowEnd) {
                st.arrowEndGeoms[ei] = buildArrowheadGeometry(
                    d2dFactory.get(), e.segments.back().end, e.endTangent, arrLen, arrHalfW);
            }
            if (e.arrowStart) {
                st.arrowStartGeoms[ei] = buildArrowheadGeometry(
                    d2dFactory.get(), e.start, e.startTangent, arrLen, arrHalfW);
            }
            if (e.hasLabel) {
                const float pw = e.labelSize.width;
                const float ph = e.labelSize.height;
                const float pl = e.labelCenter.x - pw * 0.5f;
                const float pt = e.labelCenter.y - ph * 0.5f;
                const float pRad = std::min(ph * 0.5f, 6.0f * s);
                st.edgeLabelGeoms[ei] = buildContinuousRectGeometry(
                    d2dFactory.get(), pl, pt, pl + pw, pt + ph, pRad);
            }
        }

        st.nodeGeoms.clear();
        st.nodeGeoms.resize(st.layout.nodes.size());
        for (size_t i = 0; i < st.layout.nodes.size(); ++i) {
            const auto& n = st.layout.nodes[i];
            const float l = n.x;
            const float t = n.y;
            const float r = n.x + n.width;
            const float b = n.y + n.height;
            switch (n.shape) {
            case FlowNodeShape::Diamond:
                st.nodeGeoms[i] = buildDiamondGeometry(d2dFactory.get(), l, t, r, b);
                break;
            case FlowNodeShape::Hexagon:
                st.nodeGeoms[i] = buildHexagonGeometry(d2dFactory.get(), l, t, r, b, 13.0f * s);
                break;
            case FlowNodeShape::Subroutine:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, 5.0f * s);
                break;
            case FlowNodeShape::Parallelogram: {
                const float sk = std::min(n.width * 0.16f, 12.0f * s);
                st.nodeGeoms[i] = buildSlantedQuadGeometry(d2dFactory.get(), l, t, r, b, sk, 0.0f, -sk, 0.0f);
                break;
            }
            case FlowNodeShape::ParallelogramAlt: {
                const float sk = std::min(n.width * 0.16f, 12.0f * s);
                st.nodeGeoms[i] = buildSlantedQuadGeometry(d2dFactory.get(), l, t, r, b, 0.0f, -sk, 0.0f, sk);
                break;
            }
            case FlowNodeShape::Trapezoid: {
                const float sk = std::min(n.width * 0.16f, 12.0f * s);
                st.nodeGeoms[i] = buildSlantedQuadGeometry(d2dFactory.get(), l, t, r, b, sk, -sk, 0.0f, 0.0f);
                break;
            }
            case FlowNodeShape::TrapezoidAlt: {
                const float sk = std::min(n.width * 0.16f, 12.0f * s);
                st.nodeGeoms[i] = buildSlantedQuadGeometry(d2dFactory.get(), l, t, r, b, 0.0f, 0.0f, -sk, sk);
                break;
            }
            case FlowNodeShape::Rounded:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, std::min(n.height * 0.45f, 12.0f * s));
                break;
            case FlowNodeShape::Rect:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, 7.0f * s);
                break;
            default:
                break;
            }
        }
        st.geomScale = s;
        st.geomsDirty = false;
    }

    void fitFlowchartToCanvas(size_t fcIdx, float s) {
        if (fcIdx >= flowchartStates.size()) return;
        auto& st = flowchartStates[fcIdx];
        const float canvasW = std::max(40.0f, st.canvasRect.right - st.canvasRect.left);
        const float canvasH = std::max(40.0f, st.canvasRect.bottom - st.canvasRect.top);
        const float margin = 24.0f * s;
        const float availW = std::max(24.0f, canvasW - margin * 2.0f);
        const float availH = std::max(24.0f, canvasH - margin * 2.0f);
        const float worldW = std::max(1.0f, st.layout.width());
        const float worldH = std::max(1.0f, st.layout.height());
        const float fitZoom = std::clamp(std::min(availW / worldW, availH / worldH), 0.25f, 1.10f);
        const float worldCx = (st.layout.minX + st.layout.maxX) * 0.5f;
        const float worldCy = (st.layout.minY + st.layout.maxY) * 0.5f;
        st.zoom = fitZoom;
        st.panX = canvasW * 0.5f - worldCx * st.zoom;
        st.panY = canvasH * 0.5f - worldCy * st.zoom;
    }

    void zoomFlowchartAt(size_t fcIdx, float docX, float docY, float factor) {
        if (fcIdx >= flowchartStates.size()) return;
        auto& st = flowchartStates[fcIdx];
        const float localX = docX - st.canvasRect.left;
        const float localY = docY - st.canvasRect.top;
        const float worldX = (localX - st.panX) / std::max(0.01f, st.zoom);
        const float worldY = (localY - st.panY) / std::max(0.01f, st.zoom);
        st.zoom = std::clamp(st.zoom * factor, 0.22f, 3.0f);
        st.panX = localX - worldX * st.zoom;
        st.panY = localY - worldY * st.zoom;
        st.userModifiedView = true;
    }

    int hitTestFlowchartToolbar(size_t fcIdx, float docX, float docY) const {
        if (fcIdx >= flowchartStates.size()) return -1;
        const auto& tb = flowchartStates[fcIdx].toolbar;
        if (tb.zoomOutBtnRect.right > tb.zoomOutBtnRect.left && ptInRectF(tb.zoomOutBtnRect, docX, docY)) return 1;
        if (tb.zoomInBtnRect.right > tb.zoomInBtnRect.left && ptInRectF(tb.zoomInBtnRect, docX, docY)) return 2;
        if (tb.fitBtnRect.right > tb.fitBtnRect.left && ptInRectF(tb.fitBtnRect, docX, docY)) return 3;
        return -1;
    }

    void hitTestFlowchartCanvas(size_t fcIdx, float docX, float docY, int& outNodeIdx, int& outSourceLine) const {
        outNodeIdx = -1;
        outSourceLine = -1;
        if (fcIdx >= flowchartStates.size()) return;
        const auto& st = flowchartStates[fcIdx];
        if (!ptInRectF(st.canvasRect, docX, docY)) return;
        const float worldX = (docX - st.canvasRect.left - st.panX) / std::max(0.01f, st.zoom);
        const float worldY = (docY - st.canvasRect.top - st.panY) / std::max(0.01f, st.zoom);
        for (const auto& n : st.layout.nodes) {
            if (worldX >= n.x && worldX <= n.x + n.width && worldY >= n.y && worldY <= n.y + n.height) {
                outNodeIdx = static_cast<int>(n.index);
                outSourceLine = n.sourceLine;
                return;
            }
        }
    }

    int findFlowchartAtDocPoint(float docX, float docY, bool canvasOnly) const {
        for (size_t i = 0; i < flowchartStates.size(); ++i) {
            const auto& r = canvasOnly ? flowchartStates[i].canvasRect : flowchartStates[i].cardRect;
            if (r.right > r.left && r.bottom > r.top && ptInRectF(r, docX, docY)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // 高速宽度重排（零 COM 对象分配，适合拖拽分栏时高频调用）：
    // 依次排布嵌套引用/Callout、列表标记、标题、段落、代码块、公式块、交互式图表与平衡列宽表格，生成 visuals 列表
    // Ultra-fast width reflow: zero COM allocations, safe during high-rate splitter dragging!
    void reflowForWidth(int widthPx, int heightPx) {
        if (blocksDirty || builtDpi != currentDpi()) {
            rebuildBlocks();
        }
        reflowDirty = false;
        layoutWidthPx = std::max(60, widthPx);
        viewHeightPx = std::max(20, heightPx);
        visuals.clear();
        copyButtons.clear();
        visuals.reserve(preparedBlocks.size() * 3);

        const int dpi = currentDpi();
        const float s = dpi / 96.0f;
        const float viewW = static_cast<float>(layoutWidthPx);
        const float basePadLeft = printMode ? 0.0f : std::round(20.0f * s);
        const float basePadRight = printMode ? 0.0f : std::round(18.0f * s);
        const float padTop = printMode ? 0.0f : std::round(8.0f * s);
        const float padBottom = printMode ? 0.0f : std::round(24.0f * s);
        const float availW = std::max(100.0f * s, viewW - basePadLeft - basePadRight);
        float padLeft = basePadLeft;
        float contentW = availW;
        if (!printMode && limitLineWidth) {
            const float maxLineW = std::round(static_cast<float>(kReadableLineWidthDp) * s);
            if (availW > maxLineW) {
                contentW = maxLineW;
                padLeft = std::max(basePadLeft, std::round((viewW - contentW) * 0.5f));
            }
        }

        const float baseFontPx = std::clamp(baseFontPt, 9, 22) * (dpi / 72.0f);
        const float bodyLineSpacing = std::ceil(baseFontPx * 1.72f);
        const float bodyLineBaseline = std::round(bodyLineSpacing * 0.72f);
        const float containerRadius = std::round(apple::kPreviewCardRadiusDp * s);
        // Scale list indent with font size so large fonts and "10."/"100." never clip or overlap
        const float listIndentStep = std::max(24.0f * s, std::round(baseFontPx * 1.75f));
        const float quoteInnerLeft = std::round(14.0f * s);
        const float quoteInnerRight = 0.0f;
        const float quoteTopPad = std::round(2.0f * s);
        const float quoteBotPad = std::round(2.0f * s);

        struct ActiveQuote {
            uint32_t id = 0;
            size_t visualIdx = 0;
            float left = 0.0f;
            float right = 0.0f;
            float contentLeft = 0.0f;
            float contentRight = 0.0f;
            float radius = 0.0f;
            int depth = 1;
            CalloutKind callout = CalloutKind::None;
        };
        std::vector<ActiveQuote> openQuotes;

        auto currentContainerRadius = [&]() -> float {
            return containerRadius;
        };

        float y = padTop;

        auto closeQuotesDownTo = [&](size_t targetDepth) {
            const bool closedAny = openQuotes.size() > targetDepth;
            while (openQuotes.size() > targetDepth) {
                const auto q = openQuotes.back();
                openQuotes.pop_back();
                y += quoteBotPad;
                visuals[q.visualIdx].rect.bottom = y;
                if (openQuotes.size() == targetDepth) {
                    y += std::round((openQuotes.empty() ? 10.0f : 8.0f) * s);
                }
            }
            (void)closedAny;
        };

        auto emitListMarker = [&](const PreparedBlock& b, float anchorX, float firstLineY, float firstLineBaseline, float firstLineH) {
            if (!b.isListItemStart) return;
            const float markerCenterY = firstLineY + firstLineBaseline - baseFontPx * 0.34f;
            if (b.isTask) {
                const float sz = std::clamp(std::round(baseFontPx * 0.86f), 12.0f * s, 18.0f * s);
                const float mx = anchorX - sz - std::round(7.0f * s);
                VisualItem tk{};
                tk.kind = VisualItem::Kind::TaskBox;
                tk.rect = makeRectF(mx, markerCenterY - sz * 0.5f, mx + sz, markerCenterY + sz * 0.5f);
                tk.radius = std::clamp(std::round(sz * 0.26f), std::round(3.5f * s), std::round(5.0f * s));
                tk.checked = b.taskChecked;
                visuals.push_back(std::move(tk));
            } else if (b.listOrdered) {
                const float numW = std::max(listIndentStep, baseFontPx * 2.5f);
                const float rightX = anchorX - std::round(7.0f * s);
                VisualItem num{};
                num.kind = VisualItem::Kind::ListNumber;
                num.rect = makeRectF(rightX - numW, firstLineY, rightX, firstLineY + firstLineH);
                num.label = std::to_wstring(b.listIndex) + L".";
                visuals.push_back(std::move(num));
            } else {
                const float r = std::clamp(baseFontPx * 0.16f, 2.4f * s, 3.6f * s);
                const float cx = anchorX - std::round(11.0f * s);
                VisualItem bul{};
                bul.kind = VisualItem::Kind::ListBullet;
                bul.rect = makeRectF(cx - r, markerCenterY - r, cx + r, markerCenterY + r);
                bul.listDepth = b.listDepth;
                visuals.push_back(std::move(bul));
            }
        };

        for (size_t i = 0; i < preparedBlocks.size(); ++i) {
            const auto& b = preparedBlocks[i];

            // 1. Synchronize active blockquote containers (unified multi-block & nested quote cards!)
            size_t common = 0;
            while (common < openQuotes.size() && common < b.quoteIds.size() &&
                   openQuotes[common].id == b.quoteIds[common]) {
                ++common;
            }
            closeQuotesDownTo(common);

            for (size_t d = common; d < b.quoteIds.size(); ++d) {
                const uint32_t qid = b.quoteIds[d];
                if (openQuotes.empty() && i > 0) {
                    y += std::round(2.0f * s);
                }
                int outerListD = 0;
                if (auto it = parsed.quoteOuterListDepth.find(qid); it != parsed.quoteOuterListDepth.end()) {
                    outerListD = it->second;
                }
                const float outerLeft = openQuotes.empty()
                    ? (padLeft + outerListD * listIndentStep)
                    : openQuotes.back().contentLeft;
                const float outerRight = openQuotes.empty()
                    ? (padLeft + contentW)
                    : openQuotes.back().contentRight;

                CalloutKind ck = CalloutKind::None;
                if (auto it = parsed.quoteCallouts.find(qid); it != parsed.quoteCallouts.end()) {
                    ck = it->second;
                }

                const float qRadius = currentContainerRadius();
                const size_t qVisIdx = visuals.size();
                VisualItem qc{};
                qc.kind = VisualItem::Kind::QuoteCard;
                qc.rect = makeRectF(outerLeft, y, std::max(outerLeft + 80.0f * s, outerRight), y + quoteTopPad);
                qc.radius = qRadius;
                qc.quoteDepth = static_cast<int>(d + 1);
                qc.callout = ck;
                visuals.push_back(std::move(qc));

                ActiveQuote aq{};
                aq.id = qid;
                aq.visualIdx = qVisIdx;
                aq.left = outerLeft;
                aq.right = std::max(outerLeft + 80.0f * s, outerRight);
                aq.contentLeft = aq.left + quoteInnerLeft;
                aq.contentRight = std::max(aq.contentLeft + 60.0f * s, aq.right - quoteInnerRight);
                aq.radius = qRadius;
                aq.depth = static_cast<int>(d + 1);
                aq.callout = ck;
                openQuotes.push_back(aq);

                y += quoteTopPad;

                if (ck != CalloutKind::None) {
                    const float hdrH = std::round(22.0f * s);
                    VisualItem ch{};
                    ch.kind = VisualItem::Kind::CalloutHeader;
                    ch.rect = makeRectF(aq.contentLeft, y, aq.contentRight, y + hdrH);
                    ch.callout = ck;
                    visuals.push_back(std::move(ch));
                    y += hdrH + std::round(4.0f * s);
                }
            }

            // Compute whether this block is the last block inside the innermost open quote (for clean bottom padding)
            const bool isLastInInnerQuote = !openQuotes.empty() &&
                (i + 1 >= preparedBlocks.size() ||
                 preparedBlocks[i + 1].quoteIds.size() < openQuotes.size() ||
                 preparedBlocks[i + 1].quoteIds[openQuotes.size() - 1] != openQuotes.back().id);

            const float containerLeft = openQuotes.empty() ? padLeft : openQuotes.back().contentLeft;
            const float containerRight = openQuotes.empty() ? (padLeft + contentW) : openQuotes.back().contentRight;
            int quoteBaseListDepth = 0;
            if (!openQuotes.empty()) {
                if (auto it = parsed.quoteOuterListDepth.find(openQuotes.back().id); it != parsed.quoteOuterListDepth.end()) {
                    quoteBaseListDepth = it->second;
                }
            }
            const int relListDepth = std::max(0, b.listDepth - quoteBaseListDepth);
            const float blockLeft = openQuotes.empty()
                ? (padLeft + b.listDepth * listIndentStep)
                : std::min(containerRight - 60.0f * s, containerLeft + relListDepth * listIndentStep);
            const float blockW = std::max(60.0f * s, containerRight - blockLeft);
            const float markerAnchorX = (!openQuotes.empty() && relListDepth == 0 && b.listDepth > 0)
                ? openQuotes.front().left
                : blockLeft;

            switch (b.kind) {
            case BlockKind::Heading: {
                const int lvl = std::clamp(b.headingLevel, 1, 6);
                if (i > 0 && openQuotes.empty()) {
                    y += std::round((lvl <= 2 ? 14.0f : 10.0f) * s);
                } else if (!openQuotes.empty() && i > 0 && preparedBlocks[i - 1].quoteIds == b.quoteIds) {
                    y += std::round(6.0f * s);
                }
                auto& tb = textBoxes[b.textBoxIndex];
                tb.x = blockLeft;
                tb.y = y;
                tb.reflowWidth(blockW);
                emitListMarker(b, markerAnchorX, tb.y, tb.firstLineBaseline, tb.minLineHeight);
                auto hVis = VisualItem::make(VisualItem::Kind::TextBoxRef,
                    makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height), 0.0f, b.textBoxIndex);
                hVis.isHeading = true;
                hVis.blockIndex = i;
                visuals.push_back(std::move(hVis));
                y += tb.height;

                if (lvl == 1) {
                    y += std::round(7.0f * s);
                    const float rh = std::max(1.0f, std::round(1.0f * s));
                    visuals.push_back(VisualItem::make(VisualItem::Kind::HeadingRule,
                        makeRectF(blockLeft, y, blockLeft + blockW, y + rh), rh * 0.5f, 0));
                    y += isLastInInnerQuote ? std::round(4.0f * s) : std::round(13.0f * s);
                } else {
                    y += isLastInInnerQuote ? std::round(2.0f * s) : std::round(9.0f * s);
                }
                break;
            }

            case BlockKind::Paragraph: {
                auto& tb = textBoxes[b.textBoxIndex];
                tb.x = blockLeft;
                tb.y = y;
                tb.reflowWidth(blockW);
                emitListMarker(b, markerAnchorX, tb.y, tb.firstLineBaseline, bodyLineSpacing);
                visuals.push_back(VisualItem::make(VisualItem::Kind::TextBoxRef,
                    makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height), 0.0f, b.textBoxIndex));
                const float afterGap = isLastInInnerQuote
                    ? 0.0f
                    : std::round((b.listDepth > 0 ? 6.0f : (!openQuotes.empty() ? 8.0f : 10.0f)) * s);
                y += tb.height + afterGap;
                break;
            }

            case BlockKind::CodeBlock: {
                const float cardRadius = currentContainerRadius();
                const float btnPad = std::round(apple::kCodeHeaderPadDp * s);
                const float hdrH = std::round(32.0f * s);
                const float padX = std::round(14.0f * s);
                const float padY = std::round(10.0f * s);

                auto& tb = textBoxes[b.textBoxIndex];
                tb.x = blockLeft + padX;
                tb.y = y + hdrH + padY;
                tb.reflowWidth(std::max(50.0f * s, blockW - padX * 2.0f));
                const float cardH = hdrH + tb.height + padY * 2.0f;

                emitListMarker(b, markerAnchorX, y + std::round(4.0f * s), bodyLineBaseline, bodyLineSpacing);

                // Uniform concentric inset `btnPad` from top, bottom, and right of code header: R_btn = R_card - btnPad
                const float btnW = std::round(56.0f * s);
                const float btnH = std::max(std::round(16.0f * s), hdrH - btnPad * 2.0f);
                const float btnRight = blockLeft + blockW - btnPad;
                const float btnTop = y + btnPad;
                const D2D1_RECT_F copyBtnR = makeRectF(btnRight - btnW, btnTop, btnRight, btnTop + btnH);
                const float copyBtnRRad = apple::concentricRadius(
                    cardRadius, btnPad, std::round(apple::kMinControlRadiusDp * s));

                VisualItem card{};
                card.kind = VisualItem::Kind::CodeBlockCard;
                card.rect = makeRectF(blockLeft, y, blockLeft + blockW, y + cardH);
                card.radius = cardRadius;
                card.label = b.codeLangDisplay;
                card.headerBottomY = y + hdrH;
                card.copyBtnRect = copyBtnR;
                card.copyBtnRadius = copyBtnRRad;
                card.blockIndex = i;
                visuals.push_back(std::move(card));

                copyButtons.push_back({copyBtnR, i, b.rawCodeCopyText});

                visuals.push_back(VisualItem::make(VisualItem::Kind::TextBoxRef,
                    makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height), 0.0f, b.textBoxIndex));

                y += cardH + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                break;
            }

            case BlockKind::MathBlock: {
                const float padX = std::round(8.0f * s);
                const float padY = std::round(8.0f * s);
                const float innerW = std::max(60.0f * s, blockW - padX * 2.0f);
                const float rawW = b.mathBox ? std::max(1.0f, b.mathBox->width) : 1.0f;
                const float rawH = b.mathBox ? std::max(bodyLineSpacing, b.mathBox->height()) : bodyLineSpacing;
                const float rawA = b.mathBox ? b.mathBox->ascent : bodyLineBaseline;
                // Smoothly scale down super-wide equations so they never clip outside the viewport
                const float mathScale = (rawW > innerW) ? std::max(0.45f, innerW / rawW) : 1.0f;
                const float scaledW = rawW * mathScale;
                const float scaledH = rawH * mathScale;
                const float cardH = std::max(bodyLineSpacing + padY * 2.0f, scaledH + padY * 2.0f);

                emitListMarker(b, markerAnchorX, y + padY, bodyLineBaseline, bodyLineSpacing);

                VisualItem card{};
                card.kind = VisualItem::Kind::MathBlockCard;
                card.rect = makeRectF(blockLeft, y, blockLeft + blockW, y + cardH);
                card.radius = std::round(6.0f * s);
                card.textBoxIndex = b.textBoxIndex;
                card.blockIndex = i;
                card.mathBox = b.mathBox;
                card.mathScale = mathScale;
                card.mathOriginX = blockLeft + padX + (innerW - scaledW) * 0.5f;
                card.mathBaselineY = y + (cardH - scaledH) * 0.5f + rawA * mathScale;
                visuals.push_back(std::move(card));

                auto& tb = textBoxes[b.textBoxIndex];
                tb.x = card.rect.left;
                tb.y = card.rect.top;
                tb.width = blockW;
                tb.height = cardH;
                tb.hasHitRect = true;
                tb.hitRect = card.rect;

                y += cardH + (isLastInInnerQuote ? 0.0f : std::round(8.0f * s));
                break;
            }

            case BlockKind::MindmapBlock: {
                if (b.mindmapIndex >= mindmapStates.size()) break;
                auto& st = mindmapStates[b.mindmapIndex];
                st.blockIndex = i;
                ensureMindmapLayout(b, st, s);

                const float cardRadius = currentContainerRadius();
                const float btnPad = std::round(apple::kCodeHeaderPadDp * s);
                const float hdrH = std::round(34.0f * s);
                const float natH = st.layout.height() + 56.0f * s;
                const float canvasH = std::clamp(std::round(natH), std::round(240.0f * s), std::round(440.0f * s));
                const float cardH = hdrH + canvasH;

                emitListMarker(b, markerAnchorX, y + std::round(6.0f * s), bodyLineBaseline, bodyLineSpacing);

                st.cardRect = makeRectF(blockLeft, y, blockLeft + blockW, y + cardH);
                st.headerRect = makeRectF(blockLeft, y, blockLeft + blockW, y + hdrH);
                st.canvasRect = makeRectF(blockLeft + 1.0f, y + hdrH, blockLeft + blockW - 1.0f, y + cardH - 1.0f);
                st.cardRadius = cardRadius;
                st.btnRadius = apple::concentricRadius(
                    cardRadius, btnPad, std::round(apple::kMinControlRadiusDp * s));

                // Right-to-left responsive toolbar layout inside header strip
                const float btnH = std::max(std::round(18.0f * s), hdrH - btnPad * 2.0f);
                const float btnTop = y + btnPad;
                const float btnGap = std::round(4.0f * s);
                const float minTitleReserve = blockLeft + std::round(96.0f * s);
                float curRight = blockLeft + blockW - btnPad;

                auto placeBtn = [&](float w) -> D2D1_RECT_F {
                    if (curRight - w < minTitleReserve) return makeRectF(0, 0, 0, 0);
                    D2D1_RECT_F r = makeRectF(curRight - w, btnTop, curRight, btnTop + btnH);
                    curRight = r.left - btnGap;
                    return r;
                };

                st.toolbar = {};
                st.toolbar.fitBtnRect = placeBtn(std::round((englishUi ? 38.0f : 44.0f) * s));
                st.toolbar.zoomInBtnRect = placeBtn(std::round(24.0f * s));
                st.toolbar.zoomPctRect = placeBtn(std::round(40.0f * s));
                st.toolbar.zoomOutBtnRect = placeBtn(std::round(24.0f * s));
                curRight -= std::round(3.0f * s);
                st.toolbar.layoutBtnRect = placeBtn(std::round((englishUi ? 76.0f : 68.0f) * s));

                if (!st.userModifiedView) {
                    fitMindmapToCanvas(b.mindmapIndex, s);
                }

                VisualItem card{};
                card.kind = VisualItem::Kind::MindmapCard;
                card.rect = st.cardRect;
                card.radius = cardRadius;
                card.textBoxIndex = b.textBoxIndex;
                card.blockIndex = i;
                card.mindmapIndex = b.mindmapIndex;
                card.headerBottomY = y + hdrH;
                visuals.push_back(std::move(card));

                auto& tb = textBoxes[b.textBoxIndex];
                tb.x = st.cardRect.left;
                tb.y = st.cardRect.top;
                tb.width = blockW;
                tb.height = cardH;
                tb.hasHitRect = false;

                y += cardH + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                break;
            }

            case BlockKind::FlowchartBlock: {
                if (b.flowchartIndex >= flowchartStates.size()) break;
                auto& st = flowchartStates[b.flowchartIndex];
                st.blockIndex = i;
                ensureFlowchartLayout(b, st, s);

                const float cardRadius = currentContainerRadius();
                const float btnPad = std::round(apple::kCodeHeaderPadDp * s);
                const float hdrH = std::round(34.0f * s);
                const float natH = st.layout.height() + 56.0f * s;
                const float canvasH = std::clamp(std::round(natH), std::round(210.0f * s), std::round(440.0f * s));
                const float cardH = hdrH + canvasH;

                emitListMarker(b, markerAnchorX, y + std::round(6.0f * s), bodyLineBaseline, bodyLineSpacing);

                st.cardRect = makeRectF(blockLeft, y, blockLeft + blockW, y + cardH);
                st.headerRect = makeRectF(blockLeft, y, blockLeft + blockW, y + hdrH);
                st.canvasRect = makeRectF(blockLeft + 1.0f, y + hdrH, blockLeft + blockW - 1.0f, y + cardH - 1.0f);
                st.cardRadius = cardRadius;
                st.btnRadius = apple::concentricRadius(
                    cardRadius, btnPad, std::round(apple::kMinControlRadiusDp * s));

                const float btnH = std::max(std::round(18.0f * s), hdrH - btnPad * 2.0f);
                const float btnTop = y + btnPad;
                const float btnGap = std::round(4.0f * s);
                const float minTitleReserve = blockLeft + std::round(96.0f * s);
                float curRight = blockLeft + blockW - btnPad;
                auto placeBtn = [&](float w) -> D2D1_RECT_F {
                    if (curRight - w < minTitleReserve) return makeRectF(0, 0, 0, 0);
                    D2D1_RECT_F r = makeRectF(curRight - w, btnTop, curRight, btnTop + btnH);
                    curRight = r.left - btnGap;
                    return r;
                };

                st.toolbar = {};
                st.toolbar.fitBtnRect = placeBtn(std::round((englishUi ? 38.0f : 44.0f) * s));
                st.toolbar.zoomInBtnRect = placeBtn(std::round(24.0f * s));
                st.toolbar.zoomPctRect = placeBtn(std::round(40.0f * s));
                st.toolbar.zoomOutBtnRect = placeBtn(std::round(24.0f * s));

                if (!st.userModifiedView) {
                    fitFlowchartToCanvas(b.flowchartIndex, s);
                }

                VisualItem card{};
                card.kind = VisualItem::Kind::FlowchartCard;
                card.rect = st.cardRect;
                card.radius = cardRadius;
                card.textBoxIndex = b.textBoxIndex;
                card.blockIndex = i;
                card.flowchartIndex = b.flowchartIndex;
                card.headerBottomY = y + hdrH;
                visuals.push_back(std::move(card));

                auto& tb = textBoxes[b.textBoxIndex];
                tb.x = st.cardRect.left;
                tb.y = st.cardRect.top;
                tb.width = blockW;
                tb.height = cardH;
                tb.hasHitRect = false;

                y += cardH + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                break;
            }

            case BlockKind::Hr: {
                y += std::round(8.0f * s);
                const float hh = std::max(1.0f, std::round(1.5f * s));
                visuals.push_back(VisualItem::make(VisualItem::Kind::HrLine,
                    makeRectF(blockLeft, y, blockLeft + blockW, y + hh), hh * 0.5f, 0));
                y += isLastInInnerQuote ? std::round(4.0f * s) : std::round(16.0f * s);
                break;
            }

            case BlockKind::BlankSpacer: {
                if (b.blankLines > 0) {
                    y += static_cast<float>(b.blankLines) * bodyLineSpacing;
                }
                break;
            }

            case BlockKind::Table: {
                if (b.tableRows.empty() || b.tableCols <= 0) break;
                const int cols = b.tableCols;
                const float cellPadX = std::round(11.0f * s);
                const float cellPadY = std::round(7.0f * s);

                emitListMarker(b, markerAnchorX, y + cellPadY, bodyLineBaseline, bodyLineSpacing);

                // Balanced column width allocation: respects min content floors and dampens extreme single-column dominance
                std::vector<float> colW(static_cast<size_t>(cols), blockW / cols);
                float sumIdeal = 0.0f;
                float sumMin = 0.0f;
                for (int c = 0; c < cols; ++c) {
                    sumIdeal += b.tableColIdeal[static_cast<size_t>(c)];
                    sumMin += b.tableColMin[static_cast<size_t>(c)];
                }

                if (sumIdeal > 1.0f) {
                    if (sumIdeal <= blockW) {
                        // Everything fits comfortably: distribute extra space mildly proportionally
                        const float extra = blockW - sumIdeal;
                        for (int c = 0; c < cols; ++c) {
                            const float share = b.tableColIdeal[static_cast<size_t>(c)] / sumIdeal;
                            colW[static_cast<size_t>(c)] = b.tableColIdeal[static_cast<size_t>(c)] + extra * share;
                        }
                    } else if (sumMin < blockW) {
                        // Distribute remaining width above min floor proportionally to sqrt-dampened excess
                        const float availExtra = blockW - sumMin;
                        std::vector<float> weights(static_cast<size_t>(cols), 0.0f);
                        float totalWeight = 0.0f;
                        for (int c = 0; c < cols; ++c) {
                            const float excess = std::max(0.0f, b.tableColIdeal[static_cast<size_t>(c)] - b.tableColMin[static_cast<size_t>(c)]);
                            weights[static_cast<size_t>(c)] = std::pow(excess, 0.72f);
                            totalWeight += weights[static_cast<size_t>(c)];
                        }
                        for (int c = 0; c < cols; ++c) {
                            const float add = (totalWeight > 0.01f) ? (availExtra * weights[static_cast<size_t>(c)] / totalWeight) : (availExtra / cols);
                            colW[static_cast<size_t>(c)] = b.tableColMin[static_cast<size_t>(c)] + add;
                        }
                    } else {
                        // Very narrow viewport or many columns: proportional shrink with safe positive floor
                        const float scaleDown = blockW / sumMin;
                        for (int c = 0; c < cols; ++c) {
                            colW[static_cast<size_t>(c)] = std::max(24.0f * s, b.tableColMin[static_cast<size_t>(c)] * scaleDown);
                        }
                        float total = 0.0f;
                        for (float w : colW) total += w;
                        if (total > 0.0f) {
                            const float norm = blockW / total;
                            for (float& w : colW) w *= norm;
                        }
                    }
                }

                // Pixel-snap column boundaries so dividers and cell fills align with zero subpixel gaps
                std::vector<float> colXs;
                colXs.reserve(static_cast<size_t>(cols) + 1);
                const float tableLeft = std::round(blockLeft);
                const float tableRight = std::round(blockLeft + blockW);
                float cx = tableLeft;
                colXs.push_back(cx);
                for (int c = 0; c < cols; ++c) {
                    cx = (c + 1 == cols) ? tableRight : std::round(cx + colW[static_cast<size_t>(c)]);
                    colXs.push_back(cx);
                }

                const float tableTop = std::round(y);
                float ry = tableTop;
                float headerBottomY = tableTop;
                std::vector<float> rowYs;
                rowYs.reserve(b.tableRows.size() + 1);
                rowYs.push_back(ry);

                const size_t frameIdx = visuals.size();
                visuals.push_back(VisualItem{});

                for (const auto& row : b.tableRows) {
                    float rowH = bodyLineSpacing + cellPadY * 2.0f;
                    for (int c = 0; c < cols && c < static_cast<int>(row.cellBoxIndices.size()); ++c) {
                        const size_t tbIdx = row.cellBoxIndices[static_cast<size_t>(c)];
                        auto& tb = textBoxes[tbIdx];
                        const float actualColW = std::max(12.0f, colXs[static_cast<size_t>(c) + 1] - colXs[static_cast<size_t>(c)]);
                        const float effPadX = std::min(cellPadX, actualColW * 0.2f);
                        const float innerW = std::max(8.0f, actualColW - effPadX * 2.0f);
                        tb.x = colXs[static_cast<size_t>(c)] + effPadX;
                        tb.y = ry + cellPadY;
                        tb.reflowWidth(innerW);
                        rowH = std::max(rowH, std::ceil(tb.height + cellPadY * 2.0f));
                    }

                    const float nextRy = std::round(ry + rowH);
                    const float snappedRowH = nextRy - ry;
                    for (int c = 0; c < cols && c < static_cast<int>(row.cellBoxIndices.size()); ++c) {
                        const size_t tbIdx = row.cellBoxIndices[static_cast<size_t>(c)];
                        auto& tb = textBoxes[tbIdx];
                        const float availH = snappedRowH - cellPadY * 2.0f;
                        if (tb.height < availH - 1.0f) {
                            tb.y = ry + cellPadY + (availH - tb.height) * 0.5f;
                        }
                        const float cellL = colXs[static_cast<size_t>(c)];
                        const float cellR = colXs[static_cast<size_t>(c) + 1];
                        tb.hasClipRect = true;
                        tb.clipRect = makeRectF(cellL + 1.0f, ry + 1.0f, std::max(cellL + 2.0f, cellR - 1.0f), std::max(ry + 2.0f, nextRy - 1.0f));
                        tb.hasHitRect = true;
                        tb.hitRect = makeRectF(cellL, ry, cellR, nextRy);

                        visuals.push_back(VisualItem::make(VisualItem::Kind::TextBoxRef,
                            makeRectF(cellL, ry, cellR, nextRy), 0.0f, tbIdx));
                    }

                    ry = nextRy;
                    rowYs.push_back(ry);
                    if (row.isHeader) headerBottomY = ry;
                }

                VisualItem frame{};
                frame.kind = VisualItem::Kind::TableFrame;
                frame.rect = makeRectF(tableLeft, tableTop, tableRight, ry);
                frame.radius = currentContainerRadius();
                frame.headerBottomY = headerBottomY;
                frame.colXs = std::move(colXs);
                frame.rowYs = std::move(rowYs);
                visuals[frameIdx] = std::move(frame);

                y = ry + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                break;
            }
            }
        }

        // Close any still-open blockquote cards cleanly
        closeQuotesDownTo(0);

        contentHeightPx = std::max(static_cast<float>(viewHeightPx), y + padBottom);
        const float maxS = maxScrollPx();
        scrollYPx = std::clamp(scrollYPx, 0.0f, maxS);
        if (smoothActive) {
            smoothCurrentY = std::clamp(smoothCurrentY, 0.0, static_cast<double>(maxS));
            smoothTargetY = std::clamp(smoothTargetY, 0.0, static_cast<double>(maxS));
        }
    }

    void updateScrollBar(bool userActivity = false) {
        if (!hwnd) return;
        const int totalPx = static_cast<int>(std::ceil(contentHeightPx));
        const int pagePx = std::max(1, viewHeightPx);
        const int posPx = std::clamp(static_cast<int>(std::lround(scrollYPx)), 0, std::max(0, totalPx - pagePx));
        const int maxVal = std::max(0, totalPx - 1);
        const bool changed = (maxVal != lastSbMax || pagePx != lastSbPage || posPx != lastSbPos);
        lastSbMax = maxVal;
        lastSbPage = pagePx;
        lastSbPos = posPx;
        // Native Win32 WS_VSCROLL is intentionally omitted; parent renders the per-pane frameless overlay scrollbar.
        if ((changed || userActivity) && scrollMetricsCallback) {
            scrollMetricsCallback(userActivity);
        }
    }

    // 同步客户端尺寸、重排布局与垂直滚动条；若滚动条显隐导致客户区宽度变化则执行二次重排确保贴合
    void syncLayoutAndScrollBar() {
        if (!hwnd || inLayoutSync || deferLayoutSync) return;
        inLayoutSync = true;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w1 = std::max(1, static_cast<int>(rc.right - rc.left));
        const int h1 = std::max(1, static_cast<int>(rc.bottom - rc.top));
        if (blocksDirty || reflowDirty || w1 != layoutWidthPx || h1 != viewHeightPx) {
            reflowForWidth(w1, h1);
            updateScrollBar();
            RECT rc2{};
            GetClientRect(hwnd, &rc2);
            const int w2 = std::max(1, static_cast<int>(rc2.right - rc2.left));
            const int h2 = std::max(1, static_cast<int>(rc2.bottom - rc2.top));
            if (w2 != w1 || h2 != h1) {
                reflowForWidth(w2, h2);
                updateScrollBar();
            }
        }
        inLayoutSync = false;
    }

    void setScrollYPx(float nextY, bool notify) {
        const float clamped = std::clamp(nextY, 0.0f, maxScrollPx());
        const int prevPixel = static_cast<int>(std::lround(scrollYPx));
        const int nextPixel = static_cast<int>(std::lround(clamped));
        scrollYPx = clamped;
        if (nextPixel == prevPixel) return;
        backbufferValid = false;
        updateScrollBar(notify && !suppressScrollCb);
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        if (notify && !suppressScrollCb && scrollCallback) {
            scrollCallback();
        }
    }

    float wheelStepPx() const {
        UINT wheelLines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &wheelLines, 0);
        if (wheelLines == WHEEL_PAGESCROLL) {
            return std::max(48.0f, static_cast<float>(viewHeightPx) * 0.85f);
        }
        const float linePx = std::clamp(baseFontPt, 9, 22) * (currentDpi() / 72.0f) * 1.55f;
        return std::max(24.0f, linePx * static_cast<float>(std::max(1u, wheelLines)));
    }

    void cancelSmoothScroll() noexcept {
        if (smoothActive) {
            smoothActive = false;
            smoothFast = false;
            if (hwnd) KillTimer(hwnd, kSmoothTimerId);
        }
        smoothCurrentY = static_cast<double>(scrollYPx);
        smoothTargetY = smoothCurrentY;
    }

    // 启动或更新垂直平滑滚动目标（窗口隐藏时直接跳转，避免无效定时器开销）
    void smoothScrollTo(double targetY, bool fastResponse, bool notify) {
        const double maxS = static_cast<double>(maxScrollPx());
        const double clamped = std::clamp(targetY, 0.0, maxS);
        if (!hwnd || !IsWindowVisible(hwnd)) {
            cancelSmoothScroll();
            setScrollYPx(static_cast<float>(clamped), notify);
            return;
        }
        if (!smoothActive) {
            smoothCurrentY = static_cast<double>(scrollYPx);
        }
        smoothTargetY = clamped;
        smoothFast = fastResponse;
        smoothNotify = notify;
        if (std::abs(smoothTargetY - smoothCurrentY) < 0.5) {
            cancelSmoothScroll();
            setScrollYPx(static_cast<float>(clamped), notify);
            return;
        }
        if (!smoothActive) {
            smoothActive = true;
            QueryPerformanceCounter(&smoothLastTick);
            SetTimer(hwnd, kSmoothTimerId, frameIntervalMs(), nullptr);
        }
    }

    void smoothScrollBy(double deltaY, bool touchpadLike) {
        if (std::abs(deltaY) < 0.01) return;
        if (!smoothActive) {
            smoothCurrentY = static_cast<double>(scrollYPx);
            smoothTargetY = smoothCurrentY;
        } else {
            const double remaining = smoothTargetY - smoothCurrentY;
            if ((remaining > 2.0 && deltaY < 0.0) || (remaining < -2.0 && deltaY > 0.0)) {
                smoothTargetY = smoothCurrentY;
            }
        }
        smoothScrollTo(smoothTargetY + deltaY, touchpadLike, true);
    }

    // 平滑滚动定时器步进：按 QPC 真实帧间隔执行指数阻尼插值，触控板与滚轮使用不同阻尼系数
    void stepSmoothScroll() {
        if (!smoothActive) {
            if (hwnd) KillTimer(hwnd, kSmoothTimerId);
            return;
        }
        const double maxS = static_cast<double>(maxScrollPx());
        smoothTargetY = std::clamp(smoothTargetY, 0.0, maxS);

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        double dt = 0.016;
        if (qpcFreq.QuadPart > 0 && smoothLastTick.QuadPart > 0) {
            dt = static_cast<double>(now.QuadPart - smoothLastTick.QuadPart) /
                 static_cast<double>(qpcFreq.QuadPart);
            dt = std::clamp(dt, 0.001, 0.050);
        }
        smoothLastTick = now;

        const double diff = smoothTargetY - smoothCurrentY;
        const bool notify = smoothNotify;
        if (std::abs(diff) <= 0.6) {
            smoothCurrentY = smoothTargetY;
            smoothActive = false;
            smoothFast = false;
            if (hwnd) KillTimer(hwnd, kSmoothTimerId);
            setScrollYPx(static_cast<float>(smoothTargetY), notify);
            if (hwnd) UpdateWindow(hwnd);
            return;
        }

        const double lambda = smoothFast ? 44.0 : 25.0;
        const double alpha = 1.0 - std::exp(-lambda * dt);
        double step = diff * alpha;
        const double minStep = std::min(std::abs(diff), 0.75 * (dt * 60.0));
        if (std::abs(step) < minStep) {
            step = (diff > 0.0) ? minStep : -minStep;
        }
        smoothCurrentY = std::clamp(smoothCurrentY + step, 0.0, maxS);

        if (std::abs(smoothTargetY - smoothCurrentY) <= 0.5) {
            smoothCurrentY = smoothTargetY;
            smoothActive = false;
            smoothFast = false;
            if (hwnd) KillTimer(hwnd, kSmoothTimerId);
            setScrollYPx(static_cast<float>(smoothTargetY), notify);
        } else {
            setScrollYPx(static_cast<float>(smoothCurrentY), notify);
        }
        if (hwnd) UpdateWindow(hwnd);
    }

    int hitTestCopyButton(float xPx, float yPx) const {
        for (const auto& btn : copyButtons) {
            if (ptInRectF(btn.rect, xPx, yPx)) {
                return static_cast<int>(btn.blockIndex);
            }
        }
        return -1;
    }

    bool hasSelection() const {
        return selAnchor.box >= 0 && selFocus.box >= 0 && !posEqual(selAnchor, selFocus);
    }

    std::pair<TextPos, TextPos> orderedSelection() const {
        if (posLess(selAnchor, selFocus)) return {selAnchor, selFocus};
        return {selFocus, selAnchor};
    }

    // 文档坐标命中测试：优先匹配带显式热区的表格单元格/公式卡，再按最近文本盒反查字符偏移与链接地址
    TextPos hitTestDoc(float xPx, float yPx, std::wstring* outHref = nullptr) const {
        if (outHref) outHref->clear();
        if (textBoxes.empty()) return {};

        int bestIdx = -1;
        // 1. Exact full-cell / math-card hit-test first (prevents short table cells jumping to taller neighbors!)
        for (size_t i = 0; i < textBoxes.size(); ++i) {
            const auto& tb = textBoxes[i];
            if (tb.hasHitRect && ptInRectF(tb.hitRect, xPx, yPx)) {
                bestIdx = static_cast<int>(i);
                break;
            }
        }

        // 2. Nearest box fallback
        if (bestIdx < 0) {
            float bestDist = std::numeric_limits<float>::max();
            for (size_t i = 0; i < textBoxes.size(); ++i) {
                const auto& tb = textBoxes[i];
                if (!tb.layout && !tb.isMathBlock) continue;
                const D2D1_RECT_F r = tb.hasHitRect
                    ? tb.hitRect
                    : makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height);
                const float dx = (xPx < r.left) ? (r.left - xPx) : (xPx > r.right ? xPx - r.right : 0.0f);
                const float dy = (yPx < r.top) ? (r.top - yPx) : (yPx > r.bottom ? yPx - r.bottom : 0.0f);
                const float dist = dy * 1000.0f + dx;
                if (dist < bestDist) {
                    bestDist = dist;
                    bestIdx = static_cast<int>(i);
                    if (dist == 0.0f) break;
                }
            }
        }
        if (bestIdx < 0) return {};

        const auto& tb = textBoxes[static_cast<size_t>(bestIdx)];
        if (tb.isMathBlock || !tb.layout) {
            const float midX = tb.x + tb.width * 0.5f;
            return {bestIdx, (xPx >= midX) ? static_cast<uint32_t>(tb.displayText.size()) : 0u};
        }

        BOOL isTrailing = FALSE;
        BOOL isInside = FALSE;
        DWRITE_HIT_TEST_METRICS htm{};
        if (SUCCEEDED(tb.layout->HitTestPoint(xPx - tb.x, yPx - tb.y, &isTrailing, &isInside, &htm))) {
            uint32_t pos = htm.textPosition + (isTrailing ? htm.length : 0u);
            pos = std::min(pos, static_cast<uint32_t>(tb.displayText.size()));
            if (outHref && isInside) {
                for (const auto& lk : tb.links) {
                    if (htm.textPosition >= lk.start && htm.textPosition < lk.start + lk.length) {
                        *outHref = lk.href;
                        break;
                    }
                }
            }
            return {bestIdx, pos};
        }
        return {bestIdx, 0};
    }

    // 将当前跨块选区提取并写入系统剪贴板（表格同行以 Tab 分隔，块间以空行分隔，内联对象还原为源码）
    void copySelectionToClipboard() const {
        if (!hasSelection() || !hwnd) return;
        const auto [start, end] = orderedSelection();
        std::wstring result;
        for (int i = start.box; i <= end.box && i < static_cast<int>(textBoxes.size()); ++i) {
            const auto& tb = textBoxes[static_cast<size_t>(i)];
            const uint32_t from = (i == start.box) ? start.pos : 0u;
            const uint32_t to = (i == end.box) ? end.pos : static_cast<uint32_t>(tb.displayText.size());
            result += tb.extractRange(from, to);
            if (i < end.box) {
                if (tb.sameRowNext) {
                    result += L"\t";
                } else if (tb.isTableRowEnd && i + 1 < static_cast<int>(textBoxes.size()) &&
                           textBoxes[static_cast<size_t>(i + 1)].isTableCell) {
                    result += L"\r\n";
                } else {
                    result += L"\r\n\r\n";
                }
            }
        }
        copyTextToClipboard(hwnd, result);
    }

    // 绘制单个文本盒内的选中背景高亮（通过 DirectWrite HitTestTextRange 获取精确逐行矩形）
    void drawSelectionForBox(size_t boxIdx, const LaidOutTextBox& tb, float s) {
        if (!hasSelection() || !tb.layout) return;
        const auto [start, end] = orderedSelection();
        const int idx = static_cast<int>(boxIdx);
        if (idx < start.box || idx > end.box) return;

        const uint32_t from = (idx == start.box) ? start.pos : 0u;
        const uint32_t to = (idx == end.box) ? end.pos : static_cast<uint32_t>(tb.displayText.size());
        if (to <= from) return;

        UINT32 count = 0;
        tb.layout->HitTestTextRange(from, to - from, tb.x, tb.y, nullptr, 0, &count);
        if (count == 0) return;
        std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
        if (FAILED(tb.layout->HitTestTextRange(from, to - from, tb.x, tb.y, metrics.data(), count, &count))) return;

        brush->SetColor(toD2dColor(palette.selectionBg, 0.92f));
        for (UINT32 k = 0; k < count; ++k) {
            const auto& m = metrics[k];
            fillContinuousRect(d2dFactory.get(), dcTarget.get(), brush.get(),
                m.left, m.top + s, m.left + m.width, m.top + m.height - s, 3.5f * s);
        }
    }

    void drawSelectionPillOverlay(size_t boxIdx, const LaidOutTextBox& tb) {
        if (!hasSelection() || !tb.layout || tb.inlineReplacements.empty()) return;
        const auto [start, end] = orderedSelection();
        const int idx = static_cast<int>(boxIdx);
        if (idx < start.box || idx > end.box) return;

        const uint32_t from = (idx == start.box) ? start.pos : 0u;
        const uint32_t to = (idx == end.box) ? end.pos : static_cast<uint32_t>(tb.displayText.size());
        if (to <= from) return;

        brush->SetColor(toD2dColor(palette.primary, palette.dark ? 0.30f : 0.24f));
        for (const auto& rep : tb.inlineReplacements) {
            if (rep.pos < from || rep.pos >= to) continue;
            UINT32 count = 0;
            tb.layout->HitTestTextRange(rep.pos, 1, tb.x, tb.y, nullptr, 0, &count);
            if (count == 0) continue;
            std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
            if (FAILED(tb.layout->HitTestTextRange(rep.pos, 1, tb.x, tb.y, metrics.data(), count, &count))) continue;
            for (UINT32 k = 0; k < count; ++k) {
                const auto& m = metrics[k];
                fillContinuousRect(d2dFactory.get(), dcTarget.get(), brush.get(),
                    m.left + rep.marginX, m.top, m.left + m.width - rep.marginX, m.top + m.height, rep.radius);
            }
        }
    }

    // 为无法放入单个原子胶囊的超长/跨行内联代码片段逐行绘制圆角背景胶囊与描边
    void drawWrappedCodeSpans(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, const LaidOutTextBox& tb, float s) {
        if (tb.wrappedCodeSpans.empty() || !tb.layout || !rt || !br) return;
        const D2D1_COLOR_F pillBg = toD2dColor(palette.codeSurface);
        const D2D1_COLOR_F pillBorder = toD2dColor(palette.outlineVariant, palette.dark ? 0.45f : 0.58f);
        const float borderW = std::max(1.0f, std::round(0.85f * s));
        const float half = borderW * 0.5f;

        for (const auto& sp : tb.wrappedCodeSpans) {
            UINT32 count = 0;
            tb.layout->HitTestTextRange(sp.start, sp.length, tb.x, tb.y, nullptr, 0, &count);
            if (count == 0) continue;
            std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
            if (FAILED(tb.layout->HitTestTextRange(sp.start, sp.length, tb.x, tb.y, metrics.data(), count, &count))) continue;

            for (UINT32 k = 0; k < count; ++k) {
                const auto& m = metrics[k];
                const float midY = m.top + m.height * 0.5f;
                const float top = std::round(midY - sp.pillHeight * 0.5f);
                const float bot = std::round(midY + sp.pillHeight * 0.5f);
                const float left = std::round(m.left - 2.5f * s);
                const float right = std::round(m.left + m.width + 2.5f * s);
                br->SetColor(pillBg);
                fillContinuousRect(d2dFactory.get(), rt, br,
                    left, top, right, bot, sp.pillRadius);
                br->SetColor(pillBorder);
                drawContinuousRect(d2dFactory.get(), rt, br,
                    left + half, top + half, right - half, bot - half,
                    std::max(0.5f, sp.pillRadius - half), borderW);
            }
        }
    }

    // 绘制思维导图/流程图背景点阵网格：屏幕渲染使用平铺位图画刷单次 FillRectangle，
    // 消除每帧数百次软件 FillEllipse 开销；导出矢量 PDF 时保留原生矢量圆点绘制。
    void drawDotGrid(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                     const D2D1_RECT_F& canvasRect, float panX, float panY, float zoom, float s, bool forPrint) {
        float worldStep = 28.0f * s;
        while (worldStep * zoom < 14.0f * s) worldStep *= 2.0f;
        const float screenStep = worldStep * zoom;
        if (screenStep < 10.0f) return;

        const float ox = std::fmod(panX, screenStep);
        const float oy = std::fmod(panY, screenStep);
        const float startX = canvasRect.left + (ox < 0.0f ? ox + screenStep : ox);
        const float startY = canvasRect.top + (oy < 0.0f ? oy + screenStep : oy);
        const float dotR = std::clamp(1.05f * s, 0.9f, 1.8f);
        const float dotAlphaF = palette.dark ? 0.12f : 0.14f;

        if (!forPrint && rt == dcTarget.get()) {
            const int stepPx = std::clamp(static_cast<int>(std::lround(screenStep)), 10, 128);
            const BYTE alphaByte = static_cast<BYTE>(std::lround(dotAlphaF * 255.0f));
            if (!dotGridBrush || cachedDotStepPx != stepPx || std::abs(cachedDotRadius - dotR) > 0.05f ||
                cachedDotColor != palette.onSurfaceVariant || cachedDotAlpha != alphaByte) {
                dotGridBrush.reset();
                std::vector<uint32_t> pixels(static_cast<size_t>(stepPx) * static_cast<size_t>(stepPx), 0u);
                const float rCol = GetRValue(palette.onSurfaceVariant) / 255.0f;
                const float gCol = GetGValue(palette.onSurfaceVariant) / 255.0f;
                const float bCol = GetBValue(palette.onSurfaceVariant) / 255.0f;
                const float cx = stepPx * 0.5f;
                const float cy = stepPx * 0.5f;
                const int pad = static_cast<int>(std::ceil(dotR + 1.5f));
                const int y0 = std::max(0, static_cast<int>(std::floor(cy - pad)));
                const int y1 = std::min(stepPx - 1, static_cast<int>(std::ceil(cy + pad)));
                const int x0 = std::max(0, static_cast<int>(std::floor(cx - pad)));
                const int x1 = std::min(stepPx - 1, static_cast<int>(std::ceil(cx + pad)));
                for (int py = y0; py <= y1; ++py) {
                    const float dy = (py + 0.5f) - cy;
                    for (int px = x0; px <= x1; ++px) {
                        const float dx = (px + 0.5f) - cx;
                        const float dist = std::sqrt(dx * dx + dy * dy);
                        const float cov = std::clamp(dotR + 0.5f - dist, 0.0f, 1.0f);
                        if (cov <= 0.0f) continue;
                        const float a = dotAlphaF * cov;
                        const uint32_t ua = static_cast<uint32_t>(std::lround(a * 255.0f));
                        const uint32_t ur = static_cast<uint32_t>(std::lround(rCol * a * 255.0f));
                        const uint32_t ug = static_cast<uint32_t>(std::lround(gCol * a * 255.0f));
                        const uint32_t ub = static_cast<uint32_t>(std::lround(bCol * a * 255.0f));
                        pixels[static_cast<size_t>(py) * static_cast<size_t>(stepPx) + static_cast<size_t>(px)] =
                            (ua << 24) | (ur << 16) | (ug << 8) | ub;
                    }
                }
                D2D1_BITMAP_PROPERTIES bmpProps{};
                bmpProps.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
                bmpProps.dpiX = 96.0f;
                bmpProps.dpiY = 96.0f;
                ComPtr<ID2D1Bitmap> tileBmp;
                if (SUCCEEDED(rt->CreateBitmap(D2D1_SIZE_U{static_cast<UINT32>(stepPx), static_cast<UINT32>(stepPx)},
                        pixels.data(), static_cast<UINT32>(stepPx * 4), &bmpProps, tileBmp.put())) && tileBmp) {
                    D2D1_BITMAP_BRUSH_PROPERTIES brushProps{};
                    brushProps.extendModeX = D2D1_EXTEND_MODE_WRAP;
                    brushProps.extendModeY = D2D1_EXTEND_MODE_WRAP;
                    brushProps.interpolationMode = D2D1_BITMAP_INTERPOLATION_MODE_LINEAR;
                    if (SUCCEEDED(rt->CreateBitmapBrush(tileBmp.get(), &brushProps, nullptr, dotGridBrush.put()))) {
                        cachedDotStepPx = stepPx;
                        cachedDotRadius = dotR;
                        cachedDotColor = palette.onSurfaceVariant;
                        cachedDotAlpha = alphaByte;
                    }
                }
            }
            if (dotGridBrush) {
                const float tileScale = screenStep / static_cast<float>(stepPx);
                D2D1_MATRIX_3X2_F m = identityMatrix();
                m._11 = tileScale;
                m._22 = tileScale;
                m._31 = startX - screenStep * 0.5f;
                m._32 = startY - screenStep * 0.5f;
                dotGridBrush->SetTransform(&m);
                rt->FillRectangle(&canvasRect, dotGridBrush.get());
                return;
            }
        }

        br->SetColor(toD2dColor(palette.onSurfaceVariant, dotAlphaF));
        for (float gy = startY; gy < canvasRect.bottom; gy += screenStep) {
            for (float gx = startX; gx < canvasRect.right; gx += screenStep) {
                const D2D1_ELLIPSE dot{makePointF(gx, gy), dotR, dotR};
                rt->FillEllipse(&dot, br);
            }
        }
    }

    // 绘制思维导图卡片：含顶栏工具按钮、裁剪画布、点阵背景、相机变换下的贝塞尔连线/节点/折叠徽章与交互提示
    void drawMindmapCard(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                         const VisualItem& item, float s, DrawContext& drawCtx, bool forPrint) {
        if (item.mindmapIndex >= mindmapStates.size() || item.blockIndex >= preparedBlocks.size() || !rt || !br) return;
        auto& st = mindmapStates[item.mindmapIndex];
        const auto& pb = preparedBlocks[item.blockIndex];
        if (pb.kind != BlockKind::MindmapBlock || !pb.mindmap.valid) return;

        ensureMindmapLayout(pb, st, s);
        ensureMindmapGeoms(st, s);
        const bool isActive = !forPrint && (activeMindmapBlock == static_cast<int>(item.blockIndex));
        const bool isCardHovered = !forPrint && (hoveredMindmapIdx == static_cast<int>(item.mindmapIndex));

        const COLORREF canvasBg = blendColor(palette.cardBg, palette.surfaceContainer, palette.dark ? 0.36f : 0.42f);
        const COLORREF headerBg = blendColor(palette.cardBg, palette.codeSurface, palette.dark ? 0.64f : 0.72f);

        // 1. Card background fill
        br->SetColor(toD2dColor(canvasBg));
        fillContinuousRect(d2dFactory.get(), rt, br,
            item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);

        // 2. Top header bar
        if (item.headerBottomY > item.rect.top) {
            br->SetColor(toD2dColor(headerBg));
            fillContinuousRect(d2dFactory.get(), rt, br,
                item.rect.left, item.rect.top, item.rect.right, item.headerBottomY,
                item.radius, true, true, false, false);
            const float divY = std::floor(item.headerBottomY) + 0.5f;
            br->SetColor(toD2dColor(palette.outlineVariant, 0.55f));
            rt->DrawLine(makePointF(item.rect.left, divY), makePointF(item.rect.right, divY),
                br, std::max(1.0f, std::round(1.0f * s)));
        }

        // Title on left of header
        if (codeLangFmt) {
            float titleRight = item.rect.right - 12.0f * s;
            if (!forPrint) {
                if (st.toolbar.layoutBtnRect.right > st.toolbar.layoutBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.layoutBtnRect.left - 8.0f * s);
                } else if (st.toolbar.zoomOutBtnRect.right > st.toolbar.zoomOutBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.zoomOutBtnRect.left - 8.0f * s);
                } else if (st.toolbar.fitBtnRect.right > st.toolbar.fitBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.fitBtnRect.left - 8.0f * s);
                }
            }
            if (titleRight > item.rect.left + 32.0f * s) {
                std::wstring title = englishUi ? L"Mind Map" : L"\u601D\u7EF4\u5BFC\u56FE";
                if (pb.mindmap.isMermaid && (titleRight - item.rect.left) > 165.0f * s) {
                    title += L" \u00B7 Mermaid";
                }
                const D2D1_RECT_F tr = makeRectF(item.rect.left + 12.0f * s, item.rect.top, titleRight, item.headerBottomY);
                br->SetColor(toD2dColor(palette.onSurfaceVariant));
                rt->DrawText(title.c_str(), static_cast<UINT32>(title.size()), codeLangFmt.get(), &tr, br);
            }
        }

        // Header toolbar buttons (screen only)
        if (!forPrint && copyBtnFmt) {
            auto drawHdrBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, int btnId, bool highlighted) {
                if (r.right <= r.left) return;
                const bool hov = (st.hoveredBtn == btnId);
                if (highlighted) {
                    br->SetColor(toD2dColor(palette.primaryContainer, hov ? 1.0f : 0.86f));
                    fillContinuousRect(d2dFactory.get(), rt, br,
                        r.left, r.top, r.right, r.bottom, st.btnRadius);
                } else if (hov) {
                    br->SetColor(toD2dColor(palette.onSurface, palette.dark ? 0.13f : 0.09f));
                    fillContinuousRect(d2dFactory.get(), rt, br,
                        r.left, r.top, r.right, r.bottom, st.btnRadius);
                } else {
                    br->SetColor(toD2dColor(palette.onSurface, palette.dark ? 0.05f : 0.04f));
                    fillContinuousRect(d2dFactory.get(), rt, br,
                        r.left, r.top, r.right, r.bottom, st.btnRadius);
                }
                br->SetColor(toD2dColor(highlighted ? palette.onPrimaryContainer : palette.onSurfaceVariant));
                rt->DrawText(label, static_cast<UINT32>(wcslen(label)), copyBtnFmt.get(), &r, br);
            };

            const bool isBidir = (st.layoutMode == MindmapLayoutMode::Bidirectional);
            const wchar_t* layoutLbl = englishUi
                ? (isBidir ? L"Both Sides" : L"Right Tree")
                : (isBidir ? L"\u5DE6\u53F3\u53D1\u6563" : L"\u5411\u53F3\u6811\u72B6");
            drawHdrBtn(st.toolbar.layoutBtnRect, layoutLbl, 0, isBidir);
            drawHdrBtn(st.toolbar.zoomOutBtnRect, L"\u2212", 1, false);
            drawHdrBtn(st.toolbar.zoomInBtnRect, L"+", 2, false);
            drawHdrBtn(st.toolbar.fitBtnRect, englishUi ? L"Fit" : L"\u9002\u914D", 3, false);

            if (st.toolbar.zoomPctRect.right > st.toolbar.zoomPctRect.left) {
                const int pct = static_cast<int>(std::lround(st.zoom * 100.0f));
                const std::wstring pctStr = std::to_wstring(pct) + L"%";
                br->SetColor(toD2dColor(palette.onSurfaceVariant, 0.88f));
                rt->DrawText(pctStr.c_str(), static_cast<UINT32>(pctStr.size()),
                    copyBtnFmt.get(), &st.toolbar.zoomPctRect, br);
            }
        }

        // 3. Clipped interactive canvas
        if (st.canvasRect.right > st.canvasRect.left + 2.0f && st.canvasRect.bottom > st.canvasRect.top + 2.0f) {
            rt->PushAxisAlignedClip(&st.canvasRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            // Subtle dot grid synced to pan & zoom
            drawDotGrid(rt, br, st.canvasRect, st.panX, st.panY, st.zoom, s, forPrint);

            // Apply camera transform (pan + zoom) composed atop active page/scroll transform
            D2D1_MATRIX_3X2_F savedMat{};
            rt->GetTransform(&savedMat);
            D2D1_MATRIX_3X2_F cam{};
            cam._11 = st.zoom * savedMat._11;
            cam._22 = st.zoom * savedMat._22;
            cam._31 = (st.canvasRect.left + st.panX) * savedMat._11 + savedMat._31;
            cam._32 = (st.canvasRect.top + st.panY) * savedMat._22 + savedMat._32;
            rt->SetTransform(cam);
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

            // 3a. Smooth cubic Bezier edges (使用预缓存路径几何体)
            for (size_t ei = 0; ei < st.layout.edges.size(); ++ei) {
                if (ei >= st.edgeGeoms.size() || !st.edgeGeoms[ei]) continue;
                const auto& edge = st.layout.edges[ei];
                const COLORREF bCol = mindmapBranchColor(edge.branchIndex, palette.dark, palette.primary);
                const float sw = (edge.childDepth == 1 ? 2.4f : (edge.childDepth == 2 ? 1.8f : 1.4f)) * s;
                br->SetColor(toD2dColor(bCol, palette.dark ? 0.78f : 0.72f));
                rt->DrawGeometry(st.edgeGeoms[ei].get(), br, sw);
            }

            // 3b. Nodes (shape geometry + label + hover/active halo)
            for (size_t ni = 0; ni < st.layout.nodes.size(); ++ni) {
                const auto& n = st.layout.nodes[ni];
                ID2D1PathGeometry* cachedGeom = (ni < st.nodeGeoms.size()) ? st.nodeGeoms[ni].get() : nullptr;
                const COLORREF bCol = mindmapBranchColor(n.branchIndex, palette.dark, palette.primary);
                const bool isRoot = (n.depth == 0);
                const bool isPrimary = (n.depth == 1);
                const bool isHovered = !forPrint && (n.id == st.hoveredNodeId);
                const bool isSelectedNode = !forPrint && (n.id == st.activeNodeId);

                COLORREF fillCol = canvasBg;
                COLORREF borderCol = bCol;
                float borderAlpha = 0.55f;
                float borderW = 1.2f * s;
                D2D1_COLOR_F textColor = toD2dColor(palette.onSurface);

                if (isRoot) {
                    fillCol = palette.primary;
                    borderCol = palette.primary;
                    borderAlpha = 1.0f;
                    borderW = 1.6f * s;
                    textColor = toD2dColor(palette.onPrimary);
                } else if (isPrimary) {
                    fillCol = blendColor(canvasBg, bCol, palette.dark ? (isHovered ? 0.30f : 0.22f) : (isHovered ? 0.20f : 0.13f));
                    borderAlpha = isHovered ? 0.96f : 0.78f;
                    borderW = (isHovered ? 1.9f : 1.5f) * s;
                } else {
                    fillCol = blendColor(canvasBg, palette.cardBg, palette.dark ? 0.72f : 0.92f);
                    if (isHovered) {
                        fillCol = blendColor(fillCol, bCol, palette.dark ? 0.18f : 0.10f);
                    }
                    borderAlpha = isHovered ? 0.90f : 0.42f;
                    borderW = (isHovered ? 1.6f : 1.05f) * s;
                }

                const float l = n.x;
                const float t = n.y;
                const float r = n.x + n.width;
                const float b = n.y + n.height;

                // Active clicked focus ring
                if (isSelectedNode) {
                    const float ringOff = 3.0f * s;
                    const float ringR = (n.shape == MindmapNodeShape::Circle || n.shape == MindmapNodeShape::DoubleCircle)
                        ? ((n.height + ringOff * 2.0f) * 0.5f)
                        : std::min((n.height + ringOff * 2.0f) * 0.5f, 12.0f * s);
                    br->SetColor(toD2dColor(isRoot ? palette.primary : bCol, 0.65f));
                    drawContinuousRect(d2dFactory.get(), rt, br,
                        l - ringOff, t - ringOff, r + ringOff, b + ringOff, ringR, 1.8f * s);
                }

                // Draw shape fill & border
                switch (n.shape) {
                case MindmapNodeShape::Hexagon:
                case MindmapNodeShape::Cloud: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        br->SetColor(toD2dColor(borderCol, borderAlpha));
                        rt->DrawGeometry(cachedGeom, br, borderW);
                    }
                    break;
                }
                case MindmapNodeShape::Circle:
                case MindmapNodeShape::DoubleCircle: {
                    const float rad = n.height * 0.5f;
                    const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, rad);
                    br->SetColor(toD2dColor(fillCol));
                    rt->FillRoundedRectangle(&rr, br);
                    br->SetColor(toD2dColor(borderCol, borderAlpha));
                    rt->DrawRoundedRectangle(&rr, br, borderW);
                    if (n.shape == MindmapNodeShape::DoubleCircle) {
                        const float ins = 3.2f * s;
                        const D2D1_ROUNDED_RECT inner = makeRoundedRect(
                            l + ins, t + ins, r - ins, b - ins, std::max(2.0f, rad - ins));
                        br->SetColor(toD2dColor(isRoot ? palette.onPrimary : borderCol, isRoot ? 0.55f : borderAlpha));
                        rt->DrawRoundedRectangle(&inner, br, std::max(1.0f, 1.1f * s));
                    }
                    break;
                }
                case MindmapNodeShape::Rect:
                case MindmapNodeShape::Rounded: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        br->SetColor(toD2dColor(borderCol, borderAlpha));
                        rt->DrawGeometry(cachedGeom, br, borderW);
                    }
                    break;
                }
                case MindmapNodeShape::Auto:
                default: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        if (!isRoot || isHovered) {
                            br->SetColor(toD2dColor(borderCol, borderAlpha));
                            rt->DrawGeometry(cachedGeom, br, borderW);
                        }
                    } else {
                        const float rad = isRoot ? std::min(n.height * 0.5f, 12.0f * s)
                            : (isPrimary ? 9.0f * s : 7.0f * s);
                        br->SetColor(toD2dColor(fillCol));
                        fillContinuousRect(d2dFactory.get(), rt, br, l, t, r, b, rad);
                        if (!isRoot || isHovered) {
                            br->SetColor(toD2dColor(borderCol, borderAlpha));
                            drawContinuousRect(d2dFactory.get(), rt, br, l, t, r, b, rad, borderW);
                        }
                    }
                    // Subtle colored side accent strip on deeper leaf/sub-branch nodes
                    if (n.depth >= 2) {
                        const float barW = 3.0f * s;
                        const float barInset = 4.0f * s;
                        const float bx = (n.side >= 0) ? (l + barInset) : (r - barInset - barW);
                        const D2D1_ROUNDED_RECT bar = makeRoundedRect(
                            bx, t + 5.0f * s, bx + barW, b - 5.0f * s, barW * 0.5f);
                        br->SetColor(toD2dColor(bCol, 0.85f));
                        rt->FillRoundedRectangle(&bar, br);
                    }
                    break;
                }
                }

                // Node text label (centered inside root / explicit geometric shapes; crisp padded leading for cards)
                if (auto it = pb.mindmapNodeLayouts.find(n.id); it != pb.mindmapNodeLayouts.end() && it->second) {
                    const float padX = pb.mindmapNodePadX.count(n.id) ? pb.mindmapNodePadX.at(n.id) : 12.0f * s;
                    const float padY = pb.mindmapNodePadY.count(n.id) ? pb.mindmapNodePadY.at(n.id) : 6.0f * s;
                    float drawX = l + padX;
                    float drawY = t + padY;
                    if (isRoot || n.shape != MindmapNodeShape::Auto) {
                        if (auto tsIt = pb.mindmapNodeTextSizes.find(n.id); tsIt != pb.mindmapNodeTextSizes.end()) {
                            drawX = l + (n.width - tsIt->second.width) * 0.5f;
                            drawY = t + (n.height - tsIt->second.height) * 0.5f;
                        }
                    } else if (n.depth >= 2) {
                        drawX += (n.side >= 0) ? (2.5f * s) : (-2.5f * s);
                    }
                    drawCtx.defaultColor = textColor;
                    it->second->Draw(&drawCtx, textRenderer.get(), drawX, drawY);
                }
            }

            // 3c. Collapse / Expand badges + crisp connecting stem from node outer edge (screen only, or collapsed badge)
            for (const auto& n : st.layout.nodes) {
                if (!n.hasToggle) continue;
                if (forPrint && !n.collapsed) continue;
                const COLORREF bCol = mindmapBranchColor(n.branchIndex, palette.dark, palette.primary);
                const bool hovToggle = !forPrint && (n.id == st.hoveredToggleNodeId);
                const bool hovParent = !forPrint && (n.id == st.hoveredNodeId);

                const float stemStartX = (n.side >= 0) ? (n.x + n.width) : n.x;
                const float stemSw = (n.depth == 0 ? 2.4f : (n.depth == 1 ? 1.8f : 1.4f)) * s;
                br->SetColor(toD2dColor(bCol, palette.dark ? 0.78f : 0.72f));
                rt->DrawLine(
                    makePointF(stemStartX, n.toggleCy),
                    makePointF(n.toggleCx, n.toggleCy),
                    br, stemSw);

                if (n.collapsed) {
                    const std::wstring cnt = std::to_wstring(std::max(1, n.hiddenDescendantCount));
                    const float rY = n.toggleRadius * (hovToggle ? 1.12f : 1.0f);
                    const float rX = (cnt.size() >= 2) ? (rY * 1.42f) : rY;
                    const D2D1_ROUNDED_RECT bgRr = makeRoundedRect(
                        n.toggleCx - rX, n.toggleCy - rY, n.toggleCx + rX, n.toggleCy + rY, rY);
                    br->SetColor(toD2dColor(bCol));
                    rt->FillRoundedRectangle(&bgRr, br);
                    br->SetColor(toD2dColor(canvasBg));
                    rt->DrawRoundedRectangle(&bgRr, br, 1.35f * s);
                    if (mindmapBadgeFmt) {
                        br->SetColor(toD2dColor(contrastTextOn(bCol)));
                        const D2D1_RECT_F tr = makeRectF(
                            n.toggleCx - rX, n.toggleCy - rY, n.toggleCx + rX, n.toggleCy + rY);
                        rt->DrawText(cnt.c_str(), static_cast<UINT32>(cnt.size()),
                            mindmapBadgeFmt.get(), &tr, br);
                    }
                } else {
                    const float alpha = (hovToggle || hovParent) ? 0.96f : 0.62f;
                    const float rad = n.toggleRadius * (hovToggle ? 0.96f : 0.80f);
                    const D2D1_ELLIPSE el{makePointF(n.toggleCx, n.toggleCy), rad, rad};
                    br->SetColor(toD2dColor(hovToggle ? bCol : canvasBg, hovToggle ? 1.0f : 0.95f));
                    rt->FillEllipse(&el, br);
                    br->SetColor(toD2dColor(bCol, alpha));
                    rt->DrawEllipse(&el, br, 1.25f * s);
                    const float halfBar = rad * 0.48f;
                    br->SetColor(toD2dColor(hovToggle ? contrastTextOn(bCol) : bCol, alpha));
                    rt->DrawLine(
                        makePointF(n.toggleCx - halfBar, n.toggleCy),
                        makePointF(n.toggleCx + halfBar, n.toggleCy),
                        br, 1.4f * s);
                }
            }

            rt->SetTextAntialiasMode(forPrint ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
            rt->SetTransform(savedMat);

            // Subtle discoverability hint when hovered or active
            if ((isCardHovered || isActive) && mindmapHintFmt &&
                (st.canvasRect.right - st.canvasRect.left) > 220.0f * s) {
                const wchar_t* hint = isActive
                    ? (englishUi ? L"Drag to pan \u00B7 Wheel to zoom \u00B7 Click node to jump"
                                 : L"\u62D6\u62FD\u5E73\u79FB \u00B7 \u6EDA\u8F6E\u7F29\u653E \u00B7 \u70B9\u51FB\u8282\u70B9\u8DF3\u8F6C\u6E90\u7801")
                    : (englishUi ? L"Click node to jump \u00B7 Ctrl+Wheel to zoom"
                                 : L"\u70B9\u51FB\u8282\u70B9\u8DF3\u8F6C\u6E90\u7801 \u00B7 Ctrl+\u6EDA\u8F6E\u7F29\u653E");
                const float hPad = 8.0f * s;
                const float pillH = 20.0f * s;
                const float pillW = std::min(st.canvasRect.right - st.canvasRect.left - 16.0f * s,
                    std::round((isActive ? 248.0f : 210.0f) * s));
                const D2D1_RECT_F hr = makeRectF(
                    st.canvasRect.left + hPad,
                    st.canvasRect.bottom - pillH - hPad,
                    st.canvasRect.left + hPad + pillW,
                    st.canvasRect.bottom - hPad);
                br->SetColor(toD2dColor(palette.cardBg, palette.dark ? 0.78f : 0.84f));
                fillContinuousRect(d2dFactory.get(), rt, br,
                    hr.left, hr.top, hr.right, hr.bottom, 6.0f * s);
                const D2D1_RECT_F htr = makeRectF(hr.left + 7.0f * s, hr.top, hr.right - 6.0f * s, hr.bottom);
                br->SetColor(toD2dColor(palette.onSurfaceVariant, 0.82f));
                rt->DrawText(hint, static_cast<UINT32>(wcslen(hint)), mindmapHintFmt.get(), &htr, br);
            }

            rt->PopAxisAlignedClip();
        }

        // 4. Outer continuous-corner border (brightens gently when active)
        const float strokeW = std::max(1.0f, std::round((isActive ? 1.35f : 1.0f) * s));
        const float half = strokeW * 0.5f;
        br->SetColor(isActive
            ? toD2dColor(palette.primary, palette.dark ? 0.68f : 0.58f)
            : toD2dColor(palette.outlineVariant, 0.58f));
        drawContinuousRect(d2dFactory.get(), rt, br,
            item.rect.left + half, item.rect.top + half,
            item.rect.right - half, item.rect.bottom - half,
            std::max(0.5f, item.radius - half), strokeW);
    }

    // 绘制流程图卡片：含顶栏缩放控件、点阵背景、子图虚线框、带箭头与标签胶囊的连线及语义配色节点
    void drawFlowchartCard(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                           const VisualItem& item, float s, DrawContext& drawCtx, bool forPrint) {
        if (item.flowchartIndex >= flowchartStates.size() || item.blockIndex >= preparedBlocks.size() || !rt || !br) return;
        auto& st = flowchartStates[item.flowchartIndex];
        const auto& pb = preparedBlocks[item.blockIndex];
        if (pb.kind != BlockKind::FlowchartBlock || !pb.flowchart.valid) return;

        ensureFlowchartLayout(pb, st, s);
        ensureFlowchartGeoms(st, s);
        const bool isActive = !forPrint && (activeMindmapBlock == static_cast<int>(item.blockIndex));
        const bool isCardHovered = !forPrint && (hoveredFlowchartIdx == static_cast<int>(item.flowchartIndex));

        const COLORREF canvasBg = blendColor(palette.cardBg, palette.surfaceContainer, palette.dark ? 0.36f : 0.42f);
        const COLORREF headerBg = blendColor(palette.cardBg, palette.codeSurface, palette.dark ? 0.64f : 0.72f);

        // 1. Card background fill
        br->SetColor(toD2dColor(canvasBg));
        fillContinuousRect(d2dFactory.get(), rt, br,
            item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);

        // 2. Top header bar
        if (item.headerBottomY > item.rect.top) {
            br->SetColor(toD2dColor(headerBg));
            fillContinuousRect(d2dFactory.get(), rt, br,
                item.rect.left, item.rect.top, item.rect.right, item.headerBottomY,
                item.radius, true, true, false, false);
            const float divY = std::floor(item.headerBottomY) + 0.5f;
            br->SetColor(toD2dColor(palette.outlineVariant, 0.55f));
            rt->DrawLine(makePointF(item.rect.left, divY), makePointF(item.rect.right, divY),
                br, std::max(1.0f, std::round(1.0f * s)));
        }

        if (codeLangFmt) {
            float titleRight = item.rect.right - 12.0f * s;
            if (!forPrint) {
                if (st.toolbar.zoomOutBtnRect.right > st.toolbar.zoomOutBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.zoomOutBtnRect.left - 8.0f * s);
                } else if (st.toolbar.fitBtnRect.right > st.toolbar.fitBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.fitBtnRect.left - 8.0f * s);
                }
            }
            if (titleRight > item.rect.left + 32.0f * s) {
                const wchar_t* dirTag = L"TD";
                if (pb.flowchart.direction == FlowDirection::LR) dirTag = L"LR";
                else if (pb.flowchart.direction == FlowDirection::RL) dirTag = L"RL";
                else if (pb.flowchart.direction == FlowDirection::BT) dirTag = L"BT";
                std::wstring title = englishUi ? L"Flowchart" : L"\u6D41\u7A0B\u56FE";
                if ((titleRight - item.rect.left) > 155.0f * s) {
                    title += L" \u00B7 ";
                    title += dirTag;
                }
                const D2D1_RECT_F tr = makeRectF(item.rect.left + 12.0f * s, item.rect.top, titleRight, item.headerBottomY);
                br->SetColor(toD2dColor(palette.onSurfaceVariant));
                rt->DrawText(title.c_str(), static_cast<UINT32>(title.size()), codeLangFmt.get(), &tr, br);
            }
        }

        if (!forPrint && copyBtnFmt) {
            auto drawHdrBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, int btnId) {
                if (r.right <= r.left) return;
                const bool hov = (st.hoveredBtn == btnId);
                br->SetColor(toD2dColor(palette.onSurface, hov ? (palette.dark ? 0.13f : 0.09f) : (palette.dark ? 0.05f : 0.04f)));
                fillContinuousRect(d2dFactory.get(), rt, br,
                    r.left, r.top, r.right, r.bottom, st.btnRadius);
                br->SetColor(toD2dColor(palette.onSurfaceVariant));
                rt->DrawText(label, static_cast<UINT32>(wcslen(label)), copyBtnFmt.get(), &r, br);
            };
            drawHdrBtn(st.toolbar.zoomOutBtnRect, L"\u2212", 1);
            drawHdrBtn(st.toolbar.zoomInBtnRect, L"+", 2);
            drawHdrBtn(st.toolbar.fitBtnRect, englishUi ? L"Fit" : L"\u9002\u914D", 3);
            if (st.toolbar.zoomPctRect.right > st.toolbar.zoomPctRect.left) {
                const int pct = static_cast<int>(std::lround(st.zoom * 100.0f));
                const std::wstring pctStr = std::to_wstring(pct) + L"%";
                br->SetColor(toD2dColor(palette.onSurfaceVariant, 0.88f));
                rt->DrawText(pctStr.c_str(), static_cast<UINT32>(pctStr.size()),
                    copyBtnFmt.get(), &st.toolbar.zoomPctRect, br);
            }
        }

        // 3. Clipped interactive canvas
        if (st.canvasRect.right > st.canvasRect.left + 2.0f && st.canvasRect.bottom > st.canvasRect.top + 2.0f) {
            rt->PushAxisAlignedClip(&st.canvasRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            // Subtle dot grid synced to pan & zoom
            drawDotGrid(rt, br, st.canvasRect, st.panX, st.panY, st.zoom, s, forPrint);

            D2D1_MATRIX_3X2_F savedMat{};
            rt->GetTransform(&savedMat);
            D2D1_MATRIX_3X2_F cam{};
            cam._11 = st.zoom * savedMat._11;
            cam._22 = st.zoom * savedMat._22;
            cam._31 = (st.canvasRect.left + st.panX) * savedMat._11 + savedMat._31;
            cam._32 = (st.canvasRect.top + st.panY) * savedMat._22 + savedMat._32;
            rt->SetTransform(cam);
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

            // 3a. Subgraph containers (复用缓存几何体)
            for (size_t sgi = 0; sgi < st.layout.subgraphs.size(); ++sgi) {
                const auto& sg = st.layout.subgraphs[sgi];
                const COLORREF sgFill = blendColor(canvasBg, palette.primary, palette.dark ? 0.08f : 0.05f);
                if (sgi < st.subgraphGeoms.size() && st.subgraphGeoms[sgi]) {
                    br->SetColor(toD2dColor(sgFill));
                    rt->FillGeometry(st.subgraphGeoms[sgi].get(), br);
                    br->SetColor(toD2dColor(palette.primary, palette.dark ? 0.36f : 0.32f));
                    rt->DrawGeometry(st.subgraphGeoms[sgi].get(), br, 1.2f * s, dashedStrokeStyle.get());
                }
                if (codeLangFmt && !sg.title.empty()) {
                    const D2D1_RECT_F tr = makeRectF(sg.x + 10.0f * s, sg.y + 2.0f * s,
                        sg.x + sg.width - 10.0f * s, sg.y + sg.headerH);
                    br->SetColor(toD2dColor(palette.primary, 0.90f));
                    rt->DrawText(sg.title.c_str(), static_cast<UINT32>(sg.title.size()),
                        codeLangFmt.get(), &tr, br);
                }
            }

            // 3b. Edges + arrowheads + label pills (复用缓存几何体)
            const COLORREF edgeCol = blendColor(palette.onSurfaceVariant, palette.primary, 0.38f);
            for (size_t ei = 0; ei < st.layout.edges.size(); ++ei) {
                const auto& e = st.layout.edges[ei];
                if (e.segments.empty()) continue;

                if (ei < st.edgeGeoms.size() && st.edgeGeoms[ei]) {
                    const float sw = (e.style == FlowEdgeStyle::Thick ? 2.8f : 1.75f) * s;
                    br->SetColor(toD2dColor(edgeCol, palette.dark ? 0.88f : 0.82f));
                    ID2D1StrokeStyle* ss = (e.style == FlowEdgeStyle::Dashed) ? dashedStrokeStyle.get() : nullptr;
                    rt->DrawGeometry(st.edgeGeoms[ei].get(), br, sw, ss);
                }

                // Arrowheads
                br->SetColor(toD2dColor(edgeCol, palette.dark ? 0.94f : 0.90f));
                if (e.arrowEnd && ei < st.arrowEndGeoms.size() && st.arrowEndGeoms[ei]) {
                    rt->FillGeometry(st.arrowEndGeoms[ei].get(), br);
                }
                if (e.arrowStart && ei < st.arrowStartGeoms.size() && st.arrowStartGeoms[ei]) {
                    rt->FillGeometry(st.arrowStartGeoms[ei].get(), br);
                }

                // Edge label pill
                if (e.hasLabel && ei < pb.flowEdgeLabelLayouts.size() && pb.flowEdgeLabelLayouts[ei]) {
                    const float pw = e.labelSize.width;
                    const float ph = e.labelSize.height;
                    const float pl = e.labelCenter.x - pw * 0.5f;
                    const float pt = e.labelCenter.y - ph * 0.5f;
                    const COLORREF pillBg = blendColor(canvasBg, palette.cardBg, palette.dark ? 0.85f : 0.95f);
                    if (ei < st.edgeLabelGeoms.size() && st.edgeLabelGeoms[ei]) {
                        br->SetColor(toD2dColor(pillBg, 0.96f));
                        rt->FillGeometry(st.edgeLabelGeoms[ei].get(), br);
                        br->SetColor(toD2dColor(palette.outlineVariant, 0.50f));
                        rt->DrawGeometry(st.edgeLabelGeoms[ei].get(), br, 1.0f * s);
                    }

                    const auto& ts = pb.flowEdgeLabelTextSizes[ei];
                    drawCtx.defaultColor = toD2dColor(palette.onSurfaceVariant);
                    pb.flowEdgeLabelLayouts[ei]->Draw(&drawCtx, textRenderer.get(),
                        pl + (pw - ts.width) * 0.5f, pt + (ph - ts.height) * 0.5f);
                }
            }

            // 3c. Nodes with semantic Material You shape accents (复用缓存几何体)
            const COLORREF decisionCol = palette.dark ? RGB(0xF5, 0xB8, 0x56) : RGB(0xC0, 0x76, 0x04);
            const COLORREF terminalCol = palette.dark ? RGB(0x56, 0xD3, 0x99) : RGB(0x14, 0x82, 0x55);
            const COLORREF processCol = palette.primary;

            for (size_t ni = 0; ni < st.layout.nodes.size(); ++ni) {
                const auto& n = st.layout.nodes[ni];
                ID2D1PathGeometry* cachedGeom = (ni < st.nodeGeoms.size()) ? st.nodeGeoms[ni].get() : nullptr;
                const bool isHovered = !forPrint && (static_cast<int>(n.index) == st.hoveredNodeIdx);
                const bool isSelectedNode = !forPrint && (static_cast<int>(n.index) == st.activeNodeIdx);

                COLORREF accent = processCol;
                if (n.shape == FlowNodeShape::Diamond || n.shape == FlowNodeShape::Hexagon) {
                    accent = decisionCol;
                } else if (n.shape == FlowNodeShape::Stadium || n.shape == FlowNodeShape::Circle ||
                           n.shape == FlowNodeShape::DoubleCircle) {
                    accent = terminalCol;
                }

                const COLORREF fillCol = blendColor(canvasBg, accent,
                    palette.dark ? (isHovered ? 0.28f : 0.18f) : (isHovered ? 0.18f : 0.11f));
                const float borderW = (isHovered ? 2.0f : 1.5f) * s;
                const float borderAlpha = isHovered ? 0.98f : 0.78f;

                const float l = n.x;
                const float t = n.y;
                const float r = n.x + n.width;
                const float b = n.y + n.height;

                if (isSelectedNode) {
                    const float ro = 3.5f * s;
                    br->SetColor(toD2dColor(accent, 0.65f));
                    drawContinuousRect(d2dFactory.get(), rt, br,
                        l - ro, t - ro, r + ro, b + ro, 10.0f * s, 1.8f * s);
                }

                switch (n.shape) {
                case FlowNodeShape::Stadium:
                case FlowNodeShape::Circle:
                case FlowNodeShape::DoubleCircle: {
                    const float rad = n.height * 0.5f;
                    const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, rad);
                    br->SetColor(toD2dColor(fillCol));
                    rt->FillRoundedRectangle(&rr, br);
                    br->SetColor(toD2dColor(accent, borderAlpha));
                    rt->DrawRoundedRectangle(&rr, br, borderW);
                    if (n.shape == FlowNodeShape::DoubleCircle) {
                        const float ins = 3.5f * s;
                        const D2D1_ROUNDED_RECT inner = makeRoundedRect(
                            l + ins, t + ins, r - ins, b - ins, std::max(2.0f, rad - ins));
                        rt->DrawRoundedRectangle(&inner, br, 1.1f * s);
                    }
                    break;
                }
                case FlowNodeShape::Cylinder: {
                    const float ry = std::min(n.height * 0.16f, 7.0f * s);
                    const float rx = n.width * 0.5f;
                    const float cx = (l + r) * 0.5f;
                    const D2D1_RECT_F bodyR = makeRectF(l, t + ry, r, b - ry);
                    const D2D1_ELLIPSE topE{makePointF(cx, t + ry), rx, ry};
                    const D2D1_ELLIPSE botE{makePointF(cx, b - ry), rx, ry};
                    br->SetColor(toD2dColor(fillCol));
                    rt->FillEllipse(&botE, br);
                    br->SetColor(toD2dColor(accent, borderAlpha));
                    rt->DrawEllipse(&botE, br, borderW);
                    // Fill body rectangle after bottom ellipse so the back arc is cleanly occluded
                    br->SetColor(toD2dColor(fillCol));
                    rt->FillRectangle(&bodyR, br);
                    rt->FillEllipse(&topE, br);
                    br->SetColor(toD2dColor(accent, borderAlpha));
                    rt->DrawLine(makePointF(l, t + ry), makePointF(l, b - ry), br, borderW);
                    rt->DrawLine(makePointF(r, t + ry), makePointF(r, b - ry), br, borderW);
                    rt->DrawEllipse(&topE, br, borderW);
                    break;
                }
                case FlowNodeShape::Subroutine: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        br->SetColor(toD2dColor(accent, borderAlpha));
                        rt->DrawGeometry(cachedGeom, br, borderW);
                    }
                    const float ins = 8.0f * s;
                    rt->DrawLine(makePointF(l + ins, t), makePointF(l + ins, b), br, 1.25f * s);
                    rt->DrawLine(makePointF(r - ins, t), makePointF(r - ins, b), br, 1.25f * s);
                    break;
                }
                default: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        br->SetColor(toD2dColor(accent, borderAlpha));
                        rt->DrawGeometry(cachedGeom, br, borderW);
                    }
                    break;
                }
                }

                // Centered node label
                if (n.index < pb.flowNodeLayouts.size() && pb.flowNodeLayouts[n.index]) {
                    const auto& ts = pb.flowNodeTextSizes[n.index];
                    const float cyShift = (n.shape == FlowNodeShape::Cylinder) ? (2.5f * s) : 0.0f;
                    drawCtx.defaultColor = toD2dColor(palette.onSurface);
                    pb.flowNodeLayouts[n.index]->Draw(&drawCtx, textRenderer.get(),
                        l + (n.width - ts.width) * 0.5f, t + (n.height - ts.height) * 0.5f + cyShift);
                }
            }

            rt->SetTextAntialiasMode(forPrint ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
            rt->SetTransform(savedMat);

            if ((isCardHovered || isActive) && mindmapHintFmt &&
                (st.canvasRect.right - st.canvasRect.left) > 220.0f * s) {
                const wchar_t* hint = isActive
                    ? (englishUi ? L"Drag to pan \u00B7 Wheel to zoom \u00B7 Click node to jump"
                                 : L"\u62D6\u62FD\u5E73\u79FB \u00B7 \u6EDA\u8F6E\u7F29\u653E \u00B7 \u70B9\u51FB\u8282\u70B9\u8DF3\u8F6C\u6E90\u7801")
                    : (englishUi ? L"Click node to jump \u00B7 Ctrl+Wheel to zoom"
                                 : L"\u70B9\u51FB\u8282\u70B9\u8DF3\u8F6C\u6E90\u7801 \u00B7 Ctrl+\u6EDA\u8F6E\u7F29\u653E");
                const float hPad = 8.0f * s;
                const float pillH = 20.0f * s;
                const float pillW = std::min(st.canvasRect.right - st.canvasRect.left - 16.0f * s,
                    std::round((isActive ? 248.0f : 210.0f) * s));
                const D2D1_RECT_F hr = makeRectF(
                    st.canvasRect.left + hPad,
                    st.canvasRect.bottom - pillH - hPad,
                    st.canvasRect.left + hPad + pillW,
                    st.canvasRect.bottom - hPad);
                br->SetColor(toD2dColor(palette.cardBg, palette.dark ? 0.78f : 0.84f));
                fillContinuousRect(d2dFactory.get(), rt, br,
                    hr.left, hr.top, hr.right, hr.bottom, 6.0f * s);
                const D2D1_RECT_F htr = makeRectF(hr.left + 7.0f * s, hr.top, hr.right - 6.0f * s, hr.bottom);
                br->SetColor(toD2dColor(palette.onSurfaceVariant, 0.82f));
                rt->DrawText(hint, static_cast<UINT32>(wcslen(hint)), mindmapHintFmt.get(), &htr, br);
            }

            rt->PopAxisAlignedClip();
        }

        // 4. Outer continuous-corner border
        const float strokeW = std::max(1.0f, std::round((isActive ? 1.35f : 1.0f) * s));
        const float half = strokeW * 0.5f;
        br->SetColor(isActive
            ? toD2dColor(palette.primary, palette.dark ? 0.68f : 0.58f)
            : toD2dColor(palette.outlineVariant, 0.58f));
        drawContinuousRect(d2dFactory.get(), rt, br,
            item.rect.left + half, item.rect.top + half,
            item.rect.right - half, item.rect.bottom - half,
            std::max(0.5f, item.radius - half), strokeW);
    }

    // 将可见纵向范围 [visTop, visBot] 内的全部 VisualItem 绘制到指定 Direct2D 渲染目标（屏幕与 PDF 打印共用）
    void drawVisualsToTarget(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                             float s, float visTop, float visBot, bool forPrint) {
        if (!rt || !br) return;
        const VsCodePalette vsPal = vscodeCodePalette(palette.dark);

        DrawContext drawCtx{};
        drawCtx.d2dFactory = d2dFactory.get();
        drawCtx.rt = rt;
        drawCtx.brush = br;
        drawCtx.strokeScale = s;

        for (const auto& item : visuals) {
            if (item.rect.bottom < visTop || item.rect.top > visBot) continue;

            switch (item.kind) {
            case VisualItem::Kind::HeadingRule: {
                br->SetColor(toD2dColor(palette.outlineVariant, 0.55f));
                const D2D1_ROUNDED_RECT rr = makeRoundedRect(item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
                rt->FillRoundedRectangle(&rr, br);
                break;
            }
            case VisualItem::Kind::HrLine: {
                br->SetColor(toD2dColor(palette.outlineVariant, 0.65f));
                const D2D1_ROUNDED_RECT rr = makeRoundedRect(item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
                rt->FillRoundedRectangle(&rr, br);
                break;
            }
            case VisualItem::Kind::ListBullet: {
                br->SetColor(toD2dColor(palette.primary));
                const float cx = (item.rect.left + item.rect.right) * 0.5f;
                const float cy = (item.rect.top + item.rect.bottom) * 0.5f;
                const float r = (item.rect.right - item.rect.left) * 0.5f;
                if (item.listDepth <= 1) {
                    const D2D1_ELLIPSE el{makePointF(cx, cy), r, r};
                    rt->FillEllipse(&el, br);
                } else if (item.listDepth == 2) {
                    const D2D1_ELLIPSE el{makePointF(cx, cy), r, r};
                    rt->DrawEllipse(&el, br, 1.35f * s);
                } else {
                    fillContinuousRect(d2dFactory.get(), rt, br,
                        item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, 1.5f * s);
                }
                break;
            }
            case VisualItem::Kind::ListNumber: {
                if (listNumFmt && !item.label.empty()) {
                    br->SetColor(toD2dColor(palette.primary));
                    rt->DrawText(item.label.c_str(), static_cast<UINT32>(item.label.size()),
                        listNumFmt.get(), &item.rect, br);
                }
                break;
            }
            case VisualItem::Kind::TaskBox: {
                if (item.checked) {
                    br->SetColor(toD2dColor(palette.primary));
                    fillContinuousRect(d2dFactory.get(), rt, br,
                        item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
                    br->SetColor(toD2dColor(palette.onPrimary));
                    const float w = item.rect.right - item.rect.left;
                    const float h = item.rect.bottom - item.rect.top;
                    const D2D1_POINT_2F p1 = makePointF(item.rect.left + w * 0.24f, item.rect.top + h * 0.52f);
                    const D2D1_POINT_2F p2 = makePointF(item.rect.left + w * 0.44f, item.rect.top + h * 0.72f);
                    const D2D1_POINT_2F p3 = makePointF(item.rect.left + w * 0.78f, item.rect.top + h * 0.30f);
                    rt->DrawLine(p1, p2, br, 1.8f * s);
                    rt->DrawLine(p2, p3, br, 1.8f * s);
                } else {
                    const float sw = 1.35f * s;
                    const float half = sw * 0.5f;
                    br->SetColor(toD2dColor(palette.outline));
                    drawContinuousRect(d2dFactory.get(), rt, br,
                        item.rect.left + half, item.rect.top + half,
                        item.rect.right - half, item.rect.bottom - half,
                        std::max(0.5f, item.radius - half), sw);
                }
                break;
            }
            case VisualItem::Kind::QuoteCard: {
                const auto cs = calloutStyle(item.callout, palette.dark, palette.primary);
                const COLORREF accentColor = (item.callout != CalloutKind::None)
                    ? cs.accent
                    : (item.quoteDepth <= 1 ? palette.primary : blendColor(palette.primary, palette.tertiary, 0.45f));

                const float barW = 3.5f * s;
                const float barLeft = item.rect.left + std::round(1.0f * s);
                const float barPadY = std::round(2.0f * s);
                const float barTop = item.rect.top + barPadY;
                const float barBot = std::max(barTop + barW, item.rect.bottom - barPadY);
                const D2D1_ROUNDED_RECT barRr = makeRoundedRect(
                    barLeft, barTop, barLeft + barW, barBot, barW * 0.5f);
                br->SetColor(toD2dColor(accentColor));
                rt->FillRoundedRectangle(&barRr, br);
                break;
            }
            case VisualItem::Kind::CalloutHeader: {
                const auto cs = calloutStyle(item.callout, palette.dark, palette.primary);
                const float cy = (item.rect.top + item.rect.bottom) * 0.5f;
                const float dotR = 4.0f * s;
                br->SetColor(toD2dColor(cs.accent));
                const D2D1_ELLIPSE el{makePointF(item.rect.left + dotR, cy), dotR, dotR};
                rt->FillEllipse(&el, br);
                if (calloutTitleFmt && cs.title && cs.title[0] != L'\0') {
                    const D2D1_RECT_F tr = makeRectF(item.rect.left + dotR * 2.0f + 7.0f * s, item.rect.top, item.rect.right, item.rect.bottom);
                    rt->DrawText(cs.title, static_cast<UINT32>(wcslen(cs.title)),
                        calloutTitleFmt.get(), &tr, br);
                }
                break;
            }
            case VisualItem::Kind::CodeBlockCard: {
                br->SetColor(toD2dColor(vsPal.bg));
                fillContinuousRect(d2dFactory.get(), rt, br,
                    item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);

                // VS Code-style code header strip (exact top-only Apple continuous corners, crisp flat bottom)
                if (item.headerBottomY > item.rect.top) {
                    br->SetColor(toD2dColor(vsPal.headerBg));
                    fillContinuousRect(d2dFactory.get(), rt, br,
                        item.rect.left, item.rect.top, item.rect.right, item.headerBottomY,
                        item.radius, true, true, false, false);
                    const float divY = std::floor(item.headerBottomY) + 0.5f;
                    br->SetColor(toD2dColor(vsPal.border));
                    rt->DrawLine(makePointF(item.rect.left, divY), makePointF(item.rect.right, divY),
                        br, std::max(1.0f, std::round(1.0f * s)));
                }

                // Subtle outer continuous-corner border
                const float strokeW = std::max(1.0f, std::round(1.0f * s));
                const float half = strokeW * 0.5f;
                br->SetColor(toD2dColor(vsPal.border));
                drawContinuousRect(d2dFactory.get(), rt, br,
                    item.rect.left + half, item.rect.top + half,
                    item.rect.right - half, item.rect.bottom - half,
                    std::max(0.5f, item.radius - half), strokeW);

                // Language label on left of header
                if (!item.label.empty() && codeLangFmt) {
                    const float langRight = forPrint
                        ? (item.rect.right - 12.0f * s)
                        : std::max(item.rect.left + 40.0f * s, item.copyBtnRect.left - 8.0f * s);
                    const D2D1_RECT_F langR = makeRectF(
                        item.rect.left + 12.0f * s, item.rect.top, langRight, item.headerBottomY);
                    br->SetColor(toD2dColor(vsPal.headerText));
                    rt->DrawText(item.label.c_str(), static_cast<UINT32>(item.label.size()),
                        codeLangFmt.get(), &langR, br);
                }

                // Concentric Copy button on right of header (screen only)
                if (!forPrint && copyBtnFmt && item.copyBtnRect.right > item.copyBtnRect.left) {
                    const bool isCopied = (copiedBlock == static_cast<int>(item.blockIndex));
                    const bool isHov = (hoveredCopyBlock == static_cast<int>(item.blockIndex));
                    const float btnR = item.copyBtnRadius;
                    if (isCopied) {
                        br->SetColor(toD2dColor(palette.primaryContainer));
                        fillContinuousRect(d2dFactory.get(), rt, br,
                            item.copyBtnRect.left, item.copyBtnRect.top,
                            item.copyBtnRect.right, item.copyBtnRect.bottom, btnR);
                    } else if (isHov) {
                        br->SetColor(toD2dColor(palette.onSurface, palette.dark ? 0.12f : 0.08f));
                        fillContinuousRect(d2dFactory.get(), rt, br,
                            item.copyBtnRect.left, item.copyBtnRect.top,
                            item.copyBtnRect.right, item.copyBtnRect.bottom, btnR);
                    }
                    const wchar_t* lbl = isCopied
                        ? (englishUi ? L"Copied" : L"\u5DF2\u590D\u5236")
                        : (englishUi ? L"Copy" : L"\u590D\u5236");
                    br->SetColor(toD2dColor(isCopied ? palette.onPrimaryContainer : vsPal.headerText));
                    rt->DrawText(lbl, static_cast<UINT32>(wcslen(lbl)), copyBtnFmt.get(), &item.copyBtnRect, br);
                }
                break;
            }
            case VisualItem::Kind::MathBlockCard: {
                // Transparent borderless display equation; highlight subtly only when selected on screen
                if (!forPrint && hasSelection()) {
                    const auto [selS, selE] = orderedSelection();
                    const int bIdx = static_cast<int>(item.textBoxIndex);
                    const bool isSelected =
                        (bIdx > selS.box && bIdx < selE.box) ||
                        (bIdx == selS.box && (selE.box > bIdx || selE.pos > selS.pos)) ||
                        (bIdx == selE.box && selE.box > selS.box && selE.pos > 0);
                    if (isSelected) {
                        br->SetColor(toD2dColor(palette.selectionBg, 0.55f));
                        fillContinuousRect(d2dFactory.get(), rt, br,
                            item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
                    }
                }

                if (item.mathBox) {
                    const D2D1_COLOR_F fg = toD2dColor(palette.onSurface);
                    if (std::abs(item.mathScale - 1.0f) > 0.01f) {
                        D2D1_MATRIX_3X2_F saved{};
                        rt->GetTransform(&saved);
                        D2D1_MATRIX_3X2_F m{};
                        m._11 = item.mathScale * saved._11;
                        m._22 = item.mathScale * saved._22;
                        m._31 = item.mathOriginX * saved._11 + saved._31;
                        m._32 = item.mathBaselineY * saved._22 + saved._32;
                        rt->SetTransform(m);
                        item.mathBox->draw(rt, br, 0.0f, 0.0f, fg);
                        rt->SetTransform(saved);
                    } else {
                        item.mathBox->draw(rt, br, item.mathOriginX, item.mathBaselineY, fg);
                    }
                }
                break;
            }
            case VisualItem::Kind::MindmapCard: {
                drawMindmapCard(rt, br, item, s, drawCtx, forPrint);
                break;
            }
            case VisualItem::Kind::FlowchartCard: {
                drawFlowchartCard(rt, br, item, s, drawCtx, forPrint);
                break;
            }
            case VisualItem::Kind::TableFrame: {
                const bool hasBodyRows = item.rowYs.size() > 2;
                // 1. Header fill (exact continuous top corners; also continuous bottom corners if header-only table)
                if (item.headerBottomY > item.rect.top) {
                    const COLORREF hdrFill = blendColor(palette.cardBg, palette.codeSurface, palette.dark ? 0.78f : 0.75f);
                    br->SetColor(toD2dColor(hdrFill));
                    fillContinuousRect(d2dFactory.get(), rt, br,
                        item.rect.left, item.rect.top, item.rect.right, item.headerBottomY,
                        item.radius, true, true, !hasBodyRows, !hasBodyRows);
                }

                // 2. Subtle zebra striping on even body rows (exact continuous bottom corners on last row)
                if (hasBodyRows) {
                    const COLORREF zebraFill = blendColor(palette.cardBg, palette.surfaceContainer, palette.dark ? 0.34f : 0.38f);
                    br->SetColor(toD2dColor(zebraFill));
                    for (size_t r = 1; r + 1 < item.rowYs.size(); ++r) {
                        if (r % 2 == 0) {
                            const float y0 = item.rowYs[r];
                            const float y1 = item.rowYs[r + 1];
                            const bool isLastRow = (r + 2 == item.rowYs.size());
                            if (isLastRow) {
                                fillContinuousRect(d2dFactory.get(), rt, br,
                                    item.rect.left, y0, item.rect.right, y1,
                                    item.radius, false, false, true, true);
                            } else {
                                const D2D1_RECT_F band = makeRectF(item.rect.left, y0, item.rect.right, y1);
                                rt->FillRectangle(&band, br);
                            }
                        }
                    }
                }

                // 3. Pixel-snapped horizontal & vertical inner grid lines + stronger header separator
                const float lineW = std::max(1.0f, std::round(1.0f * s));
                for (size_t r = 1; r + 1 < item.rowYs.size(); ++r) {
                    const bool isHdrSep = (std::abs(item.rowYs[r] - item.headerBottomY) < 1.5f);
                    const float ry = std::floor(item.rowYs[r]) + 0.5f;
                    br->SetColor(toD2dColor(palette.outlineVariant, isHdrSep ? 0.80f : 0.45f));
                    rt->DrawLine(makePointF(item.rect.left, ry), makePointF(item.rect.right, ry),
                        br, isHdrSep ? std::max(1.5f, lineW * 1.4f) : lineW);
                }
                br->SetColor(toD2dColor(palette.outlineVariant, 0.45f));
                for (size_t c = 1; c + 1 < item.colXs.size(); ++c) {
                    const float cx = std::floor(item.colXs[c]) + 0.5f;
                    rt->DrawLine(makePointF(cx, item.rect.top), makePointF(cx, item.rect.bottom), br, lineW);
                }

                // 4. Outer continuous-corner frame
                const float half = lineW * 0.5f;
                br->SetColor(toD2dColor(palette.outlineVariant, 0.68f));
                drawContinuousRect(d2dFactory.get(), rt, br,
                    item.rect.left + half, item.rect.top + half,
                    item.rect.right - half, item.rect.bottom - half,
                    std::max(0.5f, item.radius - half), lineW);
                break;
            }
            case VisualItem::Kind::TextBoxRef: {
                if (item.textBoxIndex >= textBoxes.size()) break;
                const auto& tb = textBoxes[item.textBoxIndex];
                if (!tb.layout) break;
                if (tb.hasClipRect) {
                    rt->PushAxisAlignedClip(&tb.clipRect, D2D1_ANTIALIAS_MODE_ALIASED);
                }
                drawWrappedCodeSpans(rt, br, tb, s);
                if (!forPrint) {
                    drawSelectionForBox(item.textBoxIndex, tb, s);
                }
                drawCtx.defaultColor = tb.defaultColor;
                tb.layout->Draw(&drawCtx, textRenderer.get(), tb.x, tb.y);
                if (!forPrint) {
                    drawSelectionPillOverlay(item.textBoxIndex, tb);
                }
                if (tb.hasClipRect) {
                    rt->PopAxisAlignedClip();
                }
                break;
            }
            }
        }
    }

    static bool isDeviceLostHr(HRESULT hr) {
        return hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET) ||
               hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_REMOVED) ||
               hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_RESET) ||
               hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_HUNG);
    }

    static bool shouldDiscardDeviceResourcesForHr(HRESULT hr) {
        return isDeviceLostHr(hr) ||
               hr == static_cast<HRESULT>(D2DERR_INVALID_TARGET) ||
               hr == static_cast<HRESULT>(D2DERR_WRONG_STATE) ||
               hr == static_cast<HRESULT>(D2DERR_DISPLAY_STATE_INVALID) ||
               hr == static_cast<HRESULT>(D2DERR_INTERNAL_ERROR) ||
               hr == static_cast<HRESULT>(D2DERR_TARGET_NOT_GDI_COMPATIBLE) ||
               hr == E_OUTOFMEMORY;
    }

    // 零 GDI 对象分配直接填充目标 DC：在后备缓冲或设备目标分配失败时也能可靠输出主题色底板。
    static bool fillSolidDirectGdi(HDC targetDc, int destX, int destY, int curW, int curH, COLORREF color) {
        if (!targetDc || curW <= 0 || curH <= 0) return false;
        const COLORREF prevBg = SetBkColor(targetDc, color);
        if (prevBg == CLR_INVALID) return false;
        const RECT r{destX, destY, destX + curW, destY + curH};
        const BOOL ok = ExtTextOutW(targetDc, 0, 0, ETO_OPAQUE, &r, nullptr, 0, nullptr);
        SetBkColor(targetDc, prevBg);
        return ok != FALSE;
    }

    void resetPaintRetry() {
        paintRetryCount = 0;
        if (hwnd && IsWindow(hwnd)) {
            KillTimer(hwnd, kPaintRetryTimerId);
        }
    }

    bool schedulePaintRetry() {
        if (!hwnd || !IsWindow(hwnd)) return false;
        if (paintRetryCount >= kMaxPaintRetries) return false;
        ++paintRetryCount;
        const UINT delayMs = (paintRetryCount == 1) ? 16u : ((paintRetryCount == 2) ? 48u : 120u);
        return SetTimer(hwnd, kPaintRetryTimerId, delayMs, nullptr) != 0;
    }

    // 将预览画面通过 DibBackbuffer 绑定 Direct2D 离屏渲染后 BitBlt 到目标 DC；
    // ensureOpaqueAlpha 为 true 时（如 WM_PRINTCLIENT 截图合成）补全满不透明 Alpha 通道；
    // forWindowPaint 为 true 时（WM_PAINT）更新提交计数并在失败时执行有限退避重试。
    void paintToDc(HDC targetDc, int curW, int curH, bool ensureOpaqueAlpha = false, bool forWindowPaint = false,
                   int destX = 0, int destY = 0) {
        if (!targetDc || curW <= 0 || curH <= 0) return;

        if (blocksDirty || reflowDirty || curW != layoutWidthPx || curH != viewHeightPx) {
            reflowForWidth(curW, curH);
        }

        auto commitThemeFallback = [&](HDC fallbackMemDc) {
            backbufferValid = false;
            backbufferOpaque = false;
            bool filledOk = false;
            if (ensureOpaqueAlpha) {
                if (fallbackMemDc) {
                    backbuffer.fillSolidOpaque(curW, curH, palette.cardBg);
                    filledOk = (BitBlt(targetDc, destX, destY, curW, curH, fallbackMemDc, 0, 0, SRCCOPY) != FALSE);
                }
                if (!filledOk) {
                    filledOk = px::fillSolidOpaque(targetDc, RECT{destX, destY, destX + curW, destY + curH}, palette.cardBg);
                }
            } else {
                filledOk = fillSolidDirectGdi(targetDc, destX, destY, curW, curH, palette.cardBg);
            }
            if (forWindowPaint) {
                lastPaintFallback = true;
                if (filledOk) {
                    lastPaintCommitted = true;
                    lastPaintedW = curW;
                    lastPaintedH = curH;
                    ++committedPaintSeq;
                } else {
                    lastPaintCommitted = false;
                }
                schedulePaintRetry();
            }
        };

        HDC memDc = backbuffer.ensure(targetDc, curW, curH);
        if (!memDc) {
            // 后备缓冲分配失败：直接向目标 DC 填充主题色并安排有限次重试，绝不悄悄返回留黑
            commitThemeFallback(nullptr);
            return;
        }

        // 空白文档或启动加载占位期无需初始化 Direct2D DCRenderTarget，直接纯色填充后备缓冲并上屏
        if (loadingPlaceholder || visuals.empty()) {
            if (ensureOpaqueAlpha) {
                backbuffer.fillSolidOpaque(curW, curH, palette.cardBg);
            } else {
                px::fillSolid(memDc, RECT{0, 0, curW, curH}, palette.cardBg);
            }
            if (BitBlt(targetDc, destX, destY, curW, curH, memDc, 0, 0, SRCCOPY) != FALSE) {
                backbufferValid = true;
                backbufferOpaque = ensureOpaqueAlpha;
                backbufferW = curW;
                backbufferH = curH;
                backbufferScrollY = scrollYPx;
                if (forWindowPaint) {
                    resetPaintRetry();
                    lastPaintCommitted = true;
                    lastPaintFallback = false;
                    lastPaintedW = curW;
                    lastPaintedH = curH;
                    ++committedPaintSeq;
                }
            } else {
                commitThemeFallback(nullptr);
            }
            return;
        }

        const RECT bindRect{0, 0, curW, curH};
        const float s = currentDpi() / 96.0f;

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!ensureDeviceResources()) {
                discardDeviceResources();
                commitThemeFallback(memDc);
                return;
            }

            const HRESULT bindHr = dcTarget->BindDC(memDc, &bindRect);
            if (FAILED(bindHr)) {
                const bool canImmediateRetry = (attempt == 0) && shouldDiscardDeviceResourcesForHr(bindHr);
                if (shouldDiscardDeviceResourcesForHr(bindHr)) {
                    discardDeviceResources();
                }
                if (canImmediateRetry) {
                    continue;
                }
                commitThemeFallback(memDc);
                return;
            }

            dcTarget->BeginDraw();
            dcTarget->SetTransform(identityMatrix());
            dcTarget->Clear(toD2dColor(palette.cardBg));

            D2D1_MATRIX_3X2_F scrollMat = identityMatrix();
            scrollMat._32 = -std::round(scrollYPx);
            dcTarget->SetTransform(scrollMat);

            const float visTop = scrollYPx - 40.0f * s;
            const float visBot = scrollYPx + static_cast<float>(curH) + 40.0f * s;

            drawVisualsToTarget(dcTarget.get(), brush.get(), s, visTop, visBot, false);

            const HRESULT endHr = dcTarget->EndDraw();
            if (FAILED(endHr)) {
                // 非空文档 EndDraw 失败：不将缓冲标为有效、不发布可能残缺的失败帧；
                // 按错误类型清理/重建设备资源，对设备丢失错误允许同帧原地重试一次，否则回退主题色并有限异步重试。
                backbufferValid = false;
                backbufferOpaque = false;
                const bool lost = isDeviceLostHr(endHr);
                if (shouldDiscardDeviceResourcesForHr(endHr)) {
                    discardDeviceResources();
                }
                if (lost && attempt == 0) {
                    continue;
                }
                commitThemeFallback(memDc);
                return;
            }

            if (ensureOpaqueAlpha) backbuffer.makeOpaque(curW, curH);
            if (BitBlt(targetDc, destX, destY, curW, curH, memDc, 0, 0, SRCCOPY) != FALSE) {
                backbufferValid = true;
                backbufferOpaque = ensureOpaqueAlpha;
                backbufferW = curW;
                backbufferH = curH;
                backbufferScrollY = scrollYPx;
                if (forWindowPaint) {
                    resetPaintRetry();
                    lastPaintCommitted = true;
                    lastPaintFallback = false;
                    lastPaintedW = curW;
                    lastPaintedH = curH;
                    ++committedPaintSeq;
                }
            } else {
                commitThemeFallback(nullptr);
            }
            return;
        }

        commitThemeFallback(memDc);
    }

    // Win32 预览子窗口消息处理核心：统一分发重绘、滚动条/滚轮（含图表画布锚点缩放与触控板识别）、
    // 代码复制按钮、思维导图/流程图平移与点击跳转源码、双击选词、划词选择、链接打开及快捷键
    LRESULT handleMessage(HWND wnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_SIZE: {
            RECT rc{};
            GetClientRect(wnd, &rc);
            const int curW = static_cast<int>(rc.right - rc.left);
            const int curH = static_cast<int>(rc.bottom - rc.top);
            if (curW != lastPaintedW || curH != lastPaintedH) {
                lastPaintCommitted = false;
            }
            if (curW != backbufferW || curH != backbufferH) {
                backbufferValid = false;
                backbufferOpaque = false;
            }
            resetPaintRetry();
            syncLayoutAndScrollBar();
            InvalidateRect(wnd, nullptr, FALSE);
            return 0;
        }

        case WM_DISPLAYCHANGE:
            cachedFrameIntervalMs = 0;
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC paintDc = BeginPaint(wnd, &ps);
            RECT rc{};
            GetClientRect(wnd, &rc);
            const int curW = static_cast<int>(rc.right - rc.left);
            const int curH = static_cast<int>(rc.bottom - rc.top);
            if (paintDc && curW > 0 && curH > 0 &&
                backbufferValid && !blocksDirty && !reflowDirty &&
                backbufferW == curW && backbufferH == curH &&
                std::abs(backbufferScrollY - scrollYPx) <= 0.5f &&
                (!requireOpaqueAlpha || backbufferOpaque)) {
                if (HDC memDc = backbuffer.dc()) {
                    const int bx = std::clamp(static_cast<int>(ps.rcPaint.left), 0, curW);
                    const int by = std::clamp(static_cast<int>(ps.rcPaint.top), 0, curH);
                    const int br = std::clamp(static_cast<int>(ps.rcPaint.right), bx, curW);
                    const int bb = std::clamp(static_cast<int>(ps.rcPaint.bottom), by, curH);
                    const int bw = br - bx;
                    const int bh = bb - by;
                    if ((bw <= 0 || bh <= 0) ||
                        BitBlt(paintDc, bx, by, bw, bh, memDc, bx, by, SRCCOPY) != FALSE) {
                        resetPaintRetry();
                        lastPaintCommitted = true;
                        lastPaintFallback = false;
                        lastPaintedW = curW;
                        lastPaintedH = curH;
                        ++committedPaintSeq;
                        EndPaint(wnd, &ps);
                        return 0;
                    }
                }
            }
            paintToDc(paintDc, curW, curH, requireOpaqueAlpha, true);
            EndPaint(wnd, &ps);
            return 0;
        }

        case WM_PRINTCLIENT: {
            RECT rc{};
            GetClientRect(wnd, &rc);
            paintToDc(reinterpret_cast<HDC>(wParam), rc.right - rc.left, rc.bottom - rc.top, true, false);
            return 0;
        }

        case WM_TIMER:
            if (wParam == kSmoothTimerId) {
                stepSmoothScroll();
            } else if (wParam == kCopyFeedbackTimerId) {
                KillTimer(wnd, kCopyFeedbackTimerId);
                copiedBlock = -1;
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
            } else if (wParam == kPaintRetryTimerId) {
                KillTimer(wnd, kPaintRetryTimerId);
                if (IsWindowVisible(wnd)) {
                    InvalidateRect(wnd, nullptr, FALSE);
                }
            }
            return 0;

        case WM_MOUSEWHEEL: {
            RECT wndRc{};
            GetWindowRect(wnd, &wndRc);
            const POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!PtInRect(&wndRc, screenPt)) {
                return DefWindowProcW(wnd, msg, wParam, lParam);
            }
            const int rawDelta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (rawDelta != 0) {
                // Cursor-anchored Mind Map zoom when Ctrl is held, canvas is active, or page doesn't scroll
                POINT clientPt = screenPt;
                ScreenToClient(wnd, &clientPt);
                const float docX = static_cast<float>(clientPt.x);
                const float docY = static_cast<float>(clientPt.y) + scrollYPx;
                const int mmIdx = findMindmapAtDocPoint(docX, docY, true);
                if (mmIdx >= 0) {
                    const auto& st = mindmapStates[static_cast<size_t>(mmIdx)];
                    const bool ctrlHeld = (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0;
                    const bool isActive = (activeMindmapBlock == static_cast<int>(st.blockIndex));
                    if (ctrlHeld || isActive || maxScrollPx() <= 1.0f) {
                        const float factor = std::pow(1.12f, static_cast<float>(rawDelta) / static_cast<float>(WHEEL_DELTA));
                        zoomMindmapAt(static_cast<size_t>(mmIdx), docX, docY, factor);
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        return 0;
                    }
                }
                const int fcIdx = findFlowchartAtDocPoint(docX, docY, true);
                if (fcIdx >= 0) {
                    const auto& st = flowchartStates[static_cast<size_t>(fcIdx)];
                    const bool ctrlHeld = (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0;
                    const bool isActive = (activeMindmapBlock == static_cast<int>(st.blockIndex));
                    if (ctrlHeld || isActive || maxScrollPx() <= 1.0f) {
                        const float factor = std::pow(1.12f, static_cast<float>(rawDelta) / static_cast<float>(WHEEL_DELTA));
                        zoomFlowchartAt(static_cast<size_t>(fcIdx), docX, docY, factor);
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        return 0;
                    }
                }

                LARGE_INTEGER nowWheel{};
                QueryPerformanceCounter(&nowWheel);
                double sinceLastSec = 1.0;
                if (qpcFreq.QuadPart > 0 && lastWheelQpc > 0) {
                    sinceLastSec = static_cast<double>(nowWheel.QuadPart - lastWheelQpc) /
                                   static_cast<double>(qpcFreq.QuadPart);
                }
                lastWheelQpc = nowWheel.QuadPart;
                const bool touchpadLike = (std::abs(rawDelta) < WHEEL_DELTA) && (sinceLastSec < 0.08);
                const double deltaPx = -(static_cast<double>(rawDelta) / static_cast<double>(WHEEL_DELTA)) *
                                       static_cast<double>(wheelStepPx());
                smoothScrollBy(deltaPx, touchpadLike);
                if (maxScrollPx() > 0.5f && scrollMetricsCallback) {
                    scrollMetricsCallback(true);
                }
            }
            return 0;
        }

        case WM_VSCROLL: {
            const double lineStep = 36.0 * (currentDpi() / 96.0);
            const WORD code = LOWORD(wParam);
            switch (code) {
            case SB_LINEUP: smoothScrollBy(-lineStep, false); break;
            case SB_LINEDOWN: smoothScrollBy(lineStep, false); break;
            case SB_PAGEUP: smoothScrollBy(-static_cast<double>(viewHeightPx) * 0.85, false); break;
            case SB_PAGEDOWN: smoothScrollBy(static_cast<double>(viewHeightPx) * 0.85, false); break;
            case SB_TOP: smoothScrollTo(0.0, false, true); break;
            case SB_BOTTOM: smoothScrollTo(static_cast<double>(maxScrollPx()), false, true); break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION: {
                SCROLLINFO si{};
                si.cbSize = sizeof(si);
                si.fMask = SIF_TRACKPOS;
                if (GetScrollInfo(wnd, SB_VERT, &si)) {
                    cancelSmoothScroll();
                    setScrollYPx(static_cast<float>(si.nTrackPos), true);
                    UpdateWindow(wnd);
                }
                break;
            }
            default: break;
            }
            return 0;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                if (panningMindmap) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return TRUE;
                }
                bool mmHand = false;
                bool mmCanvas = false;
                if (hoveredMindmapIdx >= 0 && hoveredMindmapIdx < static_cast<int>(mindmapStates.size())) {
                    const auto& st = mindmapStates[static_cast<size_t>(hoveredMindmapIdx)];
                    mmHand = (st.hoveredBtn >= 0 || st.hoveredToggleNodeId != 0 || st.hoveredNodeId != 0);
                    mmCanvas = !mmHand;
                } else if (hoveredFlowchartIdx >= 0 && hoveredFlowchartIdx < static_cast<int>(flowchartStates.size())) {
                    const auto& st = flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)];
                    mmHand = (st.hoveredBtn >= 0 || st.hoveredNodeIdx >= 0);
                    mmCanvas = !mmHand;
                }
                const bool hand = mmHand || !hoveredHref.empty() || hoveredCopyBlock >= 0;
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : (mmCanvas ? IDC_ARROW : IDC_IBEAM)));
                return TRUE;
            }
            return DefWindowProcW(wnd, msg, wParam, lParam);
        }

        case WM_LBUTTONDOWN: {
            SetFocus(wnd);
            const float xPx = static_cast<float>(GET_X_LPARAM(lParam));
            const float yPx = static_cast<float>(GET_Y_LPARAM(lParam)) + scrollYPx;

            // One-click Code Block Copy button
            for (const auto& btn : copyButtons) {
                if (ptInRectF(btn.rect, xPx, yPx)) {
                    copyTextToClipboard(wnd, btn.text);
                    copiedBlock = static_cast<int>(btn.blockIndex);
                    SetTimer(wnd, kCopyFeedbackTimerId, 1500, nullptr);
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }
            }

            // Interactive Mind Map toolbar & canvas handling
            const int mmIdx = findMindmapAtDocPoint(xPx, yPx, false);
            if (mmIdx >= 0) {
                auto& st = mindmapStates[static_cast<size_t>(mmIdx)];
                activeMindmapBlock = static_cast<int>(st.blockIndex);
                const int btn = hitTestMindmapToolbar(static_cast<size_t>(mmIdx), xPx, yPx);
                if (btn >= 0) {
                    const float s = currentDpi() / 96.0f;
                    if (btn == 0) {
                        st.layoutMode = (st.layoutMode == MindmapLayoutMode::RightTree)
                            ? MindmapLayoutMode::Bidirectional
                            : MindmapLayoutMode::RightTree;
                        st.layoutDirty = true;
                        st.userModifiedView = false;
                        if (st.blockIndex < preparedBlocks.size()) {
                            ensureMindmapLayout(preparedBlocks[st.blockIndex], st, s);
                        }
                        fitMindmapToCanvas(static_cast<size_t>(mmIdx), s);
                    } else if (btn == 1 || btn == 2) {
                        const float cx = (st.canvasRect.left + st.canvasRect.right) * 0.5f;
                        const float cy = (st.canvasRect.top + st.canvasRect.bottom) * 0.5f;
                        zoomMindmapAt(static_cast<size_t>(mmIdx), cx, cy, (btn == 2) ? 1.22f : (1.0f / 1.22f));
                    } else if (btn == 3) {
                        st.userModifiedView = false;
                        fitMindmapToCanvas(static_cast<size_t>(mmIdx), s);
                    }
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }

                if (ptInRectF(st.canvasRect, xPx, yPx)) {
                    uint32_t toggleId = 0, nodeId = 0;
                    int srcLine = -1;
                    hitTestMindmapCanvas(static_cast<size_t>(mmIdx), xPx, yPx, toggleId, nodeId, srcLine);
                    if (toggleId != 0) {
                        toggleMindmapNodeCollapse(static_cast<size_t>(mmIdx), toggleId);
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        return 0;
                    }
                    SetCapture(wnd);
                    panningMindmap = true;
                    panningIsFlowchart = false;
                    movedDuringPan = false;
                    panMindmapIdx = static_cast<size_t>(mmIdx);
                    panStartClientPt = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    panStartX = st.panX;
                    panStartY = st.panY;
                    pressedMindmapNodeId = nodeId;
                    pressedFlowNodeIdx = -1;
                    pressedMindmapSourceLine = srcLine;
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }

            // Interactive Flowchart toolbar & canvas handling
            const int fcIdx = findFlowchartAtDocPoint(xPx, yPx, false);
            if (fcIdx >= 0) {
                auto& st = flowchartStates[static_cast<size_t>(fcIdx)];
                activeMindmapBlock = static_cast<int>(st.blockIndex);
                const int btn = hitTestFlowchartToolbar(static_cast<size_t>(fcIdx), xPx, yPx);
                if (btn >= 0) {
                    const float s = currentDpi() / 96.0f;
                    if (btn == 1 || btn == 2) {
                        const float cx = (st.canvasRect.left + st.canvasRect.right) * 0.5f;
                        const float cy = (st.canvasRect.top + st.canvasRect.bottom) * 0.5f;
                        zoomFlowchartAt(static_cast<size_t>(fcIdx), cx, cy, (btn == 2) ? 1.22f : (1.0f / 1.22f));
                    } else if (btn == 3) {
                        st.userModifiedView = false;
                        fitFlowchartToCanvas(static_cast<size_t>(fcIdx), s);
                    }
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }

                if (ptInRectF(st.canvasRect, xPx, yPx)) {
                    int nodeIdx = -1, srcLine = -1;
                    hitTestFlowchartCanvas(static_cast<size_t>(fcIdx), xPx, yPx, nodeIdx, srcLine);
                    SetCapture(wnd);
                    panningMindmap = true;
                    panningIsFlowchart = true;
                    movedDuringPan = false;
                    panMindmapIdx = static_cast<size_t>(fcIdx);
                    panStartClientPt = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    panStartX = st.panX;
                    panStartY = st.panY;
                    pressedMindmapNodeId = 0;
                    pressedFlowNodeIdx = nodeIdx;
                    pressedMindmapSourceLine = srcLine;
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }

            if (activeMindmapBlock >= 0) {
                activeMindmapBlock = -1;
            }

            SetCapture(wnd);
            selecting = true;
            movedDuringPress = false;
            pressClientPt = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            selAnchor = hitTestDoc(xPx, yPx);
            selFocus = selAnchor;
            backbufferValid = false;
            InvalidateRect(wnd, nullptr, FALSE);
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            SetFocus(wnd);
            const float xPx = static_cast<float>(GET_X_LPARAM(lParam));
            const float yPx = static_cast<float>(GET_Y_LPARAM(lParam)) + scrollYPx;

            const int mmIdx = findMindmapAtDocPoint(xPx, yPx, true);
            if (mmIdx >= 0) {
                uint32_t toggleId = 0, nodeId = 0;
                int srcLine = -1;
                hitTestMindmapCanvas(static_cast<size_t>(mmIdx), xPx, yPx, toggleId, nodeId, srcLine);
                if (toggleId != 0) {
                    toggleMindmapNodeCollapse(static_cast<size_t>(mmIdx), toggleId);
                } else if (nodeId != 0) {
                    toggleMindmapNodeCollapse(static_cast<size_t>(mmIdx), nodeId);
                } else {
                    auto& st = mindmapStates[static_cast<size_t>(mmIdx)];
                    st.userModifiedView = false;
                    fitMindmapToCanvas(static_cast<size_t>(mmIdx), currentDpi() / 96.0f);
                }
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }
            const int fcIdx = findFlowchartAtDocPoint(xPx, yPx, true);
            if (fcIdx >= 0) {
                auto& st = flowchartStates[static_cast<size_t>(fcIdx)];
                st.userModifiedView = false;
                fitFlowchartToCanvas(static_cast<size_t>(fcIdx), currentDpi() / 96.0f);
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }

            const TextPos hit = hitTestDoc(xPx, yPx);
            if (hit.box >= 0 && hit.box < static_cast<int>(textBoxes.size())) {
                const auto& tb = textBoxes[static_cast<size_t>(hit.box)];
                const auto& txt = tb.displayText;
                if (tb.isMathBlock) {
                    selAnchor = {hit.box, 0};
                    selFocus = {hit.box, static_cast<uint32_t>(txt.size())};
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                } else if (!txt.empty()) {
                    uint32_t s = std::min(hit.pos, static_cast<uint32_t>(txt.size() - 1));
                    uint32_t e = s + 1;
                    auto isWordChar = [](wchar_t ch) {
                        return ch == kInlineObjectChar || (ch > 0x20 && ch != L',' && ch != L'.' &&
                            ch != L'(' && ch != L')' && ch != L'/' && ch != L'\uFF0C' && ch != L'\u3002' &&
                            ch != L'\uFF1A' && ch != L'\uFF1B');
                    };
                    if (txt[s] != kInlineObjectChar && isWordChar(txt[s])) {
                        while (s > 0 && isWordChar(txt[s - 1]) && txt[s - 1] != kInlineObjectChar) --s;
                        while (e < txt.size() && isWordChar(txt[e]) && txt[e] != kInlineObjectChar) ++e;
                    }
                    selAnchor = {hit.box, s};
                    selFocus = {hit.box, e};
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            const int mx = GET_X_LPARAM(lParam);
            const int my = GET_Y_LPARAM(lParam);
            const float xPx = static_cast<float>(mx);
            const float yPx = static_cast<float>(my) + scrollYPx;

            if (panningMindmap) {
                const int dx = mx - panStartClientPt.x;
                const int dy = my - panStartClientPt.y;
                if (std::abs(dx) > 3 || std::abs(dy) > 3) {
                    movedDuringPan = true;
                }
                if (movedDuringPan) {
                    if (panningIsFlowchart && panMindmapIdx < flowchartStates.size()) {
                        auto& st = flowchartStates[panMindmapIdx];
                        st.panX = panStartX + static_cast<float>(dx);
                        st.panY = panStartY + static_cast<float>(dy);
                        st.userModifiedView = true;
                    } else if (!panningIsFlowchart && panMindmapIdx < mindmapStates.size()) {
                        auto& st = mindmapStates[panMindmapIdx];
                        st.panX = panStartX + static_cast<float>(dx);
                        st.panY = panStartY + static_cast<float>(dy);
                        st.userModifiedView = true;
                    }
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
                return 0;
            }

            if (selecting) {
                if (std::abs(mx - pressClientPt.x) > 3 || std::abs(my - pressClientPt.y) > 3) {
                    movedDuringPress = true;
                }
                RECT rc{};
                GetClientRect(wnd, &rc);
                const float autoStep = 24.0f * (currentDpi() / 96.0f);
                if (my < 0) {
                    cancelSmoothScroll();
                    setScrollYPx(scrollYPx - autoStep, true);
                } else if (my > rc.bottom) {
                    cancelSmoothScroll();
                    setScrollYPx(scrollYPx + autoStep, true);
                }
                selFocus = hitTestDoc(xPx, yPx);
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }

            // Mind Map hover tracking
            bool mmHoverChanged = false;
            const int nextMmIdx = findMindmapAtDocPoint(xPx, yPx, false);
            if (nextMmIdx != hoveredMindmapIdx) {
                if (hoveredMindmapIdx >= 0 && hoveredMindmapIdx < static_cast<int>(mindmapStates.size())) {
                    auto& oldSt = mindmapStates[static_cast<size_t>(hoveredMindmapIdx)];
                    oldSt.hoveredBtn = -1;
                    oldSt.hoveredNodeId = 0;
                    oldSt.hoveredToggleNodeId = 0;
                }
                hoveredMindmapIdx = nextMmIdx;
                mmHoverChanged = true;
            }
            if (nextMmIdx >= 0) {
                if (hoveredFlowchartIdx >= 0 && hoveredFlowchartIdx < static_cast<int>(flowchartStates.size())) {
                    flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)].hoveredBtn = -1;
                    flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)].hoveredNodeIdx = -1;
                    hoveredFlowchartIdx = -1;
                    mmHoverChanged = true;
                }
                auto& st = mindmapStates[static_cast<size_t>(nextMmIdx)];
                const int nextBtn = hitTestMindmapToolbar(static_cast<size_t>(nextMmIdx), xPx, yPx);
                uint32_t nextToggle = 0, nextNode = 0;
                int unusedLine = -1;
                if (nextBtn < 0) {
                    hitTestMindmapCanvas(static_cast<size_t>(nextMmIdx), xPx, yPx, nextToggle, nextNode, unusedLine);
                }
                if (nextBtn != st.hoveredBtn || nextToggle != st.hoveredToggleNodeId || nextNode != st.hoveredNodeId) {
                    st.hoveredBtn = nextBtn;
                    st.hoveredToggleNodeId = nextToggle;
                    st.hoveredNodeId = nextNode;
                    mmHoverChanged = true;
                }
                if (!trackingMouseLeave) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
                    TrackMouseEvent(&tme);
                    trackingMouseLeave = true;
                }
                const bool hand = (nextBtn >= 0 || nextToggle != 0 || nextNode != 0);
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                if (mmHoverChanged) {
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
                return 0;
            }

            // Flowchart hover tracking
            const int nextFcIdx = findFlowchartAtDocPoint(xPx, yPx, false);
            if (nextFcIdx != hoveredFlowchartIdx) {
                if (hoveredFlowchartIdx >= 0 && hoveredFlowchartIdx < static_cast<int>(flowchartStates.size())) {
                    auto& oldSt = flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)];
                    oldSt.hoveredBtn = -1;
                    oldSt.hoveredNodeIdx = -1;
                }
                hoveredFlowchartIdx = nextFcIdx;
                mmHoverChanged = true;
            }
            if (nextFcIdx >= 0) {
                auto& st = flowchartStates[static_cast<size_t>(nextFcIdx)];
                const int nextBtn = hitTestFlowchartToolbar(static_cast<size_t>(nextFcIdx), xPx, yPx);
                int nextNodeIdx = -1, unusedLine = -1;
                if (nextBtn < 0) {
                    hitTestFlowchartCanvas(static_cast<size_t>(nextFcIdx), xPx, yPx, nextNodeIdx, unusedLine);
                }
                if (nextBtn != st.hoveredBtn || nextNodeIdx != st.hoveredNodeIdx) {
                    st.hoveredBtn = nextBtn;
                    st.hoveredNodeIdx = nextNodeIdx;
                    mmHoverChanged = true;
                }
                if (!trackingMouseLeave) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
                    TrackMouseEvent(&tme);
                    trackingMouseLeave = true;
                }
                const bool hand = (nextBtn >= 0 || nextNodeIdx >= 0);
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                if (mmHoverChanged) {
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
                return 0;
            }

            const int nextCopy = hitTestCopyButton(xPx, yPx);
            std::wstring href;
            if (nextCopy < 0) hitTestDoc(xPx, yPx, &href);

            if (mmHoverChanged || nextCopy != hoveredCopyBlock || href != hoveredHref) {
                const bool copyChanged = (nextCopy != hoveredCopyBlock);
                hoveredCopyBlock = nextCopy;
                hoveredHref = std::move(href);
                const bool hand = !hoveredHref.empty() || hoveredCopyBlock >= 0;
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_IBEAM));
                if (mmHoverChanged || copyChanged) {
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (panningMindmap) {
                const bool wasClick = !movedDuringPan;
                const bool isFlow = panningIsFlowchart;
                const size_t mmIdx = panMindmapIdx;
                const uint32_t clickedNodeId = pressedMindmapNodeId;
                const int clickedFlowIdx = pressedFlowNodeIdx;
                const int clickedLine = pressedMindmapSourceLine;
                panningMindmap = false;
                panningIsFlowchart = false;
                movedDuringPan = false;
                pressedMindmapNodeId = 0;
                pressedFlowNodeIdx = -1;
                pressedMindmapSourceLine = -1;
                if (GetCapture() == wnd) ReleaseCapture();

                if (wasClick) {
                    if (isFlow && clickedFlowIdx >= 0 && mmIdx < flowchartStates.size()) {
                        flowchartStates[mmIdx].activeNodeIdx = clickedFlowIdx;
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        if (clickedLine >= 0 && sourceLineCallback) {
                            sourceLineCallback(clickedLine);
                        }
                    } else if (!isFlow && clickedNodeId != 0 && mmIdx < mindmapStates.size()) {
                        mindmapStates[mmIdx].activeNodeId = clickedNodeId;
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        if (clickedLine >= 0 && sourceLineCallback) {
                            sourceLineCallback(clickedLine);
                        }
                    }
                }
                return 0;
            }

            const bool wasSelecting = selecting;
            const bool wasClick = wasSelecting && !movedDuringPress;
            selecting = false;
            if (GetCapture() == wnd) ReleaseCapture();
            if (wasClick) {
                const float xPx = static_cast<float>(GET_X_LPARAM(lParam));
                const float yPx = static_cast<float>(GET_Y_LPARAM(lParam)) + scrollYPx;
                std::wstring href;
                hitTestDoc(xPx, yPx, &href);
                if (href.rfind(L"http://", 0) == 0 || href.rfind(L"https://", 0) == 0 ||
                    href.rfind(L"mailto:", 0) == 0) {
                    ShellExecuteW(wnd, L"open", href.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
            }
            return 0;
        }

        case WM_CAPTURECHANGED:
            selecting = false;
            panningMindmap = false;
            return 0;

        case WM_MOUSELEAVE:
            trackingMouseLeave = false;
            {
                bool needRepaint = false;
                if (hoveredMindmapIdx >= 0 && hoveredMindmapIdx < static_cast<int>(mindmapStates.size())) {
                    auto& st = mindmapStates[static_cast<size_t>(hoveredMindmapIdx)];
                    st.hoveredBtn = -1;
                    st.hoveredNodeId = 0;
                    st.hoveredToggleNodeId = 0;
                    hoveredMindmapIdx = -1;
                    needRepaint = true;
                }
                if (hoveredFlowchartIdx >= 0 && hoveredFlowchartIdx < static_cast<int>(flowchartStates.size())) {
                    auto& st = flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)];
                    st.hoveredBtn = -1;
                    st.hoveredNodeIdx = -1;
                    hoveredFlowchartIdx = -1;
                    needRepaint = true;
                }
                if (needRepaint) {
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
            }
            return 0;

        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrl && wParam == 'C') {
                copySelectionToClipboard();
                return 0;
            }
            if (ctrl && wParam == 'A') {
                if (!textBoxes.empty()) {
                    selAnchor = {0, 0};
                    selFocus = {
                        static_cast<int>(textBoxes.size()) - 1,
                        static_cast<uint32_t>(textBoxes.back().displayText.size()),
                    };
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
                return 0;
            }
            const double lineStep = 36.0 * (currentDpi() / 96.0);
            switch (wParam) {
            case VK_UP: smoothScrollBy(-lineStep, false); return 0;
            case VK_DOWN: smoothScrollBy(lineStep, false); return 0;
            case VK_PRIOR: smoothScrollBy(-static_cast<double>(viewHeightPx) * 0.85, false); return 0;
            case VK_NEXT: smoothScrollBy(static_cast<double>(viewHeightPx) * 0.85, false); return 0;
            case VK_HOME: smoothScrollTo(0.0, false, true); return 0;
            case VK_END: smoothScrollTo(static_cast<double>(maxScrollPx()), false, true); return 0;
            default: break;
            }
            return DefWindowProcW(wnd, msg, wParam, lParam);
        }

        case WM_DESTROY:
            cancelSmoothScroll();
            KillTimer(wnd, kCopyFeedbackTimerId);
            KillTimer(wnd, kPaintRetryTimerId);
            discardDeviceResources();
            backbuffer.reset();
            return 0;

        case WM_NCDESTROY:
            SetWindowLongPtrW(wnd, GWLP_USERDATA, 0);
            hwnd = nullptr;
            return DefWindowProcW(wnd, msg, wParam, lParam);

        default:
            return DefWindowProcW(wnd, msg, wParam, lParam);
        }
    }

    void applyMarkdownContent(std::string_view utf8, ParsedDocument* preParsed) {
        const bool hadPlaceholder = loadingPlaceholder;
        loadingPlaceholder = false;
        if (!preParsed && !hadPlaceholder && hasParsedSource && sourceUtf8 == utf8) {
            if (hwnd && (blocksDirty || reflowDirty)) {
                backbufferValid = false;
                resetPaintRetry();
                syncLayoutAndScrollBar();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return;
        }
        hasParsedSource = true;
        if (utf8.empty()) {
            std::string().swap(sourceUtf8);
            std::vector<BlockAst>().swap(parsed.blocks);
            parsed.quoteCallouts.clear();
            parsed.quoteOuterListDepth.clear();
            astBlocksLoaded = false;
            std::vector<LaidOutTextBox>().swap(textBoxes);
            std::vector<PreparedBlock>().swap(preparedBlocks);
            std::vector<VisualItem>().swap(visuals);
            std::vector<CopyButtonHit>().swap(copyButtons);
            std::vector<MindmapRuntimeState>().swap(mindmapStates);
            std::vector<FlowchartRuntimeState>().swap(flowchartStates);
        } else {
            sourceUtf8.assign(utf8.data(), utf8.size());
            if (sourceUtf8.capacity() > 65536u && utf8.size() * 4u < sourceUtf8.capacity()) {
                sourceUtf8.shrink_to_fit();
            }
            if (preParsed) {
                parsed = std::move(*preParsed);
            } else {
                parsed = parseMarkdownDoc(sourceUtf8, englishUi);
            }
            astBlocksLoaded = true;
        }
        selAnchor = {};
        selFocus = {};
        hoveredHref.clear();
        hoveredCopyBlock = -1;
        copiedBlock = -1;
        panningMindmap = false;
        panningIsFlowchart = false;
        hoveredMindmapIdx = -1;
        hoveredFlowchartIdx = -1;
        blocksDirty = true;
        reflowDirty = true;
        backbufferValid = false;
        resetPaintRetry();
        if (hwnd) {
            syncLayoutAndScrollBar();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    static LRESULT CALLBACK wndProc(HWND wnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(wnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
            SetWindowLongPtrW(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd = wnd;
        }
        return self ? self->handleMessage(wnd, msg, wParam, lParam) : DefWindowProcW(wnd, msg, wParam, lParam);
    }
};

// MarkdownPreview 对外公开接口（生命周期、内容/主题/字体更新、滚动同步与 DPI 响应）
// ---------------------------------------------------------------------------
// Public MarkdownPreview API
// ---------------------------------------------------------------------------

struct ParsedMarkdownDoc::Data {
    ParsedDocument doc;
};

ParsedMarkdownDoc::ParsedMarkdownDoc() = default;
ParsedMarkdownDoc::~ParsedMarkdownDoc() = default;
ParsedMarkdownDoc::ParsedMarkdownDoc(ParsedMarkdownDoc&&) noexcept = default;
ParsedMarkdownDoc& ParsedMarkdownDoc::operator=(ParsedMarkdownDoc&&) noexcept = default;

void ParsedMarkdownDoc::reset() noexcept {
    data.reset();
}

ParsedMarkdownDoc parseMarkdownDocument(std::string_view utf8, bool englishUi) {
    ParsedMarkdownDoc out;
    out.data = std::make_unique<ParsedMarkdownDoc::Data>();
    out.data->doc = parseMarkdownDoc(utf8, englishUi);
    return out;
}

MarkdownPreview::MarkdownPreview() : impl_(std::make_unique<Impl>()) {}

MarkdownPreview::~MarkdownPreview() {
    if (impl_ && impl_->hwnd && IsWindow(impl_->hwnd)) {
        DestroyWindow(impl_->hwnd);
    }
}

bool MarkdownPreview::create(
    HWND parent,
    HINSTANCE instance,
    int controlId,
    const MaterialPalette& palette,
    int baseFontPt,
    const ResolvedFonts& fonts,
    bool englishUi,
    bool limitLineWidth) {
    impl_->instance = instance;
    impl_->palette = palette;
    impl_->baseFontPt = std::clamp(baseFontPt, 9, 22);
    impl_->fonts = fonts;
    impl_->englishUi = englishUi;
    impl_->limitLineWidth = limitLineWidth;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = Impl::wndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
        wc.lpszClassName = kPreviewClass;
        SetLastError(0);
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
        registered = true;
    }

    HWND wnd = CreateWindowExW(
        0,
        kPreviewClass,
        nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP,
        0, 0, 1, 1,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(controlId)),
        instance,
        impl_.get());
    if (!wnd) return false;

    impl_->hwnd = wnd;
    SetWindowTheme(wnd, palette.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    return true;
}

void MarkdownPreview::configureInitial(
    const ResolvedFonts& fonts,
    bool englishUi,
    bool limitLineWidth,
    std::string_view utf8) {
    if (!impl_) return;
    impl_->deferLayoutSync = true;
    impl_->fonts = fonts;
    impl_->englishUi = englishUi;
    impl_->limitLineWidth = limitLineWidth;
    impl_->hasParsedSource = true;
    impl_->sourceUtf8.assign(utf8.data(), utf8.size());
    impl_->parsed = parseMarkdownDoc(impl_->sourceUtf8, impl_->englishUi);
    impl_->astBlocksLoaded = !utf8.empty();
    impl_->selAnchor = {};
    impl_->selFocus = {};
    impl_->hoveredHref.clear();
    impl_->hoveredCopyBlock = -1;
    impl_->copiedBlock = -1;
    impl_->panningMindmap = false;
    impl_->panningIsFlowchart = false;
    impl_->hoveredMindmapIdx = -1;
    impl_->hoveredFlowchartIdx = -1;
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    impl_->deferLayoutSync = false;
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

HWND MarkdownPreview::hwnd() const {
    return impl_ ? impl_->hwnd : nullptr;
}

void MarkdownPreview::setMarkdown(std::string_view utf8) {
    if (!impl_) return;
    impl_->applyMarkdownContent(utf8, nullptr);
}

void MarkdownPreview::setParsedMarkdown(std::string_view utf8, ParsedMarkdownDoc&& parsed) {
    if (!impl_) return;
    ParsedDocument* pre = parsed.data ? &parsed.data->doc : nullptr;
    impl_->applyMarkdownContent(utf8, pre);
    parsed.data.reset();
}

void MarkdownPreview::setLoadingPlaceholder(bool loading) {
    if (!impl_ || impl_->loadingPlaceholder == loading) return;
    impl_->loadingPlaceholder = loading;
    if (loading) {
        std::vector<LaidOutTextBox>().swap(impl_->textBoxes);
        std::vector<PreparedBlock>().swap(impl_->preparedBlocks);
        std::vector<VisualItem>().swap(impl_->visuals);
        std::vector<CopyButtonHit>().swap(impl_->copyButtons);
    }
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setTheme(const MaterialPalette& palette) {
    if (!impl_) return;
    impl_->palette = palette;
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        SetWindowTheme(impl_->hwnd, palette.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setRequireOpaqueAlpha(bool require) {
    if (!impl_ || impl_->requireOpaqueAlpha == require) return;
    impl_->requireOpaqueAlpha = require;
    if (require && !impl_->backbufferOpaque) {
        impl_->backbufferValid = false;
        impl_->lastPaintCommitted = false;
        if (impl_->hwnd && IsWindow(impl_->hwnd)) {
            InvalidateRect(impl_->hwnd, nullptr, FALSE);
        }
    }
}

void MarkdownPreview::setEnglishUi(bool english) {
    if (!impl_ || impl_->englishUi == english) return;
    impl_->englishUi = english;
    impl_->parsed = parseMarkdownDoc(impl_->sourceUtf8, impl_->englishUi);
    impl_->astBlocksLoaded = !impl_->sourceUtf8.empty();
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setLimitLineWidth(bool limit) {
    if (!impl_ || impl_->limitLineWidth == limit) return;
    impl_->limitLineWidth = limit;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setFontSizePt(int pt) {
    if (!impl_) return;
    const int clamped = std::clamp(pt, 9, 22);
    if (impl_->baseFontPt == clamped) return;
    impl_->baseFontPt = clamped;
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setFonts(const ResolvedFonts& fonts) {
    if (!impl_ || impl_->fonts == fonts) return;
    impl_->fonts = fonts;
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setScrollCallback(std::function<void()> cb) {
    if (impl_) impl_->scrollCallback = std::move(cb);
}

void MarkdownPreview::setScrollMetricsCallback(std::function<void(bool userActivity)> cb) {
    if (impl_) impl_->scrollMetricsCallback = std::move(cb);
}

void MarkdownPreview::setSourceLineCallback(std::function<void(int)> cb) {
    if (impl_) impl_->sourceLineCallback = std::move(cb);
}

double MarkdownPreview::scrollRatio() const {
    if (!impl_) return 0.0;
    const float maxS = impl_->maxScrollPx();
    if (maxS <= 0.5f) return 0.0;
    return std::clamp(static_cast<double>(impl_->scrollYPx / maxS), 0.0, 1.0);
}

float MarkdownPreview::scrollYPx() const {
    return impl_ ? impl_->scrollYPx : 0.0f;
}

float MarkdownPreview::maxScrollPx() const {
    return impl_ ? impl_->maxScrollPx() : 0.0f;
}

float MarkdownPreview::contentHeightPx() const {
    return impl_ ? impl_->contentHeightPx : 0.0f;
}

float MarkdownPreview::viewportHeightPx() const {
    return impl_ ? static_cast<float>(impl_->viewHeightPx) : 1.0f;
}

void MarkdownPreview::setScrollRatio(double ratio, bool animate) {
    if (!impl_) return;
    impl_->syncLayoutAndScrollBar();
    const float maxS = impl_->maxScrollPx();
    const double target = std::clamp(ratio, 0.0, 1.0) * static_cast<double>(maxS);
    if (!animate && !impl_->smoothActive && std::abs(target - static_cast<double>(impl_->scrollYPx)) <= 0.5) {
        return;
    }
    if (animate) {
        impl_->smoothScrollTo(target, false, false);
        return;
    }
    impl_->cancelSmoothScroll();
    impl_->suppressScrollCb = true;
    impl_->setScrollYPx(static_cast<float>(target), false);
    impl_->suppressScrollCb = false;
}

void MarkdownPreview::resetScroll() {
    if (!impl_) return;
    impl_->cancelSmoothScroll();
    impl_->suppressScrollCb = true;
    impl_->setScrollYPx(0.0f, false);
    impl_->suppressScrollCb = false;
}

void MarkdownPreview::onDpiChanged() {
    if (!impl_ || !impl_->hwnd) return;
    impl_->cachedFrameIntervalMs = 0;
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->lastPaintCommitted = false;
    impl_->resetPaintRetry();
    impl_->syncLayoutAndScrollBar();
    InvalidateRect(impl_->hwnd, nullptr, FALSE);
}

void MarkdownPreview::releaseTransientBuffers(bool releaseDeviceTarget) {
    if (!impl_) return;
    impl_->backbuffer.reset();
    impl_->backbufferValid = false;
    impl_->backbufferOpaque = false;
    impl_->backbufferW = 0;
    impl_->backbufferH = 0;
    impl_->backbufferScrollY = -1.0f;
    impl_->lastPaintedW = 0;
    impl_->lastPaintedH = 0;
    impl_->lastPaintCommitted = false;
    if (releaseDeviceTarget) {
        impl_->discardDeviceResources();
    }
}

bool MarkdownPreview::blitBackbuffer(HDC destDc, int destX, int destY, int srcX, int srcY, int w, int h) const {
    if (!impl_ || !impl_->hwnd || !destDc || w <= 0 || h <= 0) return false;
    if (!impl_->backbufferValid || impl_->blocksDirty || impl_->reflowDirty) return false;
    RECT rc{};
    GetClientRect(impl_->hwnd, &rc);
    const int curW = static_cast<int>(rc.right - rc.left);
    const int curH = static_cast<int>(rc.bottom - rc.top);
    if (curW <= 0 || curH <= 0 || impl_->backbufferW != curW || impl_->backbufferH != curH) return false;
    if (std::abs(impl_->backbufferScrollY - impl_->scrollYPx) > 0.5f) return false;
    HDC memDc = impl_->backbuffer.dc();
    if (!memDc) return false;
    if (srcX < 0) {
        destX -= srcX;
        w += srcX;
        srcX = 0;
    }
    if (srcY < 0) {
        destY -= srcY;
        h += srcY;
        srcY = 0;
    }
    w = std::min(w, curW - srcX);
    h = std::min(h, curH - srcY);
    if (w <= 0 || h <= 0) return false;
    GdiFlush();
    return BitBlt(destDc, destX, destY, w, h, memDc, srcX, srcY, SRCCOPY) != FALSE;
}

bool MarkdownPreview::renderToDc(HDC destDc, int destX, int destY, int width, int height, bool ensureOpaqueAlpha) {
    if (!impl_ || !destDc || width <= 0 || height <= 0) return false;
    if (impl_->backbufferValid && !impl_->blocksDirty && !impl_->reflowDirty &&
        impl_->backbufferW == width && impl_->backbufferH == height &&
        std::abs(impl_->backbufferScrollY - impl_->scrollYPx) <= 0.5f) {
        HDC memDc = impl_->backbuffer.dc();
        if (memDc) {
            if (ensureOpaqueAlpha && !impl_->backbufferOpaque) {
                impl_->backbuffer.makeOpaque(width, height);
                impl_->backbufferOpaque = true;
            }
            GdiFlush();
            if (BitBlt(destDc, destX, destY, width, height, memDc, 0, 0, SRCCOPY) != FALSE) {
                return true;
            }
        }
    }
    impl_->paintToDc(destDc, width, height, ensureOpaqueAlpha, false, destX, destY);
    return true;
}

uint64_t MarkdownPreview::committedPaintSeq() const {
    return impl_ ? impl_->committedPaintSeq : 0;
}

bool MarkdownPreview::hasCommittedFrameForSize(int width, int height) const {
    if (!impl_ || !impl_->hwnd || width <= 0 || height <= 0) return false;
    return impl_->lastPaintCommitted &&
           impl_->lastPaintedW == width &&
           impl_->lastPaintedH == height;
}

// ---------------------------------------------------------------------------
// PDF 导出管线辅助（打印状态监听、安全文件落盘、智能分页与双路径导出）
// ---------------------------------------------------------------------------

namespace {

constexpr GUID kClsidPrintDocPkgFactory = {
    0x348ef17d, 0x6c81, 0x4982, {0x92, 0xb4, 0xee, 0x18, 0x8a, 0x43, 0x86, 0x7a}
};

struct PdfPageSlice {
    float startY = 0.0f;
    float endY = 0.0f;
};

// 监听 IPrintDocumentPackageTarget 异步打印包状态事件，用于在打印管线完全写出 PDF 后安全唤醒等待线程
class PrintPackageStatusSink final : public IPrintDocumentPackageStatusEvent {
public:
    PrintPackageStatusSink() : doneEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~PrintPackageStatusSink() {
        if (doneEvent_) CloseHandle(doneEvent_);
    }

    HANDLE eventHandle() const { return doneEvent_; }
    PrintDocumentPackageCompletion completion() const { return completion_.load(std::memory_order_acquire); }
    HRESULT packageError() const { return packageError_.load(std::memory_order_acquire); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDispatch) ||
            riid == __uuidof(IPrintDocumentPackageStatusEvent)) {
            *ppv = static_cast<IPrintDocumentPackageStatusEvent*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refs_;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* pctinfo) override {
        if (pctinfo) *pctinfo = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo** ppTInfo) override {
        if (ppTInfo) *ppTInfo = nullptr;
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE PackageStatusUpdated(PrintDocumentPackageStatus* packageStatus) override {
        if (packageStatus) {
            packageError_.store(packageStatus->PackageStatus, std::memory_order_release);
            completion_.store(packageStatus->Completion, std::memory_order_release);
            if (packageStatus->Completion == PrintDocumentPackageCompletion_Completed ||
                packageStatus->Completion == PrintDocumentPackageCompletion_Canceled ||
                packageStatus->Completion == PrintDocumentPackageCompletion_Failed) {
                if (doneEvent_) SetEvent(doneEvent_);
            }
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1};
    HANDLE doneEvent_ = nullptr;
    std::atomic<PrintDocumentPackageCompletion> completion_{PrintDocumentPackageCompletion_InProgress};
    std::atomic<HRESULT> packageError_{S_OK};
};

std::wstring formatWin32ErrorMsg(DWORD code, bool english) {
    if (code == 0) return english ? L"Unknown system error." : L"\u672A\u77E5\u7CFB\u7EDF\u9519\u8BEF\u3002";
    wchar_t* msgBuf = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD len = FormatMessageW(flags, nullptr, code, 0, reinterpret_cast<LPWSTR>(&msgBuf), 0, nullptr);
    std::wstring res;
    if (len > 0 && msgBuf) {
        res.assign(msgBuf, len);
        while (!res.empty() && (res.back() == L'\r' || res.back() == L'\n' || res.back() == L' ')) {
            res.pop_back();
        }
    }
    if (msgBuf) LocalFree(msgBuf);
    if (res.empty()) {
        res = (english ? L"Error code " : L"\u9519\u8BEF\u7801 ") + std::to_wstring(code);
    }
    return res;
}

bool writeBytesToFile(const std::wstring& path, const void* data, size_t size, bool english, std::wstring& errorOut) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        errorOut = formatWin32ErrorMsg(GetLastError(), english);
        return false;
    }

    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t writtenTotal = 0;
    while (writtenTotal < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - writtenTotal, 4u * 1024u * 1024u));
        DWORD written = 0;
        if (!WriteFile(file, ptr + writtenTotal, chunk, &written, nullptr) || written == 0) {
            const DWORD err = GetLastError();
            CloseHandle(file);
            DeleteFileW(path.c_str());
            errorOut = formatWin32ErrorMsg(err, english);
            return false;
        }
        writtenTotal += written;
    }
    FlushFileBuffers(file);
    CloseHandle(file);
    return true;
}

bool validatePdfBuffer(const char* data, size_t size) {
    if (!data || size < 128) return false;
    if (std::memcmp(data, "%PDF-", 5) != 0) return false;
    const size_t tailLen = std::min<size_t>(size, 128);
    const std::string_view tail(data + (size - tailLen), tailLen);
    return tail.find("%%EOF") != std::string_view::npos;
}

bool replaceFileAtomically(const std::wstring& tempPath, const std::wstring& targetPath, bool english, std::wstring& errorOut) {
    DWORD lastErr = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (MoveFileExW(tempPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        lastErr = GetLastError();
        if (lastErr != ERROR_SHARING_VIOLATION && lastErr != ERROR_ACCESS_DENIED && lastErr != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(static_cast<DWORD>(15 * (attempt + 1)));
    }
    DeleteFileW(tempPath.c_str());
    errorOut = formatWin32ErrorMsg(lastErr, english);
    return false;
}

} // namespace

// PDF 导出内部辅助集合（作为 MarkdownPreview::Impl 友元直接复用排版与绘制管线）
struct PdfExportHelper {
// 智能分页算法：多轮迭代收敛每页截断位置，尽量避免腰斩图表/公式/代码块/表格行与单行文本，
// 并将页尾无正文的孤立标题或 Callout 头部推至下一页顶部
static std::vector<PdfPageSlice> computePdfPages(const MarkdownPreview::Impl& impl, float printableH, float scale) {
    std::vector<PdfPageSlice> pages;
    const float docH = std::max(1.0f, impl.contentHeightPx);
    const float minAdvance = 24.0f * scale;
    const float orphanMargin = 48.0f * scale;

    float curY = 0.0f;
    while (curY < docH - 0.5f) {
        if (curY + printableH >= docH - 0.5f) {
            pages.push_back({curY, docH});
            break;
        }

        float splitY = curY + printableH;
        for (int pass = 0; pass < 4; ++pass) {
            const float prevSplitY = splitY;
            for (const auto& v : impl.visuals) {
                if (v.kind == VisualItem::Kind::QuoteCard) continue;
                if (v.rect.bottom <= curY + 0.5f || v.rect.top >= splitY - 0.5f) continue;
                if (v.rect.bottom <= splitY + 0.5f) continue;

                const float itemH = v.rect.bottom - v.rect.top;
                switch (v.kind) {
                case VisualItem::Kind::HeadingRule:
                case VisualItem::Kind::HrLine:
                case VisualItem::Kind::ListBullet:
                case VisualItem::Kind::ListNumber:
                case VisualItem::Kind::TaskBox:
                case VisualItem::Kind::CalloutHeader:
                case VisualItem::Kind::MathBlockCard:
                case VisualItem::Kind::MindmapCard:
                case VisualItem::Kind::FlowchartCard:
                    if (v.rect.top > curY + minAdvance && itemH <= printableH) {
                        splitY = std::min(splitY, v.rect.top);
                    }
                    break;

                case VisualItem::Kind::CodeBlockCard:
                    if (v.rect.top > curY + minAdvance && itemH <= printableH * 0.85f) {
                        splitY = std::min(splitY, v.rect.top);
                    } else if (v.rect.top > curY + minAdvance && splitY < v.headerBottomY + 24.0f * scale) {
                        splitY = std::min(splitY, v.rect.top);
                    }
                    break;

                case VisualItem::Kind::TableFrame:
                    if (v.rect.top > curY + minAdvance && itemH <= printableH * 0.85f) {
                        splitY = std::min(splitY, v.rect.top);
                    } else if (!v.rowYs.empty()) {
                        float bestRowY = -1.0f;
                        for (float ry : v.rowYs) {
                            if (ry <= splitY + 0.5f && ry > curY + minAdvance) {
                                bestRowY = ry;
                            }
                        }
                        if (bestRowY <= v.headerBottomY + 1.0f && v.rect.top > curY + minAdvance) {
                            splitY = std::min(splitY, v.rect.top);
                        } else if (bestRowY > curY + minAdvance) {
                            splitY = std::min(splitY, bestRowY);
                        }
                    }
                    break;

                case VisualItem::Kind::TextBoxRef: {
                    if (v.textBoxIndex >= impl.textBoxes.size()) break;
                    const auto& tb = impl.textBoxes[v.textBoxIndex];
                    if (tb.isTableCell) break;
                    if (v.isHeading && v.rect.top > curY + minAdvance && itemH <= printableH) {
                        splitY = std::min(splitY, v.rect.top);
                        break;
                    }
                    if (!tb.layout) break;
                    UINT32 lineCount = 0;
                    tb.layout->GetLineMetrics(nullptr, 0, &lineCount);
                    if (lineCount == 0) break;
                    std::vector<DWRITE_LINE_METRICS> lines(lineCount);
                    if (FAILED(tb.layout->GetLineMetrics(lines.data(), lineCount, &lineCount)) || lineCount == 0) break;
                    float ly = tb.y;
                    float lastFitBottom = -1.0f;
                    for (UINT32 li = 0; li < lineCount; ++li) {
                        const float nextLy = ly + lines[li].height;
                        if (nextLy <= splitY + 0.5f) {
                            lastFitBottom = nextLy;
                        } else {
                            break;
                        }
                        ly = nextLy;
                    }
                    if (lastFitBottom < 0.0f) {
                        if (tb.y > curY + minAdvance) {
                            splitY = std::min(splitY, tb.y);
                        }
                    } else if (lastFitBottom > curY + minAdvance) {
                        splitY = std::min(splitY, lastFitBottom);
                    }
                    break;
                }

                default:
                    break;
                }
            }

            // Pull orphan headings / callout headers near the bottom onto the next page
            for (const auto& v : impl.visuals) {
                const bool isHeaderItem = (v.kind == VisualItem::Kind::TextBoxRef && v.isHeading) ||
                                          (v.kind == VisualItem::Kind::CalloutHeader);
                if (!isHeaderItem) continue;
                if (v.rect.top > curY + minAdvance && v.rect.bottom <= splitY + 0.5f &&
                    (splitY - v.rect.bottom) < orphanMargin) {
                    bool hasBodyBelow = false;
                    for (const auto& other : impl.visuals) {
                        if (&other == &v) continue;
                        if (other.kind == VisualItem::Kind::QuoteCard || other.kind == VisualItem::Kind::HeadingRule) continue;
                        if (other.rect.top >= v.rect.bottom - 1.0f && other.rect.bottom <= splitY + 0.5f) {
                            hasBodyBelow = true;
                            break;
                        }
                    }
                    if (!hasBodyBelow) {
                        splitY = std::min(splitY, v.rect.top);
                    }
                }
            }

            if (std::abs(splitY - prevSplitY) < 0.5f) break;
        }

        if (splitY <= curY + 16.0f * scale) {
            splitY = std::min(docH, curY + printableH);
        }
        pages.push_back({curY, splitY});
        curY = splitY;
    }

    if (pages.empty()) {
        pages.push_back({0.0f, docH});
    }
    return pages;
}

template <typename Fn>
static Fn loadSystemProc(HMODULE mod, const char* name) {
    if (!mod) return nullptr;
    const FARPROC raw = GetProcAddress(mod, name);
    Fn fn = nullptr;
    if (raw) {
        std::memcpy(&fn, &raw, sizeof(fn));
    }
    return fn;
}

static bool hasMicrosoftPrintToPdfPrinter() {
    static HMODULE winspool = LoadLibraryExW(L"winspool.drv", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using OpenPrinterWFn = BOOL(WINAPI*)(LPWSTR, LPHANDLE, LPPRINTER_DEFAULTSW);
    using ClosePrinterFn = BOOL(WINAPI*)(HANDLE);
    static const auto openPrinter = loadSystemProc<OpenPrinterWFn>(winspool, "OpenPrinterW");
    static const auto closePrinter = loadSystemProc<ClosePrinterFn>(winspool, "ClosePrinter");
    if (!openPrinter || !closePrinter) return false;

    HANDLE printer = nullptr;
    if (!openPrinter(const_cast<LPWSTR>(L"Microsoft Print to PDF"), &printer, nullptr) || !printer) {
        return false;
    }
    closePrinter(printer);
    return true;
}

static ComPtr<IStream> createA4PrintTicketStream() {
    static constexpr char kTicket[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<psf:PrintTicket xmlns:psf=\"http://schemas.microsoft.com/windows/2003/08/printing/printschemaframework\" "
        "xmlns:psk=\"http://schemas.microsoft.com/windows/2003/08/printing/printschemakeywords\" "
        "xmlns:xsd=\"http://www.w3.org/2001/XMLSchema\" "
        "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" version=\"1\">"
        "<psf:Feature name=\"psk:PageMediaSize\">"
        "<psf:Option name=\"psk:ISOA4\">"
        "<psf:ScoredProperty name=\"psk:MediaSizeWidth\"><psf:Value xsi:type=\"xsd:integer\">210000</psf:Value></psf:ScoredProperty>"
        "<psf:ScoredProperty name=\"psk:MediaSizeHeight\"><psf:Value xsi:type=\"xsd:integer\">297000</psf:Value></psf:ScoredProperty>"
        "</psf:Option>"
        "</psf:Feature>"
        "<psf:Feature name=\"psk:PageOrientation\">"
        "<psf:Option name=\"psk:Portrait\"/>"
        "</psf:Feature>"
        "</psf:PrintTicket>";
    ComPtr<IStream> st;
    st.reset(SHCreateMemStream(reinterpret_cast<const BYTE*>(kTicket), static_cast<UINT>(sizeof(kTicket) - 1)));
    return st;
}

static void drawPdfPageFooter(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    IDWriteTextFormat* footerFmt,
    COLORREF mutedColor,
    float pageW,
    float footerTop,
    float footerBottom,
    size_t pageIndex,
    size_t pageCount) {
    if (!rt || !br || !footerFmt || pageCount == 0) return;
    const std::wstring label = std::to_wstring(pageIndex + 1) + L" / " + std::to_wstring(pageCount);
    const D2D1_RECT_F rc = makeRectF(0.0f, footerTop, pageW, footerBottom);
    br->SetColor(toD2dColor(mutedColor, 0.72f));
    rt->DrawText(label.c_str(), static_cast<UINT32>(label.size()), footerFmt, &rc, br);
}

// PDF 导出主路径：基于 WARP D3D11 + Direct2D 1.1 ID2D1CommandList + ID2D1PrintControl，
// 借由 Microsoft Print to PDF 输出到内存 IStream 生成可选中文本的矢量 PDF，再落盘至临时文件
static bool exportPdfViaD2DPrintControl(
    std::string_view utf8,
    const PdfExportOptions& options,
    const MaterialPalette& printPalette,
    const std::wstring& tempPath,
    std::wstring& errorOut) {
    if (!hasMicrosoftPrintToPdfPrinter()) return false;

    // A4 Portrait in 96-DIP units (210mm x 297mm)
    constexpr float kPageW = 793.7008f;
    constexpr float kPageH = 1122.5197f;
    constexpr float kMarginX = 68.0f;
    constexpr float kMarginTop = 64.0f;
    constexpr float kMarginBottom = 68.0f;
    constexpr float kPrintableW = kPageW - kMarginX * 2.0f;
    constexpr float kPrintableH = kPageH - kMarginTop - kMarginBottom;

    static HMODULE d3d11Mod = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static const auto createD3D11Device = loadSystemProc<PFN_D3D11_CREATE_DEVICE>(d3d11Mod, "D3D11CreateDevice");
    if (!createD3D11Device) return false;

    ComPtr<ID3D11Device> d3dDevice;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_1,
    };
    HRESULT hr = createD3D11Device(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
        d3dDevice.put(), nullptr, nullptr);
    if (FAILED(hr) || !d3dDevice) return false;

    ComPtr<IDXGIDevice> dxgiDevice;
    hr = d3dDevice->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDevice.put()));
    if (FAILED(hr) || !dxgiDevice) return false;

    ComPtr<ID2D1Factory1> d2dFactory1;
    hr = createD2D1FactoryDynamic(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        __uuidof(ID2D1Factory1),
        nullptr,
        reinterpret_cast<void**>(d2dFactory1.put()));
    if (FAILED(hr) || !d2dFactory1) return false;

    ComPtr<ID2D1Device> d2dDevice;
    hr = d2dFactory1->CreateDevice(dxgiDevice.get(), d2dDevice.put());
    if (FAILED(hr) || !d2dDevice) return false;

    ComPtr<ID2D1DeviceContext> d2dCtx;
    hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d2dCtx.put());
    if (FAILED(hr) || !d2dCtx) return false;

    ComPtr<ID2D1SolidColorBrush> pdfBrush;
    hr = d2dCtx->CreateSolidColorBrush(toD2dColor(printPalette.onSurface), pdfBrush.put());
    if (FAILED(hr) || !pdfBrush) return false;

    ComPtr<IWICImagingFactory> wicFactory;
    hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        __uuidof(IWICImagingFactory), reinterpret_cast<void**>(wicFactory.put()));
    if (FAILED(hr) || !wicFactory) return false;

    // Build headless preview layout sharing the exact same ID2D1Factory1 as the command list
    MarkdownPreview::Impl layoutImpl;
    layoutImpl.d2dFactory.reset(d2dFactory1.get());
    d2dFactory1->AddRef();
    layoutImpl.palette = printPalette;
    layoutImpl.baseFontPt = std::clamp(options.baseFontPt, 9, 22);
    layoutImpl.fonts = options.fonts;
    layoutImpl.englishUi = options.englishUi;
    layoutImpl.dpiOverride = 96;
    layoutImpl.printMode = true;
    layoutImpl.sourceUtf8.assign(utf8);
    layoutImpl.parsed = parseMarkdownDoc(layoutImpl.sourceUtf8, layoutImpl.englishUi);
    if (!layoutImpl.initFactories()) return false;
    layoutImpl.reflowForWidth(static_cast<int>(std::lround(kPrintableW)), static_cast<int>(std::lround(kPrintableH)));

    const auto pages = computePdfPages(layoutImpl, kPrintableH, 1.0f);
    auto footerFmt = layoutImpl.createTextFormat(
        layoutImpl.bodyEnFont(), 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER, true);
    if (footerFmt) footerFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // Use an in-memory IStream so the out-of-process Print Filter Pipeline never holds an exclusive file lock
    ComPtr<IStream> outputStream;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, outputStream.put());
    if (FAILED(hr) || !outputStream) return false;

    ComPtr<IPrintDocumentPackageTargetFactory> targetFactory;
    hr = CoCreateInstance(
        kClsidPrintDocPkgFactory, nullptr, CLSCTX_INPROC_SERVER,
        __uuidof(IPrintDocumentPackageTargetFactory), reinterpret_cast<void**>(targetFactory.put()));
    if (FAILED(hr) || !targetFactory) return false;

    auto jobTicket = createA4PrintTicketStream();
    const std::wstring jobTitle = options.documentTitle.empty() ? L"Edit Markdown" : options.documentTitle;
    ComPtr<IPrintDocumentPackageTarget> docTarget;
    hr = targetFactory->CreateDocumentPackageTargetForPrintJob(
        L"Microsoft Print to PDF",
        jobTitle.c_str(),
        outputStream.get(),
        jobTicket.get(),
        docTarget.put());
    if (FAILED(hr) || !docTarget) return false;

    // Hook package completion event so we wait deterministically until the print filter finishes writing
    ComPtr<PrintPackageStatusSink> statusSink;
    statusSink.reset(new PrintPackageStatusSink());
    ComPtr<IConnectionPoint> connPoint;
    DWORD connCookie = 0;
    {
        ComPtr<IConnectionPointContainer> cpc;
        if (SUCCEEDED(docTarget->QueryInterface(__uuidof(IConnectionPointContainer), reinterpret_cast<void**>(cpc.put()))) && cpc) {
            if (SUCCEEDED(cpc->FindConnectionPoint(__uuidof(IPrintDocumentPackageStatusEvent), connPoint.put())) && connPoint) {
                connPoint->Advise(static_cast<IPrintDocumentPackageStatusEvent*>(statusSink.get()), &connCookie);
            }
        }
    }

    D2D1_PRINT_CONTROL_PROPERTIES printProps{};
    printProps.fontSubset = D2D1_PRINT_FONT_SUBSET_MODE_DEFAULT;
    printProps.rasterDPI = 150.0f;
    printProps.colorSpace = D2D1_COLOR_SPACE_SRGB;

    ComPtr<ID2D1PrintControl> printControl;
    hr = d2dDevice->CreatePrintControl(wicFactory.get(), docTarget.get(), &printProps, printControl.put());
    if (FAILED(hr) || !printControl) {
        if (connPoint && connCookie) connPoint->Unadvise(connCookie);
        return false;
    }

    bool allPagesOk = true;
    for (size_t pi = 0; pi < pages.size(); ++pi) {
        const auto& pg = pages[pi];
        ComPtr<ID2D1CommandList> cmdList;
        hr = d2dCtx->CreateCommandList(cmdList.put());
        if (FAILED(hr) || !cmdList) {
            allPagesOk = false;
            break;
        }

        d2dCtx->SetTarget(cmdList.get());
        d2dCtx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        d2dCtx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        d2dCtx->BeginDraw();
        d2dCtx->SetTransform(identityMatrix());

        // Solid pure white page background
        pdfBrush->SetColor(D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 1.0f});
        const D2D1_RECT_F fullPage = makeRectF(0.0f, 0.0f, kPageW, kPageH);
        d2dCtx->FillRectangle(&fullPage, pdfBrush.get());

        // Clipped printable slice
        const float sliceH = std::max(1.0f, std::min(kPrintableH, pg.endY - pg.startY));
        const D2D1_RECT_F clipRc = makeRectF(kMarginX, kMarginTop, kPageW - kMarginX, kMarginTop + sliceH);
        d2dCtx->PushAxisAlignedClip(&clipRc, D2D1_ANTIALIAS_MODE_ALIASED);

        D2D1_MATRIX_3X2_F pageMat = identityMatrix();
        pageMat._31 = kMarginX;
        pageMat._32 = kMarginTop - pg.startY;
        d2dCtx->SetTransform(pageMat);

        layoutImpl.drawVisualsToTarget(d2dCtx.get(), pdfBrush.get(), 1.0f,
            pg.startY - 24.0f, pg.endY + 24.0f, true);

        d2dCtx->SetTransform(identityMatrix());
        d2dCtx->PopAxisAlignedClip();

        drawPdfPageFooter(d2dCtx.get(), pdfBrush.get(), footerFmt.get(),
            printPalette.onSurfaceVariant, kPageW, kPageH - kMarginBottom + 16.0f, kPageH - 18.0f,
            pi, pages.size());

        hr = d2dCtx->EndDraw();
        d2dCtx->SetTarget(nullptr);
        if (FAILED(hr) || FAILED(cmdList->Close())) {
            allPagesOk = false;
            break;
        }

        auto pageTicket = createA4PrintTicketStream();
        hr = printControl->AddPage(cmdList.get(), D2D1_SIZE_F{kPageW, kPageH}, pageTicket.get());
        if (FAILED(hr)) {
            allPagesOk = false;
            break;
        }
    }

    const HRESULT closeHr = printControl->Close();
    printControl.reset();

    if (allPagesOk && SUCCEEDED(closeHr) && connPoint && connCookie && statusSink->eventHandle()) {
        HANDLE h = statusSink->eventHandle();
        DWORD waitIdx = 0;
        const HRESULT waitHr = CoWaitForMultipleHandles(0, 20000, 1, &h, &waitIdx);
        if (FAILED(waitHr) ||
            statusSink->completion() != PrintDocumentPackageCompletion_Completed) {
            allPagesOk = false;
        }
    }

    if (connPoint && connCookie) connPoint->Unadvise(connCookie);
    docTarget.reset();

    if (!allPagesOk || FAILED(closeHr)) {
        return false;
    }

    STATSTG stat{};
    if (FAILED(outputStream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart < 128 ||
        stat.cbSize.QuadPart > 256ll * 1024 * 1024) {
        return false;
    }
    const size_t totalBytes = static_cast<size_t>(stat.cbSize.QuadPart);
    std::vector<char> pdfBytes(totalBytes);
    LARGE_INTEGER zero{};
    outputStream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG bytesRead = 0;
    if (FAILED(outputStream->Read(pdfBytes.data(), static_cast<ULONG>(totalBytes), &bytesRead)) ||
        bytesRead != totalBytes || !validatePdfBuffer(pdfBytes.data(), totalBytes)) {
        return false;
    }

    return writeBytesToFile(tempPath, pdfBytes.data(), pdfBytes.size(), options.englishUi, errorOut);
}

static bool encodeBgraToJpeg(
    IWICImagingFactory* wic,
    const void* bgraBits,
    int width,
    int height,
    int strideBytes,
    std::vector<uint8_t>& outJpeg) {
    outJpeg.clear();
    if (!wic || !bgraBits || width <= 0 || height <= 0 || strideBytes < width * 4) return false;

    ComPtr<IStream> memStream;
    memStream.reset(SHCreateMemStream(nullptr, 0));
    if (!memStream) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, encoder.put())) || !encoder) return false;
    if (FAILED(encoder->Initialize(memStream.get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(encoder->CreateNewFrame(frame.put(), props.put())) || !frame) return false;
    if (props) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT val{};
        val.vt = VT_R4;
        val.fltVal = 0.92f;
        props->Write(1, &opt, &val);
    }
    if (FAILED(frame->Initialize(props.get()))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) return false;

    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&pf))) return false;

    // Convert 32bpp BGRA -> 24bpp BGR row buffer cleanly
    const UINT bgrStride = static_cast<UINT>(((width * 3 + 3) / 4) * 4);
    std::vector<uint8_t> bgr(static_cast<size_t>(bgrStride) * static_cast<size_t>(height), 255u);
    const auto* srcBytes = static_cast<const uint8_t*>(bgraBits);
    for (int y = 0; y < height; ++y) {
        const uint8_t* sRow = srcBytes + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
        uint8_t* dRow = bgr.data() + static_cast<size_t>(y) * static_cast<size_t>(bgrStride);
        for (int x = 0; x < width; ++x) {
            dRow[x * 3 + 0] = sRow[x * 4 + 0];
            dRow[x * 3 + 1] = sRow[x * 4 + 1];
            dRow[x * 3 + 2] = sRow[x * 4 + 2];
        }
    }

    if (FAILED(frame->WritePixels(static_cast<UINT>(height), bgrStride, static_cast<UINT>(bgr.size()), bgr.data()))) {
        return false;
    }
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) return false;

    STATSTG stat{};
    if (FAILED(memStream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0 ||
        stat.cbSize.QuadPart > 128ll * 1024 * 1024) {
        return false;
    }
    const size_t totalBytes = static_cast<size_t>(stat.cbSize.QuadPart);
    outJpeg.resize(totalBytes);
    LARGE_INTEGER zero{};
    memStream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG bytesRead = 0;
    if (FAILED(memStream->Read(outJpeg.data(), static_cast<ULONG>(totalBytes), &bytesRead)) || bytesRead != totalBytes) {
        outJpeg.clear();
        return false;
    }
    return true;
}

// 将多页 JPEG 图像流手动封装为标准 A4 尺寸的多页 PDF 1.4 文件（构建对象表与 xref 索引）
static bool writeJpegPagesPdf(
    const std::wstring& path,
    const std::vector<std::vector<uint8_t>>& pageJpegs,
    int imgW,
    int imgH,
    bool english,
    std::wstring& errorOut) {
    if (pageJpegs.empty()) return false;

    std::string pdf;
    size_t estSize = 4096;
    for (const auto& j : pageJpegs) estSize += j.size() + 512;
    pdf.reserve(estSize);

    // Header + binary marker comment
    pdf += "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";

    const size_t n = pageJpegs.size();
    // Object IDs: 1 = Catalog, 2 = Pages, then per page i:
    //   imgObj = 3 + i * 3, contentObj = 4 + i * 3, pageObj = 5 + i * 3
    const size_t totalObjs = 2 + n * 3;
    std::vector<size_t> offsets(totalObjs + 1, 0);

    auto beginObj = [&](size_t id) {
        offsets[id] = pdf.size();
        pdf += std::to_string(id) + " 0 obj\n";
    };

    beginObj(1);
    pdf += "<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    beginObj(2);
    pdf += "<< /Type /Pages /Count " + std::to_string(n) + " /Kids [";
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) pdf += ' ';
        pdf += std::to_string(5 + i * 3) + " 0 R";
    }
    pdf += "] >>\nendobj\n";

    for (size_t i = 0; i < n; ++i) {
        const size_t imgId = 3 + i * 3;
        const size_t contentId = 4 + i * 3;
        const size_t pageId = 5 + i * 3;
        const auto& jpg = pageJpegs[i];

        beginObj(imgId);
        pdf += "<< /Type /XObject /Subtype /Image /Width " + std::to_string(imgW) +
               " /Height " + std::to_string(imgH) +
               " /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length " +
               std::to_string(jpg.size()) + " >>\nstream\n";
        pdf.append(reinterpret_cast<const char*>(jpg.data()), jpg.size());
        pdf += "\nendstream\nendobj\n";

        const std::string content = "q\n595.28 0 0 841.89 0 0 cm\n/Im0 Do\nQ\n";
        beginObj(contentId);
        pdf += "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream\nendobj\n";

        beginObj(pageId);
        pdf += "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595.28 841.89] "
               "/Resources << /XObject << /Im0 " + std::to_string(imgId) + " 0 R >> >> "
               "/Contents " + std::to_string(contentId) + " 0 R >>\nendobj\n";
    }

    const size_t xrefPos = pdf.size();
    pdf += "xref\n0 " + std::to_string(totalObjs + 1) + "\n";
    pdf += "0000000000 65535 f \n";
    for (size_t id = 1; id <= totalObjs; ++id) {
        char entry[32]{};
        std::snprintf(entry, sizeof(entry), "%010zu 00000 n \n", offsets[id]);
        pdf += entry;
    }
    pdf += "trailer\n<< /Size " + std::to_string(totalObjs + 1) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xrefPos) + "\n%%EOF\n";

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        errorOut = formatWin32ErrorMsg(GetLastError(), english);
        return false;
    }

    size_t writtenTotal = 0;
    while (writtenTotal < pdf.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(pdf.size() - writtenTotal, 4u * 1024u * 1024u));
        DWORD written = 0;
        if (!WriteFile(file, pdf.data() + writtenTotal, chunk, &written, nullptr) || written == 0) {
            const DWORD err = GetLastError();
            CloseHandle(file);
            DeleteFileW(path.c_str());
            errorOut = formatWin32ErrorMsg(err, english);
            return false;
        }
        writtenTotal += written;
    }
    FlushFileBuffers(file);
    CloseHandle(file);
    return true;
}

// PDF 导出降级路径：不依赖系统虚拟打印机，以 192 DPI 离屏渲染各页并经 WIC 编码为 JPEG 写入多页 PDF
static bool exportPdfViaWicJpegFallback(
    std::string_view utf8,
    const PdfExportOptions& options,
    const MaterialPalette& printPalette,
    const std::wstring& tempPath,
    std::wstring& errorOut) {
    // 192 DPI (2.0x scale) A4 Portrait: 1587 x 2245 px
    constexpr int kDpi = 192;
    constexpr float kScale = kDpi / 96.0f;
    constexpr int kPageW = 1587;
    constexpr int kPageH = 2245;
    constexpr float kMarginX = 68.0f * kScale;
    constexpr float kMarginTop = 64.0f * kScale;
    constexpr float kMarginBottom = 68.0f * kScale;
    constexpr float kPrintableW = static_cast<float>(kPageW) - kMarginX * 2.0f;
    constexpr float kPrintableH = static_cast<float>(kPageH) - kMarginTop - kMarginBottom;

    ComPtr<IWICImagingFactory> wicFactory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            __uuidof(IWICImagingFactory), reinterpret_cast<void**>(wicFactory.put()))) || !wicFactory) {
        errorOut = options.englishUi ? L"Failed to initialize Windows Imaging Component."
                                     : L"\u65E0\u6CD5\u521D\u59CB\u5316 Windows \u56FE\u50CF\u7EC4\u4EF6\u3002";
        return false;
    }

    MarkdownPreview::Impl impl;
    impl.palette = printPalette;
    impl.baseFontPt = std::clamp(options.baseFontPt, 9, 22);
    impl.fonts = options.fonts;
    impl.englishUi = options.englishUi;
    impl.dpiOverride = kDpi;
    impl.printMode = true;
    impl.sourceUtf8.assign(utf8);
    impl.parsed = parseMarkdownDoc(impl.sourceUtf8, impl.englishUi);
    if (!impl.ensureDeviceResources()) {
        errorOut = options.englishUi ? L"Failed to initialize Direct2D renderer."
                                     : L"\u65E0\u6CD5\u521D\u59CB\u5316 Direct2D \u6E32\u67D3\u5F15\u64CE\u3002";
        return false;
    }
    impl.reflowForWidth(static_cast<int>(std::lround(kPrintableW)), static_cast<int>(std::lround(kPrintableH)));

    const auto pages = computePdfPages(impl, kPrintableH, kScale);
    auto footerFmt = impl.createTextFormat(
        impl.bodyEnFont(), 10.5f * kScale, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER, true);
    if (footerFmt) footerFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    HDC screenDc = GetDC(nullptr);
    HDC memDc = impl.backbuffer.ensure(screenDc, kPageW, kPageH);
    if (screenDc) ReleaseDC(nullptr, screenDc);
    if (!memDc) {
        errorOut = options.englishUi ? L"Failed to allocate PDF page buffer."
                                     : L"\u65E0\u6CD5\u5206\u914D PDF \u9875\u9762\u7F13\u51B2\u533A\u3002";
        return false;
    }

    std::vector<std::vector<uint8_t>> pageJpegs;
    pageJpegs.reserve(pages.size());

    const RECT bindRect{0, 0, kPageW, kPageH};
    for (size_t pi = 0; pi < pages.size(); ++pi) {
        const auto& pg = pages[pi];
        if (FAILED(impl.dcTarget->BindDC(memDc, &bindRect))) {
            errorOut = options.englishUi ? L"Failed to bind Direct2D render target."
                                         : L"\u65E0\u6CD5\u7ED1\u5B9A Direct2D \u6E32\u67D3\u76EE\u6807\u3002";
            return false;
        }

        impl.dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        impl.dcTarget->BeginDraw();
        impl.dcTarget->SetTransform(identityMatrix());
        impl.dcTarget->Clear(D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 1.0f});

        const float sliceH = std::max(1.0f, std::min(kPrintableH, pg.endY - pg.startY));
        const D2D1_RECT_F clipRc = makeRectF(kMarginX, kMarginTop, static_cast<float>(kPageW) - kMarginX, kMarginTop + sliceH);
        impl.dcTarget->PushAxisAlignedClip(&clipRc, D2D1_ANTIALIAS_MODE_ALIASED);

        D2D1_MATRIX_3X2_F pageMat = identityMatrix();
        pageMat._31 = kMarginX;
        pageMat._32 = kMarginTop - pg.startY;
        impl.dcTarget->SetTransform(pageMat);

        impl.drawVisualsToTarget(impl.dcTarget.get(), impl.brush.get(), kScale,
            pg.startY - 24.0f * kScale, pg.endY + 24.0f * kScale, true);

        impl.dcTarget->SetTransform(identityMatrix());
        impl.dcTarget->PopAxisAlignedClip();

        drawPdfPageFooter(impl.dcTarget.get(), impl.brush.get(), footerFmt.get(),
            printPalette.onSurfaceVariant, static_cast<float>(kPageW),
            static_cast<float>(kPageH) - kMarginBottom + 16.0f * kScale,
            static_cast<float>(kPageH) - 18.0f * kScale,
            pi, pages.size());

        if (FAILED(impl.dcTarget->EndDraw())) {
            errorOut = options.englishUi ? L"Direct2D failed while rendering PDF page."
                                         : L"\u6E32\u67D3 PDF \u9875\u9762\u65F6\u53D1\u751F Direct2D \u9519\u8BEF\u3002";
            return false;
        }
        GdiFlush();

        std::vector<uint8_t> jpg;
        if (!encodeBgraToJpeg(wicFactory.get(), impl.backbuffer.bits(), kPageW, kPageH, impl.backbuffer.strideBytes(), jpg)) {
            errorOut = options.englishUi ? L"Failed to encode PDF page image."
                                         : L"\u7F16\u7801 PDF \u9875\u9762\u56FE\u50CF\u5931\u8D25\u3002";
            return false;
        }
        pageJpegs.push_back(std::move(jpg));
    }

    return writeJpegPagesPdf(tempPath, pageJpegs, kPageW, kPageH, options.englishUi, errorOut);
}
}; // struct PdfExportHelper

// 将 Markdown 文档导出为 A4 浅色白纸版 PDF：优先走原生 Direct2D 矢量打印路径，
// 失败时自动回退至 192 DPI JPEG PDF 写入器，最终通过原子替换写入目标路径避免半成品文件
bool exportMarkdownToPdf(std::string_view utf8, const PdfExportOptions& options, std::wstring& errorOut) {
    errorOut.clear();
    if (options.outputPath.empty()) {
        errorOut = options.englishUi ? L"Output path is empty." : L"\u8F93\u51FA\u8DEF\u5F84\u4E3A\u7A7A\u3002";
        return false;
    }

    // Always use a clean white-paper light palette for printing/sharing regardless of app dark mode
    MaterialPalette printPalette = buildMaterialPalette(options.accentSeed, false);
    printPalette.cardBg = RGB(255, 255, 255);
    printPalette.surfaceContainerLowest = RGB(255, 255, 255);

    const std::wstring tempPath = options.outputPath + L".pdf.tmp";
    DeleteFileW(tempPath.c_str());

    // 1. Primary path: Native Direct2D 1.1 vector printing via Microsoft Print to PDF (selectable text & crisp vectors)
    std::wstring primaryErr;
    if (PdfExportHelper::exportPdfViaD2DPrintControl(utf8, options, printPalette, tempPath, primaryErr)) {
        return replaceFileAtomically(tempPath, options.outputPath, options.englishUi, errorOut);
    }

    // 2. Automatic fallback: Zero-dependency high-DPI (192 DPI) multi-page PDF 1.4 writer
    DeleteFileW(tempPath.c_str());
    if (PdfExportHelper::exportPdfViaWicJpegFallback(utf8, options, printPalette, tempPath, errorOut)) {
        return replaceFileAtomically(tempPath, options.outputPath, options.englishUi, errorOut);
    }

    DeleteFileW(tempPath.c_str());
    if (errorOut.empty()) {
        errorOut = options.englishUi ? L"Failed to export PDF document." : L"\u5BFC\u51FA PDF \u6587\u6863\u5931\u8D25\u3002";
    }
    return false;
}

} // namespace moying
