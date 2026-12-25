// ============================================================================
// @file    src/apple_corners.h
// @module  ui.apple_corners
// @layer   UI
// @brief   Header-only continuous-curvature (Apple squircle) corner geometry and shared radius/inset tokens.
// @deps    C++ STL only (<algorithm>, <array>, <cmath>)
// @exports Corner/inset DP tokens, concentricRadius, Point2F, CubicSegment, CornerSpec, computeCornerSpec, emitContinuousRoundRect, emitContinuousRoundRectRadii
// @index
//   [SECTION:CORNER_TOKENS] Radius, Inset Padding, and Concentric Helpers
//   [SECTION:SQUIRCLE_MATH] Continuous-Corner Cubic Bezier Geometry
//   [SECTION:PATH_EMITTERS] Backend-Agnostic Round-Rect Path Emitters
// @invariants
//   - All *Dp constants are in 96-DPI device-independent pixels (DIP); callers must DPI-scale before rasterizing.
//   - CornerSpec is computed in canonical local corner space with vertex at (0, 0), entry tangent on y=0 at (reach, 0), and exit tangent on x=0 at (0, reach).
//   - Radii <= 0.5 or degenerate box dimensions fall back cleanly to sharp corners without emitting zero-length edges.
//   - Path emitters output clockwise closed contours independent of GDI+ or Direct2D via caller callbacks.
// ============================================================================

#pragma once
#include <algorithm>
#include <array>
#include <cmath>

