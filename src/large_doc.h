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
#include <vector>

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

struct BlockScanState {
    bool inFence = false;
    char fenceChar = 0;
    size_t fenceLen = 0;
    int fenceQuoteDepth = 0;
    std::string fenceInfo;
    bool inMath = false;
    int mathQuoteDepth = 0;
    int openStartLine = -1;
};

// Returns true when two BlockScanStates represent the exact same entering Markdown
// fence/math parsing context (ignoring openStartLine, which shifts when lines are inserted above).
inline bool sameBlockContext(const BlockScanState& a, const BlockScanState& b) noexcept {
    if (a.inFence != b.inFence || a.inMath != b.inMath) return false;
    if (a.inFence) {
        if (a.fenceChar != b.fenceChar || a.fenceLen != b.fenceLen ||
            a.fenceQuoteDepth != b.fenceQuoteDepth || a.fenceInfo != b.fenceInfo) {
            return false;
        }
    }
    if (a.inMath && a.mathQuoteDepth != b.mathQuoteDepth) {
        return false;
    }
    return true;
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
    std::string syntheticPrefix; // Optional synthetic opening fence / $$ prepended when entering mid-block
    int syntheticPrefixLines = 0;
    BlockScanState enterState{}; // Entering fence/math context at `startLine`
};

struct WindowedScrollbarMetrics {
    double ratio = 0.0;
    double thumbFrac = 1.0;
};

// Computes global document scrollbar ratio and thumb fraction when preview is rendering
// a bounded [winStartLine, winEndLine) slice of a larger `totalLines` document.
inline WindowedScrollbarMetrics computeWindowedPreviewScrollbarMetrics(
    double currentGlobalDocLine,
    int winStartLine,
    int winEndLine,
    int totalLines,
    double sliceScrollYPx,
    double sliceMaxScrollPx,
    double viewportHeightPx,
    bool truncTop,
    bool truncBot) noexcept {
    WindowedScrollbarMetrics out{};
    const int safeTotal = std::max(1, totalLines);
    const double viewH = std::max(1.0, std::isfinite(viewportHeightPx) ? viewportHeightPx : 1.0);
    const double maxPx = std::max(0.0, std::isfinite(sliceMaxScrollPx) ? sliceMaxScrollPx : 0.0);
    const double posPx = std::clamp(std::isfinite(sliceScrollYPx) ? sliceScrollYPx : 0.0, 0.0, maxPx);
    const double sliceLines = std::max(1.0, static_cast<double>(std::max(1, winEndLine - winStartLine)));

    if (!truncTop && posPx <= 0.5) {
        out.ratio = 0.0;
    } else if (!truncBot && maxPx > 0.5 && posPx >= maxPx - 0.5) {
        out.ratio = 1.0;
    } else if (safeTotal <= 1) {
        out.ratio = 0.0;
    } else {
        const double safeGlobal = std::isfinite(currentGlobalDocLine) ? currentGlobalDocLine : 0.0;
        const double visibleSliceFrac = std::clamp(viewH / (viewH + maxPx), 0.0, 1.0);
        const double approxVisibleLines = visibleSliceFrac * sliceLines;
        const double maxTopGlobal = std::max(1.0, static_cast<double>(safeTotal) - std::max(1.0, approxVisibleLines));
        out.ratio = std::clamp(safeGlobal / maxTopGlobal, 0.0, 1.0);
    }

    const double estTotalHeight = (viewH + maxPx) * (static_cast<double>(safeTotal) / sliceLines);
    out.thumbFrac = std::clamp(viewH / std::max(viewH, estTotalHeight), 0.02, 1.0);
    return out;
}

namespace detail {

inline bool isBlankMarkdownLine(std::string_view line) noexcept {
    for (char ch : line) {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') return false;
    }
    return true;
}

inline void stripTrailingLineEnding(std::string_view& line) noexcept {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
    }
}

struct QuoteIndentInfo {
    int quoteDepth = 0;
    size_t contentStart = 0;
    size_t firstNonSpace = 0;
    size_t relIndent = 0;
};

inline QuoteIndentInfo scanQuoteAndIndent(std::string_view line, int maxQuoteDepth = -1) noexcept {
    QuoteIndentInfo q{};
    size_t pos = 0;
    while (pos < line.size() && (maxQuoteDepth < 0 || q.quoteDepth < maxQuoteDepth)) {
        size_t sp = pos;
        while (sp < line.size() && line[sp] == ' ' && (sp - pos) < 3u) ++sp;
        if (sp < line.size() && line[sp] == '>') {
            ++q.quoteDepth;
            pos = sp + 1;
            if (pos < line.size() && line[pos] == ' ') ++pos;
        } else {
            break;
        }
    }
    q.contentStart = pos;
    size_t p = pos;
    size_t ind = 0;
    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) {
        ind += (line[p] == '\t') ? 4u : 1u;
        ++p;
    }
    q.firstNonSpace = p;
    q.relIndent = ind;
    return q;
}

