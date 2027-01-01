// ============================================================================
// @file    src/pixel_draw.h
// @module  ui.pixel_draw
// @layer   UI
// @brief   Public GDI/GDI+ rendering primitives, reusable offscreen buffers, UI fonts, vector icons, and Material You controls.
// @deps    <windows.h>, apple_corners.h, theme.h, C++ STL
// @exports GraphicsSession, DoubleBuffer, CachedBuffer, ScopedClip, Icon, ButtonVariant, SegmentedItem, font/DPI helpers, shape/text/icon/control APIs
// @index
//   [SECTION:SESSION_AND_BUFFERS] GDI+ Session, Offscreen Buffers, and Scoped Clipping
//   [SECTION:ICONS_AND_TYPES] Vector Icon Identifiers and Control Option Types
//   [SECTION:FONTS_AND_DPI] UI Font Configuration and DPI Scaling Helpers
//   [SECTION:SHAPE_PRIMITIVES] Solid, Squircle, Circle, Tab, and Elevated Surface Primitives
//   [SECTION:ICONS_AND_TEXT] Vector Icon Rasterizer and Mixed-Script Text Drawing
//   [SECTION:MATERIAL_CONTROLS] Material You Buttons, FAB, Switch, Segmented Control, Swatch, and Snackbar
// @invariants
//   - A live GraphicsSession must outlive all GDI+ drawing calls and CachedBuffer instances.
//   - All drawing APIs take physical-pixel coordinates/RECTs and Win32 COLORREF (0x00BBGGRR) with separate BYTE alpha where supported.
//   - CachedBuffer in alphaAware mode stores 32bpp top-down premultiplied BGRA (PixelFormat32bppPARGB); opaque mode uses PixelFormat32bppRGB.
//   - Drawing functions bind automatically to the thread-local active CachedBuffer when passed its memDc; otherwise they create a transient GDI+ Graphics.
// ============================================================================

#pragma once
#include <windows.h>
#include <cstdint>
#include <string_view>
#include <vector>
#include "apple_corners.h"
#include "theme.h"

namespace moying::px {

// ----------------------------------------------------------------------------
// [SECTION:SESSION_AND_BUFFERS] GDI+ Session, Offscreen Buffers, and Scoped Clipping
// ----------------------------------------------------------------------------

// Process/thread-level RAII guard initializing GDI+ on construction and flushing cached CJK fonts before GdiplusShutdown.
class GraphicsSession {
public:
    GraphicsSession();
    ~GraphicsSession();
    GraphicsSession(const GraphicsSession&) = delete;
    GraphicsSession& operator=(const GraphicsSession&) = delete;

private:
    ULONG_PTR token_ = 0;
    bool initialized_ = false;
};

// Short-lived per-paint offscreen compatible bitmap that BitBlts rect back to targetDc on destruction.
// Sets viewport origin to (-rect.left, -rect.top) so callers paint in targetDc coordinates; falls back to targetDc if allocation fails.
class DoubleBuffer {
public:
    DoubleBuffer(HDC targetDc, const RECT& rect);
    ~DoubleBuffer();
    DoubleBuffer(const DoubleBuffer&) = delete;
    DoubleBuffer& operator=(const DoubleBuffer&) = delete;

    // Returns the offscreen memory DC, or targetDc if offscreen allocation failed.
    HDC dc() const { return memDc_ ? memDc_ : targetDc_; }

private:
    HDC targetDc_ = nullptr;
    HDC memDc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HBITMAP oldBitmap_ = nullptr;
    RECT rect_{};
};

// Reusable 32bpp top-down DIBSection + persistent GDI+ Bitmap/Graphics pair supporting both opaque and premultiplied-alpha rendering.
// Supports nested activation on the calling thread, sub-surface origin translation, SSE2 alpha compositing, and layered-window presentation.
class CachedBuffer {
public:
    CachedBuffer() = default;
    ~CachedBuffer();
    CachedBuffer(const CachedBuffer&) = delete;
    CachedBuffer& operator=(const CachedBuffer&) = delete;
    CachedBuffer(CachedBuffer&& other) noexcept;
    CachedBuffer& operator=(CachedBuffer&& other) noexcept;
    void swap(CachedBuffer& other) noexcept;

