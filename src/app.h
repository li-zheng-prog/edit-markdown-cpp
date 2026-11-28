#pragma once
// 主应用窗口与核心控制器：统筹无边框 Pixel 顶栏、多标签管理、双栏卡片（左预览/右语法）、设置页、动画与快捷键调度。
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "document.h"
#include "hotkeys.h"
#include "markdown.h"
#include "pixel_draw.h"
#include "preview_view.h"
#include "tab_bar.h"
#include "theme.h"

namespace moying {

// 应用程序主类：管理主窗口、Scintilla 语法编辑器、MarkdownPreview 预览视图与独立设置页子窗口。
class Application {
public:
    explicit Application(HINSTANCE instance);
    ~Application();
    // 注册窗口类、创建主窗口、加载初始文档并进入 Win32 消息循环
    int run(int show, const std::vector<std::wstring>& initialFiles = {});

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
        // Cached label width to avoid GetDC during live resize / scroll / drag
        std::wstring cachedLabel;
        int cachedDpi = 0;
        int cachedLabelW = 0;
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

    px::GraphicsSession graphics_;
    HINSTANCE instance_;

    HWND window_ = nullptr;
    HWND editor_ = nullptr;
    HWND preview_ = nullptr;
    MarkdownPreview previewView_;
    HWND settingsPage_ = nullptr;
    HWND toast_ = nullptr;

    HFONT displayFont_ = nullptr;
    HFONT titleFont_ = nullptr;
    HFONT uiFont_ = nullptr;
    HFONT uiMediumFont_ = nullptr;
    HFONT uiSmallFont_ = nullptr;
    HFONT uiSmallBoldFont_ = nullptr;
    HFONT uiCaptionFont_ = nullptr;

    HICON iconLarge_ = nullptr;
    HICON iconSmall_ = nullptr;

    std::vector<TabState> tabs_;
    std::vector<ClosedTabRecord> closedTabs_;
    int activeTab_ = 0;
    uint64_t nextTabId_ = 1;

    AppSettings settings_;
    MaterialPalette palette_;
    HotkeyManager hotkeys_;
    std::wstring hotkeysPath_;
    ViewMode lastEditViewMode_ = ViewMode::Split;

    bool settingsPageVisible_ = false;
    bool initializing_ = false;
    bool syncingScroll_ = false;
    bool forwardingWheel_ = false;
    bool extendedTopFrame_ = false;
    bool acrylicBackdrop_ = false;
    bool inSizeMove_ = false;
    bool compactRail_ = false;
    bool compactRailHeight_ = false;
    bool ncTracking_ = false;
    double splitRatio_ = 0.5;

    // Reusable offscreen DIB backbuffers to avoid per-frame bitmap churn
    px::CachedBuffer mainBuffer_;
    px::CachedBuffer settingsBuffer_;

    // Cached child window geometry to skip redundant DeferWindowPos / EM_SETRECTNP calls
    RECT lastEditorRect_{};
    RECT lastPreviewRect_{};
    RECT lastSettingsRect_{};

    // Layout geometry cached for hit testing & double-buffered painting
    RECT railRect_{};
    RECT railFileCardRect_{};
    RECT railViewCardRect_{};
    RECT railNavCardRect_{};
    RECT fabRect_{};
    RECT navEditRect_{};
    RECT navSettingsRect_{};

    RECT topBarRect_{};
    RECT tabBarBounds_{};
    TabBarLayout tabBarLayout_{};
    int tabScrollX_ = 0;
    bool ultraCompactTopBar_ = false;
    RECT maxButtonRect_{};
    std::vector<RECT> viewSegItemRects_;

    RECT formatBarRect_{};
    RECT editorCardRect_{};
    RECT previewCardRect_{};
    RECT splitHandleRect_{};
    int workLeft_ = 0;
    int workRight_ = 0;
    int cardsTop_ = 0;
    int bodyBottom_ = 0;
    std::vector<HitItem> hitItems_;

    // Interactive state on main window
    int hoveredId_ = 0;
    int pressedId_ = 0;
    bool splitHovered_ = false;
    bool draggingSplit_ = false;
    bool splitDragPending_ = false;
    double pendingSplitRatio_ = 0.5;
    int pendingSplitPct_ = 50;
    LONGLONG lastSplitDragQpc_ = 0;

