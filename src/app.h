#pragma once
// 主应用窗口与核心控制器：统筹无边框一体化顶栏（多标签与窗口控制）、双栏卡片（左预览/右语法）、设置页、动画与快捷键调度。
#include <windows.h>
#include <atomic>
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
#include "markdown.h"
#include "pixel_draw.h"
#include "preview_view.h"
#include "single_instance.h"
#include "tab_bar.h"
#include "theme.h"

namespace moying {

// 应用程序主类：管理主窗口、Scintilla 语法编辑器、MarkdownPreview 预览视图与独立设置页子窗口。
class Application {
public:
    explicit Application(
        HINSTANCE instance,
        bool profileStartup = false,
        LONGLONG entryQpc = 0,
        LONGLONG argsQpc = 0);
    ~Application();
    // 注册窗口类、创建主窗口、加载初始文档并进入 Win32 消息循环
    int run(int show, const std::vector<std::wstring>& initialFiles = {}, SingleInstanceLock startupLock = {});

private:
    // 单个已打开标签页的文档与视图状态快照
    struct TabState {
        uint64_t id = 0;
        std::wstring path;
        std::wstring untitledName;
        Document document;
        intptr_t sciDoc = 0;
        bool dirty = false;
        bool reusablePlaceholder = false;
        intptr_t caretPos = 0;
        intptr_t anchorPos = 0;
        int editorScrollPx = 0;
        int editorXOffset = 0;
        double previewScrollRatio = 0.0;
        size_t approxBytes = 0;
        // Cached label width to avoid GetDC during live resize / scroll / drag
        std::wstring cachedLabel;
        int cachedDpi = 0;
        int cachedLabelW = 0;
        // Bidirectional smooth tab open/resize animation state
        double animScale = 1.0;
        double animScaleVel = 0.0;
        double animWidth = -1.0;
        double animWidthVel = 0.0;
    };

    // 正在关闭中的幽灵标签动画槽位（文档已立即释放，仅视觉平滑收窄淡出）
    struct ClosingTabAnim {
        uint64_t beforeTabId = 0;
        std::wstring label;
        bool wasActive = false;
        bool dirty = false;
        double startWidth = 0.0;
        double animScale = 1.0;
        double animVel = 0.0;
        RECT rect{};
        RECT closeRect{};
    };

    // 顶部下拉控制面板内的操作按钮磁贴布局项
    struct DropdownTileItem {
        UINT id = 0;
        RECT rect{};
        px::Icon icon = px::Icon::None;
        bool primaryTone = false;
    };

    // 已关闭标签页的恢复记录（支持 Ctrl+Shift+T 撤销关闭）
    struct ClosedTabRecord {
        std::wstring path;
        std::wstring untitledName;
        Document document;
        intptr_t caretPos = 0;
        intptr_t anchorPos = 0;
        int editorScrollPx = 0;
        int editorXOffset = 0;
        double previewScrollRatio = 0.0;
    };

    // 设置页中快捷键过滤标签枚举
    enum class HotkeyFilter : int {
        FileAndTabs = 0,
        ViewAndApp = 1,
        Editing = 2,
        Formatting = 3,
        Customized = 4,
        Conflicts = 5,
    };

    struct HotkeyFilterChip {
        HotkeyFilter filter = HotkeyFilter::FileAndTabs;
        UINT id = 0;
        std::wstring label;
        RECT rect{};
    };

    struct HotkeyGroupHeader {
        HotkeyCategory category = HotkeyCategory::FileAndTabs;
        RECT rect{};
    };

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

    struct FontListRowLayout {
        std::wstring familyName;  // empty = Follow System
        std::wstring displayName; // localized label
        std::wstring subLabel;    // optional secondary label
        bool isOpenTypeMath = false;
        bool isDedicatedCode = false;
        bool selected = false;
        UINT id = 0;
        RECT rowRect{};
    };

    struct FontPreviewSurface;

    // 主窗口可点击控件的命中矩形与分组元数据
    struct HitItem {
        UINT id = 0;
        RECT rect{};
        std::wstring_view label;
        px::Icon icon = px::Icon::None;
        px::ButtonVariant variant = px::ButtonVariant::Text;
        int group = 0; // 0 = rail file action, 1 = format, 2 = window ctrl, 3 = status chip, 4 = font stepper
    };

