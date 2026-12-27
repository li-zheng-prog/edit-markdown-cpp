// ============================================================================
// @file    src/scroll_sync.h
// @module  sync.scroll_sync
// @layer   Core
// @brief   Pure C++ piecewise-linear anchor normalization and bidirectional scroll sync.
// @deps    STL only (<algorithm>, <cmath>, <vector>)
// @exports ScrollAnchor, normalizeScrollAnchors, interpLineToY, interpYToLine,
//          previewYForSourceLine, sourceLineForPreviewY
// ============================================================================

#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace moying {

// Bidirectional scroll-sync anchor pairing a 0-based fractional source line
// with a preview document Y offset in pixels (measured from content top).
struct ScrollAnchor {
    double docLine = 0.0;
    double previewY = 0.0;
};

// Normalizes raw layout anchors into a strictly docLine-increasing,
// monotonically non-decreasing previewY table bounded by {0, 0} and
// {max(1, totalSourceLines), max(0.0, contentScrollEndY)}.
inline std::vector<ScrollAnchor> normalizeScrollAnchors(
    std::vector<ScrollAnchor> raw,
    int totalSourceLines,
    double contentScrollEndY) {
    const double maxLine = static_cast<double>(std::max(1, totalSourceLines));
    const double maxY = (std::isfinite(contentScrollEndY) && contentScrollEndY > 0.0) ? contentScrollEndY : 0.0;

    std::vector<ScrollAnchor> cleaned;
    cleaned.reserve(raw.size());
    for (ScrollAnchor a : raw) {
        if (!std::isfinite(a.docLine) || !std::isfinite(a.previewY)) continue;
        a.docLine = std::clamp(a.docLine, 0.0, maxLine);
        a.previewY = std::clamp(a.previewY, 0.0, maxY);
        cleaned.push_back(a);
    }

    std::stable_sort(cleaned.begin(), cleaned.end(),
                     [](const ScrollAnchor& lhs, const ScrollAnchor& rhs) {
                         return lhs.docLine < rhs.docLine;
                     });

    std::vector<ScrollAnchor> out;
    out.reserve(cleaned.size() + 2);
    out.push_back({0.0, 0.0});

    for (const ScrollAnchor& cur : cleaned) {
        if (cur.docLine <= 1e-9 || cur.docLine >= maxLine - 1e-9) {
            continue;
        }
        const double monoY = std::max(out.back().previewY, cur.previewY);
        if (cur.docLine <= out.back().docLine + 1e-9) {
            out.back().previewY = std::max(out.back().previewY, monoY);
        } else {
            out.push_back({cur.docLine, monoY});
        }
    }

    out.push_back({maxLine, maxY});
    return out;
}

// Piecewise-linear interpolation from 0-based source line to preview Y (px).
inline double interpLineToY(const std::vector<ScrollAnchor>& anchors, double docLine) {
    if (anchors.empty() || !std::isfinite(docLine)) return 0.0;
    if (anchors.size() == 1 || docLine <= anchors.front().docLine) {
        return anchors.front().previewY;
    }
    if (docLine >= anchors.back().docLine) {
        return anchors.back().previewY;
    }
    const auto it = std::lower_bound(
        anchors.begin(), anchors.end(), docLine,
        [](const ScrollAnchor& a, double line) { return a.docLine < line; });
    if (it == anchors.end()) return anchors.back().previewY;
    if (it == anchors.begin()) return it->previewY;
    const ScrollAnchor& a = *(it - 1);
    const ScrollAnchor& b = *it;
    const double span = b.docLine - a.docLine;
    if (span <= 1e-12) return b.previewY;
    const double t = std::clamp((docLine - a.docLine) / span, 0.0, 1.0);
    return a.previewY + t * (b.previewY - a.previewY);
}

// Inverse piecewise-linear interpolation from preview Y (px) to 0-based source
// line; skips zero-height horizontal plateaus to prevent division by zero.
inline double interpYToLine(const std::vector<ScrollAnchor>& anchors, double previewY) {
    if (anchors.empty() || !std::isfinite(previewY)) return 0.0;
    if (anchors.size() == 1 || previewY <= anchors.front().previewY) {
        return anchors.front().docLine;
    }
    if (previewY > anchors.back().previewY) {
        return anchors.back().docLine;
    }
    const auto it = std::lower_bound(
        anchors.begin(), anchors.end(), previewY,
        [](const ScrollAnchor& a, double y) { return a.previewY < y; });
    if (it == anchors.end()) return anchors.back().docLine;
    if (it == anchors.begin()) return it->docLine;
    const ScrollAnchor& a = *(it - 1);
    const ScrollAnchor& b = *it;
    if (b.previewY <= a.previewY + 1e-6) {
        return a.docLine;
    }
    const double t = std::clamp((previewY - a.previewY) / (b.previewY - a.previewY), 0.0, 1.0);
    return a.docLine + t * (b.docLine - a.docLine);
}

