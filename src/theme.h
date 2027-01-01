// ============================================================================
// @file    src/theme.h
// @module  core.theme
// @layer   Core
// @brief   Theme/UI enums, split-workspace layout helpers, Material 3 palette model, and settings persistence API.
// @deps    fonts.h, Win32 (<windows.h> for COLORREF), STL (<algorithm>, <array>, <cstddef>, <string>).
// @exports Mode enums, WorkspaceInsets, PaneScrollGutterLayout, layout helpers, AccentPreset, AppSettings,
//          MaterialPalette, system probe helpers, color utilities, buildMaterialPalette, loadSettings/saveSettings.
// @index
//   [SECTION:MODE_ENUMS] Persisted Appearance, Language & Workspace Mode Enums
//   [SECTION:LAYOUT_GEOMETRY] Pure Split-Ratio, Workspace-Inset & Scroll-Gutter Math
//   [SECTION:SETTINGS_AND_PALETTE] Accent Presets, AppSettings & MaterialPalette Models
//   [SECTION:THEME_API] System Probes, Color Utilities, Palette Builders & Settings I/O
// @invariants
//   - All colors use Win32 COLORREF (0x00BBGGRR, opaque RGB).
//   - Enum integer values are persisted directly as REG_DWORD in HKCU; never renumber existing enumerators.
//   - Split ratios are clamped to [0.20, 0.80]; fontSizePt is clamped to [10, 20] pt.
// ============================================================================

#pragma once
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include "fonts.h"