    // Ensures backing DIB capacity/format (quantized to 64px multiples), installs clip/origin on GDI and GDI+,
    // activates thread-local drawing context, and returns the buffer HDC (falls back to targetDc on alloc failure).
    HDC begin(HDC targetDc, int width, int height, const RECT& dirtyRect, bool alphaAware = false,
        HRGN updateRgn = nullptr, int originX = 0, int originY = 0, bool allowShrink = true);
    // Strict offscreen variant that returns nullptr instead of falling back to targetDc on allocation failure.
    HDC beginOffscreen(HDC targetDc, int width, int height, const RECT& dirtyRect, bool alphaAware = false,
        HRGN updateRgn = nullptr, int originX = 0, int originY = 0, bool allowShrink = true);
    // Shifts cached DIB scanlines vertically by -dy rows within [0, maxX) x [0, height) for scroll reuse.
    bool shiftVerticalRows(int dy, int maxX, int height);
    // Excludes logical-coordinate rect r from both GDI and GDI+ clips and disables direct CPU pixel fast paths.
    void excludeRect(const RECT& r);
    // Forces alpha bytes to 0xFF over logical-coordinate rect r in the 32bpp DIB (useful after GDI draws that zero alpha).
    void makeRectOpaque(const RECT& r);
    // Deactivates thread-local context, resets transforms, and flushes queued GDI operations.
    void finish();
    // Composites [0, 0, srcW, srcH) onto destDc at (offsetX, offsetY) clipped to [0, 0, destW, destH) with global opacity.
    void compositeOnto(HDC destDc, int destW, int destH, int offsetX, int offsetY,
        int srcW, int srcH, BYTE opacity) const;
    // Composites buffer sub-rect onto destDc clipped to clipDest; uses SSE2 direct DIB blending when targeting another active CachedBuffer.
    void compositeSubRectOnto(HDC destDc, const RECT& clipDest, int destX, int destY,
        int srcX, int srcY, int srcW, int srcH, BYTE opacity) const;
    // Draws src[0..srcW, 0..srcH) scaled into this buffer's active GDI+ surface using high-quality bilinear filtering.
    void drawScaledFrom(const CachedBuffer& src, int srcW, int srcH,
        float dstX, float dstY, float dstW, float dstH);
    // Performs an opaque SRCCOPY BitBlt of buffer-local [srcX, srcY, w, h) onto destDc; returns false if empty/out of bounds.
    bool blitSubRectTo(HDC destDc, int destX, int destY, int srcX, int srcY, int w, int h) const;
    // Returns type-erased Gdiplus::Bitmap* wrapping bits_ (nullptr until allocated).
    void* gdipBitmap() const { return gdipBitmap_; }
    // Calls finish() and submits premultiplied BGRA surface to a WS_EX_LAYERED hwnd via UpdateLayeredWindow(ULW_ALPHA).
    bool presentLayered(HWND hwnd, POINT screenPos, SIZE size, BYTE opacity = 255);
    // Writes an invisible alpha=1 hit-test mask over `rects` in the backing 32bpp BGRA DIB:
    // when clearFirst=true, clears [0..width)x[0..height) to transparent (alpha=0) first so only
    // `rects` receive hit-testing; when clearFirst=false, upgrades alpha==0 pixels inside `rects` to alpha=1.
    void writeAlphaHitMask(int width, int height, const RECT* rects, size_t count, bool clearFirst);
    // Calls finish() and BitBlts dirtyRect to targetDc; forceOpaqueTopRow sets y=0 alpha=0xFF to avoid DWM top-edge transparency glitches.
    void present(HDC targetDc, const RECT& dirtyRect, bool forceOpaqueTopRow = false);
    // Deactivates context and frees all GDI and GDI+ backing objects.
    void reset();
    // True when a valid memory DC and backing DIBSection are allocated.
    bool hasContent() const { return memDc_ != nullptr && bitmap_ != nullptr; }
    // Read-only access to the top-down 32bpp BGRA backing DIB memory (valid after finish()).
    const void* bits() const noexcept { return bits_; }
    int strideBytes() const noexcept { return capW_ * 4; }
    int capacityWidth() const noexcept { return capW_; }
    int capacityHeight() const noexcept { return capH_; }
    // True when unclipped direct CPU pixel writes to bits_ are currently valid.
    bool canDirectPixelWrite() const { return bits_ != nullptr && fastPixelDirect_; }
    // Zeroes BGRA pixels in r intersected with activeDirtyRect_ directly in DIB memory.
    void clearTransparentFast(const RECT& r);
    // Converts contrasting grayscale/ClearType text scratch pixels into premultiplied colored glyphs directly onto bits_.
    void blendTextScratch(const RECT& dstRect, int srcW, int srcH, const uint32_t* srcPixels,
        int srcStride, COLORREF color, BYTE alpha, bool darkText, uint32_t bgFill);
    // Tracks pending GDI writes on memDc_ so GDI+ or direct CPU DIB reads/writes flush beforehand.
    void markGdiDirty() { gdiDirty_ = true; }
    void flushGdiIfNeeded();

private:
    friend class ScopedBufferOrigin;
    HDC beginImpl(HDC targetDc, int width, int height, const RECT& dirtyRect, bool alphaAware,
        HRGN updateRgn, int originX, int originY, bool allowFallback, bool allowShrink);
    void deactivateContext();

