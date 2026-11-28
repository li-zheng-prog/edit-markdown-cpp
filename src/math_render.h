#pragma once
// LaTeX 数学公式二维盒模型排版与 Direct2D / DirectWrite 矢量渲染模块。
#include <d2d1.h>
#include <dwrite.h>
#include <memory>
#include <string>
#include "fonts.h"
#include "math_ast.h"

namespace moying {

// 带 TeX 风格基线度量的二维数学公式排版盒，可直接用于行内嵌件或独立块级公式渲染。
// A laid-out 2D mathematical expression box with TeX-style baseline metrics.
// Can be drawn either inline (inside IDWriteInlineObject) or centered as a MathBlock.
class MathBox {
public:
    virtual ~MathBox() = default;

    float width = 0.0f;
    float ascent = 0.0f;   // Distance above text baseline
    float descent = 0.0f;  // Distance below text baseline
    float height() const { return ascent + descent; }

    virtual void draw(
        ID2D1RenderTarget* rt,
        ID2D1SolidColorBrush* brush,
        float originX,
        float baselineY,
        D2D1_COLOR_F color) const = 0;
};

// Preferred Windows math font family ("Cambria Math" with fallback).
const wchar_t* preferredMathFontFamily();

// Builds a 2D Direct2D/DirectWrite MathBox tree from a parsed MathNode AST.
std::shared_ptr<MathBox> layoutMathAst(
    const MathNode& root,
    IDWriteFactory* dwriteFactory,
    float fontSizePx,
    bool displayStyle,
    float dpiScale,
    const ResolvedFonts* fonts = nullptr);

// Convenience helper: parse LaTeX string + build 2D MathBox.
std::shared_ptr<MathBox> layoutLatexMath(
    std::wstring_view latex,
    IDWriteFactory* dwriteFactory,
    float fontSizePx,
    bool displayStyle,
    float dpiScale,
    const ResolvedFonts* fonts = nullptr);

} // namespace moying