// CommonMark-compliant opening fence check: up to 3 spaces indent, >=3 '`' or '~',
// and for backtick fences the info string must not contain any '`'.
inline bool isFenceOpenerLine(
    std::string_view rawLine,
    char& outFenceChar,
    size_t& outFenceLen,
    std::string_view* outInfo = nullptr,
    int* outQuoteDepth = nullptr) noexcept {
    std::string_view line = rawLine;
    stripTrailingLineEnding(line);
    const QuoteIndentInfo q = scanQuoteAndIndent(line);
    if (q.relIndent > 3u || q.firstNonSpace >= line.size()) return false;
    const char c = line[q.firstNonSpace];
    if (c != '`' && c != '~') return false;
    size_t runLen = 0;
    while (q.firstNonSpace + runLen < line.size() && line[q.firstNonSpace + runLen] == c) ++runLen;
    if (runLen < 3u) return false;
    const std::string_view tail = line.substr(q.firstNonSpace + runLen);
    if (c == '`' && tail.find('`') != std::string_view::npos) {
        return false;
    }
    outFenceChar = c;
    outFenceLen = runLen;
    if (outQuoteDepth) *outQuoteDepth = q.quoteDepth;
    if (outInfo) {
        size_t s = 0;
        size_t e = tail.size();
        while (s < e && (tail[s] == ' ' || tail[s] == '\t')) ++s;
        while (e > s && (tail[e - 1] == ' ' || tail[e - 1] == '\t')) --e;
        *outInfo = tail.substr(s, e - s);
    }
    return true;
}

// CommonMark-compliant closing fence check: up to 3 spaces indent, matching char, length >= openLen,
// and ONLY optional spaces/tabs after the fence sequence.
inline bool isFenceCloserLine(
    std::string_view rawLine,
    char expectedChar,
    size_t minFenceLen,
    int requiredQuoteDepth = 0) noexcept {
    std::string_view line = rawLine;
    stripTrailingLineEnding(line);
    const QuoteIndentInfo q = scanQuoteAndIndent(line, requiredQuoteDepth > 0 ? requiredQuoteDepth : -1);
    if (q.quoteDepth < requiredQuoteDepth) return false;
    if (q.relIndent > 3u || q.firstNonSpace >= line.size()) return false;
    if (line[q.firstNonSpace] != expectedChar) return false;
    size_t runLen = 0;
    while (q.firstNonSpace + runLen < line.size() && line[q.firstNonSpace + runLen] == expectedChar) ++runLen;
    if (runLen < minFenceLen) return false;
    for (size_t j = q.firstNonSpace + runLen; j < line.size(); ++j) {
        if (line[j] != ' ' && line[j] != '\t') return false;
    }
    return true;
}

// Legacy helper preserved for callers: validates CommonMark opener (no '`' in backtick info string).
inline bool isFenceToggleLine(std::string_view line, char& outFenceChar, size_t& outFenceLen) noexcept {
    return isFenceOpenerLine(line, outFenceChar, outFenceLen);
}

inline bool isEscapedAt(std::string_view s, size_t pos) noexcept {
    size_t backslashes = 0;
    while (pos > 0 && s[pos - 1] == '\\') {
        ++backslashes;
        --pos;
    }
    return (backslashes & 1u) != 0u;
}

inline size_t findUnescapedDoubleDollarLine(std::string_view s, size_t from = 0) noexcept {
    for (size_t i = from; i + 1 < s.size(); ++i) {
        if (s[i] == '$' && s[i + 1] == '$' && !isEscapedAt(s, i)) {
            return i;
        }
    }
    return std::string_view::npos;
}

inline bool isDisplayMathToggleLine(std::string_view line) noexcept {
    stripTrailingLineEnding(line);
    const QuoteIndentInfo q = scanQuoteAndIndent(line);
    if (q.relIndent > 3u || q.firstNonSpace + 1 >= line.size()) return false;
    if (line[q.firstNonSpace] != '$' || line[q.firstNonSpace + 1] != '$') return false;
    size_t j = q.firstNonSpace + 2;
    while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) ++j;
    return j == line.size();
}

