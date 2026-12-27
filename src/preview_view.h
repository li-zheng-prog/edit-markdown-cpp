// ============================================================================
// @file    src/preview_view.h
// @module  render.preview_view
// @layer   Render
// @brief   Direct2D/DirectWrite Markdown preview Win32 control and PDF export API.
// @deps    theme.h, Win32 (windows.h), STL
// @exports ParsedMarkdownDoc, parseMarkdownDocument, MarkdownPreview,
//          PdfExportOptions, exportMarkdownToPdf
// @invariants
//   - All Markdown inputs are UTF-8 (std::string_view); paths/titles are UTF-16 (std::wstring).
//   - Scroll and viewport metrics are in physical client pixels at the window's current DPI.
//   - MarkdownPreview owns a Win32 child HWND and must be used on the UI thread;
//     parseMarkdownDocument is stateless and safe to call off the UI thread.
//   - baseFontPt is clamped to [9, 22] pt; exportMarkdownToPdf writes atomically via a
//     .pdf.tmp sibling and falls back from Direct2D Print Control to a 192-DPI PDF 1.4 writer.
// ============================================================================

#pragma once
#include <windows.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include "theme.h"

namespace moying {

// Move-only opaque handle to a pre-parsed Markdown AST produced off-thread for setParsedMarkdown.
struct ParsedMarkdownDoc {
    struct Data;
    std::unique_ptr<Data> data;
    ParsedMarkdownDoc();
    ~ParsedMarkdownDoc();
    ParsedMarkdownDoc(ParsedMarkdownDoc&&) noexcept;
    ParsedMarkdownDoc& operator=(ParsedMarkdownDoc&&) noexcept;
    ParsedMarkdownDoc(const ParsedMarkdownDoc&) = delete;
    ParsedMarkdownDoc& operator=(const ParsedMarkdownDoc&) = delete;
    // Releases the owned parsed AST; safe to call repeatedly.
    void reset() noexcept;
    // Returns true when this handle holds a parsed document payload.
    explicit operator bool() const noexcept { return static_cast<bool>(data); }
};

// Stateless UTF-8 Markdown parser; englishUi selects localized fallback labels (e.g. image alt, root title).
ParsedMarkdownDoc parseMarkdownDocument(std::string_view utf8, bool englishUi = false);

// Software Direct2D/DirectWrite child window rendering Markdown, math, tables, mindmaps, and flowcharts.
class MarkdownPreview {
public:
    MarkdownPreview();
    ~MarkdownPreview();
    MarkdownPreview(const MarkdownPreview&) = delete;
    MarkdownPreview& operator=(const MarkdownPreview&) = delete;

    // Registers the preview window class once and creates the WS_CHILD control; baseFontPt is clamped to [9, 22].
    bool create(HWND parent, HINSTANCE instance, int controlId, const MaterialPalette& palette, int baseFontPt,
        const ResolvedFonts& fonts = {}, bool englishUi = false, bool limitLineWidth = true);
    // Batch-applies initial fonts, locale, line-width cap, and UTF-8 Markdown with a single deferred layout sync.
    void configureInitial(const ResolvedFonts& fonts, bool englishUi, bool limitLineWidth, std::string_view utf8);
    // Returns the owned Win32 child HWND, or nullptr before create() or after WM_NCDESTROY.
    HWND hwnd() const;

