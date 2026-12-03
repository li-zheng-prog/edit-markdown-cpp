// ===========================================================================
// LaTeX 数学公式二维盒模型排版与 Direct2D/DirectWrite 渲染模块
//
// 职责：
// 1. 实现类 TeX 盒模型（MathBox 派生类体系）：文本字形盒、组合容器盒、
//    分式盒、矢量根号盒、可伸缩定界符盒及各类上下/环绕重音装饰盒。
// 2. 通过 MathLayouter 将 math_ast.cpp 解析出的 MathNode AST 递归测量并
//    排布为带统一基线（baseline）、上伸（ascent）和下伸（descent）度量的二维盒树。
// 3. 在绘制阶段沿基线与数学轴（mathAxis）精确渲染文本与 Direct2D 矢量路径。
// ===========================================================================

#include "math_render.h"
#include "pixel_draw.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace moying {
namespace {

// 轻量级内部 COM 智能指针，自动管理 IDWrite/ID2D1 接口引用计数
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

// Math axis height above baseline (~0.28 of font em, aligns fraction bars, +, -, =)
float mathAxis(float em) { return em * 0.28f; }

// ---------------------------------------------------------------------------
// Concrete MathBox subclasses
// 具体 MathBox 渲染盒模型子类集合
// ---------------------------------------------------------------------------

// 空白占位盒：用于间距命令（\, \quad 等）及空节点回退
class EmptyBox final : public MathBox {
public:
    explicit EmptyBox(float w = 0.0f, float a = 0.0f, float d = 0.0f) {
        width = w;
        ascent = a;
        descent = d;
    }
    void draw(ID2D1RenderTarget*, ID2D1SolidColorBrush*, float, float, D2D1_COLOR_F) const override {}
};

// 文本字形叶盒：持有一个单行 IDWriteTextLayout，绘制时通过 layoutBaseline 精确对齐到外层基线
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
    float dy = 0.0f; // Offset added to baselineY (positive = downward)
};

// 组合容器盒：按相对偏移 (dx, dy) 汇聚多个子盒，支持 \phantom 占位不绘制及颜色覆盖透传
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

// 分式 / 二项式盒：垂直堆叠分子与分母，并在数学轴位置按像素半偏移绘制清晰分数线
class FracBox final : public MathBox {
public:
    std::shared_ptr<MathBox> num;
    std::shared_ptr<MathBox> den;
    float numX = 0.0f, numDy = 0.0f;
    float denX = 0.0f, denDy = 0.0f;
    float barY = 0.0f; // offset relative to baselineY (negative = above baseline)
    float barPad = 0.0f;
    float barThick = 1.0f;
    bool hasBar = true;

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (num) num->draw(rt, brush, originX + numX, baselineY + numDy, color);
        if (den) den->draw(rt, brush, originX + denX, baselineY + denDy, color);
        if (hasBar && rt && brush) {
            brush->SetColor(color);
            const float y = std::floor(baselineY + barY) + 0.5f;
            const D2D1_RECT_F r = rcF(originX + barPad, y - barThick * 0.5f, originX + width - barPad, y + barThick * 0.5f);
            rt->FillRectangle(&r, brush);
        }
    }
};

// 根式盒：以纯矢量折线绘制根号勾与顶横线，可选在左上方叠加开方次数子盒（indexBox）
class SqrtBox final : public MathBox {
public:
    std::shared_ptr<MathBox> radicand;
    std::shared_ptr<MathBox> indexBox;
    float indexX = 0.0f, indexDy = 0.0f;
    float radX = 0.0f;
    float hookLeft = 0.0f;
    float hookWidth = 0.0f;
    float topY = 0.0f;    // negative offset from baselineY
    float botY = 0.0f;    // positive offset from baselineY
    float strokeW = 1.2f;

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (indexBox) indexBox->draw(rt, brush, originX + indexX, baselineY + indexDy, color);
        if (radicand) radicand->draw(rt, brush, originX + radX, baselineY, color);
        if (!rt || !brush) return;

        brush->SetColor(color);
        const float yTop = baselineY + topY;
        const float yBot = baselineY + botY;
        const float midY = yTop + (yBot - yTop) * 0.58f;
        const float x0 = originX + hookLeft;
        const float x1 = x0 + hookWidth * 0.22f;
        const float x2 = x0 + hookWidth * 0.50f;
        const float x3 = originX + radX - strokeW * 0.8f;
        const float x4 = originX + width - strokeW * 0.5f;

