// ============================================================================
// @file    src/app.h
// @module  app.main
// @layer   App
// @brief   Declares Application, the top-level Win32 window controller, UI layout/animation state, tab/Scintilla document manager, and settings/overlay host.
// @deps    Win32/DWM/Scintilla, document.h, hotkeys.h, markdown.h, pixel_draw.h, preview_view.h, single_instance.h, tab_bar.h, theme.h
// @exports moying::Application
// @index
//   [SECTION:PUBLIC_API] Application lifecycle entry points
//   [SECTION:INTERNAL_TYPES] Tab, settings, font-preview, hit-test, and runtime guard types
//   [SECTION:STATE_HANDLES_AND_RESOURCES] Window handles, Scintilla direct access, fonts, and icons
//   [SECTION:STATE_TABS_AND_SETTINGS] Tab collection, active settings, palette, and layout flags
//   [SECTION:STATE_STARTUP_AND_WORKERS] Deferred startup workers, profiling, and paint buffers
//   [SECTION:STATE_RAIL_AND_SYNTAX_BAR] Floating navigation rail and collapsible syntax toolbar state
//   [SECTION:STATE_TOPBAR_AND_WORKSPACE] Top tab strip, workspace cards, scrollbars, and drag state
//   [SECTION:STATE_ANIMATIONS] Spring-damper animations and offscreen transition snapshot buffers
//   [SECTION:STATE_SETTINGS_AND_OVERLAYS] Settings page geometry, overlays, tooltips, and IPC queue
//   [SECTION:WIN32_WNDPROCS] Static window procedures and instance message dispatchers
//   [SECTION:METHODS_CREATION_AND_LAYOUT] Control creation, DPI metrics, rail/workspace layout, and painting
//   [SECTION:METHODS_OVERLAYS_AND_SCROLLBARS] Popovers, tooltips, and workspace overlay scrollbars
//   [SECTION:METHODS_TABS] Tab lifecycle, Scintilla document binding, and tab-strip animations
//   [SECTION:METHODS_SETTINGS_AND_STARTUP] Settings UI, DWM backdrop, async startup workers, and pane reveal
//   [SECTION:METHODS_THEME_EDITOR_AND_COMMANDS] Theme/editor sync, command dispatch, and spring/transition helpers
//   [SECTION:METHODS_IO_AND_MARKDOWN_EDITING] File I/O, PDF export, Markdown formatting, and scroll sync
// @invariants
//   - All Win32 HWND manipulation, Scintilla calls, and UI state mutations run exclusively on the UI thread; background threads only post WM_APP+ notifications and exchange data under mutexes.
//   - Scintilla editor buffers and caret/anchor positions use UTF-8 byte offsets; Win32 file paths and UI labels use UTF-16 std::wstring.
//   - Cached RECT/layout coordinates are stored in physical client pixels (or overlay-local pixels for layered popups) for the current window DPI.
//   - Each TabState owns one Scintilla reference-counted document handle (sciDoc); releasing tabs must release sciDoc before window teardown.
// ============================================================================

#pragma once
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#include "document.h"
#include "hotkeys.h"
#include "large_doc.h"
#include "markdown.h"
#include "pixel_draw.h"
#include "preview_view.h"
#include "single_instance.h"
#include "spring_value.h"
#include "tab_bar.h"
#include "theme.h"
#include "vsync_clock.h"

namespace moying {

struct FontPreviewSurface;
struct RailOverlayVisual;
struct SplitDragOverlay;

// ----------------------------------------------------------------------------
// [SECTION:PUBLIC_API] Application lifecycle entry points
// ----------------------------------------------------------------------------

// Top-level Win32 application controller owning the borderless main window,
// Scintilla editor, Direct2D Markdown preview, floating navigation rail,
// tabbed document set, settings page, and single-instance IPC integration.
class Application {
public:
    // Constructs the controller, loads persisted settings/palette/fast fonts,
    // and optionally records QPC timestamps for startup profiling.
    explicit Application(
        HINSTANCE instance,
        bool profileStartup = false,
        LONGLONG entryQpc = 0,
        LONGLONG argsQpc = 0,
        bool profileFrames = false);
    // Signals background workers to stop, joins all threads, flushes startup
    // profile logs if pending, and frees GDI fonts/icons and scratch buffers.
    ~Application();
    // Creates and reveals the main window, releases startupLock once the window
    // can receive WM_COPYDATA, and runs the Win32 message loop until exit.
    int run(int show, const std::vector<std::wstring>& initialFiles = {}, SingleInstanceLock startupLock = {});

private:
    // ----------------------------------------------------------------------------
    // [SECTION:INTERNAL_TYPES] Tab, settings, font-preview, hit-test, and runtime guard types
    // ----------------------------------------------------------------------------

    // Per-tab document ownership, Scintilla doc handle, saved viewport state,
    // and spring-animation kinematics for the top tab strip.
    struct TabState {
        uint64_t id = 0;                 // Monotonic session-unique tab identifier.
        std::wstring path;               // Canonical UTF-16 disk path; empty for untitled tabs.
        std::wstring untitledName;       // Localized fallback title (e.g., Untitled.md).
        Document document;               // UTF-8 text mirror (emptied when backed by sciDoc to save RAM).
        intptr_t sciDoc = 0;             // Refcounted Scintilla document pointer (0 if unbound).
        bool dirty = false;              // True when Scintilla savepoint differs from disk/initial state.
        bool savepointInvalid = false;   // True when restored from a dirty snapshot so Ctrl+Z to initial state cannot clear dirty.
        bool reusablePlaceholder = false; // Untouched initial blank tab eligible for silent reuse on open.
        bool needsRestyle = false;       // True when tab's sciDoc lacks up-to-date syntax style bytes.
        intptr_t caretPos = 0;           // Saved Scintilla caret offset in UTF-8 bytes.
        intptr_t anchorPos = 0;          // Saved Scintilla selection anchor offset in UTF-8 bytes.
        int editorScrollPx = 0;          // Saved vertical pixel scroll offset in Scintilla.
        double editorTopDocLine = 0.0;   // Saved fractional 0-based top source line for wrap-invariant restore.
        bool hasSavedTopDocLine = false; // True when editorTopDocLine holds a valid snapshot.
        int editorXOffset = 0;           // Saved horizontal pixel scroll offset in Scintilla.
        double previewScrollRatio = 0.0; // Saved normalized [0.0, 1.0] scroll ratio in MarkdownPreview.
        double previewTopDocLine = 0.0;  // Saved 0-based global source line in windowed large-doc preview.
        bool hasSavedPreviewTopDocLine = false;
        size_t approxBytes = 0;          // Last known UTF-8 byte length for large-doc close compaction.
        bool largeFileNotified = false;  // True once large-file protection toast was shown for this tab.
        std::wstring cachedLabel;        // Disambiguated display label built by buildTabDisplayLabels().
        int cachedDpi = 0;               // DPI at which cachedLabelW was measured (0 = stale).
        int cachedLabelW = 0;            // Measured label width in physical pixels.
        double animScale = 1.0;          // Open spring progress in [0.0, 1.0].
        double animScaleVel = 0.0;
        double animWidth = -1.0;         // Animated physical width in px; < 0 sentinel means uninitialized.
        double animWidthVel = 0.0;
    };

    // Transient ghost slot kept alive while a closed tab shrinks smoothly out of the tab strip.
    struct ClosingTabAnim {
        uint64_t beforeTabId = 0;        // Tab ID immediately to the right of this ghost (0 = trailing end).
        std::wstring label;
        bool wasActive = false;
        bool dirty = false;
        double startWidth = 0.0;         // Physical width in px when closing started.
        double animScale = 1.0;          // Collapse spring progress from 1.0 down to 0.0.
        double animVel = 0.0;
        RECT rect{};
        RECT closeRect{};
    };

    // Action tile inside the tab-bar dropdown quick-actions grid.
    struct DropdownTileItem {
        UINT id = 0;
        RECT rect{};
        px::Icon icon = px::Icon::None;
        bool primaryTone = false;
    };

    // Snapshot pushed onto the undo-close stack (Ctrl+Shift+T) when a tab is closed.
    struct ClosedTabRecord {
        std::wstring path;               // Non-empty tabs reload from disk if unmodified on close.
        std::wstring untitledName;
        Document document;               // Populated only for untitled or dirty tabs (capped to 4 MiB total).
        bool dirty = false;              // True if tab had unsaved edits when closed.
        bool hasSnapshot = false;        // True if document.utf8 holds a valid unsaved snapshot (even if empty).
        intptr_t caretPos = 0;
        intptr_t anchorPos = 0;
        int editorScrollPx = 0;
        double editorTopDocLine = 0.0;
        bool hasSavedTopDocLine = false;
        int editorXOffset = 0;
        double previewScrollRatio = 0.0;
    };