    // Parses and displays UTF-8 Markdown; no-ops if content hash/length match the current document.
    void setMarkdown(std::string_view utf8);
    // Applies a pre-parsed AST alongside its UTF-8 source for hash/provider tracking, consuming parsed.
    void setParsedMarkdown(std::string_view utf8, ParsedMarkdownDoc&& parsed);
    // Registers a zero-copy UTF-8 source provider; drops the internal UTF-8 fallback copy when hash/size match.
    void setSourceProvider(std::function<std::string_view()> provider);
    // Switches between normal rendering and a solid theme-colored placeholder, freeing layout caches when true.
    void setLoadingPlaceholder(bool loading);
    // Updates the Material palette and Win32 dark scroll theme, invalidating cached effects and blocks.
    void setTheme(const MaterialPalette& palette);
    // Forces alpha = 0xFF on the 32-bit DIB backbuffer during window paints for DWM/layered compositing.
    void setRequireOpaqueAlpha(bool require);
    // Switches localized UI chrome and re-parses the active document to refresh localized AST strings.
    void setEnglishUi(bool english);
    // Toggles centering content within kReadableLineWidthDp (740 DIP) vs full viewport width; triggers reflow only.
    void setLimitLineWidth(bool limit);
    // Updates base font size in points (clamped to [9, 22]), clearing format/effect pools and rebuilding blocks.
    void setFontSizePt(int pt);
    // Updates English, CJK, and monospace font families, clearing pooled TextFormats and rebuilding blocks.
    void setFonts(const ResolvedFonts& fonts);
    // Called on user-driven vertical scroll changes; suppressed during programmatic setScrollRatio/resetScroll.
    void setScrollCallback(std::function<void()> cb);
    // Called immediately on direct user vertical scroll input (wheel, keys, scrollbar, edge-select)
    // before smooth-scroll animation steps so the host can transfer scroll-sync leadership cleanly.
    void setUserScrollInputCallback(std::function<void()> cb);
    // Called when user vertical scroll input attempts to scroll past [0, maxScrollPx()] (deltaPx < 0 at top, > 0 at bottom),
    // allowing windowed large-document hosts to slide past a truncated slice boundary even when clamped at an edge.
    void setOverscrollCallback(std::function<void(double deltaPx)> cb);
    // Called when scroll metrics (range/page/pos) change or on wheel activity; userActivity distinguishes input.
    void setScrollMetricsCallback(std::function<void(bool userActivity)> cb);
    // Called with a 0-based Markdown source line index when the user clicks a mindmap or flowchart node.
    void setSourceLineCallback(std::function<void(int)> cb);
    // Called when the user clicks a safe relative Markdown link (e.g. ./other.md or docs/a.md#sec).
    void setRelativeLinkCallback(std::function<void(std::wstring_view path, std::wstring_view fragment)> cb);
    // Scrolls the preview to the heading matching a GitHub-style `#anchor` slug; returns true if found.
    bool scrollToHeadingAnchor(std::wstring_view anchor, bool animate = true);

    // Returns normalized vertical scroll progress in [0.0, 1.0], or 0.0 when content fits without scrolling.
    double scrollRatio() const;
    // Current vertical scroll offset in physical client pixels (>= 0).
    float scrollYPx() const;
    // Maximum vertical scroll offset in physical pixels: max(0, contentHeightPx - viewportHeightPx).
    float maxScrollPx() const;
    // Total laid-out document height in physical pixels (at least viewportHeightPx).
    float contentHeightPx() const;
    // Current client viewport height in physical pixels (minimum 1.0f).
    float viewportHeightPx() const;
    // Scrolls to normalized ratio in [0.0, 1.0]; animates with exponential decay when animate is true and visible.
    void setScrollRatio(double ratio, bool animate = false);
    // Maps a 0-based fractional source line to the preview scroll Y (px) using layout anchors and tail blending.
    float scrollYForSourceLine(double docLine, double edMaxTopDocLine) const;
    // Maps a preview scroll Y (px) back to a 0-based fractional source line using layout anchors and tail blending.
    double sourceLineForScrollY(float yPx, double edMaxTopDocLine) const;
    // Scrolls directly to yPx (physical pixels), clearing savedScrollRatio without firing scrollCallback.
    void setScrollYPx(float yPx, bool animate = false);
    // Returns remaining smooth-scroll distance (target - current) in physical pixels, or 0 if idle.
    double remainingSmoothScrollDeltaPx() const;
    // Repositions to yPx (suppressing callbacks) and continues active smooth-scroll momentum by remainingDeltaPx.
    void continueSmoothScrollAt(float yPx, double remainingDeltaPx);
    // Immediately stops any active smooth-scroll animation without firing scrollCallback.
    void cancelSmoothScroll();
    // Cancels any active smooth scroll animation and jumps immediately to scrollYPx = 0 without firing scrollCallback.
    void resetScroll();

