// ============================================================================
// @file    src/math_render.h
// @module  render.math
// @layer   Render
// @brief   DirectWrite/Direct2D math box model and LaTeX-to-MathBox layout API.
// @deps    d2d1.h, dwrite.h, STL (<memory>, <string>), fonts.h, math_ast.h
// @exports MathBox, preferredMathFontFamily, layoutMathAst, layoutLatexMath
// @invariants
//   - Box metrics (width, ascent, descent) and draw coordinates are in linear
//     DIP/px units matching the caller-supplied fontSizePx and dpiScale.
//   - baselineY is the typographic baseline in D2D Y-down space; ascent extends
//     above (-ascent) and descent extends below (+descent).
//   - Concrete MathBox geometries are lazily cached per ID2D1Factory* and
//     rebuilt automatically if the render target factory changes.
//   - Layout functions always return a non-null MathBox (empty box on null
//     IDWriteFactory or recursion depth > 64).
// ============================================================================

#pragma once
#include <d2d1.h>
#include <dwrite.h>
#include <memory>
#include <string>
#include "fonts.h"
#include "math_ast.h"

namespace moying {

// Abstract positioned math typography box with baseline-relative metrics and
// stateless draw pass against a caller-owned D2D render target and brush.
class MathBox {
public:
    virtual ~MathBox() = default;

    float width = 0.0f;   // Horizontal advance in caller DIP/px units.
    float ascent = 0.0f;  // Extent above baselineY (>= 0).
    float descent = 0.0f; // Extent below baselineY (>= 0).
    float height() const { return ascent + descent; }

    // Draws this box with left edge at originX and typographic baseline at
    // baselineY using color (unless overridden by a nested \textcolor node).
    virtual void draw(
        ID2D1RenderTarget* rt,
        ID2D1SolidColorBrush* brush,
        float originX,
        float baselineY,
        D2D1_COLOR_F color) const = 0;
};

// Returns the platform default math serif font family name (static storage).
const wchar_t* preferredMathFontFamily();

// Measures and lays out a parsed MathNode tree into a drawable MathBox tree.
// When fonts is null, falls back to system default math/UI/code font families.
std::shared_ptr<MathBox> layoutMathAst(
    const MathNode& root,
    IDWriteFactory* dwriteFactory,
    float fontSizePx,
    bool displayStyle,
    float dpiScale,
    const ResolvedFonts* fonts = nullptr);

// Convenience wrapper that parses UTF-16 LaTeX and lays out the resulting AST.
std::shared_ptr<MathBox> layoutLatexMath(
    std::wstring_view latex,
    IDWriteFactory* dwriteFactory,
    float fontSizePx,
    bool displayStyle,
    float dpiScale,
    const ResolvedFonts* fonts = nullptr);

}