    // RAII 运行时守卫：作为首个成员构造（早于 graphics_ / previewView_ / fontPreviewSurface_），
    // 确保所有 COM/D2D/GDI+ 对象均在 Scintilla_ReleaseResources 与 CoUninitialize 之前安全销毁。
    struct RuntimeGuard {
        explicit RuntimeGuard(HINSTANCE instance);
        ~RuntimeGuard();
        RuntimeGuard(const RuntimeGuard&) = delete;
        RuntimeGuard& operator=(const RuntimeGuard&) = delete;
        void ensureCom();
        bool comInitialized = false;
        bool scintillaRegistered = false;
    };

    using SciDirectFn = intptr_t (*)(intptr_t, unsigned int, uintptr_t, intptr_t);

    RuntimeGuard runtime_;
    px::GraphicsSession graphics_;
    HINSTANCE instance_;

    HWND window_ = nullptr;
    HWND editor_ = nullptr;
    SciDirectFn sciFn_ = nullptr;
    intptr_t sciPtr_ = 0;
    HWND preview_ = nullptr;
    MarkdownPreview previewView_;
    HWND settingsPage_ = nullptr;
    HWND toast_ = nullptr;
    HWND fontPopover_ = nullptr;
    HWND tabDropdown_ = nullptr;
    HWND railOverlay_ = nullptr;
    HWND tooltip_ = nullptr;
    bool settingsClassReg_ = false;
    bool toastClassReg_ = false;
    bool fontPopoverClassReg_ = false;
    bool tabDropdownClassReg_ = false;
    bool tooltipClassReg_ = false;

    HFONT displayFont_ = nullptr;
    HFONT titleFont_ = nullptr;
    HFONT uiFont_ = nullptr;
    HFONT uiMediumFont_ = nullptr;
    HFONT uiSmallFont_ = nullptr;
    HFONT uiSmallBoldFont_ = nullptr;
    HFONT uiCaptionFont_ = nullptr;
    HFONT uiMicroFont_ = nullptr;

    HICON iconLarge_ = nullptr;
    HICON iconSmall_ = nullptr;
    UINT loadedIconDpi_ = 0;
    mutable UINT cachedAnimIntervalMs_ = 0;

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
    ViewMode lastEditViewMode_ = ViewMode::Split;

    bool settingsPageVisible_ = false;
    bool initializing_ = false;
    bool initialLayoutDone_ = false;
    int lastLayoutClientW_ = 0;
    int lastLayoutClientH_ = 0;
    bool previewPendingSync_ = false;
    bool restylePending_ = false;
    // 上一次预览重建（解析 + 重排）的实测耗时（毫秒），用于让编辑防抖随文档实际开销自适应
    double lastPreviewRebuildMs_ = 0.0;
    bool themeRefreshPosted_ = false;
    bool exportingPdf_ = false;
    bool syncingScroll_ = false;
    bool forwardingWheel_ = false;
    bool acrylicBackdrop_ = false;
    bool backdropSupported_ = false;
    bool backdropApplied_ = false;
    bool appliedDwmInit_ = false;
    bool appliedDwmDark_ = false;
    bool appliedDwmAcrylic_ = false;
    bool inSizeMove_ = false;
    bool wasMinimized_ = false;
    bool compactRail_ = false;
    double splitRatio_ = 0.5;

    // 启动初始化错误上报、预览降级状态与窗格首绘/视图切换呈现门控
    bool startupCreateFailed_ = false;
    std::wstring startupErrorMessage_;
    bool previewUnavailable_ = false;
    bool previewUnavailableNotified_ = false;
    DWORD previewInitErrorCode_ = 0;
    bool inStartupShowWindow_ = false;
    bool paneRevealPending_ = false;
    bool editorRevealDone_ = false;
    bool previewRevealDone_ = false;
    int paneRevealRetries_ = 0;

    // 异步任务栏自动隐藏边缘缓存与后台字体校验状态
    HMONITOR autoHideMon_ = nullptr;
    UINT autoHideEdgesMask_ = 0;
    bool autoHideQueryInFlight_ = false;
    uint64_t autoHideQueryGen_ = 0;
    std::atomic<bool> shutdownRequested_{false};
    std::thread autoHideThread_;

    std::mutex fontVerifyMutex_;
    std::optional<ResolvedFonts> pendingVerifiedFonts_;
    uint64_t fontVerifyGen_ = 0;
    std::thread fontVerifyThread_;