    // Filter tabs displayed in the Settings -> Shortcuts subpage.
    enum class HotkeyFilter : int {
        FileAndTabs = 0,
        ViewAndApp = 1,
        Editing = 2,
        Formatting = 3,
        Customized = 4,
        Conflicts = 5,
    };

    // Single segmented filter chip in the Shortcuts subpage.
    struct HotkeyFilterChip {
        HotkeyFilter filter = HotkeyFilter::FileAndTabs;
        UINT id = 0;
        std::wstring label;
        RECT rect{};
    };

    // Category heading shown when viewing cross-category Customized/Conflicts hotkey lists.
    struct HotkeyGroupHeader {
        HotkeyCategory category = HotkeyCategory::FileAndTabs;
        RECT rect{};
    };

    // Computed row and interactive button rects (settings-client px) for one hotkey binding.
    struct HotkeyRowLayout {
        HotkeyAction action = HotkeyAction::None;
        RECT rowRect{};
        RECT keycapRect{};
        RECT clearRect{};
        RECT resetRect{};
        RECT resolveRect{};
        bool hasConflict = false;
        bool isCustomized = false;
        std::wstring conflictText;
    };

    // Computed row metadata and rect for one font choice in Settings -> Font.
    struct FontListRowLayout {
        std::wstring familyName;         // Empty string selects System Default.
        std::wstring displayName;
        std::wstring subLabel;
        bool isOpenTypeMath = false;
        bool isDedicatedCode = false;
        bool selected = false;
        UINT id = 0;
        RECT rowRect{};
    };

    // Generic clickable control metadata in client physical pixels.
    struct HitItem {
        UINT id = 0;
        RECT rect{};
        std::wstring_view label;
        px::Icon icon = px::Icon::None;
        px::ButtonVariant variant = px::ButtonVariant::Text;
        int group = 0;                   // Group 1 = syntax bar, group 2 = window caption controls.
    };

    // RAII lifetime guard registering Scintilla classes on startup and lazily initializing STA COM.
    struct RuntimeGuard {
        explicit RuntimeGuard(HINSTANCE instance);
        ~RuntimeGuard();
        RuntimeGuard(const RuntimeGuard&) = delete;
        RuntimeGuard& operator=(const RuntimeGuard&) = delete;
        void ensureCom();
        bool comInitialized = false;
        bool scintillaRegistered = false;
    };

    // Direct Scintilla message dispatch signature bypassing Win32 SendMessageW overhead.
    using SciDirectFn = intptr_t (*)(intptr_t, unsigned int, uintptr_t, intptr_t);

    // ----------------------------------------------------------------------------
    // [SECTION:STATE_HANDLES_AND_RESOURCES] Window handles, Scintilla direct access, fonts, and icons
    // ----------------------------------------------------------------------------

    RuntimeGuard runtime_;
    px::GraphicsSession graphics_;
    HINSTANCE instance_;

    HWND window_ = nullptr;              // Main borderless top-level frame.
    HWND editor_ = nullptr;              // Child Scintilla control.
    SciDirectFn sciFn_ = nullptr;        // Cached SCI_GETDIRECTFUNCTION pointer.
    intptr_t sciPtr_ = 0;                // Cached SCI_GETDIRECTPOINTER context.
    HWND preview_ = nullptr;             // Child MarkdownPreview HWND (nullptr if preview init failed).
    MarkdownPreview previewView_;
    HWND settingsPage_ = nullptr;        // Lazily created child page hosting Settings UI.
    HWND toast_ = nullptr;               // Lazily created non-activating popup toast banner.
    HWND fontPopover_ = nullptr;         // Lazily created compact +/- font-size popup.
    HWND tabDropdown_ = nullptr;         // Lazily created layered quick-actions/view/font dropdown.
    HWND railOverlay_ = nullptr;         // In-window child hit-target (and layered fallback) for floating Edit/Settings pill.
    std::unique_ptr<RailOverlayVisual> railVisual_;
    HWND tooltip_ = nullptr;             // Lazily created non-activating click-through hover tooltip.
    bool settingsClassReg_ = false;
    bool toastClassReg_ = false;
    bool fontPopoverClassReg_ = false;
    bool tabDropdownClassReg_ = false;
    bool tooltipClassReg_ = false;

    HFONT displayFont_ = nullptr;
    HFONT titleFont_ = nullptr;
    HFONT uiFont_ = nullptr;
    HFONT uiMediumFont_ = nullptr;
    HFONT uiMediumBoldFont_ = nullptr;
    HFONT uiSmallFont_ = nullptr;
    HFONT uiSmallBoldFont_ = nullptr;
    HFONT uiCaptionFont_ = nullptr;
    HFONT uiMicroFont_ = nullptr;
    int fontDpi_ = 0;

    HICON iconLarge_ = nullptr;
    HICON iconSmall_ = nullptr;
    UINT loadedIconDpi_ = 0;
    mutable UINT cachedAnimIntervalMs_ = 0; // Cached display refresh interval in ms (clamped 4..16 ms); 0 = recompute.

    VsyncClock vsyncClock_;
    HMONITOR lastVsyncMon_ = nullptr;
    bool inVsyncStep_ = false;
    bool editorSmoothActive_ = false;
    bool needSyncEditorFromPreview_ = false;
    bool needSyncPreviewFromEditor_ = false;
    bool needWindowedPreviewCheckFromPreview_ = false;
    bool tabDragDirty_ = false;
    bool scrollbarDragPending_ = false;
    int scrollbarDragPaneId_ = -1;
    double scrollbarDragRatio_ = 0.0;
    bool settingsScrollDragPending_ = false;
    int settingsScrollDragTargetY_ = 0;

    // ----------------------------------------------------------------------------
    // [SECTION:STATE_TABS_AND_SETTINGS] Tab collection, active settings, palette, and layout flags
    // ----------------------------------------------------------------------------

    std::vector<TabState> tabs_;
    std::deque<ClosedTabRecord> closedTabs_;
    int activeTab_ = 0;
    uint64_t nextTabId_ = 1;

    AppSettings settings_;
    ResolvedFonts resolvedFonts_;
    MaterialPalette palette_;
    MaterialPalette sysAccentPreview_{};
    bool sysAccentPreviewValid_ = false;
    HotkeyManager hotkeys_;
    std::wstring hotkeysPath_;
    ViewMode lastEditViewMode_ = ViewMode::Split; // Restored when toggling out of Reading (Preview) mode.

    bool settingsPageVisible_ = false;
    bool initializing_ = false;          // Suppresses Scintilla SCN_MODIFIED / dirty notifications during programmatic loads.
    bool initialLayoutDone_ = false;
    int lastLayoutClientW_ = 0;
    int lastLayoutClientH_ = 0;
    bool previewPendingSync_ = false;
    bool restylePending_ = false;
    bool marginUpdatePosted_ = false;
    double lastPreviewRebuildMs_ = 0.0;  // Measured preview parse+layout cost used for adaptive typing debounce.
    bool themeRefreshPosted_ = false;
    bool exportingPdf_ = false;          // Guards against re-entrant dialogs or WM_CLOSE during PDF export.
    bool syncingScroll_ = false;         // Re-entrancy guard breaking editor <-> preview scroll feedback loops.
    int lastProgrammaticEditorScrollPx_ = -1; // Echo-suppression guard for programmatic SCI_SETVSCROLLPIXELPOS.
    int scrollSyncLeaderPane_ = -1;      // ScrollPane ordinal (-1 None, 0 Editor, 1 Preview) owning active scroll gesture.
    LONGLONG scrollSyncLeaderQpc_ = 0;   // QPC timestamp of last user scroll input on scrollSyncLeaderPane_.
    bool forwardingWheel_ = false;
    bool acrylicBackdrop_ = false;       // True when Win11 DWM system backdrop (Mica/Acrylic) + extended glass are active.
    bool forceOpaqueBackdropPaint_ = false; // True during Solid <-> Glass pre-paint to emit opaque alpha=0xFF pixels.
    bool backdropSupported_ = false;
    bool backdropApplied_ = false;
    bool appliedDwmInit_ = false;
    bool appliedDwmDark_ = false;
    bool appliedDwmAcrylic_ = false;
    BackdropMaterial appliedDwmMaterial_ = BackdropMaterial::Solid;
    bool inSizeMove_ = false;
    bool wasMinimized_ = false;
    double splitRatio_ = 0.5;            // Logical preview/editor split ratio in [0.20, 0.80].

