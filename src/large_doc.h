// ============================================================================
// @file    src/large_doc.h
// @module  core.large_doc
// @layer   Core
// @brief   Pure-C++ large-document protection policies, viewport syntax windows, and fence-safe preview slicing.
// @deps    document.h, STL only (<algorithm>, <cmath>, <cstddef>, <cstdint>, <string>, <string_view>)
// @exports shouldUseWindowedSyntax, shouldForceAsyncPreview, shouldUseWindowedPreview,
//          computeRestyleDebounceMs, computePreviewDebounceMs, clampUtf8ByteRange,
//          EditorStyleWindow, computeEditorStyleWindow, editorViewportNeedsRestyle,
//          PreviewWindowSlice, computePreviewWindowSlice, previewWindowNeedsRecenter
// @invariants
//   - All line indices are 0-based; byte offsets are UTF-8 byte indices within [0, totalBytes].
//   - clampUtf8ByteRange never splits a multi-byte UTF-8 code point.
//   - computePreviewWindowSlice enforces a strict maxBytes cap even on single-line 100 MiB+ documents.
// ============================================================================

#pragma once

#include "document.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace moying {

inline constexpr bool shouldUseWindowedSyntax(size_t docBytes) noexcept {
    return docBytes > kLargeSyntaxWindowThresholdBytes;
}

inline constexpr bool shouldForceAsyncPreview(size_t docBytes) noexcept {
    return docBytes > kLargePreviewAsyncThresholdBytes;
}

inline constexpr bool shouldUseWindowedPreview(size_t docBytes) noexcept {
    return docBytes > kWindowedPreviewThresholdBytes;
}

// Adaptive syntax restyle debounce (ms) scaled smoothly from tiny notes up to 100 MiB+ files.
inline constexpr unsigned computeRestyleDebounceMs(size_t docBytes) noexcept {
    if (docBytes <= 8192u) return 0u;
    if (docBytes <= kLargeSyntaxWindowThresholdBytes) {
        const size_t extra = (docBytes - 8192u) / 8192u;
        return static_cast<unsigned>(std::clamp<size_t>(16u + extra, 16u, 48u));
    }
    if (docBytes <= kWindowedPreviewThresholdBytes) {
        return 75u;
    }
    return 110u;
}

// Adaptive typing-to-preview debounce (ms) balancing responsiveness with CPU/RAM protection on large files.
inline unsigned computePreviewDebounceMs(size_t docBytes, double lastRebuildMs, bool windowedMode) noexcept {
    unsigned sizeDelayMs = 25u;
    if (docBytes > kWindowedPreviewThresholdBytes) {
        sizeDelayMs = windowedMode ? 280u : 550u;
    } else if (docBytes > kLargePreviewAsyncThresholdBytes) {
        sizeDelayMs = 320u;
    } else if (docBytes > 256u * 1024u) {
        sizeDelayMs = 180u;
    } else if (docBytes > 16384u) {
        sizeDelayMs = 110u;
    } else if (docBytes > 2048u) {
        sizeDelayMs = 60u;
    }
    const double maxAdaptive = (docBytes > kLargePreviewAsyncThresholdBytes) ? 900.0 : 400.0;
    const unsigned adaptiveDelayMs = static_cast<unsigned>(
        std::clamp(std::isfinite(lastRebuildMs) ? lastRebuildMs * 2.0 : 0.0, 0.0, maxAdaptive));
    return std::max(sizeDelayMs, adaptiveDelayMs);
}

// Adjusts [start, end) inside `bytes` so neither endpoint lands on a UTF-8 continuation byte (10xxxxxx).
inline void clampUtf8ByteRange(std::string_view bytes, size_t& start, size_t& end) noexcept {
    const size_t n = bytes.size();
    start = std::min(start, n);
    end = std::min(end, n);
    if (end < start) end = start;
    while (start < end && (static_cast<unsigned char>(bytes[start]) & 0xC0u) == 0x80u) {
        ++start;
    }
    while (end > start && end < n && (static_cast<unsigned char>(bytes[end]) & 0xC0u) == 0x80u) {
        --end;
    }
}