namespace moying {

// ----------------------------------------------------------------------------
// [SECTION:MODE_ENUMS] Persisted Appearance, Language & Workspace Mode Enums
// ----------------------------------------------------------------------------

// User-selected theme preference (integer values persisted as REG_DWORD "ThemeMode").
enum class ThemeMode : int {
    System = 0,
    Light = 1,
    Dark = 2,
};

// User-selected UI language preference (integer values persisted as REG_DWORD "LanguageMode").
enum class LanguageMode : int {
    System = 0,
    Chinese = 1,
    English = 2,
};

// Resolved runtime UI language after evaluating LanguageMode::System against Windows UI locale.
enum class UiLanguage : int {
    Chinese = 0,
    English = 1,
};

// Active workspace pane configuration (integer values persisted as REG_DWORD "ViewMode").
enum class ViewMode : int {
    Split = 0,
    Editor = 1,
    Preview = 2,
};

// Which side hosts the preview pane in Split view (persisted as REG_DWORD "PreviewPosition").
enum class PreviewPosition : int {
    Left = 0,
    Right = 1,
};

// Edge where the navigation rail is docked (persisted as REG_DWORD "RailPosition").
enum class RailPosition : int {
    Left = 0,
    Right = 1,
    Bottom = 2,
};

// Window backdrop material on Windows 11 22H2+ (persisted as REG_DWORD "BackdropMaterial").
enum class BackdropMaterial : int {
    Solid = 0,
    Mica = 1,
    Acrylic = 2,
};

// ----------------------------------------------------------------------------
// [SECTION:LAYOUT_GEOMETRY] Pure Split-Ratio, Workspace-Inset & Scroll-Gutter Math
// ----------------------------------------------------------------------------

// Outer margins around the editor/preview workspace (same pixel or DIP unit as caller inputs).
struct WorkspaceInsets {
    int left = 0;
    int right = 0;
    int bottom = 0;
};

// Assigns `railGutter` to the edge occupied by the navigation rail and `panelGap` to the other two edges.
inline constexpr WorkspaceInsets computeWorkspaceInsets(RailPosition railPos, int panelGap, int railGutter) {
    return WorkspaceInsets{
        (railPos == RailPosition::Left) ? railGutter : panelGap,
        (railPos == RailPosition::Right) ? railGutter : panelGap,
        (railPos == RailPosition::Bottom) ? railGutter : panelGap,
    };
}

// Clamped client-space coordinates for the floating navigation rail pill and its shadow-padded overlay surface.
struct RailAnchorPlacement {
    int cardLeft = 0;      // Expanded pill left in host client px, strictly clamped inside [0, clientW].
    int cardTop = 0;       // Expanded pill top in host client px, strictly clamped inside [topBarH, clientH].
    int overlayX = 0;      // Shadow-padded overlay origin X in host client px (cardLeft - shadowL).
    int overlayY = 0;      // Shadow-padded overlay origin Y in host client px (cardTop - shadowT).
};

// Computes host-client coordinates for the floating navigation rail anchored to Bottom, Left, or Right,
// clamping the expanded pill strictly inside the host window client bounds [0, clientW] x [topBarH, clientH]
// so Windows Snap/tiling or narrow/short window sizes never detach or push the rail outside the main window.
inline constexpr RailAnchorPlacement computeRailAnchorPlacement(
    RailPosition railPos,
    int clientW,
    int clientH,
    int topBarH,
    int gap,
    int sidePad,
    int bottomPad,
    int expandedW,
    int expandedH,
    int shadowL,
    int shadowT) {
    const int safeW = (clientW > 0) ? clientW : 0;
    const int safeH = (clientH > 0) ? clientH : 0;
    const int safeTop = (topBarH > 0) ? ((topBarH < safeH) ? topBarH : safeH) : 0;
    const int safeExpW = (expandedW > 0) ? expandedW : 0;
    const int safeExpH = (expandedH > 0) ? expandedH : 0;
    const int maxLeft = (safeW > safeExpW) ? (safeW - safeExpW) : 0;
    const int maxTop = (safeH - safeExpH > safeTop) ? (safeH - safeExpH) : safeTop;

    int cardLeft = 0;
    int cardTop = safeTop;
    if (railPos == RailPosition::Bottom) {
        const int idealLeft = (safeW - safeExpW) / 2;
        const int idealTop = safeH - bottomPad - safeExpH;
        cardLeft = std::clamp(idealLeft, 0, maxLeft);
        cardTop = std::clamp(idealTop, safeTop, maxTop);
    } else {
        const int railBottomBound = (safeH - gap > safeTop + safeExpH) ? (safeH - gap) : (safeTop + safeExpH);
        const int centerY = safeTop + (railBottomBound - safeTop) / 2;
        const int idealTop = centerY - safeExpH / 2;
        cardTop = std::clamp(idealTop, safeTop, maxTop);
        if (railPos == RailPosition::Left) {
            cardLeft = std::clamp(sidePad, 0, maxLeft);
        } else {
            const int idealLeft = safeW - sidePad - safeExpW;
            cardLeft = std::clamp(idealLeft, 0, maxLeft);
        }
    }
    return RailAnchorPlacement{
        cardLeft,
        cardTop,
        cardLeft - shadowL,
        cardTop - shadowT,
    };
}

// Converts semantic preview width fraction (clamped to [0.20, 0.80]) into the physical left-pane ratio;
// forces an even 0.50 split when `limitLineWidth` is enabled.
inline constexpr double computeLeftPaneRatio(PreviewPosition previewPos, double previewRatio, bool limitLineWidth) {
    if (limitLineWidth) return 0.5;
    const double clamped = std::clamp(previewRatio, 0.20, 0.80);
    return (previewPos == PreviewPosition::Left) ? clamped : (1.0 - clamped);
}

// Inverse of computeLeftPaneRatio during split-divider drag, returning clamped preview ratio in [0.20, 0.80].
inline constexpr double previewRatioFromLeftPaneRatio(PreviewPosition previewPos, double leftPaneRatio) {
    const double clamped = std::clamp(leftPaneRatio, 0.20, 0.80);
    return (previewPos == PreviewPosition::Left) ? clamped : (1.0 - clamped);
}

// Overlay scrollbar track X-bounds [trackLeft, trackRight) and reserved right content padding in client px.
struct PaneScrollGutterLayout {
    int trackLeft = 0;
    int trackRight = 0;
    int contentRightPad = 0;
};

// Places a pane's overlay scrollbar inside `paneRight`, shifting it inward by `splitHitHalf` when adjacent
// to a draggable split seam so scrollbar drags do not collide with the splitter hit band.
inline constexpr PaneScrollGutterLayout computePaneScrollGutter(
    int paneRight, int scrollGutterW, int outerRightInset, int splitHitHalf, bool atSplitSeam, bool splitDraggable) {
    const int safeOuter = (outerRightInset > 0) ? outerRightInset : 1;
    const int trackW = (scrollGutterW - safeOuter > 1) ? (scrollGutterW - safeOuter) : 1;
    const int rightMargin = (atSplitSeam && splitDraggable && splitHitHalf > safeOuter) ? splitHitHalf : safeOuter;
    const int trackRight = paneRight - rightMargin;
    const int trackLeft = trackRight - trackW;
    return PaneScrollGutterLayout{trackLeft, trackRight, paneRight - trackLeft};
}

// Invariant: Win32 cannot atomically present resized sibling child HWNDs (Scintilla +
// Direct2D preview, whether software GDI or independent DXGI HWND SwapChains) alongside a
// GDI-painted parent frame unless a single DirectComposition visual tree owns both the
// parent chrome and child panes. Skipping parent-frame compositing during live split drag
// causes torn/broken splitter lines and black strips on both sides of the divider.
inline constexpr bool shouldUseSplitDragCompositing(
    ViewMode viewMode, bool limitLineWidth, bool previewGpuSwapChain, bool editorGpuSwapChain,
    bool parentOwnsDirectCompositionTree = false) {
    (void)previewGpuSwapChain;
    (void)editorGpuSwapChain;
    if (viewMode != ViewMode::Split || limitLineWidth) return false;
    return !parentOwnsDirectCompositionTree;
}

// ----------------------------------------------------------------------------
// [SECTION:SETTINGS_AND_PALETTE] Accent Presets, AppSettings & MaterialPalette Models
// ----------------------------------------------------------------------------

// Theme accent seed preset with localized names and tri-tone preview swatch COLORREFs.
struct AccentPreset {
    const wchar_t* name; // Default Chinese display label.
    const wchar_t* nameEn; // English display label.
    COLORREF seed; // Fallback seed for index 0 (System); authoritative seed for indices 1..6.
    COLORREF swatchTop;
    COLORREF swatchBottomLeft;
    COLORREF swatchBottomRight;
};

inline constexpr size_t kAccentPresetCount = 7;
// Target maximum readable prose column width in 96-DPI DIPs when AppSettings::limitLineWidth is true.
inline constexpr int kReadableLineWidthDp = 740;

// Persisted user preferences stored under HKCU\Software\Edit Markdown.
struct AppSettings {
    bool wordWrap = true;
    bool syncScroll = true;
    bool limitLineWidth = true;
    bool syntaxBarExpanded = true;
    bool railExpanded = true;
    ThemeMode themeMode = ThemeMode::System;
    BackdropMaterial backdropMaterial = BackdropMaterial::Acrylic;
    LanguageMode languageMode = LanguageMode::System;
    int accentIndex = 0; // 0 = follow Windows DWM accent; 1..(kAccentPresetCount-1) = static preset.
    ViewMode viewMode = ViewMode::Split;
    PreviewPosition previewPosition = PreviewPosition::Left;
    RailPosition railPosition = RailPosition::Bottom;
    int fontSizePt = 12; // Valid persisted range: [10, 20] pt.
    int splitPercent = 50; // Semantic preview width percentage in [20, 80].
    FontConfig fonts{};
};

// Resolved Material 3 tonal roles, chrome surfaces, editor tokens, and Markdown syntax colors (all COLORREF).
struct MaterialPalette {
    bool dark = false;
    COLORREF seed = RGB(26, 115, 232);