    // 阶段 3 启动文件与热键后台加载状态
    struct StartupFileLoadResult {
        uint64_t requestId = 0;
        std::wstring rawPath;
        std::wstring canonicalPath;
        Document doc;
        ParsedMarkdownDoc parsed;
        bool ok = false;
        std::wstring error;
    };
    std::vector<std::wstring> pendingStartupFiles_;
    std::mutex startupIoMutex_;
    std::deque<StartupFileLoadResult> completedStartupFiles_;
    std::string pendingHotkeysJson_;
    bool hasPendingHotkeysJson_ = false;
    bool hotkeysUserModified_ = false;
    bool startupFilesAllDone_ = false;
    std::thread startupWorkerThread_;
    uint64_t pendingStartupPreviewTabId_ = 0;
    ParsedMarkdownDoc pendingStartupPreviewDoc_;
    bool themeRefreshForceFull_ = false;

    // 阶段 4 零常态开销冷启动诊断埋点（仅 --profile-startup 启用）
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

    // 编辑器水平滚动条非客户区 Alpha 修正复用 DIB
    HDC editorNcMemDc_ = nullptr;
    HBITMAP editorNcDib_ = nullptr;
    HBITMAP editorNcOldBmp_ = nullptr;
    uint32_t* editorNcBits_ = nullptr;
    int editorNcW_ = 0;
    int editorNcH_ = 0;

    // Scintilla 子窗 WM_PAINT 观测（轻量子类），用于验证像素确实提交而不只信 RedrawWindow 返回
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

    // Reusable offscreen DIB backbuffers to avoid per-frame bitmap churn
    px::CachedBuffer mainBuffer_;
    px::CachedBuffer settingsBuffer_;
    int settingsBufW_ = 0;
    int settingsBufH_ = 0;
    bool settingsBufClean_ = false;

    // Cached child window geometry to skip redundant DeferWindowPos / EM_SETRECTNP calls
    RECT lastEditorRect_{};
    RECT lastPreviewRect_{};
    RECT lastSettingsRect_{};

    // Layout geometry cached for hit testing & double-buffered painting
    // Floating right solid navigation capsule (collapses into a thick vertical bar when unused; expands on hover)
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
    POINT railOverlayClientPos_{};
    POINT railOverlayScreenPos_{};
    RECT railCollapsedRect_{};
    RECT railExpandedRect_{};
    RECT railHitZoneRect_{};
    RECT railCurCardRect_{};
    px::CachedBuffer railOverlayBuf_;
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
        bool compactRail = false;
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
                   railPosition == o.railPosition && compactRail == o.compactRail &&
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
    int cachedRailLabelLines_ = 0;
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

    // Full-width spacious Markdown syntax toolbar inside editor header (auto-hidden in Preview-only mode)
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

    RECT topBarRect_{};
    RECT tabBarBounds_{};
    RECT winMinRect_{};
    RECT winMaxRect_{};
    RECT winCloseRect_{};
    bool windowActive_ = true;
    TabBarLayout tabBarLayout_{};
    int tabScrollX_ = 0;
    bool ultraCompactTopBar_ = false;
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

    // Independent frameless auto-fading proportional overlay scrollbars for Editor (syntax) and Preview panes
    enum class ScrollPane : int {
        None = -1,
        Editor = 0,
        Preview = 1,
    };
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
        LONGLONG holdUntilQpc = 0;
    };
    PaneScrollbarState editorScroll_{};
    PaneScrollbarState previewScroll_{};
    LONGLONG wsScrollAnimLastQpc_ = 0;
    bool wsScrollAnimActive_ = false;

    // Interactive state on main window
    int hoveredId_ = 0;
    int pressedId_ = 0;
    bool splitHovered_ = false;
    bool draggingSplit_ = false;
    bool splitDragCompositing_ = false;
    bool splitDragRestoreFocus_ = false;
    bool splitDragPending_ = false;
    double pendingSplitRatio_ = 0.5;
    int pendingSplitPct_ = 50;
    LONGLONG lastSplitDragQpc_ = 0;

    // Top tab bar interactive & animation state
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

    // Floating sidebar navigation indicator transition (0.0 = Edit, 1.0 = Settings)
    double navAnimPos_ = 0.0;
    double navAnimTarget_ = 0.0;
    double navAnimVel_ = 0.0;
    bool navAnimActive_ = false;
    LONGLONG navAnimLastQpc_ = 0;

    // Edit <-> Settings main page transition (0.0 = Edit, 1.0 = Settings)
    double pageAnimPos_ = 0.0;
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

