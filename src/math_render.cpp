// ============================================================================
// @file    src/math_render.cpp
// @module  render.math
// @layer   Render
// @brief   DirectWrite/Direct2D math typography metrics, box layout engine, and draw pass.
// @deps    math_render.h, pixel_draw.h, Direct2D, DirectWrite, STL (<algorithm>,
//          <cmath>, <vector>)
// @exports Implements math_render.h (preferredMathFontFamily, layoutMathAst,
//          layoutLatexMath) plus internal MathBox subclasses and MathLayouter.
// @index
//   [SECTION:D2D_HELPERS_AND_TRANSFORMS] COM wrapper, D2D transform guards, and math axis metric
//   [SECTION:BASIC_MATH_BOXES] Empty, text leaf, composite, fraction, and radical boxes
//   [SECTION:SCALABLE_DELIMITER_BOX] Vector stretchy delimiters and fallback-scaled DelimitedBox
//   [SECTION:ACCENT_AND_ARROW_BOXES] AccentBox vector/primitive draws and ExtArrowBox
//   [SECTION:COLOR_AND_TYPOGRAPHY_HELPERS] Named/hex color parser and glyph classification helpers
//   [SECTION:MATH_LAYOUT_CORE] MathLayouter dispatch, format cache, text, and row layout
//   [SECTION:MATH_LAYOUT_COMPOUNDS] Fractions, radicals, scripts, delimiters, accents, arrows, matrices
//   [SECTION:PUBLIC_LAYOUT_API] Public font helper and AST/LaTeX layout entry points
// @invariants
//   - All box drawing uses D2D Y-down coordinates relative to (originX, baselineY);
//     mathAxis(em) = 0.28 * em sits at y = -axis above the baseline.
//   - Transform RAII guards pre-multiply into the active ID2D1RenderTarget
//     matrix so caller zoom/scroll transforms compose without clobbering.
//   - Cached ID2D1PathGeometry objects are built in box-local baseline space and
//     rebuild automatically if ID2D1Factory* changes (device-lost safe).
//   - MathLayouter::build caps recursion at depth 64 and clamps effective em
//     to >= 7.5 * dpiScale for legibility.
// ============================================================================

#include "math_render.h"
#include "pixel_draw.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:D2D_HELPERS_AND_TRANSFORMS] COM wrapper, D2D transform guards, and math axis metric
// ----------------------------------------------------------------------------

// Lightweight intrusive COM smart pointer avoiding ATL/WRL header dependency.
template <typename T>
class LocalComPtr {
public:
    LocalComPtr() = default;
    ~LocalComPtr() { reset(); }
    LocalComPtr(const LocalComPtr& o) : p_(o.p_) { if (p_) p_->AddRef(); }
    LocalComPtr(LocalComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    LocalComPtr& operator=(const LocalComPtr& o) {
        if (this != &o) { if (o.p_) o.p_->AddRef(); reset(); p_ = o.p_; }
        return *this;
    }
    LocalComPtr& operator=(LocalComPtr&& o) noexcept {
        if (this != &o) { reset(); p_ = o.p_; o.p_ = nullptr; }
        return *this;
    }
    void reset(T* p = nullptr) { if (p_) p_->Release(); p_ = p; }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T** put() { reset(); return &p_; }
private:
    T* p_ = nullptr;
};

D2D1_POINT_2F ptF(float x, float y) { return D2D1_POINT_2F{x, y}; }
D2D1_RECT_F rcF(float l, float t, float r, float b) { return D2D1_RECT_F{l, t, r, b}; }

// RAII guard that pre-multiplies a translation (dx, dy) onto rt and restores
// the prior transform on scope exit so cached local geometries draw cleanly.
struct ScopedTranslatedTransform {
    ID2D1RenderTarget* rt = nullptr;
    D2D1_MATRIX_3X2_F prev{};
    bool active = false;

    ScopedTranslatedTransform(ID2D1RenderTarget* target, float dx, float dy) : rt(target) {
        if (!rt) return;
        rt->GetTransform(&prev);
        D2D1_MATRIX_3X2_F next = prev;
        next._31 += dx * prev._11 + dy * prev._21;
        next._32 += dx * prev._12 + dy * prev._22;
        rt->SetTransform(&next);
        active = true;
    }
    ~ScopedTranslatedTransform() {
        if (active && rt) rt->SetTransform(&prev);
    }
};

// RAII guard that pre-multiplies a scale (sx, sy) anchored at (anchorX, anchorY)
// onto rt (used to stretch fallback delimiter glyphs vertically).
struct ScopedScaledTransform {
    ID2D1RenderTarget* rt = nullptr;
    D2D1_MATRIX_3X2_F prev{};
    bool active = false;

    ScopedScaledTransform(ID2D1RenderTarget* target, float anchorX, float anchorY, float sx, float sy) : rt(target) {
        if (!rt) return;
        rt->GetTransform(&prev);
        D2D1_MATRIX_3X2_F next{};
        next._11 = sx * prev._11;
        next._12 = sx * prev._12;
        next._21 = sy * prev._21;
        next._22 = sy * prev._22;
        const float tx = anchorX * (1.0f - sx);
        const float ty = anchorY * (1.0f - sy);
        next._31 = tx * prev._11 + ty * prev._21 + prev._31;
        next._32 = tx * prev._12 + ty * prev._22 + prev._32;
        rt->SetTransform(&next);
        active = true;
    }
    ~ScopedScaledTransform() {
        if (active && rt) rt->SetTransform(&prev);
    }
};

// Height of the typographic math axis above the baseline (fraction bars,
// extensible arrow shafts, BigOps, matrices, and delimiters center here).
float mathAxis(float em) { return em * 0.28f; }

// ----------------------------------------------------------------------------
// [SECTION:BASIC_MATH_BOXES] Empty, text leaf, composite, fraction, and radical boxes
// ----------------------------------------------------------------------------

// Non-drawing spacer/fallback box that only contributes layout dimensions.
class EmptyBox final : public MathBox {
public:
    explicit EmptyBox(float w = 0.0f, float a = 0.0f, float d = 0.0f) {
        width = w;
        ascent = a;
        descent = d;
    }
    void draw(ID2D1RenderTarget*, ID2D1SolidColorBrush*, float, float, D2D1_COLOR_F) const override {}
};

// Leaf box holding a pre-measured IDWriteTextLayout aligned by layoutBaseline.
class TextLeafBox final : public MathBox {
public:
    LocalComPtr<IDWriteTextLayout> layout;
    float layoutBaseline = 0.0f;
    float padLeft = 0.0f;
    bool hasColorOverride = false;
    D2D1_COLOR_F colorOverride{};

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (!layout || !rt || !brush) return;
        brush->SetColor(hasColorOverride ? colorOverride : color);
        rt->DrawTextLayout(ptF(originX + padLeft, baselineY - layoutBaseline), layout.get(), brush);
    }
};

struct PlacedChild {
    std::shared_ptr<MathBox> box;
    float dx = 0.0f;
    float dy = 0.0f;
};

// Container box positioning children at baseline-relative offsets (dx, dy);
// also implements \phantom (suppresses draw) and \textcolor overrides.
class CompositeBox final : public MathBox {
public:
    std::vector<PlacedChild> items;
    bool phantom = false;
    bool hasColorOverride = false;
    D2D1_COLOR_F colorOverride{};

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (phantom) return;
        const D2D1_COLOR_F c = hasColorOverride ? colorOverride : color;
        for (const auto& it : items) {
            if (it.box) it.box->draw(rt, brush, originX + it.dx, baselineY + it.dy, c);
        }
    }
};

// Stacked numerator/denominator box with an optional pixel-snapped fraction bar.
class FracBox final : public MathBox {
public:
    std::shared_ptr<MathBox> num;
    std::shared_ptr<MathBox> den;
    float numX = 0.0f, numDy = 0.0f;
    float denX = 0.0f, denDy = 0.0f;
    float barY = 0.0f;
    float barPad = 0.0f;
    float barThick = 1.0f;
    bool hasBar = true;

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (num) num->draw(rt, brush, originX + numX, baselineY + numDy, color);
        if (den) den->draw(rt, brush, originX + denX, baselineY + denDy, color);
        if (hasBar && rt && brush) {
            brush->SetColor(color);
            const float top = std::round(baselineY + barY - barThick * 0.5f);
            const D2D1_RECT_F r = rcF(originX + barPad, top, originX + width - barPad, top + barThick);
            rt->FillRectangle(&r, brush);
        }
    }
};

// Radical box drawing an optional root index, radicand, and cached vector surd.
class SqrtBox final : public MathBox {
public:
    std::shared_ptr<MathBox> radicand;
    std::shared_ptr<MathBox> indexBox;
    float indexX = 0.0f, indexDy = 0.0f;
    float radX = 0.0f;
    float hookLeft = 0.0f;
    float hookWidth = 0.0f;
    float topY = 0.0f;
    float botY = 0.0f;
    float strokeW = 1.2f;

    mutable LocalComPtr<ID2D1PathGeometry> cachedGeom;
    mutable ID2D1Factory* cachedFactory = nullptr;

    void ensureGeometry(ID2D1Factory* factory) const {
        if (!factory) return;
        if (cachedGeom && cachedFactory == factory) return;
        cachedGeom.reset();
        cachedFactory = factory;
        LocalComPtr<ID2D1PathGeometry> geom;
        if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return;
        LocalComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geom->Open(sink.put())) || !sink) return;

        const float yTop = topY + strokeW * 0.5f;
        const float yBot = botY - strokeW * 0.3f;
        const float midY = topY + (botY - topY) * 0.58f;
        const float x0 = hookLeft;
        const float x1 = x0 + hookWidth * 0.22f;
        const float x2 = x0 + hookWidth * 0.50f;
        const float x3 = radX - strokeW * 0.8f;
        const float x4 = width - strokeW * 0.5f;

        sink->BeginFigure(ptF(x0, midY + (botY - midY) * 0.12f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(x1, midY));
        sink->AddLine(ptF(x2, yBot));
        sink->AddLine(ptF(x3, yTop));
        sink->AddLine(ptF(x4, yTop));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

        if (SUCCEEDED(sink->Close())) {
            cachedGeom = std::move(geom);
        }
    }

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (indexBox) indexBox->draw(rt, brush, originX + indexX, baselineY + indexDy, color);
        if (radicand) radicand->draw(rt, brush, originX + radX, baselineY, color);
        if (!rt || !brush) return;

        LocalComPtr<ID2D1Factory> factory;
        rt->GetFactory(factory.put());
        ensureGeometry(factory.get());
        if (!cachedGeom) return;

        brush->SetColor(color);
        ScopedTranslatedTransform tx(rt, originX, baselineY);
        rt->DrawGeometry(cachedGeom.get(), brush, strokeW);
    }
};

// ----------------------------------------------------------------------------
// [SECTION:SCALABLE_DELIMITER_BOX] Vector stretchy delimiters and fallback-scaled DelimitedBox
// ----------------------------------------------------------------------------

