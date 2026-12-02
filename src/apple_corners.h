#pragma once
// Apple 风格连续圆角（Squircle）与同心圆角几何算法（纯头文件模块）。
#include <algorithm>
#include <array>
#include <cmath>

namespace moying::apple {

// ---------------------------------------------------------------------------
// Apple Classic macOS (AppKit) Corner Radius & Concentricity Tokens (at 96 DPI)
// ---------------------------------------------------------------------------
// 同心圆角核心规则：R_inner = max(minRadius, R_outer - padding)，
// 使外层容器与内层子控件共享圆角圆心，保证视觉曲率和谐统一。
// Core concentricity rule:
//   R_inner = max(minRadius, R_outer - padding)
// When an inner element is inset by `padding` from an outer rounded container,
// both share the same corner arc center for harmonious optical curvature.
constexpr float kCornerSmoothing = 0.6f; // Apple CALayerCornerCurve.continuous (~60% Figma smoothing)

// Top-level & container radii (dp)
constexpr float kWin11DwmRadiusDp = 8.0f;       // Native Windows 11 DWMWCP_ROUND
constexpr float kSettingsCardRadiusDp = 16.0f;  // macOS Settings grouped card
constexpr float kDropdownCardRadiusDp = 18.0f;  // Tab dropdown floating control panel (18 - 8 = 10dp inner)
constexpr float kWorkspaceCardRadiusDp = 14.0f; // Editor / Preview pane card
constexpr float kRailIslandRadiusDp = 12.0f;    // Floating sidebar island card (unified 12dp - 4dp = 8dp inner)
constexpr float kPreviewCardRadiusDp = 12.0f;   // Markdown preview block cards (code/quote/table/math)
constexpr float kTabRadiusDp = 11.0f;           // Top browser tab continuous top corner (11 - 3 = 8dp pill/btns, 11 - 7 = 4dp close)
constexpr float kTabCompactRadiusDp = 9.0f;     // Compact top tab continuous top corner (9 - 2 = 7dp pill/btns, 9 - 6 = 3dp close)
constexpr float kTabFootRadiusDp = 5.0f;        // Active tab concave continuous foot corner (reach = 8.0dp for exact uniform top-bar spacing)
constexpr float kTabCompactFootRadiusDp = 4.0f;
constexpr float kToolbarRadiusDp = 10.0f;       // Formatting toolbar container
constexpr float kSegmentedRadiusDp = 9.0f;      // Apple segmented control outer track
constexpr float kSegmentedCompactRadiusDp = 8.0f;
constexpr float kButtonRadiusDp = 8.0f;         // Classic macOS push button / toolbar icon button / doc bar / sidebar tile
constexpr float kButtonCompactRadiusDp = 7.0f;
constexpr float kNavItemRadiusDp = 8.0f;        // Navigation rail selection highlight
constexpr float kIconBadgeRadiusDp = 8.0f;      // macOS Settings & dialog 40x40 continuous squircle badge (unified 8dp)
constexpr float kChipRadiusDp = 6.0f;           // Status chips, shortcut keycaps
constexpr float kCheckboxRadiusDp = 4.0f;       // Task list checkbox
constexpr float kMinNestedRadiusDp = 4.0f;      // Minimum radius floor for nested containers
constexpr float kMinControlRadiusDp = 3.0f;     // Minimum radius floor for tiny nested controls

// Uniform concentric paddings (dp)
constexpr int kFormatBarPadDp = 4;      // 10 - 4 = 6dp buttons inside format bar
constexpr int kRailIslandPadDp = 4;     // 12 - 4 = 8dp items inside floating island (matches all 8dp buttons!)
constexpr int kDropdownCardPadDp = 8;   // 18 - 8 = 10dp tiles/controls inside tab dropdown panel
constexpr int kTabInsetPadDp = 3;       // 11 - 3 = 8dp hover pill & tab bar icon buttons
constexpr int kTabCompactInsetPadDp = 2;// 9 - 2 = 7dp compact hover pill & tab bar icon buttons
constexpr int kTabClosePadDp = 7;       // 11 - 7 = 4dp concentric close button inside tab (and 8 - 4 = 4dp inside hover pill)
constexpr int kTabCompactClosePadDp = 6;// 9 - 6 = 3dp compact close button inside tab
constexpr int kCardHeaderPadDp = 8;     // 14 - 8 = 6dp badge inside workspace card header
constexpr int kSettingsRowInsetDp = 8;  // 16 - 8 = 8dp switch hover row inside settings card
constexpr int kSegmentedPadDp = 3;      // 9 - 3 = 6dp active thumb inside segmented track
constexpr int kSegmentedCompactPadDp = 2; // 8 - 2 = 6dp active thumb in ultra-compact mode
constexpr float kQuoteInnerPadDp = 6.0f;  // 12 - 6 = 6dp nested cards inside quote card
constexpr float kCodeHeaderPadDp = 6.0f;  // 12 - 6 = 6dp copy button inside code block header

constexpr float concentricRadius(float outerRadius, float padding, float minRadius = kMinNestedRadiusDp) {
    return std::max(minRadius, outerRadius - padding);
}

// ---------------------------------------------------------------------------
// Apple Continuous Corner (Squircle) Cubic Bezier Geometry
// ---------------------------------------------------------------------------
// Each rounded 90-degree corner is composed of 3 exact cubic Bezier segments:
//   1) Entry transition from straight edge into circular arc (G2 zero-curvature start, G1 tangent join)
//   2) Central circular arc centered at (cr, cr) with radius cr (preserves exact concentricity!)
//   3) Symmetric exit transition from circular arc onto perpendicular straight edge
//
// When cornerRadius approaches min(w, h) / 2 (e.g. capsules, switches, thin dividers),
// effective smoothing smoothly clamps to 0, degenerating cleanly into an exact circular arc
// with zero self-intersection or artifacts.

struct Point2F {
    float x = 0.0f;
    float y = 0.0f;
};

struct CubicSegment {
    Point2F c1;
    Point2F c2;
    Point2F end;
};

struct CornerSpec {
    float radius = 0.0f; // clamped circular arc radius
    float reach = 0.0f;  // distance along straight edge from vertex where curve begins (p)
    bool active = false;
    bool hasTransition = false; // false when degenerate to pure circular arc (e.g. full capsule)
    // Canonical local coordinates for a corner at (0, 0) entering from (reach, 0) to (0, reach):
    //   Seg 0: (reach, 0) -> s0.c1 -> s0.c2 -> s0.end  (emitted when hasTransition)
    //   Seg 1: s0.end     -> s1.c1 -> s1.c2 -> s1.end  (central circular arc)
    //   Seg 2: s1.end     -> s2.c1 -> s2.c2 -> (0, reach) (emitted when hasTransition)
    std::array<CubicSegment, 3> segs{};
};

inline CornerSpec computeCornerSpec(float requestedRadius, float maxReachX, float maxReachY,
                                    float smoothing = kCornerSmoothing) {
    CornerSpec out{};
    const float maxReach = std::min(maxReachX, maxReachY);
    if (requestedRadius <= 0.5f || maxReach <= 0.5f) {
        return out;
    }

    const float cr = std::min(requestedRadius, maxReach);
    const float targetReach = (1.0f + smoothing) * cr;
    const float p = std::min(maxReach, targetReach);
    const float sEff = (cr > 1e-4f) ? std::clamp((p / cr) - 1.0f, 0.0f, smoothing) : 0.0f;

    out.radius = cr;
    out.reach = p;
    out.active = true;
    out.hasTransition = (sEff > 1e-3f);

    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kDegToRad = kPi / 180.0f;
    constexpr float kSqrt2 = 1.41421356237309504880f;

    const float angleAlpha = 45.0f * sEff * kDegToRad;
    const float angleBeta = 90.0f * (1.0f - sEff) * kDegToRad;

    // Central circular arc endpoints on circle centered at (cr, cr) with radius cr
    const float sinA = std::sin(angleAlpha);
    const float cosA = std::cos(angleAlpha);
    const Point2F arcStart{cr * (1.0f - sinA), cr * (1.0f - cosA)};
    const Point2F arcEnd{arcStart.y, arcStart.x}; // symmetric across 45-degree diagonal

    // Entry transition along y = 0: P0=(p, 0), P1=(p-a, 0), P2=(p-a-b, 0), P3=arcStart
    const float p3p4 = cr * std::tan(angleAlpha * 0.5f);
    const float circLen = std::sin(angleBeta * 0.5f) * cr * kSqrt2;
    const float c = p3p4 * cosA;
    const float d = c * std::tan(angleAlpha);
    const float b = std::max(0.0f, (p - circLen - c - d) / 3.0f);
    const float a = 2.0f * b;

    const float x1 = std::max(arcStart.x, p - a);
    const float x2 = std::max(arcStart.x, p - a - b);

    // Segment 0: entry transition from (p, 0) to arcStart
    out.segs[0] = {
        Point2F{x1, 0.0f},
        Point2F{x2, 0.0f},
        arcStart
    };

    // Segment 1: central circular arc from arcStart to arcEnd (exact 4/3 * tan(beta/4) Bezier)
    const float kappa = (4.0f / 3.0f) * std::tan(angleBeta * 0.25f) * cr;
    // Unit tangent at arcStart pointing toward arcEnd: (-cosA, sinA)
    // Unit tangent at arcEnd pointing from arcStart: (-sinA, cosA) -> reverse is (sinA, -cosA)
    out.segs[1] = {
        Point2F{arcStart.x - kappa * cosA, arcStart.y + kappa * sinA},
        Point2F{arcEnd.x + kappa * sinA, arcEnd.y - kappa * cosA},
        arcEnd
    };

    // Segment 2: symmetric exit transition from arcEnd to (0, p)
    out.segs[2] = {
        Point2F{0.0f, x2},
        Point2F{0.0f, x1},
        Point2F{0.0f, p}
    };

    return out;
}

// Emits a closed clockwise Apple continuous rounded rectangle path via caller callbacks:
//   beginAt(Point2F)
//   lineTo(Point2F)
//   cubicTo(Point2F c1, Point2F c2, Point2F end)
//   closePath()
// Supports selective per-corner rounding (e.g. top-only headers, bottom-only table rows).
template <typename BeginFn, typename LineFn, typename CubicFn, typename CloseFn>
void emitContinuousRoundRect(
    float x, float y, float w, float h, float radius,
    bool roundTL, bool roundTR, bool roundBR, bool roundBL,
    BeginFn&& beginAt, LineFn&& lineTo, CubicFn&& cubicTo, CloseFn&& closePath,
    float smoothing = kCornerSmoothing) {
    if (w <= 0.0f || h <= 0.0f) return;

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

    // Available edge budget per corner (if only one corner on an edge is rounded, it can use up to full edge,
    // while keeping symmetry via min(edgeBudgetX, edgeBudgetY) and clamping radius <= min(w, h) / 2 or edge).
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

    // Top edge -> TR corner (maps canonical (u, v) from (p, 0)->(0, p) to (x1 - u, y0 + v))
    emitLine(Point2F{x1 - tr.reach, y0});
    emitCorner(tr, [x1, y0](Point2F pt) { return Point2F{x1 - pt.x, y0 + pt.y}; });

    // Right edge -> BR corner (enters vertically from (x1, y1 - p) to (x1 - p, y1): maps (u, v) -> (x1 - v, y1 - u))
    emitLine(Point2F{x1, y1 - br.reach});
    emitCorner(br, [x1, y1](Point2F pt) { return Point2F{x1 - pt.y, y1 - pt.x}; });

    // Bottom edge -> BL corner (enters horizontally from (x0 + p, y1) to (x0, y1 - p): maps (u, v) -> (x0 + u, y1 - v))
    emitLine(Point2F{x0 + bl.reach, y1});
    emitCorner(bl, [x0, y1](Point2F pt) { return Point2F{x0 + pt.x, y1 - pt.y}; });

    // Left edge -> TL corner (enters vertically from (x0, y0 + p) to (x0 + p, y0): maps (u, v) -> (x0 + v, y0 + u))
    emitLine(Point2F{x0, y0 + tl.reach});
    emitCorner(tl, [x0, y0](Point2F pt) { return Point2F{x0 + pt.y, y0 + pt.x}; });

    closePath();
}

// Emits a closed clockwise Apple continuous rounded rectangle with independent per-corner radii
// (e.g. Android 16 Material 3 Expressive asymmetric slider segments: large outer corners + small inner corners).
template <typename BeginFn, typename LineFn, typename CubicFn, typename CloseFn>
void emitContinuousRoundRectRadii(
    float x, float y, float w, float h,
    float rTL, float rTR, float rBR, float rBL,
    BeginFn&& beginAt, LineFn&& lineTo, CubicFn&& cubicTo, CloseFn&& closePath,
    float smoothing = kCornerSmoothing) {
    if (w <= 0.0f || h <= 0.0f) return;

    const float x0 = x;
    const float y0 = y;
    const float x1 = x + w;
    const float y1 = y + h;

    rTL = std::max(0.0f, rTL);
    rTR = std::max(0.0f, rTR);
    rBR = std::max(0.0f, rBR);
    rBL = std::max(0.0f, rBL);

    if (rTL <= 0.5f && rTR <= 0.5f && rBR <= 0.5f && rBL <= 0.5f) {
        beginAt(Point2F{x0, y0});
        lineTo(Point2F{x1, y0});
        lineTo(Point2F{x1, y1});
        lineTo(Point2F{x0, y1});
        closePath();
        return;
    }

    // Proportional reach budget per shared edge so asymmetric corners never overlap or self-intersect.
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

} // namespace moying::apple