    // Floating sidebar view-mode segmented thumb transition (0.0 = Editor, 1.0 = Split, 2.0 = Preview)
    double viewAnimPos_ = 1.0;
    double viewAnimTarget_ = 1.0;
    double viewAnimVel_ = 0.0;
    bool viewAnimActive_ = false;
    LONGLONG viewAnimLastQpc_ = 0;

    // Settings page theme-mode segmented thumb transition (0.0 = System, 1.0 = Light, 2.0 = Dark)
    double themeAnimPos_ = 0.0;
    double themeAnimTarget_ = 0.0;
    double themeAnimVel_ = 0.0;
    int themeAnimFromIndex_ = 0;
    bool themeAnimActive_ = false;
    LONGLONG themeAnimLastQpc_ = 0;

    // Settings page language-mode segmented thumb transition (0.0 = System, 1.0 = Chinese, 2.0 = English)
    double langAnimPos_ = 0.0;
    double langAnimTarget_ = 0.0;
    double langAnimVel_ = 0.0;
    int langAnimFromIndex_ = 0;
    bool langAnimActive_ = false;
    LONGLONG langAnimLastQpc_ = 0;

    // Settings page preview-position segmented thumb transition (0.0 = Left, 1.0 = Right)
    double previewPosAnimPos_ = 0.0;
    double previewPosAnimTarget_ = 0.0;
    double previewPosAnimVel_ = 0.0;
    int previewPosAnimFromIndex_ = 0;
    bool previewPosAnimActive_ = false;
    LONGLONG previewPosAnimLastQpc_ = 0;

    // Settings page floating-rail-position segmented thumb transition (0.0 = Left, 1.0 = Right, 2.0 = Bottom)
    double railPosAnimPos_ = 2.0;
    double railPosAnimTarget_ = 2.0;
    double railPosAnimVel_ = 0.0;
    int railPosAnimFromIndex_ = 2;
    bool railPosAnimActive_ = false;
    LONGLONG railPosAnimLastQpc_ = 0;

    // Settings page hotkey-filter segmented thumb transition (index into hotkeyFilterChips_)
    double hkFilterAnimPos_ = 0.0;
    double hkFilterAnimTarget_ = 0.0;
    double hkFilterAnimVel_ = 0.0;
    int hkFilterAnimFromIndex_ = 0;
    bool hkFilterAnimActive_ = false;
    LONGLONG hkFilterAnimLastQpc_ = 0;

    // Settings page font-category segmented thumb transition (0..3: Chinese, English, Code, Math)
    double fontCatAnimPos_ = 0.0;
    double fontCatAnimTarget_ = 0.0;
    double fontCatAnimVel_ = 0.0;
    int fontCatAnimFromIndex_ = 0;
    bool fontCatAnimActive_ = false;
    LONGLONG fontCatAnimLastQpc_ = 0;

    enum class SettingsSubPage : int {
        Root = 0,
        Palette = 1,
        Fonts = 2,
        Hotkeys = 3,
    };

    // Settings sub-page push/pop transition (0.0 = Root, 1.0 = active sub-page)
    double subPageAnimPos_ = 0.0;
    double subPageAnimTarget_ = 0.0;
    double subPageAnimVel_ = 0.0;
    bool subPageAnimActive_ = false;
    LONGLONG subPageAnimLastQpc_ = 0;
    SettingsSubPage settingsTransitionSubPage_ = SettingsSubPage::Hotkeys;
    px::CachedBuffer settingsRootSnap_;
    px::CachedBuffer settingsSubSnap_;
    int settingsSnapW_ = 0;
    int settingsSnapH_ = 0;

    // Settings page toggle switch spring animations (Word Wrap, Sync Scroll & Limit Line Width)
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

    // Settings page interactive state
    SettingsSubPage settingsSubPage_ = SettingsSubPage::Root;
    int settingsScrollY_ = 0;
    int settingsRootScrollY_ = 0;
    int settingsContentH_ = 0;
    int settingsHoverId_ = 0;
    int settingsPressId_ = 0;
    bool settingsLayoutValid_ = false;
    // Settings page smooth scrolling (same exponential damping as editor / preview)
    bool settingsSmoothActive_ = false;
    bool settingsSmoothFast_ = false;
    double settingsSmoothCurY_ = 0.0;
    double settingsSmoothTargetY_ = 0.0;
    LONGLONG settingsSmoothLastQpc_ = 0;
    LONGLONG settingsLastWheelQpc_ = 0;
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
    int settingsRow2Y_ = 0;
    int settingsRow3Y_ = 0;
    int settingsRow4Y_ = 0;
    int settingsRow5Y_ = 0;
    int settingsPreviewPosRowY_ = 0;
    int settingsRailPosRowY_ = 0;
    RECT settingsThemeSegRect_{};
    std::vector<RECT> settingsThemeSegItems_;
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