inline bool isDisplayMathOpenerLine(std::string_view rawLine, int* outQuoteDepth = nullptr) noexcept {
    std::string_view line = rawLine;
    stripTrailingLineEnding(line);
    const QuoteIndentInfo q = scanQuoteAndIndent(line);
    if (q.relIndent > 3u || q.firstNonSpace + 1 >= line.size()) return false;
    if (line[q.firstNonSpace] != '$' || line[q.firstNonSpace + 1] != '$') return false;
    // Single-line $$expr$$ opens and closes on the same line, so it does not leave an open block.
    const std::string_view afterOpen = line.substr(q.firstNonSpace + 2);
    if (findUnescapedDoubleDollarLine(afterOpen) != std::string_view::npos) {
        return false;
    }
    if (outQuoteDepth) *outQuoteDepth = q.quoteDepth;
    return true;
}

inline bool isDisplayMathCloserLine(std::string_view rawLine, int requiredQuoteDepth = 0) noexcept {
    std::string_view line = rawLine;
    stripTrailingLineEnding(line);
    const QuoteIndentInfo q = scanQuoteAndIndent(line, requiredQuoteDepth > 0 ? requiredQuoteDepth : -1);
    if (q.quoteDepth < requiredQuoteDepth) return false;
    const std::string_view body = line.substr(q.firstNonSpace);
    if (body.size() < 2u) return false;
    if (body[0] == '$' && body[1] == '$') {
        size_t j = 2;
        while (j < body.size() && (body[j] == ' ' || body[j] == '\t')) ++j;
        if (j == body.size()) return true;
    }
    // Trailing closing $$ at end of line (optional whitespace after $$).
    size_t end = body.size();
    while (end > 0 && (body[end - 1] == ' ' || body[end - 1] == '\t')) --end;
    if (end >= 2u && body[end - 2] == '$' && body[end - 1] == '$' && !isEscapedAt(body, end - 2)) {
        return true;
    }
    return false;
}

inline void advanceBlockScanState(BlockScanState& state, std::string_view rawLine, int lineIndex) {
    std::string_view line = rawLine;
    stripTrailingLineEnding(line);
    if (state.inFence) {
        const QuoteIndentInfo q = scanQuoteAndIndent(line, state.fenceQuoteDepth > 0 ? state.fenceQuoteDepth : -1);
        if (q.quoteDepth < state.fenceQuoteDepth) {
            state.inFence = false;
            state.fenceChar = 0;
            state.fenceLen = 0;
            state.fenceQuoteDepth = 0;
            state.fenceInfo.clear();
            state.openStartLine = -1;
            // Re-evaluate this line outside the ended blockquote fence.
        } else {
            if (isFenceCloserLine(line, state.fenceChar, state.fenceLen, state.fenceQuoteDepth)) {
                state.inFence = false;
                state.fenceChar = 0;
                state.fenceLen = 0;
                state.fenceQuoteDepth = 0;
                state.fenceInfo.clear();
                state.openStartLine = -1;
            }
            return;
        }
    }
    if (state.inMath) {
        const QuoteIndentInfo q = scanQuoteAndIndent(line, state.mathQuoteDepth > 0 ? state.mathQuoteDepth : -1);
        if (q.quoteDepth < state.mathQuoteDepth) {
            state.inMath = false;
            state.mathQuoteDepth = 0;
            state.openStartLine = -1;
            // Re-evaluate outside ended blockquote.
        } else {
            if (isDisplayMathCloserLine(line, state.mathQuoteDepth)) {
                state.inMath = false;
                state.mathQuoteDepth = 0;
                state.openStartLine = -1;
            }
            return;
        }
    }

    char fc = 0;
    size_t fl = 0;
    std::string_view info;
    int qd = 0;
    if (isFenceOpenerLine(line, fc, fl, &info, &qd)) {
        state.inFence = true;
        state.fenceChar = fc;
        state.fenceLen = fl;
        state.fenceQuoteDepth = qd;
        state.fenceInfo.assign(info.data(), info.size());
        state.openStartLine = lineIndex;
        return;
    }
    if (isDisplayMathOpenerLine(line, &qd)) {
        state.inMath = true;
        state.mathQuoteDepth = qd;
        state.openStartLine = lineIndex;
    }
}