    COLORREF primary = 0;
    COLORREF onPrimary = 0;
    COLORREF primaryContainer = 0;
    COLORREF onPrimaryContainer = 0;

    COLORREF secondary = 0;
    COLORREF onSecondary = 0;
    COLORREF secondaryContainer = 0;
    COLORREF onSecondaryContainer = 0;

    COLORREF tertiary = 0;
    COLORREF onTertiary = 0;
    COLORREF tertiaryContainer = 0;
    COLORREF onTertiaryContainer = 0;

    COLORREF surface = 0;
    COLORREF surfaceContainerLowest = 0;
    COLORREF surfaceContainerLow = 0;
    COLORREF surfaceContainer = 0;
    COLORREF surfaceContainerHigh = 0;
    COLORREF surfaceContainerHighest = 0;

    COLORREF onSurface = 0;
    COLORREF onSurfaceVariant = 0;
    COLORREF outline = 0;
    COLORREF outlineVariant = 0;

    COLORREF inverseSurface = 0;
    COLORREF inverseOnSurface = 0;
    COLORREF inversePrimary = 0;

    COLORREF error = 0;
    COLORREF onError = 0;
    COLORREF errorContainer = 0;
    COLORREF onErrorContainer = 0;

    COLORREF canvasBg = 0;
    COLORREF cardBg = 0;
    COLORREF railBg = 0;
    COLORREF toolbarBg = 0;
    COLORREF tabBarBg = 0;
    COLORREF tabActiveBg = 0;
    COLORREF tabHoverBg = 0;
    COLORREF tabButtonBg = 0;
    COLORREF gutterBg = 0;
    COLORREF gutterText = 0;
    COLORREF caretLine = 0;
    COLORREF selectionBg = 0;

