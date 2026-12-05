#pragma once
// Pixel / Material You 抗锯齿 UI 绘制库：封装 GDI+ 离屏缓存、同心连续圆角控件、矢量图标与混排文字渲染。
#include <windows.h>
#include <cstdint>
#include <string_view>
#include <vector>
#include "apple_corners.h"
#include "theme.h"

namespace moying::px {

// RAII 管理 GDI+ 运行时会话及配套 CJK 字体缓存的生命周期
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

// 轻量级单帧双缓冲包装（用于模态弹窗/菜单等小窗口无闪烁绘制）
class DoubleBuffer {
public:
    DoubleBuffer(HDC targetDc, const RECT& rect);
    ~DoubleBuffer();
    DoubleBuffer(const DoubleBuffer&) = delete;
    DoubleBuffer& operator=(const DoubleBuffer&) = delete;

    HDC dc() const { return memDc_ ? memDc_ : targetDc_; }

private:
    HDC targetDc_ = nullptr;
    HDC memDc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HBITMAP oldBitmap_ = nullptr;
    RECT rect_{};
};

// 可复用 32bpp DIB 离屏画布：支持透明通道感知（Win11 Acrylic）、多矩形精确裁剪与页面切换快照合成
class CachedBuffer {
public:
    CachedBuffer() = default;
    ~CachedBuffer();
    CachedBuffer(const CachedBuffer&) = delete;
    CachedBuffer& operator=(const CachedBuffer&) = delete;

    HDC begin(HDC targetDc, int width, int height, const RECT& dirtyRect, bool alphaAware = false, HRGN updateRgn = nullptr);
    void excludeRect(const RECT& r);
    void makeRectOpaque(const RECT& r);
    void finish();
    void compositeOnto(HDC destDc, int destW, int destH, int offsetX, int offsetY,
        int srcW, int srcH, BYTE opacity) const;
    void compositeSubRectOnto(HDC destDc, const RECT& clipDest, int destX, int destY,
        int srcX, int srcY, int srcW, int srcH, BYTE opacity) const;
    void drawScaledFrom(const CachedBuffer& src, int srcW, int srcH,
        float dstX, float dstY, float dstW, float dstH);
    bool blitSubRectTo(HDC destDc, int destX, int destY, int srcX, int srcY, int w, int h) const;
    void applyGaussianBlur(int w, int h, float sigma, float vibrancy = 1.0f);
    void* gdipBitmap() const { return gdipBitmap_; }
    bool presentLayered(HWND hwnd, POINT screenPos, SIZE size, BYTE opacity = 255);
    void present(HDC targetDc, const RECT& dirtyRect, bool forceOpaqueTopRow = false);
    void reset();
    bool hasContent() const { return memDc_ != nullptr && bitmap_ != nullptr; }
    bool canDirectPixelWrite() const { return bits_ != nullptr && fastPixelDirect_; }
    void clearTransparentFast(const RECT& r);

private:
    void deactivateContext();