    // Font sub-page interactive state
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

    // Custom Hotkeys sub-page interactive state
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

    // Toast / Snackbar
    std::wstring toastMessage_;
    bool toastVisible_ = false;
    bool toastUsesDwmRound_ = false;
    int toastW_ = 0;
    int toastH_ = 0;

    // Floating Font-Size Popover (anchored left of rail font button)
    bool fontPopoverVisible_ = false;
    bool fontPopoverUsesDwmRound_ = false;
    int fontPopoverW_ = 0;
    int fontPopoverH_ = 0;
    RECT fontPopoverDecRect_{};
    RECT fontPopoverIncRect_{};
    int fontPopoverHoverId_ = 0;
    int fontPopoverPressId_ = 0;

    // Floating Tab Dropdown Control Panel (anchored below leading 'v' button)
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

    // Floating Hover Tooltip for icon-only right rail
    std::wstring tooltipText_;
    int tooltipTargetId_ = 0;
    int tooltipPendingId_ = 0;
    bool tooltipVisible_ = false;
    bool tooltipUsesDwmRound_ = false;
    int tooltipW_ = 0;
    int tooltipH_ = 0;

    // Cached editor line count, margin widths & style buffer
    int lineCount_ = 1;
    int lastEdMargin0_ = -1;
    int lastEdMargin1_ = -1;
    int lastEdMarginLeft_ = -1;
    int lastEdMarginRight_ = -1;
    std::vector<unsigned char> styles_;

    // 单实例跨进程打开文件队列与状态
    std::vector<std::wstring> pendingExternalFiles_;
    bool pendingExternalActivate_ = false;
    bool externalOpenReady_ = false;
    bool windowClosing_ = false;