    COLORREF syntaxHeading = 0;
    COLORREF syntaxMarker = 0;
    COLORREF syntaxLink = 0;
    COLORREF syntaxCode = 0;
    COLORREF syntaxQuote = 0;
    COLORREF syntaxFence = 0;
    COLORREF codeSurface = 0;
};

// ----------------------------------------------------------------------------
// [SECTION:THEME_API] System Probes, Color Utilities, Palette Builders & Settings I/O
// ----------------------------------------------------------------------------

// Returns the immutable table of built-in accent presets (index 0 represents System DWM accent).
const std::array<AccentPreset, kAccentPresetCount>& accentPresets();

// Returns the localized display label for `preset`, falling back to `preset.name` if English is missing.
const wchar_t* accentPresetName(const AccentPreset& preset, UiLanguage lang);

// Returns true when the given Windows version/build supports native Win11 22H2+
// DWMWA_SYSTEMBACKDROP_TYPE (Build 22621 or newer).
inline constexpr bool isSystemBackdropBuild(DWORD major, DWORD minor, DWORD buildNumber) {
    return (major > 10) || (major == 10 && minor > 0) || (major == 10 && buildNumber >= 22621);
}

// Probes ntdll!RtlGetVersion and returns true when running on Windows 11 22H2+ (Build >= 22621).
bool isWindows11SystemBackdropSupported();

// Reads HKCU DWM AccentColor (stripping alpha); falls back to RGB(26, 115, 232) if missing or black/white.
COLORREF readSystemAccent();

// Reads HKCU Personalize\AppsUseLightTheme; returns true for dark mode, defaulting to false (light) on error.
bool readSystemDarkMode();

// Detects Chinese vs English from GetUserDefaultUILanguage with BCP-47 locale prefix ("zh") fallback.
UiLanguage readSystemLanguage();

// Resolves explicit LanguageMode or delegates LanguageMode::System to readSystemLanguage().
UiLanguage resolveUiLanguage(LanguageMode mode);

// Queries the Windows UI message font (SPI_GETNONCLIENTMETRICS / DEFAULT_GUI_FONT), resolves up to two
// FontSubstitutes hops, and falls back to "Segoe UI".
std::wstring readSystemDefaultFontFamily();

// Queries GetUserDefaultLocaleName as a BCP-47 tag, falling back to "en-US".
std::wstring readSystemDefaultLocaleName();

// Linearly blends `overlay` over `base` in sRGB channel space with `alpha` clamped to [0, 1].
COLORREF blendColor(COLORREF base, COLORREF overlay, float alpha);

// Returns dark ink RGB(26, 28, 30) or white RGB(255, 255, 255) based on Rec. 601 perceived luma (> 0.58).
COLORREF contrastTextOn(COLORREF bg);

// Generates a full light or dark MaterialPalette from `seed` via OKLCH tonal mapping and gamut clamping.
MaterialPalette buildMaterialPalette(COLORREF seed, bool dark);

// Resolves effective dark mode and seed color from `settings` and delegates to buildMaterialPalette().
MaterialPalette buildPaletteForSettings(const AppSettings& settings);

// Loads settings from HKCU\Software\Edit Markdown (auto-migrating once from legacy HKCU\Software\Moying)
// and clamps all loaded enums and numeric fields to valid ranges.
AppSettings loadSettings();

// Persists `settings` to HKCU\Software\Edit Markdown; silently no-ops if registry key creation fails.
void saveSettings(const AppSettings& settings);

}