        // Crisp vector radical path: small tick -> dip down -> sharp upstroke -> overline bar
        rt->DrawLine(ptF(x0, midY + (yBot - midY) * 0.12f), ptF(x1, midY), brush, strokeW * 0.95f);
        rt->DrawLine(ptF(x1, midY), ptF(x2, yBot - strokeW * 0.3f), brush, strokeW * 1.45f);
        rt->DrawLine(ptF(x2, yBot - strokeW * 0.3f), ptF(x3, yTop + strokeW * 0.5f), brush, strokeW);
        rt->DrawLine(ptF(x3 - strokeW * 0.3f, yTop + strokeW * 0.5f), ptF(x4, yTop + strokeW * 0.5f), brush, strokeW);
    }
};

// Crisp vector scalable delimiter drawer for tall parens, brackets, braces, bars, angles
// 可伸缩矢量定界符绘制器：按目标高度绘制清晰无失真的竖线、方括号、上下取整、尖括号、斜杠及贝塞尔圆/花括号
void drawScalableDelimiter(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* brush,
    const std::wstring& delim,
    float x,
    float topY,
    float botY,
    float delimW,
    float strokeW) {
    if (!rt || !brush || delim.empty()) return;
    const float h = std::max(4.0f, botY - topY);
    const float midY = (topY + botY) * 0.5f;
    const float cx = x + delimW * 0.5f;
    const float pad = std::max(1.5f, delimW * 0.18f);

    if (delim == L"|") {
        const float px = std::floor(cx) + 0.5f;
        rt->DrawLine(ptF(px, topY), ptF(px, botY), brush, strokeW);
        return;
    }
    if (delim == L"\u2016") { // ‖
        const float gap = std::max(2.2f, delimW * 0.24f);
        rt->DrawLine(ptF(cx - gap * 0.5f, topY), ptF(cx - gap * 0.5f, botY), brush, strokeW);
        rt->DrawLine(ptF(cx + gap * 0.5f, topY), ptF(cx + gap * 0.5f, botY), brush, strokeW);
        return;
    }
    if (delim == L"[" || delim == L"]") {
        const bool left = (delim == L"[");
        const float stemX = left ? (x + pad) : (x + delimW - pad);
        const float tipX = left ? (x + delimW - pad * 0.4f) : (x + pad * 0.4f);
        rt->DrawLine(ptF(tipX, topY + strokeW * 0.5f), ptF(stemX, topY + strokeW * 0.5f), brush, strokeW);
        rt->DrawLine(ptF(stemX, topY), ptF(stemX, botY), brush, strokeW);
        rt->DrawLine(ptF(stemX, botY - strokeW * 0.5f), ptF(tipX, botY - strokeW * 0.5f), brush, strokeW);
        return;
    }
    if (delim == L"\u230A" || delim == L"\u230B") { // ⌊ ⌋
        const bool left = (delim == L"\u230A");
        const float stemX = left ? (x + pad) : (x + delimW - pad);
        const float tipX = left ? (x + delimW - pad * 0.4f) : (x + pad * 0.4f);
        rt->DrawLine(ptF(stemX, topY), ptF(stemX, botY), brush, strokeW);
        rt->DrawLine(ptF(stemX, botY - strokeW * 0.5f), ptF(tipX, botY - strokeW * 0.5f), brush, strokeW);
        return;
    }
    if (delim == L"\u2308" || delim == L"\u2309") { // ⌈ ⌉
        const bool left = (delim == L"\u2308");
        const float stemX = left ? (x + pad) : (x + delimW - pad);
        const float tipX = left ? (x + delimW - pad * 0.4f) : (x + pad * 0.4f);
        rt->DrawLine(ptF(tipX, topY + strokeW * 0.5f), ptF(stemX, topY + strokeW * 0.5f), brush, strokeW);
        rt->DrawLine(ptF(stemX, topY), ptF(stemX, botY), brush, strokeW);
        return;
    }
    if (delim == L"\u27E8" || delim == L"\u27E9") { // ⟨ ⟩
        const bool left = (delim == L"\u27E8");
        const float apexX = left ? (x + pad) : (x + delimW - pad);
        const float openX = left ? (x + delimW - pad * 0.3f) : (x + pad * 0.3f);
        rt->DrawLine(ptF(openX, topY), ptF(apexX, midY), brush, strokeW);
        rt->DrawLine(ptF(apexX, midY), ptF(openX, botY), brush, strokeW);
        return;
    }
    if (delim == L"/" || delim == L"\\") {
        const bool fwd = (delim == L"/");
        rt->DrawLine(ptF(fwd ? x + delimW - pad : x + pad, topY),
                     ptF(fwd ? x + pad : x + delimW - pad, botY), brush, strokeW);
        return;
    }

    // Smooth Bezier paths for '(' ')' and '{' '}'
    LocalComPtr<ID2D1Factory> factory;
    rt->GetFactory(factory.put());
    if (!factory) return;

    LocalComPtr<ID2D1PathGeometry> geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return;
    LocalComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return;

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
    } else if (delim == L"{" || delim == L"}") {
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
    } else {
        sink->Close();
        return;
    }

    if (SUCCEEDED(sink->Close())) {
        rt->DrawGeometry(geom.get(), brush, strokeW);
    }
}