struct EditorStyleWindow {
    int startLine = 0;        // Inclusive 0-based line
    int endLine = 0;          // Exclusive 0-based line
    size_t byteStart = 0;     // Inclusive UTF-8 byte offset
    size_t byteEnd = 0;       // Exclusive UTF-8 byte offset
    bool partialLine = false; // True if single giant line exceeded maxBytes
};

// Computes a bounded syntax-highlighting window around [visFirstLine, visLastLine]
// using O(1) line-offset lookups (e.g. Scintilla SCI_POSITIONFROMLINE).
template <typename LineStartFn>
inline EditorStyleWindow computeEditorStyleWindow(
    int totalLines,
    size_t totalBytes,
    int visFirstLine,
    int visLastLine,
    LineStartFn&& lineStartByte,
    int padLines = 120,
    size_t maxBytes = 256u * 1024u) {
    EditorStyleWindow out{};
    if (totalLines <= 0 || totalBytes == 0) {
        return out;
    }
    const int safeTotal = std::max(1, totalLines);
    const int v0 = std::clamp(visFirstLine, 0, safeTotal - 1);
    const int v1 = std::clamp(std::max(v0, visLastLine), 0, safeTotal - 1);

    int sLine = std::max(0, v0 - std::max(0, padLines));
    int eLine = std::min(safeTotal, v1 + 1 + std::max(0, padLines));

    auto lineByteEnd = [&](int line) -> size_t {
        if (line + 1 >= safeTotal) return totalBytes;
        return std::min(totalBytes, static_cast<size_t>(lineStartByte(line + 1)));
    };
    auto lineByteStart = [&](int line) -> size_t {
        if (line <= 0) return 0u;
        if (line >= safeTotal) return totalBytes;
        return std::min(totalBytes, static_cast<size_t>(lineStartByte(line)));
    };

    const size_t visStartB = lineByteStart(v0);
    const size_t visEndB = lineByteEnd(v1);

    // If the visible lines themselves exceed maxBytes (e.g. one 50 MiB minified line),
    // cap strictly around visStartB so styling stays sub-millisecond.
    if (visEndB > visStartB && (visEndB - visStartB) > maxBytes) {
        out.startLine = v0;
        out.endLine = std::min(safeTotal, v1 + 1);
        out.byteStart = visStartB;
        out.byteEnd = std::min(totalBytes, visStartB + maxBytes);
        out.partialLine = true;
        return out;
    }

    // Shrink symmetric line padding if padded byte span exceeds maxBytes.
    size_t bStart = lineByteStart(sLine);
    size_t bEnd = lineByteEnd(eLine - 1);
    if (bEnd > bStart && (bEnd - bStart) > maxBytes) {
        const size_t budgetBefore = maxBytes / 3u;
        const size_t budgetAfter = maxBytes - budgetBefore;
        while (sLine < v0 && visStartB > lineByteStart(sLine) && (visStartB - lineByteStart(sLine)) > budgetBefore) {
            sLine = (sLine + v0 + 1) / 2;
        }
        bStart = lineByteStart(sLine);
        while (eLine > v1 + 1 && lineByteEnd(eLine - 1) > bStart && (lineByteEnd(eLine - 1) - bStart) > maxBytes) {
            eLine = (v1 + 1 + eLine) / 2;
        }
        // Final linear trim if binary steps stopped slightly over budget.
        while (sLine < v0 && lineByteEnd(eLine - 1) > lineByteStart(sLine) &&
               (lineByteEnd(eLine - 1) - lineByteStart(sLine)) > maxBytes) {
            ++sLine;
        }
        bStart = lineByteStart(sLine);
        while (eLine > v1 + 1 && lineByteEnd(eLine - 1) > bStart &&
               (lineByteEnd(eLine - 1) - bStart) > maxBytes) {
            --eLine;
        }
        bEnd = lineByteEnd(eLine - 1);
        (void)budgetAfter;
    }

    out.startLine = sLine;
    out.endLine = eLine;
    out.byteStart = bStart;
    out.byteEnd = std::max(bStart, bEnd);
    out.partialLine = false;
    return out;
}