    HDC memDc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HBITMAP oldBitmap_ = nullptr;
    void* bits_ = nullptr;
    void* gdipBitmap_ = nullptr;
    void* gdipGraphics_ = nullptr;
    int capW_ = 0;
    int capH_ = 0;
    bool alphaAware_ = false;
    bool fastPixelDirect_ = false;
    RECT activeDirtyRect_{};
    HDC prevActiveDc_ = nullptr;
    void* prevActiveGraphics_ = nullptr;
    bool prevActiveAlphaAware_ = false;
    CachedBuffer* prevActiveBuffer_ = nullptr;
    bool savedPrevActive_ = false;
    std::vector<uint32_t> blurScratchA_;
    std::vector<uint32_t> blurScratchB_;
};

class ScopedClip {
public:
    ScopedClip(HDC dc, const RECT& rect);
    ~ScopedClip();
    ScopedClip(const ScopedClip&) = delete;
    ScopedClip& operator=(const ScopedClip&) = delete;

private:
    HDC dc_ = nullptr;
    int savedDc_ = 0;
    void* gdipGraphics_ = nullptr;
    unsigned int gdipState_ = 0;
};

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

enum class ButtonVariant {
    Filled,
    Tonal,
    Outlined,
    Text,
    Danger,
};

struct SegmentedItem {
    std::wstring_view label;
    Icon icon = Icon::None;
};

const wchar_t* systemDefaultFontFamily();
const wchar_t* systemDefaultLocaleName();
void refreshSystemDefaultFont();
void setGlobalUiFonts(std::wstring_view zhFamily, std::wstring_view enFamily);
const wchar_t* uiZhFontFamily();
const wchar_t* uiEnFontFamily();
const wchar_t* preferredUiFontFamily();
const wchar_t* preferredDisplayFontFamily();
const wchar_t* preferredMonoFontFamily();
HFONT createUiFont(int pxHeight, int weight, const wchar_t* family);

int dpiScale(int value, int dpi);
float dpiScaleF(float value, int dpi);
int windowDpi(HWND hwnd);
int scaleFor(HWND hwnd, int value);

void clearTransparent(HDC dc, const RECT& r);
void fillSolid(HDC dc, const RECT& r, COLORREF color);
void fillSolidAlpha(HDC dc, const RECT& r, COLORREF color, BYTE alpha);
void fillRoundRect(HDC dc, const RECT& r, float radius, COLORREF fill);
void fillRoundRectAlpha(HDC dc, const RECT& r, float radius, COLORREF fill, BYTE fillAlpha);
void fillRoundRectRadii(HDC dc, const RECT& r, float rTL, float rTR, float rBR, float rBL,
    COLORREF fill, BYTE fillAlpha = 255);
void fillRoundRectRadiiF(HDC dc, float x, float y, float w, float h,
    float rTL, float rTR, float rBR, float rBL, COLORREF fill, BYTE fillAlpha = 255);
void strokeRoundRect(HDC dc, const RECT& r, float radius, COLORREF stroke, float strokeWidth = 1.0f);
void fillStrokeRoundRect(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF stroke, float strokeWidth = 1.0f);
void fillStrokeRoundRectAlpha(HDC dc, const RECT& r, float radius, COLORREF fill, BYTE fillAlpha,
    COLORREF stroke, BYTE strokeAlpha, float strokeWidth = 1.0f);
void fillCircle(HDC dc, float cx, float cy, float radius, COLORREF fill);
void fillCircleAlpha(HDC dc, float cx, float cy, float radius, COLORREF fill, BYTE fillAlpha);
void strokeCircle(HDC dc, float cx, float cy, float radius, COLORREF stroke, float strokeWidth = 1.5f);

// Chrome / modern browser attached tab shape: Apple continuous squircle top corners + concave outward bottom feet.
// Pass bottomOverlapPx > 0 to bridge seamlessly over a workspace card's top rim below `r.bottom`.
void drawBrowserTab(HDC dc, const RECT& r, float topRadius, float footRadius,
    COLORREF fill, COLORREF stroke, BYTE strokeAlpha, float strokeWidth = 1.0f,
    float bottomOverlapPx = 0.0f, BYTE fillAlpha = 255);

// Apple Continuous-Corner Tonal Card with smooth squircle rim
void drawCard(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF outline, bool dark);

// Apple Elevated Floating Surface (multi-layer soft ambient shadow + continuous-corner card + crisp rim)
void drawFloatingSurface(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF outline, bool dark, int dpi);

// Apple Frosted Glass Floating Surface (soft shadow + anti-aliased Gaussian-blurred backdrop + glass tint & specular rim)
// glassMix: 0 = collapsed solid primary pill, 1 = full frosted glass island (smoothly interpolates shadow, sheen & bevel).
void drawFrostedGlassSurface(HDC dc, const RECT& r, float radius,
    const CachedBuffer* blurredBackdrop, float backdropOriginX, float backdropOriginY,
    COLORREF tintColor, BYTE tintAlpha, COLORREF outline, bool dark, int dpi,
    float glassMix = 1.0f, COLORREF shadowTint = RGB(15, 23, 42));

// Material Symbols Rounded vector icon rendered in anti-aliased GDI+
void drawIcon(HDC dc, const RECT& bounds, Icon icon, COLORREF color, float strokeWidth = 1.75f, BYTE alpha = 255);

// Crisp ClearType text rendering on double-buffered HDC
void drawText(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, HFONT font,
    UINT format = DT_SINGLELINE | DT_VCENTER | DT_LEFT, bool useUiMixedFonts = true);
void drawTextAlpha(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, BYTE alpha, HFONT font,
    UINT format = DT_SINGLELINE | DT_VCENTER | DT_LEFT, bool useUiMixedFonts = true);
int measureTextWidth(HDC dc, std::wstring_view text, HFONT font, bool useUiMixedFonts = true);
int measureTextHeight(HDC dc, std::wstring_view text, HFONT font, bool useUiMixedFonts = true);

// Classic macOS Continuous-Corner Push Button (pass cornerRadius >= 0 for explicit concentric radius)
void drawPillButton(HDC dc, const RECT& r, std::wstring_view label, Icon icon, ButtonVariant variant,
    bool hovered, bool pressed, bool focused, const MaterialPalette& p, HFONT font, int dpi,
    float cornerRadius = -1.0f);

// Apple Continuous Squircle FAB (pass cornerRadius >= 0 for explicit concentric radius inside a floating container)
void drawFab(HDC dc, const RECT& r, Icon icon, bool hovered, bool pressed, const MaterialPalette& p, int dpi,
    float cornerRadius = -1.0f);

// Apple Concentric Pill Switch (uniform concentric inset between track & thumb)
// Pass animPos in [0.0f, 1.0f] (or < -0.5f to snap to `checked`) and stretchFactor in [0.0f, 1.0f]
// (or < 0.0f to snap to `pressed`) for smooth spring gliding, press/kinetic elongation, and checkmark bloom.
void drawSwitch(HDC dc, const RECT& r, bool checked, bool hovered, bool pressed, const MaterialPalette& p, int dpi,
    float animPos = -1.0f, float stretchFactor = -1.0f);

// Apple Concentric Floating-Thumb Segmented Control (R_thumb = R_outer - pad)
// Pass activePos >= 0.0f to smoothly animate the floating thumb & checkmarks between segments.
// Pass optional segmentWeights (one positive weight per item) for content-fitted segment widths.
std::vector<RECT> computeSegmentRects(const RECT& bounds, size_t count);
std::vector<RECT> computeWeightedSegmentRects(const RECT& bounds, const std::vector<int>& weights);
void drawSegmentedControl(HDC dc, const RECT& bounds, const std::vector<SegmentedItem>& items,
    int activeIndex, int hoveredIndex, int pressedIndex, const MaterialPalette& p, HFONT font, int dpi,
    float cornerRadius = -1.0f, int insetPad = -1, float activePos = -1.0f, int prevActiveIndex = -1,
    const std::vector<int>* segmentWeights = nullptr);

// Android Pixel Wallpaper & Style 3-segment circular color swatch
void drawPixelSwatch(HDC dc, const RECT& bounds, COLORREF topHalf, COLORREF bottomLeft, COLORREF bottomRight,
    bool selected, bool hovered, const MaterialPalette& p, int dpi);

// Inverse-Surface Floating Snackbar (continuous corners)
void drawSnackbar(HDC dc, const RECT& bounds, std::wstring_view message, const MaterialPalette& p, HFONT font, int dpi);

} // namespace moying::px