// 定界符包裹盒（\left...\right 及矩阵括号）：小高度使用字体字形，高内容自动切换矢量绘制
class DelimitedBox final : public MathBox {
public:
    std::wstring leftDelim;
    std::wstring rightDelim;
    std::shared_ptr<MathBox> leftGlyph;
    std::shared_ptr<MathBox> rightGlyph;
    std::shared_ptr<MathBox> body;
    float leftW = 0.0f;
    float rightW = 0.0f;
    float bodyX = 0.0f;
    float delimTop = 0.0f; // offset from baselineY (negative)
    float delimBot = 0.0f; // offset from baselineY (positive)
    float strokeW = 1.2f;
    bool useVector = false;

    void draw(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, float originX, float baselineY, D2D1_COLOR_F color) const override {
        if (body) body->draw(rt, brush, originX + bodyX, baselineY, color);
        if (!rt || !brush) return;
        brush->SetColor(color);
        if (useVector) {
            if (!leftDelim.empty()) {
                drawScalableDelimiter(rt, brush, leftDelim, originX, baselineY + delimTop, baselineY + delimBot, leftW, strokeW);
            }
            if (!rightDelim.empty()) {
                drawScalableDelimiter(rt, brush, rightDelim, originX + width - rightW, baselineY + delimTop, baselineY + delimBot, rightW, strokeW);
            }
        } else {
            if (leftGlyph) leftGlyph->draw(rt, brush, originX, baselineY, color);
            if (rightGlyph) rightGlyph->draw(rt, brush, originX + width - rightW, baselineY, color);
        }
    }
};

// 重音与装饰盒：在主体盒上方/下方/四周绘制线、帽、波浪、向量箭头、点、花括号、删除线或外框
class AccentBox final : public MathBox {
public:
    MathAccentKind kind = MathAccentKind::Hat;
    std::shared_ptr<MathBox> body;
    float bodyX = 0.0f;
    float strokeW = 1.15f;
    float em = 16.0f;
    float topAdjust = 0.0f;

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
        case MathAccentKind::Hat:
        case MathAccentKind::WideHat: {
            const float y = topY - gap;
            const float peakH = std::max(3.0f, em * 0.22f);
            const float halfW = (kind == MathAccentKind::WideHat)
                ? std::max(em * 0.25f, body->width * 0.48f)
                : std::min(body->width * 0.48f, em * 0.28f);
            rt->DrawLine(ptF(bcx - halfW, y), ptF(bcx, y - peakH), brush, strokeW);
            rt->DrawLine(ptF(bcx, y - peakH), ptF(bcx + halfW, y), brush, strokeW);
            break;
        }
        case MathAccentKind::Tilde:
        case MathAccentKind::WideTilde: {
            const float y = topY - gap - em * 0.08f;
            const float halfW = (kind == MathAccentKind::WideTilde)
                ? std::max(em * 0.28f, body->width * 0.48f)
                : std::min(body->width * 0.48f, em * 0.30f);
            const float amp = std::max(2.0f, em * 0.14f);
            LocalComPtr<ID2D1Factory> factory;
            rt->GetFactory(factory.put());
            LocalComPtr<ID2D1PathGeometry> geom;
            LocalComPtr<ID2D1GeometrySink> sink;
            if (factory && SUCCEEDED(factory->CreatePathGeometry(geom.put())) && SUCCEEDED(geom->Open(sink.put()))) {
                sink->BeginFigure(ptF(bcx - halfW, y + amp * 0.35f), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddBezier(D2D1_BEZIER_SEGMENT{
                    ptF(bcx - halfW * 0.35f, y - amp * 1.1f),
                    ptF(bcx + halfW * 0.35f, y + amp * 1.1f),
                    ptF(bcx + halfW, y - amp * 0.35f),
                });
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                if (SUCCEEDED(sink->Close())) rt->DrawGeometry(geom.get(), brush, strokeW);
            }
            break;
        }
        case MathAccentKind::Vec:
        case MathAccentKind::OverRightArrow:
        case MathAccentKind::OverLeftArrow: {
            const float y = std::floor(topY - gap - em * 0.08f) + 0.5f;
            const float x0 = bx0;
            const float x1 = bx1;
            const float head = std::max(2.6f, em * 0.18f);
            rt->DrawLine(ptF(x0, y), ptF(x1, y), brush, strokeW);
            if (kind == MathAccentKind::OverLeftArrow) {
                rt->DrawLine(ptF(x0 + head, y - head * 0.7f), ptF(x0, y), brush, strokeW);
                rt->DrawLine(ptF(x0 + head, y + head * 0.7f), ptF(x0, y), brush, strokeW);
            } else {
                rt->DrawLine(ptF(x1 - head, y - head * 0.7f), ptF(x1, y), brush, strokeW);
                rt->DrawLine(ptF(x1 - head, y + head * 0.7f), ptF(x1, y), brush, strokeW);
            }
            break;
        }
        case MathAccentKind::Dot:
        case MathAccentKind::Ddot: {
            const float y = topY - gap - em * 0.06f;
            const float r = std::max(1.2f, em * 0.075f);
            if (kind == MathAccentKind::Dot) {
                const D2D1_ELLIPSE e{ptF(bcx, y), r, r};
                rt->FillEllipse(&e, brush);
            } else {
                const float sep = std::max(2.6f, em * 0.16f);
                const D2D1_ELLIPSE e1{ptF(bcx - sep, y), r, r};
                const D2D1_ELLIPSE e2{ptF(bcx + sep, y), r, r};
                rt->FillEllipse(&e1, brush);
                rt->FillEllipse(&e2, brush);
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
            const float r = std::min(bh * 0.5f, (bx1 - bx0) * 0.18f);
            rt->DrawLine(ptF(bx0, yBase), ptF(bx0 + r, yMid), brush, strokeW);
            rt->DrawLine(ptF(bx0 + r, yMid), ptF(bcx - r, yMid), brush, strokeW);
            rt->DrawLine(ptF(bcx - r, yMid), ptF(bcx, yTip), brush, strokeW);
            rt->DrawLine(ptF(bcx, yTip), ptF(bcx + r, yMid), brush, strokeW);
            rt->DrawLine(ptF(bcx + r, yMid), ptF(bx1 - r, yMid), brush, strokeW);
            rt->DrawLine(ptF(bx1 - r, yMid), ptF(bx1, yBase), brush, strokeW);
            break;
        }
        case MathAccentKind::Cancel: {
            rt->DrawLine(ptF(bx0 - 1.0f, botY), ptF(bx1 + 1.0f, topY), brush, strokeW);
            break;
        }
        case MathAccentKind::Boxed: {
            const float pad = std::max(3.0f, em * 0.22f);
            const D2D1_RECT_F r = rcF(bx0 - pad, topY - pad, bx1 + pad, botY + pad);
            rt->DrawRectangle(&r, brush, strokeW);
            break;
        }
        }
    }
};