namespace moying::apple {

// ----------------------------------------------------------------------------
// [SECTION:CORNER_TOKENS] Radius, Inset Padding, and Concentric Helpers
// ----------------------------------------------------------------------------

// Default Figma/iOS-style corner smoothing ratio (0.0 = circular arc, 0.6 = Apple continuous squircle).
constexpr float kCornerSmoothing = 0.6f;

// Shared corner radii in 96-DPI device-independent pixels (DIP), ordered roughly from outer surfaces to inner controls.
constexpr float kWin11DwmRadiusDp = 8.0f;
constexpr float kSettingsCardRadiusDp = 16.0f;
constexpr float kDropdownCardRadiusDp = 18.0f;
constexpr float kWorkspaceCardRadiusDp = 14.0f;
constexpr float kRailIslandRadiusDp = 12.0f;
constexpr float kPreviewCardRadiusDp = 12.0f;
constexpr float kTabRadiusDp = 11.0f;
constexpr float kTabCompactRadiusDp = 9.0f;
constexpr float kTabFootRadiusDp = 5.0f;
constexpr float kTabCompactFootRadiusDp = 4.0f;
constexpr float kToolbarRadiusDp = 10.0f;
constexpr float kSegmentedRadiusDp = 9.0f;
constexpr float kSegmentedCompactRadiusDp = 8.0f;
constexpr float kButtonRadiusDp = 8.0f;
constexpr float kButtonCompactRadiusDp = 7.0f;
constexpr float kNavItemRadiusDp = 8.0f;
constexpr float kIconBadgeRadiusDp = 8.0f;
constexpr float kChipRadiusDp = 6.0f;
constexpr float kCheckboxRadiusDp = 4.0f;
constexpr float kMinNestedRadiusDp = 4.0f;
constexpr float kMinControlRadiusDp = 3.0f;

// Container inset paddings in 96-DPI DIP paired with concentricRadius() for nested controls.
constexpr int kFormatBarPadDp = 4;
constexpr int kRailIslandPadDp = 4;
constexpr int kDropdownCardPadDp = 8;
constexpr int kTabInsetPadDp = 3;
constexpr int kTabCompactInsetPadDp = 2;
constexpr int kTabClosePadDp = 7;
constexpr int kTabCompactClosePadDp = 6;
constexpr int kCardHeaderPadDp = 8;
constexpr int kSettingsRowInsetDp = 8;
constexpr int kSegmentedPadDp = 3;
constexpr int kSegmentedCompactPadDp = 2;
constexpr float kQuoteInnerPadDp = 6.0f;
constexpr float kCodeHeaderPadDp = 6.0f;

// Computes inner radius (outerRadius - padding) for optically concentric nested corners, clamped to minRadius.
// Units: caller-consistent (both outerRadius and padding in DIP or both in physical px).
constexpr float concentricRadius(float outerRadius, float padding, float minRadius = kMinNestedRadiusDp) {
    return std::max(minRadius, outerRadius - padding);
}

// ----------------------------------------------------------------------------
// [SECTION:SQUIRCLE_MATH] Continuous-Corner Cubic Bezier Geometry
// ----------------------------------------------------------------------------

// 2D floating-point coordinate in the caller's coordinate space (physical px or DIP).
struct Point2F {
    float x = 0.0f;
    float y = 0.0f;
};

// Relative cubic Bezier curve segment from the current path point through control points c1, c2 to end.
struct CubicSegment {
    Point2F c1;
    Point2F c2;
    Point2F end;
};

// Precomputed continuous corner represented as up to 3 cubic Beziers in canonical quadrant space:
// vertex at (0, 0), entering from (reach, 0) along y=0 and exiting at (0, reach) along x=0.
struct CornerSpec {
    float radius = 0.0f;            // Effective clamped corner radius.
    float reach = 0.0f;             // Distance along each straight edge from vertex (0, 0) where curvature begins.
    bool active = false;            // False when corner is sharp/degenerate (radius or reach <= 0.5).
    bool hasTransition = false;     // True when segs[0] and segs[2] ease-in/out transitions are non-degenerate.
    std::array<CubicSegment, 3> segs{}; // [0]=entry transition, [1]=central circular arc approx, [2]=exit transition.
};

// Computes a continuous-curvature corner clamped to [maxReachX, maxReachY] along the two incident edges.
// Automatically degrades smoothing toward a circular arc when available edge budget is tighter than (1 + smoothing) * r.
inline CornerSpec computeCornerSpec(float requestedRadius, float maxReachX, float maxReachY,
                                    float smoothing = kCornerSmoothing) {
    CornerSpec out{};
    if (!std::isfinite(requestedRadius) || !std::isfinite(maxReachX) || !std::isfinite(maxReachY)) {
        return out;
    }
    const float maxReach = std::min(maxReachX, maxReachY);
    if (requestedRadius <= 0.5f || maxReach <= 0.5f) {
        return out;
    }

    const float s = std::isfinite(smoothing) ? std::clamp(smoothing, 0.0f, 1.0f) : kCornerSmoothing;
    const float cr = std::min(requestedRadius, maxReach);
    const float targetReach = (1.0f + s) * cr;
    const float p = std::min(maxReach, targetReach);
    const float sEff = (cr > 1e-4f) ? std::clamp((p / cr) - 1.0f, 0.0f, s) : 0.0f;

    out.radius = cr;
    out.reach = p;
    out.active = true;
    out.hasTransition = (sEff > 1e-3f);

    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kDegToRad = kPi / 180.0f;
    constexpr float kSqrt2 = 1.41421356237309504880f;

    // Partition the 90-degree turn into two symmetric ease transitions (angleAlpha each)
    // flanking a central circular arc of sweep angleBeta.
    const float angleAlpha = 45.0f * sEff * kDegToRad;
    const float angleBeta = 90.0f * (1.0f - sEff) * kDegToRad;

    const float sinA = std::sin(angleAlpha);
    const float cosA = std::cos(angleAlpha);
    const Point2F arcStart{cr * (1.0f - sinA), cr * (1.0f - cosA)};
    const Point2F arcEnd{arcStart.y, arcStart.x};

    // Derive cubic handle offsets (a = 2*b) along the straight edge for smooth curvature ramp-in.
    const float p3p4 = cr * std::tan(angleAlpha * 0.5f);
    const float circLen = std::sin(angleBeta * 0.5f) * cr * kSqrt2;
    const float c = p3p4 * cosA;
    const float d = c * std::tan(angleAlpha);
    const float b = std::max(0.0f, (p - circLen - c - d) / 3.0f);
    const float a = 2.0f * b;

    const float x1 = std::max(arcStart.x, p - a);
    const float x2 = std::max(arcStart.x, p - a - b);

    out.segs[0] = {
        Point2F{x1, 0.0f},
        Point2F{x2, 0.0f},
        arcStart
    };

    // Standard cubic Bezier approximation for a circular arc of sweep angleBeta.
    const float kappa = (4.0f / 3.0f) * std::tan(angleBeta * 0.25f) * cr;
    out.segs[1] = {
        Point2F{arcStart.x - kappa * cosA, arcStart.y + kappa * sinA},
        Point2F{arcEnd.x + kappa * sinA, arcEnd.y - kappa * cosA},
        arcEnd
    };

    out.segs[2] = {
        Point2F{0.0f, x2},
        Point2F{0.0f, x1},
        Point2F{0.0f, p}
    };

    return out;
}

// ----------------------------------------------------------------------------
// [SECTION:PATH_EMITTERS] Backend-Agnostic Round-Rect Path Emitters
// ----------------------------------------------------------------------------

// Emits a clockwise continuous-corner rounded rectangle with a uniform radius and per-corner enable flags.
// Callbacks receive Point2F coordinates: beginAt(p), lineTo(p), cubicTo(c1, c2, end), closePath().
// No-op when w <= 0 or h <= 0; emits a sharp 4-segment rectangle when no corner is active or radius <= 0.5.
template <typename BeginFn, typename LineFn, typename CubicFn, typename CloseFn>
void emitContinuousRoundRect(
    float x, float y, float w, float h, float radius,
    bool roundTL, bool roundTR, bool roundBR, bool roundBL,
    BeginFn&& beginAt, LineFn&& lineTo, CubicFn&& cubicTo, CloseFn&& closePath,
    float smoothing = kCornerSmoothing) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) ||
        w <= 0.0f || h <= 0.0f) {
        return;
    }
    radius = std::isfinite(radius) ? std::clamp(radius, 0.0f, std::min(w, h)) : 0.0f;
    smoothing = std::isfinite(smoothing) ? std::clamp(smoothing, 0.0f, 1.0f) : kCornerSmoothing;

    const float x0 = x;
    const float y0 = y;
    const float x1 = x + w;
    const float y1 = y + h;

    const bool anyRound = (roundTL || roundTR || roundBR || roundBL) && radius > 0.5f;
    if (!anyRound) {
        beginAt(Point2F{x0, y0});
        lineTo(Point2F{x1, y0});
        lineTo(Point2F{x1, y1});
        lineTo(Point2F{x0, y1});
        closePath();
        return;
    }

    const float maxTop = (roundTL && roundTR) ? (w * 0.5f) : w;
    const float maxBot = (roundBL && roundBR) ? (w * 0.5f) : w;
    const float maxLeft = (roundTL && roundBL) ? (h * 0.5f) : h;
    const float maxRight = (roundTR && roundBR) ? (h * 0.5f) : h;

    const CornerSpec tl = roundTL ? computeCornerSpec(radius, maxTop, maxLeft, smoothing) : CornerSpec{};
    const CornerSpec tr = roundTR ? computeCornerSpec(radius, maxTop, maxRight, smoothing) : CornerSpec{};
    const CornerSpec br = roundBR ? computeCornerSpec(radius, maxBot, maxRight, smoothing) : CornerSpec{};
    const CornerSpec bl = roundBL ? computeCornerSpec(radius, maxBot, maxLeft, smoothing) : CornerSpec{};

    Point2F cur{x0 + tl.reach, y0};
    beginAt(cur);

    auto emitLine = [&](Point2F target) {
        if (std::abs(target.x - cur.x) > 1e-4f || std::abs(target.y - cur.y) > 1e-4f) {
            lineTo(target);
            cur = target;
        }
    };

    auto emitCorner = [&](const CornerSpec& cs, auto&& mapFn) {
        if (!cs.active) return;
        if (cs.hasTransition) {
            const auto& s0 = cs.segs[0];
            cubicTo(mapFn(s0.c1), mapFn(s0.c2), mapFn(s0.end));
            cur = mapFn(s0.end);
        }
        const auto& s1 = cs.segs[1];
        cubicTo(mapFn(s1.c1), mapFn(s1.c2), mapFn(s1.end));
        cur = mapFn(s1.end);
        if (cs.hasTransition) {
            const auto& s2 = cs.segs[2];
            cubicTo(mapFn(s2.c1), mapFn(s2.c2), mapFn(s2.end));
            cur = mapFn(s2.end);
        }
    };

    emitLine(Point2F{x1 - tr.reach, y0});
    emitCorner(tr, [x1, y0](Point2F pt) { return Point2F{x1 - pt.x, y0 + pt.y}; });

    emitLine(Point2F{x1, y1 - br.reach});
    emitCorner(br, [x1, y1](Point2F pt) { return Point2F{x1 - pt.y, y1 - pt.x}; });

    emitLine(Point2F{x0 + bl.reach, y1});
    emitCorner(bl, [x0, y1](Point2F pt) { return Point2F{x0 + pt.x, y1 - pt.y}; });

    emitLine(Point2F{x0, y0 + tl.reach});
    emitCorner(tl, [x0, y0](Point2F pt) { return Point2F{x0 + pt.y, y0 + pt.x}; });

    closePath();
}

