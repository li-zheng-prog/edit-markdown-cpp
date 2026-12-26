// ============================================================================
// @file    src/incremental_reflow.h
// @module  render.incremental_reflow
// @layer   Core
// @brief   Pure C++ viewport-priority incremental reflow math and reading-anchor tracking.
// @deps    STL only (<algorithm>, <cmath>, <cstddef>, <vector>)
// @exports ReflowBlockSpan, ResizeAnchor, ExactReflowWindow,
//          captureResizeAnchor, resolveAnchoredScrollY,
//          estimateScaledBlockHeight, computeExactReflowWindow
// ============================================================================

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace moying {

// Lightweight positioned block span used for O(log N) anchor lookup and window sizing.
struct ReflowBlockSpan {
    float topY = 0.0f;
    float height = 0.0f;
    bool reflowStale = false;
};

// Reading-position anchor locked at the start of interactive width changes.
struct ResizeAnchor {
    size_t blockIndex = 0;
    float frac = 0.0f;
    bool valid = false;
    bool pinnedToTop = false;
};

// Half-open [start, end) range of blocks receiving exact DirectWrite/table layout.
struct ExactReflowWindow {
    size_t start = 0;
    size_t end = 0;
};

// Finds the block covering scrollYPx in O(log N) and captures the relative offset within it.
inline ResizeAnchor captureResizeAnchor(
    const std::vector<ReflowBlockSpan>& blocks,
    float scrollYPx,
    float padTop) {
    if (blocks.empty()) {
        return {};
    }
    const float clampedScroll = std::max(0.0f, scrollYPx);
    if (clampedScroll <= padTop + 0.5f) {
        return {0u, 0.0f, true, true};
    }

    const auto it = std::upper_bound(
        blocks.begin(), blocks.end(), clampedScroll,
        [](float y, const ReflowBlockSpan& b) { return y < b.topY; });
    size_t idx = (it == blocks.begin())
        ? 0u
        : static_cast<size_t>(std::distance(blocks.begin(), it) - 1);
    idx = std::min(idx, blocks.size() - 1u);

    const ReflowBlockSpan& b = blocks[idx];
    const float safeH = std::max(1.0f, b.height);
    const float frac = std::clamp((clampedScroll - b.topY) / safeH, 0.0f, 1.0f);
    return {idx, frac, true, false};
}

// Reconstructs scrollYPx from a re-laid-out anchor block, clamped to [0, maxScrollPx].
inline float resolveAnchoredScrollY(
    const ResizeAnchor& anchor,
    float anchorTopY,
    float anchorHeight,
    float maxScrollPx) {
    const float safeMax = std::max(0.0f, maxScrollPx);
    if (!anchor.valid || anchor.pinnedToTop) {
        return 0.0f;
    }
    const float safeH = std::max(1.0f, anchorHeight);
    const float frac = std::clamp(anchor.frac, 0.0f, 1.0f);
    return std::clamp(anchorTopY + frac * safeH, 0.0f, safeMax);
}

// Estimates an offscreen wrapped block height in O(1) from its last exact measurement
// without cumulative drift across consecutive drag frames.
inline float estimateScaledBlockHeight(
    float exactWidth,
    float exactContentHeight,
    float newWidth,
    float minHeight) {
    const float safeMin = std::max(1.0f, minHeight);
    if (!std::isfinite(exactWidth) || exactWidth <= 1.0f ||
        !std::isfinite(exactContentHeight) || exactContentHeight <= 0.0f) {
        return safeMin;
    }
    const float safeNewW = std::max(20.0f, newWidth);
    const float ratio = std::clamp(exactWidth / safeNewW, 0.5f, 2.2f);
    return std::max(safeMin, exactContentHeight * ratio);
}

// Computes the exact-layout block slice [start, end) surrounding anchorIdx to cover
// at least upBudgetFactor*vh above and downBudgetFactor*vh below the viewport anchor.
inline ExactReflowWindow computeExactReflowWindow(
    const std::vector<float>& estimatedHeights,
    size_t anchorIdx,
    float viewHeightPx,
    size_t minBefore = 6u,
    size_t minAfter = 24u,
    float upBudgetFactor = 0.75f,
    float downBudgetFactor = 2.25f) {
    const size_t n = estimatedHeights.size();
    if (n == 0u) {
        return {0u, 0u};
    }
    const size_t clampedAnchor = std::min(anchorIdx, n - 1u);
    const float vh = std::max(1.0f, viewHeightPx);
    const float upBudget = vh * std::max(0.25f, upBudgetFactor);
    const float downBudget = vh * std::max(1.0f, downBudgetFactor);

    constexpr size_t kMaxBefore = 96u;
    constexpr size_t kMaxAfter = 192u;

    size_t start = clampedAnchor;
    float upAccum = 0.0f;
    while (start > 0u) {
        const size_t countAbove = clampedAnchor - start;
        if (countAbove >= minBefore && upAccum >= upBudget) {
            break;
        }
        if (countAbove >= kMaxBefore && upAccum >= vh * 0.5f) {
            break;
        }
        --start;
        upAccum += std::max(1.0f, estimatedHeights[start]);
    }

    size_t end = clampedAnchor + 1u;
    float downAccum = std::max(1.0f, estimatedHeights[clampedAnchor]);
    while (end < n) {
        const size_t countBelow = end - clampedAnchor;
        if (countBelow >= minAfter && downAccum >= downBudget) {
            break;
        }
        if (countBelow >= kMaxAfter && downAccum >= vh * 1.5f) {
            break;
        }
        downAccum += std::max(1.0f, estimatedHeights[end]);
        ++end;
    }

    return {start, end};
}

} // namespace moying