// Appends vector stroke geometry for standard stretchy delimiters (|, ||, [],
// floor/ceil, angles, slashes, single/double vertical arrows, (), {}). Returns
// false for unsupported glyphs so DelimitedBox falls back to scaled font draw.
bool appendScalableDelimiterFigure(
    ID2D1GeometrySink* sink,
    const std::wstring& delim,
    float x,
    float topY,
    float botY,
    float delimW,
    float strokeW) {
    if (!sink || delim.empty()) return false;
    const float h = std::max(4.0f, botY - topY);
    const float midY = (topY + botY) * 0.5f;
    const float cx = x + delimW * 0.5f;
    const float pad = std::max(1.5f, delimW * 0.18f);

    if (delim == L"|") {
        sink->BeginFigure(ptF(cx, topY), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(cx, botY));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    if (delim == L"\u2016") {
        const float gap = std::max(2.2f, delimW * 0.24f);
        sink->BeginFigure(ptF(cx - gap * 0.5f, topY), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(cx - gap * 0.5f, botY));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->BeginFigure(ptF(cx + gap * 0.5f, topY), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(cx + gap * 0.5f, botY));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    if (delim == L"[" || delim == L"]") {
        const bool left = (delim == L"[");
        const float stemX = left ? (x + pad) : (x + delimW - pad);
        const float tipX = left ? (x + delimW - pad * 0.4f) : (x + pad * 0.4f);
        sink->BeginFigure(ptF(tipX, topY + strokeW * 0.5f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(stemX, topY + strokeW * 0.5f));
        sink->AddLine(ptF(stemX, botY - strokeW * 0.5f));
        sink->AddLine(ptF(tipX, botY - strokeW * 0.5f));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    if (delim == L"\u230A" || delim == L"\u230B") {
        const bool left = (delim == L"\u230A");
        const float stemX = left ? (x + pad) : (x + delimW - pad);
        const float tipX = left ? (x + delimW - pad * 0.4f) : (x + pad * 0.4f);
        sink->BeginFigure(ptF(stemX, topY), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(stemX, botY - strokeW * 0.5f));
        sink->AddLine(ptF(tipX, botY - strokeW * 0.5f));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    if (delim == L"\u2308" || delim == L"\u2309") {
        const bool left = (delim == L"\u2308");
        const float stemX = left ? (x + pad) : (x + delimW - pad);
        const float tipX = left ? (x + delimW - pad * 0.4f) : (x + pad * 0.4f);
        sink->BeginFigure(ptF(tipX, topY + strokeW * 0.5f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(stemX, topY + strokeW * 0.5f));
        sink->AddLine(ptF(stemX, botY));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    if (delim == L"\u27E8" || delim == L"\u27E9" || delim == L"<" || delim == L">") {
        const bool left = (delim == L"\u27E8" || delim == L"<");
        const float apexX = left ? (x + pad) : (x + delimW - pad);
        const float openX = left ? (x + delimW - pad * 0.3f) : (x + pad * 0.3f);
        sink->BeginFigure(ptF(openX, topY), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(apexX, midY));
        sink->AddLine(ptF(openX, botY));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    if (delim == L"/" || delim == L"\\") {
        const bool fwd = (delim == L"/");
        sink->BeginFigure(ptF(fwd ? x + delimW - pad : x + pad, topY), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(fwd ? x + pad : x + delimW - pad, botY));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    if (delim == L"\u2191" || delim == L"\u2193" || delim == L"\u2195") {
        const bool upHead = (delim == L"\u2191" || delim == L"\u2195");
        const bool dnHead = (delim == L"\u2193" || delim == L"\u2195");
        const float maxHead = h * 0.28f;
        const float minHead = std::min(2.8f, maxHead);
        const float head = std::clamp(delimW * 0.42f, minHead, maxHead);
        sink->BeginFigure(ptF(cx, topY + (upHead ? strokeW * 0.4f : 0.0f)), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(cx, botY - (dnHead ? strokeW * 0.4f : 0.0f)));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (upHead) {
            sink->BeginFigure(ptF(cx - head * 0.72f, topY + head), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(cx, topY));
            sink->AddLine(ptF(cx + head * 0.72f, topY + head));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
        }
        if (dnHead) {
            sink->BeginFigure(ptF(cx - head * 0.72f, botY - head), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(cx, botY));
            sink->AddLine(ptF(cx + head * 0.72f, botY - head));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
        }
        return true;
    }
    if (delim == L"\u21D1" || delim == L"\u21D3" || delim == L"\u21D5") {
        const bool upHead = (delim == L"\u21D1" || delim == L"\u21D5");
        const bool dnHead = (delim == L"\u21D3" || delim == L"\u21D5");
        const float gap = std::max(2.0f, delimW * 0.22f);
        const float maxHead = h * 0.28f;
        const float minHead = std::min(3.2f, maxHead);
        const float head = std::clamp(delimW * 0.46f, minHead, maxHead);
        const float y0 = topY + (upHead ? head * 0.45f : 0.0f);
        const float y1 = botY - (dnHead ? head * 0.45f : 0.0f);
        sink->BeginFigure(ptF(cx - gap * 0.5f, y0), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(cx - gap * 0.5f, y1));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->BeginFigure(ptF(cx + gap * 0.5f, y0), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(ptF(cx + gap * 0.5f, y1));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (upHead) {
            sink->BeginFigure(ptF(cx - head * 0.8f, topY + head), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(cx, topY));
            sink->AddLine(ptF(cx + head * 0.8f, topY + head));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
        }
        if (dnHead) {
            sink->BeginFigure(ptF(cx - head * 0.8f, botY - head), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(cx, botY));
            sink->AddLine(ptF(cx + head * 0.8f, botY - head));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
        }
        return true;
    }
    if (delim == L"(" || delim == L")") {
        const bool left = (delim == L"(");
        const float openX = left ? (x + delimW - pad * 0.4f) : (x + pad * 0.4f);
        const float curveX = left ? (x + pad * 0.4f) : (x + delimW - pad * 0.4f);
        sink->BeginFigure(ptF(openX, topY), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddBezier(D2D1_BEZIER_SEGMENT{
            ptF(curveX, topY + h * 0.24f),
            ptF(curveX, botY - h * 0.24f),
            ptF(openX, botY),
        });
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    if (delim == L"{" || delim == L"}") {
        const bool left = (delim == L"{");
        const float tipX = left ? (x + delimW - pad * 0.3f) : (x + pad * 0.3f);
        const float midX = cx;
        const float peakX = left ? (x + pad * 0.3f) : (x + delimW - pad * 0.3f);
        const float r = std::min(h * 0.14f, delimW * 0.55f);
        sink->BeginFigure(ptF(tipX, topY), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddBezier(D2D1_BEZIER_SEGMENT{
            ptF(midX, topY),
            ptF(midX, topY + r * 0.35f),
            ptF(midX, topY + r),
        });
        sink->AddLine(ptF(midX, midY - r));
        sink->AddBezier(D2D1_BEZIER_SEGMENT{
            ptF(midX, midY - r * 0.3f),
            ptF(peakX + (midX - peakX) * 0.35f, midY),
            ptF(peakX, midY),
        });
        sink->AddBezier(D2D1_BEZIER_SEGMENT{
            ptF(peakX + (midX - peakX) * 0.35f, midY),
            ptF(midX, midY + r * 0.3f),
            ptF(midX, midY + r),
        });
        sink->AddLine(ptF(midX, botY - r));
        sink->AddBezier(D2D1_BEZIER_SEGMENT{
            ptF(midX, botY - r * 0.35f),
            ptF(midX, botY),
            ptF(tipX, botY),
        });
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        return true;
    }
    return false;
}

// Wraps a body box with left, right, and optional \middle delimiters rendered
// either as cached vector strokes (tall bodies) or normal/scaled text glyphs.
class DelimitedBox final : public MathBox {
public:
    struct MiddleDelim {
        std::wstring delim;
        float x = 0.0f;
        float w = 0.0f;
        std::shared_ptr<MathBox> fallbackGlyph;
    };

    std::wstring leftDelim;
    std::wstring rightDelim;
    std::shared_ptr<MathBox> leftGlyph;
    std::shared_ptr<MathBox> rightGlyph;
    std::shared_ptr<MathBox> body;
    std::vector<MiddleDelim> middles;
    float leftW = 0.0f;
    float rightW = 0.0f;
    float bodyX = 0.0f;
    float delimTop = 0.0f;
    float delimBot = 0.0f;
    float strokeW = 1.2f;
    bool useVector = false;

    mutable LocalComPtr<ID2D1PathGeometry> cachedGeom;
    mutable ID2D1Factory* cachedFactory = nullptr;
    mutable bool geomBuilt = false;
    mutable bool leftIsFallback = false;
    mutable bool rightIsFallback = false;
    mutable std::vector<bool> midIsFallback;

    void ensureGeometry(ID2D1Factory* factory) const {
        if (!factory) return;
        if (geomBuilt && cachedFactory == factory) return;
        cachedGeom.reset();
        cachedFactory = factory;
        geomBuilt = false;
        leftIsFallback = false;
        rightIsFallback = false;
        midIsFallback.assign(middles.size(), false);

        LocalComPtr<ID2D1PathGeometry> geom;
        if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return;
        LocalComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geom->Open(sink.put())) || !sink) return;

        bool anyVector = false;
        if (!leftDelim.empty()) {
            if (appendScalableDelimiterFigure(sink.get(), leftDelim, 0.0f, delimTop, delimBot, leftW, strokeW)) {
                anyVector = true;
            } else {
                leftIsFallback = true;
            }
        }
        if (!rightDelim.empty()) {
            if (appendScalableDelimiterFigure(sink.get(), rightDelim, width - rightW, delimTop, delimBot, rightW, strokeW)) {
                anyVector = true;
            } else {
                rightIsFallback = true;
            }
        }
        for (size_t i = 0; i < middles.size(); ++i) {
            const auto& md = middles[i];
            if (!md.delim.empty()) {
                if (appendScalableDelimiterFigure(sink.get(), md.delim, bodyX + md.x, delimTop, delimBot, md.w, strokeW)) {
                    anyVector = true;
                } else {
                    midIsFallback[i] = true;
                }
            }
        }
        if (SUCCEEDED(sink->Close())) {
            geomBuilt = true;
            if (anyVector) {
                cachedGeom = std::move(geom);
            }
        }
    }

    // Fallback: vertically stretches a regular font glyph around its midpoint
    // when appendScalableDelimiterFigure does not define a vector path for it.
    static void drawScaledFallbackGlyph(
        ID2D1RenderTarget* rt,
        ID2D1SolidColorBrush* brush,
        const MathBox* glyph,
        float x,
        float baselineY,
        float topY,
        float botY,
        D2D1_COLOR_F color) {
        if (!glyph || !rt) return;
        const float gh = std::max(1.0f, glyph->height());
        const float targetH = std::max(gh, botY - topY);
        const float sy = targetH / gh;
        const float glyphMidY = baselineY - glyph->ascent + gh * 0.5f;
        const float targetMidY = (topY + botY) * 0.5f;
        ScopedScaledTransform sc(rt, x + glyph->width * 0.5f, glyphMidY, 1.0f, sy);
        glyph->draw(rt, brush, x, baselineY + (targetMidY - glyphMidY) / sy, color);
    }

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (body) body->draw(rt, brush, originX + bodyX, baselineY, color);
        if (!rt || !brush) return;
        brush->SetColor(color);
        if (useVector) {
            LocalComPtr<ID2D1Factory> factory;
            rt->GetFactory(factory.put());
            ensureGeometry(factory.get());
            if (cachedGeom) {
                ScopedTranslatedTransform tx(rt, originX, baselineY);
                rt->DrawGeometry(cachedGeom.get(), brush, strokeW);
            }
            if (leftIsFallback && leftGlyph) {
                drawScaledFallbackGlyph(rt, brush, leftGlyph.get(), originX, baselineY, baselineY + delimTop, baselineY + delimBot, color);
            }
            if (rightIsFallback && rightGlyph) {
                drawScaledFallbackGlyph(rt, brush, rightGlyph.get(), originX + width - rightW, baselineY, baselineY + delimTop, baselineY + delimBot, color);
            }
            for (size_t i = 0; i < middles.size(); ++i) {
                if (i < midIsFallback.size() && midIsFallback[i] && middles[i].fallbackGlyph) {
                    drawScaledFallbackGlyph(rt, brush, middles[i].fallbackGlyph.get(), originX + bodyX + middles[i].x,
                                            baselineY, baselineY + delimTop, baselineY + delimBot, color);
                }
            }
        } else {
            if (leftGlyph) leftGlyph->draw(rt, brush, originX, baselineY, color);
            if (rightGlyph) rightGlyph->draw(rt, brush, originX + width - rightW, baselineY, color);
            for (const auto& md : middles) {
                if (md.fallbackGlyph) md.fallbackGlyph->draw(rt, brush, originX + bodyX + md.x, baselineY, color);
            }
        }
    }
};

// ----------------------------------------------------------------------------
// [SECTION:ACCENT_AND_ARROW_BOXES] AccentBox vector/primitive draws and ExtArrowBox
// ----------------------------------------------------------------------------

// Decorates a body box with vector accents (cached path geometry) or direct
// D2D primitives (bars, dot rows, mathring, boxed border).
class AccentBox final : public MathBox {
public:
    MathAccentKind kind = MathAccentKind::Hat;
    std::shared_ptr<MathBox> body;
    float bodyX = 0.0f;
    float strokeW = 1.15f;
    float em = 16.0f;
    float padX = 0.0f;
    float topAdjust = 0.0f;

    mutable LocalComPtr<ID2D1PathGeometry> cachedGeom;
    mutable ID2D1Factory* cachedFactory = nullptr;

    static bool usesCachedGeometry(MathAccentKind k) {
        switch (k) {
        case MathAccentKind::Hat:
        case MathAccentKind::WideHat:
        case MathAccentKind::Check:
        case MathAccentKind::Tilde:
        case MathAccentKind::WideTilde:
        case MathAccentKind::Breve:
        case MathAccentKind::Acute:
        case MathAccentKind::Grave:
        case MathAccentKind::Vec:
        case MathAccentKind::OverRightArrow:
        case MathAccentKind::OverLeftArrow:
        case MathAccentKind::OverLeftRightArrow:
        case MathAccentKind::UnderRightArrow:
        case MathAccentKind::UnderLeftArrow:
        case MathAccentKind::Overbrace:
        case MathAccentKind::Underbrace:
        case MathAccentKind::Cancel:
        case MathAccentKind::BCancel:
        case MathAccentKind::XCancel:
            return true;
        default:
            return false;
        }
    }

    void ensureGeometry(ID2D1Factory* factory) const {
        if (!factory || !body || !usesCachedGeometry(kind)) return;
        if (cachedGeom && cachedFactory == factory) return;
        cachedGeom.reset();
        cachedFactory = factory;

        LocalComPtr<ID2D1PathGeometry> geom;
        if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return;
        LocalComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geom->Open(sink.put())) || !sink) return;

        const float bx0 = bodyX;
        const float bx1 = bx0 + body->width;
        const float bcx = (bx0 + bx1) * 0.5f;
        const float topY = -body->ascent + topAdjust;
        const float botY = body->descent;
        const float gap = std::max(1.4f, em * 0.09f);

        switch (kind) {
        case MathAccentKind::Hat:
        case MathAccentKind::WideHat: {
            const float y = topY - gap;
            const float peakH = std::max(3.0f, em * 0.22f);
            const float halfW = (kind == MathAccentKind::WideHat)
                ? std::max(em * 0.25f, body->width * 0.48f)
                : std::min(body->width * 0.48f, em * 0.28f);
            sink->BeginFigure(ptF(bcx - halfW, y), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(bcx, y - peakH));
            sink->AddLine(ptF(bcx + halfW, y));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            break;
        }
        case MathAccentKind::Check: {
            const float peakH = std::max(3.0f, em * 0.20f);
            const float yTop = topY - gap - peakH;
            const float halfW = std::min(body->width * 0.48f, em * 0.26f);
            sink->BeginFigure(ptF(bcx - halfW, yTop), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(bcx, yTop + peakH));
            sink->AddLine(ptF(bcx + halfW, yTop));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            break;
        }
        case MathAccentKind::Tilde:
        case MathAccentKind::WideTilde: {
            const float y = topY - gap - em * 0.08f;
            const float halfW = (kind == MathAccentKind::WideTilde)
                ? std::max(em * 0.28f, body->width * 0.48f)
                : std::min(body->width * 0.48f, em * 0.30f);
            const float amp = std::max(2.0f, em * 0.14f);
            sink->BeginFigure(ptF(bcx - halfW, y + amp * 0.35f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                ptF(bcx - halfW * 0.35f, y - amp * 1.1f),
                ptF(bcx + halfW * 0.35f, y + amp * 1.1f),
                ptF(bcx + halfW, y - amp * 0.35f),
            });
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            break;
        }
        case MathAccentKind::Breve: {
            const float y = topY - gap - em * 0.04f;
            const float halfW = std::min(body->width * 0.46f, em * 0.26f);
            const float dip = std::max(2.4f, em * 0.18f);
            sink->BeginFigure(ptF(bcx - halfW, y - dip * 0.7f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                ptF(bcx - halfW * 0.4f, y + dip * 0.5f),
                ptF(bcx + halfW * 0.4f, y + dip * 0.5f),
                ptF(bcx + halfW, y - dip * 0.7f),
            });
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            break;
        }
        case MathAccentKind::Acute: {
            const float y = topY - gap;
            const float h = std::max(2.6f, em * 0.18f);
            const float dx = std::max(2.0f, em * 0.14f);
            sink->BeginFigure(ptF(bcx - dx * 0.5f, y), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(bcx + dx * 0.8f, y - h));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            break;
        }
        case MathAccentKind::Grave: {
            const float y = topY - gap;
            const float h = std::max(2.6f, em * 0.18f);
            const float dx = std::max(2.0f, em * 0.14f);
            sink->BeginFigure(ptF(bcx + dx * 0.5f, y), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(bcx - dx * 0.8f, y - h));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            break;
        }
        case MathAccentKind::Vec:
        case MathAccentKind::OverRightArrow:
        case MathAccentKind::OverLeftArrow:
        case MathAccentKind::OverLeftRightArrow:
        case MathAccentKind::UnderRightArrow:
        case MathAccentKind::UnderLeftArrow: {
            const bool isUnder = (kind == MathAccentKind::UnderRightArrow || kind == MathAccentKind::UnderLeftArrow);
            const float y = isUnder ? (botY + gap + em * 0.08f) : (topY - gap - em * 0.08f);
            const float head = std::max(2.6f, em * 0.18f);
            const float minShaft = (kind == MathAccentKind::OverLeftRightArrow)
                ? std::max(em * 0.85f, head * 2.8f)
                : std::max(em * 0.55f, head * 2.2f);
            const float minW = std::max({body->width, em * 0.45f, minShaft});
            const float x0 = bcx - minW * 0.5f;
            const float x1 = bcx + minW * 0.5f;
            sink->BeginFigure(ptF(x0, y), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(ptF(x1, y));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (kind == MathAccentKind::OverLeftArrow || kind == MathAccentKind::UnderLeftArrow ||
                kind == MathAccentKind::OverLeftRightArrow) {
                sink->BeginFigure(ptF(x0 + head, y - head * 0.7f), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(ptF(x0, y));
                sink->AddLine(ptF(x0 + head, y + head * 0.7f));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
            }
            if (kind != MathAccentKind::OverLeftArrow && kind != MathAccentKind::UnderLeftArrow) {
                sink->BeginFigure(ptF(x1 - head, y - head * 0.7f), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(ptF(x1, y));
                sink->AddLine(ptF(x1 - head, y + head * 0.7f));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
            }
            break;
        }
        case MathAccentKind::Overbrace:
        case MathAccentKind::Underbrace: {
            const bool over = (kind == MathAccentKind::Overbrace);
            const float yBase = over ? (topY - gap) : (botY + gap);
            const float dir = over ? -1.0f : 1.0f;
            const float bh = std::max(4.0f, em * 0.28f);
            const float yMid = yBase + dir * bh * 0.5f;
            const float yTip = yBase + dir * bh;
            const float braceW = std::max(bx1 - bx0, em * 0.65f);
            const float ax0 = bcx - braceW * 0.5f;
            const float ax1 = bcx + braceW * 0.5f;
            const float r = std::min(bh * 0.65f, braceW * 0.22f);
            sink->BeginFigure(ptF(ax0, yBase), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                ptF(ax0, yMid),
                ptF(ax0 + r * 0.35f, yMid),
                ptF(ax0 + r, yMid),
            });
            sink->AddLine(ptF(bcx - r, yMid));
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                ptF(bcx - r * 0.35f, yMid),
                ptF(bcx, yMid + dir * bh * 0.22f),
                ptF(bcx, yTip),
            });
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                ptF(bcx, yMid + dir * bh * 0.22f),
                ptF(bcx + r * 0.35f, yMid),
                ptF(bcx + r, yMid),
            });
            sink->AddLine(ptF(ax1 - r, yMid));
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                ptF(ax1 - r * 0.35f, yMid),
                ptF(ax1, yMid),
                ptF(ax1, yBase),
            });
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            break;
        }
        case MathAccentKind::Cancel:
        case MathAccentKind::BCancel:
        case MathAccentKind::XCancel: {
            if (kind == MathAccentKind::Cancel || kind == MathAccentKind::XCancel) {
                sink->BeginFigure(ptF(bx0 - 1.0f, botY), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(ptF(bx1 + 1.0f, topY));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
            }
            if (kind == MathAccentKind::BCancel || kind == MathAccentKind::XCancel) {
                sink->BeginFigure(ptF(bx0 - 1.0f, topY), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(ptF(bx1 + 1.0f, botY));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
            }
            break;
        }
        default:
            break;
        }

        if (SUCCEEDED(sink->Close())) {
            cachedGeom = std::move(geom);
        }
    }

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (body) body->draw(rt, brush, originX + bodyX, baselineY, color);
        if (!rt || !brush || !body) return;
        brush->SetColor(color);

        const float bx0 = originX + bodyX;
        const float bx1 = bx0 + body->width;
        const float bcx = (bx0 + bx1) * 0.5f;
        const float topY = baselineY - body->ascent + topAdjust;
        const float botY = baselineY + body->descent;
        const float gap = std::max(1.4f, em * 0.09f);

        if (usesCachedGeometry(kind)) {
            LocalComPtr<ID2D1Factory> factory;
            rt->GetFactory(factory.put());
            ensureGeometry(factory.get());
            if (cachedGeom) {
                ScopedTranslatedTransform tx(rt, originX, baselineY);
                rt->DrawGeometry(cachedGeom.get(), brush, strokeW);
            }
            return;
        }

        switch (kind) {
        case MathAccentKind::Bar:
        case MathAccentKind::Overline: {
            const float y = std::floor(topY - gap) + 0.5f;
            rt->DrawLine(ptF(bx0, y), ptF(bx1, y), brush, strokeW);
            break;
        }
        case MathAccentKind::Underline: {
            const float y = std::floor(botY + gap) + 0.5f;
            rt->DrawLine(ptF(bx0, y), ptF(bx1, y), brush, strokeW);
            break;
        }
        case MathAccentKind::Dot:
        case MathAccentKind::Ddot:
        case MathAccentKind::Dddot:
        case MathAccentKind::Ddddot: {
            const float y = topY - gap - em * 0.06f;
            const float r = std::max(1.1f, em * 0.068f);
            const int count = (kind == MathAccentKind::Dot) ? 1 :
                              (kind == MathAccentKind::Ddot) ? 2 :
                              (kind == MathAccentKind::Dddot) ? 3 : 4;
            const float step = std::max(2.6f, em * 0.16f);
            const float startX = bcx - step * 0.5f * static_cast<float>(count - 1);
            for (int i = 0; i < count; ++i) {
                const D2D1_ELLIPSE e{ptF(startX + step * static_cast<float>(i), y), r, r};
                rt->FillEllipse(&e, brush);
            }
            break;
        }
        case MathAccentKind::MathRing: {
            const float r = std::max(1.5f, em * 0.095f);
            const float y = topY - gap - r;
            const D2D1_ELLIPSE e{ptF(bcx, y), r, r};
            rt->DrawEllipse(&e, brush, strokeW * 0.9f);
            break;
        }
        case MathAccentKind::Boxed: {
            const D2D1_RECT_F r = rcF(bx0 - padX, topY - padX, bx1 + padX, botY + padX);
            rt->DrawRectangle(&r, brush, strokeW);
            break;
        }
        default:
            break;
        }
    }
};

// Draws single or double extensible arrows (\xrightarrow, \xLeftrightarrow,
// etc.) centered on the math axis with centered over/under script boxes.
class ExtArrowBox final : public MathBox {
public:
    std::wstring arrowKind;
    std::shared_ptr<MathBox> over;
    std::shared_ptr<MathBox> under;
    float shaftX0 = 0.0f;
    float shaftX1 = 0.0f;
    float shaftY = 0.0f;
    float overX = 0.0f, overDy = 0.0f;
    float underX = 0.0f, underDy = 0.0f;
    float strokeW = 1.15f;
    float em = 16.0f;

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (over) over->draw(rt, brush, originX + overX, baselineY + overDy, color);
        if (under) under->draw(rt, brush, originX + underX, baselineY + underDy, color);
        if (!rt || !brush) return;

        brush->SetColor(color);
        const float x0 = originX + shaftX0;
        const float x1 = originX + shaftX1;
        const float y = baselineY + shaftY;
        const bool isDouble = (arrowKind == L"xRightarrow" || arrowKind == L"xLeftarrow" || arrowKind == L"xLeftrightarrow");
        const bool leftHead = (arrowKind == L"xleftarrow" || arrowKind == L"xleftrightarrow" ||
                               arrowKind == L"xLeftarrow" || arrowKind == L"xLeftrightarrow");
        const bool rightHead = (arrowKind == L"xrightarrow" || arrowKind == L"xleftrightarrow" ||
                                arrowKind == L"xRightarrow" || arrowKind == L"xLeftrightarrow");
        const float head = std::max(3.2f, em * 0.22f);

        if (isDouble) {
            const float gap = std::max(1.8f, em * 0.11f);
            const float sx0 = leftHead ? (x0 + head * 0.45f) : x0;
            const float sx1 = rightHead ? (x1 - head * 0.45f) : x1;
            rt->DrawLine(ptF(sx0, y - gap * 0.5f), ptF(sx1, y - gap * 0.5f), brush, strokeW);
            rt->DrawLine(ptF(sx0, y + gap * 0.5f), ptF(sx1, y + gap * 0.5f), brush, strokeW);
        } else {
            rt->DrawLine(ptF(x0, y), ptF(x1, y), brush, strokeW);
        }
        if (leftHead) {
            rt->DrawLine(ptF(x0 + head, y - head * 0.68f), ptF(x0, y), brush, strokeW);
            rt->DrawLine(ptF(x0 + head, y + head * 0.68f), ptF(x0, y), brush, strokeW);
        }
        if (rightHead) {
            rt->DrawLine(ptF(x1 - head, y - head * 0.68f), ptF(x1, y), brush, strokeW);
            rt->DrawLine(ptF(x1 - head, y + head * 0.68f), ptF(x1, y), brush, strokeW);
        }
    }
};

// ----------------------------------------------------------------------------
// [SECTION:COLOR_AND_TYPOGRAPHY_HELPERS] Named/hex color parser and glyph classification helpers
// ----------------------------------------------------------------------------

int parseHexDigit(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
    if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
    return -1;
}

// Resolves #RGB, #RRGGBB, or standard LaTeX/CSS color names for \textcolor.
// Sets matched = false if unrecognized so the caller retains inherited color.
D2D1_COLOR_F resolveNamedMathColor(const std::wstring& name, bool& matched) {
    std::wstring low;
    low.reserve(name.size());
    for (wchar_t ch : name) {
        if (ch == L' ' || ch == L'\t') continue;
        low.push_back((ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch);
    }

    if (!low.empty() && low[0] == L'#') {
        if (low.size() == 4) {
            const int r = parseHexDigit(low[1]), g = parseHexDigit(low[2]), b = parseHexDigit(low[3]);
            if (r >= 0 && g >= 0 && b >= 0) {
                matched = true;
                return D2D1_COLOR_F{r / 15.0f, g / 15.0f, b / 15.0f, 1.0f};
            }
        } else if (low.size() == 7) {
            const int r1 = parseHexDigit(low[1]), r0 = parseHexDigit(low[2]);
            const int g1 = parseHexDigit(low[3]), g0 = parseHexDigit(low[4]);
            const int b1 = parseHexDigit(low[5]), b0 = parseHexDigit(low[6]);
            if (r1 >= 0 && r0 >= 0 && g1 >= 0 && g0 >= 0 && b1 >= 0 && b0 >= 0) {
                matched = true;
                return D2D1_COLOR_F{(r1 * 16 + r0) / 255.0f, (g1 * 16 + g0) / 255.0f, (b1 * 16 + b0) / 255.0f, 1.0f};
            }
        }
        matched = false;
        return D2D1_COLOR_F{0, 0, 0, 1};
    }

    matched = true;
    if (low == L"red") return D2D1_COLOR_F{0.85f, 0.20f, 0.20f, 1.0f};
    if (low == L"blue") return D2D1_COLOR_F{0.18f, 0.48f, 0.90f, 1.0f};
    if (low == L"green") return D2D1_COLOR_F{0.16f, 0.62f, 0.28f, 1.0f};
    if (low == L"orange") return D2D1_COLOR_F{0.90f, 0.48f, 0.12f, 1.0f};
    if (low == L"purple" || low == L"violet") return D2D1_COLOR_F{0.58f, 0.28f, 0.82f, 1.0f};
    if (low == L"teal" || low == L"cyan" || low == L"aqua") return D2D1_COLOR_F{0.10f, 0.62f, 0.68f, 1.0f};
    if (low == L"gray" || low == L"grey") return D2D1_COLOR_F{0.52f, 0.54f, 0.58f, 1.0f};
    if (low == L"black") return D2D1_COLOR_F{0.08f, 0.08f, 0.08f, 1.0f};
    if (low == L"white") return D2D1_COLOR_F{0.98f, 0.98f, 0.98f, 1.0f};
    if (low == L"yellow") return D2D1_COLOR_F{0.85f, 0.72f, 0.08f, 1.0f};
    if (low == L"magenta" || low == L"fuchsia") return D2D1_COLOR_F{0.82f, 0.18f, 0.68f, 1.0f};
    if (low == L"pink") return D2D1_COLOR_F{0.92f, 0.45f, 0.62f, 1.0f};
    if (low == L"brown") return D2D1_COLOR_F{0.58f, 0.34f, 0.16f, 1.0f};
    if (low == L"navy") return D2D1_COLOR_F{0.10f, 0.22f, 0.54f, 1.0f};
    if (low == L"maroon") return D2D1_COLOR_F{0.54f, 0.12f, 0.16f, 1.0f};
    if (low == L"olive") return D2D1_COLOR_F{0.48f, 0.52f, 0.12f, 1.0f};
    if (low == L"gold") return D2D1_COLOR_F{0.84f, 0.64f, 0.10f, 1.0f};
    if (low == L"lime") return D2D1_COLOR_F{0.42f, 0.74f, 0.14f, 1.0f};
    if (low == L"silver") return D2D1_COLOR_F{0.72f, 0.74f, 0.78f, 1.0f};
    matched = false;
    return D2D1_COLOR_F{0, 0, 0, 1};
}

// Identifies x-height lowercase Latin and short Greek letters so superscripts
// and accents sit tightly instead of floating at full ascender height.
bool isShortLowercaseVarChar(wchar_t ch) {
    if (ch >= L'a' && ch <= L'z') return true;
    if (ch >= 0x03B1 && ch <= 0x03C9) {
        return ch != 0x03B2 && ch != 0x03B4 && ch != 0x03B6 && ch != 0x03B8 &&
               ch != 0x03BB && ch != 0x03BE && ch != 0x03C6 && ch != 0x03C8;
    }
    return ch == 0x03F5 || ch == 0x03D1 || ch == 0x03D6 || ch == 0x03F1 || ch == 0x03F0;
}

bool isWordOperatorNode(const MathNode& node) {
    if (node.isNamedOp) return true;
    if (node.text.size() > 1) {
        const wchar_t c = node.text[0];
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z')) return true;
    }
    return false;
}

// ----------------------------------------------------------------------------
// [SECTION:MATH_LAYOUT_CORE] MathLayouter dispatch, format cache, text, and row layout
// ----------------------------------------------------------------------------

// Recursive AST-to-MathBox layout engine holding a per-layout DirectWrite
// text format cache and resolved math/CJK/Latin/code font families.
class MathLayouter {
public:
    MathLayouter(IDWriteFactory* factory, float dpiScale, float baseEm, const ResolvedFonts* fonts)
        : dwrite_(factory),
          scale_((std::isfinite(dpiScale) && dpiScale > 0.0f) ? std::clamp(dpiScale, 0.1f, 32.0f) : 1.0f),
          baseEm_((std::isfinite(baseEm) && baseEm > 0.0f) ? std::clamp(baseEm, 1.0f, 10000.0f) : (16.0f * scale_)) {
        const wchar_t* sysFont = px::systemDefaultFontFamily();
        const wchar_t* defMath = preferredMathFontFamily();
        mathFont_ = (fonts && !fonts->math.empty()) ? fonts->math : std::wstring(defMath);
        zhFont_ = (fonts && !fonts->zh.empty()) ? fonts->zh : std::wstring(sysFont);
        enFont_ = (fonts && !fonts->en.empty()) ? fonts->en : std::wstring(sysFont);
        codeFont_ = (fonts && !fonts->code.empty()) ? fonts->code : std::wstring(sysFont);
    }

    void applyNodeStyle(const MathNode& node, float& em, bool& displayStyle) const {
        if (!std::isfinite(em) || em <= 0.0f) em = baseEm_;
        if (node.scriptSizeLevel == 1) {
            em = baseEm_ * 0.72f;
            displayStyle = false;
        } else if (node.scriptSizeLevel >= 2) {
            em = baseEm_ * 0.54f;
            displayStyle = false;
        } else if (node.explicitNormalSize) {
            em = baseEm_;
        }
        em = std::clamp(em, 7.5f * scale_, 10000.0f);
        if (node.displayOverride == 1) displayStyle = true;
        else if (node.displayOverride == 0) displayStyle = false;
    }

    std::shared_ptr<MathBox> build(const MathNode& node, float em, bool displayStyle, int depth = 0) {
        if (!std::isfinite(em) || em <= 0.0f) em = baseEm_;
        if (!dwrite_ || depth > 64) return std::make_shared<EmptyBox>(0.0f, em * 0.7f, em * 0.2f);
        applyNodeStyle(node, em, displayStyle);

        switch (node.kind) {
        case MathNodeKind::Space:
            return std::make_shared<EmptyBox>(std::max(0.0f, node.spaceEm * em), em * 0.65f, em * 0.18f);

        case MathNodeKind::Text:
            return buildText(node, em, displayStyle);

        case MathNodeKind::Row:
            return buildRow(node, em, displayStyle, depth);

        case MathNodeKind::Frac:
            return buildFrac(node, em, displayStyle, depth);

        case MathNodeKind::Sqrt:
            return buildSqrt(node, em, displayStyle, depth);

        case MathNodeKind::Scripts:
            return buildScripts(node, em, displayStyle, depth);

        case MathNodeKind::Delimited:
            return buildDelimited(node, em, displayStyle, depth);

        case MathNodeKind::Accent:
            return buildAccent(node, em, displayStyle, depth);

        case MathNodeKind::Matrix:
            return buildMatrix(node, em, displayStyle, depth);

        case MathNodeKind::OverUnder:
            return buildOverUnder(node, em, displayStyle, depth);

        case MathNodeKind::ExtArrow:
            return buildExtArrow(node, em, displayStyle, depth);

        case MathNodeKind::Color: {
            auto inner = node.children.empty()
                ? std::make_shared<EmptyBox>()
                : build(node.children[0], em, displayStyle, depth + 1);
            auto comp = std::make_shared<CompositeBox>();
            comp->width = inner->width;
            comp->ascent = inner->ascent;
            comp->descent = inner->descent;
            bool ok = false;
            comp->colorOverride = resolveNamedMathColor(node.colorName, ok);
            comp->hasColorOverride = ok;
            comp->items.push_back({std::move(inner), 0.0f, 0.0f});
            return comp;
        }

        case MathNodeKind::Phantom: {
            auto inner = node.children.empty()
                ? std::make_shared<EmptyBox>()
                : build(node.children[0], em, displayStyle, depth + 1);
            auto comp = std::make_shared<CompositeBox>();
            comp->width = (node.phantomMode == 2) ? 0.0f : inner->width;
            comp->ascent = (node.phantomMode == 1) ? 0.0f : inner->ascent;
            comp->descent = (node.phantomMode == 1) ? 0.0f : inner->descent;
            comp->phantom = true;
            return comp;
        }
        }
        return std::make_shared<EmptyBox>();
    }

private:
    struct FormatCacheEntry {
        std::wstring family;
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
        DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL;
        int sizeTenths = 0;
        LocalComPtr<IDWriteTextFormat> fmt;
    };

    IDWriteFactory* dwrite_ = nullptr;
    float scale_ = 1.0f;
    float baseEm_ = 16.0f;
    std::wstring mathFont_;
    std::wstring zhFont_;
    std::wstring enFont_;
    std::wstring codeFont_;
    std::vector<FormatCacheEntry> formatCache_;

    // Perf: caches IDWriteTextFormat by (family, weight, style, 0.1px quantized
    // size) with mixed-script font fallback configured once per unique format.
    IDWriteTextFormat* getOrCreateTextFormat(
        const wchar_t* family,
        DWRITE_FONT_WEIGHT weight,
        DWRITE_FONT_STYLE style,
        float fontSize) {
        if (!dwrite_) return nullptr;
        const float safeSize = (std::isfinite(fontSize) && fontSize > 0.0f)
            ? std::clamp(fontSize, 1.0f, 10000.0f)
            : 16.0f;
        const std::wstring_view famView = family ? std::wstring_view(family) : std::wstring_view{};
        const int sizeTenths = static_cast<int>(std::round(safeSize * 10.0f));
        for (const auto& e : formatCache_) {
            if (e.sizeTenths == sizeTenths && e.weight == weight && e.style == style && e.family == famView) {
                return e.fmt.get();
            }
        }
        LocalComPtr<IDWriteTextFormat> fmt;
        if (FAILED(dwrite_->CreateTextFormat(
                family, nullptr, weight, style, DWRITE_FONT_STRETCH_NORMAL,
                static_cast<float>(sizeTenths) * 0.1f, px::systemDefaultLocaleName(), fmt.put())) || !fmt) {
            return nullptr;
        }
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        applyFontFallback(dwrite_, fmt.get(), zhFont_, mathFont_);
        IDWriteTextFormat* raw = fmt.get();
        formatCache_.push_back({std::wstring(famView), weight, style, sizeTenths, std::move(fmt)});
        return raw;
    }

    // Creates and measures a single TextLeafBox. Scales DirectWrite baseline
    // and descent to tighter math ink metrics and adds italic overhang padding.
    std::shared_ptr<TextLeafBox> makeGlyphBox(
        const std::wstring& text,
        float fontSize,
        DWRITE_FONT_WEIGHT weight,
        DWRITE_FONT_STYLE style,
        const wchar_t* family,
        float padL = 0.0f,
        float padR = 0.0f) {
        auto box = std::make_shared<TextLeafBox>();
        box->padLeft = padL;
        if (text.empty() || !dwrite_) {
            box->width = padL + padR;
            box->ascent = fontSize * 0.72f;
            box->descent = fontSize * 0.22f;
            return box;
        }

        IDWriteTextFormat* fmt = getOrCreateTextFormat(family, weight, style, fontSize);
        if (!fmt) {
            box->width = padL + padR;
            box->ascent = fontSize * 0.72f;
            box->descent = fontSize * 0.22f;
            return box;
        }

        if (FAILED(dwrite_->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), fmt, 10000.0f, 10000.0f, box->layout.put())) ||
            !box->layout) {
            box->width = padL + padR;
            box->ascent = fontSize * 0.72f;
            box->descent = fontSize * 0.22f;
            return box;
        }
        applyMixedScriptFonts(box->layout.get(), text, 0, family ? family : L"", zhFont_);

        DWRITE_TEXT_METRICS tm{};
        if (FAILED(box->layout->GetMetrics(&tm))) {
            box->width = padL + padR;
            box->ascent = fontSize * 0.72f;
            box->descent = fontSize * 0.22f;
            return box;
        }
        UINT32 lineCount = 0;
        DWRITE_LINE_METRICS stackLm[8]{};
        std::vector<DWRITE_LINE_METRICS> heapLm;
        const UINT32 needed = std::max<UINT32>(1u, tm.lineCount);
        DWRITE_LINE_METRICS* lmPtr = stackLm;
        if (needed > 8u) {
            heapLm.resize(needed);
            lmPtr = heapLm.data();
        }
        if (FAILED(box->layout->GetLineMetrics(lmPtr, needed, &lineCount))) {
            lineCount = 0;
        }

        const float textW = std::max(tm.width, tm.widthIncludingTrailingWhitespace);
        const float italicExtra = (style == DWRITE_FONT_STYLE_ITALIC) ? (fontSize * 0.06f) : 0.0f;
        box->width = padL + textW + italicExtra + padR;
        box->layoutBaseline = (lineCount > 0 && lmPtr[0].baseline > 0.0f) ? lmPtr[0].baseline : (fontSize * 0.78f);

        box->ascent = std::max(fontSize * 0.68f, box->layoutBaseline * 0.86f);
        float rawDesc = (lineCount > 0 && lmPtr[0].height > lmPtr[0].baseline)
            ? (lmPtr[0].height - lmPtr[0].baseline)
            : (fontSize * 0.22f);
        float extraLinesH = 0.0f;
        if (lineCount > 1) {
            for (UINT32 li = 1; li < lineCount; ++li) {
                extraLinesH += std::max(0.0f, lmPtr[li].height);
            }
        } else if (lineCount == 0 && tm.height > box->layoutBaseline) {
            rawDesc = std::max(rawDesc, tm.height - box->layoutBaseline);
        }
        box->descent = std::max(fontSize * 0.16f, rawDesc * 0.82f) + extraLinesH;
        return box;
    }

    float scalableDelimWidth(const std::wstring& d, float em, float span) const {
        if (d.empty()) return 0.0f;
        if (d == L"|") return std::max(5.0f * scale_, em * 0.30f);
        if (d == L"\u2016") return std::max(7.0f * scale_, em * 0.42f);
        return std::clamp(em * 0.44f + span * 0.06f, em * 0.42f, em * 0.85f);
    }

    std::shared_ptr<MathBox> buildText(const MathNode& node, float em, bool displayStyle) {
        if (node.delimScale > 0.0f && !node.text.empty()) {
            const float span = em * node.delimScale;
            const float axis = mathAxis(em);
            const float halfSpan = span * 0.5f;
            const float padL = (node.style == MathStyle::Operator) ? (em * 0.16f) : (em * 0.03f);
            const float padR = (node.style == MathStyle::Operator) ? (em * 0.16f) : (em * 0.03f);
            const float dw = scalableDelimWidth(node.text, em, span);
            auto db = std::make_shared<DelimitedBox>();
            db->leftDelim = node.text;
            db->strokeW = std::max(1.1f, em * 0.062f);
            db->useVector = true;
            db->leftW = dw;
            db->delimTop = -(axis + halfSpan);
            db->delimBot = -axis + halfSpan;
            db->leftGlyph = makeGlyphBox(node.text, em, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                         mathFont_.c_str(), 0.0f, 0.0f);
            db->width = dw + padL + padR;
            db->bodyX = padL;
            db->ascent = -db->delimTop;
            db->descent = db->delimBot;
            if (padL > 0.0f) {
                db->width = dw;
                db->bodyX = 0.0f;
                auto comp = std::make_shared<CompositeBox>();
                comp->width = padL + dw + padR;
                comp->ascent = db->ascent;
                comp->descent = db->descent;
                comp->items.push_back({std::move(db), padL, 0.0f});
                return comp;
            }
            return db;
        }

        const wchar_t* font = mathFont_.c_str();
        DWRITE_FONT_WEIGHT weight = node.forceBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
        DWRITE_FONT_STYLE fstyle = DWRITE_FONT_STYLE_NORMAL;
        float size = em;
        float padL = 0.0f;
        float padR = 0.0f;

        switch (node.style) {
        case MathStyle::Italic:
            fstyle = DWRITE_FONT_STYLE_ITALIC;
            break;
        case MathStyle::Bold:
            weight = DWRITE_FONT_WEIGHT_BOLD;
            break;
        case MathStyle::BoldItalic:
            weight = DWRITE_FONT_WEIGHT_BOLD;
            fstyle = DWRITE_FONT_STYLE_ITALIC;
            break;
        case MathStyle::Sans:
            font = enFont_.c_str();
            break;
        case MathStyle::Mono:
            font = codeFont_.c_str();
            size = em * 0.92f;
            break;
        case MathStyle::Operator:
            padL = em * 0.22f;
            padR = em * 0.22f;
            break;
        case MathStyle::Punct:
            padR = em * 0.18f;
            break;
        case MathStyle::BigOp: {
            const bool isWordOp = isWordOperatorNode(node);
            size = isWordOp ? em : (displayStyle ? em * 1.55f : em * 1.15f);
            padL = em * 0.10f;
            padR = em * 0.14f;
            break;
        }
        default:
            break;
        }

        auto box = makeGlyphBox(node.text, size, weight, fstyle, font, padL, padR);
        if (node.style == MathStyle::BigOp && !isWordOperatorNode(node)) {
            const float axis = mathAxis(em);
            const float halfH = box->height() * 0.5f;
            const float shift = (box->ascent - halfH) - axis;
            box->layoutBaseline -= shift;
            box->ascent = axis + halfH;
            box->descent = std::max(0.0f, halfH - axis);
        }
        return box;
    }

    // Lays out a horizontal sequence with context-sensitive unary +/-/pm spacing
    // and thin spacing around named operators (\sin, \lim). allowLeadingUnary is
    // false for odd aligned columns (e.g. "&= x") so leading operators keep binary padding.
    std::shared_ptr<MathBox> buildRow(
        const MathNode& node,
        float em,
        bool displayStyle,
        int depth,
        bool allowLeadingUnary = true) {
        auto comp = std::make_shared<CompositeBox>();
        float x = 0.0f;
        float minX = 0.0f;
        float maxRight = 0.0f;
        float maxA = em * 0.65f;
        float maxD = em * 0.16f;

        auto isNamedFunc = [](const MathNode& m) {
            const MathNode& base = (m.kind == MathNodeKind::Scripts && !m.children.empty()) ? m.children[0] : m;
            return base.kind == MathNodeKind::Text && base.isNamedOp;
        };

        auto isFixedOpeningOrOp = [](const MathNode& m) {
            if (m.kind == MathNodeKind::Space) return true;
            if (m.kind == MathNodeKind::Text) {
                if (m.style == MathStyle::Operator || m.style == MathStyle::Punct ||
                    m.style == MathStyle::BigOp || m.isNamedOp) {
                    return true;
                }
                return m.text == L"(" || m.text == L"[" || m.text == L"{" ||
                       m.text == L"\u27E8" || m.text == L"\u230A" || m.text == L"\u2308";
            }
            if (m.kind == MathNodeKind::Scripts && !m.children.empty()) {
                const MathNode& base = m.children[0];
                return base.kind == MathNodeKind::Text && (base.style == MathStyle::BigOp || base.isNamedOp);
            }
            return false;
        };

        bool prevWasOpeningOrOp = allowLeadingUnary;
        for (size_t i = 0; i < node.children.size(); ++i) {
            const auto& childNode = node.children[i];
            if (childNode.kind == MathNodeKind::Space) {
                x += childNode.spaceEm * em;
                if (childNode.spaceEm > 0.0f) {
                    maxRight = std::max(maxRight, x);
                }
                prevWasOpeningOrOp = true;
                continue;
            }

            const bool isBarDelim = (childNode.kind == MathNodeKind::Text &&
                (childNode.text == L"|" || childNode.text == L"\u2016"));
            const bool isOpenBar = isBarDelim && prevWasOpeningOrOp;

            bool unaryOp = false;
            if (childNode.kind == MathNodeKind::Text && childNode.style == MathStyle::Operator &&
                (childNode.text == L"\u2212" || childNode.text == L"+" || childNode.text == L"\u00B1")) {
                unaryOp = prevWasOpeningOrOp;
            }

            std::shared_ptr<MathBox> cb;
            if (unaryOp) {
                cb = makeGlyphBox(childNode.text, em,
                                  childNode.forceBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                  DWRITE_FONT_STYLE_NORMAL, mathFont_.c_str(), 0.0f, em * 0.04f);
            } else {
                cb = build(childNode, em, displayStyle, depth + 1);
            }

            if (i > 0 && isNamedFunc(childNode) && !prevWasOpeningOrOp) {
                x += em * 0.15f;
            }

            if (i > 0 && isNamedFunc(node.children[i - 1])) {
                const bool nextIsCloseOrOp = (childNode.kind == MathNodeKind::Text &&
                    (childNode.style == MathStyle::Operator || childNode.style == MathStyle::Punct ||
                     childNode.text == L"(" || childNode.text == L"[" ||
                     childNode.text == L")" || childNode.text == L"]" || childNode.text == L"}" ||
                     (isBarDelim && !isOpenBar) ||
                     childNode.text == L"\u27E9" || childNode.text == L"\u230B" || childNode.text == L"\u2309" ||
                     childNode.text == L".")) ||
                    childNode.kind == MathNodeKind::Space;
                if (!nextIsCloseOrOp) {
                    x += em * 0.15f;
                }
            }

            comp->items.push_back({cb, x, 0.0f});
            minX = std::min(minX, x);
            maxRight = std::max(maxRight, x + cb->width);
            x += cb->width;
            maxA = std::max(maxA, cb->ascent);
            maxD = std::max(maxD, cb->descent);
            prevWasOpeningOrOp = isFixedOpeningOrOp(childNode) || isOpenBar;
        }
        if (minX < 0.0f) {
            for (auto& it : comp->items) {
                it.dx -= minX;
            }
            maxRight -= minX;
        }
        comp->width = std::max(0.0f, maxRight);
        comp->ascent = maxA;
        comp->descent = maxD;
        return comp;
    }

    // ------------------------------------------------------------------------
    // [SECTION:MATH_LAYOUT_COMPOUNDS] Fractions, radicals, scripts, delimiters, accents, arrows, matrices
    // ------------------------------------------------------------------------

    std::shared_ptr<MathBox> buildFrac(const MathNode& node, float em, bool displayStyle, int depth) {
        const bool isDisplay = (node.displayOverride >= 0) ? (node.displayOverride == 1) : displayStyle;
        const float childEm = isDisplay ? (em * 0.88f) : (em * 0.72f);

        auto numBox = (node.children.size() > 0)
            ? build(node.children[0], childEm, false, depth + 1)
            : std::make_shared<EmptyBox>();
        auto denBox = (node.children.size() > 1)
            ? build(node.children[1], childEm, false, depth + 1)
            : std::make_shared<EmptyBox>();

        auto fb = std::make_shared<FracBox>();
        fb->hasBar = node.hasBar;
        fb->barThick = std::max(1.0f, std::round(em * 0.055f));
        fb->barPad = em * 0.08f;
        const float innerW = std::max(numBox->width, denBox->width);
        const float sidePad = em * 0.14f;
        fb->width = innerW + sidePad * 2.0f;

        const float axis = mathAxis(em);
        const float gapNum = std::max(2.0f * scale_, em * (isDisplay ? 0.16f : 0.12f));
        const float gapDen = std::max(2.0f * scale_, em * (isDisplay ? 0.18f : 0.13f));

        fb->barY = -axis;
        fb->numX = (fb->width - numBox->width) * 0.5f;
        fb->numDy = -(axis + fb->barThick * 0.5f + gapNum + numBox->descent);
        fb->denX = (fb->width - denBox->width) * 0.5f;
        fb->denDy = -axis + fb->barThick * 0.5f + gapDen + denBox->ascent;

        fb->ascent = std::max(em * 0.70f, -fb->numDy + numBox->ascent);
        fb->descent = std::max(em * 0.22f, fb->denDy + denBox->descent);
        fb->num = std::move(numBox);
        fb->den = std::move(denBox);
        return fb;
    }

    std::shared_ptr<MathBox> buildSqrt(const MathNode& node, float em, bool displayStyle, int depth) {
        auto rad = (node.children.size() > 0)
            ? build(node.children[0], em, displayStyle, depth + 1)
            : std::make_shared<EmptyBox>(em * 0.5f, em * 0.7f, em * 0.15f);
        std::shared_ptr<MathBox> idxBox;
        if (node.children.size() > 1 && !node.children[1].isEmpty()) {
            idxBox = build(node.children[1], em * 0.58f, false, depth + 1);
        }

        auto sb = std::make_shared<SqrtBox>();
        sb->strokeW = std::max(1.05f, em * 0.062f);
        const float topGap = std::max(2.2f * scale_, em * 0.16f);
        sb->hookWidth = std::max(em * 0.56f, (rad->height() + topGap) * 0.28f);
        sb->hookLeft = idxBox ? std::max(0.0f, idxBox->width - sb->hookWidth * 0.28f) : 0.0f;
        sb->radX = sb->hookLeft + sb->hookWidth + em * 0.08f;

        sb->topY = -(rad->ascent + topGap);
        sb->botY = rad->descent + em * 0.04f;
        sb->width = sb->radX + rad->width + em * 0.12f;
        sb->ascent = rad->ascent + topGap + sb->strokeW;
        sb->descent = sb->botY;

        if (idxBox) {
            sb->indexX = sb->hookLeft + sb->hookWidth * 0.28f - idxBox->width;
            if (sb->indexX < 0.0f) sb->indexX = 0.0f;
            sb->indexDy = sb->topY + (sb->botY - sb->topY) * 0.45f - idxBox->descent;
            sb->ascent = std::max(sb->ascent, -sb->indexDy + idxBox->ascent);
            sb->descent = std::max(sb->descent, sb->indexDy + idxBox->descent);
        }
        sb->radicand = std::move(rad);
        sb->indexBox = std::move(idxBox);
        return sb;
    }

    std::shared_ptr<MathBox> buildScripts(const MathNode& node, float em, bool displayStyle, int depth) {
        if (node.children.empty()) return std::make_shared<EmptyBox>();
        const MathNode& baseNode = node.children[0];
        const bool hasSub = node.children.size() > 1 && !node.children[1].isEmpty();
        const bool hasSup = node.children.size() > 2 && !node.children[2].isEmpty();

        auto baseBox = build(baseNode, em, displayStyle, depth + 1);
        const float scriptEm = em * 0.68f;
        auto subBox = hasSub ? build(node.children[1], scriptEm, false, depth + 1) : nullptr;
        auto supBox = hasSup ? build(node.children[2], scriptEm, false, depth + 1) : nullptr;

        // Unwrap single-child Color/Row wrappers to detect BigOp and brace bases.
        const MathNode* effBase = &baseNode;
        while ((effBase->kind == MathNodeKind::Color || effBase->kind == MathNodeKind::Row) &&
               effBase->children.size() == 1) {
            effBase = &effBase->children[0];
        }

        const bool isBigOp = (effBase->kind == MathNodeKind::Text && effBase->style == MathStyle::BigOp);
        const bool isOverUnderBrace = (effBase->kind == MathNodeKind::Accent &&
            (effBase->accent == MathAccentKind::Overbrace || effBase->accent == MathAccentKind::Underbrace));
        bool stackLimits = isOverUnderBrace || (node.limitsMode == 1);
        if (isBigOp && node.limitsMode != 1) {
            if (node.limitsMode == 0) stackLimits = false;
            else stackLimits = displayStyle && !effBase->isIntegralLike;
        }

        auto comp = std::make_shared<CompositeBox>();
        if (stackLimits) {
            const float maxW = std::max({baseBox->width, subBox ? subBox->width : 0.0f, supBox ? supBox->width : 0.0f});
            const float gap = std::max(1.8f * scale_, em * 0.12f);
            comp->width = maxW + em * 0.10f;
            const float baseX = (comp->width - baseBox->width) * 0.5f;
            comp->items.push_back({baseBox, baseX, 0.0f});
            comp->ascent = baseBox->ascent;
            comp->descent = baseBox->descent;

            if (supBox) {
                const float supDy = -(baseBox->ascent + gap + supBox->descent);
                comp->items.push_back({supBox, (comp->width - supBox->width) * 0.5f, supDy});
                comp->ascent = std::max(comp->ascent, -supDy + supBox->ascent);
            }
            if (subBox) {
                const float subDy = baseBox->descent + gap + subBox->ascent;
                comp->items.push_back({subBox, (comp->width - subBox->width) * 0.5f, subDy});
                comp->descent = std::max(comp->descent, subDy + subBox->descent);
            }
            return comp;
        }

        comp->items.push_back({baseBox, 0.0f, 0.0f});
        const float scriptX = baseBox->width + em * 0.03f;
        const bool isShortVar = (effBase->kind == MathNodeKind::Text &&
                                 effBase->style != MathStyle::BigOp &&
                                 effBase->text.size() == 1 &&
                                 isShortLowercaseVarChar(effBase->text[0]));
        float supDy = isShortVar ? -(em * 0.52f) : -std::max(em * 0.38f, baseBox->ascent - em * 0.28f);
        float subDy = std::max(em * 0.24f, baseBox->descent + em * 0.10f);

        // Push simultaneous side superscript/subscript apart if their ink boxes collide.
        if (supBox && subBox) {
            const float supBot = supDy + supBox->descent;
            const float subTop = subDy - subBox->ascent;
            const float minGap = std::max(1.5f * scale_, em * 0.08f);
            if (subTop - supBot < minGap) {
                const float push = (minGap - (subTop - supBot)) * 0.5f;
                supDy -= push;
                subDy += push;
            }
        }

        float scriptW = 0.0f;
        comp->ascent = baseBox->ascent;
        comp->descent = baseBox->descent;
        if (supBox) {
            comp->items.push_back({supBox, scriptX, supDy});
            scriptW = std::max(scriptW, supBox->width);
            comp->ascent = std::max(comp->ascent, -supDy + supBox->ascent);
        }
        if (subBox) {
            comp->items.push_back({subBox, scriptX, subDy});
            scriptW = std::max(scriptW, subBox->width);
            comp->descent = std::max(comp->descent, subDy + subBox->descent);
        }
        comp->width = scriptX + scriptW + em * 0.04f;
        return comp;
    }

    std::shared_ptr<MathBox> buildDelimited(const MathNode& node, float em, bool displayStyle, int depth) {
        auto db = std::make_shared<DelimitedBox>();
        db->leftDelim = node.leftDelim;
        db->rightDelim = node.rightDelim;
        db->strokeW = std::max(1.1f, em * 0.062f);

        std::shared_ptr<MathBox> body;
        bool hasMiddle = false;
        const bool singleMiddle = !node.children.empty() && node.children[0].isMiddleDelim;
        if (singleMiddle) {
            hasMiddle = true;
        } else if (!node.children.empty() && node.children[0].kind == MathNodeKind::Row) {
            for (const auto& ch : node.children[0].children) {
                if (ch.isMiddleDelim) { hasMiddle = true; break; }
            }
        }

        struct SegItem {
            bool isMiddle = false;
            std::wstring middleDelim;
            std::shared_ptr<MathBox> segBox;
        };
        std::vector<SegItem> segs;

        if (!hasMiddle) {
            body = node.children.empty()
                ? std::make_shared<EmptyBox>(em * 0.2f, em * 0.7f, em * 0.2f)
                : build(node.children[0], em, displayStyle, depth + 1);
        } else if (singleMiddle) {
            segs.push_back({true, node.children[0].text, nullptr});
            auto comp = std::make_shared<CompositeBox>();
            comp->ascent = em * 0.65f;
            comp->descent = em * 0.16f;
            body = comp;
        } else {
            const auto& row = node.children[0];
            float segEm = em;
            bool segDisp = displayStyle;
            applyNodeStyle(row, segEm, segDisp);
            MathNode curSeg{};
            curSeg.kind = MathNodeKind::Row;
            for (const auto& ch : row.children) {
                if (ch.isMiddleDelim) {
                    if (!curSeg.children.empty()) {
                        segs.push_back({false, {}, buildRow(curSeg, segEm, segDisp, depth + 1, true)});
                        curSeg.children.clear();
                    }
                    segs.push_back({true, ch.text, nullptr});
                } else {
                    curSeg.children.push_back(ch);
                }
            }
            if (!curSeg.children.empty()) {
                segs.push_back({false, {}, buildRow(curSeg, segEm, segDisp, depth + 1, true)});
            }

            auto comp = std::make_shared<CompositeBox>();
            float maxA = segEm * 0.65f;
            float maxD = segEm * 0.16f;
            for (const auto& s : segs) {
                if (!s.isMiddle && s.segBox) {
                    maxA = std::max(maxA, s.segBox->ascent);
                    maxD = std::max(maxD, s.segBox->descent);
                }
            }
            comp->ascent = maxA;
            comp->descent = maxD;
            body = comp;
        }

        const float axis = mathAxis(em);
        const float halfSpan = std::max(body->ascent - axis, body->descent + axis) + em * 0.08f;
        const float totalSpan = halfSpan * 2.0f;
        db->useVector = (totalSpan > em * 1.28f);

        if (hasMiddle) {
            auto comp = std::static_pointer_cast<CompositeBox>(body);
            float bx = 0.0f;
            for (const auto& s : segs) {
                if (s.isMiddle) {
                    const float pad = em * 0.14f;
                    float mw = 0.0f;
                    std::shared_ptr<MathBox> fg;
                    if (db->useVector) {
                        mw = scalableDelimWidth(s.middleDelim, em, totalSpan);
                        fg = makeGlyphBox(s.middleDelim, em, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                          mathFont_.c_str(), 0.0f, 0.0f);
                    } else {
                        fg = makeGlyphBox(s.middleDelim, em, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                          mathFont_.c_str(), 0.0f, 0.0f);
                        mw = fg->width;
                    }
                    bx += pad;
                    db->middles.push_back({s.middleDelim, bx, mw, std::move(fg)});
                    bx += mw + pad;
                } else if (s.segBox) {
                    comp->items.push_back({s.segBox, bx, 0.0f});
                    bx += s.segBox->width;
                }
            }
            comp->width = bx;
        }

        if (db->useVector) {
            db->leftW = scalableDelimWidth(db->leftDelim, em, totalSpan);
            db->rightW = scalableDelimWidth(db->rightDelim, em, totalSpan);
            db->delimTop = -(axis + halfSpan);
            db->delimBot = -axis + halfSpan;
            if (!db->leftDelim.empty()) {
                db->leftGlyph = makeGlyphBox(db->leftDelim, em, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                             mathFont_.c_str(), 0.0f, 0.0f);
            }
            if (!db->rightDelim.empty()) {
                db->rightGlyph = makeGlyphBox(db->rightDelim, em, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                              mathFont_.c_str(), 0.0f, 0.0f);
            }
        } else {
            if (!db->leftDelim.empty()) {
                db->leftGlyph = makeGlyphBox(db->leftDelim, em, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    mathFont_.c_str(), 0.0f, em * 0.04f);
                db->leftW = db->leftGlyph->width;
            }
            if (!db->rightDelim.empty()) {
                db->rightGlyph = makeGlyphBox(db->rightDelim, em, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    mathFont_.c_str(), em * 0.04f, 0.0f);
                db->rightW = db->rightGlyph->width;
            }
        }

        const float innerPad = db->useVector ? em * 0.08f : 0.0f;
        db->bodyX = db->leftW + (db->leftW > 0.0f ? innerPad : 0.0f);
        db->width = db->bodyX + body->width + (db->rightW > 0.0f ? innerPad + db->rightW : 0.0f);
        float delimA = 0.0f, delimD = 0.0f;
        if (db->useVector) {
            delimA = -db->delimTop;
            delimD = db->delimBot;
        } else {
            if (db->leftGlyph) {
                delimA = std::max(delimA, db->leftGlyph->ascent);
                delimD = std::max(delimD, db->leftGlyph->descent);
            }
            if (db->rightGlyph) {
                delimA = std::max(delimA, db->rightGlyph->ascent);
                delimD = std::max(delimD, db->rightGlyph->descent);
            }
            for (const auto& md : db->middles) {
                if (md.fallbackGlyph) {
                    delimA = std::max(delimA, md.fallbackGlyph->ascent);
                    delimD = std::max(delimD, md.fallbackGlyph->descent);
                }
            }
        }
        db->ascent = std::max(body->ascent, delimA);
        db->descent = std::max(body->descent, delimD);
        db->body = std::move(body);
        return db;
    }

    std::shared_ptr<MathBox> buildAccent(const MathNode& node, float em, bool displayStyle, int depth) {
        auto body = node.children.empty()
            ? std::make_shared<EmptyBox>(em * 0.5f, em * 0.7f, em * 0.2f)
            : build(node.children[0], em, displayStyle, depth + 1);

        auto ab = std::make_shared<AccentBox>();
        ab->kind = node.accent;
        ab->em = em;
        ab->strokeW = std::max(1.05f, em * 0.058f);

        // Lower top accents onto x-height for single short lowercase/Greek variables.
        if (!node.children.empty() && node.children[0].kind == MathNodeKind::Text && node.children[0].text.size() == 1 &&
            node.accent != MathAccentKind::Underline && node.accent != MathAccentKind::Underbrace &&
            node.accent != MathAccentKind::UnderRightArrow && node.accent != MathAccentKind::UnderLeftArrow &&
            node.accent != MathAccentKind::Overbrace && node.accent != MathAccentKind::Boxed &&
            node.accent != MathAccentKind::Cancel && node.accent != MathAccentKind::BCancel &&
            node.accent != MathAccentKind::XCancel) {
            const wchar_t ch = node.children[0].text[0];
            const bool isShortGreek = (ch >= 0x03B1 && ch <= 0x03C9) &&
                ch != 0x03B2 && ch != 0x03B4 && ch != 0x03B6 && ch != 0x03B8 &&
                ch != 0x03BB && ch != 0x03BE && ch != 0x03C6 && ch != 0x03C8;
            const bool isShortLower = (ch == L'a' || ch == L'c' || ch == L'e' || ch == L'g' || ch == L'm' ||
                ch == L'n' || ch == L'o' || ch == L'p' || ch == L'q' || ch == L'r' || ch == L's' ||
                ch == L'u' || ch == L'v' || ch == L'w' || ch == L'x' || ch == L'y' || ch == L'z' ||
                isShortGreek);
            if (isShortLower) {
                ab->topAdjust = em * 0.14f;
            }
        }

        auto minAccentWidth = [](MathAccentKind k, float emVal) -> float {
            switch (k) {
            case MathAccentKind::OverLeftRightArrow:
                return emVal * 0.90f;
            case MathAccentKind::Vec:
            case MathAccentKind::OverRightArrow:
            case MathAccentKind::OverLeftArrow:
            case MathAccentKind::UnderRightArrow:
            case MathAccentKind::UnderLeftArrow:
                return emVal * 0.62f;
            case MathAccentKind::Overbrace:
            case MathAccentKind::Underbrace:
                return emVal * 0.68f;
            case MathAccentKind::WideHat:
            case MathAccentKind::WideTilde:
                return emVal * 0.58f;
            case MathAccentKind::Hat:
            case MathAccentKind::Tilde:
            case MathAccentKind::Check:
            case MathAccentKind::Breve:
                return emVal * 0.44f;
            case MathAccentKind::Ddot:
                return std::max(2.6f, emVal * 0.16f) + std::max(1.1f, emVal * 0.068f) * 2.0f;
            case MathAccentKind::Dddot:
                return std::max(2.6f, emVal * 0.16f) * 2.0f + std::max(1.1f, emVal * 0.068f) * 2.0f;
            case MathAccentKind::Ddddot:
                return std::max(2.6f, emVal * 0.16f) * 3.0f + std::max(1.1f, emVal * 0.068f) * 2.0f;
            case MathAccentKind::Dot:
            case MathAccentKind::MathRing:
            case MathAccentKind::Acute:
            case MathAccentKind::Grave:
                return emVal * 0.28f;
            default:
                return 0.0f;
            }
        };

        const float padX = (node.accent == MathAccentKind::Boxed) ? std::max(4.0f * scale_, em * 0.26f) : em * 0.04f;
        const float minW = minAccentWidth(node.accent, em);
        ab->padX = padX;
        ab->width = std::max(body->width, minW) + padX * 2.0f;
        ab->bodyX = (ab->width - body->width) * 0.5f;
        ab->ascent = body->ascent;
        ab->descent = body->descent;

        switch (node.accent) {
        case MathAccentKind::Underline:
            ab->descent += std::max(3.0f * scale_, em * 0.22f);
            break;
        case MathAccentKind::UnderRightArrow:
        case MathAccentKind::UnderLeftArrow:
            ab->descent += std::max(4.5f * scale_, em * 0.34f);
            break;
        case MathAccentKind::Underbrace:
            ab->descent += std::max(6.0f * scale_, em * 0.42f);
            break;
        case MathAccentKind::Overbrace:
            ab->ascent += std::max(6.0f * scale_, em * 0.42f);
            break;
        case MathAccentKind::Boxed:
            ab->ascent += padX;
            ab->descent += padX;
            break;
        case MathAccentKind::Cancel:
        case MathAccentKind::BCancel:
        case MathAccentKind::XCancel:
            break;
        default: {
            const float extra = std::max(4.5f * scale_, em * 0.34f);
            ab->ascent += std::max(0.0f, extra - ab->topAdjust);
            break;
        }
        }
        ab->body = std::move(body);
        return ab;
    }

    std::shared_ptr<MathBox> buildExtArrow(const MathNode& node, float em, bool displayStyle, int depth) {
        auto over = (node.children.size() > 0 && !node.children[0].isEmpty())
            ? build(node.children[0], em * 0.66f, false, depth + 1) : nullptr;
        auto under = (node.children.size() > 1 && !node.children[1].isEmpty())
            ? build(node.children[1], em * 0.66f, false, depth + 1) : nullptr;
        (void)displayStyle;

        auto eb = std::make_shared<ExtArrowBox>();
        eb->arrowKind = node.arrowKind;
        eb->em = em;
        eb->strokeW = std::max(1.1f, em * 0.058f);

        const float padOp = em * 0.20f;
        const float innerMargin = em * 0.38f;
        const float labelW = std::max(over ? over->width : 0.0f, under ? under->width : 0.0f);
        const float shaftW = std::max(em * 1.35f, labelW + innerMargin * 2.0f);
        const float axis = mathAxis(em);
        const float gap = std::max(2.0f * scale_, em * 0.14f);

        eb->width = padOp * 2.0f + shaftW;
        eb->shaftX0 = padOp;
        eb->shaftX1 = padOp + shaftW;
        eb->shaftY = -axis;

        eb->ascent = axis + std::max(3.5f * scale_, em * 0.26f);
        eb->descent = std::max(em * 0.16f, -axis + std::max(3.5f * scale_, em * 0.26f));

        if (over) {
            eb->overX = padOp + (shaftW - over->width) * 0.5f;
            eb->overDy = eb->shaftY - gap - over->descent;
            eb->ascent = std::max(eb->ascent, -eb->overDy + over->ascent);
        }
        if (under) {
            eb->underX = padOp + (shaftW - under->width) * 0.5f;
            eb->underDy = eb->shaftY + gap + under->ascent;
            eb->descent = std::max(eb->descent, eb->underDy + under->descent);
        }
        eb->over = std::move(over);
        eb->under = std::move(under);
        return eb;
    }

    std::shared_ptr<MathBox> buildOverUnder(const MathNode& node, float em, bool displayStyle, int depth) {
        if (node.children.empty()) return std::make_shared<EmptyBox>();
        auto base = build(node.children[0], em, displayStyle, depth + 1);
        auto over = (node.children.size() > 1 && !node.children[1].isEmpty())
            ? build(node.children[1], em * 0.66f, false, depth + 1) : nullptr;
        auto under = (node.children.size() > 2 && !node.children[2].isEmpty())
            ? build(node.children[2], em * 0.66f, false, depth + 1) : nullptr;

        auto comp = std::make_shared<CompositeBox>();
        const float maxW = std::max({base->width, over ? over->width : 0.0f, under ? under->width : 0.0f});
        const float gap = std::max(1.8f * scale_, em * 0.12f);
        comp->width = maxW + em * 0.12f;
        comp->items.push_back({base, (comp->width - base->width) * 0.5f, 0.0f});
        comp->ascent = base->ascent;
        comp->descent = base->descent;
        if (over) {
            const float dy = -(base->ascent + gap + over->descent);
            comp->items.push_back({over, (comp->width - over->width) * 0.5f, dy});
            comp->ascent = std::max(comp->ascent, -dy + over->ascent);
        }
        if (under) {
            const float dy = base->descent + gap + under->ascent;
            comp->items.push_back({under, (comp->width - under->width) * 0.5f, dy});
            comp->descent = std::max(comp->descent, dy + under->descent);
        }
        return comp;
    }

    std::shared_ptr<MathBox> buildMatrix(const MathNode& node, float em, bool displayStyle, int depth) {
        const float cellEm = node.isSmall ? (em * 0.72f) : em;
        const size_t numRows = node.rows.size();
        size_t numCols = 0;
        for (const auto& r : node.rows) numCols = std::max(numCols, r.size());
        if (numRows == 0 || numCols == 0) return std::make_shared<EmptyBox>();

        std::vector<std::vector<std::shared_ptr<MathBox>>> grid(numRows);
        std::vector<float> colW(numCols, 0.0f);
        std::vector<float> rowA(numRows, cellEm * 0.72f);
        std::vector<float> rowD(numRows, cellEm * 0.24f);

        for (size_t r = 0; r < numRows; ++r) {
            grid[r].resize(numCols);
            for (size_t c = 0; c < node.rows[r].size(); ++c) {
                const auto& cellNode = node.rows[r][c];
                const bool cellDisp = displayStyle && !node.isSmall;
                std::shared_ptr<MathBox> cb;
                if (node.isAligned && (c % 2 == 1) && cellNode.kind == MathNodeKind::Row) {
                    float cellE = cellEm;
                    bool cellD = cellDisp;
                    applyNodeStyle(cellNode, cellE, cellD);
                    cb = buildRow(cellNode, cellE, cellD, depth + 1, false);
                } else {
                    cb = build(cellNode, cellEm, cellDisp, depth + 1);
                }
                colW[c] = std::max(colW[c], cb->width);
                rowA[r] = std::max(rowA[r], cb->ascent);
                rowD[r] = std::max(rowD[r], cb->descent);
                grid[r][c] = std::move(cb);
            }
        }

        auto gapAfterCol = [&](size_t c) -> float {
            if (node.isAligned) {
                return (c % 2 == 0) ? (cellEm * 0.04f) : (cellEm * 1.10f);
            }
            return node.isSmall ? (cellEm * 0.55f) : (cellEm * 0.85f);
        };
        const float rowGap = node.isSmall ? (cellEm * 0.25f) : (cellEm * 0.38f);

        float totalW = 0.0f;
        for (size_t c = 0; c < numCols; ++c) {
            totalW += colW[c];
            if (c + 1 < numCols) totalW += gapAfterCol(c);
        }
        float totalH = 0.0f;
        for (size_t r = 0; r < numRows; ++r) {
            totalH += rowA[r] + rowD[r];
            if (r + 1 < numRows) totalH += rowGap;
        }

        auto comp = std::make_shared<CompositeBox>();
        const float axis = mathAxis(em);
        const float topOffset = -(axis + totalH * 0.5f);
        float yCursor = topOffset;

        for (size_t r = 0; r < numRows; ++r) {
            const float rowBaseY = yCursor + rowA[r];
            float xCursor = 0.0f;
            for (size_t c = 0; c < numCols; ++c) {
                if (grid[r][c]) {
                    char align = 'c';
                    if (c < node.colAligns.size()) align = node.colAligns[c];
                    else if (node.isCases) align = 'l';
                    else if (node.isAligned) align = (c % 2 == 0) ? 'r' : 'l';

                    float dx = xCursor;
                    if (align == 'c') dx += (colW[c] - grid[r][c]->width) * 0.5f;
                    else if (align == 'r') dx += (colW[c] - grid[r][c]->width);
                    comp->items.push_back({grid[r][c], dx, rowBaseY});
                }
                xCursor += colW[c] + ((c + 1 < numCols) ? gapAfterCol(c) : 0.0f);
            }
            yCursor += rowA[r] + rowD[r] + rowGap;
        }

        comp->width = totalW;
        comp->ascent = axis + totalH * 0.5f;
        comp->descent = std::max(0.0f, totalH * 0.5f - axis);

        if (!node.leftDelim.empty() || !node.rightDelim.empty()) {
            auto db = std::make_shared<DelimitedBox>();
            db->leftDelim = node.leftDelim;
            db->rightDelim = node.rightDelim;
            db->strokeW = std::max(1.1f, em * 0.062f);
            const float halfSpan = std::max(comp->ascent - axis, comp->descent + axis) + em * 0.10f;
            const float span = halfSpan * 2.0f;
            db->useVector = true;
            db->leftW = scalableDelimWidth(db->leftDelim, em, span);
            db->rightW = scalableDelimWidth(db->rightDelim, em, span);
            db->delimTop = -(axis + halfSpan);
            db->delimBot = -axis + halfSpan;
            const float pad = em * 0.14f;
            db->bodyX = db->leftW + (db->leftW > 0.0f ? pad : 0.0f);
            db->width = db->bodyX + comp->width + (db->rightW > 0.0f ? pad + db->rightW : 0.0f);
            db->ascent = -db->delimTop;
            db->descent = db->delimBot;
            db->body = std::move(comp);
            return db;
        }
        return comp;
    }
};

}

// ----------------------------------------------------------------------------
// [SECTION:PUBLIC_LAYOUT_API] Public font helper and AST/LaTeX layout entry points
// ----------------------------------------------------------------------------

const wchar_t* preferredMathFontFamily() {
    return defaultMathFontFamily();
}

std::shared_ptr<MathBox> layoutMathAst(
    const MathNode& root,
    IDWriteFactory* dwriteFactory,
    float fontSizePx,
    bool displayStyle,
    float dpiScale,
    const ResolvedFonts* fonts) {
    const float safeDpi = (std::isfinite(dpiScale) && dpiScale > 0.0f)
        ? std::clamp(dpiScale, 0.1f, 32.0f)
        : 1.0f;
    const float safeFontSize = (std::isfinite(fontSizePx) && fontSizePx > 0.0f)
        ? std::clamp(fontSizePx, 1.0f, 10000.0f)
        : (16.0f * safeDpi);
    MathLayouter layouter(dwriteFactory, safeDpi, safeFontSize, fonts);
    return layouter.build(root, safeFontSize, displayStyle);
}

std::shared_ptr<MathBox> layoutLatexMath(
    std::wstring_view latex,
    IDWriteFactory* dwriteFactory,
    float fontSizePx,
    bool displayStyle,
    float dpiScale,
    const ResolvedFonts* fonts) {
    const MathNode ast = parseLatexMath(latex);
    return layoutMathAst(ast, dwriteFactory, fontSizePx, displayStyle, dpiScale, fonts);
}

}