inline constexpr bool editorViewportNeedsRestyle(
    int visFirstLine,
    int visLastLine,
    int styledStartLine,
    int styledEndLine,
    int totalLines,
    int marginLines = 30) noexcept {
    if (styledEndLine <= styledStartLine) return true;
    const int safeTotal = std::max(1, totalLines);
    const int v0 = std::clamp(visFirstLine, 0, safeTotal - 1);
    const int v1 = std::clamp(std::max(v0, visLastLine), 0, safeTotal - 1);
    const bool nearTop = (styledStartLine > 0) && (v0 < styledStartLine + marginLines);
    const bool nearBot = (styledEndLine < safeTotal) && (v1 + 1 > styledEndLine - marginLines);
    return nearTop || nearBot;
}

struct PreviewWindowSlice {
    int startLine = 0;         // Inclusive 0-based source line
    int endLine = 0;           // Exclusive 0-based source line
    size_t byteStart = 0;      // Inclusive UTF-8 byte offset
    size_t byteEnd = 0;        // Exclusive UTF-8 byte offset
    int totalLines = 1;
    bool truncatedTop = false;
    bool truncatedBottom = false;
    bool partialLine = false;
};

namespace detail {

inline bool isBlankMarkdownLine(std::string_view line) noexcept {
    for (char ch : line) {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') return false;
    }
    return true;
}

inline bool isFenceToggleLine(std::string_view line, char& outFenceChar, size_t& outFenceLen) noexcept {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '>')) ++i;
    if (i >= line.size()) return false;
    const char c = line[i];
    if (c != '`' && c != '~') return false;
    size_t runLen = 0;
    while (i + runLen < line.size() && line[i + runLen] == c) ++runLen;
    if (runLen < 3u) return false;
    outFenceChar = c;
    outFenceLen = runLen;
    return true;
}

inline bool isDisplayMathToggleLine(std::string_view line) noexcept {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '>')) ++i;
    if (i + 1 >= line.size() || line[i] != '$' || line[i + 1] != '$') return false;
    // Only treat standalone $$ delimiter lines (not single-line $$a+b$$) as block toggles.
    size_t j = i + 2;
    while (j < line.size() && (line[j] == ' ' || line[j] == '\t' || line[j] == '\r' || line[j] == '\n')) ++j;
    return j == line.size();
}

inline bool isAtxHeadingLine(std::string_view line) noexcept {
    size_t i = 0;
    int spaces = 0;
    while (i < line.size() && line[i] == ' ' && spaces < 3) {
        ++i;
        ++spaces;
    }
    size_t hashes = 0;
    while (i + hashes < line.size() && line[i + hashes] == '#' && hashes <= 6u) ++hashes;
    if (hashes == 0u || hashes > 6u) return false;
    const size_t after = i + hashes;
    return after >= line.size() || line[after] == ' ' || line[after] == '\t' ||
           line[after] == '\r' || line[after] == '\n';
}

} // namespace detail