    // --- Win32 窗口回调与消息分发 ---
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK settingsProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK toastProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK fontPopoverProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK tabDropdownProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK railOverlayProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK tooltipProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK editorSubclassProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);

    LRESULT handle(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleSettings(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleToast(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleFontPopover(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleTabDropdown(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleRailOverlay(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleTooltip(HWND, UINT, WPARAM, LPARAM);

    // --- 字体/图标初始化、主窗口布局与分区域双缓冲绘制 ---
    void updateResolvedFonts();
    void createFonts(int dpi);
    void loadAppIcons(UINT dpi);
    bool createControls();
    void ensureSettingsPageWindow();
    void ensureToastWindow();
    void ensureFontPopoverWindow();
    void ensureTabDropdownWindow();
    void ensureTooltipWindow();
    LRESULT sciSend(UINT msg, WPARAM wParam = 0, LPARAM lParam = 0) const;
    int panelGapPx(int dpi) const;
    int railGutterPx(int dpi) const;
    int railIslandPadPx(int dpi) const;
    int railStripThickPx(int dpi) const;
    int railBottomPadPx(int dpi) const;
    int railIconGapPx(int dpi) const;
    int toastTopClientY(int dpi) const;
    int topBarBtnSizePx(int dpi, bool ultraCompact) const;
    int topBarTabTopPx(int dpi) const;
    int topBarTabInsetVPx(int dpi, bool ultraCompact) const;
    int topBarHeightPx(int dpi, bool ultraCompact) const;
    UINT animationIntervalMs() const;
    bool isRailVisuallyExpanded() const { return railExpanded_ || railExpandAnimPos_ > 0.01; }
    void invalidateTopBar();
    void paintWindowBackdrop(HDC dc, const RECT& rect);
    bool canDragSplit() const;
    void layout();
    void layoutRail(int W, int H, int th, int gap, int dpi);
    void repositionRailOverlay();
    void moveRailOverlayOnly();
    void renderRailOverlay();
    void setRailHoverExpanded(bool expanded);
    int hitTestRailOverlay(int x, int y) const;
    void ensureRailAnimTimer();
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
    void beginSplitDragCompositing();
    void endSplitDragCompositing(bool restoreVisibility = true);
    void paintCompositedWorkspacePanes(HDC dc, const RECT& dirty);
    void paintMain(HDC dc, const RECT& client, const RECT& dirty);
    void paintTopTabStrip(HDC dc, int dpi);
    void paintWindowControls(HDC dc, int dpi);
    void paintTopBar(HDC dc, int dpi);
    RECT windowControlHitRect(UINT id) const;
    void paintSingleTab(HDC dc, int index, const RECT& rect, const RECT& closeRect,
        bool isActive, bool isDragged, int dpi, float openProgress = 1.0f);
    void paintClosingTab(HDC dc, const ClosingTabAnim& anim, int dpi);
    void paintWorkspaceCards(HDC dc, int dpi, const RECT& dirty);
    void paintPaneScrollbar(HDC dc, const PaneScrollbarState& sb, int dpi);

    // Font-size popover, tab dropdown control panel & icon-rail hover tooltip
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

    // Independent frameless auto-fading proportional overlay scrollbars (Editor & Preview)
    PaneScrollbarState& paneScrollbar(ScrollPane pane);
    const PaneScrollbarState& paneScrollbar(ScrollPane pane) const;
    ScrollPane activeDraggingScrollPane() const;
    bool isDraggingAnyScrollbar() const;
    void resetPaneScrollbar(PaneScrollbarState& sb);
    void updatePaneScrollbar(ScrollPane pane, bool wake = false);
    void updateWorkspaceScrollbars(bool wake = false);
    void applyPaneScrollRatio(ScrollPane pane, double ratio);
    void wakePaneScrollbar(ScrollPane pane, bool extendHold);
    void stepWorkspaceScrollAnim();
    void stopWorkspaceScrollAnim();
    void invalidatePaneScrollbar(const PaneScrollbarState& sb);

    // Multi-tab management & layout helpers
    TabState* activeTabPtr();
    const TabState* activeTabPtr() const;
    bool isActiveDirty() const;
    intptr_t createScintillaDoc();
    void configureScintillaDoc();
    void releaseAllTabDocs();
    void saveActiveTabViewState();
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
    int createNewTab(std::string_view initialContent = {}, bool reusablePlaceholder = true, bool activate = true, bool deferHeavyWork = false);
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

    // --- 设置页布局、绘制与平滑滚动 ---
    void layoutSettings(const RECT& client);
    void paintSettings(HDC dc, const RECT& client);
    int settingsMaxScroll() const;
    void setSettingsScrollY(int y);
    void cancelSettingsSmoothScroll();
    void smoothScrollSettingsBy(double deltaPx, bool fastResponse);
    void stepSettingsSmoothScroll();

    // --- 命中测试、DWM 亚克力、主题语言刷新与视图/页面切换动画 ---
    int hitTestMainId(int x, int y) const;
    int hitTestSettingsId(int x, int y) const;
    RECT rectForMainId(int id) const;
    void invalidateMainItem(int id);
    RECT rectForSettingsId(int id) const;
    void invalidateSettingsId(int id);
    void invalidateSplitHandle();
    void applyDwmAttributes();
    void applyDeferredBackdrop();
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
    bool paintAndVerifyPane(HWND pane, bool isPreview);
    void preparePaneReveal(bool hideUnusedPanes);
    void completePaneReveal(bool isRetry, bool repaintMainFrame = true);
    void applyViewModeLayoutSynced();
    void notifyPreviewUnavailable();
    UiLanguage uiLanguage() const { return resolveUiLanguage(settings_.languageMode); }
    bool isEnglishUi() const { return uiLanguage() == UiLanguage::English; }
    const wchar_t* tr(const wchar_t* zh, const wchar_t* en) const { return isEnglishUi() ? en : zh; }
    void refreshLanguage();
    void refreshTheme(bool showFeedback = false);
    void handleSystemThemeRefresh();
    void applyEditorTheme();
    void syncEditorBufferedDraw();
    void setEditorHiddenCacheState(bool hidden);
    void trimMemory(TrimLevel level);
    void restyleEditor();
    void updateLineNumberMargin();
    void updateEditorMargins();
    void refreshPreview();
    void schedulePreviewRefresh();
    void flushPendingPreview();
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

    // --- 文档打开/保存与 PDF 导出 ---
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
        uint64_t* outTabId = nullptr);
    bool chooseFile(bool saveAs, bool allowPdf = false, std::wstring* exportedPdfName = nullptr);

    // --- 编辑器文本读写、Markdown 快捷排版与双栏同步滚动 ---
    void setEditorText(std::string_view text);
    void readEditor();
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
    void syncPreviewToEditor(bool animate = false);
    void syncEditorToPreview();
    void jumpToSourceLine(int zeroBasedLine);
    std::wstring displayFileName() const;
    void setContent(std::string_view content, bool reusablePlaceholder = false);
};

} // namespace moying