    // Invalidates DPI-dependent caches (refresh interval, format/geometry/effect pools) and rebuilds at new DPI.
    void onDpiChanged();
    // Frees the DIB backbuffer and optionally discards D2D target/brushes and document layout/AST caches.
    void releaseTransientBuffers(bool releaseDeviceTarget = false, bool releaseDocCaches = false);

    // Fast-path BitBlt from the cached DIB backbuffer when size, scroll offset, and dirty flags match; false otherwise.
    bool blitBackbuffer(HDC destDc, int destX, int destY, int srcX, int srcY, int w, int h) const;
    // Blits from a valid matching backbuffer or renders freshly into destDc (width x height physical px).
    bool renderToDc(HDC destDc, int destX, int destY, int width, int height, bool ensureOpaqueAlpha = true);

    // Monotonic counter incremented on each committed WM_PAINT frame (0 before first paint).
    uint64_t committedPaintSeq() const;
    // Returns true if the last committed WM_PAINT frame matches width x height physical pixels.
    bool hasCommittedFrameForSize(int width, int height) const;

    // Switches between continuous interactive width-resize mode (viewport-priority incremental reflow,
    // bypassing the tile cache) and settled mode (chunked background backfill of offscreen blocks).
    void setInteractiveResize(bool active);
    // Returns true when the D3D11/DXGI hardware SwapChain rendering path is active.
    bool isHardwareActive() const;

    // Registers an external VSync frame wake callback; disables the internal Win32 SetTimer loop.
    void setFrameWakeCallback(std::function<void()> cb);
    // Returns true while smooth scrolling or other per-frame animation work is active.
    bool hasActiveFrameWork() const;
    // Advances per-frame smooth scrolling using nowQpc without calling synchronous UpdateWindow().
    bool stepFrame(LONGLONG nowQpc);
    // Flushes any pending dirty region to the screen immediately (called during VSync present phase).
    void presentIfDirty();
    // Pre-resizes and presents the hardware DXGI SwapChain at the current client size while hidden
    // so revealing the child HWND never exposes a stale or black SwapChain buffer.
    bool prepareForReveal();
    // Consumes and returns the accumulated reflow duration (ms) since the last query (for --profile-frames).
    double consumeReflowMs();

private:
    struct Impl;
    friend struct PdfExportHelper;
    std::unique_ptr<Impl> impl_;
};

// Settings for light-mode A4 PDF export via exportMarkdownToPdf.
struct PdfExportOptions {
    std::wstring outputPath;                 // Destination .pdf file path (UTF-16); must be non-empty.
    std::wstring documentTitle;              // Print job title; defaults to "Edit Markdown" when empty.
    COLORREF accentSeed = RGB(26, 115, 232); // Seed color used to derive the light-mode Material palette.
    int baseFontPt = 12;                     // Body font size in points, clamped to [9, 22].
    ResolvedFonts fonts{};                   // Resolved English, CJK, and monospace font families.
    bool englishUi = false;                  // Controls localized error messages and diagram UI strings.
};

// Renders UTF-8 Markdown to an A4 light-mode PDF atomically via a .pdf.tmp sibling.
// Tries Direct2D vector print (Microsoft Print to PDF) first, then falls back to a 192-DPI WIC JPEG PDF 1.4 writer.
bool exportMarkdownToPdf(std::string_view utf8, const PdfExportOptions& options, std::wstring& errorOut);

}