// ---------------------------------------------------------------------------
// Recursive TeX-style MathBox Builder
// 递归 TeX 风格二维盒模型排版引擎
// ---------------------------------------------------------------------------

// 解析 \textcolor{name}{...} 支持的常用命名颜色
D2D1_COLOR_F resolveNamedMathColor(const std::wstring& name, bool& matched) {
    matched = true;
    if (name == L"red") return D2D1_COLOR_F{0.85f, 0.20f, 0.20f, 1.0f};
    if (name == L"blue") return D2D1_COLOR_F{0.18f, 0.48f, 0.90f, 1.0f};
    if (name == L"green") return D2D1_COLOR_F{0.16f, 0.62f, 0.28f, 1.0f};
    if (name == L"orange") return D2D1_COLOR_F{0.90f, 0.48f, 0.12f, 1.0f};
    if (name == L"purple" || name == L"violet") return D2D1_COLOR_F{0.58f, 0.28f, 0.82f, 1.0f};
    if (name == L"teal" || name == L"cyan") return D2D1_COLOR_F{0.10f, 0.62f, 0.68f, 1.0f};
    if (name == L"gray" || name == L"grey") return D2D1_COLOR_F{0.52f, 0.54f, 0.58f, 1.0f};
    matched = false;
    return D2D1_COLOR_F{0, 0, 0, 1};
}

// 核心排版器：维护 DirectWrite 工厂、DPI 缩放与多语种字体配置，递归将 MathNode 转为 MathBox
class MathLayouter {
public:
    MathLayouter(IDWriteFactory* factory, float dpiScale, const ResolvedFonts* fonts)
        : dwrite_(factory), scale_(dpiScale) {
        const wchar_t* sysFont = px::systemDefaultFontFamily();
        const wchar_t* defMath = preferredMathFontFamily();
        mathFont_ = (fonts && !fonts->math.empty()) ? fonts->math : std::wstring(defMath);
        zhFont_ = (fonts && !fonts->zh.empty()) ? fonts->zh : std::wstring(sysFont);
        enFont_ = (fonts && !fonts->en.empty()) ? fonts->en : std::wstring(sysFont);
        codeFont_ = (fonts && !fonts->code.empty()) ? fonts->code : std::wstring(sysFont);
    }