// Emits a clockwise continuous-corner rounded rectangle with independent per-corner radii (rTL, rTR, rBR, rBL).
// Adjacent rounded corners split each shared edge proportionally by radius so transitions never overlap.
template <typename BeginFn, typename LineFn, typename CubicFn, typename CloseFn>
void emitContinuousRoundRectRadii(
    float x, float y, float w, float h,
    float rTL, float rTR, float rBR, float rBL,
    BeginFn&& beginAt, LineFn&& lineTo, CubicFn&& cubicTo, CloseFn&& closePath,
    float smoothing = kCornerSmoothing) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) ||
        w <= 0.0f || h <= 0.0f) {
        return;
    }
    smoothing = std::isfinite(smoothing) ? std::clamp(smoothing, 0.0f, 1.0f) : kCornerSmoothing;

    const float x0 = x;
    const float y0 = y;
    const float x1 = x + w;
    const float y1 = y + h;

    const float maxCorner = std::min(w, h);
    auto sanitizeRadius = [maxCorner](float r) -> float {
        return std::isfinite(r) ? std::clamp(r, 0.0f, maxCorner) : 0.0f;
    };
    rTL = sanitizeRadius(rTL);
    rTR = sanitizeRadius(rTR);
    rBR = sanitizeRadius(rBR);
    rBL = sanitizeRadius(rBL);

    if (rTL <= 0.5f && rTR <= 0.5f && rBR <= 0.5f && rBL <= 0.5f) {
        beginAt(Point2F{x0, y0});
        lineTo(Point2F{x1, y0});
        lineTo(Point2F{x1, y1});
        lineTo(Point2F{x0, y1});
        closePath();
        return;
    }

    auto edgeShare = [](float a, float b, float len) -> float {
        if (a <= 0.5f) return 0.0f;
        if (b <= 0.5f) return len;
        return len * (a / (a + b));
    };

    const CornerSpec tl = (rTL > 0.5f)
        ? computeCornerSpec(rTL, edgeShare(rTL, rTR, w), edgeShare(rTL, rBL, h), smoothing)
        : CornerSpec{};
    const CornerSpec tr = (rTR > 0.5f)
        ? computeCornerSpec(rTR, edgeShare(rTR, rTL, w), edgeShare(rTR, rBR, h), smoothing)
        : CornerSpec{};
    const CornerSpec br = (rBR > 0.5f)
        ? computeCornerSpec(rBR, edgeShare(rBR, rBL, w), edgeShare(rBR, rTR, h), smoothing)
        : CornerSpec{};
    const CornerSpec bl = (rBL > 0.5f)
        ? computeCornerSpec(rBL, edgeShare(rBL, rBR, w), edgeShare(rBL, rTL, h), smoothing)
        : CornerSpec{};

    Point2F cur{x0 + tl.reach, y0};
    beginAt(cur);

    auto emitLine = [&](Point2F target) {
        if (std::abs(target.x - cur.x) > 1e-4f || std::abs(target.y - cur.y) > 1e-4f) {
            lineTo(target);
            cur = target;
        }
    };

    auto emitCorner = [&](const CornerSpec& cs, auto&& mapFn) {
        if (!cs.active) return;
        if (cs.hasTransition) {
            const auto& s0 = cs.segs[0];
            cubicTo(mapFn(s0.c1), mapFn(s0.c2), mapFn(s0.end));
            cur = mapFn(s0.end);
        }
        const auto& s1 = cs.segs[1];
        cubicTo(mapFn(s1.c1), mapFn(s1.c2), mapFn(s1.end));
        cur = mapFn(s1.end);
        if (cs.hasTransition) {
            const auto& s2 = cs.segs[2];
            cubicTo(mapFn(s2.c1), mapFn(s2.c2), mapFn(s2.end));
            cur = mapFn(s2.end);
        }
    };

    emitLine(Point2F{x1 - tr.reach, y0});
    emitCorner(tr, [x1, y0](Point2F pt) { return Point2F{x1 - pt.x, y0 + pt.y}; });

    emitLine(Point2F{x1, y1 - br.reach});
    emitCorner(br, [x1, y1](Point2F pt) { return Point2F{x1 - pt.y, y1 - pt.x}; });

    emitLine(Point2F{x0 + bl.reach, y1});
    emitCorner(bl, [x0, y1](Point2F pt) { return Point2F{x0 + pt.x, y1 - pt.y}; });

    emitLine(Point2F{x0, y0 + tl.reach});
    emitCorner(tl, [x0, y0](Point2F pt) { return Point2F{x0 + pt.y, y0 + pt.x}; });

    closePath();
}

}