    // ----------------------------------------------------------------------------
    // [SECTION:STATE_STARTUP_AND_WORKERS] Deferred startup workers, profiling, and paint buffers
    // ----------------------------------------------------------------------------

    bool startupCreateFailed_ = false;
    std::wstring startupErrorMessage_;
    bool previewUnavailable_ = false;
    bool previewUnavailableNotified_ = false;
    DWORD previewInitErrorCode_ = 0;
    bool inStartupShowWindow_ = false;
    bool paneRevealPending_ = false;     // Defers showing raw child panes until verified first paint completes.
    bool editorRevealDone_ = false;
    bool previewRevealDone_ = false;
    int paneRevealRetries_ = 0;

    // Async monitor auto-hide taskbar query cache so WM_NCCALCSIZE never blocks on SHAppBarMessage.
    HMONITOR autoHideMon_ = nullptr;
    UINT autoHideEdgesMask_ = 0;
    bool autoHideQueryInFlight_ = false;
    uint64_t autoHideQueryGen_ = 0;
    std::atomic<bool> shutdownRequested_{false};
    std::thread autoHideThread_;

    // Background font availability verification for non-default user font overrides.
    std::mutex fontVerifyMutex_;
    std::optional<ResolvedFonts> pendingVerifiedFonts_;
    uint64_t fontVerifyGen_ = 0;
    std::thread fontVerifyThread_;

    // Result packet produced by startupWorkerThread_ for each CLI-supplied file.
    struct StartupFileLoadResult {
        uint64_t requestId = 0;
        std::wstring rawPath;
        std::wstring canonicalPath;
        Document doc;
        ParsedMarkdownDoc parsed;
        std::vector<unsigned char> styles;
        bool ok = false;
        std::wstring error;
    };
    std::vector<std::wstring> pendingStartupFiles_;
    std::mutex startupIoMutex_;
    std::deque<StartupFileLoadResult> completedStartupFiles_;
    std::string pendingHotkeysJson_;
    bool hasPendingHotkeysJson_ = false;
    bool hotkeysUserModified_ = false;   // Prevents late async hotkeys.json load from clobbering user edits.
    bool startupFilesAllDone_ = false;
    std::thread startupWorkerThread_;
    uint64_t pendingStartupPreviewTabId_ = 0;
    size_t pendingStartupPreviewLen_ = 0;
    uint64_t pendingStartupPreviewHash_ = 0;
    ParsedMarkdownDoc pendingStartupPreviewDoc_;
    bool themeRefreshForceFull_ = false;

    // QPC timestamps and loaded-module bitmask collected when --profile-startup is passed.
    struct StartupProfileData {
        bool enabled = false;
        LONGLONG freq = 0;
        LONGLONG tEntry = 0;
        LONGLONG tArgs = 0;
        LONGLONG tCtor = 0;
        LONGLONG tCreateWnd = 0;
        LONGLONG tFirstPaint = 0;
        LONGLONG tUncloak = 0;
        LONGLONG tMsgLoop = 0;
        LONGLONG tDeferredDone = 0;
        size_t initialFileCount = 0;
        bool backdropExpected = false;
        bool backdropDone = false;
        bool deferredDone = false;
        bool logged = false;
        uint32_t modsAtMsgLoop = 0;
    } startupProfile_;

    // Frame timing telemetry collected when --profile-frames is passed.
    struct FrameProfileData {
        bool enabled = false;
        LONGLONG freq = 0;
        LONGLONG lastFrameQpc = 0;
        bool expectIdleGap = true;
        uint64_t totalFrames = 0;
        uint64_t continuousFrames = 0;
        uint64_t droppedFrames = 0;
        double monitorHzSum = 0.0;
        double sumDeltaMs = 0.0;
        double maxDeltaMs = 0.0;
        double sumStepMs = 0.0;
        double maxStepMs = 0.0;
        double sumReflowMs = 0.0;
        double maxReflowMs = 0.0;
        double sumPreviewRenderMs = 0.0;
        double maxPreviewRenderMs = 0.0;
        double sumEditorRenderMs = 0.0;
        double maxEditorRenderMs = 0.0;
        double sumMainChromeMs = 0.0;
        double maxMainChromeMs = 0.0;
        std::vector<double> deltasMs;
        std::vector<double> stepSamplesMs;
        std::vector<double> reflowSamplesMs;
        std::vector<double> previewSamplesMs;
        std::vector<double> editorSamplesMs;
        std::vector<double> chromeSamplesMs;
        bool logged = false;
    } frameProfile_;

    // Persistent 32-bpp DIB used to force alpha=0xFF on Scintilla's GDI non-client HScroll bar under Acrylic.
    HDC editorNcMemDc_ = nullptr;
    HBITMAP editorNcDib_ = nullptr;
    HBITMAP editorNcOldBmp_ = nullptr;
    uint32_t* editorNcBits_ = nullptr;
    int editorNcW_ = 0;
    int editorNcH_ = 0;

    // Aggressiveness tier for trimMemory() (background inactivity vs window minimized).
    enum class TrimLevel {
        Idle,
        Minimized,
    };

    bool editorSubclassInstalled_ = false;
    bool editorCacheTrimmed_ = false;
    bool wsScrollHoldPending_ = false;
    bool tabLabelsDirty_ = true;
    int lastTabLabelsDpi_ = 0;
    uint64_t editorPaintSeq_ = 0;
    int editorLastPaintW_ = 0;
    int editorLastPaintH_ = 0;

    px::CachedBuffer mainBuffer_;
    px::CachedBuffer mainLocalDirtyBuf_;
    px::CachedBuffer settingsBuffer_;
    int settingsBufW_ = 0;
    int settingsBufH_ = 0;
    int settingsBufScrollY_ = 0;
    bool settingsBufClean_ = false;
    bool settingsBufContentValid_ = false;

    RECT lastEditorRect_{};
    RECT lastPreviewRect_{};
    RECT lastSettingsRect_{};

    // ----------------------------------------------------------------------------
    // [SECTION:STATE_RAIL_AND_SYNTAX_BAR] Floating navigation rail and collapsible syntax toolbar state
    // ----------------------------------------------------------------------------

    bool railExpanded_ = false;
    bool railOverlayShown_ = false;
    bool railHovered_ = false;
    double railExpandAnimPos_ = 0.0;
    double railExpandAnimTarget_ = 0.0;
    double railExpandAnimVel_ = 0.0;
    bool railExpandAnimActive_ = false;
    LONGLONG railExpandAnimLastQpc_ = 0;
    int railOverlayHoverId_ = 0;
    int railOverlayPressId_ = 0;
    int railOverlayW_ = 0;
    int railOverlayH_ = 0;
    int railOverlayShadowL_ = 0;
    int railOverlayShadowT_ = 0;
    int railOverlayShadowR_ = 0;
    int railOverlayShadowB_ = 0;
    POINT railOverlayClientPos_{};       // Overlay top-left in main-window client coordinates.
    RECT railCollapsedRect_{};           // Overlay-local rects for collapsed handle, expanded pill, and hit bridge.
    RECT railExpandedRect_{};
    RECT railHitZoneRect_{};
    RECT railCurCardRect_{};
    px::CachedBuffer railOverlayBuf_;
    // Equality key capturing every visual input to renderRailOverlay() to skip redundant repaints.
    struct RailOverlayRenderKey {
        int width = 0;
        int height = 0;
        int dpi = 0;
        bool dark = false;
        COLORREF primary = 0;
        COLORREF cardBg = 0;
        COLORREF toolbarBg = 0;
        COLORREF primaryContainer = 0;
        RailPosition railPosition = RailPosition::Bottom;
        bool railHovered = false;
        double expandPos = -1.0;
        double navPos = -1.0;
        bool navAnimActive = false;
        int hoverId = 0;
        int pressId = 0;
        bool settingsPageVisible = false;
        bool englishUi = false;
        bool valid = false;