    // 递归构建入口：带最大深度 36 保护与最小字号下限约束
    std::shared_ptr<MathBox> build(const MathNode& node, float em, bool displayStyle, int depth = 0) {
        if (!dwrite_ || depth > 36) return std::make_shared<EmptyBox>(0.0f, em * 0.7f, em * 0.2f);
        em = std::max(7.5f * scale_, em);
        if (node.displayOverride == 1) displayStyle = true;
        else if (node.displayOverride == 0) displayStyle = false;

        switch (node.kind) {
        case MathNodeKind::Space:
            return std::make_shared<EmptyBox>(node.spaceEm * em, em * 0.65f, em * 0.18f);

        case MathNodeKind::Text:
            return buildText(node, em, displayStyle);

        case MathNodeKind::Row:
            return buildRow(node, em, displayStyle, depth + 1);

        case MathNodeKind::Frac:
            return buildFrac(node, em, displayStyle, depth + 1);

        case MathNodeKind::Sqrt:
            return buildSqrt(node, em, displayStyle, depth + 1);

        case MathNodeKind::Scripts:
            return buildScripts(node, em, displayStyle, depth + 1);

        case MathNodeKind::Delimited:
            return buildDelimited(node, em, displayStyle, depth + 1);

        case MathNodeKind::Accent:
            return buildAccent(node, em, displayStyle, depth + 1);

        case MathNodeKind::Matrix:
            return buildMatrix(node, em, displayStyle, depth + 1);

        case MathNodeKind::OverUnder:
            return buildOverUnder(node, em, displayStyle, depth + 1);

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
            comp->width = inner->width;
            comp->ascent = inner->ascent;
            comp->descent = inner->descent;
            comp->phantom = true;
            return comp;
        }
        }
        return std::make_shared<EmptyBox>();
    }