namespace detail {

struct TailBlendWindow {
    bool active = false;
    double blendStartLine = 0.0;
    double blendStartY = 0.0;
};

// Computes the shared tail bijective transition region when editor and preview
// maximum top-scroll positions diverge near the end of the document.
inline TailBlendWindow computeTailBlendWindow(
    const std::vector<ScrollAnchor>& anchors,
    double edMaxTopDocLine,
    double pvMaxScrollY) {
    TailBlendWindow w{};
    if (!std::isfinite(pvMaxScrollY) || pvMaxScrollY <= 0.5 || anchors.size() < 2 ||
        !std::isfinite(edMaxTopDocLine) || edMaxTopDocLine <= 0.0) {
        return w;
    }
    const double pvMaxTopDocLine = interpYToLine(anchors, pvMaxScrollY);
    const double diff = std::abs(edMaxTopDocLine - pvMaxTopDocLine);
    if (diff <= 0.25) {
        return w;
    }
    double startLine = std::max(
        0.0, std::min(edMaxTopDocLine, pvMaxTopDocLine) - std::max(4.0, diff));
    double startY = std::clamp(interpLineToY(anchors, startLine), 0.0, pvMaxScrollY);
    if (startY >= pvMaxScrollY - 1e-3) {
        bool found = false;
        for (size_t i = anchors.size(); i-- > 0;) {
            if (anchors[i].previewY < pvMaxScrollY - 1e-3 &&
                anchors[i].docLine < edMaxTopDocLine - 1e-6) {
                startLine = anchors[i].docLine;
                startY = anchors[i].previewY;
                found = true;
                break;
            }
        }
        if (!found) {
            startLine = 0.0;
            startY = 0.0;
        }
    }
    w.active = true;
    w.blendStartLine = startLine;
    w.blendStartY = startY;
    return w;
}

} // namespace detail

// Maps an editor top source line to preview scroll Y (px), keeping exact
// top-edge alignment over the body and bijective tail blending to pvMaxScrollY.
inline double previewYForSourceLine(
    const std::vector<ScrollAnchor>& anchors,
    double docLine,
    double edMaxTopDocLine,
    double pvMaxScrollY) {
    if (!std::isfinite(pvMaxScrollY) || pvMaxScrollY <= 0.5 || anchors.size() < 2 ||
        !std::isfinite(docLine) || docLine <= 0.0) {
        return 0.0;
    }
    const detail::TailBlendWindow w =
        detail::computeTailBlendWindow(anchors, edMaxTopDocLine, pvMaxScrollY);
    if (w.active) {
        if (docLine <= w.blendStartLine) {
            return std::clamp(interpLineToY(anchors, docLine), 0.0, w.blendStartY);
        }
        if (docLine >= edMaxTopDocLine) {
            return pvMaxScrollY;
        }
        const double lineSpan = edMaxTopDocLine - w.blendStartLine;
        if (lineSpan <= 1e-9) {
            return pvMaxScrollY;
        }
        const double t = std::clamp((docLine - w.blendStartLine) / lineSpan, 0.0, 1.0);
        return w.blendStartY + t * (pvMaxScrollY - w.blendStartY);
    }
    return std::clamp(interpLineToY(anchors, docLine), 0.0, pvMaxScrollY);
}

// Inverse of previewYForSourceLine: maps preview scroll Y (px) back to the
// corresponding 0-based fractional source line.
inline double sourceLineForPreviewY(
    const std::vector<ScrollAnchor>& anchors,
    double previewY,
    double edMaxTopDocLine,
    double pvMaxScrollY) {
    if (!std::isfinite(pvMaxScrollY) || pvMaxScrollY <= 0.5 || anchors.size() < 2 ||
        !std::isfinite(previewY) || previewY <= 0.0) {
        return 0.0;
    }
    const detail::TailBlendWindow w =
        detail::computeTailBlendWindow(anchors, edMaxTopDocLine, pvMaxScrollY);
    if (w.active) {
        if (previewY <= w.blendStartY) {
            return std::clamp(interpYToLine(anchors, previewY), 0.0, w.blendStartLine);
        }
        if (previewY >= pvMaxScrollY) {
            return edMaxTopDocLine;
        }
        const double ySpan = pvMaxScrollY - w.blendStartY;
        if (ySpan <= 1e-9) {
            return edMaxTopDocLine;
        }
        const double t = std::clamp((previewY - w.blendStartY) / ySpan, 0.0, 1.0);
        return w.blendStartLine + t * (edMaxTopDocLine - w.blendStartLine);
    }
    const double maxLine = (std::isfinite(edMaxTopDocLine) && edMaxTopDocLine > 0.0)
        ? edMaxTopDocLine
        : anchors.back().docLine;
    return std::clamp(interpYToLine(anchors, std::min(previewY, pvMaxScrollY)), 0.0, maxLine);
}

} // namespace moying