        bool operator==(const RailOverlayRenderKey& o) const {
            return valid == o.valid && width == o.width && height == o.height && dpi == o.dpi &&
                   dark == o.dark && primary == o.primary && cardBg == o.cardBg &&
                   toolbarBg == o.toolbarBg && primaryContainer == o.primaryContainer &&
                   railPosition == o.railPosition &&
                   railHovered == o.railHovered && expandPos == o.expandPos &&
                   navPos == o.navPos && navAnimActive == o.navAnimActive &&
                   hoverId == o.hoverId && pressId == o.pressId &&
                   settingsPageVisible == o.settingsPageVisible && englishUi == o.englishUi;
        }
    };
    RailOverlayRenderKey railOverlayRenderKey_{};
    RailOverlayRenderKey buildRailOverlayRenderKey(int dpi) const;
    int cachedRailLabelDpi_ = 0;
    bool cachedRailLabelEng_ = false;
    int cachedRailLabelW_ = 0;
    int cachedRailLabelCharW_ = 0;
    int cachedRailLabelLineH_ = 0;
    int cachedRailLabelLines_ = 2;
    RECT railRect_{};
    RECT railIslandRect_{};
    RECT railClipRect_{};
    std::vector<int> railDividerYs_;
    int railScrollY_ = 0;
    int railMaxScrollY_ = 0;
    int railContentH_ = 0;
    RECT fabRect_{};
    RECT fontBtnRect_{};
    RECT navEditRect_{};
    RECT navSettingsRect_{};
    RECT railToggleRect_{};

    bool syntaxBarExpanded_ = true;
    bool syntaxOverflowMenuOpen_ = false;
    int cachedSyntaxToggleDpi_ = 0;
    bool cachedSyntaxToggleEng_ = false;
    int cachedSyntaxToggleTextW_ = 0;
    double syntaxBarAnimPos_ = 1.0;
    double syntaxBarAnimTarget_ = 1.0;
    double syntaxBarAnimVel_ = 0.0;
    bool syntaxBarAnimActive_ = false;
    LONGLONG syntaxBarAnimLastQpc_ = 0;
    RECT syntaxHeaderRect_{};
    RECT syntaxToggleRect_{};
    RECT syntaxCollapsedToggleRect_{};
    RECT syntaxExpandedToggleRect_{};
    RECT syntaxExpandedStripRect_{};
    RECT syntaxOverflowRect_{};
    std::vector<int> syntaxGroupDividerXs_;
    std::vector<size_t> syntaxOverflowIndices_;
    std::vector<HitItem> syntaxHitItems_;

    // ----------------------------------------------------------------------------
    // [SECTION:STATE_TOPBAR_AND_WORKSPACE] Top tab strip, workspace cards, scrollbars, and drag state
    // ----------------------------------------------------------------------------

    RECT topBarRect_{};
    RECT tabBarBounds_{};
    RECT winMinRect_{};
    RECT winMaxRect_{};
    RECT winCloseRect_{};
    bool windowActive_ = true;
    TabBarLayout tabBarLayout_{};
    int tabScrollX_ = 0;
    std::vector<RECT> viewSegItemRects_;

    RECT workspaceCardRect_{};
    RECT editorCardRect_{};
    RECT previewCardRect_{};
    RECT splitDividerRect_{};
    RECT splitHandleRect_{};
    int workLeft_ = 0;
    int workRight_ = 0;
    int cardsTop_ = 0;
    int bodyBottom_ = 0;
    std::vector<HitItem> hitItems_;
    std::vector<HitItem> railHitItems_;

    // Identifies which workspace pane owns a custom overlay scrollbar.
    enum class ScrollPane : int {
        None = -1,
        Editor = 0,
        Preview = 1,
    };
    // Geometry and fade/expand animation state for one custom overlay scrollbar.
    struct PaneScrollbarState {
        RECT trackRect{};
        RECT thumbRect{};
        bool canScroll = false;
        bool hovered = false;
        bool thumbHovered = false;
        bool dragging = false;
        int dragOffset = 0;
        double ratio = 0.0;
        double thumbFrac = 1.0;
        float alpha = 0.0f;
        float hoverT = 0.0f;
        LONGLONG holdUntilQpc = 0;       // QPC deadline to stay visible after scroll activity.
    };
    PaneScrollbarState editorScroll_{};
    PaneScrollbarState previewScroll_{};
    LONGLONG wsScrollAnimLastQpc_ = 0;
    bool wsScrollAnimActive_ = false;

    int hoveredId_ = 0;
    int pressedId_ = 0;
    bool splitHovered_ = false;
    bool draggingSplit_ = false;
    bool splitDragCompositing_ = false;  // True while child panes are hidden and composited directly on the frame.
    bool splitOverlayActive_ = false;    // True while hardware DirectComposition Flip-Model overlay covers workspaceCardRect_.
    bool splitOverlayDirty_ = false;
    bool splitInteractiveResizeActive_ = false;
    std::unique_ptr<SplitDragOverlay> splitOverlay_;
    bool splitDragRestoreFocus_ = false;
    bool splitDragPending_ = false;
    bool windowResizePending_ = false;
    double pendingSplitRatio_ = 0.5;
    int pendingSplitPct_ = 50;
    LONGLONG lastSplitDragQpc_ = 0;

    TabHit hoveredTabHit_{};
    TabHit pressedTabHit_{};
    int middlePressTabIndex_ = -1;
    bool tabDragPending_ = false;
    bool draggingTab_ = false;
    int dragTabIndex_ = -1;
    int dragStartX_ = 0;
    int dragCurrentX_ = 0;
    int dragGrabOffset_ = 0;
    std::vector<ClosingTabAnim> closingTabs_;
    bool tabAnimActive_ = false;
    LONGLONG tabAnimLastQpc_ = 0;
    double tabScrollAnimCur_ = 0.0;
    double tabScrollAnimTarget_ = 0.0;
    double tabScrollAnimVel_ = 0.0;
    bool tabScrollAnimActive_ = false;

    // ----------------------------------------------------------------------------
    // [SECTION:STATE_ANIMATIONS] Spring-damper animations and offscreen transition snapshot buffers
    // ----------------------------------------------------------------------------

    double navAnimPos_ = 0.0;            // Floating rail active indicator: 0.0 = Edit, 1.0 = Settings.
    double navAnimTarget_ = 0.0;
    double navAnimVel_ = 0.0;
    bool navAnimActive_ = false;
    LONGLONG navAnimLastQpc_ = 0;

    double pageAnimPos_ = 0.0;           // Top-level page transition: 0.0 = Edit, 1.0 = Settings.
    double pageAnimTarget_ = 0.0;
    double pageAnimVel_ = 0.0;
    bool pageAnimActive_ = false;
    bool capturingPageSnap_ = false;
    bool deferChildHideForTransition_ = false;
    bool inMainPaint_ = false;
    LONGLONG pageAnimLastQpc_ = 0;
    px::CachedBuffer pageEditSnap_;
    px::CachedBuffer pageSettingsSnap_;
    px::CachedBuffer pageChildScratchBuf_;
    bool pageEditSnapValid_ = false;
    bool pageSettingsSnapValid_ = false;
    int pageSnapClientW_ = 0;
    int pageSnapClientH_ = 0;
    RECT pageSnapRect_{};
    int pageSettingsSnapX_ = 0;
    int pageSettingsSnapY_ = 0;
    int pageSettingsSnapW_ = 0;
    int pageSettingsSnapH_ = 0;

    double viewAnimPos_ = 1.0;           // Segmented control springs (index-space positions).
    double viewAnimTarget_ = 1.0;
    double viewAnimVel_ = 0.0;
    bool viewAnimActive_ = false;
    LONGLONG viewAnimLastQpc_ = 0;

    double themeAnimPos_ = 0.0;
    double themeAnimTarget_ = 0.0;
    double themeAnimVel_ = 0.0;
    int themeAnimFromIndex_ = 0;
    bool themeAnimActive_ = false;
    LONGLONG themeAnimLastQpc_ = 0;

    double backdropAnimPos_ = 2.0;
    double backdropAnimTarget_ = 2.0;
    double backdropAnimVel_ = 0.0;
    int backdropAnimFromIndex_ = 2;
    bool backdropAnimActive_ = false;
    LONGLONG backdropAnimLastQpc_ = 0;

    double langAnimPos_ = 0.0;
    double langAnimTarget_ = 0.0;
    double langAnimVel_ = 0.0;
    int langAnimFromIndex_ = 0;
    bool langAnimActive_ = false;
    LONGLONG langAnimLastQpc_ = 0;

    double previewPosAnimPos_ = 0.0;
    double previewPosAnimTarget_ = 0.0;
    double previewPosAnimVel_ = 0.0;
    int previewPosAnimFromIndex_ = 0;
    bool previewPosAnimActive_ = false;
    LONGLONG previewPosAnimLastQpc_ = 0;

    double railPosAnimPos_ = 2.0;
    double railPosAnimTarget_ = 2.0;
    double railPosAnimVel_ = 0.0;
    int railPosAnimFromIndex_ = 2;
    bool railPosAnimActive_ = false;
    LONGLONG railPosAnimLastQpc_ = 0;