// Computes a bounded, fence/math-boundary-aware Markdown preview window centered on `anchorLine`
// so arbitrarily large Markdown files (20 MiB–100 MiB+) render cleanly in a few milliseconds.
// `lineStartByte(line)` returns the UTF-8 byte offset of 0-based `line`.
// `readLineText(line)` returns the UTF-8 text of 0-based `line` (without requiring full-doc access).
template <typename LineStartFn, typename ReadLineFn>
inline PreviewWindowSlice computePreviewWindowSlice(
    int totalLines,
    size_t totalBytes,
    int anchorLine,
    LineStartFn&& lineStartByte,
    ReadLineFn&& readLineText,
    int linesBefore = 110,
    int linesAfter = 230,
    size_t targetBytes = 160u * 1024u,
    size_t maxBytes = 256u * 1024u) {
    PreviewWindowSlice out{};
    out.totalLines = std::max(1, totalLines);
    if (totalLines <= 0 || totalBytes == 0) {
        return out;
    }

    const int safeTotal = out.totalLines;
    const int center = std::clamp(anchorLine, 0, safeTotal - 1);

    auto lineByteStart = [&](int line) -> size_t {
        if (line <= 0) return 0u;
        if (line >= safeTotal) return totalBytes;
        return std::min(totalBytes, static_cast<size_t>(lineStartByte(line)));
    };
    auto lineByteEnd = [&](int line) -> size_t {
        if (line + 1 >= safeTotal) return totalBytes;
        return std::min(totalBytes, static_cast<size_t>(lineStartByte(line + 1)));
    };

    const size_t centerStartB = lineByteStart(center);
    const size_t centerEndB = lineByteEnd(center);
    if (centerEndB > centerStartB && (centerEndB - centerStartB) > maxBytes) {
        out.startLine = center;
        out.endLine = center + 1;
        out.byteStart = centerStartB;
        out.byteEnd = std::min(totalBytes, centerStartB + maxBytes);
        out.truncatedTop = (out.byteStart > 0);
        out.truncatedBottom = (out.byteEnd < totalBytes);
        out.partialLine = true;
        return out;
    }

    int sLine = std::max(0, center - std::max(0, linesBefore));
    int eLine = std::min(safeTotal, center + 1 + std::max(0, linesAfter));

    // Respect targetBytes before snapping so huge lines don't blow the budget.
    const size_t beforeBudget = targetBytes / 3u;
    while (sLine < center && centerStartB > lineByteStart(sLine) &&
           (centerStartB - lineByteStart(sLine)) > beforeBudget) {
        sLine = (sLine + center + 1) / 2;
    }
    while (sLine < center && centerStartB > lineByteStart(sLine) &&
           (centerStartB - lineByteStart(sLine)) > beforeBudget) {
        ++sLine;
    }
    size_t bStart = lineByteStart(sLine);
    while (eLine > center + 1 && lineByteEnd(eLine - 1) > bStart &&
           (lineByteEnd(eLine - 1) - bStart) > targetBytes) {
        eLine = (center + 1 + eLine) / 2;
    }
    while (eLine > center + 1 && lineByteEnd(eLine - 1) > bStart &&
           (lineByteEnd(eLine - 1) - bStart) > targetBytes) {
        --eLine;
    }

    // Snap sLine slightly backward (up to 32 lines within maxBytes) to a blank line or ATX heading
    // so the preview doesn't start mid-paragraph when avoidable.
    if (sLine > 0) {
        const int searchMin = std::max(0, sLine - 32);
        int snapped = sLine;
        for (int ln = sLine; ln >= searchMin; --ln) {
            const size_t candStart = lineByteStart(ln);
            const size_t curEnd = lineByteEnd(eLine - 1);
            if (curEnd > candStart && (curEnd - candStart) > maxBytes) break;
            const std::string text = readLineText(ln);
            if (detail::isAtxHeadingLine(text)) {
                snapped = ln;
                break;
            }
            if (detail::isBlankMarkdownLine(text) && ln + 1 <= center) {
                snapped = ln + 1;
                break;
            }
        }
        sLine = snapped;
    }

    // Scan [sLine, eLine) to check if an open fenced code block or $$ display math block
    // straddles the bottom edge; if so, extend eLine (within +96 lines and maxBytes) to close it.
    bool inFence = false;
    char fenceChar = 0;
    size_t fenceLen = 0;
    bool inMath = false;
    for (int ln = sLine; ln < eLine; ++ln) {
        const std::string text = readLineText(ln);
        char fc = 0;
        size_t fl = 0;
        if (!inMath && detail::isFenceToggleLine(text, fc, fl)) {
            if (!inFence) {
                inFence = true;
                fenceChar = fc;
                fenceLen = fl;
            } else if (fc == fenceChar && fl >= fenceLen) {
                inFence = false;
                fenceChar = 0;
                fenceLen = 0;
            }
        } else if (!inFence && detail::isDisplayMathToggleLine(text)) {
            inMath = !inMath;
        }
    }

    bStart = lineByteStart(sLine);
    if ((inFence || inMath) && eLine < safeTotal) {
        const int maxExt = std::min(safeTotal, eLine + 96);
        for (int ln = eLine; ln < maxExt; ++ln) {
            const size_t candEnd = lineByteEnd(ln);
            if (candEnd > bStart && (candEnd - bStart) > maxBytes) break;
            const std::string text = readLineText(ln);
            eLine = ln + 1;
            if (inFence) {
                char fc = 0;
                size_t fl = 0;
                if (detail::isFenceToggleLine(text, fc, fl) && fc == fenceChar && fl >= fenceLen) {
                    inFence = false;
                    break;
                }
            } else if (inMath && detail::isDisplayMathToggleLine(text)) {
                inMath = false;
                break;
            }
        }
    } else if (!inFence && !inMath && eLine < safeTotal) {
        // Snap end slightly forward to a blank line (up to +16 lines within maxBytes) to avoid cutting a paragraph.
        const int maxSnap = std::min(safeTotal, eLine + 16);
        for (int ln = eLine; ln < maxSnap; ++ln) {
            const size_t candEnd = lineByteEnd(ln);
            if (candEnd > bStart && (candEnd - bStart) > maxBytes) break;
            const std::string text = readLineText(ln);
            if (detail::isBlankMarkdownLine(text) || detail::isAtxHeadingLine(text)) {
                eLine = ln;
                break;
            }
        }
    }

    // Final hard maxBytes clamp.
    size_t bEnd = lineByteEnd(eLine - 1);
    while (eLine > center + 1 && bEnd > bStart && (bEnd - bStart) > maxBytes) {
        --eLine;
        bEnd = lineByteEnd(eLine - 1);
    }
    while (sLine < center && bEnd > bStart && (bEnd - bStart) > maxBytes) {
        ++sLine;
        bStart = lineByteStart(sLine);
    }
    if (bEnd > bStart && (bEnd - bStart) > maxBytes) {
        bEnd = bStart + maxBytes;
        out.partialLine = true;
    }

    out.startLine = sLine;
    out.endLine = std::max(sLine + 1, eLine);
    out.byteStart = bStart;
    out.byteEnd = std::max(bStart, bEnd);
    out.truncatedTop = (out.startLine > 0 || out.byteStart > 0);
    out.truncatedBottom = (out.endLine < safeTotal || out.byteEnd < totalBytes);
    return out;
}

// Returns true when `curTopDocLine` is close enough to a truncated boundary of the active
// preview window that we should re-center the rendered Markdown slice.
inline constexpr bool previewWindowNeedsRecenter(
    double curTopDocLine,
    int winStartLine,
    int winEndLine,
    int totalLines,
    int triggerMarginLines = 45) noexcept {
    if (winEndLine <= winStartLine) return true;
    const int safeTotal = std::max(1, totalLines);
    const double clamped = std::clamp(curTopDocLine, 0.0, static_cast<double>(safeTotal - 1));
    if (winStartLine > 0 && clamped < static_cast<double>(winStartLine + triggerMarginLines)) {
        return true;
    }
    if (winEndLine < safeTotal && clamped > static_cast<double>(winEndLine - triggerMarginLines)) {
        return true;
    }
    return false;
}

} // namespace moying