    HDC memDc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HBITMAP oldBitmap_ = nullptr;
    void* bits_ = nullptr;                // Top-down 32bpp BGRA DIB pixel memory owned by bitmap_.
    void* gdipBitmap_ = nullptr;          // Owned Gdiplus::Bitmap* aliasing bits_ (type-erased from header).
    void* gdipGraphics_ = nullptr;        // Owned Gdiplus::Graphics* targeting gdipBitmap_.
    int capW_ = 0;                        // Allocated DIB width in physical px (64px quantized).
    int capH_ = 0;                        // Allocated DIB height in physical px (64px quantized).
    int originX_ = 0;                     // Logical-to-buffer X translation set by begin().
    int originY_ = 0;                     // Logical-to-buffer Y translation set by begin().
    bool alphaAware_ = false;             // True for PixelFormat32bppPARGB; false for PixelFormat32bppRGB.
    bool fastPixelDirect_ = false;        // True while direct DIB pixel writes match active GDI/GDI+ clip.
    bool gdiDirty_ = false;               // True when GDI calls have written to memDc_ since last GdiFlush().
    RECT activeDirtyRect_{};              // Active dirty rect clamped in buffer-local pixel coordinates.
    HDC prevActiveDc_ = nullptr;          // Saved outer thread-local context for nested CachedBuffer::begin().
    void* prevActiveGraphics_ = nullptr;
    bool prevActiveAlphaAware_ = false;
    CachedBuffer* prevActiveBuffer_ = nullptr;
    bool savedPrevActive_ = false;
};

// RAII clip guard that intersects rect on both GDI HDC and the active thread-local Gdiplus::Graphics,
// disabling direct unclipped DIB writes for the duration of the scope.
class ScopedClip {
public:
    ScopedClip(HDC dc, const RECT& rect);
    ~ScopedClip();
    ScopedClip(const ScopedClip&) = delete;
    ScopedClip& operator=(const ScopedClip&) = delete;

private:
    HDC dc_ = nullptr;
    int savedDc_ = 0;
    void* gdipGraphics_ = nullptr;        // Non-owning active Gdiplus::Graphics* when dc matched t_activeDc.
    unsigned int gdipState_ = 0;
};

// RAII logical origin shift synchronized across GDI HDC, Gdiplus::Graphics, and CachedBuffer direct DIB writes.
class ScopedBufferOrigin {
public:
    ScopedBufferOrigin(HDC dc, int dx, int dy);
    ~ScopedBufferOrigin();
    ScopedBufferOrigin(const ScopedBufferOrigin&) = delete;
    ScopedBufferOrigin& operator=(const ScopedBufferOrigin&) = delete;

private:
    HDC dc_ = nullptr;
    CachedBuffer* buf_ = nullptr;
    int dx_ = 0;
    int dy_ = 0;
    POINT prevOrg_{};
    bool shiftedGdi_ = false;
};

// ----------------------------------------------------------------------------
// [SECTION:ICONS_AND_TYPES] Vector Icon Identifiers and Control Option Types
// ----------------------------------------------------------------------------

// Built-in procedural vector glyphs drawn on a 24x24 virtual grid via drawIcon().
enum class Icon {
    None,
    Edit,
    Settings,
    Plus,
    FolderOpen,
    Save,
    SaveAs,
    ViewSplit,
    ViewEditor,
    ViewPreview,
    Heading1,
    Heading2,
    Bold,
    Italic,
    Code,
    Quote,
    List,
    Link,
    Hr,
    Check,
    Close,
    Minimize,
    Maximize,
    Restore,
    WrapText,
    SyncScroll,
    Palette,
    DarkMode,
    LightMode,
    TextSize,
    Info,
    Document,
    Minus,
    ChevronLeft,
    ChevronRight,
    ChevronDown,
    ChevronUp,
    MoreHoriz,
    Reset,
};

// Material 3 button emphasis roles controlling fill, foreground, and outline colors.
enum class ButtonVariant {
    Filled,
    Tonal,
    Outlined,
    Text,
    Danger,
};

// Descriptor for one option inside drawSegmentedControl(); Icon::None enables an animated checkmark on the active item.
struct SegmentedItem {
    std::wstring_view label;
    Icon icon = Icon::None;
};

// ----------------------------------------------------------------------------
// [SECTION:FONTS_AND_DPI] UI Font Configuration and DPI Scaling Helpers
// ----------------------------------------------------------------------------

// Cached OS default UI font family and BCP-47 locale name; call refreshSystemDefaultFont() after system theme/font changes.
const wchar_t* systemDefaultFontFamily();
const wchar_t* systemDefaultLocaleName();
void refreshSystemDefaultFont();
// Sets global CJK and Latin UI font families used by mixed-script text rendering; changing zhFamily flushes companion HFONTs.
void setGlobalUiFonts(std::wstring_view zhFamily, std::wstring_view enFamily);
const wchar_t* uiZhFontFamily();
const wchar_t* uiEnFontFamily();
const wchar_t* preferredUiFontFamily();
const wchar_t* preferredDisplayFontFamily();
const wchar_t* preferredMonoFontFamily();
// Creates a ClearType GDI font sized by character height (-pxHeight in physical px); caller owns and must DeleteObject.
HFONT createUiFont(int pxHeight, int weight, const wchar_t* family);

// Scales 96-DPI DIP values to physical pixels (clamping dpi >= 96); windowDpi falls back to system DPI when hwnd is null.
int dpiScale(int value, int dpi);
float dpiScaleF(float value, int dpi);
int windowDpi(HWND hwnd);
int scaleFor(HWND hwnd, int value);

// ----------------------------------------------------------------------------
// [SECTION:SHAPE_PRIMITIVES] Solid, Squircle, Circle, Tab, and Elevated Surface Primitives
// ----------------------------------------------------------------------------

// Clears r to transparent (0,0,0,0) when dc is the active alphaAware CachedBuffer; no-op on opaque DCs.
void clearTransparent(HDC dc, const RECT& r);
// Fills r with opaque color (preserves 0xFF alpha on alphaAware CachedBuffers via GDI+ SourceCopy; uses fast GDI otherwise).
void fillSolid(HDC dc, const RECT& r, COLORREF color);
// Fills r with explicit 0xFF alpha via a 1x1 32bpp DIB StretchBlt without GDI+; returns false on allocation/blit failure.
bool fillSolidOpaque(HDC dc, const RECT& r, COLORREF color);
// Fills r with translucent COLORREF + alpha (0..255) without edge anti-aliasing.
void fillSolidAlpha(HDC dc, const RECT& r, COLORREF color, BYTE alpha);
// Fills an Apple continuous-corner squircle inside r (radius in physical px).
void fillRoundRect(HDC dc, const RECT& r, float radius, COLORREF fill);
void fillRoundRectAlpha(HDC dc, const RECT& r, float radius, COLORREF fill, BYTE fillAlpha);
// Fills a continuous-corner squircle with independent per-corner radii (TL, TR, BR, BL in physical px).
void fillRoundRectRadii(HDC dc, const RECT& r, float rTL, float rTR, float rBR, float rBL,
    COLORREF fill, BYTE fillAlpha = 255);
void fillRoundRectRadiiF(HDC dc, float x, float y, float w, float h,
    float rTL, float rTR, float rBR, float rBL, COLORREF fill, BYTE fillAlpha = 255);
// Strokes and/or fills an inset-adjusted continuous-corner squircle so strokeWidth stays within r.
void strokeRoundRect(HDC dc, const RECT& r, float radius, COLORREF stroke, float strokeWidth = 1.0f);
void fillStrokeRoundRect(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF stroke, float strokeWidth = 1.0f);
void fillStrokeRoundRectAlpha(HDC dc, const RECT& r, float radius, COLORREF fill, BYTE fillAlpha,
    COLORREF stroke, BYTE strokeAlpha, float strokeWidth = 1.0f);
// Draws anti-aliased filled or stroked circles centered at (cx, cy) with radius in physical px.
void fillCircle(HDC dc, float cx, float cy, float radius, COLORREF fill);
void fillCircleAlpha(HDC dc, float cx, float cy, float radius, COLORREF fill, BYTE fillAlpha);
void strokeCircle(HDC dc, float cx, float cy, float radius, COLORREF stroke, float strokeWidth = 1.5f);

// Draws a browser-style tab silhouette with continuous top corners, concave flared bottom feet,
// optional bottomOverlapPx bridge covering the tab-bar seam, and a matching rim stroke.
void drawBrowserTab(HDC dc, const RECT& r, float topRadius, float footRadius,
    COLORREF fill, COLORREF stroke, BYTE strokeAlpha, float strokeWidth = 1.0f,
    float bottomOverlapPx = 0.0f, BYTE fillAlpha = 255);

// Draws an elevated squircle card with subtle contact shadow, fast interior fill decomposition, and 1px outline.
void drawCard(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF outline, bool dark);

// Draws a multi-layer shadowed floating popover/menu surface scaled for dpi.
void drawFloatingSurface(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF outline, bool dark, int dpi);

// Releases thread-local alpha-text scratch DIB and cached CJK companion HFONTs to reclaim idle memory.
void trimScratchBuffers();

// ----------------------------------------------------------------------------
// [SECTION:ICONS_AND_TEXT] Vector Icon Rasterizer and Mixed-Script Text Drawing
// ----------------------------------------------------------------------------

// Renders vector icon centered in bounds; strokeWidth is specified in 24px icon-grid units and scaled with bounds.
void drawIcon(HDC dc, const RECT& bounds, Icon icon, COLORREF color, float strokeWidth = 1.75f, BYTE alpha = 255);
// Floating-point icon rasterizer that avoids integer RECT rounding during animation and optical centering.
void drawIconF(HDC dc, float x, float y, float w, float h, Icon icon, COLORREF color, float strokeWidth = 1.75f, BYTE alpha = 255);

// Draws UTF-16 text with optional CJK/Latin mixed-script font splitting and Win32 DrawText format flags.
// Automatically routes through an alpha-preserving luminance scratch buffer when alpha < 255 or on alphaAware CachedBuffers.
void drawText(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, HFONT font,
    UINT format = DT_SINGLELINE | DT_VCENTER | DT_LEFT, bool useUiMixedFonts = true);
void drawTextAlpha(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, BYTE alpha, HFONT font,
    UINT format = DT_SINGLELINE | DT_VCENTER | DT_LEFT, bool useUiMixedFonts = true);
// Rasterizes horizontal text, rotates it 90 degrees clockwise, and alpha-blends it into r.
void drawTextRotated90CWAlpha(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, BYTE alpha, HFONT font,
    UINT format = DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX, bool useUiMixedFonts = true);
// Measures single-line width or max glyph height (physical px) across mixed-script runs.
int measureTextWidth(HDC dc, std::wstring_view text, HFONT font, bool useUiMixedFonts = true);
int measureTextHeight(HDC dc, std::wstring_view text, HFONT font, bool useUiMixedFonts = true);
// Shared width for a button group: max(minWidth, text+pad) across non-empty labels, clamped to availableWidth.
int computeUniformButtonWidth(HDC dc, const std::vector<std::wstring_view>& labels, HFONT font,
    int dpi, int availableWidth, int gapPx, int minWidthDp = 82, int horizPadDp = 36);

// Optical layout of an optional leading icon plus label, compensating vector-icon transparent insets and glyph side bearings.
struct OpticalIconLabelLayout {
    float startX = 0.0f;
    float slotW = 0.0f;
    float iconCenterX = 0.0f;
    int textLeft = 0;
    int textRight = 0;
    bool needsEllipsis = false;
};

OpticalIconLabelLayout computeOpticalIconLabelLayout(
    HDC dc, const RECT& container, std::wstring_view label, HFONT font,
    Icon icon, float iconSize, float gap, float iconStrokeWidth,
    float iconWeight, int minEdgePadPx,
    int premeasuredTextW = -1, bool useUiMixedFonts = true);

// ----------------------------------------------------------------------------
// [SECTION:MATERIAL_CONTROLS] Material You Buttons, FAB, Switch, Segmented Control, Swatch, and Snackbar
// ----------------------------------------------------------------------------

// Draws a Material squircle button with optional leading icon, state-layer tint, and focus ring.
// cornerRadius < 0 selects the height-adaptive Apple button radius token.
void drawPillButton(HDC dc, const RECT& r, std::wstring_view label, Icon icon, ButtonVariant variant,
    bool hovered, bool pressed, bool focused, const MaterialPalette& p, HFONT font, int dpi,
    float cornerRadius = -1.0f);

// Draws a Material floating action button; passing cornerRadius >= 0 treats the FAB as island-embedded and omits drop shadow.
void drawFab(HDC dc, const RECT& r, Icon icon, bool hovered, bool pressed, const MaterialPalette& p, int dpi,
    float cornerRadius = -1.0f);

// Draws an animated Material toggle switch centered in r.
// Sentinels: animPos < -0.5 snaps to checked (0 or 1); stretchFactor < 0 falls back to pressed ? 1 : 0.
void drawSwitch(HDC dc, const RECT& r, bool checked, bool hovered, bool pressed, const MaterialPalette& p, int dpi,
    float animPos = -1.0f, float stretchFactor = -1.0f);

// Partitions bounds horizontally into count equal or proportionally weighted integer-pixel segment rectangles.
std::vector<RECT> computeSegmentRects(const RECT& bounds, size_t count);
std::vector<RECT> computeWeightedSegmentRects(const RECT& bounds, const std::vector<int>& weights);
// Draws a Material segmented control with sliding active thumb, fading dividers, and optional weighted widths.
// Sentinels: cornerRadius < 0 / insetPad < 0 use adaptive tokens; activePos < 0 snaps to activeIndex; prevActiveIndex < 0 disables fade-out checkmark.
void drawSegmentedControl(HDC dc, const RECT& bounds, const std::vector<SegmentedItem>& items,
    int activeIndex, int hoveredIndex, int pressedIndex, const MaterialPalette& p, HFONT font, int dpi,
    float cornerRadius = -1.0f, int insetPad = -1, float activePos = -1.0f, int prevActiveIndex = -1,
    const std::vector<int>* segmentWeights = nullptr);

// Draws a three-sector circular accent color swatch with hover/selection ring and centered check badge.
void drawPixelSwatch(HDC dc, const RECT& bounds, COLORREF topHalf, COLORREF bottomLeft, COLORREF bottomRight,
    bool selected, bool hovered, const MaterialPalette& p, int dpi);

// Draws an inverse-surface toast snackbar with drop shadow, leading check icon, and single-line message.
void drawSnackbar(HDC dc, const RECT& bounds, std::wstring_view message, const MaterialPalette& p, HFONT font, int dpi);

}