    double hkFilterAnimPos_ = 0.0;
    double hkFilterAnimTarget_ = 0.0;
    double hkFilterAnimVel_ = 0.0;
    int hkFilterAnimFromIndex_ = 0;
    bool hkFilterAnimActive_ = false;
    LONGLONG hkFilterAnimLastQpc_ = 0;

    double fontCatAnimPos_ = 0.0;
    double fontCatAnimTarget_ = 0.0;
    double fontCatAnimVel_ = 0.0;
    int fontCatAnimFromIndex_ = 0;
    bool fontCatAnimActive_ = false;
    LONGLONG fontCatAnimLastQpc_ = 0;

    // Active view within the Settings child window.
    enum class SettingsSubPage : int {
        Root = 0,
        Palette = 1,
        Fonts = 2,
        Hotkeys = 3,
    };

    double subPageAnimPos_ = 0.0;        // Settings slide transition: 0.0 = Root, 1.0 = SubPage.
    double subPageAnimTarget_ = 0.0;
    double subPageAnimVel_ = 0.0;
    bool subPageAnimActive_ = false;
    LONGLONG subPageAnimLastQpc_ = 0;
    SettingsSubPage settingsTransitionSubPage_ = SettingsSubPage::Hotkeys;
    px::CachedBuffer settingsRootSnap_;
    px::CachedBuffer settingsSubSnap_;
    int settingsSnapW_ = 0;
    int settingsSnapH_ = 0;

    // Dual-spring kinematics for toggle switches (thumb travel + tactile press stretch).
    struct SwitchAnimState {
        double pos = 0.0;
        double target = 0.0;
        double vel = 0.0;
        double pressPos = 0.0;
        double pressTarget = 0.0;
        double pressVel = 0.0;
    };
    SwitchAnimState wrapSwitchAnim_{};
    SwitchAnimState syncSwitchAnim_{};
    SwitchAnimState lineWidthSwitchAnim_{};
    bool switchAnimActive_ = false;
    LONGLONG switchAnimLastQpc_ = 0;

    // ----------------------------------------------------------------------------
    // [SECTION:STATE_SETTINGS_AND_OVERLAYS] Settings page geometry, overlays, tooltips, and IPC queue
    // ----------------------------------------------------------------------------

    SettingsSubPage settingsSubPage_ = SettingsSubPage::Root;
    int settingsScrollY_ = 0;
    int settingsRootScrollY_ = 0;
    int settingsContentH_ = 0;
    int settingsHoverId_ = 0;
    int settingsPressId_ = 0;
    bool settingsLayoutValid_ = false;
    bool settingsSmoothActive_ = false;
    bool settingsSmoothFast_ = false;
    double settingsSmoothCurY_ = 0.0;
    double settingsSmoothTargetY_ = 0.0;
    LONGLONG settingsSmoothLastQpc_ = 0;
    LONGLONG settingsLastStepQpc_ = 0;
    LONGLONG settingsLastWheelQpc_ = 0;
    // Hit target inside the Settings child window (client physical pixels).
    struct SettingsHit {
        UINT id = 0;
        RECT rect{};
    };
    std::vector<SettingsHit> settingsHits_;
    RECT settingsCard1Rect_{};
    RECT settingsCard2Rect_{};
    RECT settingsPreviewPosCardRect_{};
    RECT settingsCard3Rect_{};
    int settingsRow1Y_ = 0;
    int settingsBackdropRowY_ = 0;
    int settingsRow2Y_ = 0;
    int settingsRow3Y_ = 0;
    int settingsRow4Y_ = 0;
    int settingsRow5Y_ = 0;
    int settingsPreviewPosRowY_ = 0;
    int settingsRailPosRowY_ = 0;
    RECT settingsThemeSegRect_{};
    std::vector<RECT> settingsThemeSegItems_;
    RECT settingsBackdropSegRect_{};
    std::vector<RECT> settingsBackdropSegItems_;
    RECT settingsPaletteEntryRowRect_{};
    RECT settingsLangSegRect_{};
    std::vector<RECT> settingsLangSegItems_;
    RECT settingsPreviewPosSegRect_{};
    std::vector<RECT> settingsPreviewPosSegItems_;
    RECT settingsRailPosSegRect_{};
    std::vector<RECT> settingsRailPosSegItems_;
    RECT settingsFontsEntryRowRect_{};
    RECT settingsSwatchTileRects_[kAccentPresetCount]{};
    RECT settingsSwatchRects_[kAccentPresetCount]{};
    RECT settingsPaletteHeaderBadgeRect_{};
    RECT settingsPalettePreviewCardRect_{};
    RECT settingsFontMinusRect_{};
    RECT settingsFontPlusRect_{};
    RECT settingsWrapRowRect_{};
    RECT settingsWrapSwitchRect_{};
    RECT settingsSyncRowRect_{};
    RECT settingsSyncSwitchRect_{};
    RECT settingsLineWidthRowRect_{};
    RECT settingsLineWidthSwitchRect_{};
    RECT settingsHotkeysEntryRowRect_{};
    RECT settingsHotkeysEntryBadgeRect_{};
    RECT settingsSubBackRect_{};
    RECT settingsSubTitleRect_{};

    FontCategory fontCategory_ = FontCategory::Chinese;
    RECT settingsFontsResetAllRect_{};
    RECT settingsFontPreviewCardRect_{};
    RECT settingsFontPreviewCanvasRect_{};
    RECT settingsFontListCardRect_{};
    RECT settingsFontCatSegRect_{};
    std::vector<int> fontCatSegWeights_;
    std::vector<RECT> fontCatSegItems_;
    RECT settingsFontMathTipRect_{};
    std::vector<FontListRowLayout> fontRows_;
    std::unique_ptr<FontPreviewSurface> fontPreviewSurface_;

    HotkeyFilter hotkeyFilter_ = HotkeyFilter::FileAndTabs;
    HotkeyAction recordingAction_ = HotkeyAction::None;
    uint8_t recordingPreviewMods_ = kModNone;
    RECT settingsHkResetAllRect_{};
    RECT settingsHkStatusBadgeRect_{};
    RECT settingsHkFilterSegRect_{};
    std::vector<int> hotkeyFilterSegWeights_;
    std::vector<HotkeyFilterChip> hotkeyFilterChips_;
    std::vector<HotkeyGroupHeader> hotkeyGroupHeaders_;
    std::vector<HotkeyRowLayout> hotkeyRows_;
    RECT settingsScrollTrackRect_{};
    RECT settingsScrollThumbRect_{};
    bool draggingSettingsScroll_ = false;
    int settingsScrollDragOffset_ = 0;

    std::wstring toastMessage_;
    bool toastVisible_ = false;
    bool toastUsesDwmRound_ = false;
    int toastW_ = 0;
    int toastH_ = 0;

    bool fontPopoverVisible_ = false;
    bool fontPopoverUsesDwmRound_ = false;
    int fontPopoverW_ = 0;
    int fontPopoverH_ = 0;
    RECT fontPopoverDecRect_{};
    RECT fontPopoverIncRect_{};
    int fontPopoverHoverId_ = 0;
    int fontPopoverPressId_ = 0;

    bool tabDropdownVisible_ = false;
    bool tabDropdownWindowShown_ = false;
    int tabDropdownW_ = 0;
    int tabDropdownH_ = 0;
    int tabDropdownShadowL_ = 0;
    int tabDropdownShadowT_ = 0;
    int tabDropdownShadowR_ = 0;
    int tabDropdownShadowB_ = 0;
    POINT tabDropdownScreenPos_{};
    RECT tabDropdownCardRect_{};
    std::vector<DropdownTileItem> tabDropdownFileTiles_;
    RECT tabDropdownViewTrackRect_{};
    std::vector<RECT> tabDropdownViewItems_;
    RECT tabDropdownFontHeaderRect_{};
    RECT tabDropdownSliderRect_{};
    int tabDropdownHoverId_ = 0;
    int tabDropdownPressId_ = 0;
    bool tabDropdownSliderHovered_ = false;
    bool tabDropdownSliderDragging_ = false;
    double fontSliderVisualT_ = 0.2;
    double fontSliderTargetT_ = 0.2;
    double fontSliderVel_ = 0.0;
    double tabDropdownAnimPos_ = 0.0;
    double tabDropdownAnimTarget_ = 0.0;
    double tabDropdownAnimVel_ = 0.0;
    bool tabDropdownAnimActive_ = false;
    bool tabDropdownContentDirty_ = true;
    LONGLONG tabDropdownAnimLastQpc_ = 0;
    px::CachedBuffer tabDropdownContentBuf_;
    px::CachedBuffer tabDropdownFrameBuf_;