inline std::string buildSyntheticBlockPrefix(const BlockScanState& state, int& outLines) {
    outLines = 0;
    if (state.inFence && (state.fenceChar == '`' || state.fenceChar == '~') && state.fenceLen >= 3u) {
        std::string prefix;
        for (int q = 0; q < state.fenceQuoteDepth; ++q) prefix += "> ";
        prefix.append(state.fenceLen, state.fenceChar);
        if (!state.fenceInfo.empty()) {
            prefix.append(state.fenceInfo);
        }
        prefix.push_back('\n');
        outLines = 1;
        return prefix;
    }
    if (state.inMath) {
        std::string prefix;
        for (int q = 0; q < state.mathQuoteDepth; ++q) prefix += "> ";
        prefix += "$$\n";
        outLines = 1;
        return prefix;
    }
    return {};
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

struct BoundedBlockScanResult {
    BlockScanState state{};
    bool complete = true; // False if targetLine was beyond the per-call checkpoint budget.
};

// Lightweight O(1)-amortized checkpoint cache storing fence/math block state every 1024 lines.
// Invalidates only checkpoints strictly after an edited line, so jumping anywhere in a 100 MiB+
// document resolves the exact entering fence/math state in <= 1024 line reads.
class BlockStateCheckpointCache {
public:
    static constexpr int kStride = 1024;

    void clear() {
        tabId_ = 0;
        checkpoints_.clear();
    }

    void bindTab(uint64_t tabId) {
        if (tabId_ != tabId) {
            tabId_ = tabId;
            checkpoints_.clear();
        }
    }

    void invalidateFromLine(int zeroBasedLine) {
        if (checkpoints_.empty()) return;
        const int clamped = std::max(0, zeroBasedLine);
        // checkpoints_[k] stores state entering line k * kStride (computed from lines 0 .. k*kStride - 1).
        // Editing line `clamped` invalidates every checkpoint k with k * kStride > clamped.
        const size_t keepCount = static_cast<size_t>(clamped / kStride) + 1u;
        if (checkpoints_.size() > keepCount) {
            checkpoints_.resize(keepCount);
        }
    }

    template <typename ReadLineFn>
    BlockScanState stateBeforeLine(int targetLine, int totalLines, ReadLineFn&& readLineText) {
        const int safeTotal = std::max(0, totalLines);
        const int clampedTarget = std::clamp(targetLine, 0, safeTotal);
        if (clampedTarget == 0) {
            return {};
        }
        if (checkpoints_.empty()) {
            checkpoints_.push_back(BlockScanState{});
        }
        const size_t needIdx = static_cast<size_t>(clampedTarget / kStride);
        while (checkpoints_.size() <= needIdx) {
            const int chunkStart = static_cast<int>(checkpoints_.size() - 1u) * kStride;
            const int chunkEnd = std::min(safeTotal, chunkStart + kStride);
            BlockScanState st = checkpoints_.back();
            for (int ln = chunkStart; ln < chunkEnd; ++ln) {
                detail::advanceBlockScanState(st, readLineText(ln), ln);
            }
            checkpoints_.push_back(std::move(st));
        }

        BlockScanState st = checkpoints_[needIdx];
        const int scanStart = static_cast<int>(needIdx) * kStride;
        for (int ln = scanStart; ln < clampedTarget; ++ln) {
            detail::advanceBlockScanState(st, readLineText(ln), ln);
        }
        return st;
    }

    // Fast chunked checkpoint builder & lookup: reads up to 512 KiB per 1024-line stride in a
    // single contiguous buffer instead of issuing O(N) per-line editor queries, keeping jumps
    // across 100,000+ lines under a few milliseconds on the UI thread.
    template <typename LineStartFn, typename ReadByteRangeFn, typename ReadLineFn>
    BlockScanState stateBeforeLineChunked(
        int targetLine,
        int totalLines,
        size_t totalBytes,
        LineStartFn&& lineStartByte,
        ReadByteRangeFn&& readByteRange,
        ReadLineFn&& readLineText) {
        const int safeTotal = std::max(0, totalLines);
        const int clampedTarget = std::clamp(targetLine, 0, safeTotal);
        if (clampedTarget == 0) {
            return {};
        }
        if (checkpoints_.empty()) {
            checkpoints_.push_back(BlockScanState{});
        }

        auto safeLineByte = [&](int ln) -> size_t {
            if (ln <= 0) return 0u;
            if (ln >= safeTotal) return totalBytes;
            return std::min(totalBytes, static_cast<size_t>(lineStartByte(ln)));
        };

        constexpr size_t kMaxChunkBytes = 512u * 1024u;
        auto scanRange = [&](BlockScanState& st, int fromLine, int toLine) {
            if (toLine <= fromLine) return;
            const size_t b0 = safeLineByte(fromLine);
            const size_t b1 = safeLineByte(toLine);
            if (b1 > b0 && (b1 - b0) <= kMaxChunkBytes) {
                const std::string buf = readByteRange(b0, b1);
                const size_t n = buf.size();
                size_t pos = 0;
                int ln = fromLine;
                while (ln < toLine && pos <= n) {
                    size_t end = pos;
                    while (end < n && buf[end] != '\n' && buf[end] != '\r') {
                        ++end;
                    }
                    detail::advanceBlockScanState(st, std::string_view(buf.data() + pos, end - pos), ln);
                    ++ln;
                    if (end >= n) break;
                    if (buf[end] == '\r' && end + 1u < n && buf[end + 1u] == '\n') {
                        pos = end + 2u;
                    } else {
                        pos = end + 1u;
                    }
                }
                while (ln < toLine) {
                    detail::advanceBlockScanState(st, std::string_view{}, ln);
                    ++ln;
                }
            } else {
                for (int ln = fromLine; ln < toLine; ++ln) {
                    detail::advanceBlockScanState(st, readLineText(ln), ln);
                }
            }
        };

        const size_t needIdx = static_cast<size_t>(clampedTarget / kStride);
        while (checkpoints_.size() <= needIdx) {
            const int chunkStart = static_cast<int>(checkpoints_.size() - 1u) * kStride;
            const int chunkEnd = std::min(safeTotal, chunkStart + kStride);
            BlockScanState st = checkpoints_.back();
            scanRange(st, chunkStart, chunkEnd);
            checkpoints_.push_back(std::move(st));
        }

        BlockScanState st = checkpoints_[needIdx];
        const int scanStart = static_cast<int>(needIdx) * kStride;
        scanRange(st, scanStart, clampedTarget);
        return st;
    }

    // Bounded chunked checkpoint lookup: advances at most `maxNewChunks` 1024-line strides per call
    // so jumping deep into an unscanned 50–100 MiB document never stalls the UI thread.
    // When `needIdx` is still beyond the warmed prefix, performs a fast local lookback above
    // `targetLine` and returns complete=false so the caller can render immediately and warm the rest.
    template <typename LineStartFn, typename ReadByteRangeFn, typename ReadLineFn>
    BoundedBlockScanResult stateBeforeLineChunkedBounded(
        int targetLine,
        int totalLines,
        size_t totalBytes,
        LineStartFn&& lineStartByte,
        ReadByteRangeFn&& readByteRange,
        ReadLineFn&& readLineText,
        size_t maxNewChunks = 6u,
        int fallbackLookbackLines = 256) {
        BoundedBlockScanResult out{};
        const int safeTotal = std::max(0, totalLines);
        const int clampedTarget = std::clamp(targetLine, 0, safeTotal);
        if (clampedTarget == 0) {
            out.complete = true;
            return out;
        }
        if (checkpoints_.empty()) {
            checkpoints_.push_back(BlockScanState{});
        }

        auto safeLineByte = [&](int ln) -> size_t {
            if (ln <= 0) return 0u;
            if (ln >= safeTotal) return totalBytes;
            return std::min(totalBytes, static_cast<size_t>(lineStartByte(ln)));
        };

        constexpr size_t kMaxChunkBytes = 512u * 1024u;
        auto scanRange = [&](BlockScanState& st, int fromLine, int toLine) {
            if (toLine <= fromLine) return;
            const size_t b0 = safeLineByte(fromLine);
            const size_t b1 = safeLineByte(toLine);
            if (b1 > b0 && (b1 - b0) <= kMaxChunkBytes) {
                const std::string buf = readByteRange(b0, b1);
                const size_t n = buf.size();
                size_t pos = 0;
                int ln = fromLine;
                while (ln < toLine && pos <= n) {
                    size_t end = pos;
                    while (end < n && buf[end] != '\n' && buf[end] != '\r') {
                        ++end;
                    }
                    detail::advanceBlockScanState(st, std::string_view(buf.data() + pos, end - pos), ln);
                    ++ln;
                    if (end >= n) break;
                    if (buf[end] == '\r' && end + 1u < n && buf[end + 1u] == '\n') {
                        pos = end + 2u;
                    } else {
                        pos = end + 1u;
                    }
                }
                while (ln < toLine) {
                    detail::advanceBlockScanState(st, std::string_view{}, ln);
                    ++ln;
                }
            } else {
                for (int ln = fromLine; ln < toLine; ++ln) {
                    detail::advanceBlockScanState(st, readLineText(ln), ln);
                }
            }
        };

        const size_t needIdx = static_cast<size_t>(clampedTarget / kStride);
        size_t chunksBuilt = 0;
        const size_t chunkBudget = std::max<size_t>(1u, maxNewChunks);
        while (checkpoints_.size() <= needIdx && chunksBuilt < chunkBudget) {
            const int chunkStart = static_cast<int>(checkpoints_.size() - 1u) * kStride;
            const int chunkEnd = std::min(safeTotal, chunkStart + kStride);
            BlockScanState st = checkpoints_.back();
            scanRange(st, chunkStart, chunkEnd);
            checkpoints_.push_back(std::move(st));
            ++chunksBuilt;
        }

        if (checkpoints_.size() > needIdx) {
            BlockScanState st = checkpoints_[needIdx];
            const int scanStart = static_cast<int>(needIdx) * kStride;
            scanRange(st, scanStart, clampedTarget);
            out.state = std::move(st);
            out.complete = true;
            return out;
        }

        // Checkpoints have not yet reached targetLine: do a bounded local lookback so immediate
        // rendering/highlighting still respects nearby fences/math without stalling on huge prefixes.
        BlockScanState approx{};
        const int lookbackStart = std::max(0, clampedTarget - std::max(1, fallbackLookbackLines));
        scanRange(approx, lookbackStart, clampedTarget);
        out.state = std::move(approx);
        out.complete = false;
        return out;
    }

    bool hasCheckpointForLine(int targetLine) const noexcept {
        if (targetLine <= 0) return true;
        const size_t needIdx = static_cast<size_t>(targetLine / kStride);
        return checkpoints_.size() > needIdx;
    }

private:
    uint64_t tabId_ = 0;
    std::vector<BlockScanState> checkpoints_;
};

// Computes a bounded, fence/math-boundary-aware Markdown preview window centered on `anchorLine`
// so arbitrarily large Markdown files (20 MiB–100 MiB+) render cleanly in a few milliseconds.
// `lineStartByte(line)` returns the UTF-8 byte offset of 0-based `line`.
// `readLineText(line)` returns the UTF-8 text of 0-based `line` (without requiring full-doc access).
// When `blockCache` is non-null, tracks entering fence/math state above `sLine` to prevent fence parity flips.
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
    size_t maxBytes = 256u * 1024u,
    BlockStateCheckpointCache* blockCache = nullptr,
    const BlockScanState* overrideEnterState = nullptr) {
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

    // Resolve the exact entering fence/math state at sLine using the checkpoint cache (or direct scan
    // fallback if no cache was passed and sLine > 0), preventing fence parity inversion inside long code/math blocks.
    BlockScanState enterState{};
    if (sLine > 0) {
        if (overrideEnterState) {
            enterState = *overrideEnterState;
        } else if (blockCache) {
            enterState = blockCache->stateBeforeLine(sLine, safeTotal, readLineText);
        } else {
            for (int ln = 0; ln < sLine; ++ln) {
                detail::advanceBlockScanState(enterState, readLineText(ln), ln);
            }
        }
        if ((enterState.inFence || enterState.inMath) &&
            enterState.openStartLine >= 0 && enterState.openStartLine < sLine) {
            const size_t openStartB = lineByteStart(enterState.openStartLine);
            const size_t curEndB = lineByteEnd(eLine - 1);
            if (curEndB >= openStartB && (curEndB - openStartB) <= maxBytes) {
                sLine = enterState.openStartLine;
                enterState = BlockScanState{};
            }
        }
    }

    // Scan [sLine, eLine) starting from enterState to check if an open fenced code block or $$ display math block
    // straddles the bottom edge; if so, extend eLine (within +96 lines and maxBytes) to close it.
    BlockScanState state = enterState;
    for (int ln = sLine; ln < eLine; ++ln) {
        detail::advanceBlockScanState(state, readLineText(ln), ln);
    }

    bStart = lineByteStart(sLine);
    if ((state.inFence || state.inMath) && eLine < safeTotal) {
        const int maxExt = std::min(safeTotal, eLine + 96);
        for (int ln = eLine; ln < maxExt; ++ln) {
            const size_t candEnd = lineByteEnd(ln);
            if (candEnd > bStart && (candEnd - bStart) > maxBytes) break;
            detail::advanceBlockScanState(state, readLineText(ln), ln);
            eLine = ln + 1;
            if (!state.inFence && !state.inMath) {
                break;
            }
        }
    } else if (!state.inFence && !state.inMath && eLine < safeTotal) {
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
    const int origSLine = sLine;
    while (sLine < center && bEnd > bStart && (bEnd - bStart) > maxBytes) {
        ++sLine;
        bStart = lineByteStart(sLine);
    }
    if (sLine > origSLine) {
        for (int ln = origSLine; ln < sLine; ++ln) {
            detail::advanceBlockScanState(enterState, readLineText(ln), ln);
        }
    }
    if (bEnd > bStart && (bEnd - bStart) > maxBytes) {
        bEnd = bStart + maxBytes;
        out.partialLine = true;
    }

    if (enterState.inFence || enterState.inMath) {
        out.syntheticPrefix = detail::buildSyntheticBlockPrefix(enterState, out.syntheticPrefixLines);
    }
    out.enterState = std::move(enterState);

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

// Pixel-and-line-aware recenter check: also triggers when scrolling nears a truncated top/bottom
// pixel edge even on tall viewports (4K / small font) where > triggerMarginLines fit on screen.
inline bool previewWindowNeedsRecenter(
    double curTopDocLine,
    int winStartLine,
    int winEndLine,
    int totalLines,
    double scrollYPx,
    double maxScrollPx,
    double viewportHeightPx,
    bool truncTop,
    bool truncBot,
    int triggerMarginLines = 45) noexcept {
    if (previewWindowNeedsRecenter(curTopDocLine, winStartLine, winEndLine, totalLines, triggerMarginLines)) {
        return true;
    }
    const double maxS = std::max(0.0, std::isfinite(maxScrollPx) ? maxScrollPx : 0.0);
    if (maxS <= 2.0) return false;
    const double viewH = std::max(1.0, std::isfinite(viewportHeightPx) ? viewportHeightPx : 1.0);
    const double posY = std::clamp(std::isfinite(scrollYPx) ? scrollYPx : 0.0, 0.0, maxS);
    const double desiredMarginPx = std::max(180.0, viewH * 0.65);
    if (truncTop) {
        // Strictly <= 22% of maxS so freshly centered slices (~32% scroll pos) never oscillate.
        const double topThreshold = std::min(maxS * 0.22, desiredMarginPx);
        if (posY <= topThreshold) return true;
    }
    if (truncBot) {
        // Strictly >= 65% of maxS so freshly centered slices (~32% scroll pos) never oscillate.
        const double botThreshold = std::max(maxS * 0.65, maxS - desiredMarginPx);
        if (posY >= botThreshold) return true;
    }
    return false;
}

enum class WindowedSlideAction {
    None,
    DispatchNow,
    ArmTimer,
};

struct WindowedSlideDecision {
    WindowedSlideAction action = WindowedSlideAction::None;
    unsigned timerDelayMs = 0;
};

struct WindowedSlideRequest {
    double anchorLine = 0.0;
    bool fromDrag = false;
    bool fromOverscroll = false;
    bool outOfBounds = false;
};

// Leading-edge + non-starving trailing-edge throttle scheduler for windowed large-doc preview slides.
// Prevents SetTimer reset starvation, Win32 WM_TIMER queue starvation, and worker preemption starvation
// during continuous high-frequency scrolling across tens of thousands of lines.
class WindowedSlideScheduler {
public:
    static constexpr double kUrgentThrottleMs = 35.0;
    static constexpr double kNearEdgeThrottleMs = 45.0;

    void reset() noexcept {
        inFlight_ = false;
        timerArmed_ = false;
        timerDeadlineMs_ = 0.0;
        hasPending_ = false;
        pending_ = {};
    }

    void resetAll() noexcept {
        reset();
        hasDispatched_ = false;
        lastDispatchMs_ = 0.0;
    }

    WindowedSlideDecision request(const WindowedSlideRequest& req, double nowMs) noexcept {
        if (!std::isfinite(nowMs)) nowMs = 0.0;
        if (hasPending_) {
            pending_.anchorLine = req.anchorLine;
            pending_.fromDrag = req.fromDrag;
            pending_.fromOverscroll = pending_.fromOverscroll || req.fromOverscroll;
            pending_.outOfBounds = pending_.outOfBounds || req.outOfBounds;
        } else {
            pending_ = req;
            hasPending_ = true;
        }

        if (inFlight_) {
            return {};
        }

        const double throttleMs = (pending_.outOfBounds || pending_.fromDrag || pending_.fromOverscroll)
            ? kUrgentThrottleMs
            : kNearEdgeThrottleMs;
        const double elapsedMs = hasDispatched_ ? (nowMs - lastDispatchMs_) : throttleMs;
        if (!hasDispatched_ || elapsedMs >= throttleMs) {
            timerArmed_ = false;
            timerDeadlineMs_ = 0.0;
            return {WindowedSlideAction::DispatchNow, 0u};
        }

        const double desiredDeadlineMs = lastDispatchMs_ + throttleMs;
        const double remainMs = std::max(10.0, desiredDeadlineMs - nowMs);
        if (!timerArmed_ || desiredDeadlineMs + 2.0 < timerDeadlineMs_) {
            timerArmed_ = true;
            timerDeadlineMs_ = desiredDeadlineMs;
            return {WindowedSlideAction::ArmTimer, static_cast<unsigned>(std::ceil(remainMs))};
        }
        return {};
    }

    bool consumePendingForDispatch(double nowMs, WindowedSlideRequest& outReq) noexcept {
        if (!hasPending_) return false;
        outReq = pending_;
        hasPending_ = false;
        pending_ = {};
        timerArmed_ = false;
        timerDeadlineMs_ = 0.0;
        markDispatched(nowMs);
        return true;
    }

    bool onTimerFired(double nowMs, WindowedSlideRequest& outReq) noexcept {
        timerArmed_ = false;
        timerDeadlineMs_ = 0.0;
        if (inFlight_ || !hasPending_) return false;
        return consumePendingForDispatch(nowMs, outReq);
    }

    void markDispatched(double nowMs) noexcept {
        inFlight_ = true;
        hasDispatched_ = true;
        lastDispatchMs_ = std::isfinite(nowMs) ? nowMs : 0.0;
        timerArmed_ = false;
        timerDeadlineMs_ = 0.0;
    }

    WindowedSlideDecision onParseCompleted(double nowMs, bool stillNeedsRecenter) noexcept {
        if (!std::isfinite(nowMs)) nowMs = 0.0;
        inFlight_ = false;
        if (!stillNeedsRecenter || !hasPending_) {
            hasPending_ = false;
            pending_ = {};
            timerArmed_ = false;
            timerDeadlineMs_ = 0.0;
            return {};
        }

        const double throttleMs = (pending_.outOfBounds || pending_.fromDrag || pending_.fromOverscroll)
            ? kUrgentThrottleMs
            : kNearEdgeThrottleMs;
        const double elapsedMs = hasDispatched_ ? (nowMs - lastDispatchMs_) : throttleMs;
        if (!hasDispatched_ || elapsedMs >= throttleMs) {
            timerArmed_ = false;
            timerDeadlineMs_ = 0.0;
            return {WindowedSlideAction::DispatchNow, 0u};
        }

        const double desiredDeadlineMs = lastDispatchMs_ + throttleMs;
        const double remainMs = std::max(10.0, desiredDeadlineMs - nowMs);
        timerArmed_ = true;
        timerDeadlineMs_ = desiredDeadlineMs;
        return {WindowedSlideAction::ArmTimer, static_cast<unsigned>(std::ceil(remainMs))};
    }

    bool hasPending() const noexcept { return hasPending_; }
    bool inFlight() const noexcept { return inFlight_; }
    bool timerArmed() const noexcept { return timerArmed_; }
    const WindowedSlideRequest& pendingRequest() const noexcept { return pending_; }
    void clearPending() noexcept {
        hasPending_ = false;
        pending_ = {};
        timerArmed_ = false;
        timerDeadlineMs_ = 0.0;
    }

private:
    bool inFlight_ = false;
    bool hasDispatched_ = false;
    double lastDispatchMs_ = 0.0;
    bool timerArmed_ = false;
    double timerDeadlineMs_ = 0.0;
    bool hasPending_ = false;
    WindowedSlideRequest pending_{};
};

enum class WindowedEditImpact {
    AfterWindow,
    BeforeWindow,
    OverlapsWindow,
};

// Classifies an editor modification relative to an active windowed preview slice [winStartLine, winEndLine).
// Leaves a 1-line boundary margin so adjacent paragraph/setext-heading edits are conservatively treated as overlapping.
inline constexpr WindowedEditImpact classifyWindowedEditImpact(
    int editStartLine,
    int linesAdded,
    int winStartLine,
    int winEndLine) noexcept {
    if (winEndLine <= winStartLine) return WindowedEditImpact::OverlapsWindow;
    const int deletedLines = (linesAdded < 0) ? -linesAdded : 0;
    const int editEndLineInclusive = editStartLine + deletedLines;
    if (editStartLine > winEndLine) {
        return WindowedEditImpact::AfterWindow;
    }
    if (winStartLine > 0 && editEndLineInclusive < winStartLine - 1) {
        return WindowedEditImpact::BeforeWindow;
    }
    return WindowedEditImpact::OverlapsWindow;
}

} // namespace moying