    // Top tab bar interactive state
    TabHit hoveredTabHit_{};
    TabHit pressedTabHit_{};
    int middlePressTabIndex_ = -1;
    bool tabDragPending_ = false;
    bool draggingTab_ = false;
    int dragTabIndex_ = -1;
    int dragStartX_ = 0;
    int dragCurrentX_ = 0;
    int dragGrabOffset_ = 0;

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
    LONGLONG pageAnimLastQpc_ = 0;
    px::CachedBuffer pageEditSnap_;
    px::CachedBuffer pageSettingsSnap_;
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

    // Settings page toggle switch spring animations (Word Wrap & Sync Scroll)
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
    RECT settingsCard3Rect_{};
    int settingsRow1Y_ = 0;
    int settingsRow2Y_ = 0;
    int settingsRow3Y_ = 0;
    int settingsRow4Y_ = 0;
    int settingsRow5Y_ = 0;
    RECT settingsThemeSegRect_{};
    std::vector<RECT> settingsThemeSegItems_;
    RECT settingsPaletteEntryRowRect_{};
    RECT settingsLangSegRect_{};
    std::vector<RECT> settingsLangSegItems_;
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

    // Cached editor line count & style buffer
    int lineCount_ = 1;
    std::vector<unsigned char> styles_;

    // --- Win32 窗口回调与消息分发 ---
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK settingsProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK toastProc(HWND, UINT, WPARAM, LPARAM);

    LRESULT handle(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleSettings(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleToast(HWND, UINT, WPARAM, LPARAM);

    // --- 字体/图标初始化、主窗口布局与分区域双缓冲绘制 ---
    void createFonts(int dpi);
    void loadAppIcons(UINT dpi);
    void createControls();
    int panelGapPx(int dpi) const;
    void layout();
    void layoutWorkspacePanes(bool invalidateOnlyWorkspace = false);
    void flushPendingSplitDrag();
    void paintMain(HDC dc, const RECT& client, const RECT& dirty);
    void paintRail(HDC dc, int dpi);
    void paintTopBar(HDC dc, int dpi);
    void paintSingleTab(HDC dc, int index, const RECT& rect, const RECT& closeRect,
        bool isActive, bool isDragged, int dpi);
    void paintFormatBar(HDC dc, int dpi);
    void paintWorkspaceCards(HDC dc, int dpi, const RECT& dirty);

    // Multi-tab management & layout helpers
    TabState* activeTabPtr();
    const TabState* activeTabPtr() const;
    bool isActiveDirty() const;
    intptr_t createScintillaDoc();
    void configureScintillaDoc();
    void releaseAllTabDocs();
    void saveActiveTabViewState();
    void bindTabToEditor(int index);
    void refreshTabLabels();
    void layoutTabBar(bool invalidate = false);
    void ensureActiveTabVisible();
    void scrollTabBarBy(int deltaPx);
    int findTabByPath(std::wstring_view path) const;
    int findTabById(uint64_t id) const;
    void activateTab(int index, bool exitSettings = false);
    int createNewTab(std::string_view initialContent = {}, bool reusablePlaceholder = true, bool activate = true);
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
    void invalidateSplitHandle();
    void applyDwmAttributes();
    void syncChildWindowAlphaLayer();
    UiLanguage uiLanguage() const { return resolveUiLanguage(settings_.languageMode); }
    bool isEnglishUi() const { return uiLanguage() == UiLanguage::English; }
    const wchar_t* tr(const wchar_t* zh, const wchar_t* en) const { return isEnglishUi() ? en : zh; }
    void refreshLanguage();
    void refreshTheme(bool showFeedback = false);
    void applyEditorTheme();
    void restyleEditor();
    void updateLineNumberMargin();
    void refreshPreview();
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
    bool captureSettingsPageSnapshot(HDC refDc, const RECT& settingsRect);
    bool capturePageTransitionSnapshots(const RECT& client, bool toSettings);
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
    void showToast(std::wstring_view message);
    void hideToast();
    void repositionToast(bool updateSizeAndRegion = true);
    void moveToastOnly();
    void showSystemMenu(int screenX, int screenY);

    // --- 文档打开/保存与 PDF 导出 ---
    bool save(bool saveAs, std::wstring* exportedPdfName = nullptr);
    bool open();
    bool openFile(const std::wstring& selectedPath, bool* switchedExisting = nullptr);
    bool chooseFile(bool saveAs, bool allowPdf = false, std::wstring* exportedPdfName = nullptr);

    // --- 编辑器文本读写、Markdown 快捷排版与双栏同步滚动 ---
    void setEditorText(std::string_view text);
    void readEditor();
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