    std::wstring tooltipText_;
    int tooltipTargetId_ = 0;
    int tooltipPendingId_ = 0;
    bool tooltipVisible_ = false;
    bool tooltipUsesDwmRound_ = false;
    int tooltipW_ = 0;
    int tooltipH_ = 0;

    int lineCount_ = 1;
    int lastEdMargin0_ = -1;
    int lastEdMargin1_ = -1;
    int lastEdMarginLeft_ = -1;
    int lastEdMarginRight_ = -1;
    std::vector<unsigned char> styles_;  // Scratch Scintilla style byte buffer reused across restyles.
    std::vector<unsigned char> appliedEditorStyles_; // Last style bytes known to match Scintilla's buffer.
    bool appliedEditorStylesValid_ = false;
    int styledWindowStartLine_ = 0;      // Inclusive 0-based styled line range for viewport-windowed large docs.
    int styledWindowEndLine_ = 0;
    uint64_t styledWindowTabId_ = 0;
    bool previewWindowActive_ = false;   // True when huge-file (> 8 MiB) windowed preview protection is active.
    int previewWindowStartLine_ = 0;     // Inclusive 0-based source line of active preview slice.
    int previewWindowEndLine_ = 0;       // Exclusive 0-based source line of active preview slice.
    int previewWindowTotalLines_ = 1;
    int previewWindowPrefixLines_ = 0;   // Synthetic opening fence/math header lines prepended to active slice.
    uint64_t previewWindowTabId_ = 0;
    bool previewWindowTruncTop_ = false;
    bool previewWindowTruncBot_ = false;
    size_t previewWindowByteStart_ = 0;
    size_t previewWindowByteEnd_ = 0;
    double previewWindowLastAnchoredLine_ = -1.0;
    BlockScanState previewWindowEnterState_{};
    WindowedSlideScheduler previewSlideScheduler_;
    uint64_t previewWindowSliceSeq_ = 0;
    uint64_t previewWindowActiveSlideSeq_ = 0;
    enum class PendingWindowedEditKind {
        None,
        UpstreamOnly,
        DirectOverlap,
    };
    PendingWindowedEditKind pendingWindowedEditKind_ = PendingWindowedEditKind::None;
    bool previewWindowHasInFlightDragTarget_ = false;
    double previewWindowInFlightDragTargetLine_ = 0.0;
    BlockStateCheckpointCache blockStateCache_;
    uint64_t pendingRestorePreviewTabId_ = 0;

    // Single-slot background Markdown parse worker for large live edits.
    struct PreviewParseJob {
        uint64_t gen = 0;
        uint64_t slideSeq = 0;
        uint64_t tabId = 0;
        size_t len = 0;
        uint64_t hash = 0;
        bool englishUi = false;
        bool isWindowed = false;
        int windowStartLine = 0;
        int windowEndLine = 0;
        size_t windowByteStart = 0;
        size_t windowByteEnd = 0;
        int windowTotalLines = 1;
        int windowPrefixLines = 0;
        bool windowTruncTop = false;
        bool windowTruncBot = false;
        BlockScanState windowEnterState{};
        double anchorDocLine = 0.0;
        bool anchorFromDrag = false;
        bool anchorFromOverscroll = false;
        std::string utf8;
    };
    struct PreviewParseResult {
        uint64_t gen = 0;
        uint64_t slideSeq = 0;
        uint64_t tabId = 0;
        size_t len = 0;
        uint64_t hash = 0;
        bool englishUi = false;
        bool isWindowed = false;
        int windowStartLine = 0;
        int windowEndLine = 0;
        size_t windowByteStart = 0;
        size_t windowByteEnd = 0;
        int windowTotalLines = 1;
        int windowPrefixLines = 0;
        bool windowTruncTop = false;
        bool windowTruncBot = false;
        BlockScanState windowEnterState{};
        double anchorDocLine = 0.0;
        bool anchorFromDrag = false;
        bool anchorFromOverscroll = false;
        std::string sliceUtf8;
        ParsedMarkdownDoc parsed;
    };
    std::mutex previewParseMutex_;
    std::condition_variable previewParseCv_;
    std::optional<PreviewParseJob> pendingPreviewJob_;
    std::optional<PreviewParseResult> completedPreviewResult_;
    std::atomic<uint64_t> previewParseGen_{0};
    bool previewParseStopping_ = false;
    std::thread previewParseThread_;

    std::vector<std::wstring> pendingExternalFiles_;
    bool pendingExternalActivate_ = false;
    bool externalOpenReady_ = false;
    bool confirmingClose_ = false;
    bool windowClosing_ = false;

    // ----------------------------------------------------------------------------
    // [SECTION:WIN32_WNDPROCS] Static window procedures and instance message dispatchers
    // ----------------------------------------------------------------------------

    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK settingsProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK toastProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK fontPopoverProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK tabDropdownProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK railOverlayProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK tooltipProc(HWND, UINT, WPARAM, LPARAM);
    // Scintilla subclass tracking paint completion and patching non-client HScroll alpha under Acrylic.
    static LRESULT CALLBACK editorSubclassProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);