private:
    IDWriteFactory* dwrite_ = nullptr;
    float scale_ = 1.0f;
    std::wstring mathFont_;
    std::wstring zhFont_;
    std::wstring enFont_;
    std::wstring codeFont_;

    // 构造单行文本字形盒：创建无折行 TextLayout、绑定混排字体回退并收缩视觉 ascent/descent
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

        LocalComPtr<IDWriteTextFormat> fmt;
        if (FAILED(dwrite_->CreateTextFormat(
                family, nullptr, weight, style, DWRITE_FONT_STRETCH_NORMAL, fontSize, px::systemDefaultLocaleName(), fmt.put())) || !fmt) {
            box->width = padL + padR;
            box->ascent = fontSize * 0.72f;
            box->descent = fontSize * 0.22f;
            return box;
        }
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        applyFontFallback(dwrite_, fmt.get(), zhFont_, preferredMathFontFamily());

        if (FAILED(dwrite_->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), fmt.get(), 10000.0f, 10000.0f, box->layout.put())) ||
            !box->layout) {
            box->width = padL + padR;
            box->ascent = fontSize * 0.72f;
            box->descent = fontSize * 0.22f;
            return box;
        }
        applyMixedScriptFonts(box->layout.get(), text, 0, family ? family : L"", zhFont_);

        DWRITE_TEXT_METRICS tm{};
        DWRITE_LINE_METRICS lm{};
        UINT32 lineCount = 0;
        box->layout->GetMetrics(&tm);
        box->layout->GetLineMetrics(&lm, 1, &lineCount);

        const float textW = std::max(tm.width, tm.widthIncludingTrailingWhitespace);
        // Tight italic overhang compensation so italic variables don't clip into scripts/delimiters
        const float italicExtra = (style == DWRITE_FONT_STYLE_ITALIC) ? (fontSize * 0.06f) : 0.0f;
        box->width = padL + textW + italicExtra + padR;
        box->layoutBaseline = (lineCount > 0 && lm.baseline > 0.0f) ? lm.baseline : (fontSize * 0.78f);

        // Use tight visual ascent/descent around baseline so fractions, roots, and accents hug glyphs tightly
        box->ascent = std::max(fontSize * 0.68f, box->layoutBaseline * 0.86f);
        const float rawDesc = (lineCount > 0 && lm.height > lm.baseline) ? (lm.height - lm.baseline) : (fontSize * 0.22f);
        box->descent = std::max(fontSize * 0.16f, rawDesc * 0.82f);
        return box;
    }

    // 文本/符号叶节点排版：按 MathStyle 选定字体样式与留白，并将符号型大型运算符居中到数学轴
    std::shared_ptr<MathBox> buildText(const MathNode& node, float em, bool displayStyle) {
        const wchar_t* font = mathFont_.c_str();
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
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
            const bool isWordOp = (node.text.size() > 1 && node.text[0] >= L'a' && node.text[0] <= L'z');
            size = isWordOp ? em : (displayStyle ? em * 1.55f : em * 1.15f);
            padL = em * 0.10f;
            padR = em * 0.14f;
            break;
        }
        default:
            break;
        }

        auto box = makeGlyphBox(node.text, size, weight, fstyle, font, padL, padR);
        // Center oversized symbolic BigOp (\sum, \prod, \int) symmetrically on the math axis
        if (node.style == MathStyle::BigOp && !(node.text.size() > 1 && node.text[0] >= L'a' && node.text[0] <= L'z')) {
            const float axis = mathAxis(em);
            const float halfH = box->height() * 0.5f;
            const float shift = (box->ascent - halfH) - axis;
            box->layoutBaseline -= shift;
            box->ascent = axis + halfH;
            box->descent = std::max(0.0f, halfH - axis);
        }
        return box;
    }

    // 水平行排版：串联子盒并处理一元正负号紧凑间距与正体命名函数（\sin/\log 等）前后微距
    std::shared_ptr<MathBox> buildRow(const MathNode& node, float em, bool displayStyle, int depth) {
        auto comp = std::make_shared<CompositeBox>();
        float x = 0.0f;
        float maxA = em * 0.65f;
        float maxD = em * 0.16f;

        for (size_t i = 0; i < node.children.size(); ++i) {
            const auto& childNode = node.children[i];
            // Unary minus/plus at start of row or right after operator/open delimiter uses tighter spacing
            bool unaryOp = false;
            if (childNode.kind == MathNodeKind::Text && childNode.style == MathStyle::Operator &&
                (childNode.text == L"\u2212" || childNode.text == L"+" || childNode.text == L"\u00B1")) {
                if (i == 0) {
                    unaryOp = true;
                } else {
                    const auto& prev = node.children[i - 1];
                    if (prev.kind == MathNodeKind::Text &&
                        (prev.style == MathStyle::Operator || prev.style == MathStyle::Punct ||
                         prev.text == L"(" || prev.text == L"[" || prev.text == L"{")) {
                        unaryOp = true;
                    }
                }
            }

            std::shared_ptr<MathBox> cb;
            if (unaryOp) {
                cb = makeGlyphBox(childNode.text, em, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    mathFont_.c_str(), 0.0f, em * 0.04f);
            } else {
                cb = build(childNode, em, displayStyle, depth + 1);
            }

            // Thin breathing space BEFORE upright named functions (\sin, \cos^n, \log_2, \exp) when preceded by a variable/number/script
            auto isNamedFunc = [](const MathNode& m) {
                const MathNode& base = (m.kind == MathNodeKind::Scripts && !m.children.empty()) ? m.children[0] : m;
                return base.kind == MathNodeKind::Text &&
                    (base.style == MathStyle::Roman || base.style == MathStyle::BigOp) &&
                    base.text.size() >= 2 && base.text[0] >= L'a' && base.text[0] <= L'z';
            };
            if (i > 0 && isNamedFunc(childNode)) {
                const auto& prev = node.children[i - 1];
                const bool prevIsOpOrOpen = (prev.kind == MathNodeKind::Text &&
                    (prev.style == MathStyle::Operator || prev.style == MathStyle::Punct ||
                     prev.text == L"(" || prev.text == L"[" || prev.text == L"{")) ||
                    prev.kind == MathNodeKind::Space;
                if (!prevIsOpOrOpen) {
                    x += em * 0.15f;
                }
            }

            // Thin breathing space AFTER upright named functions like \sin x, \cos^3 x, \log n
            if (i > 0 && isNamedFunc(node.children[i - 1])) {
                const bool nextIsCloseOrOp = (childNode.kind == MathNodeKind::Text &&
                    (childNode.style == MathStyle::Operator || childNode.style == MathStyle::Punct ||
                     childNode.text == L"(" || childNode.text == L"[" ||
                     childNode.text == L")" || childNode.text == L"]" || childNode.text == L"}" ||
                     childNode.text == L"|" || childNode.text == L".")) ||
                    childNode.kind == MathNodeKind::Space;
                if (!nextIsCloseOrOp) {
                    x += em * 0.15f;
                }
            }

            comp->items.push_back({cb, x, 0.0f});
            x += cb->width;
            maxA = std::max(maxA, cb->ascent);
            maxD = std::max(maxD, cb->descent);
        }
        comp->width = std::max(0.0f, x);
        comp->ascent = maxA;
        comp->descent = maxD;
        return comp;
    }

    // 分式排版：根据行间/行内模式缩减分子分母字号，沿数学轴对称排布分子、分数线与分母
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

    // 根式排版：根据被开方数高度自适应根号钩宽，并在左上侧安放可选的开方次数盒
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
        sb->hookLeft = idxBox ? std::max(0.0f, idxBox->width - sb->hookWidth * 0.36f) : 0.0f;
        sb->radX = sb->hookLeft + sb->hookWidth + em * 0.08f;

        sb->topY = -(rad->ascent + topGap);
        sb->botY = rad->descent + em * 0.04f;
        sb->width = sb->radX + rad->width + em * 0.12f;
        sb->ascent = rad->ascent + topGap + sb->strokeW;
        sb->descent = sb->botY;

        if (idxBox) {
            sb->indexX = sb->hookLeft + sb->hookWidth * 0.38f - idxBox->width;
            if (sb->indexX < 0.0f) sb->indexX = 0.0f;
            sb->indexDy = sb->topY + (sb->botY - sb->topY) * 0.45f - idxBox->descent;
            sb->ascent = std::max(sb->ascent, -sb->indexDy + idxBox->ascent);
        }
        sb->radicand = std::move(rad);
        sb->indexBox = std::move(idxBox);
        return sb;
    }

    // 上下标排版：区分垂直堆叠上下限（如 display 模式的 \sum/\lim 或上下花括号）与常规右侧上下标；
    // 右侧上下标同时存在时自动检测并推开纵向重叠。
    std::shared_ptr<MathBox> buildScripts(const MathNode& node, float em, bool displayStyle, int depth) {
        if (node.children.empty()) return std::make_shared<EmptyBox>();
        const MathNode& baseNode = node.children[0];
        const bool hasSub = node.children.size() > 1 && !node.children[1].isEmpty();
        const bool hasSup = node.children.size() > 2 && !node.children[2].isEmpty();

        auto baseBox = build(baseNode, em, displayStyle, depth + 1);
        const float scriptEm = em * 0.68f;
        auto subBox = hasSub ? build(node.children[1], scriptEm, false, depth + 1) : nullptr;
        auto supBox = hasSup ? build(node.children[2], scriptEm, false, depth + 1) : nullptr;

        // Determine stacked limits above/below vs side scripts
        const bool isBigOp = (baseNode.kind == MathNodeKind::Text && baseNode.style == MathStyle::BigOp);
        const bool isOverUnderBrace = (baseNode.kind == MathNodeKind::Accent &&
            (baseNode.accent == MathAccentKind::Overbrace || baseNode.accent == MathAccentKind::Underbrace));
        bool stackLimits = isOverUnderBrace;
        if (isBigOp) {
            if (node.limitsMode == 1) stackLimits = true;
            else if (node.limitsMode == 0) stackLimits = false;
            else stackLimits = displayStyle && !baseNode.isIntegralLike;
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

        // Standard side superscript / subscript
        comp->items.push_back({baseBox, 0.0f, 0.0f});
        const float scriptX = baseBox->width + em * 0.03f;
        float supDy = -std::max(em * 0.38f, baseBox->ascent - em * 0.28f);
        float subDy = std::max(em * 0.24f, baseBox->descent + em * 0.10f);

        // Prevent overlap between simultaneous sup and sub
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

    // 自动伸缩定界符排版：以数学轴为中心对称延展跨度，高度超过 1.28*em 时改用矢量路径绘制
    std::shared_ptr<MathBox> buildDelimited(const MathNode& node, float em, bool displayStyle, int depth) {
        auto body = node.children.empty()
            ? std::make_shared<EmptyBox>(em * 0.2f, em * 0.7f, em * 0.2f)
            : build(node.children[0], em, displayStyle, depth + 1);

        auto db = std::make_shared<DelimitedBox>();
        db->leftDelim = node.leftDelim;
        db->rightDelim = node.rightDelim;
        db->strokeW = std::max(1.1f, em * 0.062f);

        const float axis = mathAxis(em);
        const float halfSpan = std::max(body->ascent - axis, body->descent + axis) + em * 0.08f;
        const float totalSpan = halfSpan * 2.0f;
        db->useVector = (totalSpan > em * 1.28f);

        if (db->useVector) {
            auto delimWidthFor = [&](const std::wstring& d) -> float {
                if (d.empty()) return 0.0f;
                if (d == L"|") return std::max(5.0f * scale_, em * 0.30f);
                if (d == L"\u2016") return std::max(7.0f * scale_, em * 0.42f);
                return std::clamp(em * 0.44f + totalSpan * 0.06f, em * 0.42f, em * 0.85f);
            };
            db->leftW = delimWidthFor(db->leftDelim);
            db->rightW = delimWidthFor(db->rightDelim);
            db->delimTop = -(axis + halfSpan);
            db->delimBot = -axis + halfSpan;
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
        db->ascent = std::max(body->ascent, db->useVector ? -db->delimTop : (db->leftGlyph ? db->leftGlyph->ascent : em * 0.72f));
        db->descent = std::max(body->descent, db->useVector ? db->delimBot : (db->leftGlyph ? db->leftGlyph->descent : em * 0.22f));
        db->body = std::move(body);
        return db;
    }

    // 重音装饰排版：针对 x-height 较矮的小写单字符下调顶部偏移，并按装饰类型扩展盒体包围范围
    std::shared_ptr<MathBox> buildAccent(const MathNode& node, float em, bool displayStyle, int depth) {
        auto body = node.children.empty()
            ? std::make_shared<EmptyBox>(em * 0.5f, em * 0.7f, em * 0.2f)
            : build(node.children[0], em, displayStyle, depth + 1);

        auto ab = std::make_shared<AccentBox>();
        ab->kind = node.accent;
        ab->em = em;
        ab->strokeW = std::max(1.05f, em * 0.058f);

        // Lower accent closer to x-height on short lowercase letters (a, c, e, m, n, o, p, q, r, s, u, v, w, x, y, z, Greek)
        if (!node.children.empty() && node.children[0].kind == MathNodeKind::Text && node.children[0].text.size() == 1 &&
            node.accent != MathAccentKind::Underline && node.accent != MathAccentKind::Underbrace &&
            node.accent != MathAccentKind::Overbrace && node.accent != MathAccentKind::Boxed &&
            node.accent != MathAccentKind::Cancel) {
            const wchar_t ch = node.children[0].text[0];
            const bool isShortLower = (ch == L'a' || ch == L'c' || ch == L'e' || ch == L'g' || ch == L'm' ||
                ch == L'n' || ch == L'o' || ch == L'p' || ch == L'q' || ch == L'r' || ch == L's' ||
                ch == L'u' || ch == L'v' || ch == L'w' || ch == L'x' || ch == L'y' || ch == L'z' ||
                (ch >= 0x03B1 && ch <= 0x03C9));
            if (isShortLower) {
                ab->topAdjust = em * 0.14f;
            }
        }

        const float padX = (node.accent == MathAccentKind::Boxed) ? std::max(4.0f * scale_, em * 0.26f) : em * 0.04f;
        ab->bodyX = padX;
        ab->width = body->width + padX * 2.0f;
        ab->ascent = body->ascent;
        ab->descent = body->descent;

        switch (node.accent) {
        case MathAccentKind::Underline:
            ab->descent += std::max(3.0f * scale_, em * 0.22f);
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
            break;
        default:
            ab->ascent += std::max(4.5f * scale_, em * 0.34f);
            break;
        }
        ab->body = std::move(body);
        return ab;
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

    // 矩阵/分段/多行对齐环境排版：先统计各列最大宽与各行最大上下伸构建网格，再按对齐规则
    // （显式 colAligns / cases 左对齐 / aligned 偶右奇左交替 / 默认居中）排布并可选包裹矢量括号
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
                auto cb = build(node.rows[r][c], cellEm, displayStyle && !node.isSmall, depth + 1);
                colW[c] = std::max(colW[c], cb->width);
                rowA[r] = std::max(rowA[r], cb->ascent);
                rowD[r] = std::max(rowD[r], cb->descent);
                grid[r][c] = std::move(cb);
            }
        }

        auto gapAfterCol = [&](size_t c) -> float {
            if (node.isAligned) {
                // Keep r/l equation pair tight (operators already provide symmetric padding), wide gap between pairs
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
            MathNode wrap{};
            wrap.kind = MathNodeKind::Delimited;
            wrap.leftDelim = node.leftDelim;
            wrap.rightDelim = node.rightDelim;

            auto db = std::make_shared<DelimitedBox>();
            db->leftDelim = node.leftDelim;
            db->rightDelim = node.rightDelim;
            db->strokeW = std::max(1.1f, em * 0.062f);
            const float halfSpan = std::max(comp->ascent - axis, comp->descent + axis) + em * 0.10f;
            const float span = halfSpan * 2.0f;
            db->useVector = true;
            auto delimWidthFor = [&](const std::wstring& d) -> float {
                if (d.empty()) return 0.0f;
                if (d == L"|") return std::max(5.0f * scale_, em * 0.30f);
                if (d == L"\u2016") return std::max(7.0f * scale_, em * 0.42f);
                return std::clamp(em * 0.46f + span * 0.05f, em * 0.44f, em * 0.90f);
            };
            db->leftW = delimWidthFor(db->leftDelim);
            db->rightW = delimWidthFor(db->rightDelim);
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

} // namespace

// ---------------------------------------------------------------------------
// 对外接口：首选数学字体查询、AST 排版与 LaTeX 一步排版
// ---------------------------------------------------------------------------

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
    MathLayouter layouter(dwriteFactory, dpiScale, fonts);
    return layouter.build(root, fontSizePx, displayStyle);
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

} // namespace moying