    LRESULT handle(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleSettings(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleToast(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleFontPopover(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleTabDropdown(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleRailOverlay(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleTooltip(HWND, UINT, WPARAM, LPARAM);

    // ----------------------------------------------------------------------------
    // [SECTION:METHODS_CREATION_AND_LAYOUT] Control creation, DPI metrics, rail/workspace layout, and painting
    // ----------------------------------------------------------------------------

    void updateResolvedFonts();
    void createFonts(int dpi);
    void ensureFontsForDpi(int dpi);
    void loadAppIcons(UINT dpi);
    // Creates Scintilla, MarkdownPreview (graceful Code-only fallback on failure), and railOverlay_.
    bool createControls();
    void ensureSettingsPageWindow();
    void ensureToastWindow();
    void ensureFontPopoverWindow();
    void ensureTabDropdownWindow();
    void ensureTooltipWindow();
    // Dispatches a Scintilla message via direct function pointer when available, else SendMessageW.
    LRESULT sciSend(UINT msg, WPARAM wParam = 0, LPARAM lParam = 0) const;
    int panelGapPx(int dpi) const;
    int railGutterPx(int dpi) const;
    int railIslandPadPx(int dpi) const;
    int railStripThickPx(int dpi) const;
    int railBottomPadPx(int dpi) const;
    int railIconGapPx(int dpi) const;
    int toastTopClientY(int dpi) const;
    int topBarBtnSizePx(int dpi) const;
    int topBarTabTopPx(int dpi) const;
    int topBarTabInsetVPx(int dpi) const;
    int topBarHeightPx(int dpi) const;
    // Returns cached frame timer interval (4..16 ms) derived from monitor / DWM refresh rate.
    UINT animationIntervalMs() const;
    void onVsyncFrame();
    void stopAllAnimationsForMinimize();
    void flushFrameProfileLog();
    bool isRailVisuallyExpanded() const { return railExpanded_ || railExpandAnimPos_ > 0.01; }
    void invalidateTopBar();
    void paintWindowBackdrop(HDC dc, const RECT& rect);
    bool canDragSplit() const;
    // Recomputes all top-level regions (top bar, tabs, rail, workspace panes or settings page).
    void layout();
    void layoutRail(int W, int H, int th, int gap, int dpi);
    RECT railEdgeBridgeRect(int dpi) const;
    void ensureRailOverlayTopmost();
    void hideRailOverlay(bool releaseSwapChain = false);
    void repositionRailOverlay();
    void moveRailOverlayOnly();
    void renderRailOverlay();
    void setRailHoverExpanded(bool expanded);
    int hitTestRailOverlay(int x, int y) const;
    void ensureRailAnimTimer();
    void updateRailCurrentRectForAnim();
    void startRailExpandAnimation(double targetPos);
    void stepRailAnimations();
    void stopRailExpandAnimation(bool snapToTarget = true);
    void layoutSyntaxBar(int dpi);
    void paintSyntaxBar(HDC dc, int dpi);
    void toggleSyntaxBarExpanded();
    void showSyntaxOverflowMenu();
    std::wstring formatItemLabel(UINT id) const;
    void startSyntaxBarAnimation(double targetPos);
    void stepSyntaxBarAnimation();
    void stopSyntaxBarAnimation(bool snapToTarget = true);
    void invalidateSyntaxHeader();
    void layoutWorkspacePanes(bool invalidateOnlyWorkspace = false);
    void flushPendingSplitDrag();
    void flushPendingWindowResize();
    bool needsSplitDragCompositing() const;
    void beginInteractivePaneResize();
    void endInteractivePaneResize();
    // Hides child panes and composites them directly into the parent frame (or hardware DComp overlay) during live split-drag.
    void beginSplitDragCompositing();
    void endSplitDragCompositing(bool restoreVisibility = true);
    bool renderAndPresentSplitDragOverlay(const RECT& client);
    void fallbackSplitOverlayToGdi(bool& needMainWindowUpdate);
    void teardownSplitDragOverlay(bool destroyResources = false);
    void revealWorkspacePanesAtomically(bool wantPreview, bool wantEditor, bool restoreEditorFocus);
    void paintCompositedWorkspacePanes(HDC dc, const RECT& dirty);
    void paintMain(HDC dc, const RECT& client, const RECT& dirty);
    void paintTopTabStrip(HDC dc, int dpi);
    void paintWindowControls(HDC dc, int dpi);
    void paintTopBar(HDC dc, int dpi);
    RECT windowControlHitRect(UINT id) const;
    void showWindowControlMenu(int screenX, int screenY);
    void paintSingleTab(HDC dc, int index, const RECT& rect, const RECT& closeRect,
        bool isActive, bool isDragged, int dpi, float openProgress = 1.0f);
    void paintClosingTab(HDC dc, const ClosingTabAnim& anim, int dpi);
    void paintWorkspaceCards(HDC dc, int dpi, const RECT& dirty);
    void paintPaneScrollbar(HDC dc, const PaneScrollbarState& sb, int dpi);

    // ----------------------------------------------------------------------------
    // [SECTION:METHODS_OVERLAYS_AND_SCROLLBARS] Popovers, tooltips, and workspace overlay scrollbars
    // ----------------------------------------------------------------------------

    void showFontPopover();
    void hideFontPopover();
    void toggleFontPopover();
    void repositionFontPopover();
    void layoutTabDropdown(int dpi);
    void paintTabDropdownContent(HDC dc, int dpi);
    void renderTabDropdownFrame();
    void startTabDropdownAnimation(double targetPos);
    void stepTabDropdownAnimation();
    void stopTabDropdownAnimation(bool snapToTarget = true);
    void showTabDropdown();
    void hideTabDropdown(bool animate = true);
    void toggleTabDropdown();
    void repositionTabDropdown();
    int hitTestTabDropdown(int x, int y) const;
    void applyFontSizePt(int nextPt, bool saveNow);
    void applyFontSizeFromSliderX(int x, bool saveNow);
    void updateTooltipForHover(int nextHoverId);
    void showTooltipForId(int id);
    void hideTooltip();
    std::wstring tooltipLabelForId(int id) const;

    PaneScrollbarState& paneScrollbar(ScrollPane pane);
    const PaneScrollbarState& paneScrollbar(ScrollPane pane) const;
    ScrollPane activeDraggingScrollPane() const;
    bool isDraggingAnyScrollbar() const;
    void resetPaneScrollbar(PaneScrollbarState& sb);
    void updatePaneScrollbar(ScrollPane pane, bool wake = false);
    void updateWorkspaceScrollbars(bool wake = false);
    void applyPaneScrollRatio(ScrollPane pane, double ratio, bool allowUpdateWindow = true);
    void wakePaneScrollbar(ScrollPane pane, bool extendHold);
    void stepWorkspaceScrollAnim();
    void stopWorkspaceScrollAnim();
    void invalidatePaneScrollbar(const PaneScrollbarState& sb);

    // ----------------------------------------------------------------------------
    // [SECTION:METHODS_TABS] Tab lifecycle, Scintilla document binding, and tab-strip animations
    // ----------------------------------------------------------------------------

    TabState* activeTabPtr();
    const TabState* activeTabPtr() const;
    bool isActiveDirty() const;
    bool hasDirtyTabs() const;
    intptr_t createScintillaDoc();
    void configureScintillaDoc();
    void releaseAllTabDocs();
    void resetTabSwitchScrollState();
    void restoreEditorSelectionAndScroll(
        intptr_t anchorPos,
        intptr_t caretPos,
        bool hasSavedTopDocLine,
        double editorTopDocLine,
        int editorScrollPx,
        int editorXOffset);
    void saveActiveTabViewState();
    // Populates tab.document.utf8 from Scintilla when needed (switches doc pointer temporarily for inactive tabs).
    void ensureTabDocumentLoaded(TabState& tab);
    void bindTabToEditor(int index);
    void refreshTabLabels();
    TabBarMetrics buildTabBarMetrics(int dpi) const;
    void layoutTabBar(bool invalidate = false);
    void startTabBarAnimation();
    void stepTabBarAnimation();
    void stopTabBarAnimation(bool snapToTarget = true);
    void ensureActiveTabVisible(bool animateScroll = false);
    void scrollTabBarBy(int deltaPx);
    int findTabByPath(std::wstring_view path) const;
    int findTabById(uint64_t id) const;
    void activateTab(int index, bool exitSettings = false);
    int createNewTab(
        std::string_view initialContent = {},
        bool reusablePlaceholder = true,
        bool activate = true,
        bool deferHeavyWork = false,
        const std::vector<unsigned char>* preStyled = nullptr);
    bool confirmDiscardTab(int index, bool closingApp = false);
    bool confirmCloseAll();
    bool closeTab(int index);
    void reopenClosedTab();
    void closeOtherTabs(int keepIndex);
    void closeTabsToRight(int anchorIndex);
    void showTabContextMenu(int tabIndex, int screenX, int screenY);
    void handleTabBarLeftPress(int x, int y);
    bool isTabHitInteractive(const TabHit& hit) const;
    std::wstring tabDisplayName(int index) const;

    // ----------------------------------------------------------------------------
    // [SECTION:METHODS_SETTINGS_AND_STARTUP] Settings UI, DWM backdrop, async startup workers, and pane reveal
    // ----------------------------------------------------------------------------

    void layoutSettings(const RECT& client);
    void updateSettingsScrollbarGeometry(int width, int height);
    void paintSettings(HDC dc, const RECT& client, const RECT* clipDirty = nullptr);
    int settingsMaxScroll() const;
    void setSettingsScrollY(int y);
    void cancelSettingsSmoothScroll();
    void smoothScrollSettingsBy(double deltaPx, bool fastResponse);
    void stepSettingsSmoothScroll();

    int hitTestMainId(int x, int y) const;
    int hitTestSettingsId(int x, int y) const;
    RECT rectForMainId(int id) const;
    void invalidateMainItem(int id);
    RECT rectForSettingsId(int id) const;
    void invalidateSettingsId(int id);
    void invalidateSettingsContentRect(const RECT& contentRect);
    void invalidateSplitHandle();
    void applyDwmAttributes();
    // Enables configured Win11 DWM backdrop (Mica/Acrylic) after first reveal so startup paint stays fast.
    void applyDeferredBackdrop();
    // Applies Solid, Mica, or Acrylic via Win11 22H2+ DWMWA_SYSTEMBACKDROP_TYPE and updates frame/surface alpha state.
    bool applyBackdropMaterial(BackdropMaterial material);
    void requestAutoHideEdgeQueryAsync(HMONITOR mon, const RECT& monRect);
    void startDeferredFontVerification();
    void startDeferredStartupIoWorker();
    void handleStartupFileReady();
    void handleStartupPreviewReady();
    void handleStartupFilesDone();
    void handleHotkeysLoaded();
    void recordStartupModulesAtMsgLoop();
    void maybeFinishDeferredStartupProfile();
    void flushStartupProfileLog();
    void fixEditorNcHScrollAlpha(HWND hwnd);
    void releaseEditorNcDib();
    bool fillPaneThemeFallback(HWND pane) const;
    bool preparePaneForReveal(HWND pane, bool isPreview);
    bool paintAndVerifyPane(HWND pane, bool isPreview);
    void preparePaneReveal(bool hideUnusedPanes);
    void completePaneReveal(bool isRetry, bool repaintMainFrame = true);
    void applyViewModeLayoutSynced();
    void notifyPreviewUnavailable();

    // ----------------------------------------------------------------------------
    // [SECTION:METHODS_THEME_EDITOR_AND_COMMANDS] Theme/editor sync, command dispatch, and spring/transition helpers
    // ----------------------------------------------------------------------------

    UiLanguage uiLanguage() const { return resolveUiLanguage(settings_.languageMode); }
    bool isEnglishUi() const { return uiLanguage() == UiLanguage::English; }
    const wchar_t* tr(const wchar_t* zh, const wchar_t* en) const { return isEnglishUi() ? en : zh; }
    void refreshLanguage();
    void refreshTheme(bool showFeedback = false);
    void handleSystemThemeRefresh();
    void applyEditorTheme();
    void syncEditorTechnology();
    void syncEditorBufferedDraw();
    void setEditorHiddenCacheState(bool hidden);
    void trimMemory(TrimLevel level);
    void restyleEditor(const std::vector<unsigned char>* precomputedStyles = nullptr);
    void invalidateAppliedStyles();
    void updateLineNumberMargin();
    void updateEditorMargins();
    void refreshPreview();
    void schedulePreviewRefresh();
    void flushPendingPreview();
    void ensurePreviewParseWorkerLocked(HWND targetHwnd);
    void enqueueAsyncPreviewParse(uint64_t tabId, std::string_view mdView, uint64_t mdHash);
    void enqueueWindowedPreviewParse(
        uint64_t tabId,
        double anchorDocLine,
        bool fromDrag = false,
        bool fromOverscroll = false,
        bool invalidateExisting = true);
    void scheduleWindowedPreviewRecenterIfNeeded(
        double curTopDocLine,
        bool fromDrag = false,
        bool fromOverscroll = false);
    bool activePreviewWindowNeedsRecenter(double targetDocLine, bool checkPixelEdges = true) const;
    BlockScanState scanBlockStateBeforeLine(int line, int totalLines, size_t docLen);
    BoundedBlockScanResult scanBlockStateBeforeLineBounded(
        int line, int totalLines, size_t docLen, size_t maxNewChunks = 6u);
    double previewCurrentGlobalDocLine() const;
    float previewScrollYForGlobalDocLine(double globalDocLine) const;
    void scrollPreviewToGlobalDocLine(double globalDocLine, bool animate = false);
    void resetLargeDocPreviewWindow();
    void maybeNotifyLargeFileProtection(TabState& tab, size_t docBytes);
    std::string readEditorByteRange(size_t byteStart, size_t byteEnd) const;
    std::string readEditorLineText(int zeroBasedLine) const;
    void handleAsyncPreviewParsed();
    void stopPreviewParseWorker();
    void updateTitle();
    void updateMetrics();
    void handleCommand(UINT id);
    void executeHotkeyAction(HotkeyAction action);
    bool dispatchHotkeyMessage(const MSG& msg);
    bool handleHotkeyRecordMessage(const MSG& msg);
    void cancelHotkeyRecording(bool repaint = true);
    bool saveHotkeysOrWarn();
    void showPage(bool settings, bool animate = true);
    void setSettingsSubPage(SettingsSubPage subPage);
    void setViewMode(ViewMode mode);
    void toggleReadingView();
    void startNavAnimation(double targetPos);
    void stepNavAnimation();
    void stopNavAnimation();
    void captureChildIntoDc(HWND child, HDC refDc, HDC targetDc, const RECT& childRect, COLORREF fallbackBg);
    bool captureEditPageSnapshot(HDC refDc, const RECT& client, const RECT& pageRect);
    bool captureSettingsPageSnapshot(HDC refDc, const RECT& settingsRect, bool reuseExistingBuffer = false);
    bool capturePageTransitionSnapshots(const RECT& client, bool toSettings);
    void presentMainFrameUnclipped(const RECT& client);
    void hideTransitionChildrenAtomically();
    void startPageAnimation(double targetPos);
    void stepPageAnimation();
    void stopPageAnimation(bool snapToTarget = true, bool restoreVisibility = true);
    void paintPageTransition(HDC dc, const RECT& client, const RECT& dirty);
    void startViewAnimation(double targetPos);
    void stepViewAnimation();
    void stopViewAnimation();
    void startThemeAnimation(int fromIndex, int targetIndex);
    void stepThemeAnimation();
    void stopThemeAnimation();
    void startBackdropAnimation(int fromIndex, int targetIndex);
    void stepBackdropAnimation();
    void stopBackdropAnimation();
    void startLangAnimation(int fromIndex, int targetIndex);
    void stepLangAnimation();
    void stopLangAnimation();
    void startPreviewPosAnimation(int fromIndex, int targetIndex);
    void stepPreviewPosAnimation();
    void stopPreviewPosAnimation();
    void startRailPosAnimation(int fromIndex, int targetIndex);
    void stepRailPosAnimation();
    void stopRailPosAnimation();
    int activeHotkeyFilterIndex() const;
    void startHkFilterAnimation(int fromIndex, int targetIndex);
    void stepHkFilterAnimation();
    void stopHkFilterAnimation();
    void startFontCatAnimation(int fromIndex, int targetIndex);
    void stepFontCatAnimation();
    void stopFontCatAnimation();
    void stepSegmentedSpring(
        bool& active,
        double& pos,
        double& vel,
        double target,
        LONGLONG& lastQpc,
        int& fromIndex,
        int settledIndex,
        uint32_t vsyncMask,
        const RECT& segRect,
        bool subPageActive);
    std::wstring activeFontSchemeLabel() const;
    void applyFontSettings(std::wstring_view toastMsg = {});
    void paintFontLivePreview(HDC dc, const RECT& bounds, int dpi);
    bool captureSettingsTransitionSnapshots(const RECT& client, SettingsSubPage subPage, int rootScrollY, int subScrollY);
    void startSubPageAnimation(double targetPos);
    void stepSubPageAnimation();
    void stopSubPageAnimation(bool snapToTarget = true);
    void paintSettingsTransition(HDC dc, const RECT& client);
    void ensureSwitchAnimTimer();
    void startSwitchAnimation(SwitchAnimState& anim, bool targetChecked);
    void setSwitchPressedState(int activePressId);
    void stepSwitchAnimations();
    void stopSwitchAnimations(bool snapToTarget = true);
    static float switchStretchFactor(const SwitchAnimState& anim);
    void showToast(std::wstring_view message, UINT durationMs = 2400);
    void hideToast();
    void repositionToast(bool updateSizeAndRegion = true);
    void moveToastOnly();

    // ----------------------------------------------------------------------------
    // [SECTION:METHODS_IO_AND_MARKDOWN_EDITING] File I/O, PDF export, Markdown formatting, and scroll sync
    // ----------------------------------------------------------------------------

    void activateWindowFromExternalRequest();
    void processPendingExternalFiles();
    bool save(bool saveAs, std::wstring* exportedPdfName = nullptr);
    bool open();
    bool openFile(const std::wstring& selectedPath, bool* switchedExisting = nullptr);
    bool applyOpenedDocument(
        const std::wstring& selectedPath,
        Document&& data,
        ParsedMarkdownDoc* preParsed,
        bool deferHeavyWork,
        uint64_t* outTabId = nullptr,
        const std::vector<unsigned char>* preStyled = nullptr);
    // Opens COM IFileOpenDialog/IFileSaveDialog (falling back to comdlg32) and handles Markdown save/open or PDF export.
    bool chooseFile(bool saveAs, bool allowPdf = false, std::wstring* exportedPdfName = nullptr);

    void setEditorText(std::string_view text);
    void readEditor();
    // Returns a zero-copy UTF-8 view directly into Scintilla's internal gap buffer (valid until next mutation).
    std::string_view activeEditorView() const;
    bool ensureEditorReadyForEdit(bool switchFromPreview = true);
    void deleteSelectedLines();
    void indentSelection(bool indent);
    void toggleWrapSelection(std::string_view prefix, std::string_view suffix, bool unwrapHtmlComment = false);
    void insertMarkdownLink();
    void toggleHeadingLevel(int level);
    void toggleQuoteLines();
    void toggleBulletListLines();
    void toggleOrderedListLines();
    void toggleCheckboxLines();
    void insertCodeBlock();
    void insertBlock(std::string_view value);
    double editorDocLineAtScrollPx(int scrollPx) const;
    double editorTopDocLine() const;
    double editorMaxTopDocLine() const;
    int editorScrollPxForDocLine(double targetDocLine, bool ensureWrap = false) const;
    void claimScrollSyncLeader(ScrollPane pane);
    void syncPreviewToEditor(bool animate = false);
    void syncEditorToPreview();
    void jumpToSourceLine(int zeroBasedLine);
    void openRelativeMarkdownLink(std::wstring_view relPath, std::wstring_view fragment);
    std::wstring displayFileName() const;
    void setContent(std::string_view content, bool reusablePlaceholder = false);
};

}
