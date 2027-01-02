// ============================================================================
// @file    src/app.cpp
// @module  app.main
// @layer   App
// @brief   Implements Application: borderless DWM/Acrylic Win32 frame, Scintilla multi-tab editor, floating rail/popovers, settings subpages, animations, file I/O, and wWinMain.
// @deps    app.h, dx_loader.h, file_assoc.h, math_render.h, pixel_dialog.h, syntax.h, Scintilla, Direct2D/DirectWrite, DWM/UxTheme/ComCtl32/Shell32/COM
// @exports moying::Application, wWinMain
// @index
//   [SECTION:CONSTANTS_AND_HELPERS] Control IDs, WM_APP messages, timers, DWM constants, and utilities
//   [SECTION:FONT_PREVIEW_SURFACE] Software Direct2D/DirectWrite live font preview surface
//   [SECTION:LIFECYCLE_AND_ENTRY] RuntimeGuard, Application ctor/dtor, icons, and message loop
//   [SECTION:WNDPROC_THUNKS_AND_EDITOR_SUBCLASS] Static WndProc thunks and Scintilla NC alpha patch
//   [SECTION:DWM_BACKDROP_AND_PANE_REVEAL] DWM attributes, deferred Acrylic backdrop, and verified pane reveal
//   [SECTION:DEFERRED_STARTUP_WORKERS_AND_PROFILING] Background I/O/font/appbar workers and startup profiler
//   [SECTION:MAIN_WNDPROC_HANDLER] Main window message handler (chrome, input, timers, IPC, paint)
//   [SECTION:CONTROLS_AND_METRICS] Font/control creation, Scintilla setup, and DPI layout metrics
//   [SECTION:FLOATING_RAIL_OVERLAY] Layered Edit/Settings navigation rail layout, rendering, and spring
//   [SECTION:SYNTAX_TOOLBAR] Collapsible editor Markdown formatting toolbar and overflow menu
//   [SECTION:MAIN_LAYOUT_AND_SPLIT_COMPOSITING] Top-level layout, split-drag compositing, and pane placement
//   [SECTION:MAIN_PAINT_AND_CHROME] Main frame, browser tabs, caption buttons, cards, and scrollbars
//   [SECTION:SETTINGS_LAYOUT_AND_PAINT] Settings root/palette/fonts/hotkeys layout and rendering
//   [SECTION:SETTINGS_WNDPROC_AND_SCROLL] Settings window input, smooth scroll, and buffer trim
//   [SECTION:TOAST_AND_FONT_POPOVER] Non-activating toast banner and compact font-size popover
//   [SECTION:TAB_DROPDOWN_POPOVER] Layered quick-actions, view switcher, and continuous font slider popover
//   [SECTION:TOOLTIPS_AND_OVERLAY_SCROLLBARS] Hover tooltips and auto-hiding workspace overlay scrollbars
//   [SECTION:LANGUAGE_AND_THEME_REFRESH] Runtime UI localization and Material theme rebuild
//   [SECTION:TAB_LIFECYCLE_AND_STRIP_ANIMATION] Multi-tab Scintilla docs, spring strip layout, close/reopen
//   [SECTION:EDITOR_STYLING_PREVIEW_AND_MEMORY] Scintilla styling, margins, preview debounce, and memory trim
//   [SECTION:CONTROL_SPRING_ANIMATIONS_AND_FONT_PREVIEW] Segmented/switch springs and D2D font live preview
//   [SECTION:PAGE_TRANSITIONS_AND_NAVIGATION] Offscreen Edit/Settings page transitions and view modes
//   [SECTION:HOTKEYS_AND_COMMANDS] Hotkey recording/dispatch and central command router
//   [SECTION:FILE_IO_AND_EXTERNAL_IPC] Open/save/PDF COM dialogs and single-instance external file queue
//   [SECTION:MARKDOWN_EDITING_AND_SCROLL_SYNC] Markdown inline/block edits and bidirectional scroll sync
//   [SECTION:WINMAIN_ENTRY] Process entry point, CLI parsing, and single-instance handoff
// @invariants
//   - Under Acrylic (acrylicBackdrop_ == true), DwmExtendFrameIntoClientArea(-1) makes alpha=0 glass; every opaque child and surface must emit alpha=0xFF (via SCI_WIN_SET_OPAQUE_ALPHA, fixEditorNcHScrollAlpha, previewView_.setRequireOpaqueAlpha, and px::CachedBuffer).
//   - Scintilla tabs share one HWND and swap refcounted document pointers via SCI_SETDOCPOINTER; tab.document.utf8 is emptied while sciDoc owns the buffer to avoid duplicating large files in RAM.
//   - All spring-damper animations integrate with fixed 2-step (or 4-step for switches) sub-stepping using QPC delta clamped to 33 ms so motion remains stable across 60-144 Hz displays.
//   - Heavy startup work (Acrylic glass, COM init, hotkeys.json, CLI file I/O + parsing, file associations, custom font verification) runs after first uncloaked paint so startup frame latency stays minimal.
// ============================================================================

#include "app.h"
#include "dx_loader.h"
#include "file_assoc.h"
#include "font_preview_surface.h"
#include "pixel_dialog.h"
#include "rail_overlay_visual.h"
#include "split_drag_overlay.h"
#include "syntax.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <commctrl.h>
#include <commdlg.h>
#include <cstring>
#include <d2d1.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <windowsx.h>
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define MOYING_APP_HAS_SSE2 1
#else
#define MOYING_APP_HAS_SSE2 0
#endif
#include "Scintilla.h"

namespace moying {

// ----------------------------------------------------------------------------
// [SECTION:CONSTANTS_AND_HELPERS] Control IDs, WM_APP messages, timers, DWM constants, and utilities
// ----------------------------------------------------------------------------

namespace {

constexpr int ID_EDITOR = 1001;
constexpr int ID_PREVIEW = 1002;

constexpr UINT ID_NEW = 2001;
constexpr UINT ID_OPEN = 2002;
constexpr UINT ID_SAVE = 2003;
constexpr UINT ID_SAVE_AS = 2004;

constexpr UINT ID_NAV_EDIT = 2010;
constexpr UINT ID_NAV_SETTINGS = 2011;
constexpr UINT ID_QUICK_THEME = 2012;
constexpr UINT ID_RAIL_TOGGLE = 2013;

constexpr UINT ID_VIEW_EDITOR = 2020;
constexpr UINT ID_VIEW_SPLIT = 2021;
constexpr UINT ID_VIEW_PREVIEW = 2022;

constexpr UINT ID_WIN_MIN = 2030;
constexpr UINT ID_WIN_MAX = 2031;
constexpr UINT ID_WIN_CLOSE = 2032;

constexpr UINT ID_TAB_NEW = 2040;
constexpr UINT ID_TAB_CLOSE = 2041;
constexpr UINT ID_TAB_NEXT = 2042;
constexpr UINT ID_TAB_PREV = 2043;
constexpr UINT ID_TAB_SCROLL_LEFT = 2044;
constexpr UINT ID_TAB_SCROLL_RIGHT = 2045;

constexpr UINT ID_TAB_CTX_CLOSE = 2050;
constexpr UINT ID_TAB_CTX_CLOSE_OTHERS = 2051;
constexpr UINT ID_TAB_CTX_CLOSE_RIGHT = 2052;
constexpr UINT ID_TAB_CTX_NEW = 2053;

constexpr UINT ID_WRAP_TOGGLE = 2101;
constexpr UINT ID_SYNC_TOGGLE = 2102;
constexpr UINT ID_FONT_DEC = 2103;
constexpr UINT ID_FONT_INC = 2104;
constexpr UINT ID_LINE_WIDTH_TOGGLE = 2105;
constexpr UINT ID_FONT_POPOVER = 2106;

constexpr UINT ID_THEME_SYSTEM = 2110;
constexpr UINT ID_THEME_LIGHT = 2111;
constexpr UINT ID_THEME_DARK = 2112;
constexpr UINT ID_BACKDROP_SOLID = 2140;
constexpr UINT ID_BACKDROP_MICA = 2141;
constexpr UINT ID_BACKDROP_ACRYLIC = 2142;
constexpr UINT ID_LANG_SYSTEM = 2115;
constexpr UINT ID_LANG_ZH = 2116;
constexpr UINT ID_LANG_EN = 2117;
constexpr UINT ID_PREVIEW_POS_LEFT = 2118;
constexpr UINT ID_PREVIEW_POS_RIGHT = 2119;
constexpr UINT ID_ACCENT_BASE = 2120;
constexpr UINT ID_SETTINGS_OPEN_PALETTE = 2129;
constexpr UINT ID_SETTINGS_OPEN_HOTKEYS = 2130;
constexpr UINT ID_SETTINGS_BACK = 2131;
constexpr UINT ID_SETTINGS_OPEN_FONTS = 2132;
constexpr UINT ID_FONT_RESET_ALL = 2133;
constexpr UINT ID_RAIL_POS_LEFT = 2135;
constexpr UINT ID_RAIL_POS_RIGHT = 2136;
constexpr UINT ID_RAIL_POS_BOTTOM = 2137;
constexpr UINT ID_FONT_CAT_BASE = 2150;
constexpr UINT ID_FONT_ITEM_BASE = 4000;

constexpr UINT ID_FORMAT_H1 = 2201;
constexpr UINT ID_FORMAT_H2 = 2202;
constexpr UINT ID_FORMAT_BOLD = 2203;
constexpr UINT ID_FORMAT_ITALIC = 2204;
constexpr UINT ID_FORMAT_CODE = 2205;
constexpr UINT ID_FORMAT_QUOTE = 2206;
constexpr UINT ID_FORMAT_UL = 2207;
constexpr UINT ID_FORMAT_LINK = 2208;
constexpr UINT ID_FORMAT_HR = 2209;
constexpr UINT ID_SYNTAX_TOGGLE = 2210;
constexpr UINT ID_SYNTAX_OVERFLOW = 2211;

constexpr UINT ID_HK_FILTER_BASE = 3000;
constexpr UINT ID_HK_RESET_ALL = 3020;
constexpr UINT ID_HK_RECORD_BASE = 3100;
constexpr UINT ID_HK_CLEAR_BASE = 3300;
constexpr UINT ID_HK_RESET_BASE = 3500;
constexpr UINT ID_HK_RESOLVE_BASE = 3700;

constexpr UINT WM_REFRESH_THEME = WM_APP + 1;
constexpr UINT WM_OPEN_EXTERNAL_FILES = WM_APP + 2;
constexpr UINT WM_APPLY_BACKDROP = WM_APP + 3;
constexpr UINT WM_DEFERRED_STARTUP = WM_APP + 4;
constexpr UINT WM_APPBAR_EDGE_READY = WM_APP + 5;
constexpr UINT WM_FONT_VERIFY_READY = WM_APP + 6;
constexpr UINT WM_STARTUP_FILE_READY = WM_APP + 7;
constexpr UINT WM_STARTUP_PREVIEW_READY = WM_APP + 8;
constexpr UINT WM_HOTKEYS_LOADED = WM_APP + 9;
constexpr UINT WM_STARTUP_FILES_DONE = WM_APP + 10;
constexpr UINT WM_UPDATE_EDITOR_MARGINS = WM_APP + 11;
constexpr UINT WM_APP_VSYNC_FRAME = WM_APP + 20;
constexpr UINT WM_APP_EDITOR_SCROLL_WAKE = WM_APP + 21;
constexpr UINT WM_APP_PREVIEW_PARSED = WM_APP + 22;
constexpr UINT SCI_WIN_SET_OPAQUE_ALPHA = WM_APP + 0x201; // Custom Scintilla Win32 msg: force 0xFF alpha under Acrylic.
constexpr UINT SCI_WIN_INIT_DRAGDROP = WM_APP + 0x202;    // Custom Scintilla Win32 msg: deferred OLE drag-drop registration.
constexpr UINT SCI_WIN_TRIM_GRAPHICS = WM_APP + 0x203;    // Custom Scintilla Win32 msg: release D2D/GDI surfaces on idle/hide.
constexpr UINT SCI_WIN_SET_EXTERNAL_SCROLL_PUMP = WM_APP + 0x204; // Custom Scintilla Win32 msg: drive smooth scroll from VsyncClock.
constexpr UINT SCI_WIN_STEP_SMOOTH_SCROLL = WM_APP + 0x205;       // Custom Scintilla Win32 msg: advance 1 VSync scroll step without UpdateWindow.
constexpr UINT SCI_WIN_PRESENT_NOW = WM_APP + 0x206;              // Custom Scintilla Win32 msg: flush dirty client area on VSync present.
constexpr UINT SCI_WIN_SET_INTERACTIVE_RESIZE = WM_APP + 0x207;   // Custom Scintilla Win32 msg: cap wsVisible wrap time during live resize.
constexpr UINT SCI_WIN_PREPARE_REVEAL = WM_APP + 0x208;           // Custom Scintilla Win32 msg: pre-resize and present hidden DXGI SwapChain before reveal.
constexpr UINT SCI_WIN_CANCEL_SMOOTH_SCROLL = WM_APP + 0x209;     // Custom Scintilla Win32 msg: immediately stop active smooth scrolling.
constexpr UINT_PTR TIMER_TOAST = 101;
constexpr UINT_PTR TIMER_WS_SCROLL_HOLD = 113;
constexpr UINT_PTR TIMER_TOOLTIP = 114;
constexpr UINT_PTR TIMER_RAIL_COLLAPSE = 119;
constexpr UINT_PTR TIMER_PREVIEW_DEBOUNCE = 121;
constexpr UINT_PTR TIMER_PANE_REVEAL = 123;
constexpr UINT_PTR TIMER_RESTYLE_DEBOUNCE = 126;
constexpr UINT_PTR TIMER_THEME_REFRESH = 127;
constexpr UINT_PTR TIMER_MAIN_BUF_TRIM = 128;
constexpr UINT_PTR TIMER_RAIL_BUF_TRIM = 129;
constexpr UINT_PTR TIMER_SETTINGS_BUF_TRIM = 130;
constexpr UINT_PTR TIMER_IDLE_TRIM = 131;
constexpr UINT_PTR TIMER_WINDOWED_PREVIEW_SLIDE = 132;
constexpr UINT_PTR kEditorPaintSubclassId = 1;
constexpr int kMaxPaneRevealRetries = 4;

struct ScopedModule {
    HMODULE h = nullptr;
    explicit ScopedModule(HMODULE mod = nullptr) : h(mod) {}
    ~ScopedModule() {
        if (h) FreeLibrary(h);
    }
    ScopedModule(const ScopedModule&) = delete;
    ScopedModule& operator=(const ScopedModule&) = delete;
};

template <typename Fn>
Fn loadSystemProc(HMODULE mod, const char* name) {
    if (!mod) return nullptr;
    const FARPROC raw = GetProcAddress(mod, name);
    Fn fn = nullptr;
    if (raw) {
        std::memcpy(&fn, &raw, sizeof(fn));
    }
    return fn;
}

double viewModeToAnimPos(ViewMode mode) {
    if (mode == ViewMode::Editor) return 0.0;
    if (mode == ViewMode::Split) return 1.0;
    return 2.0;
}

LONGLONG qpcNow() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

double qpcSeconds(LONGLONG from, LONGLONG to) {
    static const LONGLONG freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    if (freq <= 0 || from <= 0) return 1.0;
    return static_cast<double>(to - from) / static_cast<double>(freq);
}

double qpcNowMs() {
    static const LONGLONG freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    if (freq <= 0) return 0.0;
    return static_cast<double>(qpcNow()) * 1000.0 / static_cast<double>(freq);
}

// Win32: DWM attribute IDs duplicated as constexpr values so builds work against older Windows SDK headers.
constexpr DWORD kDwmCloak = 13;
constexpr DWORD kDwmUseImmersiveDarkMode = 20;
constexpr DWORD kDwmWindowCornerPreference = 33;
constexpr DWORD kDwmBorderColor = 34;
constexpr DWORD kDwmCaptionColor = 35;
constexpr DWORD kDwmTextColor = 36;
constexpr DWORD kDwmSystemBackdropType = 38;
constexpr DWORD kDwmCornerRound = 2;
constexpr DWORD kDwmBackdropNone = 1;
constexpr DWORD kDwmBackdropMainWindow = 2;
constexpr DWORD kDwmBackdropTransientWindow = 3;
constexpr COLORREF kDwmColorDefault = 0xFFFFFFFFu;

DWORD dwmBackdropForMaterial(BackdropMaterial material) {
    switch (material) {
    case BackdropMaterial::Mica:
        return kDwmBackdropMainWindow;
    case BackdropMaterial::Acrylic:
        return kDwmBackdropTransientWindow;
    case BackdropMaterial::Solid:
    default:
        return kDwmBackdropNone;
    }
}

// 96-DPI unified layout and control tokens.
constexpr int kPanelGapDp = 8;
constexpr int kRailSidePadDp = 7;
constexpr int kRailBottomPadDp = 5;
constexpr int kTopBarBtnSizeDp = 28;
constexpr int kTopBarTabTopDp = 6;
constexpr int kTopBarTabInsetVDp = 4;
constexpr int kWinCtrlBtnWidthDp = 46;
constexpr int kWinCtrlIconDp = 16;
constexpr int kControlHeightDp = 34;
constexpr int kCompactControlHeightDp = 28;
constexpr int kCardPadDp = 20;
constexpr int kSettingsRowHeightDp = 50;
constexpr int kSettingsSegWidthDp = 236;
constexpr int kSwatchGridCols = 4;
constexpr int kSwatchTileHeightDp = 104;
constexpr int kSwatchTileGapDp = 12;
constexpr int kFontCatSegWidthDp = 320;
constexpr int kCardHeaderH = 46;

constexpr wchar_t windowClass[] = L"MoyingPixelWindow";
constexpr wchar_t settingsClass[] = L"MoyingPixelSettings";
constexpr wchar_t toastClass[] = L"MoyingPixelToast";
constexpr wchar_t fontPopoverClass[] = L"MoyingPixelFontPopover";
constexpr wchar_t tabDropdownClass[] = L"MoyingPixelTabDropdown";
constexpr wchar_t railOverlayClass[] = L"MoyingPixelRailOverlay";
constexpr wchar_t tooltipClass[] = L"MoyingPixelTooltip";
constexpr wchar_t openFilterZh[] =
    L"Markdown \u6587\u4EF6 (*.md;*.markdown;*.mdown;*.mkd)\0*.md;*.markdown;*.mdown;*.mkd\0\u6587\u672C\u6587\u4EF6 (*.txt)\0*.txt\0\u6240\u6709\u6587\u4EF6 (*.*)\0*.*\0\0";
constexpr wchar_t openFilterEn[] =
    L"Markdown Files (*.md;*.markdown;*.mdown;*.mkd)\0*.md;*.markdown;*.mdown;*.mkd\0Text Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0\0";
constexpr wchar_t saveAsPdfFilterZh[] =
    L"Markdown \u6587\u4EF6 (*.md;*.markdown;*.mdown;*.mkd)\0*.md;*.markdown;*.mdown;*.mkd\0PDF \u6587\u6863 (*.pdf)\0*.pdf\0\u6587\u672C\u6587\u4EF6 (*.txt)\0*.txt\0\u6240\u6709\u6587\u4EF6 (*.*)\0*.*\0\0";
constexpr wchar_t saveAsPdfFilterEn[] =
    L"Markdown Files (*.md;*.markdown;*.mdown;*.mkd)\0*.md;*.markdown;*.mdown;*.mkd\0PDF Document (*.pdf)\0*.pdf\0Text Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0\0";

bool hasPdfExtension(std::wstring_view path) {
    if (path.size() < 4) return false;
    const std::wstring_view ext = path.substr(path.size() - 4);
    return ext[0] == L'.' &&
           (ext[1] == L'p' || ext[1] == L'P') &&
           (ext[2] == L'd' || ext[2] == L'D') &&
           (ext[3] == L'f' || ext[3] == L'F');
}

std::wstring ensurePdfExtension(std::wstring path) {
    if (hasPdfExtension(path)) return path;
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        const std::wstring_view ext(path.data() + dot, path.size() - dot);
        if (_wcsicmp(std::wstring(ext).c_str(), L".md") == 0 ||
            _wcsicmp(std::wstring(ext).c_str(), L".markdown") == 0 ||
            _wcsicmp(std::wstring(ext).c_str(), L".mdown") == 0 ||
            _wcsicmp(std::wstring(ext).c_str(), L".mkd") == 0 ||
            _wcsicmp(std::wstring(ext).c_str(), L".txt") == 0) {
            path.resize(dot);
        }
    }
    path += L".pdf";
    return path;
}

std::wstring extractFileName(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    return std::wstring(slash == std::wstring::npos ? path : path.substr(slash + 1));
}

struct FormatSpec {
    UINT id;
    const wchar_t* label;
    px::Icon icon;
    int group;
    HotkeyAction hotkey;
};

constexpr FormatSpec kFormatSpecs[] = {
    {ID_FORMAT_H1, L"H1", px::Icon::Heading1, 0, HotkeyAction::ToggleHeading1},
    {ID_FORMAT_H2, L"H2", px::Icon::Heading2, 0, HotkeyAction::ToggleHeading2},
    {ID_FORMAT_BOLD, L"", px::Icon::Bold, 1, HotkeyAction::ToggleBold},
    {ID_FORMAT_ITALIC, L"", px::Icon::Italic, 1, HotkeyAction::ToggleItalic},
    {ID_FORMAT_CODE, L"", px::Icon::Code, 1, HotkeyAction::ToggleCode},
    {ID_FORMAT_QUOTE, L"", px::Icon::Quote, 2, HotkeyAction::ToggleQuote},
    {ID_FORMAT_UL, L"", px::Icon::List, 2, HotkeyAction::ToggleBulletList},
    {ID_FORMAT_LINK, L"", px::Icon::Link, 3, HotkeyAction::InsertLink},
    {ID_FORMAT_HR, L"", px::Icon::Hr, 3, HotkeyAction::InsertHr},
};

HMENU ctrlId(int id) {
    return reinterpret_cast<HMENU>(static_cast<INT_PTR>(id));
}

std::string wideToUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool ptIn(const RECT& r, int x, int y) {
    POINT pt{x, y};
    return PtInRect(&r, pt) != FALSE;
}

bool rectsIntersect(const RECT& a, const RECT& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

bool rectEqual(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

RECT centeredSquareRect(const RECT& container, int targetSize) {
    const int cw = static_cast<int>(container.right - container.left);
    const int ch = static_cast<int>(container.bottom - container.top);
    const int maxSz = std::max(1, std::min(cw, ch));
    int sz = std::clamp(targetSize, 1, maxSz);
    if (((ch - sz) & 1) != 0) {
        if (sz + 1 <= maxSz) ++sz;
        else if (sz > 1) --sz;
    }
    const int left = container.left + (cw - sz) / 2;
    const int top = container.top + (ch - sz) / 2;
    return RECT{left, top, left + sz, top + sz};
}

int metricsForDpi(int index, UINT dpi) {
    return GetSystemMetricsForDpi(index, dpi ? dpi : 96u);
}

int monitorDpiForHandle(HMONITOR mon, HWND fallbackOwner) {
    if (mon) {
        HMODULE shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (shcore) {
            using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            FARPROC raw = GetProcAddress(shcore, "GetDpiForMonitor");
            GetDpiForMonitorFn fn = nullptr;
            if (raw) std::memcpy(&fn, &raw, sizeof(fn));
            UINT dpiX = 96;
            UINT dpiY = 96;
            const bool ok = fn && SUCCEEDED(fn(mon, 0, &dpiX, &dpiY)) && dpiX > 0;
            FreeLibrary(shcore);
            if (ok) return std::max(96, static_cast<int>(dpiX));
        }
    }
    return px::windowDpi(fallbackOwner);
}

}

// ----------------------------------------------------------------------------
// [SECTION:LIFECYCLE_AND_ENTRY] RuntimeGuard, Application ctor/dtor, icons, and message loop
// ----------------------------------------------------------------------------

Application::RuntimeGuard::RuntimeGuard(HINSTANCE instance) {
    scintillaRegistered = (Scintilla_RegisterClasses(instance) != 0);
}

void Application::RuntimeGuard::ensureCom() {
    if (!comInitialized) {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        comInitialized = SUCCEEDED(hr);
    }
}

Application::RuntimeGuard::~RuntimeGuard() {
    shutdownSystemFontPrewarm();
    Scintilla_ReleaseResources();
    if (comInitialized) {
        CoUninitialize();
    }
}

void Application::updateResolvedFonts() {
    resolvedFonts_ = resolveFontConfig(settings_.fonts);
    px::setGlobalUiFonts(resolvedFonts_.zh, resolvedFonts_.en);
}

LRESULT Application::sciSend(UINT msg, WPARAM wParam, LPARAM lParam) const {
    if (sciFn_ && sciPtr_) {
        return static_cast<LRESULT>(sciFn_(sciPtr_, msg, static_cast<uintptr_t>(wParam), static_cast<intptr_t>(lParam)));
    }
    return editor_ ? SendMessageW(editor_, msg, wParam, lParam) : 0;
}

Application::Application(HINSTANCE instance, bool profileStartup, LONGLONG entryQpc, LONGLONG argsQpc, bool profileFrames)
    : runtime_(instance), instance_(instance) {
    if (profileStartup || profileFrames) {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        if (profileStartup) {
            startupProfile_.enabled = true;
            startupProfile_.freq = freq.QuadPart;
            startupProfile_.tEntry = entryQpc > 0 ? entryQpc : qpcNow();
            startupProfile_.tArgs = argsQpc > 0 ? argsQpc : startupProfile_.tEntry;
        }
        if (profileFrames) {
            frameProfile_.enabled = true;
            frameProfile_.freq = freq.QuadPart;
            frameProfile_.deltasMs.reserve(2048);
        }
    }
    settings_ = loadSettings();
    lastEditViewMode_ = (settings_.viewMode == ViewMode::Preview) ? ViewMode::Split : settings_.viewMode;
    railExpanded_ = false;
    railExpandAnimPos_ = 0.0;
    railExpandAnimTarget_ = 0.0;
    syntaxBarExpanded_ = settings_.syntaxBarExpanded;
    syntaxBarAnimPos_ = syntaxBarExpanded_ ? 1.0 : 0.0;
    syntaxBarAnimTarget_ = syntaxBarAnimPos_;
    hotkeysPath_ = defaultHotkeysFilePath();
    splitRatio_ = std::clamp(settings_.splitPercent / 100.0, 0.20, 0.80);
    fontSliderVisualT_ = std::clamp((static_cast<double>(settings_.fontSizePt) - 10.0) / 10.0, 0.0, 1.0);
    fontSliderTargetT_ = fontSliderVisualT_;
    viewAnimPos_ = viewModeToAnimPos(settings_.viewMode);
    viewAnimTarget_ = viewAnimPos_;
    themeAnimPos_ = static_cast<double>(settings_.themeMode);
    themeAnimTarget_ = themeAnimPos_;
    themeAnimFromIndex_ = static_cast<int>(settings_.themeMode);
    backdropAnimPos_ = static_cast<double>(settings_.backdropMaterial);
    backdropAnimTarget_ = backdropAnimPos_;
    backdropAnimFromIndex_ = static_cast<int>(settings_.backdropMaterial);
    langAnimPos_ = static_cast<double>(settings_.languageMode);
    langAnimTarget_ = langAnimPos_;
    langAnimFromIndex_ = static_cast<int>(settings_.languageMode);
    previewPosAnimPos_ = static_cast<double>(settings_.previewPosition);
    previewPosAnimTarget_ = previewPosAnimPos_;
    previewPosAnimFromIndex_ = static_cast<int>(settings_.previewPosition);
    railPosAnimPos_ = static_cast<double>(settings_.railPosition);
    railPosAnimTarget_ = railPosAnimPos_;
    railPosAnimFromIndex_ = static_cast<int>(settings_.railPosition);
    wrapSwitchAnim_.pos = settings_.wordWrap ? 1.0 : 0.0;
    wrapSwitchAnim_.target = wrapSwitchAnim_.pos;
    syncSwitchAnim_.pos = settings_.syncScroll ? 1.0 : 0.0;
    syncSwitchAnim_.target = syncSwitchAnim_.pos;
    lineWidthSwitchAnim_.pos = settings_.limitLineWidth ? 1.0 : 0.0;
    lineWidthSwitchAnim_.target = lineWidthSwitchAnim_.pos;
    palette_ = buildPaletteForSettings(settings_);
    resolvedFonts_ = resolveFontConfigFast(settings_.fonts);
    px::setGlobalUiFonts(resolvedFonts_.zh, resolvedFonts_.en);
    if (startupProfile_.enabled) {
        startupProfile_.tCtor = qpcNow();
    }
}

void Application::loadAppIcons(UINT dpi) {
    const UINT safeDpi = dpi ? dpi : 96u;
    if (safeDpi == loadedIconDpi_ && iconLarge_ && iconSmall_) {
        if (window_) {
            SendMessageW(window_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconLarge_));
            SendMessageW(window_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall_));
        }
        return;
    }
    const int bigW = metricsForDpi(SM_CXICON, safeDpi);
    const int bigH = metricsForDpi(SM_CYICON, safeDpi);
    const int smW = metricsForDpi(SM_CXSMICON, safeDpi);
    const int smH = metricsForDpi(SM_CYSMICON, safeDpi);

    auto loadAt = [&](int w, int h) -> HICON {
        HICON ico = nullptr;
        if (FAILED(LoadIconWithScaleDown(instance_, MAKEINTRESOURCEW(kAppIconResourceId), w, h, &ico)) || !ico) {
            ico = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(kAppIconResourceId), IMAGE_ICON, w, h, LR_DEFAULTCOLOR));
        }
        return ico;
    };

    HICON newBig = loadAt(bigW, bigH);
    HICON newSmall = loadAt(smW, smH);
    HICON oldBig = iconLarge_;
    HICON oldSmall = iconSmall_;
    if (newBig) iconLarge_ = newBig;
    if (newSmall) iconSmall_ = newSmall;
    loadedIconDpi_ = safeDpi;

    if (window_) {
        if (iconLarge_) SendMessageW(window_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconLarge_));
        if (iconSmall_) SendMessageW(window_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall_));
    }
    if (oldBig && oldBig != iconLarge_) DestroyIcon(oldBig);
    if (oldSmall && oldSmall != iconSmall_) DestroyIcon(oldSmall);
}

Application::~Application() {
    shutdownRequested_.store(true, std::memory_order_release);
    stopPreviewParseWorker();
    vsyncClock_.stop();
    if (startupWorkerThread_.joinable()) {
        startupWorkerThread_.join();
    }
    if (autoHideThread_.joinable()) {
        autoHideThread_.join();
    }
    if (fontVerifyThread_.joinable()) {
        fontVerifyThread_.join();
    }
    if (startupProfile_.enabled && !startupProfile_.logged) {
        flushStartupProfileLog();
    }
    if (frameProfile_.enabled && !frameProfile_.logged) {
        flushFrameProfileLog();
    }
    shutdownSystemFontPrewarm();
    teardownSplitDragOverlay(true);
    releaseEditorNcDib();
    fontPreviewSurface_.reset();
    auto killFont = [](HFONT& f) {
        if (f) { DeleteObject(f); f = nullptr; }
    };
    killFont(displayFont_);
    killFont(titleFont_);
    killFont(uiFont_);
    killFont(uiMediumFont_);
    killFont(uiMediumBoldFont_);
    killFont(uiSmallFont_);
    killFont(uiSmallBoldFont_);
    killFont(uiCaptionFont_);
    killFont(uiMicroFont_);
    if (iconLarge_) DestroyIcon(iconLarge_);
    if (iconSmall_) DestroyIcon(iconSmall_);
}

int Application::run(int show, const std::vector<std::wstring>& initialFiles, SingleInstanceLock startupLock) {
    WNDCLASSEXW wc{sizeof(wc), CS_DBLCLKS, wndProc, 0, 0, instance_, iconLarge_,
        LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, windowClass, iconSmall_};
    RegisterClassExW(&wc);

    WNDCLASSEXW roc{sizeof(roc), CS_HREDRAW | CS_VREDRAW, railOverlayProc, 0, 0, instance_, nullptr,
        LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, railOverlayClass, nullptr};
    RegisterClassExW(&roc);

    POINT cursorPt{};
    GetCursorPos(&cursorPt);
    HMONITOR targetMon = MonitorFromPoint(cursorPt, MONITOR_DEFAULTTONEAREST);
    int targetDpi = std::max(96, static_cast<int>(GetDpiForSystem()));
    RECT workArea{0, 0, 1440, 900};
    if (targetMon) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(targetMon, &mi)) workArea = mi.rcWork;
        targetDpi = monitorDpiForHandle(targetMon, nullptr);
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    }
    const int waW = std::max(320, static_cast<int>(workArea.right - workArea.left));
    const int waH = std::max(240, static_cast<int>(workArea.bottom - workArea.top));
    const int minInitW = MulDiv(960, targetDpi, 96);
    const int minInitH = MulDiv(620, targetDpi, 96);
    const int initW = std::min(waW, std::max(std::min(minInitW, waW), std::min(waW - MulDiv(56, targetDpi, 96), MulDiv(1340, targetDpi, 96))));
    const int initH = std::min(waH, std::max(std::min(minInitH, waH), std::min(waH - MulDiv(56, targetDpi, 96), MulDiv(860, targetDpi, 96))));
    const int initX = std::clamp(static_cast<int>(workArea.left) + (waW - initW) / 2,
        static_cast<int>(workArea.left), std::max(static_cast<int>(workArea.left), static_cast<int>(workArea.right) - initW));
    const int initY = std::clamp(static_cast<int>(workArea.top) + (waH - initH) / 2,
        static_cast<int>(workArea.top), std::max(static_cast<int>(workArea.top), static_cast<int>(workArea.bottom) - initH));

    SetLastError(0);
    // Win32: Omit WS_SYSMENU so Win11 DWM never overlays native caption buttons atop our extended
    // Acrylic frame; Alt+F4 and Alt+Space are handled explicitly in dispatchHotkeyMessage().
    window_ = CreateWindowExW(0, windowClass, L"Edit Markdown",
        (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU) | WS_CLIPCHILDREN, initX, initY, initW, initH, nullptr, nullptr, instance_, this);
    if (!window_) {
        const DWORD winErr = GetLastError();
        startupLock.release();
        if (startupErrorMessage_.empty()) {
            startupErrorMessage_ = std::wstring(tr(
                L"\u65E0\u6CD5\u521B\u5EFA\u5E94\u7528\u4E3B\u7A97\u53E3\uFF08\u9519\u8BEF\u7801 ",
                L"Failed to create the main application window (error ")) +
                std::to_wstring(winErr) +
                tr(L"\uFF09\u3002", L").");
        }
        MessageBoxW(nullptr, startupErrorMessage_.c_str(),
            tr(L"Edit Markdown - \u542F\u52A8\u5931\u8D25", L"Edit Markdown - Startup Failed"),
            MB_OK | MB_ICONERROR);
        return 1;
    }

    // Win32: Allow lower-integrity Explorer/shell instances to forward file-open WM_COPYDATA payloads.
    ChangeWindowMessageFilterEx(window_, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    startupLock.release();
    if (startupProfile_.enabled) {
        startupProfile_.tCreateWnd = qpcNow();
    }

    SetWindowPos(window_, nullptr, 0, 0, 0, 0,
        SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    updateTitle();
    updateMetrics();
    pendingStartupFiles_.clear();
    for (const auto& f : initialFiles) {
        if (!f.empty()) {
            pendingStartupFiles_.push_back(f);
        }
    }
    if (startupProfile_.enabled) {
        startupProfile_.initialFileCount = pendingStartupFiles_.size();
    }
    if (preview_) {
        if (pendingStartupFiles_.empty()) {
            previewView_.setMarkdown("");
        } else {
            previewView_.setLoadingPlaceholder(true);
        }
    }
    if (!initialLayoutDone_) {
        layout();
    }
    preparePaneReveal(false);

    // Win32: Cloak the window during ShowWindow + initial paint so the first visible
    // frame already contains the custom frame, active tab, and painted child panes.
    struct ScopedWindowCloak {
        HWND hwnd = nullptr;
        bool cloaked = false;
        ScopedWindowCloak(HWND target, bool enable) noexcept : hwnd(target) {
            if (enable && hwnd && IsWindow(hwnd)) {
                const BOOL cloakTrue = TRUE;
                cloaked = SUCCEEDED(DwmSetWindowAttribute(hwnd, kDwmCloak, &cloakTrue, sizeof(cloakTrue)));
            }
        }
        void uncloak() noexcept {
            if (cloaked && hwnd && IsWindow(hwnd)) {
                const BOOL cloakFalse = FALSE;
                DwmSetWindowAttribute(hwnd, kDwmCloak, &cloakFalse, sizeof(cloakFalse));
            }
            cloaked = false;
        }
        ~ScopedWindowCloak() { uncloak(); }
        ScopedWindowCloak(const ScopedWindowCloak&) = delete;
        ScopedWindowCloak& operator=(const ScopedWindowCloak&) = delete;
    };

    const bool shouldCloak = (show != SW_HIDE && show != SW_SHOWMINIMIZED &&
                              show != SW_MINIMIZE && show != SW_SHOWMINNOACTIVE);
    ScopedWindowCloak cloakGuard(window_, shouldCloak);

    inStartupShowWindow_ = true;
    ShowWindow(window_, show);
    inStartupShowWindow_ = false;

    if (window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
        RECT client{};
        if (GetClientRect(window_, &client) && client.right > 0 && client.bottom > 0) {
            if (!initialLayoutDone_ || lastLayoutClientW_ != client.right || lastLayoutClientH_ != client.bottom) {
                layout();
            }
            InvalidateRect(window_, nullptr, FALSE);
            UpdateWindow(window_);
        }
        completePaneReveal(false, false);
        if (startupProfile_.enabled) {
            startupProfile_.tFirstPaint = qpcNow();
        }
    }

    if (cloakGuard.cloaked) {
        cloakGuard.uncloak();
    }
    if (startupProfile_.enabled) {
        startupProfile_.tUncloak = qpcNow();
        if (startupProfile_.tFirstPaint == 0) {
            startupProfile_.tFirstPaint = startupProfile_.tUncloak;
        }
    }

    if (window_ && IsWindow(window_)) {
        if (backdropSupported_ && !backdropApplied_) {
            if (startupProfile_.enabled) {
                startupProfile_.backdropExpected = true;
            }
            PostMessageW(window_, WM_APPLY_BACKDROP, 0, 0);
        }
        PostMessageW(window_, WM_DEFERRED_STARTUP, 0, 0);
    }

    externalOpenReady_ = true;
    if (pendingExternalActivate_ || !pendingExternalFiles_.empty()) {
        PostMessageW(window_, WM_OPEN_EXTERNAL_FILES, 0, 0);
    }

    if (window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
        if (previewUnavailable_ && !previewUnavailableNotified_) {
            notifyPreviewUnavailable();
        }
    }

    if (startupProfile_.enabled) {
        startupProfile_.tMsgLoop = qpcNow();
        recordStartupModulesAtMsgLoop();
    }

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (recordingAction_ != HotkeyAction::None && handleHotkeyRecordMessage(message)) continue;
        if (dispatchHotkeyMessage(message)) continue;
        if (message.message == WM_MOUSEWHEEL && !settingsPageVisible_ &&
            (message.hwnd == editor_ || message.hwnd == preview_) &&
            (GetKeyState(VK_CONTROL) & 0x8000) == 0) {
            const ScrollPane pane = (message.hwnd == preview_) ? ScrollPane::Preview : ScrollPane::Editor;
            if (paneScrollbar(pane).canScroll) {
                wakePaneScrollbar(pane, true);
            }
        }
        if (pageAnimActive_ && message.message == WM_KEYDOWN && message.hwnd == window_ &&
            (GetKeyState(VK_MENU) & 0x8000) == 0 &&
            !HotkeyManager::isModifierVk(static_cast<uint16_t>(message.wParam))) {
            stopPageAnimation(true, true);
            HWND focused = GetFocus();
            if (focused && IsChild(window_, focused)) {
                message.hwnd = focused;
            }
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}

// ----------------------------------------------------------------------------
// [SECTION:WNDPROC_THUNKS_AND_EDITOR_SUBCLASS] Static WndProc thunks and Scintilla NC alpha patch
// ----------------------------------------------------------------------------

LRESULT CALLBACK Application::wndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->window_ = hwnd;
    }
    const LRESULT res = app ? app->handle(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (app && app->window_ == hwnd) app->window_ = nullptr;
    }
    return res;
}

LRESULT CALLBACK Application::settingsProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->settingsPage_ = hwnd;
    }
    const LRESULT res = app ? app->handleSettings(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (app && app->settingsPage_ == hwnd) app->settingsPage_ = nullptr;
    }
    return res;
}

LRESULT CALLBACK Application::toastProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->toast_ = hwnd;
    }
    const LRESULT res = app ? app->handleToast(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (app && app->toast_ == hwnd) app->toast_ = nullptr;
    }
    return res;
}

LRESULT CALLBACK Application::fontPopoverProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->fontPopover_ = hwnd;
    }
    const LRESULT res = app ? app->handleFontPopover(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (app && app->fontPopover_ == hwnd) app->fontPopover_ = nullptr;
    }
    return res;
}

LRESULT CALLBACK Application::tabDropdownProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->tabDropdown_ = hwnd;
    }
    const LRESULT res = app ? app->handleTabDropdown(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (app && app->tabDropdown_ == hwnd) app->tabDropdown_ = nullptr;
    }
    return res;
}

LRESULT CALLBACK Application::railOverlayProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->railOverlay_ = hwnd;
    }
    const LRESULT res = app ? app->handleRailOverlay(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (app && app->railOverlay_ == hwnd) app->railOverlay_ = nullptr;
    }
    return res;
}

LRESULT CALLBACK Application::tooltipProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->tooltip_ = hwnd;
    }
    const LRESULT res = app ? app->handleTooltip(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (app && app->tooltip_ == hwnd) app->tooltip_ = nullptr;
    }
    return res;
}

LRESULT CALLBACK Application::editorSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR refData) {
    auto* app = reinterpret_cast<Application*>(refData);
    auto isScrollClaimKey = [](WPARAM vk) -> bool {
        switch (vk) {
        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL:
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:
        case VK_LWIN:
        case VK_RWIN:
        case VK_CAPITAL:
        case VK_NUMLOCK:
        case VK_SCROLL:
        case VK_ESCAPE:
            return false;
        default:
            return true;
        }
    };
    if (app && ((msg == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) == 0) ||
                (msg == WM_KEYDOWN && isScrollClaimKey(wParam)) ||
                msg == WM_VSCROLL || msg == WM_LBUTTONDOWN)) {
        app->claimScrollSyncLeader(ScrollPane::Editor);
    }
    if (msg == WM_MOUSEWHEEL && app && !app->settingsPageVisible_ &&
        (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0) {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta != 0) {
            app->applyFontSizePt(app->settings_.fontSizePt + (delta > 0 ? 1 : -1), true);
        }
        return 0;
    }
    if (msg == WM_PAINT && app) {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const bool hadUpdate = (GetUpdateRect(hwnd, nullptr, FALSE) != FALSE);
        const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        if (hadUpdate && rc.right > rc.left && rc.bottom > rc.top &&
            GetUpdateRect(hwnd, nullptr, FALSE) == FALSE) {
            ++app->editorPaintSeq_;
            app->editorLastPaintW_ = static_cast<int>(rc.right - rc.left);
            app->editorLastPaintH_ = static_cast<int>(rc.bottom - rc.top);
        }
        return res;
    }
    if (msg == WM_NCPAINT && app && (app->acrylicBackdrop_ || app->forceOpaqueBackdropPaint_) && !app->settings_.wordWrap &&
        (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_HSCROLL) != 0) {
        const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        app->fixEditorNcHScrollAlpha(hwnd);
        return res;
    }
    if (msg == WM_NCDESTROY) {
        if (app) {
            app->editorSubclassInstalled_ = false;
        }
        RemoveWindowSubclass(hwnd, editorSubclassProc, subclassId);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void Application::releaseEditorNcDib() {
    if (editorNcMemDc_) {
        if (editorNcOldBmp_) {
            SelectObject(editorNcMemDc_, editorNcOldBmp_);
            editorNcOldBmp_ = nullptr;
        }
        DeleteDC(editorNcMemDc_);
        editorNcMemDc_ = nullptr;
    }
    if (editorNcDib_) {
        DeleteObject(editorNcDib_);
        editorNcDib_ = nullptr;
    }
    editorNcBits_ = nullptr;
    editorNcW_ = 0;
    editorNcH_ = 0;
}

// Win32: Under DWM extended glass (Acrylic), GDI draws the classic horizontal scrollbar
// with alpha=0, making it punch transparent holes through the editor. Copy the NC strip
// into a 32-bpp DIB, OR alpha to 0xFF (SSE2 fast path), and blit it back.
void Application::fixEditorNcHScrollAlpha(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    RECT winRc{};
    RECT cliRc{};
    if (!GetWindowRect(hwnd, &winRc) || !GetClientRect(hwnd, &cliRc)) return;
    const int winW = static_cast<int>(winRc.right - winRc.left);
    const int winH = static_cast<int>(winRc.bottom - winRc.top);
    const int cliH = static_cast<int>(cliRc.bottom - cliRc.top);
    POINT cliOrigin{0, 0};
    ClientToScreen(hwnd, &cliOrigin);
    const int ncTop = static_cast<int>(cliOrigin.y - winRc.top);
    const int hScrollTop = ncTop + cliH;
    const int hScrollH = winH - hScrollTop;
    if (winW <= 0 || hScrollH <= 0) return;

    HDC winDc = GetWindowDC(hwnd);
    if (!winDc) return;

    const bool ncOversized = (editorNcW_ > 512 && winW * 3 < editorNcW_ * 2);
    if (!editorNcMemDc_ || !editorNcDib_ || !editorNcBits_ || winW > editorNcW_ || hScrollH > editorNcH_ || ncOversized) {
        releaseEditorNcDib();
        editorNcMemDc_ = CreateCompatibleDC(winDc);
        if (editorNcMemDc_) {
            const int allocW = ((winW + 63) / 64) * 64;
            const int allocH = ((hScrollH + 31) / 32) * 32;
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = allocW;
            bmi.bmiHeader.biHeight = -allocH;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            editorNcDib_ = CreateDIBSection(editorNcMemDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (editorNcDib_ && bits) {
                editorNcOldBmp_ = static_cast<HBITMAP>(SelectObject(editorNcMemDc_, editorNcDib_));
                editorNcBits_ = static_cast<uint32_t*>(bits);
                editorNcW_ = allocW;
                editorNcH_ = allocH;
            } else {
                releaseEditorNcDib();
            }
        }
    }

    if (editorNcMemDc_ && editorNcBits_) {
        if (BitBlt(editorNcMemDc_, 0, 0, winW, hScrollH, winDc, 0, hScrollTop, SRCCOPY) != FALSE) {
            GdiFlush();
#if MOYING_APP_HAS_SSE2
            const __m128i alphaOr = _mm_set1_epi32(static_cast<int>(0xFF000000u));
#endif
            for (int y = 0; y < hScrollH; ++y) {
                uint32_t* row = editorNcBits_ + static_cast<size_t>(y) * static_cast<size_t>(editorNcW_);
                int x = 0;
#if MOYING_APP_HAS_SSE2
                for (; x + 4 <= winW; x += 4) {
                    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(row + x), _mm_or_si128(v, alphaOr));
                }
#endif
                for (; x < winW; ++x) {
                    row[x] |= 0xFF000000u;
                }
            }
            BitBlt(winDc, 0, hScrollTop, winW, hScrollH, editorNcMemDc_, 0, 0, SRCCOPY);
        }
    }
    ReleaseDC(hwnd, winDc);
}

// ----------------------------------------------------------------------------
// [SECTION:DWM_BACKDROP_AND_PANE_REVEAL] DWM attributes, deferred Acrylic backdrop, and verified pane reveal
// ----------------------------------------------------------------------------

void Application::applyDwmAttributes() {
    if (!window_) return;
    const bool needInit = !appliedDwmInit_;
    const bool darkChanged = (palette_.dark != appliedDwmDark_);
    const bool acrylicChanged = (acrylicBackdrop_ != appliedDwmAcrylic_);
    if (!needInit && !darkChanged && !acrylicChanged) {
        previewView_.setRequireOpaqueAlpha(acrylicBackdrop_);
        if (editor_) {
            sciSend(SCI_WIN_SET_OPAQUE_ALPHA, acrylicBackdrop_ ? 1 : 0, 0);
        }
        return;
    }

    if (needInit) {
        WTA_OPTIONS wta{};
        wta.dwFlags = WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON;
        wta.dwMask = WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON;
        SetWindowThemeAttribute(window_, WTA_NONCLIENT, &wta, sizeof(wta));
    }

    if (needInit || darkChanged) {
        const BOOL useDark = palette_.dark ? TRUE : FALSE;
        DwmSetWindowAttribute(window_, kDwmUseImmersiveDarkMode, &useDark, sizeof(useDark));
    }

    if (needInit || acrylicChanged) {
        const DWORD corner = kDwmCornerRound;
        const HRESULT cornerHr = DwmSetWindowAttribute(window_, kDwmWindowCornerPreference, &corner, sizeof(corner));
        if (FAILED(cornerHr)) {
            backdropSupported_ = false;
            backdropApplied_ = false;
            acrylicBackdrop_ = false;
            appliedDwmMaterial_ = BackdropMaterial::Solid;
            const MARGINS margins{0, 0, 1, 0};
            DwmExtendFrameIntoClientArea(window_, &margins);
        } else {
            if (needInit) {
                backdropSupported_ = isWindows11SystemBackdropSupported();
            }
            if (!backdropSupported_) {
                backdropApplied_ = false;
                acrylicBackdrop_ = false;
                appliedDwmMaterial_ = BackdropMaterial::Solid;
                const MARGINS margins{0, 0, 1, 0};
                DwmExtendFrameIntoClientArea(window_, &margins);
            } else if (!backdropApplied_) {
                acrylicBackdrop_ = false;
                appliedDwmMaterial_ = BackdropMaterial::Solid;
                const MARGINS margins{0, 0, 1, 0};
                DwmExtendFrameIntoClientArea(window_, &margins);
                if (settings_.backdropMaterial == BackdropMaterial::Solid) {
                    backdropApplied_ = true;
                }
            }
        }
    }

    appliedDwmInit_ = true;
    appliedDwmDark_ = palette_.dark;
    appliedDwmAcrylic_ = acrylicBackdrop_;
    previewView_.setRequireOpaqueAlpha(acrylicBackdrop_);
    if (editor_) {
        sciSend(SCI_WIN_SET_OPAQUE_ALPHA, acrylicBackdrop_ ? 1 : 0, 0);
        syncEditorBufferedDraw();
    }
}

// Perf: Defer Win11 native Mica/Acrylic backdrop and full-sheet glass until after the first
// uncloaked frame is on screen to avoid DWM shader/backdrop stall during cold startup.
void Application::applyDeferredBackdrop() {
    if (!window_ || !IsWindow(window_) || windowClosing_ || !backdropSupported_ || backdropApplied_) {
        return;
    }
    if (settings_.backdropMaterial == BackdropMaterial::Solid) {
        backdropApplied_ = true;
        acrylicBackdrop_ = false;
        appliedDwmAcrylic_ = false;
        appliedDwmMaterial_ = BackdropMaterial::Solid;
        return;
    }
    applyBackdropMaterial(settings_.backdropMaterial);
}

bool Application::applyBackdropMaterial(BackdropMaterial material) {
    if (!window_ || !IsWindow(window_) || windowClosing_ || !backdropSupported_) {
        return false;
    }
    const bool wantGlass = (material != BackdropMaterial::Solid);
    const bool prevGlass = acrylicBackdrop_;
    const DWORD backdrop = dwmBackdropForMaterial(material);
    const bool windowDrawable = IsWindowVisible(window_) && !IsIconic(window_);

    if (wantGlass != prevGlass) {
        if (subPageAnimActive_) stopSubPageAnimation(true);
        if (pageAnimActive_) stopPageAnimation(true, false);
        pageEditSnapValid_ = false;
        pageSettingsSnapValid_ = false;
    }

    auto repaintBackdropSurfaces = [&](bool includePanes) {
        if (!windowDrawable) return;
        if (includePanes) {
            if (editor_ && IsWindowVisible(editor_)) {
                RedrawWindow(editor_, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_UPDATENOW);
            }
            if (preview_ && IsWindowVisible(preview_)) {
                InvalidateRect(preview_, nullptr, FALSE);
                UpdateWindow(preview_);
            }
        }
        InvalidateRect(window_, nullptr, FALSE);
        if (settingsPage_ && IsWindowVisible(settingsPage_)) {
            InvalidateRect(settingsPage_, nullptr, FALSE);
        }
        UpdateWindow(window_);
        if (settingsPage_ && IsWindowVisible(settingsPage_)) {
            UpdateWindow(settingsPage_);
        }
        GdiFlush();
    };

    auto rollbackToSolid = [&]() {
        if (prevGlass && windowDrawable) {
            acrylicBackdrop_ = false;
            forceOpaqueBackdropPaint_ = true;
            settingsBufClean_ = false;
            settingsBufContentValid_ = false;
            repaintBackdropSurfaces(false);
            DwmFlush();
        }
        backdropSupported_ = false;
        backdropApplied_ = false;
        acrylicBackdrop_ = false;
        forceOpaqueBackdropPaint_ = false;
        appliedDwmAcrylic_ = false;
        appliedDwmMaterial_ = BackdropMaterial::Solid;
        const MARGINS margins{0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(window_, &margins);
        const DWORD noneBackdrop = kDwmBackdropNone;
        DwmSetWindowAttribute(window_, kDwmSystemBackdropType, &noneBackdrop, sizeof(noneBackdrop));
        if (windowDrawable) {
            DwmFlush();
        }
        previewView_.setRequireOpaqueAlpha(false);
        if (editor_) {
            sciSend(SCI_WIN_SET_OPAQUE_ALPHA, 0, 0);
            syncEditorBufferedDraw();
            releaseEditorNcDib();
        }
        settingsLayoutValid_ = false;
        settingsBufClean_ = false;
        settingsBufContentValid_ = false;
        mainBuffer_.reset();
        mainLocalDirtyBuf_.reset();
        settingsBuffer_.reset();
        if (windowDrawable) {
            if (settingsPage_ && IsWindowVisible(settingsPage_)) {
                RECT rc{};
                GetClientRect(settingsPage_, &rc);
                layoutSettings(rc);
            }
            repaintBackdropSurfaces(false);
        }
    };

    if (!wantGlass) {
        // Win11 DWM: Under extended glass, transparent background areas hold 0x00000000 (black, alpha=0).
        // Paint opaque canvasBg with alpha=0xFF first while glass is still active and flush DWM so
        // shrinking margins and switching DWMSBT to NONE never expose black pixels.
        if (prevGlass && windowDrawable) {
            acrylicBackdrop_ = false;
            forceOpaqueBackdropPaint_ = true;
            settingsBufClean_ = false;
            settingsBufContentValid_ = false;
            repaintBackdropSurfaces(false);
            DwmFlush();
        }

        const MARGINS margins{0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(window_, &margins);
        const HRESULT backdropHr = DwmSetWindowAttribute(window_, kDwmSystemBackdropType, &backdrop, sizeof(backdrop));
        if (windowDrawable) {
            DwmFlush();
        }

        forceOpaqueBackdropPaint_ = false;
        acrylicBackdrop_ = false;
        appliedDwmAcrylic_ = false;
        appliedDwmMaterial_ = BackdropMaterial::Solid;
        backdropApplied_ = SUCCEEDED(backdropHr);
        if (FAILED(backdropHr)) {
            backdropSupported_ = false;
        }

        if (prevGlass) {
            previewView_.setRequireOpaqueAlpha(false);
            if (editor_) {
                sciSend(SCI_WIN_SET_OPAQUE_ALPHA, 0, 0);
                syncEditorBufferedDraw();
                releaseEditorNcDib();
            }
            mainBuffer_.reset();
            mainLocalDirtyBuf_.reset();
            settingsBuffer_.reset();
        }
        settingsBufClean_ = false;
        settingsBufContentValid_ = false;

        if (!prevGlass && windowDrawable) {
            repaintBackdropSurfaces(false);
        }
        return SUCCEEDED(backdropHr);
    }

    if (prevGlass) {
        // Mica <-> Acrylic: extended margins and alpha-aware buffers are already active;
        // swap only the system backdrop type and let DWM commit cleanly.
        const HRESULT backdropHr = DwmSetWindowAttribute(window_, kDwmSystemBackdropType, &backdrop, sizeof(backdrop));
        if (FAILED(backdropHr)) {
            rollbackToSolid();
            return false;
        }
        backdropApplied_ = true;
        acrylicBackdrop_ = true;
        appliedDwmAcrylic_ = true;
        appliedDwmMaterial_ = material;
        settingsBufClean_ = false;
        if (windowDrawable) {
            DwmFlush();
            if (settingsPage_ && IsWindowVisible(settingsPage_) && !backdropAnimActive_) {
                invalidateSettingsContentRect(settingsBackdropSegRect_);
                UpdateWindow(settingsPage_);
            }
        }
        return true;
    }

    // Solid -> Glass (Mica / Acrylic):
    // 1. Pre-paint window, settings page, and visible panes with opaque alpha=0xFF while still in Solid
    //    margins so extending glass never exposes stale alpha=0x00 GDI pixels.
    // 2. Enable DWM system backdrop + full-sheet glass margins and DwmFlush() so DWM commits the new
    //    Mica/Acrylic backdrop layer behind the opaque canvasBg cover.
    // 3. Reuse the already alphaAware buffers to paint transparent glass areas in one VBlank.
    previewView_.setRequireOpaqueAlpha(true);
    if (editor_) {
        sciSend(SCI_WIN_SET_OPAQUE_ALPHA, 1, 0);
        syncEditorBufferedDraw();
    }
    if (windowDrawable) {
        acrylicBackdrop_ = false;
        forceOpaqueBackdropPaint_ = true;
        settingsBufClean_ = false;
        settingsBufContentValid_ = false;
        repaintBackdropSurfaces(true);
        DwmFlush();
    }

    const HRESULT backdropHr = DwmSetWindowAttribute(window_, kDwmSystemBackdropType, &backdrop, sizeof(backdrop));
    if (FAILED(backdropHr)) {
        rollbackToSolid();
        return false;
    }

    const COLORREF defColor = kDwmColorDefault;
    DwmSetWindowAttribute(window_, kDwmCaptionColor, &defColor, sizeof(defColor));
    DwmSetWindowAttribute(window_, kDwmTextColor, &defColor, sizeof(defColor));
    const MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(window_, &margins);
    if (windowDrawable) {
        DwmFlush();
    }

    forceOpaqueBackdropPaint_ = false;
    backdropApplied_ = true;
    acrylicBackdrop_ = true;
    appliedDwmAcrylic_ = true;
    appliedDwmMaterial_ = material;
    settingsBufClean_ = false;
    settingsBufContentValid_ = false;

    if (windowDrawable) {
        repaintBackdropSurfaces(false);
    } else {
        mainBuffer_.reset();
        mainLocalDirtyBuf_.reset();
        settingsBuffer_.reset();
    }
    return true;
}

bool Application::fillPaneThemeFallback(HWND pane) const {
    if (!pane || !IsWindow(pane)) return false;
    RECT rc{};
    if (!GetClientRect(pane, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) return false;
    HDC dc = GetDC(pane);
    if (!dc) return false;
    bool ok = false;
    if (acrylicBackdrop_) {
        ok = px::fillSolidOpaque(dc, rc, palette_.cardBg);
    } else {
        const COLORREF prevBg = SetBkColor(dc, palette_.cardBg);
        if (prevBg != CLR_INVALID) {
            ok = (ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &rc, nullptr, 0, nullptr) != FALSE);
            SetBkColor(dc, prevBg);
        }
    }
    ReleaseDC(pane, dc);
    return ok;
}

void Application::preparePaneReveal(bool hideUnusedPanes) {
    if (window_) {
        KillTimer(window_, TIMER_PANE_REVEAL);
    }
    paneRevealPending_ = true;
    paneRevealRetries_ = 0;
    editorRevealDone_ = false;
    previewRevealDone_ = false;

    const bool wantEditor = !settingsPageVisible_ && settings_.viewMode != ViewMode::Preview &&
        editor_ && IsWindow(editor_);
    const bool wantPreview = !settingsPageVisible_ && settings_.viewMode != ViewMode::Editor &&
        preview_ && IsWindow(preview_);

    auto preparePane = [hideUnusedPanes](HWND pane, bool wanted, bool& revealDone) {
        if (!pane || !IsWindow(pane)) {
            revealDone = true;
            return;
        }
        if (!wanted) {
            if (hideUnusedPanes && (GetWindowLongPtrW(pane, GWL_STYLE) & WS_VISIBLE) != 0) {
                SetWindowPos(pane, nullptr, 0, 0, 0, 0,
                    SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
            }
            revealDone = true;
        }
    };

    preparePane(editor_, wantEditor, editorRevealDone_);
    preparePane(preview_, wantPreview, previewRevealDone_);
}

bool Application::preparePaneForReveal(HWND pane, bool isPreview) {
    if (!pane || !IsWindow(pane)) return false;
    RECT rc{};
    if (!GetClientRect(pane, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
        return false;
    }
    const int curW = static_cast<int>(rc.right - rc.left);
    const int curH = static_cast<int>(rc.bottom - rc.top);
    if (isPreview) {
        return previewView_.prepareForReveal();
    }
    if (sciSend(SCI_WIN_PREPARE_REVEAL, 0, 0) != 0) {
        ++editorPaintSeq_;
        editorLastPaintW_ = curW;
        editorLastPaintH_ = curH;
        return true;
    }
    return false;
}

bool Application::paintAndVerifyPane(HWND pane, bool isPreview) {
    if (!pane || !IsWindow(pane)) return true;
    RECT rc{};
    if (!GetClientRect(pane, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
        return false;
    }
    const int curW = static_cast<int>(rc.right - rc.left);
    const int curH = static_cast<int>(rc.bottom - rc.top);

    if (isPreview) {
        const uint64_t beforeSeq = previewView_.committedPaintSeq();
        const BOOL rwOk = RedrawWindow(pane, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        const bool noPendingUpdate = (GetUpdateRect(pane, nullptr, FALSE) == FALSE);
        if (rwOk && noPendingUpdate &&
            previewView_.committedPaintSeq() > beforeSeq &&
            previewView_.hasCommittedFrameForSize(curW, curH)) {
            return true;
        }
        fillPaneThemeFallback(pane);
        return false;
    }

    const uint64_t beforeSeq = editorPaintSeq_;
    const BOOL rwOk = RedrawWindow(pane, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_UPDATENOW);
    const bool noPendingUpdate = (GetUpdateRect(pane, nullptr, FALSE) == FALSE);
    const bool painted = editorSubclassInstalled_
        ? ((editorPaintSeq_ > beforeSeq) && editorLastPaintW_ == curW && editorLastPaintH_ == curH)
        : (rwOk != FALSE);
    if (rwOk && noPendingUpdate && painted) {
        return true;
    }
    fillPaneThemeFallback(pane);
    return false;
}

// Invariant: Child panes (Scintilla + Direct2D preview) are verified to have committed a
// paint matching their current client dimensions before clearing paneRevealPending_; on
// failure, retry up to kMaxPaneRevealRetries with theme-colored fallback fill to prevent white flashes.
void Application::completePaneReveal(bool isRetry, bool repaintMainFrame) {
    if (!paneRevealPending_) return;
    if (!window_ || !IsWindow(window_) || !IsWindowVisible(window_) || IsIconic(window_)) return;
    KillTimer(window_, TIMER_PANE_REVEAL);

    if (settingsPageVisible_ || pageAnimActive_) {
        paneRevealPending_ = false;
        paneRevealRetries_ = 0;
        return;
    }

    RECT client{};
    if (!GetClientRect(window_, &client) || client.right <= 0 || client.bottom <= 0) return;
    if (!initialLayoutDone_ || lastLayoutClientW_ != client.right || lastLayoutClientH_ != client.bottom) {
        layout();
    }

    if (!isRetry && repaintMainFrame) {
        InvalidateRect(window_, nullptr, FALSE);
        UpdateWindow(window_);
    }

    const bool wantEditor = (settings_.viewMode != ViewMode::Preview) &&
        editor_ && IsWindow(editor_) && ((GetWindowLongPtrW(editor_, GWL_STYLE) & WS_VISIBLE) != 0);
    const bool wantPreview = (settings_.viewMode != ViewMode::Editor) &&
        preview_ && IsWindow(preview_) && ((GetWindowLongPtrW(preview_, GWL_STYLE) & WS_VISIBLE) != 0);

    if (!wantEditor) editorRevealDone_ = true;
    if (!wantPreview) previewRevealDone_ = true;

    bool allDone = true;
    auto revealVisiblePane = [&](HWND pane, bool isPreview, bool wanted, bool& revealDone) {
        if (!wanted || revealDone) return;
        if (paintAndVerifyPane(pane, isPreview)) {
            revealDone = true;
        } else {
            allDone = false;
        }
    };

    revealVisiblePane(editor_, false, wantEditor, editorRevealDone_);
    revealVisiblePane(preview_, true, wantPreview, previewRevealDone_);

    if (allDone) {
        paneRevealPending_ = false;
        paneRevealRetries_ = 0;
        if (wantEditor && editor_ && GetActiveWindow() == window_ && GetFocus() != editor_) {
            SetFocus(editor_);
        }
        if (railOverlayShown_) {
            repositionRailOverlay();
        }
        return;
    }

    if (paneRevealRetries_ < kMaxPaneRevealRetries) {
        ++paneRevealRetries_;
        const UINT delayMs = (paneRevealRetries_ == 1) ? 16u : 32u;
        if (SetTimer(window_, TIMER_PANE_REVEAL, delayMs, nullptr) != 0) {
            return;
        }
    }

    auto forceRevealFallback = [this](HWND pane, bool wanted, bool& revealDone) {
        if (!wanted || revealDone) return;
        fillPaneThemeFallback(pane);
        if (pane && IsWindow(pane)) {
            InvalidateRect(pane, nullptr, FALSE);
        }
        revealDone = true;
    };
    forceRevealFallback(editor_, wantEditor, editorRevealDone_);
    forceRevealFallback(preview_, wantPreview, previewRevealDone_);
    paneRevealPending_ = false;
    paneRevealRetries_ = 0;
    if (wantEditor && editor_ && GetActiveWindow() == window_ && GetFocus() != editor_) {
        SetFocus(editor_);
    }
    if (railOverlayShown_) {
        repositionRailOverlay();
    }
}

void Application::applyViewModeLayoutSynced() {
    if (!window_ || !IsWindow(window_) || !IsWindowVisible(window_) || IsIconic(window_)) {
        layout();
        if (settings_.viewMode != ViewMode::Editor) refreshPreview();
        return;
    }

    preparePaneReveal(true);

    if (settings_.viewMode == ViewMode::Editor) {
        std::vector<unsigned char>().swap(styles_);
    } else if (settings_.viewMode == ViewMode::Preview) {
        std::vector<unsigned char>().swap(styles_);
    }

    if (settings_.viewMode != ViewMode::Editor && preview_) {
        KillTimer(window_, TIMER_PREVIEW_DEBOUNCE);
        if (activeTabPtr()) {
            refreshPreview();
        } else {
            previewPendingSync_ = false;
        }
    }

    layout();

    if (settings_.viewMode != ViewMode::Editor && preview_ && editor_ && settings_.syncScroll) {
        syncPreviewToEditor(false);
        updateWorkspaceScrollbars(false);
    }

    completePaneReveal(false, true);
}

// ----------------------------------------------------------------------------
// [SECTION:DEFERRED_STARTUP_WORKERS_AND_PROFILING] Background I/O/font/appbar workers and startup profiler
// ----------------------------------------------------------------------------

void Application::startDeferredFontVerification() {
    if (!window_ || settings_.fonts.isAllDefault() || shutdownRequested_.load(std::memory_order_acquire)) {
        return;
    }
    if (fontVerifyThread_.joinable()) {
        fontVerifyThread_.join();
    }
    const FontConfig cfg = settings_.fonts;
    const uint64_t gen = ++fontVerifyGen_;
    const HWND targetHwnd = window_;
    fontVerifyThread_ = std::thread([this, targetHwnd, cfg, gen]() {
        ResolvedFonts verified = resolveFontConfig(cfg);
        if (shutdownRequested_.load(std::memory_order_acquire)) return;
        {
            std::lock_guard<std::mutex> lock(fontVerifyMutex_);
            pendingVerifiedFonts_ = std::move(verified);
        }
        PostMessageW(targetHwnd, WM_FONT_VERIFY_READY, static_cast<WPARAM>(gen), 0);
    });
}

void Application::startDeferredStartupIoWorker() {
    if (!window_ || shutdownRequested_.load(std::memory_order_acquire)) {
        return;
    }
    if (startupWorkerThread_.joinable()) {
        startupWorkerThread_.join();
    }
    std::vector<std::wstring> filesToLoad;
    filesToLoad.swap(pendingStartupFiles_);
    startupFilesAllDone_ = filesToLoad.empty();
    const std::wstring hotkeysPath = hotkeysPath_;
    const std::wstring legacyHotkeysPath = resolveHotkeysFilePath(executableDirectory(), {}, false);
    const HWND targetHwnd = window_;
    const bool englishUi = isEnglishUi();

    startupWorkerThread_ = std::thread([this, targetHwnd, hotkeysPath, legacyHotkeysPath, files = std::move(filesToLoad), englishUi]() {
        if (!hotkeysPath.empty() && !shutdownRequested_.load(std::memory_order_acquire)) {
            HANDLE file = CreateFileW(hotkeysPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE && !legacyHotkeysPath.empty() && legacyHotkeysPath != hotkeysPath) {
                file = CreateFileW(legacyHotkeysPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
            if (file != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz{};
                if (GetFileSizeEx(file, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 4 * 1024 * 1024) {
                    std::string content(static_cast<size_t>(sz.QuadPart), '\0');
                    DWORD totalRead = 0;
                    while (totalRead < content.size()) {
                        DWORD chunk = 0;
                        const DWORD toRead = static_cast<DWORD>(content.size() - totalRead);
                        if (!ReadFile(file, content.data() + totalRead, toRead, &chunk, nullptr) || chunk == 0) {
                            break;
                        }
                        totalRead += chunk;
                    }
                    content.resize(totalRead);
                    if (!content.empty() && !shutdownRequested_.load(std::memory_order_acquire)) {
                        {
                            std::lock_guard<std::mutex> lock(startupIoMutex_);
                            pendingHotkeysJson_ = std::move(content);
                            hasPendingHotkeysJson_ = true;
                        }
                        PostMessageW(targetHwnd, WM_HOTKEYS_LOADED, 0, 0);
                    }
                }
                CloseHandle(file);
            }
        }

        for (size_t i = 0; i < files.size(); ++i) {
            if (shutdownRequested_.load(std::memory_order_acquire)) return;
            StartupFileLoadResult res{};
            res.requestId = static_cast<uint64_t>(i + 1);
            res.rawPath = files[i];
            res.canonicalPath = resolveLaunchFilePath(files[i], true);
            res.ok = readDocument(res.canonicalPath, res.doc, res.error);
            if (shutdownRequested_.load(std::memory_order_acquire)) return;
            if (res.ok) {
                const size_t docBytes = res.doc.utf8.size();
                // Perf: For large/huge files (> 2 MiB), skip eager full-document parse & full-document
                // syntax lexing on startup so the editor opens immediately and uses viewport-windowed protection.
                if (!shouldForceAsyncPreview(docBytes)) {
                    res.parsed = parseMarkdownDocument(res.doc.utf8, englishUi);
                }
                if (!shouldUseWindowedSyntax(docBytes)) {
                    highlightInto(res.doc.utf8, res.styles);
                }
            }
            if (shutdownRequested_.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lock(startupIoMutex_);
                completedStartupFiles_.push_back(std::move(res));
            }
            PostMessageW(targetHwnd, WM_STARTUP_FILE_READY, 0, 0);
        }

        if (!files.empty() && !shutdownRequested_.load(std::memory_order_acquire)) {
            PostMessageW(targetHwnd, WM_STARTUP_FILES_DONE, 0, 0);
        }

        if (!shutdownRequested_.load(std::memory_order_acquire)) {
            ensureCurrentUserMarkdownFileAssociations(englishUi);
        }
    });
}

void Application::handleHotkeysLoaded() {
    if (windowClosing_) return;
    std::string json;
    bool hasJson = false;
    {
        std::lock_guard<std::mutex> lock(startupIoMutex_);
        if (hasPendingHotkeysJson_) {
            json = std::move(pendingHotkeysJson_);
            pendingHotkeysJson_.clear();
            hasPendingHotkeysJson_ = false;
            hasJson = true;
        }
    }
    if (!hasJson || json.empty() || hotkeysUserModified_) return;
    if (hotkeys_.loadFromJson(json) && settingsPageVisible_ && settingsPage_ && settingsSubPage_ == SettingsSubPage::Hotkeys) {
        settingsBufClean_ = false;
        RECT sc{};
        GetClientRect(settingsPage_, &sc);
        layoutSettings(sc);
        InvalidateRect(settingsPage_, nullptr, FALSE);
    }
}

void Application::handleStartupFileReady() {
    if (windowClosing_ || exportingPdf_ || (window_ && !IsWindowEnabled(window_))) return;
    StartupFileLoadResult res{};
    bool hasItem = false;
    bool hasMore = false;
    {
        std::lock_guard<std::mutex> lock(startupIoMutex_);
        if (!completedStartupFiles_.empty()) {
            res = std::move(completedStartupFiles_.front());
            completedStartupFiles_.pop_front();
            hasItem = true;
            hasMore = !completedStartupFiles_.empty();
        }
    }
    if (!hasItem) return;

    if (!res.ok) {
        if (preview_ && !pendingStartupPreviewDoc_ && tabs_.size() == 1 &&
            tabs_[0].reusablePlaceholder && tabs_[0].path.empty()) {
            previewView_.setLoadingPlaceholder(false);
        }
        PixelDialogSpec errSpec{tr(L"\u6253\u5F00\u5931\u8D25", L"Open Failed"), res.error, px::Icon::Info,
            tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
        showPixelDialog(window_, instance_, palette_, errSpec);
        if (hasMore && window_ && !windowClosing_) {
            PostMessageW(window_, WM_STARTUP_FILE_READY, 0, 0);
        }
        return;
    }

    const int existingIdx = findTabByPath(res.canonicalPath);
    if (existingIdx >= 0) {
        activateTab(existingIdx, false);
        if (hasMore && window_ && !windowClosing_) {
            PostMessageW(window_, WM_STARTUP_FILE_READY, 0, 0);
        }
        return;
    }

    applyOpenedDocument(res.canonicalPath, std::move(res.doc), &res.parsed, true, nullptr, &res.styles);
    if (hasMore && window_ && !windowClosing_) {
        PostMessageW(window_, WM_STARTUP_FILE_READY, 0, 0);
    }
}

static uint64_t hashMarkdownUtf8(std::string_view sv) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : sv) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ull;
    }
    return h;
}

void Application::handleStartupPreviewReady() {
    if (windowClosing_ || !preview_) {
        pendingStartupPreviewDoc_.reset();
        pendingStartupPreviewLen_ = 0;
        pendingStartupPreviewHash_ = 0;
        return;
    }
    TabState* active = activeTabPtr();
    if (active && active->id == pendingStartupPreviewTabId_ && pendingStartupPreviewDoc_) {
        if (settings_.viewMode == ViewMode::Editor) {
            previewPendingSync_ = true;
            previewView_.setLoadingPlaceholder(false);
        } else {
            previewPendingSync_ = false;
            std::string_view mdView = activeEditorView();
            if (mdView.empty() && (!editor_ || sciSend(SCI_GETTEXTLENGTH, 0, 0) == 0)) {
                mdView = active->document.utf8;
            }
            const bool matches = !active->dirty &&
                mdView.size() == pendingStartupPreviewLen_ &&
                hashMarkdownUtf8(mdView) == pendingStartupPreviewHash_;
            if (matches) {
                previewView_.setFonts(resolvedFonts_);
                previewView_.setFontSizePt(settings_.fontSizePt);
                previewView_.setParsedMarkdown(mdView, std::move(pendingStartupPreviewDoc_));
                if (settings_.syncScroll) {
                    syncPreviewToEditor();
                }
                InvalidateRect(preview_, nullptr, FALSE);
            } else {
                pendingStartupPreviewDoc_.reset();
                refreshPreview();
            }
        }
    }
    pendingStartupPreviewDoc_.reset();
    pendingStartupPreviewLen_ = 0;
    pendingStartupPreviewHash_ = 0;
}

void Application::handleStartupFilesDone() {
    startupFilesAllDone_ = true;
    if (windowClosing_ || !preview_) return;
    if (!pendingStartupPreviewDoc_ && tabs_.size() == 1 &&
        tabs_[0].reusablePlaceholder && tabs_[0].path.empty()) {
        previewView_.setLoadingPlaceholder(false);
        previewView_.setMarkdown("");
    }
}

void Application::recordStartupModulesAtMsgLoop() {
    if (!startupProfile_.enabled) return;
    static constexpr const wchar_t* kMods[] = {
        L"d2d1.dll", L"dwrite.dll", L"d3d11.dll", L"dxgi.dll",
        L"d3d10warp.dll", L"ole32.dll", L"gdiplus.dll"
    };
    uint32_t mask = 0;
    for (size_t i = 0; i < std::size(kMods); ++i) {
        if (GetModuleHandleW(kMods[i]) != nullptr) {
            mask |= (1u << i);
        }
    }
    startupProfile_.modsAtMsgLoop = mask;
}

void Application::maybeFinishDeferredStartupProfile() {
    if (!startupProfile_.enabled || startupProfile_.logged) return;
    if (!startupProfile_.deferredDone) return;
    if (startupProfile_.backdropExpected && !startupProfile_.backdropDone) return;
    startupProfile_.tDeferredDone = qpcNow();
    flushStartupProfileLog();
}

void Application::flushStartupProfileLog() {
    if (!startupProfile_.enabled || startupProfile_.logged) return;
    startupProfile_.logged = true;

    const double invFreqMs = (startupProfile_.freq > 0)
        ? (1000.0 / static_cast<double>(startupProfile_.freq))
        : 0.0;
    auto msSinceEntry = [&](LONGLONG qpc) -> double {
        if (qpc <= 0 || startupProfile_.tEntry <= 0 || qpc < startupProfile_.tEntry) return 0.0;
        return static_cast<double>(qpc - startupProfile_.tEntry) * invFreqMs;
    };

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const uint32_t m = startupProfile_.modsAtMsgLoop;

    char buf[1024]{};
    const int len = std::snprintf(
        buf, sizeof(buf),
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] pid=%lu files=%zu\r\n"
        "t_args_ms=%.2f\r\n"
        "t_ctor_ms=%.2f\r\n"
        "t_create_wnd_ms=%.2f\r\n"
        "t_first_paint_ms=%.2f\r\n"
        "t_uncloak_ms=%.2f\r\n"
        "t_msg_loop_ms=%.2f\r\n"
        "t_deferred_done_ms=%.2f\r\n"
        "modules_at_msg_loop: d2d1.dll=%u dwrite.dll=%u d3d11.dll=%u dxgi.dll=%u d3d10warp.dll=%u ole32.dll=%u gdiplus.dll=%u\r\n\r\n",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        static_cast<unsigned long>(GetCurrentProcessId()),
        startupProfile_.initialFileCount,
        msSinceEntry(startupProfile_.tArgs),
        msSinceEntry(startupProfile_.tCtor),
        msSinceEntry(startupProfile_.tCreateWnd),
        msSinceEntry(startupProfile_.tFirstPaint),
        msSinceEntry(startupProfile_.tUncloak),
        msSinceEntry(startupProfile_.tMsgLoop),
        msSinceEntry(startupProfile_.tDeferredDone),
        (m >> 0) & 1u, (m >> 1) & 1u, (m >> 2) & 1u, (m >> 3) & 1u,
        (m >> 4) & 1u, (m >> 5) & 1u, (m >> 6) & 1u);

    if (len <= 0) return;

    std::wstring wideDebug(static_cast<size_t>(len) + 1, L'\0');
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, len, wideDebug.data(), static_cast<int>(wideDebug.size()));
    if (wlen > 0) {
        wideDebug.resize(static_cast<size_t>(wlen));
        OutputDebugStringW(wideDebug.c_str());
    }

    std::wstring baseDir;
    wchar_t envBuf[MAX_PATH]{};
    const DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", envBuf, MAX_PATH);
    if (envLen > 0 && envLen < MAX_PATH) {
        baseDir.assign(envBuf, envLen);
    } else {
        const DWORD profLen = GetEnvironmentVariableW(L"USERPROFILE", envBuf, MAX_PATH);
        if (profLen > 0 && profLen < MAX_PATH) {
            baseDir.assign(envBuf, profLen);
            if (!baseDir.empty() && baseDir.back() != L'\\') baseDir.push_back(L'\\');
            baseDir += L"AppData\\Local";
        }
    }
    if (!baseDir.empty()) {
        if (baseDir.back() != L'\\') baseDir.push_back(L'\\');
        const std::wstring dir = baseDir + L"EditMarkdown";
        CreateDirectoryW(dir.c_str(), nullptr);
        const std::wstring logPath = dir + L"\\startup_profile.log";
        HANDLE hFile = CreateFileW(logPath.c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hFile, buf, static_cast<DWORD>(len), &written, nullptr);
            CloseHandle(hFile);
        }
    }
}

void Application::flushFrameProfileLog() {
    if (!frameProfile_.enabled || frameProfile_.logged) return;
    frameProfile_.logged = true;
    if (frameProfile_.totalFrames == 0) return;

    auto percentile = [](std::vector<double> vals, double p) -> double {
        if (vals.empty()) return 0.0;
        std::sort(vals.begin(), vals.end());
        const double idx = std::clamp(p, 0.0, 1.0) * static_cast<double>(vals.size() - 1);
        return vals[static_cast<size_t>(std::llround(idx))];
    };

    const double avgHz = (frameProfile_.continuousFrames > 0)
        ? (frameProfile_.monitorHzSum / static_cast<double>(frameProfile_.continuousFrames))
        : vsyncClock_.monitorRefreshHz();
    const double avgDeltaMs = (frameProfile_.continuousFrames > 0)
        ? (frameProfile_.sumDeltaMs / static_cast<double>(frameProfile_.continuousFrames))
        : 0.0;
    const double avgFps = (avgDeltaMs > 0.0) ? (1000.0 / avgDeltaMs) : 0.0;
    const double p99DeltaMs = percentile(frameProfile_.deltasMs, 0.99);
    const double onePercentLowFps = (p99DeltaMs > 0.0) ? (1000.0 / p99DeltaMs) : 0.0;

    const double nFrames = static_cast<double>(frameProfile_.totalFrames);
    const double stepAvg = frameProfile_.sumStepMs / nFrames;
    const double stepP95 = percentile(frameProfile_.stepSamplesMs, 0.95);
    const double reflowAvg = frameProfile_.sumReflowMs / nFrames;
    const double reflowP95 = percentile(frameProfile_.reflowSamplesMs, 0.95);
    const double pvAvg = frameProfile_.sumPreviewRenderMs / nFrames;
    const double pvP95 = percentile(frameProfile_.previewSamplesMs, 0.95);
    const double edAvg = frameProfile_.sumEditorRenderMs / nFrames;
    const double edP95 = percentile(frameProfile_.editorSamplesMs, 0.95);
    const double chAvg = frameProfile_.sumMainChromeMs / nFrames;
    const double chP95 = percentile(frameProfile_.chromeSamplesMs, 0.95);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[1536]{};
    const int len = std::snprintf(
        buf, sizeof(buf),
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] pid=%lu total_frames=%llu continuous_frames=%llu dropped_frames=%llu\r\n"
        "monitor_hz_avg=%.2f avg_delta_ms=%.3f max_delta_ms=%.3f effective_fps=%.2f one_pct_low_fps=%.2f\r\n"
        "step_ms: avg=%.3f p95=%.3f max=%.3f\r\n"
        "reflow_ms: avg=%.3f p95=%.3f max=%.3f\r\n"
        "preview_render_ms: avg=%.3f p95=%.3f max=%.3f\r\n"
        "editor_render_ms: avg=%.3f p95=%.3f max=%.3f\r\n"
        "main_chrome_ms: avg=%.3f p95=%.3f max=%.3f\r\n\r\n",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned long long>(frameProfile_.totalFrames),
        static_cast<unsigned long long>(frameProfile_.continuousFrames),
        static_cast<unsigned long long>(frameProfile_.droppedFrames),
        avgHz, avgDeltaMs, frameProfile_.maxDeltaMs, avgFps, onePercentLowFps,
        stepAvg, stepP95, frameProfile_.maxStepMs,
        reflowAvg, reflowP95, frameProfile_.maxReflowMs,
        pvAvg, pvP95, frameProfile_.maxPreviewRenderMs,
        edAvg, edP95, frameProfile_.maxEditorRenderMs,
        chAvg, chP95, frameProfile_.maxMainChromeMs);
    if (len <= 0) return;

    std::wstring wideDebug(static_cast<size_t>(len) + 1, L'\0');
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, len, wideDebug.data(), static_cast<int>(wideDebug.size()));
    if (wlen > 0) {
        wideDebug.resize(static_cast<size_t>(wlen));
        OutputDebugStringW(wideDebug.c_str());
    }

    wchar_t tempDir[MAX_PATH]{};
    const DWORD tLen = GetTempPathW(MAX_PATH, tempDir);
    if (tLen > 0 && tLen < MAX_PATH) {
        std::wstring logPath(tempDir, tLen);
        if (!logPath.empty() && logPath.back() != L'\\') logPath.push_back(L'\\');
        logPath += L"EditMarkdown_frame_profile.log";
        HANDLE hFile = CreateFileW(logPath.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hFile, buf, static_cast<DWORD>(len), &written, nullptr);
            CloseHandle(hFile);
        }
    }
}

// Win32: Querying SHAppBarMessage synchronously inside WM_NCCALCSIZE can stall on Shell IPC;
// run it asynchronously and trigger SWP_FRAMECHANGED once the edge mask arrives.
void Application::requestAutoHideEdgeQueryAsync(HMONITOR mon, const RECT& monRect) {
    if (!window_ || !mon || shutdownRequested_.load(std::memory_order_acquire)) return;
    if (autoHideThread_.joinable()) {
        autoHideThread_.join();
    }
    autoHideQueryInFlight_ = true;
    const uint64_t gen = ++autoHideQueryGen_;
    const HWND targetHwnd = window_;
    autoHideThread_ = std::thread([this, targetHwnd, mon, monRect, gen]() {
        UINT mask = 0;
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        if ((SHAppBarMessage(ABM_GETSTATE, &abd) & ABS_AUTOHIDE) != 0) {
            constexpr UINT kEdges[] = {ABE_LEFT, ABE_TOP, ABE_RIGHT, ABE_BOTTOM};
            for (UINT edge : kEdges) {
                APPBARDATA e{};
                e.cbSize = sizeof(e);
                e.uEdge = edge;
                e.rc = monRect;
                HWND tb = reinterpret_cast<HWND>(SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &e));
                if (!tb) tb = reinterpret_cast<HWND>(SHAppBarMessage(ABM_GETAUTOHIDEBAR, &e));
                if (tb && MonitorFromWindow(tb, MONITOR_DEFAULTTONEAREST) == mon) {
                    mask |= (1u << edge);
                }
            }
        }
        if (!shutdownRequested_.load(std::memory_order_acquire)) {
            const WPARAM wp = static_cast<WPARAM>((gen << 4) | (mask & 0xFu));
            PostMessageW(targetHwnd, WM_APPBAR_EDGE_READY, wp, reinterpret_cast<LPARAM>(mon));
        }
    });
}

void Application::notifyPreviewUnavailable() {
    if (!previewUnavailable_) return;
    previewUnavailableNotified_ = true;
    std::wstring msg = tr(
        L"\u9884\u89C8\u89C6\u56FE\u521D\u59CB\u5316\u5931\u8D25\uFF0C\u5DF2\u81EA\u52A8\u5207\u6362\u81F3\u7EAF\u7F16\u8F91\u6A21\u5F0F",
        L"Preview failed to initialize; switched to Code-only mode");
    if (previewInitErrorCode_ != 0) {
        msg += tr(L"\uFF08\u9519\u8BEF\u7801 ", L" (error ");
        msg += std::to_wstring(previewInitErrorCode_);
        msg += tr(L"\uFF09", L")");
    }
    showToast(msg, 5000);
}

// ----------------------------------------------------------------------------
// [SECTION:MAIN_WNDPROC_HANDLER] Main window message handler (chrome, input, timers, IPC, paint)
// ----------------------------------------------------------------------------

LRESULT Application::handle(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE:
        startupCreateFailed_ = false;
        startupErrorMessage_.clear();
        paneRevealPending_ = true;
        if (!createControls()) {
            startupCreateFailed_ = true;
            paneRevealPending_ = false;
            return -1;
        }
        applyDwmAttributes();
        lastVsyncMon_ = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        vsyncClock_.start(hwnd, WM_APP_VSYNC_FRAME);
        return 0;

    case WM_NCCALCSIZE: {
        // Win32: Remove the standard title bar by preserving origTop when restored; when
        // maximized, inset top by the hidden sizing border and reserve 1 px on any
        // auto-hide taskbar edge so the taskbar can still pop up on pointer hover.
        if (wParam == TRUE) {
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            const int origTop = params->rgrc[0].top;
            const LRESULT defRes = DefWindowProcW(hwnd, message, wParam, lParam);
            if (defRes != 0) return defRes;
            if (IsZoomed(hwnd)) {
                const UINT dpi = static_cast<UINT>(px::windowDpi(hwnd));
                const int frameY = metricsForDpi(SM_CYSIZEFRAME, dpi) + metricsForDpi(SM_CXPADDEDBORDER, dpi);
                int top = origTop + frameY;
                HMONITOR mon = MonitorFromRect(&params->rgrc[0], MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (mon && GetMonitorInfoW(mon, &mi)) {
                    top = std::max(top, static_cast<int>(mi.rcWork.top));
                    if (mi.rcWork.left == mi.rcMonitor.left && mi.rcWork.top == mi.rcMonitor.top &&
                        mi.rcWork.right == mi.rcMonitor.right && mi.rcWork.bottom == mi.rcMonitor.bottom) {
                        if (autoHideMon_ == mon) {
                            if ((autoHideEdgesMask_ & (1u << ABE_TOP)) != 0) top += 1;
                            else if ((autoHideEdgesMask_ & (1u << ABE_BOTTOM)) != 0) params->rgrc[0].bottom -= 1;
                            else if ((autoHideEdgesMask_ & (1u << ABE_LEFT)) != 0) params->rgrc[0].left += 1;
                            else if ((autoHideEdgesMask_ & (1u << ABE_RIGHT)) != 0) params->rgrc[0].right -= 1;
                        } else if (!autoHideQueryInFlight_) {
                            requestAutoHideEdgeQueryAsync(mon, mi.rcMonitor);
                        }
                    }
                }
                params->rgrc[0].top = top;
            } else {
                params->rgrc[0].top = origTop;
            }
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    case WM_NCHITTEST: {
        const LRESULT defHit = DefWindowProcW(hwnd, message, wParam, lParam);
        const int dpi = px::windowDpi(hwnd);
        const bool zoomed = IsZoomed(hwnd) != FALSE;
        POINT clientPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &clientPt);

        if (defHit != HTCLIENT) {
            if (!zoomed && (defHit == HTLEFT || defHit == HTRIGHT)) {
                const int cornerH = px::dpiScale(12, dpi);
                if (clientPt.y < cornerH) {
                    return defHit == HTLEFT ? HTTOPLEFT : HTTOPRIGHT;
                }
            }
            return defHit;
        }

        RECT client{};
        GetClientRect(hwnd, &client);
        const int cx = clientPt.x;
        const int cy = clientPt.y;

        if (!zoomed) {
            const bool overWinCtrlX = (winMinRect_.right > winMinRect_.left && cx >= winMinRect_.left);
            const int topResizeH = overWinCtrlX
                ? std::max(1, px::dpiScale(1, dpi))
                : px::dpiScale(5, dpi);
            const int cornerW = px::dpiScale(12, dpi);
            if (cy >= 0 && cy < topResizeH) {
                if (cx < cornerW) return HTTOPLEFT;
                if (cx >= client.right - cornerW) return HTTOPRIGHT;
                return HTTOP;
            }
        }

        if (cy >= 0 && cy < topBarRect_.bottom) {
            // Win32: Returning HTMAXBUTTON enables native Windows 11 Snap Layouts flyout on hover.
            if (ptIn(windowControlHitRect(ID_WIN_MAX), cx, cy)) {
                return HTMAXBUTTON;
            }
            if (ptIn(windowControlHitRect(ID_WIN_MIN), cx, cy) ||
                ptIn(windowControlHitRect(ID_WIN_CLOSE), cx, cy)) {
                return HTCLIENT;
            }
            if (!settingsPageVisible_ && hitTestTabBarLayout(tabBarLayout_, cx, cy).part != TabHitPart::None) {
                return HTCLIENT;
            }
            return HTCAPTION;
        }
        return HTCLIENT;
    }

    case WM_NCACTIVATE:
        windowActive_ = (wParam != FALSE);
        invalidateTopBar();
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_ACTIVATE:
        windowActive_ = (LOWORD(wParam) != WA_INACTIVE);
        if (!windowActive_) {
            if (recordingAction_ != HotkeyAction::None) {
                cancelHotkeyRecording(true);
            }
            hideFontPopover();
            hideTabDropdown();
            hideTooltip();
            setRailHoverExpanded(false);
            if (settingsPage_) {
                KillTimer(settingsPage_, TIMER_SETTINGS_BUF_TRIM);
                settingsBufClean_ = false;
                settingsBufContentValid_ = false;
                settingsBuffer_.reset();
            }
            SetTimer(hwnd, TIMER_IDLE_TRIM, 5000, nullptr);
            if (hoveredId_ == static_cast<int>(ID_WIN_MIN) ||
                hoveredId_ == static_cast<int>(ID_WIN_MAX) ||
                hoveredId_ == static_cast<int>(ID_WIN_CLOSE)) {
                hoveredId_ = 0;
            }
            if (pressedId_ == static_cast<int>(ID_WIN_MIN) ||
                pressedId_ == static_cast<int>(ID_WIN_MAX) ||
                pressedId_ == static_cast<int>(ID_WIN_CLOSE)) {
                pressedId_ = 0;
            }
        } else {
            KillTimer(hwnd, TIMER_IDLE_TRIM);
        }
        invalidateTopBar();
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_PARENTNOTIFY: {
        const UINT ev = LOWORD(wParam);
        if (ev == WM_LBUTTONDOWN || ev == WM_RBUTTONDOWN || ev == WM_MBUTTONDOWN) {
            hideFontPopover();
            hideTabDropdown();
            hideTooltip();
            setRailHoverExpanded(false);
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    case WM_NCMOUSEMOVE: {
        if (hoveredTabHit_.part != TabHitPart::None) {
            hoveredTabHit_ = {};
            invalidateTopBar();
        }
        for (ScrollPane pane : {ScrollPane::Editor, ScrollPane::Preview}) {
            PaneScrollbarState& sb = paneScrollbar(pane);
            if (sb.hovered || sb.thumbHovered) {
                sb.hovered = false;
                sb.thumbHovered = false;
                wakePaneScrollbar(pane, false);
            }
        }
        if (splitHovered_) {
            splitHovered_ = false;
            invalidateSplitHandle();
        }
        if (wParam == HTMAXBUTTON) {
            if (hoveredId_ != static_cast<int>(ID_WIN_MAX)) {
                const int oldHover = hoveredId_;
                hoveredId_ = static_cast<int>(ID_WIN_MAX);
                invalidateMainItem(oldHover);
                invalidateMainItem(hoveredId_);
                updateTooltipForHover(0);
            }
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE | TME_NONCLIENT, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }
        if (hoveredId_ != 0) {
            const int oldHover = hoveredId_;
            hoveredId_ = 0;
            invalidateMainItem(oldHover);
            updateTooltipForHover(0);
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    case WM_NCMOUSELEAVE:
        if (hoveredId_ == static_cast<int>(ID_WIN_MAX) || pressedId_ == static_cast<int>(ID_WIN_MAX)) {
            if (hoveredId_ == static_cast<int>(ID_WIN_MAX)) hoveredId_ = 0;
            if (pressedId_ == static_cast<int>(ID_WIN_MAX)) pressedId_ = 0;
            invalidateMainItem(static_cast<int>(ID_WIN_MAX));
        }
        return 0;

    case WM_NCLBUTTONDOWN:
        hideTabDropdown();
        hideFontPopover();
        hideTooltip();
        if (wParam == HTMAXBUTTON) {
            const int prevPress = pressedId_;
            pressedId_ = static_cast<int>(ID_WIN_MAX);
            invalidateMainItem(prevPress);
            invalidateMainItem(pressedId_);
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_NCLBUTTONUP:
        if (wParam == HTMAXBUTTON) {
            const bool wasPressed = (pressedId_ == static_cast<int>(ID_WIN_MAX));
            pressedId_ = 0;
            invalidateMainItem(static_cast<int>(ID_WIN_MAX));
            if (wasPressed) {
                handleCommand(ID_WIN_MAX);
            }
            return 0;
        }
        if (pressedId_ == static_cast<int>(ID_WIN_MAX)) {
            pressedId_ = 0;
            invalidateMainItem(static_cast<int>(ID_WIN_MAX));
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_NCLBUTTONDBLCLK:
        if (wParam == HTMAXBUTTON) return 0;
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_NCRBUTTONDOWN:
        hideTabDropdown();
        hideFontPopover();
        hideTooltip();
        if (wParam == HTCAPTION) return 0;
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_NCRBUTTONUP:
        if (wParam == HTCAPTION) {
            showWindowControlMenu(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        const UINT dpi = static_cast<UINT>(px::windowDpi(hwnd));
        const int fx = metricsForDpi(SM_CXSIZEFRAME, dpi) + metricsForDpi(SM_CXPADDEDBORDER, dpi);
        const int fy = metricsForDpi(SM_CYSIZEFRAME, dpi) + metricsForDpi(SM_CXPADDEDBORDER, dpi);
        mmi->ptMinTrackSize.x = px::dpiScale(420, static_cast<int>(dpi)) + fx * 2;
        mmi->ptMinTrackSize.y = px::dpiScale(320, static_cast<int>(dpi)) + fy;
        return 0;
    }

    case WM_ENTERSIZEMOVE:
        inSizeMove_ = true;
        windowResizePending_ = false;
        if (draggingSplit_ || splitDragCompositing_ || splitInteractiveResizeActive_) {
            flushPendingSplitDrag();
            draggingSplit_ = false;
            splitDragPending_ = false;
            splitInteractiveResizeActive_ = false;
            vsyncClock_.clearActive(kVsyncSplitDrag);
            if (GetCapture() == hwnd) ReleaseCapture();
            endSplitDragCompositing(true);
        }
        beginInteractivePaneResize();
        hideFontPopover();
        hideTabDropdown(false);
        hideTooltip();
        return 0;

    case WM_EXITSIZEMOVE:
        inSizeMove_ = false;
        flushPendingWindowResize();
        if (!draggingSplit_) {
            endInteractivePaneResize();
        }
        if (window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
            if (!settingsPageVisible_) {
                if (preview_ && IsWindowVisible(preview_)) {
                    previewView_.presentIfDirty();
                }
                if (editor_ && IsWindowVisible(editor_)) {
                    sciSend(SCI_WIN_PRESENT_NOW, 0, 0);
                }
            } else if (settingsPage_ && IsWindowVisible(settingsPage_)) {
                if (GetUpdateRect(settingsPage_, nullptr, FALSE) != FALSE) {
                    UpdateWindow(settingsPage_);
                }
            }
            if (GetUpdateRect(window_, nullptr, FALSE) != FALSE) {
                UpdateWindow(window_);
            }
            repositionRailOverlay();
        }
        return 0;

    case WM_SIZE:
        if (draggingSplit_ || splitDragCompositing_ || splitInteractiveResizeActive_) {
            const bool wasSplitInteractive = splitInteractiveResizeActive_;
            draggingSplit_ = false;
            splitDragPending_ = false;
            splitInteractiveResizeActive_ = false;
            vsyncClock_.clearActive(kVsyncSplitDrag);
            if (GetCapture() == hwnd) ReleaseCapture();
            endSplitDragCompositing(false);
            if (wasSplitInteractive && !inSizeMove_) {
                endInteractivePaneResize();
            }
        }
        if (pageAnimActive_) {
            stopPageAnimation(true, wParam != SIZE_MINIMIZED);
        }
        if (tabAnimActive_ || !closingTabs_.empty() || tabScrollAnimActive_) {
            stopTabBarAnimation(true);
        }
        if (syntaxBarAnimActive_) {
            stopSyntaxBarAnimation(true);
        }
        if (railExpandAnimActive_) {
            stopRailExpandAnimation(true);
        }
        hideTooltip();
        if (wParam == SIZE_MINIMIZED) {
            inSizeMove_ = false;
            windowResizePending_ = false;
            vsyncClock_.clearActive(kVsyncWindowResize);
            endInteractivePaneResize();
            wasMinimized_ = true;
            stopAllAnimationsForMinimize();
            hideFontPopover();
            hideTabDropdown(false);
            if (toast_ && IsWindowVisible(toast_)) ShowWindow(toast_, SW_HIDE);
            hideRailOverlay(true);
            trimMemory(TrimLevel::Minimized);
        } else if (inSizeMove_ && !wasMinimized_ && !inStartupShowWindow_ && !paneRevealPending_) {
            settingsBufClean_ = false;
            windowResizePending_ = true;
            repositionRailOverlay();
            vsyncClock_.requestActive(kVsyncWindowResize);
            vsyncClock_.requestOneShot();
        } else {
            const bool restoredFromMinimize = wasMinimized_;
            wasMinimized_ = false;
            windowResizePending_ = false;
            vsyncClock_.clearActive(kVsyncWindowResize);
            if (restoredFromMinimize) {
                if (!settingsPageVisible_ && settings_.viewMode != ViewMode::Preview) {
                    setEditorHiddenCacheState(false);
                }
                if (restylePending_) {
                    restylePending_ = false;
                    KillTimer(hwnd, TIMER_RESTYLE_DEBOUNCE);
                    restyleEditor();
                }
                if (previewPendingSync_) {
                    KillTimer(hwnd, TIMER_PREVIEW_DEBOUNCE);
                    flushPendingPreview();
                }
            }
            settingsBufClean_ = false;
            const RECT prevEditorRect = lastEditorRect_;
            layout();
            if (hoveredId_ == static_cast<int>(ID_WIN_MIN) ||
                hoveredId_ == static_cast<int>(ID_WIN_MAX) ||
                hoveredId_ == static_cast<int>(ID_WIN_CLOSE) ||
                pressedId_ == static_cast<int>(ID_WIN_MIN) ||
                pressedId_ == static_cast<int>(ID_WIN_MAX) ||
                pressedId_ == static_cast<int>(ID_WIN_CLOSE)) {
                POINT curPt{};
                int syncedHover = 0;
                if (GetCursorPos(&curPt) && ScreenToClient(hwnd, &curPt)) {
                    const int hit = hitTestMainId(curPt.x, curPt.y);
                    if (hit == static_cast<int>(ID_WIN_MIN) ||
                        hit == static_cast<int>(ID_WIN_MAX) ||
                        hit == static_cast<int>(ID_WIN_CLOSE)) {
                        syncedHover = hit;
                    }
                }
                hoveredId_ = syncedHover;
                if (GetCapture() != hwnd) {
                    pressedId_ = 0;
                }
            }
            const bool editorGeomChanged = (EqualRect(&prevEditorRect, &lastEditorRect_) == FALSE);
            if (!inStartupShowWindow_ && acrylicBackdrop_ && !settingsPageVisible_ && !pageAnimActive_ &&
                IsWindowVisible(hwnd) && !IsIconic(hwnd) &&
                (restoredFromMinimize || (!editorRevealDone_ && editorGeomChanged))) {
                RECT client{};
                if (GetClientRect(hwnd, &client) && client.right > 0 && client.bottom > 0) {
                    presentMainFrameUnclipped(client);
                    ValidateRect(hwnd, nullptr);
                }
            }
            if (!inStartupShowWindow_ && paneRevealPending_ &&
                IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
                completePaneReveal(false, true);
                if (previewUnavailable_ && !previewUnavailableNotified_) {
                    notifyPreviewUnavailable();
                }
            } else if (restoredFromMinimize && !pageAnimActive_) {
                if (!settingsPageVisible_) {
                    if (editor_ && IsWindowVisible(editor_)) InvalidateRect(editor_, nullptr, FALSE);
                    if (preview_ && IsWindowVisible(preview_)) InvalidateRect(preview_, nullptr, FALSE);
                } else if (settingsPage_ && IsWindowVisible(settingsPage_)) {
                    InvalidateRect(settingsPage_, nullptr, FALSE);
                }
            }
            if (toastVisible_ && toast_ && !IsWindowVisible(toast_)) {
                ShowWindow(toast_, SW_SHOWNOACTIVATE);
            }
        }
        return 0;

    case WM_WINDOWPOSCHANGED: {
        const LRESULT defRes = DefWindowProcW(hwnd, message, wParam, lParam);
        if (!IsIconic(hwnd) && IsWindowVisible(hwnd) && !paneRevealPending_ && !inStartupShowWindow_) {
            if (railOverlayShown_) {
                repositionRailOverlay();
            }
            if (toastVisible_) {
                moveToastOnly();
            }
        }
        return defRes;
    }

    case WM_MOVE: {
        HMONITOR curMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (curMon != lastVsyncMon_) {
            lastVsyncMon_ = curMon;
            cachedAnimIntervalMs_ = 0;
            vsyncClock_.refreshMonitorHz();
        }
        if (toastVisible_) moveToastOnly();
        if (fontPopoverVisible_) repositionFontPopover();
        if (tabDropdownVisible_ || tabDropdownWindowShown_) repositionTabDropdown();
        hideTooltip();
        return 0;
    }

    case WM_DISPLAYCHANGE: {
        cachedAnimIntervalMs_ = 0;
        lastVsyncMon_ = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        vsyncClock_.refreshMonitorHz();
        if (splitOverlay_) {
            splitOverlay_->resetFailureState();
        }
        if (railVisual_) {
            railVisual_->resetFailureState();
        }
        railOverlayRenderKey_.valid = false;
        autoHideMon_ = nullptr;
        ++autoHideQueryGen_;
        const int dpi = px::windowDpi(hwnd);
        const bool dpiChanged = (fontDpi_ != dpi) || !uiSmallFont_;
        ensureFontsForDpi(dpi);
        if (dpiChanged) {
            applyEditorTheme();
            previewView_.onDpiChanged();
            layout();
            if (toastVisible_) repositionToast(true);
            if (fontPopoverVisible_) repositionFontPopover();
            if (tabDropdownVisible_ || tabDropdownWindowShown_) repositionTabDropdown();
            repositionRailOverlay();
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    case WM_DPICHANGED: {
        cachedAnimIntervalMs_ = 0;
        lastVsyncMon_ = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        vsyncClock_.refreshMonitorHz();
        windowResizePending_ = false;
        vsyncClock_.clearActive(kVsyncWindowResize);
        if (draggingSplit_ || splitDragCompositing_ || splitInteractiveResizeActive_) {
            draggingSplit_ = false;
            splitDragPending_ = false;
            splitInteractiveResizeActive_ = false;
            vsyncClock_.clearActive(kVsyncSplitDrag);
            if (GetCapture() == hwnd) ReleaseCapture();
            endSplitDragCompositing(false);
        }
        if (!inSizeMove_) {
            endInteractivePaneResize();
        }
        if (pageAnimActive_) {
            stopPageAnimation(true, true);
        }
        if (tabAnimActive_ || !closingTabs_.empty() || tabScrollAnimActive_) {
            stopTabBarAnimation(true);
        }
        if (syntaxBarAnimActive_) {
            stopSyntaxBarAnimation(true);
        }
        if (railExpandAnimActive_) {
            stopRailExpandAnimation(true);
        }
        hideTooltip();
        settingsBufClean_ = false;
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        for (auto& tab : tabs_) tab.cachedDpi = 0;
    tabLabelsDirty_ = true;
        if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
        createFonts(HIWORD(wParam));
        loadAppIcons(HIWORD(wParam));
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
            suggested->right - suggested->left, suggested->bottom - suggested->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        applyEditorTheme();
        layout();
        previewView_.onDpiChanged();
        if (toastVisible_) repositionToast(true);
        if (fontPopoverVisible_) repositionFontPopover();
        if (tabDropdownVisible_ || tabDropdownWindowShown_) repositionTabDropdown();
        repositionRailOverlay();
        return 0;
    }

    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        if (windowClosing_ || exportingPdf_ || confirmingClose_ || isPixelMenuOpen() || !IsWindowEnabled(hwnd)) {
            DragFinish(drop);
            return 0;
        }
        const UINT fileCount = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        std::vector<std::wstring> droppedFiles;
        droppedFiles.reserve(fileCount);
        for (UINT i = 0; i < fileCount; ++i) {
            const UINT len = DragQueryFileW(drop, i, nullptr, 0);
            if (len == 0) continue;
            std::wstring dropped(static_cast<size_t>(len) + 1, L'\0');
            DragQueryFileW(drop, i, dropped.data(), len + 1);
            dropped.resize(len);
            droppedFiles.push_back(std::move(dropped));
        }
        DragFinish(drop);

        int openedCount = 0;
        bool lastSwitched = false;
        std::wstring lastName;
        for (const auto& dropped : droppedFiles) {
            if (windowClosing_) return 0;
            bool switched = false;
            if (openFile(dropped, &switched)) {
                ++openedCount;
                lastSwitched = switched;
                lastName = displayFileName();
            }
        }
        if (openedCount >= 1) {
            if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
            else if (pageAnimActive_ && settingsPageVisible_) pageEditSnapValid_ = false;
        }
        if (openedCount == 1) {
            showPage(false);
            showToast((lastSwitched
                ? std::wstring(tr(L"\u5DF2\u5207\u6362\u81F3 ", L"Switched to "))
                : std::wstring(tr(L"\u5DF2\u6253\u5F00 ", L"Opened "))) + lastName);
        } else if (openedCount > 1) {
            showPage(false);
            showToast(isEnglishUi()
                ? (L"Opened " + std::to_wstring(openedCount) + L" documents")
                : (L"\u5DF2\u6253\u5F00 " + std::to_wstring(openedCount) + L" \u4E2A\u6587\u6863"));
        }
        return 0;
    }

    case WM_SETCURSOR: {
        const WORD hit = LOWORD(lParam);
        if (hit == HTMAXBUTTON) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        if (hit == HTCLIENT) {
            if (isDraggingAnyScrollbar() ||
                (editorScroll_.canScroll && editorScroll_.hovered) ||
                (previewScroll_.canScroll && previewScroll_.hovered)) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            if (draggingSplit_ || (splitHovered_ && canDragSplit())) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
            if (draggingTab_ || isTabHitInteractive(hoveredTabHit_)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            if (hoveredId_ == static_cast<int>(ID_WIN_MIN) ||
                hoveredId_ == static_cast<int>(ID_WIN_MAX) ||
                hoveredId_ == static_cast<int>(ID_WIN_CLOSE)) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            if (hoveredId_ != 0) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    case WM_MOUSEMOVE: {
        const ScrollPane draggingPane = activeDraggingScrollPane();
        if (draggingPane != ScrollPane::None) {
            MSG nextMsg{};
            while (PeekMessageW(&nextMsg, hwnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {
                lParam = nextMsg.lParam;
            }
            const PaneScrollbarState& sb = paneScrollbar(draggingPane);
            const int my = GET_Y_LPARAM(lParam);
            const int trackH = static_cast<int>(sb.trackRect.bottom - sb.trackRect.top);
            const int thumbH = static_cast<int>(sb.thumbRect.bottom - sb.thumbRect.top);
            const int travel = std::max(1, trackH - thumbH);
            const int desiredTop = std::clamp(my - sb.dragOffset - static_cast<int>(sb.trackRect.top), 0, travel);
            const double ratio = std::clamp(static_cast<double>(desiredTop) / static_cast<double>(travel), 0.0, 1.0);
            scrollbarDragPending_ = true;
            scrollbarDragPaneId_ = static_cast<int>(draggingPane);
            scrollbarDragRatio_ = ratio;
            wakePaneScrollbar(draggingPane, true);
            vsyncClock_.requestOneShot();
            return 0;
        }

        if (draggingSplit_) {
            MSG nextMsg{};
            while (PeekMessageW(&nextMsg, hwnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {
                lParam = nextMsg.lParam;
            }
            const int mx = GET_X_LPARAM(lParam);
            const int dpi = px::windowDpi(hwnd);
            const int dividerW = std::max(1, px::dpiScale(1, dpi));
            const int avail = std::max(120, (workRight_ - workLeft_) - dividerW);
            const int minPane = std::min(px::dpiScale(200, dpi), std::max(px::dpiScale(110, dpi), avail / 3));
            const int maxPane = std::max(minPane, avail - minPane);
            const int desiredLeft = std::clamp(mx - workLeft_ - dividerW / 2, minPane, maxPane);
            const int curLeft = static_cast<int>(splitDividerRect_.left - workLeft_);
            const double leftPaneRatio = std::clamp(static_cast<double>(desiredLeft) / avail, 0.20, 0.80);
            const int clampedLeft = std::clamp(static_cast<int>(std::lround(avail * leftPaneRatio)), minPane, maxPane);
            if (!splitDragPending_ && clampedLeft == curLeft) {
                return 0;
            }
            const double nextRatio = previewRatioFromLeftPaneRatio(settings_.previewPosition, leftPaneRatio);
            const int nextPct = std::clamp(static_cast<int>(std::lround(nextRatio * 100.0)), 20, 80);
            if (splitDragPending_ && std::abs(nextRatio - pendingSplitRatio_) < 1e-4 && nextPct == pendingSplitPct_) {
                return 0;
            }
            if (needsSplitDragCompositing() && !splitDragCompositing_) {
                // Capture and cover frame 0 while existing preview GPU tiles are still warm,
                // before entering interactiveResize mode.
                beginSplitDragCompositing();
            }
            if (!splitInteractiveResizeActive_) {
                splitInteractiveResizeActive_ = true;
                beginInteractivePaneResize();
            }
            pendingSplitRatio_ = nextRatio;
            pendingSplitPct_ = nextPct;
            splitDragPending_ = true;
            vsyncClock_.requestActive(kVsyncSplitDrag);
            vsyncClock_.requestOneShot();
            return 0;
        }

        if (tabDragPending_ || draggingTab_) {
            MSG nextMsg{};
            while (PeekMessageW(&nextMsg, hwnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {
                lParam = nextMsg.lParam;
            }
            const int mx = GET_X_LPARAM(lParam);
            const int dpi = px::windowDpi(hwnd);
            dragCurrentX_ = mx;
            if (!draggingTab_ && std::abs(mx - dragStartX_) >= px::dpiScale(5, dpi)) {
                if (tabAnimActive_ || !closingTabs_.empty() || tabScrollAnimActive_) {
                    stopTabBarAnimation(true);
                    layoutTabBar(false);
                }
                draggingTab_ = true;
            }
            if (draggingTab_ && dragTabIndex_ >= 0 &&
                dragTabIndex_ < static_cast<int>(tabBarLayout_.tabs.size())) {
                const RECT& vp = tabBarLayout_.viewportRect;
                if (tabBarLayout_.overflowing) {
                    const int edgeZone = px::dpiScale(20, dpi);
                    const int step = px::dpiScale(14, dpi);
                    if (mx < vp.left + edgeZone && tabScrollX_ > 0) {
                        scrollTabBarBy(-step);
                    } else if (mx > vp.right - edgeZone && tabScrollX_ < tabBarLayout_.maxScrollX) {
                        scrollTabBarBy(step);
                    }
                }
                const int dragW = tabBarLayout_.tabs[static_cast<size_t>(dragTabIndex_)].width;
                const int maxLeft = std::max(static_cast<int>(vp.left), static_cast<int>(vp.right) - dragW);
                const int dragLeft = std::clamp(mx - dragGrabOffset_, static_cast<int>(vp.left), maxLeft);
                const int dragCenterX = dragLeft + dragW / 2;
                const int targetIdx = computeTabDragTargetIndex(tabBarLayout_, dragTabIndex_, dragCenterX);
                if (targetIdx != dragTabIndex_ && targetIdx >= 0 &&
                    targetIdx < static_cast<int>(tabs_.size())) {
                    if (targetIdx < dragTabIndex_) {
                        std::rotate(tabs_.begin() + targetIdx, tabs_.begin() + dragTabIndex_,
                            tabs_.begin() + dragTabIndex_ + 1);
                    } else {
                        std::rotate(tabs_.begin() + dragTabIndex_, tabs_.begin() + dragTabIndex_ + 1,
                            tabs_.begin() + targetIdx + 1);
                    }
                    dragTabIndex_ = targetIdx;
                    activeTab_ = targetIdx;
                    pressedTabHit_ = {TabHitPart::TabBody, targetIdx};
                    hoveredTabHit_ = {TabHitPart::TabBody, targetIdx};
                    layoutTabBar(false);
                }
                tabDragDirty_ = true;
                vsyncClock_.requestOneShot();
            }
            return 0;
        }

        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        auto updateScrollHover = [&](ScrollPane pane) -> bool {
            PaneScrollbarState& sb = paneScrollbar(pane);
            const bool nextHover = !settingsPageVisible_ && !pageAnimActive_ && sb.canScroll &&
                ptIn(sb.trackRect, x, y);
            const bool nextThumbHover = nextHover && ptIn(sb.thumbRect, x, y);
            if (nextHover != sb.hovered || nextThumbHover != sb.thumbHovered) {
                sb.hovered = nextHover;
                sb.thumbHovered = nextThumbHover;
                if (sb.canScroll) {
                    wakePaneScrollbar(pane, false);
                }
            }
            return nextHover;
        };
        const bool nextEdScrollHover = updateScrollHover(ScrollPane::Editor);
        const bool nextPvScrollHover = updateScrollHover(ScrollPane::Preview);
        const bool nextWsScrollHover = nextEdScrollHover || nextPvScrollHover;
        const bool nextSplitHover = !nextWsScrollHover && canDragSplit() && ptIn(splitHandleRect_, x, y);
        const TabHit nextTabHit = (nextWsScrollHover || nextSplitHover) ? TabHit{} : hitTestTabBarLayout(tabBarLayout_, x, y);
        const int nextHover = (nextWsScrollHover || nextSplitHover || nextTabHit.part != TabHitPart::None)
            ? 0 : hitTestMainId(x, y);
        if (nextTabHit != hoveredTabHit_) {
            hoveredTabHit_ = nextTabHit;
            invalidateTopBar();
        }
        if (nextHover != hoveredId_ || nextSplitHover != splitHovered_) {
            const int oldHover = hoveredId_;
            const bool oldSplit = splitHovered_;
            hoveredId_ = nextHover;
            splitHovered_ = nextSplitHover;
            invalidateMainItem(oldHover);
            invalidateMainItem(nextHover);
            if (oldSplit || nextSplitHover) invalidateSplitHandle();
            updateTooltipForHover(nextHover);
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }

    case WM_MOUSELEAVE:
        if (!draggingSplit_ && !draggingTab_ && !isDraggingAnyScrollbar()) {
            for (ScrollPane pane : {ScrollPane::Editor, ScrollPane::Preview}) {
                PaneScrollbarState& sb = paneScrollbar(pane);
                if (sb.hovered || sb.thumbHovered) {
                    sb.hovered = false;
                    sb.thumbHovered = false;
                    if (sb.canScroll) {
                        wakePaneScrollbar(pane, false);
                    }
                }
            }
            const bool preserveMaxHover = (hoveredId_ == static_cast<int>(ID_WIN_MAX));
            const bool preserveMaxPress = (pressedId_ == static_cast<int>(ID_WIN_MAX));
            if ((!preserveMaxHover && hoveredId_ != 0) ||
                (!preserveMaxPress && pressedId_ != 0) ||
                splitHovered_) {
                const int oldHover = preserveMaxHover ? 0 : hoveredId_;
                const int oldPress = (preserveMaxPress || GetCapture() == hwnd) ? 0 : pressedId_;
                const bool oldSplit = splitHovered_;
                if (!preserveMaxHover) hoveredId_ = 0;
                if (!preserveMaxPress && GetCapture() != hwnd) pressedId_ = 0;
                splitHovered_ = false;
                invalidateMainItem(oldHover);
                invalidateMainItem(oldPress);
                if (oldSplit) invalidateSplitHandle();
                updateTooltipForHover(0);
            }
            if (hoveredTabHit_.part != TabHitPart::None ||
                (GetCapture() != hwnd && pressedTabHit_.part != TabHitPart::None)) {
                hoveredTabHit_ = {};
                if (GetCapture() != hwnd) pressedTabHit_ = {};
                invalidateTopBar();
            }
        }
        return 0;

    case WM_LBUTTONDOWN: {
        if (recordingAction_ != HotkeyAction::None) {
            cancelHotkeyRecording(true);
        }
        hideTooltip();
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        const int preHit = hitTestMainId(x, y);
        const TabHit preTabHit = hitTestTabBarLayout(tabBarLayout_, x, y);
        if (fontPopoverVisible_ && preHit != static_cast<int>(ID_FONT_POPOVER)) {
            hideFontPopover();
        }
        if (tabDropdownVisible_ && preTabHit.part != TabHitPart::DropdownButton) {
            hideTabDropdown();
        }
        auto tryStartScrollDrag = [&](ScrollPane pane) -> bool {
            PaneScrollbarState& sb = paneScrollbar(pane);
            if (settingsPageVisible_ || pageAnimActive_ || !sb.canScroll ||
                sb.thumbRect.bottom <= sb.thumbRect.top || !ptIn(sb.trackRect, x, y)) {
                return false;
            }
            if (ptIn(sb.thumbRect, x, y)) {
                sb.dragging = true;
                sb.dragOffset = y - static_cast<int>(sb.thumbRect.top);
            } else {
                const int trackH = static_cast<int>(sb.trackRect.bottom - sb.trackRect.top);
                const int thumbH = static_cast<int>(sb.thumbRect.bottom - sb.thumbRect.top);
                const int travel = std::max(1, trackH - thumbH);
                const int targetTop = std::clamp(y - thumbH / 2 - static_cast<int>(sb.trackRect.top), 0, travel);
                const double ratio = std::clamp(static_cast<double>(targetTop) / static_cast<double>(travel), 0.0, 1.0);
                sb.dragging = true;
                sb.dragOffset = thumbH / 2;
                applyPaneScrollRatio(pane, ratio, false);
            }
            SetCapture(hwnd);
            wakePaneScrollbar(pane, true);
            return true;
        };
        if (tryStartScrollDrag(ScrollPane::Preview) || tryStartScrollDrag(ScrollPane::Editor)) {
            return 0;
        }
        if (canDragSplit() && ptIn(splitHandleRect_, x, y)) {
            draggingSplit_ = true;
            splitDragPending_ = false;
            splitInteractiveResizeActive_ = false;
            lastSplitDragQpc_ = 0;
            SetCapture(hwnd);
            // Defer hiding child HWNDs / entering interactiveResize until actual drag motion
            // begins in WM_MOUSEMOVE so a stationary click on the splitter never churns SwapChains or tiles.
            invalidateSplitHandle();
            return 0;
        }
        if (hitTestTabBarLayout(tabBarLayout_, x, y).part != TabHitPart::None) {
            handleTabBarLeftPress(x, y);
            return 0;
        }
        if (preHit != 0) {
            const int prevPress = pressedId_;
            pressedId_ = preHit;
            SetCapture(hwnd);
            invalidateMainItem(prevPress);
            invalidateMainItem(preHit);
            return 0;
        }
        if (pageAnimActive_ && ptIn(pageSnapRect_, x, y)) {
            stopPageAnimation(true, true);
        }
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (canDragSplit() && ptIn(splitHandleRect_, x, y)) {
            splitDragPending_ = false;
            vsyncClock_.clearActive(kVsyncSplitDrag);
            if (splitDragCompositing_) {
                endSplitDragCompositing(true);
            }
            if (splitInteractiveResizeActive_) {
                splitInteractiveResizeActive_ = false;
                if (!inSizeMove_) {
                    endInteractivePaneResize();
                }
            }
            splitRatio_ = 0.5;
            settings_.splitPercent = 50;
            saveSettings(settings_);
            layoutWorkspacePanes(true);
            showToast(tr(L"\u5DF2\u6062\u590D 50% / 50% \u5206\u680F\u6BD4\u4F8B", L"Reset split ratio to 50% / 50%"));
            return 0;
        }
        if (hitTestTabBarLayout(tabBarLayout_, x, y).part != TabHitPart::None) {
            handleTabBarLeftPress(x, y);
            return 0;
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        const ScrollPane wasDraggingScroll = activeDraggingScrollPane();
        const bool wasDraggingSplit = draggingSplit_;
        const bool wasDraggingTab = draggingTab_;
        const bool wasTabDragPending = tabDragPending_;
        const TabHit wasPressedTab = pressedTabHit_;
        const int wasPressed = pressedId_;
        editorScroll_.dragging = false;
        previewScroll_.dragging = false;
        draggingSplit_ = false;
        draggingTab_ = false;
        tabDragPending_ = false;
        dragTabIndex_ = -1;
        pressedTabHit_ = {};
        pressedId_ = 0;
        if (GetCapture() == hwnd) ReleaseCapture();

        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (wasDraggingScroll != ScrollPane::None) {
            if (scrollbarDragPending_ && scrollbarDragPaneId_ >= 0) {
                scrollbarDragPending_ = false;
                applyPaneScrollRatio(static_cast<ScrollPane>(scrollbarDragPaneId_), scrollbarDragRatio_, false);
                vsyncClock_.requestOneShot();
            }
            scrollbarDragPaneId_ = -1;
            PaneScrollbarState& sb = paneScrollbar(wasDraggingScroll);
            sb.hovered = sb.canScroll && ptIn(sb.trackRect, x, y);
            sb.thumbHovered = sb.hovered && ptIn(sb.thumbRect, x, y);
            wakePaneScrollbar(wasDraggingScroll, true);
            return 0;
        }
        if (wasDraggingSplit) {
            const bool didMoveSplit = splitDragPending_ || splitDragCompositing_ || splitInteractiveResizeActive_;
            flushPendingSplitDrag();
            if (didMoveSplit) {
                saveSettings(settings_);
            }
            if (splitDragCompositing_) {
                // Reveal child SwapChains while interactiveResize is still active (fast direct
                // viewport render, no blocking 512px tile rebuild), then settle tiles afterwards.
                endSplitDragCompositing(true);
            } else {
                invalidateSplitHandle();
                if (window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
                    if (preview_ && IsWindowVisible(preview_)) previewView_.presentIfDirty();
                    if (editor_ && IsWindowVisible(editor_)) sciSend(SCI_WIN_PRESENT_NOW, 0, 0);
                    if (GetUpdateRect(window_, nullptr, FALSE) != FALSE) UpdateWindow(window_);
                }
            }
            if (splitInteractiveResizeActive_) {
                splitInteractiveResizeActive_ = false;
                if (!inSizeMove_) {
                    endInteractivePaneResize();
                }
            }
            return 0;
        }
        if (wasDraggingTab || wasTabDragPending) {
            tabDragDirty_ = false;
            hoveredTabHit_ = hitTestTabBarLayout(tabBarLayout_, x, y);
            ensureActiveTabVisible();
            invalidateTopBar();
            return 0;
        }
        if (wasPressedTab.part != TabHitPart::None) {
            const TabHit curHit = hitTestTabBarLayout(tabBarLayout_, x, y);
            hoveredTabHit_ = curHit;
            invalidateTopBar();
            if (curHit == wasPressedTab) {
                switch (curHit.part) {
                case TabHitPart::DropdownButton:
                    toggleTabDropdown();
                    break;
                case TabHitPart::TabClose:
                    closeTab(curHit.tabIndex);
                    break;
                case TabHitPart::NewTabButton:
                    handleCommand(ID_TAB_NEW);
                    break;
                case TabHitPart::ScrollLeftButton:
                    handleCommand(ID_TAB_SCROLL_LEFT);
                    break;
                case TabHitPart::ScrollRightButton:
                    handleCommand(ID_TAB_SCROLL_RIGHT);
                    break;
                default:
                    break;
                }
            }
            return 0;
        }
        const int hit = hitTestMainId(x, y);
        invalidateMainItem(wasPressed);
        if (hit != wasPressed) invalidateMainItem(hit);
        if (hit != 0 && hit == wasPressed) {
            handleCommand(static_cast<UINT>(hit));
        }
        return 0;
    }

    case WM_XBUTTONDOWN:
        if (GET_XBUTTON_WPARAM(wParam) == XBUTTON1 &&
            settingsPageVisible_ && settingsSubPage_ != SettingsSubPage::Root) {
            setSettingsSubPage(SettingsSubPage::Root);
            return TRUE;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_MBUTTONDOWN: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        const TabHit hit = hitTestTabBarLayout(tabBarLayout_, x, y);
        if ((hit.part == TabHitPart::TabBody || hit.part == TabHitPart::TabClose) && hit.tabIndex >= 0) {
            middlePressTabIndex_ = hit.tabIndex;
            SetCapture(hwnd);
            return 0;
        }
        return 0;
    }

    case WM_MBUTTONUP: {
        const int targetTab = middlePressTabIndex_;
        middlePressTabIndex_ = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (targetTab >= 0) {
            const int x = GET_X_LPARAM(lParam);
            const int y = GET_Y_LPARAM(lParam);
            const TabHit hit = hitTestTabBarLayout(tabBarLayout_, x, y);
            if ((hit.part == TabHitPart::TabBody || hit.part == TabHitPart::TabClose) &&
                hit.tabIndex == targetTab) {
                closeTab(targetTab);
            }
        }
        return 0;
    }

    case WM_RBUTTONUP: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        const TabHit hit = hitTestTabBarLayout(tabBarLayout_, x, y);
        if ((hit.part == TabHitPart::TabBody || hit.part == TabHitPart::TabClose) &&
            hit.tabIndex >= 0 && hit.tabIndex < static_cast<int>(tabs_.size())) {
            POINT screenPt{x, y};
            ClientToScreen(hwnd, &screenPt);
            showTabContextMenu(hit.tabIndex, screenPt.x, screenPt.y);
            return 0;
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (scrollbarDragPending_ && scrollbarDragPaneId_ >= 0) {
            scrollbarDragPending_ = false;
            applyPaneScrollRatio(static_cast<ScrollPane>(scrollbarDragPaneId_), scrollbarDragRatio_, false);
            vsyncClock_.requestOneShot();
        }
        scrollbarDragPaneId_ = -1;
        for (ScrollPane pane : {ScrollPane::Editor, ScrollPane::Preview}) {
            PaneScrollbarState& sb = paneScrollbar(pane);
            if (sb.dragging) {
                sb.dragging = false;
                wakePaneScrollbar(pane, true);
            }
        }
        if (draggingSplit_ || splitDragCompositing_ || splitInteractiveResizeActive_) {
            const bool didMoveSplit = splitDragPending_ || splitDragCompositing_ || splitInteractiveResizeActive_;
            draggingSplit_ = false;
            flushPendingSplitDrag();
            if (didMoveSplit) {
                saveSettings(settings_);
            }
            if (splitDragCompositing_) {
                endSplitDragCompositing(true);
            } else {
                invalidateSplitHandle();
                if (window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
                    if (preview_ && IsWindowVisible(preview_)) previewView_.presentIfDirty();
                    if (editor_ && IsWindowVisible(editor_)) sciSend(SCI_WIN_PRESENT_NOW, 0, 0);
                    if (GetUpdateRect(window_, nullptr, FALSE) != FALSE) UpdateWindow(window_);
                }
            }
            if (splitInteractiveResizeActive_) {
                splitInteractiveResizeActive_ = false;
                if (!inSizeMove_) {
                    endInteractivePaneResize();
                }
            }
        }
        if (draggingTab_ || tabDragPending_ || pressedTabHit_.part != TabHitPart::None || middlePressTabIndex_ != -1) {
            tabDragDirty_ = false;
            draggingTab_ = false;
            tabDragPending_ = false;
            dragTabIndex_ = -1;
            pressedTabHit_ = {};
            middlePressTabIndex_ = -1;
            invalidateTopBar();
        }
        if (pressedId_ != 0) {
            const int prev = pressedId_;
            pressedId_ = 0;
            invalidateMainItem(prev);
        }
        return 0;

    case WM_COMMAND:
        handleCommand(LOWORD(wParam));
        return 0;

    case WM_NOTIFY: {
        auto* header = reinterpret_cast<NMHDR*>(lParam);
        if (header && header->hwndFrom == editor_) {
            const auto* scn = reinterpret_cast<SCNotification*>(lParam);
            TabState* tab = activeTabPtr();
            if (header->code == SCN_SAVEPOINTREACHED && !initializing_ && tab) {
                if (!tab->savepointInvalid) {
                    tab->dirty = false;
                    updateTitle();
                    updateMetrics();
                    invalidateTopBar();
                }
            } else if (header->code == SCN_SAVEPOINTLEFT && !initializing_ && tab) {
                tab->dirty = true;
                tab->reusablePlaceholder = false;
                updateTitle();
                updateMetrics();
                invalidateTopBar();
            } else if (header->code == SCN_MODIFIED && !initializing_ && tab &&
                       (scn->modificationType & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT))) {
                const bool wasDirty = tab->dirty;
                tab->dirty = true;
                tab->reusablePlaceholder = false;
                if (!wasDirty) {
                    updateTitle();
                    invalidateTopBar();
                }
                updateMetrics();
                const size_t pos = static_cast<size_t>(std::max<Sci_Position>(0, scn->position));
                const size_t len = static_cast<size_t>(std::max<Sci_Position>(0, scn->length));
                const int linesAdded = static_cast<int>(scn->linesAdded);
                const int modLine = static_cast<int>(std::max<LRESULT>(0,
                    sciSend(SCI_LINEFROMPOSITION, static_cast<WPARAM>(pos), 0)));
                blockStateCache_.invalidateFromLine(modLine);
                const size_t docLen = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
                if (appliedEditorStylesValid_) {
                    // Perf: Avoid O(N) vector::insert/erase shifts on every keystroke for > 64 KiB documents
                    // where syntax restyling is already debounced.
                    if (docLen > 65536u) {
                        invalidateAppliedStyles();
                    } else if ((scn->modificationType & SC_MOD_INSERTTEXT) != 0) {
                        if (pos <= appliedEditorStyles_.size()) {
                            appliedEditorStyles_.insert(
                                appliedEditorStyles_.begin() + static_cast<ptrdiff_t>(pos), len, 0xFFu);
                        } else {
                            invalidateAppliedStyles();
                        }
                    } else if ((scn->modificationType & SC_MOD_DELETETEXT) != 0) {
                        if (pos + len <= appliedEditorStyles_.size()) {
                            appliedEditorStyles_.erase(
                                appliedEditorStyles_.begin() + static_cast<ptrdiff_t>(pos),
                                appliedEditorStyles_.begin() + static_cast<ptrdiff_t>(pos + len));
                        } else {
                            invalidateAppliedStyles();
                        }
                    }
                }
                if (TabState* activeTab = activeTabPtr()) {
                    activeTab->approxBytes = docLen;
                }
                styledWindowStartLine_ = 0;
                styledWindowEndLine_ = 0;
                const UINT restyleDelayMs = computeRestyleDebounceMs(docLen);
                if (restyleDelayMs == 0u) {
                    restylePending_ = false;
                    if (window_) KillTimer(window_, TIMER_RESTYLE_DEBOUNCE);
                    restyleEditor();
                } else {
                    restylePending_ = true;
                    if (window_) {
                        SetTimer(window_, TIMER_RESTYLE_DEBOUNCE, restyleDelayMs, nullptr);
                    } else {
                        restylePending_ = false;
                        restyleEditor();
                    }
                }
                bool needPreviewRefresh = true;
                if (!settings_.syncScroll && previewWindowActive_ &&
                    previewWindowTabId_ == tab->id && shouldUseWindowedPreview(docLen)) {
                    const WindowedEditImpact impact = classifyWindowedEditImpact(
                        modLine, linesAdded, previewWindowStartLine_, previewWindowEndLine_);
                    const int newTotalLines = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
                    if (impact == WindowedEditImpact::AfterWindow) {
                        // Edit is strictly after the rendered slice; preview stays untouched in place.
                        previewWindowTotalLines_ = newTotalLines;
                        previewWindowTruncBot_ = (previewWindowEndLine_ < newTotalLines);
                        needPreviewRefresh = false;
                        updatePaneScrollbar(ScrollPane::Preview, false);
                    } else if (impact == WindowedEditImpact::BeforeWindow &&
                               !(previewSlideScheduler_.inFlight() && linesAdded != 0)) {
                        // Edit is strictly above the rendered slice: shift window line coordinates and
                        // only re-parse on debounce if entering fence/math block state actually changed.
                        previewWindowStartLine_ = std::max(0, previewWindowStartLine_ + linesAdded);
                        previewWindowEndLine_ = std::max(previewWindowStartLine_ + 1, previewWindowEndLine_ + linesAdded);
                        previewWindowByteStart_ = static_cast<size_t>(std::max<LRESULT>(0,
                            sciSend(SCI_POSITIONFROMLINE, static_cast<WPARAM>(previewWindowStartLine_), 0)));
                        previewWindowByteEnd_ = (previewWindowEndLine_ < newTotalLines)
                            ? static_cast<size_t>(std::max<LRESULT>(0,
                                sciSend(SCI_POSITIONFROMLINE, static_cast<WPARAM>(previewWindowEndLine_), 0)))
                            : docLen;
                        if (previewWindowLastAnchoredLine_ >= 0.0) {
                            previewWindowLastAnchoredLine_ = std::clamp(
                                previewWindowLastAnchoredLine_ + static_cast<double>(linesAdded),
                                0.0, static_cast<double>(std::max(0, newTotalLines - 1)));
                        }
                        previewWindowTotalLines_ = newTotalLines;
                        previewWindowTruncTop_ = (previewWindowStartLine_ > 0);
                        previewWindowTruncBot_ = (previewWindowEndLine_ < newTotalLines);
                        if (previewWindowHasInFlightDragTarget_) {
                            previewWindowInFlightDragTargetLine_ = std::clamp(
                                previewWindowInFlightDragTargetLine_ + static_cast<double>(linesAdded),
                                0.0, static_cast<double>(std::max(0, newTotalLines - 1)));
                        }
                        if (pendingWindowedEditKind_ == PendingWindowedEditKind::None) {
                            pendingWindowedEditKind_ = PendingWindowedEditKind::UpstreamOnly;
                        }
                        updatePaneScrollbar(ScrollPane::Preview, false);
                    } else {
                        previewParseGen_.fetch_add(1, std::memory_order_acq_rel);
                        previewSlideScheduler_.reset();
                        pendingWindowedEditKind_ = PendingWindowedEditKind::DirectOverlap;
                    }
                } else {
                    // Invalidate any in-flight async/windowed preview parse from before this edit.
                    previewParseGen_.fetch_add(1, std::memory_order_acq_rel);
                    previewSlideScheduler_.reset();
                    pendingWindowedEditKind_ = PendingWindowedEditKind::DirectOverlap;
                }
                if (needPreviewRefresh) {
                    schedulePreviewRefresh();
                }
                updatePaneScrollbar(ScrollPane::Editor, false);
            } else if (header->code == SCN_MARGINCLICK && scn->margin == 0) {
                SetFocus(editor_);
                if ((scn->modifiers & SCMOD_SHIFT) != 0) {
                    sciSend(SCI_SETCURRENTPOS, static_cast<WPARAM>(scn->position), 0);
                } else {
                    sciSend(SCI_GOTOPOS, static_cast<WPARAM>(scn->position), 0);
                }
            } else if (header->code == SCN_UPDATEUI && !initializing_) {
                if (scn->updated & SC_UPDATE_CONTENT) {
                    updateMetrics();
                    if (window_ && !marginUpdatePosted_) {
                        marginUpdatePosted_ = true;
                        PostMessageW(window_, WM_UPDATE_EDITOR_MARGINS, 0, 0);
                    }
                    updatePaneScrollbar(ScrollPane::Editor, false);
                }
                if (!syncingScroll_ && !draggingSplit_ && !isDraggingAnyScrollbar() && (scn->updated & SC_UPDATE_V_SCROLL)) {
                    const size_t docLen = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
                    if (shouldUseWindowedSyntax(docLen)) {
                        const int totalLines = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
                        const int firstVis = std::max(0, static_cast<int>(sciSend(SCI_GETFIRSTVISIBLELINE, 0, 0)));
                        const int linesOnScreen = std::max(1, static_cast<int>(sciSend(SCI_LINESONSCREEN, 0, 0)));
                        const int visFirstDoc = std::clamp(
                            static_cast<int>(sciSend(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(firstVis), 0)),
                            0, totalLines - 1);
                        const int visLastDoc = std::clamp(
                            static_cast<int>(sciSend(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(firstVis + linesOnScreen + 1), 0)),
                            visFirstDoc, totalLines - 1);
                        const TabState* activeTab = activeTabPtr();
                        if (!activeTab || styledWindowTabId_ != activeTab->id ||
                            editorViewportNeedsRestyle(visFirstDoc, visLastDoc,
                                styledWindowStartLine_, styledWindowEndLine_, totalLines)) {
                            if ((editorSmoothActive_ || inVsyncStep_) && window_) {
                                // Non-resetting leading-throttle timer: keeps smooth scrolling hitch-free
                                // while refreshing visible syntax styling every ~45 ms.
                                if (!restylePending_) {
                                    restylePending_ = true;
                                    SetTimer(window_, TIMER_RESTYLE_DEBOUNCE, 45, nullptr);
                                }
                            } else {
                                restyleEditor();
                            }
                        }
                    }

                    const int curEdPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
                    const bool isProgrammaticEcho = (lastProgrammaticEditorScrollPx_ >= 0 &&
                        std::abs(curEdPx - lastProgrammaticEditorScrollPx_) <= 1);
                    if (isProgrammaticEcho) {
                        lastProgrammaticEditorScrollPx_ = -1;
                    } else if (!settings_.syncScroll) {
                        // Sync scroll is OFF: keep preview completely isolated from editor scrolling.
                        lastProgrammaticEditorScrollPx_ = -1;
                        updatePaneScrollbar(ScrollPane::Editor, true);
                        if (!inVsyncStep_) {
                            vsyncClock_.requestOneShot();
                        }
                    } else {
                        const bool previewActivelyDriving = (scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Preview)) &&
                            (previewView_.hasActiveFrameWork() || qpcSeconds(scrollSyncLeaderQpc_, qpcNow()) < 0.25);
                        if (previewActivelyDriving && !editorSmoothActive_) {
                            // Suppress background WrapLines/VScroll echoes while Preview owns the active scroll gesture.
                            lastProgrammaticEditorScrollPx_ = -1;
                            updatePaneScrollbar(ScrollPane::Editor, false);
                        } else {
                            lastProgrammaticEditorScrollPx_ = -1;
                            scrollSyncLeaderPane_ = static_cast<int>(ScrollPane::Editor);
                            scrollSyncLeaderQpc_ = qpcNow();
                            if (preview_) {
                                previewView_.cancelSmoothScroll();
                            }
                            needSyncEditorFromPreview_ = false;
                            if (inVsyncStep_) {
                                needSyncPreviewFromEditor_ = true;
                                updatePaneScrollbar(ScrollPane::Editor, true);
                            } else {
                                syncPreviewToEditor();
                                scheduleWindowedPreviewRecenterIfNeeded(editorTopDocLine());
                                updatePaneScrollbar(ScrollPane::Editor, true);
                                updatePaneScrollbar(ScrollPane::Preview, true);
                                vsyncClock_.requestOneShot();
                            }
                        }
                    }
                }
            }
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (forwardingWheel_) return 0;
        POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        POINT clientPt = screenPt;
        ScreenToClient(hwnd, &clientPt);

        if (ptIn(topBarRect_, clientPt.x, clientPt.y) && tabBarLayout_.overflowing) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (delta != 0) {
                const int dpi = px::windowDpi(hwnd);
                const int step = static_cast<int>(std::lround(-(static_cast<double>(delta) / WHEEL_DELTA) * px::dpiScale(76, dpi)));
                scrollTabBarBy(step);
                hoveredTabHit_ = hitTestTabBarLayout(tabBarLayout_, clientPt.x, clientPt.y);
            }
            return 0;
        }

        if (!settingsPageVisible_ && (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (delta != 0) {
                applyFontSizePt(settings_.fontSizePt + (delta > 0 ? 1 : -1), true);
            }
            return 0;
        }

        if (pageAnimActive_) {
            stopPageAnimation(true, true);
        }

        HWND target = nullptr;
        if (settingsPageVisible_ && settingsPage_ && IsWindowVisible(settingsPage_)) {
            target = settingsPage_;
        } else if (!settingsPageVisible_) {
            if (ptIn(previewScroll_.trackRect, clientPt.x, clientPt.y) && preview_ && IsWindowVisible(preview_)) {
                target = preview_;
            } else if (ptIn(editorScroll_.trackRect, clientPt.x, clientPt.y) && editor_ && IsWindowVisible(editor_)) {
                target = editor_;
            }
            if (!target) {
                if (editor_ && IsWindowVisible(editor_) && ptIn(editorCardRect_, clientPt.x, clientPt.y)) {
                    target = editor_;
                } else if (preview_ && IsWindowVisible(preview_) && ptIn(previewCardRect_, clientPt.x, clientPt.y)) {
                    target = preview_;
                }
            }
        }
        if (target) {
            RECT targetRc{};
            GetWindowRect(target, &targetRc);
            if (targetRc.right > targetRc.left && targetRc.bottom > targetRc.top) {
                const int cx = std::clamp(static_cast<int>(screenPt.x),
                    static_cast<int>(targetRc.left) + 1, static_cast<int>(targetRc.right) - 1);
                const int cy = std::clamp(static_cast<int>(screenPt.y),
                    static_cast<int>(targetRc.top) + 1, static_cast<int>(targetRc.bottom) - 1);
                if (settings_.syncScroll && !settingsPageVisible_ && (GetKeyState(VK_CONTROL) & 0x8000) == 0) {
                    const ScrollPane pane = (target == preview_) ? ScrollPane::Preview : ScrollPane::Editor;
                    claimScrollSyncLeader(pane);
                }
                forwardingWheel_ = true;
                SendMessageW(target, WM_MOUSEWHEEL, wParam, MAKELPARAM(cx, cy));
                forwardingWheel_ = false;
                if (!settingsPageVisible_ && (GetKeyState(VK_CONTROL) & 0x8000) == 0) {
                    const ScrollPane pane = (target == preview_) ? ScrollPane::Preview : ScrollPane::Editor;
                    if (paneScrollbar(pane).canScroll) {
                        wakePaneScrollbar(pane, true);
                    }
                }
                return 0;
            }
        }
        return 0;
    }

    case WM_MOUSEHWHEEL: {
        POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        POINT clientPt = screenPt;
        ScreenToClient(hwnd, &clientPt);
        if (ptIn(topBarRect_, clientPt.x, clientPt.y) && tabBarLayout_.overflowing) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (delta != 0) {
                const int dpi = px::windowDpi(hwnd);
                const int step = static_cast<int>(std::lround((static_cast<double>(delta) / WHEEL_DELTA) * px::dpiScale(76, dpi)));
                scrollTabBarBy(step);
                hoveredTabHit_ = hitTestTabBarLayout(tabBarLayout_, clientPt.x, clientPt.y);
            }
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    case WM_APP_VSYNC_FRAME:
        onVsyncFrame();
        return 0;

    case WM_APP_EDITOR_SCROLL_WAKE:
        if (wParam != 0) {
            editorSmoothActive_ = true;
            vsyncClock_.requestActive(kVsyncEditorScroll);
        } else {
            editorSmoothActive_ = false;
            vsyncClock_.clearActive(kVsyncEditorScroll);
        }
        vsyncClock_.requestOneShot();
        return 0;

    case WM_APP_PREVIEW_PARSED:
        handleAsyncPreviewParsed();
        return 0;

    case WM_TIMER:
        if (wParam == TIMER_TOAST) {
            hideToast();
        } else if (wParam == TIMER_WS_SCROLL_HOLD) {
            KillTimer(hwnd, TIMER_WS_SCROLL_HOLD);
            if (wsScrollAnimActive_ && wsScrollHoldPending_) {
                wsScrollHoldPending_ = false;
                wsScrollAnimLastQpc_ = qpcNow();
                vsyncClock_.requestActive(kVsyncWsScrollbars);
                vsyncClock_.requestOneShot();
            }
        } else if (wParam == TIMER_TOOLTIP) {
            KillTimer(hwnd, TIMER_TOOLTIP);
            if (tooltipPendingId_ != 0 && tooltipPendingId_ == hoveredId_ && pressedId_ == 0) {
                showTooltipForId(tooltipPendingId_);
            }
            tooltipPendingId_ = 0;
        } else if (wParam == TIMER_RAIL_COLLAPSE) {
            KillTimer(hwnd, TIMER_RAIL_COLLAPSE);
            POINT pt{};
            bool stillOver = false;
            if (railOverlay_ && railOverlayShown_ && GetCursorPos(&pt)) {
                if (ScreenToClient(railOverlay_, &pt)) {
                    const int dpi = px::windowDpi(hwnd);
                    stillOver = ptIn(railCurCardRect_, pt.x, pt.y) ||
                                ptIn(railHitZoneRect_, pt.x, pt.y) ||
                                ptIn(railEdgeBridgeRect(dpi), pt.x, pt.y);
                }
            }
            if (!stillOver && railOverlayPressId_ == 0) {
                setRailHoverExpanded(false);
            }
        } else if (wParam == TIMER_PREVIEW_DEBOUNCE) {
            KillTimer(hwnd, TIMER_PREVIEW_DEBOUNCE);
            if (previewPendingSync_ && !settingsPageVisible_ && settings_.viewMode != ViewMode::Editor && preview_) {
                TabState* tab = activeTabPtr();
                const size_t docLen = editor_ ? static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0)) : 0u;
                if (tab && shouldUseWindowedPreview(docLen)) {
                    const PendingWindowedEditKind editKind = pendingWindowedEditKind_;
                    pendingWindowedEditKind_ = PendingWindowedEditKind::None;
                    previewPendingSync_ = false;
                    maybeNotifyLargeFileProtection(*tab, docLen);
                    const bool keepPreviewPinned = !settings_.syncScroll &&
                        previewWindowActive_ && previewWindowTabId_ == tab->id;
                    if (keepPreviewPinned && editKind == PendingWindowedEditKind::UpstreamOnly) {
                        const int totalLines = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
                        const BlockScanState nextEnter = scanBlockStateBeforeLine(
                            previewWindowStartLine_, totalLines, docLen);
                        if (sameBlockContext(nextEnter, previewWindowEnterState_)) {
                            updatePaneScrollbar(ScrollPane::Preview, false);
                        } else {
                            enqueueWindowedPreviewParse(tab->id, previewCurrentGlobalDocLine(), false, false, true);
                        }
                    } else {
                        const double anchor = keepPreviewPinned
                            ? previewCurrentGlobalDocLine()
                            : ((!settings_.syncScroll && tab->hasSavedPreviewTopDocLine)
                                ? tab->previewTopDocLine
                                : editorTopDocLine());
                        enqueueWindowedPreviewParse(tab->id, anchor, false, false, true);
                    }
                } else if (tab && docLen > 4096u) {
                    pendingWindowedEditKind_ = PendingWindowedEditKind::None;
                    const std::string_view mdView = activeEditorView();
                    if (!mdView.empty()) {
                        previewPendingSync_ = false;
                        enqueueAsyncPreviewParse(tab->id, mdView, hashMarkdownUtf8(mdView));
                    } else {
                        flushPendingPreview();
                    }
                } else {
                    pendingWindowedEditKind_ = PendingWindowedEditKind::None;
                    flushPendingPreview();
                }
            } else {
                flushPendingPreview();
            }
        } else if (wParam == TIMER_WINDOWED_PREVIEW_SLIDE) {
            KillTimer(hwnd, TIMER_WINDOWED_PREVIEW_SLIDE);
            WindowedSlideRequest req{};
            if (previewSlideScheduler_.onTimerFired(qpcNowMs(), req) &&
                !settingsPageVisible_ && settings_.viewMode != ViewMode::Editor && preview_) {
                TabState* tab = activeTabPtr();
                const size_t docLen = editor_ ? static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0)) : 0u;
                if (tab && shouldUseWindowedPreview(docLen)) {
                    double anchor = req.anchorLine;
                    if (!req.fromDrag && !req.fromOverscroll && settings_.syncScroll &&
                        settings_.viewMode != ViewMode::Preview &&
                        scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Editor)) {
                        anchor = editorTopDocLine();
                    }
                    enqueueWindowedPreviewParse(tab->id, anchor, req.fromDrag, req.fromOverscroll, false);
                } else {
                    previewSlideScheduler_.reset();
                }
            }
        } else if (wParam == TIMER_RESTYLE_DEBOUNCE) {
            KillTimer(hwnd, TIMER_RESTYLE_DEBOUNCE);
            if (restylePending_) {
                restylePending_ = false;
                restyleEditor();
            }
        } else if (wParam == TIMER_PANE_REVEAL) {
            KillTimer(hwnd, TIMER_PANE_REVEAL);
            completePaneReveal(true, false);
        } else if (wParam == TIMER_THEME_REFRESH) {
            KillTimer(hwnd, TIMER_THEME_REFRESH);
            themeRefreshPosted_ = false;
            const bool full = themeRefreshForceFull_;
            themeRefreshForceFull_ = false;
            if (full) {
                refreshTheme(false);
            } else {
                autoHideMon_ = nullptr;
                ++autoHideQueryGen_;
                handleSystemThemeRefresh();
            }
        } else if (wParam == TIMER_MAIN_BUF_TRIM) {
            KillTimer(hwnd, TIMER_MAIN_BUF_TRIM);
            if (!pageAnimActive_ && !splitDragCompositing_ && !inMainPaint_) {
                mainBuffer_.reset();
                mainLocalDirtyBuf_.reset();
            }
        } else if (wParam == TIMER_RAIL_BUF_TRIM) {
            KillTimer(hwnd, TIMER_RAIL_BUF_TRIM);
            if (!railExpandAnimActive_ && !navAnimActive_) {
                railOverlayBuf_.reset();
            }
        } else if (wParam == TIMER_IDLE_TRIM) {
            KillTimer(hwnd, TIMER_IDLE_TRIM);
            if (!windowActive_ && !exportingPdf_ && !pageAnimActive_ && !draggingSplit_) {
                trimMemory(TrimLevel::Idle);
            }
        }
        return 0;

    case WM_FONTCHANGE:
        ++fontVerifyGen_;
        {
            std::lock_guard<std::mutex> lock(fontVerifyMutex_);
            pendingVerifiedFonts_.reset();
        }
        invalidateSystemFontCache();
        if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
        themeRefreshForceFull_ = true;
        themeRefreshPosted_ = true;
        SetTimer(hwnd, TIMER_THEME_REFRESH, 120, nullptr);
        return 0;

    case WM_SETTINGCHANGE: {
        if (wParam == SPI_SETWORKAREA) {
            autoHideMon_ = nullptr;
            ++autoHideQueryGen_;
            if (IsZoomed(hwnd)) {
                SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                    SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        bool relevant = (lParam == 0) || (wParam == SPI_SETNONCLIENTMETRICS) || (wParam == SPI_SETICONTITLELOGFONT);
        if (!relevant && lParam != 0) {
            const auto* area = reinterpret_cast<const wchar_t*>(lParam);
            relevant = (_wcsicmp(area, L"ImmersiveColorSet") == 0) ||
                       (_wcsicmp(area, L"WindowsThemeElement") == 0) ||
                       (_wcsicmp(area, L"Policy") == 0);
        }
        if (relevant) {
            themeRefreshPosted_ = true;
            SetTimer(hwnd, TIMER_THEME_REFRESH, 120, nullptr);
        }
        return 0;
    }

    case WM_DWMCOLORIZATIONCOLORCHANGED:
        themeRefreshPosted_ = true;
        SetTimer(hwnd, TIMER_THEME_REFRESH, 120, nullptr);
        return 0;

    case WM_REFRESH_THEME:
        themeRefreshPosted_ = false;
        KillTimer(hwnd, TIMER_THEME_REFRESH);
        if (wParam != 0) {
            themeRefreshForceFull_ = false;
            refreshTheme(false);
        } else {
            autoHideMon_ = nullptr;
            ++autoHideQueryGen_;
            handleSystemThemeRefresh();
        }
        return 0;

    case WM_APPLY_BACKDROP:
        applyDeferredBackdrop();
        startupProfile_.backdropDone = true;
        maybeFinishDeferredStartupProfile();
        return 0;

    case WM_DEFERRED_STARTUP:
        runtime_.ensureCom();
        {
            const UINT winDpi = static_cast<UINT>(px::windowDpi(hwnd));
            if (winDpi != loadedIconDpi_) {
                loadAppIcons(winDpi);
            }
        }
        DragAcceptFiles(hwnd, TRUE);
        if (editor_) {
            sciSend(SCI_WIN_INIT_DRAGDROP, 0, 0);
        }
        if (window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
            repositionRailOverlay();
        }
        if (editor_) {
            syncEditorTechnology();
            applyEditorTheme();
            restyleEditor();
            if (IsWindowVisible(editor_)) {
                InvalidateRect(editor_, nullptr, FALSE);
            }
        }
        if (!settings_.fonts.isAllDefault()) {
            startDeferredFontVerification();
        }
        startDeferredStartupIoWorker();
        startupProfile_.deferredDone = true;
        maybeFinishDeferredStartupProfile();
        return 0;

    case WM_HOTKEYS_LOADED:
        handleHotkeysLoaded();
        return 0;

    case WM_STARTUP_FILE_READY:
        handleStartupFileReady();
        return 0;

    case WM_STARTUP_PREVIEW_READY:
        handleStartupPreviewReady();
        return 0;

    case WM_STARTUP_FILES_DONE:
        handleStartupFilesDone();
        return 0;

    case WM_UPDATE_EDITOR_MARGINS:
        marginUpdatePosted_ = false;
        if (!windowClosing_) {
            updateEditorMargins();
        }
        return 0;

    case WM_FONT_VERIFY_READY: {
        std::optional<ResolvedFonts> verified;
        {
            std::lock_guard<std::mutex> lock(fontVerifyMutex_);
            if (static_cast<uint64_t>(wParam) == fontVerifyGen_) {
                verified = std::move(pendingVerifiedFonts_);
            }
            pendingVerifiedFonts_.reset();
        }
        if (verified && *verified != resolvedFonts_) {
            resolvedFonts_ = std::move(*verified);
            px::setGlobalUiFonts(resolvedFonts_.zh, resolvedFonts_.en);
            if (window_) {
                createFonts(px::windowDpi(window_));
                for (auto& tab : tabs_) tab.cachedDpi = 0;
    tabLabelsDirty_ = true;
            }
            if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
            if (editor_) {
                syncEditorTechnology();
                applyEditorTheme();
                restyleEditor();
            }
            if (preview_) {
                previewView_.setFonts(resolvedFonts_);
            }
            if (window_) {
                layout();
                InvalidateRect(window_, nullptr, FALSE);
                if (editor_ && IsWindowVisible(editor_)) InvalidateRect(editor_, nullptr, FALSE);
                if (preview_ && IsWindowVisible(preview_)) InvalidateRect(preview_, nullptr, FALSE);
            }
        }
        return 0;
    }

    case WM_APPBAR_EDGE_READY: {
        autoHideQueryInFlight_ = false;
        const uint64_t msgGen = static_cast<uint64_t>(wParam) >> 4;
        const UINT mask = static_cast<UINT>(wParam) & 0xFu;
        HMONITOR mon = reinterpret_cast<HMONITOR>(lParam);
        if (msgGen == autoHideQueryGen_) {
            autoHideMon_ = mon;
            autoHideEdgesMask_ = mask;
            if (IsZoomed(hwnd) &&
                (MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != mon || mask != 0)) {
                SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                    SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        } else if (IsZoomed(hwnd)) {
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }

    case WM_COPYDATA: {
        if (windowClosing_) return 0;
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (!cds || cds->dwData != kSingleInstanceCopyDataMagic) {
            return 0;
        }
        std::vector<std::wstring> incoming;
        if (!decodeOpenFilesPayload(cds->lpData, cds->cbData, incoming)) {
            return 0;
        }
        for (auto& path : incoming) {
            if (!path.empty()) {
                pendingExternalFiles_.push_back(std::move(path));
            }
        }
        pendingExternalActivate_ = true;
        if (externalOpenReady_) {
            PostMessageW(hwnd, WM_OPEN_EXTERNAL_FILES, 0, 0);
        }
        return kSingleInstanceAck;
    }

    case WM_OPEN_EXTERNAL_FILES:
        processPendingExternalFiles();
        return 0;

    case WM_ENABLE:
        if (wParam != FALSE && !windowClosing_ && !exportingPdf_) {
            bool hasStartupReady = false;
            {
                std::lock_guard<std::mutex> lock(startupIoMutex_);
                hasStartupReady = !completedStartupFiles_.empty();
            }
            if (hasStartupReady) {
                PostMessageW(hwnd, WM_STARTUP_FILE_READY, 0, 0);
            }
            if (externalOpenReady_ && (pendingExternalActivate_ || !pendingExternalFiles_.empty())) {
                PostMessageW(hwnd, WM_OPEN_EXTERNAL_FILES, 0, 0);
            }
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_QUERYENDSESSION:
        if (exportingPdf_ || hasDirtyTabs()) {
            ShutdownBlockReasonCreate(hwnd,
                tr(L"\u5B58\u5728\u672A\u4FDD\u5B58\u7684\u6587\u6863\u6216\u6B63\u5728\u5BFC\u51FA PDF",
                   L"Unsaved documents or PDF export in progress"));
            return FALSE;
        }
        ShutdownBlockReasonDestroy(hwnd);
        return TRUE;

    case WM_ENDSESSION:
        ShutdownBlockReasonDestroy(hwnd);
        if (wParam != FALSE) {
            windowClosing_ = true;
            shutdownRequested_.store(true, std::memory_order_release);
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_CLOSE: {
        if (exportingPdf_ || confirmingClose_ || windowClosing_) return 0;
        if (isPixelMenuOpen()) {
            dismissActivePixelMenu();
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        struct ConfirmCloseGuard {
            bool& flag;
            explicit ConfirmCloseGuard(bool& f) : flag(f) { flag = true; }
            ~ConfirmCloseGuard() { flag = false; }
        } guard(confirmingClose_);
        if (confirmCloseAll()) {
            windowClosing_ = true;
            DestroyWindow(hwnd);
        }
        return 0;
    }

    case WM_DESTROY:
        windowClosing_ = true;
        shutdownRequested_.store(true, std::memory_order_release);
        stopPreviewParseWorker();
        vsyncClock_.stop();
        if (preview_) {
            previewView_.setInteractiveResize(false);
        }
        if (editor_ && IsWindow(editor_)) {
            sciSend(SCI_WIN_SET_INTERACTIVE_RESIZE, 0, 0);
            sciSend(SCI_WIN_SET_EXTERNAL_SCROLL_PUMP, 0, 0);
        }
        previewView_.setFrameWakeCallback({});
        KillTimer(hwnd, TIMER_TOAST);
        KillTimer(hwnd, TIMER_WS_SCROLL_HOLD);
        KillTimer(hwnd, TIMER_TOOLTIP);
        KillTimer(hwnd, TIMER_RAIL_COLLAPSE);
        KillTimer(hwnd, TIMER_MAIN_BUF_TRIM);
        KillTimer(hwnd, TIMER_RAIL_BUF_TRIM);
        KillTimer(hwnd, TIMER_IDLE_TRIM);
        KillTimer(hwnd, TIMER_PREVIEW_DEBOUNCE);
        KillTimer(hwnd, TIMER_WINDOWED_PREVIEW_SLIDE);
        KillTimer(hwnd, TIMER_RESTYLE_DEBOUNCE);
        KillTimer(hwnd, TIMER_PANE_REVEAL);
        KillTimer(hwnd, TIMER_THEME_REFRESH);
        restylePending_ = false;
        marginUpdatePosted_ = false;
        paneRevealPending_ = false;
        inSizeMove_ = false;
        windowResizePending_ = false;
        draggingSplit_ = false;
        splitDragPending_ = false;
        splitDragCompositing_ = false;
        splitOverlayActive_ = false;
        splitOverlayDirty_ = false;
        splitInteractiveResizeActive_ = false;
        splitDragRestoreFocus_ = false;
        teardownSplitDragOverlay(true);
        if (railVisual_) {
            railVisual_->destroy();
            railVisual_.reset();
        }
        if (editor_ && editorSubclassInstalled_ && IsWindow(editor_)) {
            RemoveWindowSubclass(editor_, editorSubclassProc, kEditorPaintSubclassId);
            editorSubclassInstalled_ = false;
        }
        stopTabBarAnimation(false);
        stopTabDropdownAnimation(false);
        stopSyntaxBarAnimation(false);
        stopNavAnimation();
        stopRailExpandAnimation(false);
        stopPageAnimation(false, false);
        pageEditSnap_.reset();
        pageSettingsSnap_.reset();
        pageChildScratchBuf_.reset();
        mainBuffer_.reset();
        mainLocalDirtyBuf_.reset();
        releaseAllTabDocs();
        sciFn_ = nullptr;
        sciPtr_ = 0;
        editor_ = nullptr;
        preview_ = nullptr;
        if (!startupCreateFailed_) {
            PostQuitMessage(0);
        }
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PRINTCLIENT: {
        HDC targetDc = reinterpret_cast<HDC>(wParam);
        RECT client{};
        GetClientRect(hwnd, &client);
        if (targetDc && client.right > 0 && client.bottom > 0) {
            px::CachedBuffer printBuf;
            HDC dc = printBuf.begin(targetDc, client.right, client.bottom, client, false);
            const bool prevAcrylic = acrylicBackdrop_;
            acrylicBackdrop_ = false;
            inMainPaint_ = true;
            paintMain(dc, client, client);
            inMainPaint_ = false;
            acrylicBackdrop_ = prevAcrylic;
            printBuf.present(targetDc, client, false);
        }
        return 0;
    }

    case WM_PAINT: {
        // Perf: Use a tight dirty-sized backing buffer for small partial invalidations
        // (e.g. button hover, scrollbar fade) instead of reallocating/blitting the full client.
        HRGN updateRgn = CreateRectRgn(0, 0, 0, 0);
        const int rgnType = updateRgn ? GetUpdateRgn(hwnd, updateRgn, FALSE) : ERROR;
        PAINTSTRUCT paint{};
        HDC rawDc = BeginPaint(hwnd, &paint);
        RECT client{};
        GetClientRect(hwnd, &client);
        const RECT dirty = paint.rcPaint;
        if (dirty.right > dirty.left && dirty.bottom > dirty.top &&
            client.right > 0 && client.bottom > 0) {
            const int dirtyW = static_cast<int>(dirty.right - dirty.left);
            const int dirtyH = static_cast<int>(dirty.bottom - dirty.top);
            const bool useLocalDirtyBuf = !pageAnimActive_ && !splitDragCompositing_ &&
                rgnType != COMPLEXREGION &&
                (dirtyW < client.right || dirtyH < client.bottom);
            const bool alphaAware = acrylicBackdrop_ || forceOpaqueBackdropPaint_;
            px::CachedBuffer& activeMainBuf = useLocalDirtyBuf ? mainLocalDirtyBuf_ : mainBuffer_;
            HDC dc = useLocalDirtyBuf
                ? activeMainBuf.begin(rawDc, dirtyW, dirtyH, dirty, alphaAware, nullptr, dirty.left, dirty.top, false)
                : activeMainBuf.begin(rawDc, client.right, client.bottom, dirty, alphaAware,
                    rgnType == COMPLEXREGION ? updateRgn : nullptr, 0, 0, true);
            auto excludeChild = [&](HWND child) {
                if (child && IsWindowVisible(child)) {
                    RECT cr{};
                    GetWindowRect(child, &cr);
                    MapWindowPoints(HWND_DESKTOP, hwnd, reinterpret_cast<POINT*>(&cr), 2);
                    activeMainBuf.excludeRect(cr);
                }
            };
            if (!alphaAware) {
                excludeChild(editor_);
                excludeChild(preview_);
            } else if (preview_ && IsWindowVisible(preview_)) {
                RECT pr{};
                GetClientRect(preview_, &pr);
                const int pw = static_cast<int>(pr.right - pr.left);
                const int ph = static_cast<int>(pr.bottom - pr.top);
                if (pw > 0 && ph > 0 && previewView_.hasCommittedFrameForSize(pw, ph)) {
                    excludeChild(preview_);
                }
            }
            if (splitOverlayActive_ && splitOverlay_ && splitOverlay_->hwnd && IsWindowVisible(splitOverlay_->hwnd)) {
                excludeChild(splitOverlay_->hwnd);
            }
            excludeChild(settingsPage_);
            inMainPaint_ = true;
            paintMain(dc, client, dirty);
            inMainPaint_ = false;
            // Fallback anti-tear pacing: when split-drag compositing runs on the GDI fallback path
            // without DirectComposition, synchronize BitBlt to DWM VBlank so the vertical splitter
            // does not tear across the single-buffered redirection bitmap.
            if (splitDragCompositing_ && !splitOverlayActive_) {
                DwmFlush();
            }
            activeMainBuf.present(rawDc, dirty, !alphaAware);
            if (!pageAnimActive_ && !splitDragCompositing_) {
                SetTimer(hwnd, TIMER_MAIN_BUF_TRIM, 20000, nullptr);
            }
        }
        if (updateRgn) DeleteObject(updateRgn);
        EndPaint(hwnd, &paint);
        return 0;
    }

    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// ----------------------------------------------------------------------------
// [SECTION:CONTROLS_AND_METRICS] Font/control creation, Scintilla setup, and DPI layout metrics
// ----------------------------------------------------------------------------

void Application::createFonts(int dpi) {
    const int d = std::max(96, dpi);
    auto replace = [](HFONT& target, HFONT next) {
        if (target) DeleteObject(target);
        target = next;
    };
    const wchar_t* uiFace = px::uiEnFontFamily();

    replace(displayFont_, px::createUiFont(px::dpiScale(28, d), FW_SEMIBOLD, uiFace));
    replace(titleFont_, px::createUiFont(px::dpiScale(18, d), FW_SEMIBOLD, uiFace));
    replace(uiFont_, px::createUiFont(px::dpiScale(15, d), FW_NORMAL, uiFace));
    replace(uiMediumFont_, px::createUiFont(px::dpiScale(14, d), FW_MEDIUM, uiFace));
    replace(uiMediumBoldFont_, px::createUiFont(px::dpiScale(14, d), FW_SEMIBOLD, uiFace));
    replace(uiSmallFont_, px::createUiFont(px::dpiScale(13, d), FW_NORMAL, uiFace));
    replace(uiSmallBoldFont_, px::createUiFont(px::dpiScale(13, d), FW_SEMIBOLD, uiFace));
    replace(uiCaptionFont_, px::createUiFont(px::dpiScale(12, d), FW_MEDIUM, uiFace));
    replace(uiMicroFont_, px::createUiFont(px::dpiScale(11, d), FW_MEDIUM, uiFace));
    cachedSyntaxToggleDpi_ = 0;
    cachedRailLabelDpi_ = 0;
    fontDpi_ = d;
}

void Application::ensureFontsForDpi(int dpi) {
    const int d = std::max(96, dpi);
    if (fontDpi_ == d && uiSmallFont_) return;
    createFonts(d);
    loadAppIcons(static_cast<UINT>(d));
    for (auto& tab : tabs_) tab.cachedDpi = 0;
    tabLabelsDirty_ = true;
    if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
}

void Application::ensureSettingsPageWindow() {
    if (settingsPage_ || !window_) return;
    if (!settingsClassReg_) {
        WNDCLASSEXW sc{sizeof(sc), 0, settingsProc, 0, 0, instance_, nullptr,
            LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, settingsClass, nullptr};
        RegisterClassExW(&sc);
        settingsClassReg_ = true;
    }
    settingsPage_ = CreateWindowExW(0, settingsClass, nullptr,
        WS_CHILD | WS_CLIPCHILDREN,
        0, 0, 1, 1, window_, nullptr, instance_, this);
    lastSettingsRect_ = RECT{0, 0, 0, 0};
}

void Application::ensureToastWindow() {
    if (toast_ || !window_) return;
    if (!toastClassReg_) {
        WNDCLASSEXW tc{sizeof(tc), CS_HREDRAW | CS_VREDRAW, toastProc, 0, 0, instance_, nullptr,
            LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, toastClass, nullptr};
        RegisterClassExW(&tc);
        toastClassReg_ = true;
    }
    toast_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, toastClass, nullptr,
        WS_POPUP,
        0, 0, 1, 1, window_, nullptr, instance_, this);
    if (toast_) {
        const DWORD corner = kDwmCornerRound;
        const HRESULT cornerHr = DwmSetWindowAttribute(toast_, kDwmWindowCornerPreference, &corner, sizeof(corner));
        toastUsesDwmRound_ = SUCCEEDED(cornerHr);
        if (toastUsesDwmRound_) {
            const COLORREF borderCol = palette_.inverseSurface;
            DwmSetWindowAttribute(toast_, kDwmBorderColor, &borderCol, sizeof(borderCol));
        }
    }
}

void Application::ensureFontPopoverWindow() {
    if (fontPopover_ || !window_) return;
    if (!fontPopoverClassReg_) {
        WNDCLASSEXW fpc{sizeof(fpc), CS_HREDRAW | CS_VREDRAW, fontPopoverProc, 0, 0, instance_, nullptr,
            LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, fontPopoverClass, nullptr};
        RegisterClassExW(&fpc);
        fontPopoverClassReg_ = true;
    }
    fontPopover_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, fontPopoverClass, nullptr,
        WS_POPUP,
        0, 0, 1, 1, window_, nullptr, instance_, this);
    if (fontPopover_) {
        const DWORD corner = kDwmCornerRound;
        const HRESULT cornerHr = DwmSetWindowAttribute(fontPopover_, kDwmWindowCornerPreference, &corner, sizeof(corner));
        fontPopoverUsesDwmRound_ = SUCCEEDED(cornerHr);
        if (fontPopoverUsesDwmRound_) {
            const COLORREF borderCol = palette_.dark
                ? blendColor(palette_.outlineVariant, palette_.onSurface, 0.24f)
                : palette_.outlineVariant;
            DwmSetWindowAttribute(fontPopover_, kDwmBorderColor, &borderCol, sizeof(borderCol));
        }
    }
}

void Application::ensureTabDropdownWindow() {
    if (tabDropdown_ || !window_) return;
    if (!tabDropdownClassReg_) {
        WNDCLASSEXW tdc{sizeof(tdc), CS_HREDRAW | CS_VREDRAW, tabDropdownProc, 0, 0, instance_, nullptr,
            LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, tabDropdownClass, nullptr};
        RegisterClassExW(&tdc);
        tabDropdownClassReg_ = true;
    }
    tabDropdown_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, tabDropdownClass, nullptr,
        WS_POPUP,
        0, 0, 1, 1, window_, nullptr, instance_, this);
}

void Application::ensureTooltipWindow() {
    if (tooltip_ || !window_) return;
    if (!tooltipClassReg_) {
        WNDCLASSEXW ttc{sizeof(ttc), CS_HREDRAW | CS_VREDRAW, tooltipProc, 0, 0, instance_, nullptr,
            LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, tooltipClass, nullptr};
        RegisterClassExW(&ttc);
        tooltipClassReg_ = true;
    }
    tooltip_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, tooltipClass, nullptr,
        WS_POPUP,
        0, 0, 1, 1, window_, nullptr, instance_, this);
    if (tooltip_) {
        const DWORD corner = kDwmCornerRound;
        const HRESULT cornerHr = DwmSetWindowAttribute(tooltip_, kDwmWindowCornerPreference, &corner, sizeof(corner));
        tooltipUsesDwmRound_ = SUCCEEDED(cornerHr);
        if (tooltipUsesDwmRound_) {
            const COLORREF borderCol = palette_.inverseSurface;
            DwmSetWindowAttribute(tooltip_, kDwmBorderColor, &borderCol, sizeof(borderCol));
        }
    }
}

bool Application::createControls() {
    createFonts(px::windowDpi(window_));
    lastEditorRect_ = RECT{0, 0, 0, 0};
    lastPreviewRect_ = RECT{0, 0, 0, 0};
    lastSettingsRect_ = RECT{0, 0, 0, 0};
    previewUnavailable_ = false;
    previewUnavailableNotified_ = false;
    previewInitErrorCode_ = 0;
    editorPaintSeq_ = 0;
    editorLastPaintW_ = 0;
    editorLastPaintH_ = 0;
    editorSubclassInstalled_ = false;

    SetLastError(0);
    editor_ = CreateWindowExW(0, L"Scintilla", nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP,
        0, 0, 1, 1, window_, ctrlId(ID_EDITOR), instance_, nullptr);
    if (!editor_ || !IsWindow(editor_)) {
        const DWORD err = GetLastError();
        editor_ = nullptr;
        tabs_.clear();
        activeTab_ = 0;
        if (!runtime_.scintillaRegistered) {
            startupErrorMessage_ = tr(
                L"\u65E0\u6CD5\u6CE8\u518C Scintilla \u7F16\u8F91\u5668\u7A97\u53E3\u7C7B\uFF0C\u5E94\u7528\u65E0\u6CD5\u542F\u52A8\u3002",
                L"Failed to register the Scintilla editor window class. The application cannot start.");
        } else {
            startupErrorMessage_ = std::wstring(tr(
                L"\u65E0\u6CD5\u521B\u5EFA\u7F16\u8F91\u5668\u63A7\u4EF6\uFF08\u9519\u8BEF\u7801 ",
                L"Failed to create the editor control (error ")) +
                std::to_wstring(err) +
                tr(L"\uFF09\uFF0C\u5E94\u7528\u65E0\u6CD5\u542F\u52A8\u3002", L"). The application cannot start.");
        }
        return false;
    }

    editorSubclassInstalled_ = (SetWindowSubclass(editor_, editorSubclassProc,
        kEditorPaintSubclassId, reinterpret_cast<DWORD_PTR>(this)) != FALSE);

    const LRESULT rawFn = SendMessageW(editor_, SCI_GETDIRECTFUNCTION, 0, 0);
    if (rawFn != 0) {
        std::memcpy(&sciFn_, &rawFn, sizeof(sciFn_));
    }
    sciPtr_ = static_cast<intptr_t>(SendMessageW(editor_, SCI_GETDIRECTPOINTER, 0, 0));
    sciSend(SCI_WIN_SET_EXTERNAL_SCROLL_PUMP, 1, reinterpret_cast<LPARAM>(window_));

    sciSend(SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DEFAULT, 0);
    syncEditorBufferedDraw();
    sciSend(SCI_SETFONTQUALITY, SC_EFF_QUALITY_LCD_OPTIMIZED, 0);
    const std::string localeUtf8 = wideToUtf8(px::systemDefaultLocaleName());
    sciSend(SCI_SETFONTLOCALE, 0, reinterpret_cast<LPARAM>(localeUtf8.c_str()));
    sciSend(SCI_SETCODEPAGE, SC_CP_UTF8, 0);
    sciSend(SCI_SETMARGINTYPEN, 0, SC_MARGIN_BACK);
    sciSend(SCI_SETMARGINMASKN, 0, 0);
    sciSend(SCI_SETMARGINCURSORN, 0, SC_CURSORARROW);
    sciSend(SCI_SETMARGINSENSITIVEN, 0, 1);
    sciSend(SCI_SETMARGINWIDTHN, 0, 0);
    sciSend(SCI_SETMARGINTYPEN, 1, SC_MARGIN_NUMBER);
    sciSend(SCI_SETMARGINMASKN, 1, 0);
    sciSend(SCI_SETMARGINSENSITIVEN, 1, 0);
    sciSend(SCI_SETMARGINWIDTHN, 1, 0);
    sciSend(SCI_SETCARETLINEVISIBLE, 1, 0);
    sciSend(SCI_SETCARETWIDTH, 2, 0);
    sciSend(SCI_SETMODEVENTMASK, SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT, 0);
    configureScintillaDoc();
    sciSend(SCI_SETVSCROLLBAR, 0, 0);
    sciSend(SCI_SETSCROLLWIDTHTRACKING, 1, 0);
    sciSend(SCI_SETLAYOUTCACHE, SC_CACHE_PAGE, 0);
    sciSend(SCI_SETPOSITIONCACHE, 4096, 0);
    sciSend(SCI_SETLAYOUTTHREADS,
        static_cast<WPARAM>(std::clamp(std::thread::hardware_concurrency(), 1u, 4u)), 0);
    sciSend(SCI_SETMOUSEWHEELCAPTURES, 0, 0);

    auto sciKey = [](int key, int mod) -> WPARAM {
        return static_cast<WPARAM>((key & 0xFFFF) | ((mod & 0xFFFF) << 16));
    };
    sciSend(SCI_CLEARCMDKEY, sciKey('D', SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('L', SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('L', SCMOD_CTRL | SCMOD_SHIFT), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('T', SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('T', SCMOD_CTRL | SCMOD_SHIFT), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('/', SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('\\', SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('[', SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey(']', SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('U', SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey('U', SCMOD_CTRL | SCMOD_SHIFT), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey(SCK_ADD, SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey(SCK_SUBTRACT, SCMOD_CTRL), 0);
    sciSend(SCI_CLEARCMDKEY, sciKey(SCK_DIVIDE, SCMOD_CTRL), 0);
    sciSend(SCI_ASSIGNCMDKEY, sciKey('C', SCMOD_CTRL), SCI_COPYALLOWLINE);
    sciSend(SCI_ASSIGNCMDKEY, sciKey('X', SCMOD_CTRL), SCI_CUTALLOWLINE);
    sciSend(SCI_ASSIGNCMDKEY, sciKey('Y', SCMOD_CTRL), SCI_REDO);
    sciSend(SCI_ASSIGNCMDKEY, sciKey('K', SCMOD_CTRL | SCMOD_SHIFT), SCI_LINEDELETE);

    const intptr_t initialDoc = static_cast<intptr_t>(sciSend(SCI_GETDOCPOINTER, 0, 0));
    if (initialDoc == 0) {
        tabs_.clear();
        activeTab_ = 0;
        if (editorSubclassInstalled_) {
            RemoveWindowSubclass(editor_, editorSubclassProc, kEditorPaintSubclassId);
            editorSubclassInstalled_ = false;
        }
        DestroyWindow(editor_);
        editor_ = nullptr;
        sciFn_ = nullptr;
        sciPtr_ = 0;
        startupErrorMessage_ = tr(
            L"\u7F16\u8F91\u5668\u65E0\u6CD5\u521D\u59CB\u5316\u9ED8\u8BA4\u6587\u6863\uFF0C\u5E94\u7528\u65E0\u6CD5\u542F\u52A8\u3002",
            L"The editor failed to initialize the default document. The application cannot start.");
        return false;
    }

    tabs_.clear();
    TabState initialTab{};
    initialTab.id = nextTabId_++;
    initialTab.untitledName = tr(L"\u672A\u547D\u540D.md", L"Untitled.md");
    initialTab.reusablePlaceholder = true;
    initialTab.needsRestyle = true;
    initialTab.sciDoc = initialDoc;
    sciSend(SCI_ADDREFDOCUMENT, 0, initialTab.sciDoc);
    tabs_.push_back(std::move(initialTab));
    activeTab_ = 0;

    // Fallback: If Direct2D preview creation fails, stay usable in Code-only mode and toast the error after reveal.
    SetLastError(0);
    const bool previewCreated = previewView_.create(
        window_, instance_, ID_PREVIEW, palette_, settings_.fontSizePt,
        resolvedFonts_, isEnglishUi(), settings_.limitLineWidth);
    preview_ = previewCreated ? previewView_.hwnd() : nullptr;
    if (preview_ && IsWindow(preview_)) {
        previewView_.setFrameWakeCallback([this]() {
            if (previewView_.hasActiveFrameWork()) {
                vsyncClock_.requestActive(kVsyncPreviewScroll);
            } else {
                vsyncClock_.clearActive(kVsyncPreviewScroll);
            }
            vsyncClock_.requestOneShot();
        });
        previewView_.setUserScrollInputCallback([this]() {
            if (syncingScroll_ || isDraggingAnyScrollbar() || draggingSplit_) return;
            if (settings_.syncScroll) {
                claimScrollSyncLeader(ScrollPane::Preview);
            }
        });
        previewView_.setOverscrollCallback([this](double deltaPx) {
            if (syncingScroll_ || isDraggingAnyScrollbar() || draggingSplit_ || !previewWindowActive_) return;
            if (settingsPageVisible_ || settings_.viewMode == ViewMode::Editor) return;
            if ((deltaPx > 0.0 && !previewWindowTruncBot_) || (deltaPx < 0.0 && !previewWindowTruncTop_)) return;
            if (settings_.syncScroll) {
                claimScrollSyncLeader(ScrollPane::Preview);
            }
            const double curLine = previewCurrentGlobalDocLine();
            const double sliceLines = std::max(1.0, static_cast<double>(previewWindowEndLine_ - previewWindowStartLine_));
            const double sliceHeightPx = std::max(1.0, static_cast<double>(previewView_.contentHeightPx()));
            const double linesPerPx = sliceLines / sliceHeightPx;
            const double stepLines = std::clamp(std::abs(deltaPx) * linesPerPx * 2.0, 18.0, 140.0);
            double baseLine = curLine;
            if (previewSlideScheduler_.hasPending() && previewSlideScheduler_.pendingRequest().fromOverscroll) {
                const double pend = previewSlideScheduler_.pendingRequest().anchorLine;
                baseLine = (deltaPx > 0.0) ? std::max(curLine, pend) : std::min(curLine, pend);
            }
            const double targetLine = baseLine + (deltaPx > 0.0 ? stepLines : -stepLines);
            scheduleWindowedPreviewRecenterIfNeeded(targetLine, false, true);
            updatePaneScrollbar(ScrollPane::Preview, true);
        });
        previewView_.setScrollCallback([this]() {
            if (syncingScroll_ || isDraggingAnyScrollbar() || draggingSplit_) return;
            // Anti-jump-back guard only applies when sync scroll links the two panes.
            if (settings_.syncScroll &&
                (editorSmoothActive_ ||
                 (scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Editor) &&
                  qpcSeconds(scrollSyncLeaderQpc_, qpcNow()) < 0.35))) {
                return;
            }
            if (inVsyncStep_) {
                if (settings_.syncScroll) needSyncEditorFromPreview_ = true;
                else if (previewWindowActive_) needWindowedPreviewCheckFromPreview_ = true;
                updatePaneScrollbar(ScrollPane::Preview, true);
                return;
            }
            if (settings_.syncScroll) {
                syncEditorToPreview();
            } else if (previewWindowActive_) {
                scheduleWindowedPreviewRecenterIfNeeded(previewCurrentGlobalDocLine(), false);
            }
            updatePaneScrollbar(ScrollPane::Preview, true);
            if (settings_.syncScroll) {
                updatePaneScrollbar(ScrollPane::Editor, true);
            }
            vsyncClock_.requestOneShot();
        });
        previewView_.setScrollMetricsCallback([this](bool userActivity) {
            if (syncingScroll_ || isDraggingAnyScrollbar()) return;
            updatePaneScrollbar(ScrollPane::Preview, userActivity);
        });
        previewView_.setSourceLineCallback([this](int zeroBasedLine) {
            jumpToSourceLine(zeroBasedLine);
        });
        previewView_.setRelativeLinkCallback([this](std::wstring_view relPath, std::wstring_view fragment) {
            openRelativeMarkdownLink(relPath, fragment);
        });
        previewView_.setSourceProvider([this]() -> std::string_view {
            if (previewWindowActive_) return {};
            if (editor_ && shouldUseWindowedPreview(static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0)))) {
                return {};
            }
            return activeEditorView();
        });
    } else {
        preview_ = nullptr;
        previewUnavailable_ = true;
        previewInitErrorCode_ = GetLastError();
        settings_.viewMode = ViewMode::Editor;
        lastEditViewMode_ = ViewMode::Editor;
        viewAnimPos_ = viewModeToAnimPos(ViewMode::Editor);
        viewAnimTarget_ = viewAnimPos_;
    }

    // True WS_CHILD overlay anchored inside window_ so Windows Snap/tiling and DWM transitions
    // move and clip it atomically with the main window; WS_EX_NOPARENTNOTIFY prevents clicks
    // from firing WM_PARENTNOTIFY on window_ and collapsing the rail prematurely.
    railOverlay_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_NOPARENTNOTIFY,
        railOverlayClass,
        nullptr,
        WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 1, 1,
        window_,
        nullptr,
        instance_,
        this);

    applyEditorTheme();
    const wchar_t* themeName = palette_.dark ? L"DarkMode_Explorer" : L"Explorer";
    SetWindowTheme(editor_, themeName, nullptr);
    return true;
}

int Application::panelGapPx(int dpi) const {
    return px::dpiScale(kPanelGapDp, dpi);
}

int Application::railGutterPx(int dpi) const {
    const int collapsedThick = railStripThickPx(dpi);
    const int sidePad = px::dpiScale(kRailSidePadDp, dpi);
    return sidePad + collapsedThick + sidePad;
}

int Application::railIslandPadPx(int dpi) const {
    return static_cast<int>(std::lround(px::dpiScaleF(4.8f, dpi)));
}

int Application::railStripThickPx(int dpi) const {
    return std::max(4, px::dpiScale(6, dpi));
}

int Application::railBottomPadPx(int dpi) const {
    return px::dpiScale(kRailBottomPadDp, dpi);
}

int Application::railIconGapPx(int dpi) const {
    return px::dpiScale(5, dpi);
}

int Application::topBarBtnSizePx(int dpi) const {
    return px::dpiScale(kTopBarBtnSizeDp, dpi);
}

int Application::topBarTabTopPx(int dpi) const {
    return px::dpiScale(kTopBarTabTopDp, dpi);
}

int Application::topBarTabInsetVPx(int dpi) const {
    return px::dpiScale(kTopBarTabInsetVDp, dpi);
}

int Application::topBarHeightPx(int dpi) const {
    const int tabTop = topBarTabTopPx(dpi);
    const int insetV = topBarTabInsetVPx(dpi);
    const int btnSz = topBarBtnSizePx(dpi);
    return tabTop + insetV + btnSz + insetV;
}

UINT Application::animationIntervalMs() const {
    if (cachedAnimIntervalMs_ != 0) {
        return cachedAnimIntervalMs_;
    }
    const double hz = std::clamp(VsyncClock::queryMonitorRefreshHz(window_), 30.0, 240.0);
    const UINT interval = std::clamp(static_cast<UINT>(std::lround(1000.0 / hz)), 4u, 16u);
    cachedAnimIntervalMs_ = interval;
    return interval;
}

void Application::stopAllAnimationsForMinimize() {
    vsyncClock_.clearActive(kVsyncAll);
    editorSmoothActive_ = false;
    splitDragPending_ = false;
    windowResizePending_ = false;
    inSizeMove_ = false;
    scrollbarDragPending_ = false;
    scrollbarDragPaneId_ = -1;
    settingsScrollDragPending_ = false;
    tabDragDirty_ = false;
    needSyncEditorFromPreview_ = false;
    needSyncPreviewFromEditor_ = false;
    cancelSettingsSmoothScroll();
    stopThemeAnimation();
    stopBackdropAnimation();
    stopLangAnimation();
    stopPreviewPosAnimation();
    stopRailPosAnimation();
    stopHkFilterAnimation();
    stopFontCatAnimation();
    stopSubPageAnimation(true);
    stopSwitchAnimations(true);
    stopViewAnimation();
    stopTabDropdownAnimation(true);
    stopWorkspaceScrollAnim();
    endInteractivePaneResize();
    if (preview_) {
        previewView_.resetScroll();
    }
    if (editor_) {
        const LRESULT curY = sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0);
        sciSend(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(curY), 0);
    }
}

void Application::onVsyncFrame() {
    if (!window_ || windowClosing_ || !IsWindow(window_)) {
        vsyncClock_.acknowledgeFrame();
        vsyncClock_.clearActive(kVsyncAll);
        return;
    }

    const LONGLONG frameStartQpc = qpcNow();
    double frameDeltaMs = 0.0;
    bool recordDelta = false;
    if (frameProfile_.enabled) {
        ++frameProfile_.totalFrames;
        if (!frameProfile_.expectIdleGap && frameProfile_.lastFrameQpc > 0 && frameStartQpc >= frameProfile_.lastFrameQpc &&
            frameProfile_.freq > 0) {
            frameDeltaMs = static_cast<double>(frameStartQpc - frameProfile_.lastFrameQpc) * 1000.0 /
                           static_cast<double>(frameProfile_.freq);
            recordDelta = true;
        }
        frameProfile_.lastFrameQpc = frameStartQpc;
    }

    vsyncClock_.acknowledgeFrame();

    if (IsIconic(window_) || !IsWindowVisible(window_)) {
        stopAllAnimationsForMinimize();
        if (frameProfile_.enabled) {
            frameProfile_.expectIdleGap = true;
        }
        return;
    }

    inVsyncStep_ = true;
    needSyncEditorFromPreview_ = false;
    needSyncPreviewFromEditor_ = false;
    needWindowedPreviewCheckFromPreview_ = false;
    bool needMainWindowUpdate = false;
    bool needSettingsUpdate = false;
    bool needTabDropdownRender = false;
    bool needRailOverlayRender = false;

    const LONGLONG stepStartQpc = qpcNow();

    // 1. Coalesced input consumption
    if (windowResizePending_) {
        flushPendingWindowResize();
        needMainWindowUpdate = true;
    }
    if (splitDragPending_) {
        flushPendingSplitDrag();
        if (splitDragCompositing_ && !splitOverlayActive_) {
            needMainWindowUpdate = true;
        }
    }
    if (scrollbarDragPending_ && scrollbarDragPaneId_ >= 0) {
        scrollbarDragPending_ = false;
        applyPaneScrollRatio(static_cast<ScrollPane>(scrollbarDragPaneId_), scrollbarDragRatio_, false);
        needMainWindowUpdate = true;
    }
    if (settingsScrollDragPending_) {
        settingsScrollDragPending_ = false;
        cancelSettingsSmoothScroll();
        setSettingsScrollY(settingsScrollDragTargetY_);
        needSettingsUpdate = true;
    }
    if (tabDragDirty_) {
        tabDragDirty_ = false;
        invalidateTopBar();
        needMainWindowUpdate = true;
    }

    // 2. Smooth scrolling advancement
    if (preview_ && previewView_.hasActiveFrameWork()) {
        if (!previewView_.stepFrame(stepStartQpc)) {
            vsyncClock_.clearActive(kVsyncPreviewScroll);
        }
    } else {
        vsyncClock_.clearActive(kVsyncPreviewScroll);
    }

    if (editor_ && editorSmoothActive_) {
        const LRESULT stillRunning = sciSend(SCI_WIN_STEP_SMOOTH_SCROLL, static_cast<WPARAM>(stepStartQpc), 0);
        if (stillRunning == 0) {
            editorSmoothActive_ = false;
            vsyncClock_.clearActive(kVsyncEditorScroll);
        }
    } else {
        vsyncClock_.clearActive(kVsyncEditorScroll);
    }

    if (settingsSmoothActive_) {
        stepSettingsSmoothScroll();
        needSettingsUpdate = true;
        if (!settingsSmoothActive_) {
            vsyncClock_.clearActive(kVsyncSettingsScroll);
        }
    } else {
        vsyncClock_.clearActive(kVsyncSettingsScroll);
    }

    // 3. Single-pass bidirectional scroll sync (arbitrated by active scrollSyncLeaderPane_)
    if (needSyncEditorFromPreview_ && needSyncPreviewFromEditor_) {
        if (scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Preview)) {
            needSyncPreviewFromEditor_ = false;
        } else {
            needSyncEditorFromPreview_ = false;
        }
    }
    if (needSyncEditorFromPreview_ && !needSyncPreviewFromEditor_) {
        syncEditorToPreview();
        updatePaneScrollbar(ScrollPane::Preview, true);
        updatePaneScrollbar(ScrollPane::Editor, true);
        needMainWindowUpdate = true;
    } else if (needSyncPreviewFromEditor_ && !needSyncEditorFromPreview_) {
        syncPreviewToEditor(false);
        scheduleWindowedPreviewRecenterIfNeeded(editorTopDocLine());
        updatePaneScrollbar(ScrollPane::Editor, true);
        updatePaneScrollbar(ScrollPane::Preview, true);
        needMainWindowUpdate = true;
    } else if (needWindowedPreviewCheckFromPreview_ && previewWindowActive_) {
        scheduleWindowedPreviewRecenterIfNeeded(previewCurrentGlobalDocLine(), false);
        updatePaneScrollbar(ScrollPane::Preview, true);
        needMainWindowUpdate = true;
    }
    needSyncEditorFromPreview_ = false;
    needSyncPreviewFromEditor_ = false;
    needWindowedPreviewCheckFromPreview_ = false;

    // 4. UI spring animations
    if (wsScrollAnimActive_ && !wsScrollHoldPending_) {
        stepWorkspaceScrollAnim();
        needMainWindowUpdate = true;
        if (!wsScrollAnimActive_ || wsScrollHoldPending_) {
            vsyncClock_.clearActive(kVsyncWsScrollbars);
        }
    } else {
        vsyncClock_.clearActive(kVsyncWsScrollbars);
    }

    if (tabAnimActive_) {
        stepTabBarAnimation();
        needMainWindowUpdate = true;
        if (!tabAnimActive_) {
            vsyncClock_.clearActive(kVsyncTabAnim);
        }
    } else {
        vsyncClock_.clearActive(kVsyncTabAnim);
    }

    if (railExpandAnimActive_ || navAnimActive_) {
        stepRailAnimations();
        needRailOverlayRender = true;
        if (!railExpandAnimActive_ && !navAnimActive_) {
            vsyncClock_.clearActive(kVsyncRailAnim);
        }
    } else {
        vsyncClock_.clearActive(kVsyncRailAnim);
    }

    if (syntaxBarAnimActive_) {
        stepSyntaxBarAnimation();
        needMainWindowUpdate = true;
        if (!syntaxBarAnimActive_) {
            vsyncClock_.clearActive(kVsyncSyntaxAnim);
        }
    } else {
        vsyncClock_.clearActive(kVsyncSyntaxAnim);
    }

    if (viewAnimActive_) {
        stepViewAnimation();
        if (tabDropdownWindowShown_) {
            needTabDropdownRender = true;
        }
        if (!viewAnimActive_) {
            vsyncClock_.clearActive(kVsyncViewAnim);
        }
    } else {
        vsyncClock_.clearActive(kVsyncViewAnim);
    }

    if (tabDropdownAnimActive_) {
        stepTabDropdownAnimation();
        if (tabDropdownWindowShown_) {
            needTabDropdownRender = true;
        }
        if (!tabDropdownAnimActive_) {
            vsyncClock_.clearActive(kVsyncDropdownAnim);
        }
    } else {
        vsyncClock_.clearActive(kVsyncDropdownAnim);
    }

    if (pageAnimActive_) {
        stepPageAnimation();
        needMainWindowUpdate = true;
        if (!pageAnimActive_) {
            vsyncClock_.clearActive(kVsyncPageAnim);
        }
    } else {
        vsyncClock_.clearActive(kVsyncPageAnim);
    }

    auto stepSettingsAnim = [&](bool& activeFlag, uint32_t mask, void (Application::*fn)()) {
        if (activeFlag) {
            (this->*fn)();
            needSettingsUpdate = true;
            if (!activeFlag) {
                vsyncClock_.clearActive(mask);
            }
        } else {
            vsyncClock_.clearActive(mask);
        }
    };
    stepSettingsAnim(themeAnimActive_, kVsyncThemeAnim, &Application::stepThemeAnimation);
    stepSettingsAnim(backdropAnimActive_, kVsyncBackdropAnim, &Application::stepBackdropAnimation);
    stepSettingsAnim(langAnimActive_, kVsyncLangAnim, &Application::stepLangAnimation);
    stepSettingsAnim(previewPosAnimActive_, kVsyncPreviewPosAnim, &Application::stepPreviewPosAnimation);
    stepSettingsAnim(railPosAnimActive_, kVsyncRailPosAnim, &Application::stepRailPosAnimation);
    stepSettingsAnim(hkFilterAnimActive_, kVsyncHkFilterAnim, &Application::stepHkFilterAnimation);
    stepSettingsAnim(fontCatAnimActive_, kVsyncFontCatAnim, &Application::stepFontCatAnimation);
    stepSettingsAnim(subPageAnimActive_, kVsyncSubPageAnim, &Application::stepSubPageAnimation);
    stepSettingsAnim(switchAnimActive_, kVsyncSwitchAnim, &Application::stepSwitchAnimations);

    inVsyncStep_ = false;
    const LONGLONG stepEndQpc = qpcNow();

    // 5. Atomic presentation phase
    const LONGLONG pvStartQpc = stepEndQpc;
    if (preview_ && IsWindowVisible(preview_)) {
        previewView_.presentIfDirty();
    }
    const LONGLONG pvEndQpc = qpcNow();

    const LONGLONG edStartQpc = pvEndQpc;
    if (editor_ && IsWindowVisible(editor_)) {
        sciSend(SCI_WIN_PRESENT_NOW, 0, 0);
    }
    const LONGLONG edEndQpc = qpcNow();

    const LONGLONG chromeStartQpc = edEndQpc;
    if (splitDragCompositing_ && splitOverlayActive_ && splitOverlayDirty_ &&
        IsWindowVisible(window_) && !IsIconic(window_)) {
        splitOverlayDirty_ = false;
        RECT cli{};
        if (GetClientRect(window_, &cli) && cli.right > 0 && cli.bottom > 0) {
            if (!renderAndPresentSplitDragOverlay(cli)) {
                fallbackSplitOverlayToGdi(needMainWindowUpdate);
            }
        }
    }
    if (IsWindowVisible(window_) &&
        (needMainWindowUpdate || GetUpdateRect(window_, nullptr, FALSE) != FALSE)) {
        UpdateWindow(window_);
    }
    if (settingsPage_ && IsWindowVisible(settingsPage_) &&
        (needSettingsUpdate || GetUpdateRect(settingsPage_, nullptr, FALSE) != FALSE)) {
        UpdateWindow(settingsPage_);
    }
    if (needRailOverlayRender && railOverlayShown_) {
        renderRailOverlay();
    }
    if (needTabDropdownRender && tabDropdownWindowShown_) {
        renderTabDropdownFrame();
    }
    const LONGLONG chromeEndQpc = qpcNow();

    if (frameProfile_.enabled) {
        constexpr size_t kMaxSamples = 16384u;
        const double invFreqMs = (frameProfile_.freq > 0) ? (1000.0 / static_cast<double>(frameProfile_.freq)) : 0.0;
        const double stepMs = (stepEndQpc >= stepStartQpc) ? static_cast<double>(stepEndQpc - stepStartQpc) * invFreqMs : 0.0;
        const double reflowMs = preview_ ? previewView_.consumeReflowMs() : 0.0;
        const double pvMs = (pvEndQpc >= pvStartQpc) ? static_cast<double>(pvEndQpc - pvStartQpc) * invFreqMs : 0.0;
        const double edMs = (edEndQpc >= edStartQpc) ? static_cast<double>(edEndQpc - edStartQpc) * invFreqMs : 0.0;
        const double chMs = (chromeEndQpc >= chromeStartQpc) ? static_cast<double>(chromeEndQpc - chromeStartQpc) * invFreqMs : 0.0;

        frameProfile_.sumStepMs += stepMs;
        frameProfile_.maxStepMs = std::max(frameProfile_.maxStepMs, stepMs);
        frameProfile_.sumReflowMs += reflowMs;
        frameProfile_.maxReflowMs = std::max(frameProfile_.maxReflowMs, reflowMs);
        frameProfile_.sumPreviewRenderMs += pvMs;
        frameProfile_.maxPreviewRenderMs = std::max(frameProfile_.maxPreviewRenderMs, pvMs);
        frameProfile_.sumEditorRenderMs += edMs;
        frameProfile_.maxEditorRenderMs = std::max(frameProfile_.maxEditorRenderMs, edMs);
        frameProfile_.sumMainChromeMs += chMs;
        frameProfile_.maxMainChromeMs = std::max(frameProfile_.maxMainChromeMs, chMs);

        auto pushSample = [&](std::vector<double>& vec, double v) {
            if (vec.size() < kMaxSamples) vec.push_back(v);
        };
        pushSample(frameProfile_.stepSamplesMs, stepMs);
        pushSample(frameProfile_.reflowSamplesMs, reflowMs);
        pushSample(frameProfile_.previewSamplesMs, pvMs);
        pushSample(frameProfile_.editorSamplesMs, edMs);
        pushSample(frameProfile_.chromeSamplesMs, chMs);

        if (recordDelta) {
            const double hz = std::clamp(vsyncClock_.monitorRefreshHz(), 30.0, 500.0);
            const double budgetMs = 1000.0 / hz;
            ++frameProfile_.continuousFrames;
            frameProfile_.monitorHzSum += hz;
            frameProfile_.sumDeltaMs += frameDeltaMs;
            frameProfile_.maxDeltaMs = std::max(frameProfile_.maxDeltaMs, frameDeltaMs);
            if (frameDeltaMs > 1.35 * budgetMs) {
                ++frameProfile_.droppedFrames;
            }
            pushSample(frameProfile_.deltasMs, frameDeltaMs);
        }
        frameProfile_.expectIdleGap = !vsyncClock_.isAnyActive();
    }
}

void Application::invalidateTopBar() {
    if (!window_ || topBarRect_.right <= topBarRect_.left) return;
    RECT r = topBarRect_;
    r.bottom += 3;
    InvalidateRect(window_, &r, FALSE);
}

void Application::paintWindowBackdrop(HDC dc, const RECT& rect) {
    if (acrylicBackdrop_) {
        px::clearTransparent(dc, rect);
    } else {
        px::fillSolid(dc, rect, palette_.canvasBg);
    }
}

bool Application::canDragSplit() const {
    return !settingsPageVisible_ && !pageAnimActive_ &&
           settings_.viewMode == ViewMode::Split && !settings_.limitLineWidth &&
           splitHandleRect_.right > splitHandleRect_.left;
}

// ----------------------------------------------------------------------------
// [SECTION:FLOATING_RAIL_OVERLAY] Layered Edit/Settings navigation rail layout, rendering, and spring
// ----------------------------------------------------------------------------

void Application::layoutRail(int W, int H, int th, int gap, int dpi) {
    railHitItems_.clear();
    viewSegItemRects_.clear();
    railDividerYs_.clear();
    fabRect_ = RECT{0, 0, 0, 0};
    fontBtnRect_ = RECT{0, 0, 0, 0};
    railToggleRect_ = RECT{0, 0, 0, 0};
    railRect_ = RECT{0, 0, 0, 0};
    railIslandRect_ = RECT{0, 0, 0, 0};
    railClipRect_ = RECT{0, 0, 0, 0};

    const bool isBottom = (settings_.railPosition == RailPosition::Bottom);
    const bool isLeft = (settings_.railPosition == RailPosition::Left);
    const int islandPad = railIslandPadPx(dpi);

    const bool eng = isEnglishUi();
    if (cachedRailLabelDpi_ != dpi || cachedRailLabelEng_ != eng || cachedRailLabelW_ <= 0) {
        int measuredW = px::dpiScale(26, dpi);
        int charW = px::dpiScale(13, dpi);
        int lineH = px::dpiScale(17, dpi);
        int lines = 2;
        bool measured = false;
        if (window_ && uiSmallFont_) {
            HDC tdc = GetDC(window_);
            if (tdc) {
                const std::wstring_view editLbl = tr(L"\u7F16\u8F91", L"Edit");
                const std::wstring_view setLbl = tr(L"\u8BBE\u7F6E", L"Settings");
                measuredW = std::max(
                    px::measureTextWidth(tdc, editLbl, uiSmallFont_),
                    px::measureTextWidth(tdc, setLbl, uiSmallFont_));
                int widestChar = 0;
                int tallest = 0;
                for (const std::wstring_view lbl : {editLbl, setLbl}) {
                    for (const wchar_t ch : lbl) {
                        const std::wstring one(1, ch);
                        widestChar = std::max(widestChar, px::measureTextWidth(tdc, one, uiSmallFont_));
                    }
                    tallest = std::max(tallest, px::measureTextHeight(tdc, lbl, uiSmallFont_));
                    lines = std::max(lines, static_cast<int>(lbl.size()));
                }
                if (widestChar > 0) charW = widestChar;
                if (tallest > 0) lineH = tallest;
                ReleaseDC(window_, tdc);
                measured = true;
            }
        }
        cachedRailLabelW_ = measuredW;
        cachedRailLabelCharW_ = charW;
        cachedRailLabelLineH_ = lineH;
        cachedRailLabelLines_ = lines;
        if (measured) {
            cachedRailLabelDpi_ = dpi;
            cachedRailLabelEng_ = eng;
        }
    }
    const int maxLabelW = cachedRailLabelW_;
    const int iconPx = px::dpiScale(18, dpi);
    int expandedItemW = 0;
    int expandedTileH = 0;
    if (isBottom) {
        const int minExpandedW = px::dpiScale(80, dpi);
        const int maxExpandedW = px::dpiScale(104, dpi);
        expandedItemW = std::clamp(std::max(minExpandedW, maxLabelW + px::dpiScale(34, dpi)),
            minExpandedW, maxExpandedW);
        expandedTileH = px::dpiScale(38, dpi);
    } else if (eng) {
        const int iconGapPx = railIconGapPx(dpi);
        const int itemVPadPx = px::dpiScale(11, dpi);
        const int lineHPx = std::max(px::dpiScale(10, dpi), cachedRailLabelLineH_);
        const int minExpandedH = px::dpiScale(82, dpi);
        const int maxExpandedH = px::dpiScale(136, dpi);
        expandedItemW = std::max(iconPx, lineHPx) + px::dpiScale(18, dpi);
        expandedTileH = std::clamp(
            std::max(minExpandedH, iconPx + iconGapPx + maxLabelW + itemVPadPx * 2),
            minExpandedH, maxExpandedH);
    } else {
        const int iconGapPx = railIconGapPx(dpi);
        const int itemVPadPx = px::dpiScale(9, dpi);
        const int lineHPx = std::max(px::dpiScale(10, dpi), cachedRailLabelLineH_);
        expandedItemW = std::max(iconPx, cachedRailLabelCharW_) + px::dpiScale(18, dpi);
        expandedTileH = iconPx + iconGapPx + cachedRailLabelLines_ * lineHPx + itemVPadPx * 2;
    }
    const int tileGap = px::dpiScale(4, dpi);

    const int expandedW = isBottom
        ? (expandedItemW * 2 + tileGap + islandPad * 2)
        : (expandedItemW + islandPad * 2);
    const int expandedH = isBottom
        ? (expandedTileH + islandPad * 2)
        : (expandedTileH * 2 + tileGap + islandPad * 2);

    const int collapsedThick = railStripThickPx(dpi);
    const int collapsedW = isBottom
        ? px::dpiScale(64, dpi)
        : collapsedThick;
    const int collapsedH = isBottom
        ? collapsedThick
        : px::dpiScale(58, dpi);
    const int sidePad = px::dpiScale(kRailSidePadDp, dpi);
    const int hitInnerPad = std::max(1, sidePad - px::dpiScale(1, dpi));
    const int hitCrossPad = px::dpiScale(10, dpi);

    railOverlayShadowL_ = px::dpiScale(12, dpi);
    railOverlayShadowT_ = px::dpiScale(10, dpi);
    railOverlayShadowR_ = px::dpiScale(12, dpi);
    railOverlayShadowB_ = px::dpiScale(14, dpi);
    railOverlayW_ = railOverlayShadowL_ + expandedW + railOverlayShadowR_;
    railOverlayH_ = railOverlayShadowT_ + expandedH + railOverlayShadowB_;

    railExpandedRect_ = RECT{
        railOverlayShadowL_,
        railOverlayShadowT_,
        railOverlayShadowL_ + expandedW,
        railOverlayShadowT_ + expandedH
    };

    const double animT = std::clamp(railExpandAnimPos_, 0.0, 1.0);
    const int curW = collapsedW + static_cast<int>(std::lround((expandedW - collapsedW) * animT));
    const int curH = collapsedH + static_cast<int>(std::lround((expandedH - collapsedH) * animT));

    const int bottomPad = railBottomPadPx(dpi);
    const RailAnchorPlacement anchor = computeRailAnchorPlacement(
        settings_.railPosition, W, H, th, gap, sidePad, bottomPad,
        expandedW, expandedH, railOverlayShadowL_, railOverlayShadowT_);
    railOverlayClientPos_.x = anchor.overlayX;
    railOverlayClientPos_.y = anchor.overlayY;

    if (isBottom) {
        const int colLeft = railExpandedRect_.left + (expandedW - collapsedW) / 2;
        railCollapsedRect_ = RECT{
            colLeft,
            railExpandedRect_.bottom - collapsedH,
            colLeft + collapsedW,
            railExpandedRect_.bottom
        };
        railHitZoneRect_ = RECT{
            std::max(0, colLeft - hitCrossPad),
            std::max(0, static_cast<int>(railCollapsedRect_.top) - hitInnerPad),
            std::min(railOverlayW_, colLeft + collapsedW + hitCrossPad),
            std::min(railOverlayH_, static_cast<int>(railCollapsedRect_.bottom) + bottomPad)
        };

        const int curLeft = railExpandedRect_.left + (expandedW - curW) / 2;
        railCurCardRect_ = RECT{
            curLeft,
            railExpandedRect_.bottom - curH,
            curLeft + curW,
            railExpandedRect_.bottom
        };

        const int ix0 = railExpandedRect_.left + islandPad;
        const int iy0 = railExpandedRect_.top + islandPad;
        const int iy1 = railExpandedRect_.bottom - islandPad;
        navEditRect_ = RECT{ix0, iy0, ix0 + expandedItemW, iy1};
        navSettingsRect_ = RECT{ix0 + expandedItemW + tileGap, iy0, ix0 + expandedItemW * 2 + tileGap, iy1};
    } else {
        const int colTop = railExpandedRect_.top + (expandedH - collapsedH) / 2;
        const int curTop = railExpandedRect_.top + (expandedH - curH) / 2;

        if (isLeft) {
            railCollapsedRect_ = RECT{
                railExpandedRect_.left,
                colTop,
                railExpandedRect_.left + collapsedW,
                colTop + collapsedH
            };
            railHitZoneRect_ = RECT{
                std::max(0, static_cast<int>(railCollapsedRect_.left) - sidePad),
                std::max(0, colTop - hitCrossPad),
                std::min(railOverlayW_, static_cast<int>(railCollapsedRect_.right) + hitInnerPad),
                std::min(railOverlayH_, colTop + collapsedH + hitCrossPad)
            };
            railCurCardRect_ = RECT{
                railExpandedRect_.left,
                curTop,
                railExpandedRect_.left + curW,
                curTop + curH
            };
        } else {
            railCollapsedRect_ = RECT{
                railExpandedRect_.right - collapsedW,
                colTop,
                railExpandedRect_.right,
                colTop + collapsedH
            };
            railHitZoneRect_ = RECT{
                std::max(0, static_cast<int>(railCollapsedRect_.left) - hitInnerPad),
                std::max(0, colTop - hitCrossPad),
                std::min(railOverlayW_, static_cast<int>(railCollapsedRect_.right) + sidePad),
                std::min(railOverlayH_, colTop + collapsedH + hitCrossPad)
            };
            railCurCardRect_ = RECT{
                railExpandedRect_.right - curW,
                curTop,
                railExpandedRect_.right,
                curTop + curH
            };
        }

        const int ix0 = railExpandedRect_.left + islandPad;
        const int ix1 = railExpandedRect_.right - islandPad;
        const int iy0 = railExpandedRect_.top + islandPad;
        navEditRect_ = RECT{ix0, iy0, ix1, iy0 + expandedTileH};
        navSettingsRect_ = RECT{ix0, iy0 + expandedTileH + tileGap, ix1, iy0 + expandedTileH * 2 + tileGap};
    }
}

RECT Application::railEdgeBridgeRect(int dpi) const {
    const int sidePad = px::dpiScale(kRailSidePadDp, dpi);
    const int bottomPad = railBottomPadPx(dpi);
    if (settings_.railPosition == RailPosition::Bottom) {
        return RECT{
            railCurCardRect_.left,
            railCurCardRect_.bottom,
            railCurCardRect_.right,
            std::min(railOverlayH_, static_cast<int>(railCurCardRect_.bottom) + std::max(sidePad, bottomPad))
        };
    }
    if (settings_.railPosition == RailPosition::Left) {
        return RECT{
            std::max(0, static_cast<int>(railCurCardRect_.left) - sidePad),
            railCurCardRect_.top,
            railCurCardRect_.left,
            railCurCardRect_.bottom
        };
    }
    return RECT{
        railCurCardRect_.right,
        railCurCardRect_.top,
        std::min(railOverlayW_, static_cast<int>(railCurCardRect_.right) + sidePad),
        railCurCardRect_.bottom
    };
}

void Application::ensureRailOverlayTopmost() {
    if (!railOverlay_ || !IsWindow(railOverlay_) || !railOverlayShown_) return;
    SetWindowPos(railOverlay_, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
}

void Application::hideRailOverlay(bool releaseSwapChain) {
    if (railOverlay_ && IsWindow(railOverlay_) && IsWindowVisible(railOverlay_)) {
        ShowWindow(railOverlay_, SW_HIDE);
    }
    if (railVisual_) {
        if (releaseSwapChain) {
            railVisual_->releaseSwapChain();
        } else {
            railVisual_->hide();
        }
    }
    railOverlayShown_ = false;
    railOverlayRenderKey_.valid = false;
}

void Application::moveRailOverlayOnly() {
    if (!railOverlay_ || !window_ || !railOverlayShown_ || IsIconic(window_) ||
        railOverlayW_ <= 0 || railOverlayH_ <= 0) {
        return;
    }
    RECT clientRc{};
    if (!GetClientRect(window_, &clientRc) || clientRc.right <= 0 || clientRc.bottom <= 0) {
        return;
    }

    RECT curRc{};
    bool needChildMove = true;
    if (GetWindowRect(railOverlay_, &curRc)) {
        MapWindowPoints(HWND_DESKTOP, window_, reinterpret_cast<POINT*>(&curRc), 2);
        needChildMove = (curRc.left != railOverlayClientPos_.x ||
                         curRc.top != railOverlayClientPos_.y ||
                         (curRc.right - curRc.left) != railOverlayW_ ||
                         (curRc.bottom - curRc.top) != railOverlayH_);
    }
    if (needChildMove || !IsWindowVisible(railOverlay_)) {
        SetWindowPos(railOverlay_, HWND_TOP,
            railOverlayClientPos_.x, railOverlayClientPos_.y,
            railOverlayW_, railOverlayH_,
            SWP_NOACTIVATE | SWP_NOREDRAW | (IsWindowVisible(railOverlay_) ? 0u : SWP_SHOWWINDOW));
    } else {
        ensureRailOverlayTopmost();
    }

    if (railVisual_ && railVisual_->visible) {
        if (!railVisual_->updatePosition(
                railOverlayClientPos_.x, railOverlayClientPos_.y,
                clientRc.right, clientRc.bottom)) {
            railOverlayRenderKey_.valid = false;
            renderRailOverlay();
        }
    }
}

Application::RailOverlayRenderKey Application::buildRailOverlayRenderKey(int dpi) const {
    RailOverlayRenderKey key{};
    key.width = railOverlayW_;
    key.height = railOverlayH_;
    key.dpi = dpi;
    key.dark = palette_.dark;
    key.primary = palette_.primary;
    key.cardBg = palette_.cardBg;
    key.toolbarBg = palette_.toolbarBg;
    key.primaryContainer = palette_.primaryContainer;
    key.railPosition = settings_.railPosition;
    key.railHovered = railHovered_;
    key.expandPos = railExpandAnimPos_;
    key.navPos = navAnimPos_;
    key.navAnimActive = navAnimActive_;
    key.hoverId = railOverlayHoverId_;
    key.pressId = railOverlayPressId_;
    key.settingsPageVisible = settingsPageVisible_;
    key.englishUi = isEnglishUi();
    key.valid = true;
    return key;
}

void Application::repositionRailOverlay() {
    if (!railOverlay_ || !window_) return;
    if (!IsWindowVisible(window_) || IsIconic(window_)) {
        hideRailOverlay(true);
        return;
    }
    RECT rc{};
    GetClientRect(window_, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) return;
    const int dpi = px::windowDpi(window_);
    const int gap = panelGapPx(dpi);
    const int th = topBarHeightPx(dpi);
    layoutRail(rc.right, rc.bottom, th, gap, dpi);

    if (!railOverlayShown_) {
        railOverlayShown_ = true;
        renderRailOverlay();
    } else {
        const RailOverlayRenderKey key = buildRailOverlayRenderKey(dpi);
        if (key == railOverlayRenderKey_ && railOverlayShown_) {
            moveRailOverlayOnly();
        } else {
            renderRailOverlay();
        }
    }
}

void Application::setRailHoverExpanded(bool expanded) {
    if (window_) KillTimer(window_, TIMER_RAIL_COLLAPSE);
    if (railExpanded_ == expanded) return;
    railExpanded_ = expanded;
    if (!expanded) {
        railOverlayHoverId_ = 0;
        railOverlayPressId_ = 0;
    }
    startRailExpandAnimation(expanded ? 1.0 : 0.0);
    if (!railExpandAnimActive_ && railOverlayShown_) {
        renderRailOverlay();
    }
}

int Application::hitTestRailOverlay(int x, int y) const {
    if (railExpandAnimPos_ < 0.35) return 0;
    if (!ptIn(railCurCardRect_, x, y)) return 0;
    if (ptIn(navEditRect_, x, y)) return static_cast<int>(ID_NAV_EDIT);
    if (ptIn(navSettingsRect_, x, y)) return static_cast<int>(ID_NAV_SETTINGS);
    return 0;
}

static float railPopEase(float p) {
    const float c = std::clamp(p, 0.0f, 1.0f);
    constexpr float c1 = 1.30f;
    constexpr float c3 = c1 + 1.0f;
    const float u = c - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

static float railStaggerReveal(float base, float delay) {
    const float span = std::max(0.05f, 1.0f - delay);
    const float raw = std::clamp((base - delay) / span, 0.0f, 1.0f);
    return raw * raw * (3.0f - 2.0f * raw);
}

void Application::renderRailOverlay() {
    if (!railOverlay_ || !window_ || railOverlayW_ <= 0 || railOverlayH_ <= 0) return;
    if (!IsWindowVisible(window_) || IsIconic(window_)) return;

    const int dpi = px::windowDpi(window_);
    const RailOverlayRenderKey key = buildRailOverlayRenderKey(dpi);
    if (key == railOverlayRenderKey_ && railOverlayShown_) {
        moveRailOverlayOnly();
        return;
    }

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return;

    const RECT fullRc{0, 0, railOverlayW_, railOverlayH_};
    HDC dc = railOverlayBuf_.beginOffscreen(screenDc, railOverlayW_, railOverlayH_, fullRc, true);
    if (!dc) {
        ReleaseDC(nullptr, screenDc);
        return;
    }

    px::clearTransparent(dc, fullRc);

    const float expandT = std::clamp(static_cast<float>(railExpandAnimPos_), 0.0f, 1.0f);

    const float curW = static_cast<float>(railCurCardRect_.right - railCurCardRect_.left);
    const float curH = static_cast<float>(railCurCardRect_.bottom - railCurCardRect_.top);
    const float collapsedR = static_cast<float>(std::min(
        railCollapsedRect_.right - railCollapsedRect_.left,
        railCollapsedRect_.bottom - railCollapsedRect_.top)) * 0.5f;
    const bool isBottom = settings_.railPosition == RailPosition::Bottom;
    const float expandedR = (isBottom
        ? static_cast<float>(railExpandedRect_.bottom - railExpandedRect_.top)
        : static_cast<float>(railExpandedRect_.right - railExpandedRect_.left)) * 0.5f;
    const float cardR = std::min(std::min(curW, curH) * 0.5f,
        collapsedR + (expandedR - collapsedR) * expandT);

    const COLORREF expandedBg = palette_.dark ? palette_.toolbarBg : palette_.cardBg;
    const COLORREF collapsedTint = railHovered_
        ? blendColor(palette_.primary, RGB(255, 255, 255), palette_.dark ? 0.14f : 0.12f)
        : palette_.primary;
    const COLORREF cardFill = blendColor(collapsedTint, expandedBg, expandT);

    const COLORREF collapsedRim = palette_.dark
        ? blendColor(palette_.primary, RGB(255, 255, 255), 0.24f)
        : blendColor(palette_.primary, palette_.onPrimaryContainer, 0.22f);
    const COLORREF expandedRim = palette_.dark
        ? blendColor(palette_.outlineVariant, palette_.onSurface, 0.16f)
        : palette_.outlineVariant;
    const COLORREF cardRim = blendColor(collapsedRim, expandedRim, expandT);

    px::drawFloatingSurface(dc, railCurCardRect_, cardR, cardFill, cardRim, palette_.dark, dpi);

    const float rawContentT = std::clamp((expandT - 0.26f) / 0.74f, 0.0f, 1.0f);
    const float contentT = rawContentT * rawContentT * (3.0f - 2.0f * rawContentT);
    if (contentT > 0.01f) {
        const int islandPad = railIslandPadPx(dpi);
        const float innerR = apple::concentricRadius(expandedR, static_cast<float>(islandPad),
            px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));
        const RECT clipRect{
            railCurCardRect_.left + std::min(islandPad, std::max(1, static_cast<int>(curW / 4))),
            railCurCardRect_.top + std::min(islandPad, std::max(1, static_cast<int>(curH / 4))),
            railCurCardRect_.right - std::min(islandPad, std::max(1, static_cast<int>(curW / 4))),
            railCurCardRect_.bottom - std::min(islandPad, std::max(1, static_cast<int>(curH / 4)))
        };
        if (clipRect.right > clipRect.left + 2 && clipRect.bottom > clipRect.top + 2) {
            px::ScopedClip innerClip(dc, clipRect);
            const int slideDist = static_cast<int>(std::lround((1.0f - contentT) * px::dpiScaleF(8.0f, dpi)));
            const int slideX = (settings_.railPosition == RailPosition::Right)
                ? slideDist
                : ((settings_.railPosition == RailPosition::Left) ? -slideDist : 0);
            const int slideY = (settings_.railPosition == RailPosition::Bottom) ? slideDist : 0;
            RECT editRc = navEditRect_;
            RECT setRc = navSettingsRect_;
            OffsetRect(&editRc, slideX, slideY);
            OffsetRect(&setRc, slideX, slideY);

            const float t = std::clamp(static_cast<float>(navAnimPos_), 0.0f, 1.0f);
            const float editWeight = 1.0f - t;
            const float settingsWeight = t;
            const BYTE contentAlpha = static_cast<BYTE>(std::lround(contentT * 255.0f));

            const auto drawHoverLayer = [&](const RECT& itemRect, UINT id, float activeWeight) {
                const bool hovered = railOverlayHoverId_ == static_cast<int>(id);
                const bool pressed = railOverlayPressId_ == static_cast<int>(id);
                const float inactiveFactor = 1.0f - activeWeight;
                if ((hovered || pressed) && inactiveFactor > 0.02f) {
                    const float a = (pressed ? 0.12f : 0.065f) * inactiveFactor;
                    const COLORREF hovFill = blendColor(expandedBg, palette_.onSurface, a);
                    px::fillRoundRectAlpha(dc, itemRect, innerR, hovFill, contentAlpha);
                }
            };
            drawHoverLayer(editRc, ID_NAV_EDIT, editWeight);
            drawHoverLayer(setRc, ID_NAV_SETTINGS, settingsWeight);

            const int indW = static_cast<int>(editRc.right - editRc.left);
            const int indH = static_cast<int>(editRc.bottom - editRc.top);
            const int indLeft = static_cast<int>(editRc.left) +
                static_cast<int>(std::lround(static_cast<double>(setRc.left - editRc.left) * static_cast<double>(t)));
            const int indTop = static_cast<int>(editRc.top) +
                static_cast<int>(std::lround(static_cast<double>(setRc.top - editRc.top) * static_cast<double>(t)));
            const RECT indRect{indLeft, indTop, indLeft + indW, indTop + indH};
            const UINT activeId = settingsPageVisible_ ? ID_NAV_SETTINGS : ID_NAV_EDIT;
            const bool activeHov = !navAnimActive_ && railOverlayHoverId_ == static_cast<int>(activeId);
            const bool activePre = !navAnimActive_ && railOverlayPressId_ == static_cast<int>(activeId);
            const COLORREF activeFg = palette_.onPrimaryContainer;
            COLORREF indFill = palette_.primaryContainer;
            if (activePre) indFill = blendColor(indFill, activeFg, 0.12f);
            else if (activeHov) indFill = blendColor(indFill, activeFg, 0.06f);
            px::fillRoundRectAlpha(dc, indRect, innerR, indFill, 255);

            const int targetIconDp = 18;
            const HFONT labelFont = uiSmallFont_;
            const BYTE fgAlpha = contentAlpha;

            const auto drawNavContent = [&](const RECT& itemRect, float activeWeight,
                                            px::Icon icon, std::wstring_view label, float itemReveal) {
                const int itemW = static_cast<int>(itemRect.right - itemRect.left);
                const int itemH = static_cast<int>(itemRect.bottom - itemRect.top);
                if (itemW <= 4 || itemH <= 4) return;
                const COLORREF fg = blendColor(palette_.onSurface, activeFg, activeWeight);

                const int maxFit = std::min(itemW, itemH) - px::dpiScale(8, dpi);
                const int iconSz = std::min(px::dpiScale(targetIconDp, dpi), std::max(px::dpiScale(12, dpi), maxFit));
                const int cx = (itemRect.left + itemRect.right) / 2;
                const int cy = (itemRect.top + itemRect.bottom) / 2;
                const BYTE itemAlpha = static_cast<BYTE>(std::lround(static_cast<float>(fgAlpha) * itemReveal));

                const float layoutT = std::min(activeWeight, itemReveal);
                const float slotF = static_cast<float>(iconSz) * layoutT;
                const int glyphSz = static_cast<int>(std::lround(static_cast<float>(iconSz) * railPopEase(layoutT)));
                const BYTE iconAlpha = static_cast<BYTE>(std::lround(
                    static_cast<float>(itemAlpha) * std::clamp(layoutT * 1.6f, 0.0f, 1.0f)));

                if (isBottom) {
                    constexpr float kRailIconStrokeW = 1.75f;
                    const float gap = static_cast<float>(railIconGapPx(dpi));
                    const int minEdgePad = px::dpiScale(4, dpi);
                    const auto ly = px::computeOpticalIconLabelLayout(
                        dc, itemRect, label, labelFont,
                        icon, static_cast<float>(iconSz), gap, kRailIconStrokeW, layoutT, minEdgePad);

                    const float glyphSzF = static_cast<float>(iconSz) * railPopEase(layoutT);
                    const float cyF = (itemRect.top + itemRect.bottom) * 0.5f;
                    if (glyphSzF >= 2.0f && ly.slotW > 0.5f) {
                        px::drawIconF(dc, ly.iconCenterX - glyphSzF * 0.5f, cyF - glyphSzF * 0.5f,
                            glyphSzF, glyphSzF, icon, fg, kRailIconStrokeW, iconAlpha);
                    }
                    if (!label.empty()) {
                        const RECT labelRc{ly.textLeft, itemRect.top, ly.textRight, itemRect.bottom};
                        UINT fmt = DT_LEFT | DT_SINGLELINE | DT_VCENTER;
                        if (ly.needsEllipsis) fmt |= DT_END_ELLIPSIS;
                        px::drawTextAlpha(dc, labelRc, label, fg, itemAlpha, labelFont, fmt);
                    }
                    return;
                }

                if (isEnglishUi()) {
                    const int gap = railIconGapPx(dpi);
                    const int measuredH = px::measureTextWidth(dc, label, labelFont);
                    const int maxLabelH = std::max(0, itemH - iconSz - gap - px::dpiScale(12, dpi));
                    const bool needsEllipsis = measuredH > maxLabelH;
                    const int labelH = std::min(measuredH, maxLabelH);
                    const float gapF = static_cast<float>(gap) * layoutT;
                    const float topF = static_cast<float>(cy) -
                        (slotF + gapF + static_cast<float>(labelH)) * 0.5f;
                    if (glyphSz >= 2 && slotF > 0.5f) {
                        const int glyphTop = static_cast<int>(std::lround(
                            topF + slotF * 0.5f - static_cast<float>(glyphSz) * 0.5f));
                        const RECT iconRc{cx - glyphSz / 2, glyphTop, cx - glyphSz / 2 + glyphSz, glyphTop + glyphSz};
                        px::drawIcon(dc, iconRc, icon, fg, 1.75f, iconAlpha);
                    }
                    if (labelH > 0) {
                        const int labelTop = static_cast<int>(std::lround(topF + slotF + gapF));
                        const int drawH = needsEllipsis ? labelH : std::min(maxLabelH, labelH + px::dpiScale(2, dpi));
                        const int drawTop = labelTop - (drawH - labelH) / 2;
                        const RECT labelRc{itemRect.left, drawTop, itemRect.right, drawTop + drawH};
                        const UINT fmt = DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX |
                            (needsEllipsis ? DT_END_ELLIPSIS : 0u);
                        px::drawTextRotated90CWAlpha(dc, labelRc, label, fg, itemAlpha, labelFont, fmt);
                    }
                    return;
                }

                const int lineH = std::max(px::dpiScale(10, dpi), cachedRailLabelLineH_);
                const int lines = static_cast<int>(label.size());
                if (lines <= 0) return;
                const int gap = railIconGapPx(dpi);
                const float gapF = static_cast<float>(gap) * layoutT;
                const float textHF = static_cast<float>(lines * lineH);
                const float topF = static_cast<float>(cy) - (slotF + gapF + textHF) * 0.5f;
                if (glyphSz >= 2 && slotF > 0.5f) {
                    const int glyphTop = static_cast<int>(std::lround(
                        topF + slotF * 0.5f - static_cast<float>(glyphSz) * 0.5f));
                    const RECT iconRc{cx - glyphSz / 2, glyphTop, cx - glyphSz / 2 + glyphSz, glyphTop + glyphSz};
                    px::drawIcon(dc, iconRc, icon, fg, 1.75f, iconAlpha);
                }
                int lineTop = static_cast<int>(std::lround(topF + slotF + gapF));
                for (int i = 0; i < lines; ++i) {
                    const RECT lineRc{itemRect.left, lineTop, itemRect.right, lineTop + lineH};
                    px::drawTextAlpha(dc, lineRc, std::wstring_view(&label[static_cast<size_t>(i)], 1),
                        fg, itemAlpha, labelFont, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
                    lineTop += lineH;
                }
            };

            const float editReveal = railStaggerReveal(contentT, 0.0f);
            const float setReveal = railStaggerReveal(contentT, 0.18f);
            drawNavContent(editRc, editWeight, px::Icon::Edit, tr(L"\u7F16\u8F91", L"Edit"), editReveal);
            drawNavContent(setRc, settingsWeight, px::Icon::Settings, tr(L"\u8BBE\u7F6E", L"Settings"), setReveal);
        }
    }

    RECT clientRc{};
    GetClientRect(window_, &clientRc);
    railOverlayBuf_.finish();

    bool presentedDcomp = false;
    if (clientRc.right > 0 && clientRc.bottom > 0) {
        if (!railVisual_) {
            railVisual_ = std::make_unique<RailOverlayVisual>();
        }
        const void* bits = railOverlayBuf_.bits();
        const int strideBytes = railOverlayBuf_.strideBytes();
        if (railVisual_ && !railVisual_->disabled && bits && strideBytes > 0) {
            presentedDcomp = railVisual_->presentPremulBgra(
                window_, bits, strideBytes, railOverlayW_, railOverlayH_,
                railOverlayClientPos_.x, railOverlayClientPos_.y,
                clientRc.right, clientRc.bottom);
        }
    }

    RECT hitRects[2]{};
    size_t hitRectCount = 0;
    if (expandT < 0.25f) {
        hitRects[hitRectCount++] = railHitZoneRect_;
    } else {
        hitRects[hitRectCount++] = railCurCardRect_;
        hitRects[hitRectCount++] = railEdgeBridgeRect(dpi);
    }

    const SIZE sz{railOverlayW_, railOverlayH_};
    if (presentedDcomp) {
        // DirectComposition owns all visible pixels (strictly topmost above DXGI children).
        // Submit an alpha=1 per-pixel hit mask via UpdateLayeredWindow on railOverlay_ so
        // WindowFromPoint/WM_NCHITTEST hit only the active rail region (alpha=0 pixels stay
        // 100% transparent and click-through with zero visual tint over the document).
        railOverlayBuf_.writeAlphaHitMask(railOverlayW_, railOverlayH_, hitRects, hitRectCount, true);
    } else {
        if (railVisual_) {
            railVisual_->hide();
        }
        // Layered-child fallback: keep rendered rail pixels intact and ensure alpha>=1 across
        // the collapse gutter / edge bridge so hover-expand never loses mouse tracking.
        railOverlayBuf_.writeAlphaHitMask(railOverlayW_, railOverlayH_, hitRects, hitRectCount, false);
    }
    railOverlayBuf_.presentLayered(railOverlay_, railOverlayClientPos_, sz, 255);
    SetWindowPos(railOverlay_, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW |
        (IsWindowVisible(railOverlay_) ? 0u : SWP_SHOWWINDOW));
    railOverlayRenderKey_ = key;
    if (!railExpandAnimActive_ && !navAnimActive_) {
        if (!railExpanded_ && railExpandAnimPos_ <= 0.001) {
            railOverlayBuf_.reset();
            if (window_) KillTimer(window_, TIMER_RAIL_BUF_TRIM);
        } else if (window_) {
            SetTimer(window_, TIMER_RAIL_BUF_TRIM, 10000, nullptr);
        }
    } else if (window_) {
        KillTimer(window_, TIMER_RAIL_BUF_TRIM);
    }
    ReleaseDC(nullptr, screenDc);
}

LRESULT Application::handleRailOverlay(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (!ScreenToClient(hwnd, &pt)) return HTTRANSPARENT;
        if (railExpandAnimPos_ < 0.25) {
            return ptIn(railHitZoneRect_, pt.x, pt.y) ? HTCLIENT : HTTRANSPARENT;
        }
        const int dpi = window_ ? px::windowDpi(window_) : 96;
        if (ptIn(railCurCardRect_, pt.x, pt.y) || ptIn(railEdgeBridgeRect(dpi), pt.x, pt.y)) {
            return HTCLIENT;
        }
        return HTTRANSPARENT;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
    case WM_MOUSEMOVE: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (window_) KillTimer(window_, TIMER_RAIL_COLLAPSE);
        if (!railHovered_) {
            railHovered_ = true;
            setRailHoverExpanded(true);
        } else if (!railExpanded_) {
            setRailHoverExpanded(true);
        }
        const int nextHover = hitTestRailOverlay(x, y);
        if (nextHover != railOverlayHoverId_) {
            railOverlayHoverId_ = nextHover;
            renderRailOverlay();
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        railHovered_ = false;
        if (railOverlayHoverId_ != 0) {
            railOverlayHoverId_ = 0;
            renderRailOverlay();
        }
        if (window_ && railOverlayPressId_ == 0) {
            SetTimer(window_, TIMER_RAIL_COLLAPSE, 180, nullptr);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        if (window_) KillTimer(window_, TIMER_RAIL_COLLAPSE);
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (!railExpanded_) {
            setRailHoverExpanded(true);
        }
        const int hit = hitTestRailOverlay(x, y);
        if (hit != 0) {
            railOverlayPressId_ = hit;
            SetCapture(hwnd);
            renderRailOverlay();
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const int wasPress = railOverlayPressId_;
        railOverlayPressId_ = 0;
        if (GetCapture() == hwnd) ReleaseCapture();
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        const int hit = hitTestRailOverlay(x, y);
        railOverlayHoverId_ = hit;
        renderRailOverlay();
        if (hit != 0 && hit == wasPress) {
            handleCommand(static_cast<UINT>(hit));
        }
        if (!railHovered_ && window_) {
            SetTimer(window_, TIMER_RAIL_COLLAPSE, 180, nullptr);
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (railOverlayPressId_ != 0) {
            railOverlayPressId_ = 0;
            renderRailOverlay();
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (window_) {
            SendMessageW(window_, WM_MOUSEWHEEL, wParam, lParam);
        }
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

void Application::ensureRailAnimTimer() {
    if (!window_ || (!railExpandAnimActive_ && !navAnimActive_)) return;
    vsyncClock_.requestActive(kVsyncRailAnim);
    vsyncClock_.requestOneShot();
}

void Application::startRailExpandAnimation(double targetPos) {
    railExpandAnimTarget_ = std::clamp(targetPos, 0.0, 1.0);
    if (!window_ || !IsWindowVisible(window_) || IsIconic(window_)) {
        stopRailExpandAnimation(true);
        return;
    }
    if (std::abs(railExpandAnimTarget_ - railExpandAnimPos_) < 0.002 && std::abs(railExpandAnimVel_) < 0.01) {
        stopRailExpandAnimation(true);
        return;
    }
    if (!railExpandAnimActive_) {
        railExpandAnimActive_ = true;
        railExpandAnimLastQpc_ = qpcNow();
        ensureRailAnimTimer();
    }
}

void Application::stopRailExpandAnimation(bool snapToTarget) {
    if (railExpandAnimActive_) {
        railExpandAnimActive_ = false;
        if (!navAnimActive_) vsyncClock_.clearActive(kVsyncRailAnim);
    }
    railExpandAnimVel_ = 0.0;
    if (snapToTarget) {
        railExpandAnimPos_ = railExpandAnimTarget_;
    }
}

void Application::updateRailCurrentRectForAnim() {
    if (railExpandedRect_.right <= railExpandedRect_.left ||
        railCollapsedRect_.right <= railCollapsedRect_.left) {
        return;
    }
    const int expandedW = static_cast<int>(railExpandedRect_.right - railExpandedRect_.left);
    const int expandedH = static_cast<int>(railExpandedRect_.bottom - railExpandedRect_.top);
    const int collapsedW = static_cast<int>(railCollapsedRect_.right - railCollapsedRect_.left);
    const int collapsedH = static_cast<int>(railCollapsedRect_.bottom - railCollapsedRect_.top);
    const double animT = std::clamp(railExpandAnimPos_, 0.0, 1.0);
    const int curW = collapsedW + static_cast<int>(std::lround((expandedW - collapsedW) * animT));
    const int curH = collapsedH + static_cast<int>(std::lround((expandedH - collapsedH) * animT));

    if (settings_.railPosition == RailPosition::Bottom) {
        const int curLeft = railExpandedRect_.left + (expandedW - curW) / 2;
        railCurCardRect_ = RECT{
            curLeft,
            railExpandedRect_.bottom - curH,
            curLeft + curW,
            railExpandedRect_.bottom
        };
    } else if (settings_.railPosition == RailPosition::Left) {
        const int curTop = railExpandedRect_.top + (expandedH - curH) / 2;
        railCurCardRect_ = RECT{
            railExpandedRect_.left,
            curTop,
            railExpandedRect_.left + curW,
            curTop + curH
        };
    } else {
        const int curTop = railExpandedRect_.top + (expandedH - curH) / 2;
        railCurCardRect_ = RECT{
            railExpandedRect_.right - curW,
            curTop,
            railExpandedRect_.right,
            curTop + curH
        };
    }
}

void Application::stepRailAnimations() {
    if (!window_) {
        stopRailExpandAnimation(true);
        stopNavAnimation();
        return;
    }
    if (!IsWindowVisible(window_) || IsIconic(window_)) {
        stopRailExpandAnimation(true);
        stopNavAnimation();
        navAnimPos_ = navAnimTarget_;
        return;
    }

    const LONGLONG now = qpcNow();
    bool expandStepped = false;
    bool navStepped = false;

    if (railExpandAnimActive_) {
        const double dt = std::clamp(qpcSeconds(railExpandAnimLastQpc_, now), 0.001, 0.033);
        railExpandAnimLastQpc_ = now;
        constexpr double kStiffness = 460.0;
        constexpr double kDamping = 42.0;
        const double subDt = dt * 0.5;
        for (int s = 0; s < 2; ++s) {
            const double force = (railExpandAnimTarget_ - railExpandAnimPos_) * kStiffness - railExpandAnimVel_ * kDamping;
            railExpandAnimVel_ += force * subDt;
            railExpandAnimPos_ += railExpandAnimVel_ * subDt;
        }
        expandStepped = true;
        if (std::abs(railExpandAnimTarget_ - railExpandAnimPos_) < 0.002 &&
            std::abs(railExpandAnimVel_) < 0.01) {
            railExpandAnimActive_ = false;
            railExpandAnimVel_ = 0.0;
            railExpandAnimPos_ = railExpandAnimTarget_;
        }
    }

    if (navAnimActive_) {
        const double dt = std::clamp(qpcSeconds(navAnimLastQpc_, now), 0.001, 0.033);
        navAnimLastQpc_ = now;
        constexpr double kStiffness = 420.0;
        constexpr double kDamping = 39.0;
        const double subDt = dt * 0.5;
        for (int s = 0; s < 2; ++s) {
            const double force = (navAnimTarget_ - navAnimPos_) * kStiffness - navAnimVel_ * kDamping;
            navAnimVel_ += force * subDt;
            navAnimPos_ += navAnimVel_ * subDt;
        }
        navStepped = true;
        if (std::abs(navAnimTarget_ - navAnimPos_) < 0.002 && std::abs(navAnimVel_) < 0.01) {
            navAnimPos_ = navAnimTarget_;
            navAnimVel_ = 0.0;
            navAnimActive_ = false;
        }
    }

    if (!railExpandAnimActive_ && !navAnimActive_) {
        vsyncClock_.clearActive(kVsyncRailAnim);
    }

    if (expandStepped) {
        if (railExpandedRect_.right > railExpandedRect_.left &&
            railCollapsedRect_.right > railCollapsedRect_.left) {
            updateRailCurrentRectForAnim();
        } else {
            RECT rc{};
            GetClientRect(window_, &rc);
            if (rc.right > 0 && rc.bottom > 0) {
                const int dpi = px::windowDpi(window_);
                const int gap = panelGapPx(dpi);
                const int th = topBarHeightPx(dpi);
                layoutRail(rc.right, rc.bottom, th, gap, dpi);
            }
        }
    }
    if ((expandStepped || navStepped) && railOverlayShown_ && !inVsyncStep_) {
        renderRailOverlay();
    }
}

// ----------------------------------------------------------------------------
// [SECTION:SYNTAX_TOOLBAR] Collapsible editor Markdown formatting toolbar and overflow menu
// ----------------------------------------------------------------------------

void Application::layoutSyntaxBar(int dpi) {
    syntaxHitItems_.clear();
    syntaxGroupDividerXs_.clear();
    syntaxOverflowIndices_.clear();
    syntaxHeaderRect_ = RECT{0, 0, 0, 0};
    syntaxToggleRect_ = RECT{0, 0, 0, 0};
    syntaxCollapsedToggleRect_ = RECT{0, 0, 0, 0};
    syntaxExpandedToggleRect_ = RECT{0, 0, 0, 0};
    syntaxExpandedStripRect_ = RECT{0, 0, 0, 0};
    syntaxOverflowRect_ = RECT{0, 0, 0, 0};

    if (settingsPageVisible_ || settings_.viewMode == ViewMode::Preview) {
        stopSyntaxBarAnimation(true);
        return;
    }

    const RECT& hostPane = editorCardRect_;
    if (hostPane.right <= hostPane.left || hostPane.bottom <= hostPane.top) return;

    const int hdrH = px::dpiScale(kCardHeaderH, dpi);
    const int padX = px::dpiScale(apple::kCardHeaderPadDp, dpi);
    syntaxHeaderRect_ = RECT{hostPane.left, hostPane.top, hostPane.right, hostPane.top + hdrH};

    const int availLeft = hostPane.left + padX;
    const int availRight = hostPane.right - padX;
    const int availW = availRight - availLeft;
    if (availW < px::dpiScale(24, dpi)) {
        return;
    }

    const bool eng = isEnglishUi();
    if (cachedSyntaxToggleDpi_ != dpi || cachedSyntaxToggleEng_ != eng || cachedSyntaxToggleTextW_ <= 0) {
        HDC tdc = (window_ && uiCaptionFont_) ? GetDC(window_) : nullptr;
        const std::wstring_view toggleLbl = tr(L"\u8BED\u6CD5", L"Syntax");
        cachedSyntaxToggleTextW_ = tdc ? px::measureTextWidth(tdc, toggleLbl, uiCaptionFont_) : px::dpiScale(28, dpi);
        if (tdc) {
            ReleaseDC(window_, tdc);
            cachedSyntaxToggleDpi_ = dpi;
            cachedSyntaxToggleEng_ = eng;
        }
    }
    const int chipH = std::min(hdrH - px::dpiScale(12, dpi), px::dpiScale(kCompactControlHeightDp, dpi));
    const int chipTop = hostPane.top + (hdrH - chipH) / 2;
    const int chevSz = px::dpiScale(12, dpi);
    const int fullChipW = px::dpiScale(10, dpi) + cachedSyntaxToggleTextW_ + px::dpiScale(4, dpi) + chevSz + px::dpiScale(8, dpi);
    const int chipW = std::clamp(fullChipW, std::min(chipH, availW), availW);
    syntaxCollapsedToggleRect_ = RECT{availLeft, chipTop, availLeft + chipW, chipTop + chipH};

    const int toggleSz = std::min(hdrH - px::dpiScale(10, dpi), px::dpiScale(kControlHeightDp, dpi));
    const int toggleTop = hostPane.top + (hdrH - toggleSz) / 2;
    const int leftToggleSz = std::min(toggleSz, availW);
    syntaxExpandedToggleRect_ = RECT{availLeft, toggleTop, availLeft + leftToggleSz, toggleTop + toggleSz};
    syntaxExpandedStripRect_ = syntaxExpandedToggleRect_;

    syntaxToggleRect_ = syntaxBarExpanded_ ? syntaxExpandedToggleRect_ : syntaxCollapsedToggleRect_;

    const int btnSz = std::min(hdrH - px::dpiScale(10, dpi), px::dpiScale(kControlHeightDp, dpi));
    const int btnTop = hostPane.top + (hdrH - btnSz) / 2;
    const int intraGap = px::dpiScale(4, dpi);
    const int divPad = px::dpiScale(6, dpi);
    const int divW = std::max(1, px::dpiScale(1, dpi));
    const int groupStep = divPad + divW + divPad;
    const int overflowGap = px::dpiScale(6, dpi);

    const int buttonsStartX = syntaxExpandedToggleRect_.right + groupStep;
    const int buttonsMaxRight = availRight;
    const int stripAvailW = buttonsMaxRight - buttonsStartX;
    if (stripAvailW < px::dpiScale(22, dpi)) {
        return;
    }

    const int toggleDividerX = syntaxExpandedToggleRect_.right + divPad;
    syntaxGroupDividerXs_.push_back(toggleDividerX);

    constexpr size_t kCount = std::size(kFormatSpecs);
    int fullW = 0;
    for (size_t i = 0; i < kCount; ++i) {
        if (i > 0) {
            fullW += (kFormatSpecs[i].group != kFormatSpecs[i - 1].group) ? groupStep : intraGap;
        }
        fullW += btnSz;
    }

    if (fullW <= stripAvailW) {
        int bx = buttonsStartX;
        for (size_t i = 0; i < kCount; ++i) {
            if (i > 0) {
                if (kFormatSpecs[i].group != kFormatSpecs[i - 1].group) {
                    syntaxGroupDividerXs_.push_back(bx + divPad);
                    bx += groupStep;
                } else {
                    bx += intraGap;
                }
            }
            const auto& spec = kFormatSpecs[i];
            syntaxHitItems_.push_back({spec.id,
                RECT{bx, btnTop, bx + btnSz, btnTop + btnSz},
                spec.label, spec.icon, px::ButtonVariant::Text, 1});
            bx += btnSz;
        }
        syntaxExpandedStripRect_ = RECT{availLeft, btnTop, std::max(bx, static_cast<int>(syntaxExpandedToggleRect_.right)), btnTop + btnSz};
        return;
    }

    const int overflowReserve = overflowGap + btnSz;
    int bx = buttonsStartX;
    size_t visibleCount = 0;
    for (size_t i = 0; i < kCount; ++i) {
        int step = 0;
        bool newGroup = false;
        if (i > 0) {
            newGroup = (kFormatSpecs[i].group != kFormatSpecs[i - 1].group);
            step = newGroup ? groupStep : intraGap;
        }
        const int nextRight = bx + step + btnSz;
        if (nextRight + overflowReserve <= buttonsMaxRight) {
            if (newGroup) {
                syntaxGroupDividerXs_.push_back(bx + divPad);
            }
            bx += step;
            const auto& spec = kFormatSpecs[i];
            syntaxHitItems_.push_back({spec.id,
                RECT{bx, btnTop, bx + btnSz, btnTop + btnSz},
                spec.label, spec.icon, px::ButtonVariant::Text, 1});
            bx += btnSz;
            visibleCount = i + 1;
        } else {
            break;
        }
    }

    for (size_t i = visibleCount; i < kCount; ++i) {
        syntaxOverflowIndices_.push_back(i);
    }

    const int moreLeft = (visibleCount > 0) ? (bx + overflowGap) : buttonsStartX;
    const int moreRight = std::min(buttonsMaxRight, moreLeft + btnSz);
    if (moreRight > moreLeft) {
        syntaxOverflowRect_ = RECT{moreLeft, btnTop, moreRight, btnTop + btnSz};
    }
    const int stripRight = (syntaxOverflowRect_.right > syntaxOverflowRect_.left)
        ? static_cast<int>(syntaxOverflowRect_.right)
        : (visibleCount > 0 ? bx : static_cast<int>(syntaxExpandedToggleRect_.right));
    syntaxExpandedStripRect_ = RECT{availLeft, btnTop, std::max(stripRight, static_cast<int>(syntaxExpandedToggleRect_.right)), btnTop + btnSz};
}

void Application::toggleSyntaxBarExpanded() {
    syntaxBarExpanded_ = !syntaxBarExpanded_;
    settings_.syntaxBarExpanded = syntaxBarExpanded_;
    saveSettings(settings_);
    hideTooltip();
    startSyntaxBarAnimation(syntaxBarExpanded_ ? 1.0 : 0.0);
    if (window_) {
        layoutSyntaxBar(px::windowDpi(window_));
        invalidateSyntaxHeader();
    }
}

std::wstring Application::formatItemLabel(UINT id) const {
    switch (id) {
    case ID_FORMAT_H1: return tr(L"\u4E00\u7EA7\u6807\u9898", L"Heading 1");
    case ID_FORMAT_H2: return tr(L"\u4E8C\u7EA7\u6807\u9898", L"Heading 2");
    case ID_FORMAT_BOLD: return tr(L"\u52A0\u7C97", L"Bold");
    case ID_FORMAT_ITALIC: return tr(L"\u659C\u4F53", L"Italic");
    case ID_FORMAT_CODE: return tr(L"\u884C\u5185\u4EE3\u7801", L"Inline Code");
    case ID_FORMAT_QUOTE: return tr(L"\u5F15\u7528", L"Blockquote");
    case ID_FORMAT_UL: return tr(L"\u65E0\u5E8F\u5217\u8868", L"Bullet List");
    case ID_FORMAT_LINK: return tr(L"\u63D2\u5165\u94FE\u63A5", L"Insert Link");
    case ID_FORMAT_HR: return tr(L"\u5206\u5272\u7EBF", L"Horizontal Rule");
    default: return {};
    }
}

void Application::showSyntaxOverflowMenu() {
    if (!window_ || syntaxOverflowIndices_.empty() || syntaxOverflowRect_.right <= syntaxOverflowRect_.left) return;
    hideTooltip();

    struct OwnedEntry {
        UINT id = 0;
        std::wstring label;
        std::wstring shortcut;
        px::Icon icon = px::Icon::None;
    };
    std::vector<OwnedEntry> owned;
    owned.reserve(syntaxOverflowIndices_.size() + 4);

    int prevGroup = -1;
    for (size_t idx : syntaxOverflowIndices_) {
        if (idx >= std::size(kFormatSpecs)) continue;
        const auto& spec = kFormatSpecs[idx];
        if (prevGroup != -1 && spec.group != prevGroup) {
            owned.push_back({0, {}, {}, px::Icon::None});
        }
        prevGroup = spec.group;
        owned.push_back({
            spec.id,
            formatItemLabel(spec.id),
            HotkeyManager::formatChord(hotkeys_.chordFor(spec.hotkey)),
            spec.icon
        });
    }
    if (owned.empty()) return;

    std::vector<PixelMenuItem> items;
    items.reserve(owned.size());
    for (const auto& e : owned) {
        items.push_back({e.id, e.label, e.shortcut, e.id != 0, e.icon});
    }

    const int dpi = px::windowDpi(window_);
    POINT pt{syntaxOverflowRect_.left, syntaxOverflowRect_.bottom + px::dpiScale(4, dpi)};
    ClientToScreen(window_, &pt);

    syntaxOverflowMenuOpen_ = true;
    invalidateSyntaxHeader();
    UpdateWindow(window_);

    const UINT cmd = showPixelMenu(window_, instance_, palette_, pt.x, pt.y, items);

    syntaxOverflowMenuOpen_ = false;
    invalidateSyntaxHeader();
    if (cmd != 0) {
        handleCommand(cmd);
    }
}

void Application::startSyntaxBarAnimation(double targetPos) {
    syntaxBarAnimTarget_ = std::clamp(targetPos, 0.0, 1.0);
    if (!window_ || !IsWindowVisible(window_) || IsIconic(window_) || settingsPageVisible_ ||
        settings_.viewMode == ViewMode::Preview) {
        stopSyntaxBarAnimation(true);
        return;
    }
    if (std::abs(syntaxBarAnimTarget_ - syntaxBarAnimPos_) < 0.002 && std::abs(syntaxBarAnimVel_) < 0.01) {
        stopSyntaxBarAnimation(true);
        return;
    }
    if (!syntaxBarAnimActive_) {
        syntaxBarAnimActive_ = true;
        syntaxBarAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncSyntaxAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopSyntaxBarAnimation(bool snapToTarget) {
    if (syntaxBarAnimActive_) {
        syntaxBarAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncSyntaxAnim);
    }
    syntaxBarAnimVel_ = 0.0;
    if (snapToTarget) {
        syntaxBarAnimPos_ = syntaxBarAnimTarget_;
    }
}

void Application::stepSyntaxBarAnimation() {
    if (!syntaxBarAnimActive_ || !window_ || settingsPageVisible_ || settings_.viewMode == ViewMode::Preview) {
        stopSyntaxBarAnimation(true);
        return;
    }
    if (!IsWindowVisible(window_) || IsIconic(window_)) {
        stopSyntaxBarAnimation(true);
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(syntaxBarAnimLastQpc_, now), 0.001, 0.033);
    syntaxBarAnimLastQpc_ = now;

    constexpr double kStiffness = 380.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (syntaxBarAnimTarget_ - syntaxBarAnimPos_) * kStiffness - syntaxBarAnimVel_ * kDamping;
        syntaxBarAnimVel_ += force * subDt;
        syntaxBarAnimPos_ += syntaxBarAnimVel_ * subDt;
    }

    if (std::abs(syntaxBarAnimTarget_ - syntaxBarAnimPos_) < 0.002 && std::abs(syntaxBarAnimVel_) < 0.01) {
        stopSyntaxBarAnimation(true);
    }

    invalidateSyntaxHeader();
    if (!pageAnimActive_ && !inVsyncStep_) {
        UpdateWindow(window_);
    }
}

void Application::invalidateSyntaxHeader() {
    if (!window_ || syntaxHeaderRect_.right <= syntaxHeaderRect_.left || syntaxHeaderRect_.bottom <= syntaxHeaderRect_.top) {
        return;
    }
    RECT dirty = syntaxHeaderRect_;
    InflateRect(&dirty, 2, 2);
    InvalidateRect(window_, &dirty, FALSE);
}

// ----------------------------------------------------------------------------
// [SECTION:MAIN_LAYOUT_AND_SPLIT_COMPOSITING] Top-level layout, split-drag compositing, and pane placement
// ----------------------------------------------------------------------------

void Application::layout() {
    if (!window_) return;
    RECT rc{};
    GetClientRect(window_, &rc);
    const int W = rc.right;
    const int H = rc.bottom;
    if (W <= 0 || H <= 0) return;
    initialLayoutDone_ = true;
    lastLayoutClientW_ = W;
    lastLayoutClientH_ = H;
    const int dpi = px::windowDpi(window_);
    ensureFontsForDpi(dpi);

    const int gap = panelGapPx(dpi);
    const int tabTop = topBarTabTopPx(dpi);
    const int th = topBarHeightPx(dpi);

    hitItems_.clear();

    layoutRail(W, H, th, gap, dpi);

    const WorkspaceInsets insets = computeWorkspaceInsets(settings_.railPosition, gap, railGutterPx(dpi));
    workLeft_ = insets.left;
    workRight_ = std::max(workLeft_ + px::dpiScale(140, dpi), W - insets.right);
    cardsTop_ = th;
    const int railBottomPad = railBottomPadPx(dpi);
    const int bottomInset = settings_.railPosition == RailPosition::Bottom
        ? std::max(gap, railBottomPad * 2 + railStripThickPx(dpi))
        : insets.bottom;
    bodyBottom_ = std::max(cardsTop_ + px::dpiScale(100, dpi), H - bottomInset);

    topBarRect_ = RECT{0, 0, W, th};

    const int maxWinBtnW = std::max(1, W / 3);
    const int winBtnW = std::min(maxWinBtnW, px::dpiScale(kWinCtrlBtnWidthDp, dpi));
    const int winRight = W;
    winCloseRect_ = RECT{winRight - winBtnW, 0, winRight, th};
    winMaxRect_ = RECT{winCloseRect_.left - winBtnW, 0, winCloseRect_.left, th};
    winMinRect_ = RECT{winMaxRect_.left - winBtnW, 0, winMaxRect_.left, th};

    hitItems_.push_back({ID_WIN_MIN, winMinRect_, {}, px::Icon::Minimize, px::ButtonVariant::Text, 2});
    hitItems_.push_back({ID_WIN_MAX, winMaxRect_, {},
        (window_ && IsZoomed(window_)) ? px::Icon::Restore : px::Icon::Maximize, px::ButtonVariant::Text, 2});
    hitItems_.push_back({ID_WIN_CLOSE, winCloseRect_, {}, px::Icon::Close, px::ButtonVariant::Danger, 2});

    const int dragReserve = px::dpiScale(36, dpi);
    const int tabRightLimit = std::min(workRight_, static_cast<int>(winMinRect_.left) - dragReserve);
    tabBarBounds_ = RECT{workLeft_, tabTop, std::max(workLeft_ + px::dpiScale(96, dpi), tabRightLimit), th};
    layoutTabBar(false);

    const bool hideChildrenForTransition = pageAnimActive_ || capturingPageSnap_;
    if (!settingsPageVisible_) {
        layoutWorkspacePanes(false);
    } else {
        hideFontPopover();
        stopSyntaxBarAnimation(true);
        syntaxHitItems_.clear();
        syntaxGroupDividerXs_.clear();
        syntaxOverflowIndices_.clear();
        syntaxHeaderRect_ = RECT{0, 0, 0, 0};
        syntaxToggleRect_ = RECT{0, 0, 0, 0};
        syntaxCollapsedToggleRect_ = RECT{0, 0, 0, 0};
        syntaxExpandedToggleRect_ = RECT{0, 0, 0, 0};
        syntaxExpandedStripRect_ = RECT{0, 0, 0, 0};
        syntaxOverflowRect_ = RECT{0, 0, 0, 0};
        workspaceCardRect_ = RECT{0, 0, 0, 0};
        editorCardRect_ = RECT{0, 0, 0, 0};
        previewCardRect_ = RECT{0, 0, 0, 0};
        splitDividerRect_ = RECT{0, 0, 0, 0};
        splitHandleRect_ = RECT{0, 0, 0, 0};
        resetPaneScrollbar(editorScroll_);
        resetPaneScrollbar(previewScroll_);
        stopWorkspaceScrollAnim();
        auto setChildVisible = [](HWND child, bool wanted) {
            if (!child || !IsWindow(child)) return;
            const bool hasVisibleStyle = (GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) != 0;
            if (hasVisibleStyle != wanted) {
                ShowWindow(child, wanted ? SW_SHOWNA : SW_HIDE);
                if (wanted) {
                    InvalidateRect(child, nullptr, FALSE);
                }
            }
        };
        if (!deferChildHideForTransition_) {
            setChildVisible(editor_, false);
            setChildVisible(preview_, false);
        }
        const int settingsTop = th;
        const int settingsBottom = (settings_.railPosition == RailPosition::Bottom) ? bodyBottom_ : H;
        const RECT nextSettings{workLeft_, settingsTop, workLeft_ + std::max(100, workRight_ - workLeft_), settingsTop + std::max(100, settingsBottom - settingsTop)};
        if (settingsPage_ && IsWindow(settingsPage_)) {
            bool moveSettings = !rectEqual(nextSettings, lastSettingsRect_);
            if (!moveSettings) {
                RECT cur{};
                if (!GetWindowRect(settingsPage_, &cur)) {
                    moveSettings = true;
                } else {
                    MapWindowPoints(HWND_DESKTOP, window_, reinterpret_cast<POINT*>(&cur), 2);
                    moveSettings = !rectEqual(nextSettings, cur);
                }
            }
            if (moveSettings) {
                if (SetWindowPos(settingsPage_, nullptr, nextSettings.left, nextSettings.top,
                        nextSettings.right - nextSettings.left, nextSettings.bottom - nextSettings.top,
                        SWP_NOZORDER | SWP_NOACTIVATE)) {
                    lastSettingsRect_ = nextSettings;
                }
            }
            RECT sc{};
            GetClientRect(settingsPage_, &sc);
            if (!deferChildHideForTransition_ || !settingsLayoutValid_) {
                layoutSettings(sc);
            }
            if (!deferChildHideForTransition_) {
                setChildVisible(settingsPage_, !hideChildrenForTransition);
            }
        }
    }

    if (toastVisible_) repositionToast(false);
    if (fontPopoverVisible_) {
        if (settingsPageVisible_ || fontBtnRect_.right <= fontBtnRect_.left) {
            hideFontPopover();
        } else {
            repositionFontPopover();
        }
    }
    if (tabDropdownVisible_ || tabDropdownWindowShown_) {
        if (settingsPageVisible_ || tabBarLayout_.dropdownBtnRect.right <= tabBarLayout_.dropdownBtnRect.left) {
            hideTabDropdown(false);
        } else {
            repositionTabDropdown();
        }
    }

    if (!deferChildHideForTransition_) {
        InvalidateRect(window_, nullptr, FALSE);
        if (settingsPageVisible_ && !hideChildrenForTransition) InvalidateRect(settingsPage_, nullptr, FALSE);
        if (!paneRevealPending_) {
            repositionRailOverlay();
        }
    }
}

void Application::flushPendingSplitDrag() {
    vsyncClock_.clearActive(kVsyncSplitDrag);
    if (!splitDragPending_) return;
    splitDragPending_ = false;
    splitRatio_ = pendingSplitRatio_;
    settings_.splitPercent = pendingSplitPct_;
    layoutWorkspacePanes(true);
    lastSplitDragQpc_ = qpcNow();
}

void Application::flushPendingWindowResize() {
    vsyncClock_.clearActive(kVsyncWindowResize);
    if (!windowResizePending_) return;
    windowResizePending_ = false;
    layout();
}

bool Application::needsSplitDragCompositing() const {
    const bool previewGpu = preview_ && IsWindow(preview_) && previewView_.isHardwareActive();
    const bool editorGpu = editor_ && IsWindow(editor_) &&
        (sciSend(SCI_GETTECHNOLOGY, 0, 0) == SC_TECHNOLOGY_DIRECT_WRITE_1);
    return shouldUseSplitDragCompositing(
        settings_.viewMode, settings_.limitLineWidth, previewGpu, editorGpu, false);
}

void Application::beginInteractivePaneResize() {
    if (preview_) {
        previewView_.setInteractiveResize(true);
    }
    if (editor_ && IsWindow(editor_)) {
        sciSend(SCI_WIN_SET_INTERACTIVE_RESIZE, 1, 0);
    }
}

void Application::endInteractivePaneResize() {
    if (preview_) {
        previewView_.setInteractiveResize(false);
    }
    if (editor_ && IsWindow(editor_)) {
        sciSend(SCI_WIN_SET_INTERACTIVE_RESIZE, 0, 0);
    }
}

bool Application::renderAndPresentSplitDragOverlay(const RECT& client) {
    if (!window_ || client.right <= 0 || client.bottom <= 0) return false;
    const RECT ws = workspaceCardRect_;
    const int wsW = static_cast<int>(ws.right - ws.left);
    const int wsH = static_cast<int>(ws.bottom - ws.top);
    if (wsW <= 0 || wsH <= 0 || ws.left < 0 || ws.top < 0 ||
        ws.right > client.right || ws.bottom > client.bottom) {
        return false;
    }

    if (!splitOverlay_) {
        splitOverlay_ = std::make_unique<SplitDragOverlay>();
    }
    if (!splitOverlay_->ensureWindow(window_, instance_, ws)) {
        return false;
    }
    ensureRailOverlayTopmost();

    HDC refDc = GetDC(window_);
    if (!refDc) return false;
    // Always render into mainBuffer_ in alphaAware (premultiplied BGRA) mode so the DirectComposition
    // DXGI_ALPHA_MODE_PREMULTIPLIED SwapChain preserves translucent Acrylic corners on Win11 and
    // opaque canvasBg corners on Win10 with zero color/alpha mismatch.
    HDC dc = mainBuffer_.beginOffscreen(refDc, client.right, client.bottom, ws, true, nullptr, 0, 0, false);
    ReleaseDC(window_, refDc);
    if (!dc) return false;

    inMainPaint_ = true;
    paintMain(dc, client, ws);
    inMainPaint_ = false;
    mainBuffer_.finish();

    const void* bits = mainBuffer_.bits();
    const int strideBytes = mainBuffer_.strideBytes();
    if (!bits || strideBytes <= 0 ||
        ws.right > mainBuffer_.capacityWidth() || ws.bottom > mainBuffer_.capacityHeight()) {
        return false;
    }
    return splitOverlay_->presentPremulBgra(bits, strideBytes, ws.left, ws.top, wsW, wsH);
}

void Application::fallbackSplitOverlayToGdi(bool& needMainWindowUpdate) {
    // Graceful fallback to parent-frame GDI compositing if DirectComposition fails mid-drag.
    if (splitOverlay_ && splitOverlay_->hwnd && IsWindow(splitOverlay_->hwnd)) {
        SetWindowPos(splitOverlay_->hwnd, nullptr, 0, 0, 0, 0,
            SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    }
    splitOverlayActive_ = false;
    splitOverlayDirty_ = false;
    if (window_ && workspaceCardRect_.right > workspaceCardRect_.left &&
        workspaceCardRect_.bottom > workspaceCardRect_.top) {
        InvalidateRect(window_, &workspaceCardRect_, FALSE);
        needMainWindowUpdate = true;
    }
}

void Application::teardownSplitDragOverlay(bool destroyResources) {
    splitOverlayActive_ = false;
    splitOverlayDirty_ = false;
    if (!splitOverlay_) return;
    if (destroyResources) {
        splitOverlay_->destroy();
        splitOverlay_.reset();
        return;
    }
    if (splitOverlay_->hwnd && IsWindow(splitOverlay_->hwnd) &&
        (GetWindowLongPtrW(splitOverlay_->hwnd, GWL_STYLE) & WS_VISIBLE) != 0) {
        SetWindowPos(splitOverlay_->hwnd, nullptr, 0, 0, 0, 0,
            SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    }
    splitOverlay_->releaseSwapChain();
}

// Win32: Live-resizing two sibling child HWNDs (Scintilla + Direct2D preview) during split
// drag causes visible inter-window tearing, and blitting a full workspace frame to a GDI
// top-level window still tears horizontally across the single-buffered DWM redirection bitmap.
// Hide both child panes atomically and present the composited workspace card through a single
// DirectComposition + DXGI Flip-Model SwapChain overlay so the vertical splitter never breaks.
void Application::beginSplitDragCompositing() {
    if (splitDragCompositing_ || !window_ || settingsPageVisible_ || pageAnimActive_ ||
        settings_.viewMode != ViewMode::Split || !IsWindowVisible(window_) || IsIconic(window_)) {
        return;
    }
    RECT client{};
    if (!GetClientRect(window_, &client) || client.right <= 0 || client.bottom <= 0) {
        return;
    }

    splitDragRestoreFocus_ = (editor_ && GetFocus() == editor_);
    splitDragCompositing_ = true;
    splitOverlayActive_ = true;
    splitOverlayDirty_ = false;

    if (renderAndPresentSplitDragOverlay(client)) {
        // Wait for DWM to latch frame 0 of the Flip-Model DirectComposition overlay before
        // atomically showing the overlay and hiding both child panes in one DeferWindowPos batch.
        DwmFlush();

        HWND toHide[2]{};
        int hideCount = 0;
        if (editor_ && IsWindow(editor_) && (GetWindowLongPtrW(editor_, GWL_STYLE) & WS_VISIBLE) != 0) {
            toHide[hideCount++] = editor_;
        }
        if (preview_ && IsWindow(preview_) && (GetWindowLongPtrW(preview_, GWL_STYLE) & WS_VISIBLE) != 0) {
            toHide[hideCount++] = preview_;
        }
        const bool showOverlay = splitOverlay_ && splitOverlay_->hwnd && IsWindow(splitOverlay_->hwnd);
        const int batchCount = hideCount + (showOverlay ? 1 : 0);
        constexpr UINT kHideFlags = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE |
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW;
        constexpr UINT kShowOverlayFlags = SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE |
            SWP_NOACTIVATE | SWP_NOREDRAW;
        if (batchCount > 0) {
            HDWP dwp = BeginDeferWindowPos(batchCount);
            if (dwp && showOverlay) {
                dwp = DeferWindowPos(dwp, splitOverlay_->hwnd, HWND_TOP, 0, 0, 0, 0, kShowOverlayFlags);
            }
            for (int i = 0; dwp && i < hideCount; ++i) {
                dwp = DeferWindowPos(dwp, toHide[i], nullptr, 0, 0, 0, 0, kHideFlags);
            }
            if (!dwp || !EndDeferWindowPos(dwp)) {
                if (showOverlay) {
                    SetWindowPos(splitOverlay_->hwnd, HWND_TOP, 0, 0, 0, 0, kShowOverlayFlags);
                }
                for (int i = 0; i < hideCount; ++i) {
                    SetWindowPos(toHide[i], nullptr, 0, 0, 0, 0, kHideFlags);
                }
            }
        }
        ensureRailOverlayTopmost();
        return;
    }

    // Fallback when DirectComposition/DXGI is unavailable: cover the parent surface and hide children.
    splitOverlayActive_ = false;
    presentMainFrameUnclipped(client);
    ValidateRect(window_, nullptr);
    DwmFlush();

    HWND toHide[2]{};
    int count = 0;
    if (editor_ && IsWindow(editor_) && (GetWindowLongPtrW(editor_, GWL_STYLE) & WS_VISIBLE) != 0) {
        toHide[count++] = editor_;
    }
    if (preview_ && IsWindow(preview_) && (GetWindowLongPtrW(preview_, GWL_STYLE) & WS_VISIBLE) != 0) {
        toHide[count++] = preview_;
    }
    if (count > 0) {
        constexpr UINT kHideFlags = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE |
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW;
        HDWP dwp = BeginDeferWindowPos(count);
        if (dwp) {
            for (int i = 0; i < count; ++i) {
                dwp = DeferWindowPos(dwp, toHide[i], nullptr, 0, 0, 0, 0, kHideFlags);
                if (!dwp) break;
            }
            if (!dwp || !EndDeferWindowPos(dwp)) {
                for (int i = 0; i < count; ++i) {
                    SetWindowPos(toHide[i], nullptr, 0, 0, 0, 0, kHideFlags);
                }
            }
        } else {
            for (int i = 0; i < count; ++i) {
                SetWindowPos(toHide[i], nullptr, 0, 0, 0, 0, kHideFlags);
            }
        }
    }
}

void Application::revealWorkspacePanesAtomically(bool wantPreview, bool wantEditor, bool restoreEditorFocus) {
    if (!window_ || !IsWindow(window_)) return;
    const bool windowDrawable = IsWindowVisible(window_) && !IsIconic(window_);

    auto hideUnwanted = [](HWND pane, bool wanted) {
        if (pane && IsWindow(pane) && !wanted && (GetWindowLongPtrW(pane, GWL_STYLE) & WS_VISIBLE) != 0) {
            SetWindowPos(pane, nullptr, 0, 0, 0, 0,
                SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
        }
    };
    hideUnwanted(preview_, wantPreview);
    hideUnwanted(editor_, wantEditor);

    const bool previewHidden = wantPreview && preview_ && IsWindow(preview_) &&
        (GetWindowLongPtrW(preview_, GWL_STYLE) & WS_VISIBLE) == 0;
    const bool editorHidden = wantEditor && editor_ && IsWindow(editor_) &&
        (GetWindowLongPtrW(editor_, GWL_STYLE) & WS_VISIBLE) == 0;

    // 1. Pre-resize and pre-present hidden DXGI Flip-Model SwapChains BEFORE SWP_SHOWWINDOW,
    //    then DwmFlush() so DWM latches the exact-sized front buffers prior to reveal.
    bool previewPrepared = false;
    bool editorPrepared = false;
    if (windowDrawable) {
        if (previewHidden) {
            previewPrepared = preparePaneForReveal(preview_, true);
        }
        if (editorHidden) {
            editorPrepared = preparePaneForReveal(editor_, false);
        }
        if (previewPrepared || editorPrepared) {
            DwmFlush();
        }
    }

    // 2. Atomically reveal all hidden wanted panes in a single DeferWindowPos commit.
    HWND toShow[2]{};
    int showCount = 0;
    if (previewHidden) toShow[showCount++] = preview_;
    if (editorHidden) toShow[showCount++] = editor_;
    if (showCount > 0) {
        constexpr UINT kShowFlags = SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE |
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW;
        HDWP dwp = BeginDeferWindowPos(showCount);
        if (dwp) {
            for (int i = 0; i < showCount; ++i) {
                dwp = DeferWindowPos(dwp, toShow[i], nullptr, 0, 0, 0, 0, kShowFlags);
                if (!dwp) break;
            }
            if (!dwp || !EndDeferWindowPos(dwp)) {
                for (int i = 0; i < showCount; ++i) {
                    SetWindowPos(toShow[i], nullptr, 0, 0, 0, 0, kShowFlags);
                }
            }
        } else {
            for (int i = 0; i < showCount; ++i) {
                SetWindowPos(toShow[i], nullptr, 0, 0, 0, 0, kShowFlags);
            }
        }
    }

    // 3. Re-present visible hardware SwapChains once (sub-ms, no ResizeBuffers) so DWM latches
    //    the frame even on drivers that ignore Present1 while an HWND is hidden; fall back to
    //    full paint for software panes and refresh NC HScroll under Acrylic.
    if (windowDrawable) {
        if (wantPreview && preview_ && IsWindow(preview_)) {
            if (previewPrepared) {
                previewView_.prepareForReveal();
            } else if (!paintAndVerifyPane(preview_, true)) {
                InvalidateRect(preview_, nullptr, FALSE);
            }
        }
        if (wantEditor && editor_ && IsWindow(editor_)) {
            if (editorPrepared) {
                sciSend(SCI_WIN_PREPARE_REVEAL, 0, 0);
                if ((GetWindowLongPtrW(editor_, GWL_STYLE) & WS_HSCROLL) != 0) {
                    RedrawWindow(editor_, nullptr, nullptr, RDW_FRAME | RDW_UPDATENOW);
                }
            } else if (!paintAndVerifyPane(editor_, false)) {
                InvalidateRect(editor_, nullptr, FALSE);
            }
        }
    } else {
        if (wantPreview && preview_ && IsWindow(preview_)) InvalidateRect(preview_, nullptr, FALSE);
        if (wantEditor && editor_ && IsWindow(editor_)) InvalidateRect(editor_, nullptr, FALSE);
    }

    if (restoreEditorFocus && wantEditor && editor_ && IsWindow(editor_) &&
        GetActiveWindow() == window_ && GetFocus() != editor_) {
        SetFocus(editor_);
    }
}

void Application::endSplitDragCompositing(bool restoreVisibility) {
    if (!splitDragCompositing_) return;
    const bool restoreFocus = splitDragRestoreFocus_;
    const bool hadOverlay = splitOverlayActive_;
    splitDragRestoreFocus_ = false;
    splitOverlayDirty_ = false;

    if (!window_ || !IsWindow(window_) || !restoreVisibility || settingsPageVisible_ || pageAnimActive_) {
        splitDragCompositing_ = false;
        teardownSplitDragOverlay(false);
        pageChildScratchBuf_.reset();
        return;
    }

    const bool windowDrawable = IsWindowVisible(window_) && !IsIconic(window_);
    const bool wantEditor = (settings_.viewMode != ViewMode::Preview) && editor_ && IsWindow(editor_);
    const bool wantPreview = (settings_.viewMode != ViewMode::Editor) && preview_ && IsWindow(preview_);

    if (hadOverlay && splitOverlay_ && splitOverlay_->hwnd && IsWindow(splitOverlay_->hwnd)) {
        // 1. Paint the settled parent frame (final divider, header, scrollbars) underneath the
        //    still-visible DirectComposition overlay so hiding the overlay reveals zero stale pixels.
        splitDragCompositing_ = false;
        splitOverlayActive_ = false;
        RECT client{};
        if (windowDrawable && !inMainPaint_ && GetClientRect(window_, &client) &&
            client.right > 0 && client.bottom > 0) {
            presentMainFrameUnclipped(client);
            ValidateRect(window_, nullptr);
        }

        // 2. Pre-resize and pre-present hidden child DXGI SwapChains before atomic reveal.
        const bool previewHidden = wantPreview && (GetWindowLongPtrW(preview_, GWL_STYLE) & WS_VISIBLE) == 0;
        const bool editorHidden = wantEditor && (GetWindowLongPtrW(editor_, GWL_STYLE) & WS_VISIBLE) == 0;
        bool previewPrepared = false;
        bool editorPrepared = false;
        if (windowDrawable) {
            if (previewHidden) previewPrepared = preparePaneForReveal(preview_, true);
            if (editorHidden) editorPrepared = preparePaneForReveal(editor_, false);
            DwmFlush();
        }

        // 3. Atomically show child panes AND hide the split-drag overlay in a single DeferWindowPos commit.
        HWND toShow[2]{};
        int showCount = 0;
        if (previewHidden) toShow[showCount++] = preview_;
        if (editorHidden) toShow[showCount++] = editor_;
        const bool hideOverlay = (GetWindowLongPtrW(splitOverlay_->hwnd, GWL_STYLE) & WS_VISIBLE) != 0;
        const int batchCount = showCount + (hideOverlay ? 1 : 0);
        constexpr UINT kShowFlags = SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE |
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW;
        constexpr UINT kHideFlags = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE |
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW;
        if (batchCount > 0) {
            HDWP dwp = BeginDeferWindowPos(batchCount);
            for (int i = 0; dwp && i < showCount; ++i) {
                dwp = DeferWindowPos(dwp, toShow[i], nullptr, 0, 0, 0, 0, kShowFlags);
            }
            if (dwp && hideOverlay) {
                dwp = DeferWindowPos(dwp, splitOverlay_->hwnd, nullptr, 0, 0, 0, 0, kHideFlags);
            }
            if (!dwp || !EndDeferWindowPos(dwp)) {
                for (int i = 0; i < showCount; ++i) {
                    SetWindowPos(toShow[i], nullptr, 0, 0, 0, 0, kShowFlags);
                }
                if (hideOverlay) {
                    SetWindowPos(splitOverlay_->hwnd, nullptr, 0, 0, 0, 0, kHideFlags);
                }
            }
        }

        if (windowDrawable) {
            if (wantPreview) {
                if (previewPrepared) {
                    previewView_.prepareForReveal();
                } else if (!paintAndVerifyPane(preview_, true)) {
                    InvalidateRect(preview_, nullptr, FALSE);
                }
            }
            if (wantEditor) {
                if (editorPrepared) {
                    sciSend(SCI_WIN_PREPARE_REVEAL, 0, 0);
                    if ((GetWindowLongPtrW(editor_, GWL_STYLE) & WS_HSCROLL) != 0) {
                        RedrawWindow(editor_, nullptr, nullptr, RDW_FRAME | RDW_UPDATENOW);
                    }
                } else if (!paintAndVerifyPane(editor_, false)) {
                    InvalidateRect(editor_, nullptr, FALSE);
                }
            }
        }
        if (restoreFocus && wantEditor && GetActiveWindow() == window_ && GetFocus() != editor_) {
            SetFocus(editor_);
        }

        teardownSplitDragOverlay(false);
        pageChildScratchBuf_.reset();
        return;
    }

    if (windowDrawable && !inMainPaint_ && GetUpdateRect(window_, nullptr, FALSE) != FALSE) {
        UpdateWindow(window_);
    }

    revealWorkspacePanesAtomically(wantPreview, wantEditor, restoreFocus);

    splitDragCompositing_ = false;
    splitOverlayActive_ = false;
    pageChildScratchBuf_.reset();

    if (workspaceCardRect_.right > workspaceCardRect_.left &&
        workspaceCardRect_.bottom > workspaceCardRect_.top) {
        InvalidateRect(window_, &workspaceCardRect_, FALSE);
        if (windowDrawable && !inMainPaint_) {
            UpdateWindow(window_);
        }
    }
}

void Application::paintCompositedWorkspacePanes(HDC dc, const RECT& dirty) {
    if (!splitDragCompositing_ || capturingPageSnap_ || !window_ || !dc) return;

    auto paneRectInClient = [&](HWND pane, const RECT& cached) -> RECT {
        if (cached.right > cached.left && cached.bottom > cached.top) {
            return cached;
        }
        RECT rc{};
        if (pane && IsWindow(pane) && GetWindowRect(pane, &rc)) {
            MapWindowPoints(HWND_DESKTOP, window_, reinterpret_cast<POINT*>(&rc), 2);
            return rc;
        }
        return RECT{0, 0, 0, 0};
    };

    const bool needOpaqueAlpha = acrylicBackdrop_ || splitOverlayActive_;
    auto makeClippedOpaque = [&](const RECT& r) {
        if (!needOpaqueAlpha) return;
        RECT inter{};
        if (IntersectRect(&inter, &r, &dirty)) {
            mainBuffer_.makeRectOpaque(inter);
        }
    };

    bool blittedAny = false;
    if (settings_.viewMode != ViewMode::Editor && preview_ && IsWindow(preview_)) {
        const RECT pr = paneRectInClient(preview_, lastPreviewRect_);
        if (pr.right > pr.left && pr.bottom > pr.top && rectsIntersect(dirty, pr)) {
            if (!blittedAny) {
                GdiFlush();
            }
            const int pw = static_cast<int>(pr.right - pr.left);
            const int ph = static_cast<int>(pr.bottom - pr.top);
            previewView_.renderToDc(dc, pr.left, pr.top, pw, ph, needOpaqueAlpha);
            makeClippedOpaque(pr);
            blittedAny = true;
        }
    }
    if (settings_.viewMode != ViewMode::Preview && editor_ && IsWindow(editor_)) {
        const RECT er = paneRectInClient(editor_, lastEditorRect_);
        if (er.right > er.left && er.bottom > er.top && rectsIntersect(dirty, er)) {
            if (!blittedAny) {
                GdiFlush();
            }
            captureChildIntoDc(editor_, dc, dc, er, palette_.cardBg);
            makeClippedOpaque(er);
            blittedAny = true;
        }
    }
    if (blittedAny) {
        GdiFlush();
    }
}

void Application::layoutWorkspacePanes(bool invalidateOnlyWorkspace) {
    if (!window_ || settingsPageVisible_) return;
    const int dpi = px::windowDpi(window_);
    const int workW = std::max(140, workRight_ - workLeft_);
    const int cardH = std::max(100, bodyBottom_ - cardsTop_);
    const int hdrH = px::dpiScale(kCardHeaderH, dpi);
    const int insetX = px::dpiScale(apple::kCardHeaderPadDp, dpi);
    const int midInsetX = px::dpiScale(6, dpi);
    const int insetBottom = px::dpiScale(10, dpi);
    const RECT oldDividerRect = splitDividerRect_;

    workspaceCardRect_ = RECT{workLeft_, cardsTop_, workRight_, cardsTop_ + cardH};
    editorCardRect_ = RECT{0, 0, 0, 0};
    previewCardRect_ = RECT{0, 0, 0, 0};
    splitDividerRect_ = RECT{0, 0, 0, 0};
    splitHandleRect_ = RECT{0, 0, 0, 0};

    const bool previewOnLeft = (settings_.previewPosition == PreviewPosition::Left);

    if (settings_.viewMode == ViewMode::Split) {
        const int dividerW = std::max(1, px::dpiScale(1, dpi));
        const int avail = std::max(120, workW - dividerW);
        const int minPane = std::min(px::dpiScale(200, dpi), std::max(px::dpiScale(110, dpi), avail / 3));
        const int maxPane = std::max(minPane, avail - minPane);
        const double leftPaneRatio = computeLeftPaneRatio(
            settings_.previewPosition, splitRatio_, settings_.limitLineWidth);
        const int leftW = std::clamp(static_cast<int>(std::lround(avail * leftPaneRatio)), minPane, maxPane);
        const int splitX = workLeft_ + leftW;
        const RECT leftPaneRect{workLeft_, cardsTop_, splitX, cardsTop_ + cardH};
        const RECT rightPaneRect{splitX + dividerW, cardsTop_, workRight_, cardsTop_ + cardH};
        if (previewOnLeft) {
            previewCardRect_ = leftPaneRect;
            editorCardRect_ = rightPaneRect;
        } else {
            editorCardRect_ = leftPaneRect;
            previewCardRect_ = rightPaneRect;
        }
        splitDividerRect_ = RECT{splitX, cardsTop_ + 1, splitX + dividerW, cardsTop_ + cardH - 1};
        if (!settings_.limitLineWidth) {
            const int hitHalf = px::dpiScale(5, dpi);
            splitHandleRect_ = RECT{splitX - hitHalf, cardsTop_, splitX + dividerW + hitHalf, cardsTop_ + cardH};
        }
    } else if (settings_.viewMode == ViewMode::Editor) {
        editorCardRect_ = workspaceCardRect_;
    } else {
        previewCardRect_ = workspaceCardRect_;
    }

    layoutSyntaxBar(dpi);

    const bool showEditor = settings_.viewMode != ViewMode::Preview && editor_ != nullptr;
    const bool showPreview = settings_.viewMode != ViewMode::Editor && preview_ != nullptr;
    const bool isSplit = settings_.viewMode == ViewMode::Split;
    const bool splitDraggable = isSplit && !settings_.limitLineWidth;
    const int scrollGutterW = px::dpiScale(12, dpi);
    const int scrollOuterInset = std::max(1, px::dpiScale(1, dpi));
    const int splitHitHalf = px::dpiScale(5, dpi);
    const RECT oldEditorTrack = editorScroll_.trackRect;
    const RECT oldPreviewTrack = previewScroll_.trackRect;
    const float oldEditorAlpha = editorScroll_.alpha;
    const float oldPreviewAlpha = previewScroll_.alpha;
    editorScroll_.trackRect = RECT{0, 0, 0, 0};
    previewScroll_.trackRect = RECT{0, 0, 0, 0};

    RECT nextEditorRect{};
    RECT nextPreviewRect{};
    bool moveEditor = false;
    bool movePreview = false;

    auto childNeedsMove = [&](HWND child, const RECT& target, const RECT& cached) -> bool {
        if (!child || !IsWindow(child)) return false;
        if (!rectEqual(target, cached)) return true;
        RECT cur{};
        if (!GetWindowRect(child, &cur)) return true;
        MapWindowPoints(HWND_DESKTOP, window_, reinterpret_cast<POINT*>(&cur), 2);
        return !rectEqual(target, cur);
    };

    const float cardR = px::dpiScaleF(apple::kWorkspaceCardRadiusDp, dpi);
    const int cornerScrollBottomInset = std::max(px::dpiScale(8, dpi),
        static_cast<int>(std::ceil(cardR * (1.0f + apple::kCornerSmoothing))) + 2);
    if (showEditor) {
        const bool editorAtLeft = !isSplit || !previewOnLeft;
        const bool editorAtRight = !isSplit || previewOnLeft;
        const int leftPad = editorAtLeft ? insetX : midInsetX;
        const PaneScrollGutterLayout edGutter = computePaneScrollGutter(
            editorCardRect_.right, scrollGutterW, scrollOuterInset, splitHitHalf,
            isSplit && !editorAtRight, splitDraggable);
        const int rightPad = edGutter.contentRightPad;
        const int ex = editorCardRect_.left + leftPad;
        const int ey = editorCardRect_.top + hdrH + px::dpiScale(4, dpi);
        const int ew = std::max(40, static_cast<int>(editorCardRect_.right - rightPad) - ex);
        const int eh = std::max(40, static_cast<int>(editorCardRect_.bottom - editorCardRect_.top) - hdrH - insetBottom - px::dpiScale(4, dpi));
        nextEditorRect = RECT{ex, ey, ex + ew, ey + eh};
        moveEditor = childNeedsMove(editor_, nextEditorRect, lastEditorRect_);
        const int edTrackBottomInset = editorAtRight ? cornerScrollBottomInset : px::dpiScale(8, dpi);
        editorScroll_.trackRect = RECT{
            edGutter.trackLeft,
            editorCardRect_.top + hdrH + px::dpiScale(6, dpi),
            edGutter.trackRight,
            std::max(static_cast<int>(editorCardRect_.top + hdrH + px::dpiScale(20, dpi)),
                     static_cast<int>(editorCardRect_.bottom - edTrackBottomInset))
        };
    }
    if (showPreview) {
        const bool previewAtLeft = !isSplit || previewOnLeft;
        const bool previewAtRight = !isSplit || !previewOnLeft;
        const int leftPad = previewAtLeft ? insetX : midInsetX;
        const PaneScrollGutterLayout pvGutter = computePaneScrollGutter(
            previewCardRect_.right, scrollGutterW, scrollOuterInset, splitHitHalf,
            isSplit && !previewAtRight, splitDraggable);
        const int rightPad = pvGutter.contentRightPad;
        const int padTop = px::dpiScale(8, dpi);
        const int px0 = previewCardRect_.left + leftPad;
        const int py0 = previewCardRect_.top + hdrH + padTop;
        const int pw = std::max(40, static_cast<int>(previewCardRect_.right - rightPad) - px0);
        const int ph = std::max(40, static_cast<int>(previewCardRect_.bottom - insetBottom) - py0);
        nextPreviewRect = RECT{px0, py0, px0 + pw, py0 + ph};
        movePreview = childNeedsMove(preview_, nextPreviewRect, lastPreviewRect_);
        const int pvTrackBottomInset = previewAtRight ? cornerScrollBottomInset : px::dpiScale(8, dpi);
        previewScroll_.trackRect = RECT{
            pvGutter.trackLeft,
            previewCardRect_.top + hdrH + px::dpiScale(6, dpi),
            pvGutter.trackRight,
            std::max(static_cast<int>(previewCardRect_.top + hdrH + px::dpiScale(20, dpi)),
                     static_cast<int>(previewCardRect_.bottom - pvTrackBottomInset))
        };
    }

    if (moveEditor || movePreview) {
        const bool prevSyncing = syncingScroll_;
        syncingScroll_ = true;
        const bool suppressChildRedraw = paneRevealPending_ || splitDragCompositing_ ||
            inVsyncStep_ || draggingSplit_ || inSizeMove_;
        const UINT moveFlags = SWP_NOZORDER | SWP_NOACTIVATE |
            (suppressChildRedraw ? SWP_NOREDRAW : SWP_NOCOPYBITS);
        bool movedBatch = false;
        HDWP dwp = BeginDeferWindowPos((moveEditor ? 1 : 0) + (movePreview ? 1 : 0));
        if (dwp) {
            if (moveEditor) {
                dwp = DeferWindowPos(dwp, editor_, nullptr, nextEditorRect.left, nextEditorRect.top,
                    nextEditorRect.right - nextEditorRect.left, nextEditorRect.bottom - nextEditorRect.top,
                    moveFlags);
            }
            if (movePreview && dwp) {
                dwp = DeferWindowPos(dwp, preview_, nullptr, nextPreviewRect.left, nextPreviewRect.top,
                    nextPreviewRect.right - nextPreviewRect.left, nextPreviewRect.bottom - nextPreviewRect.top,
                    moveFlags);
            }
            if (dwp && EndDeferWindowPos(dwp)) {
                movedBatch = true;
            }
        }
        if (movedBatch) {
            if (moveEditor) lastEditorRect_ = nextEditorRect;
            if (movePreview) lastPreviewRect_ = nextPreviewRect;
        } else {
            if (moveEditor && SetWindowPos(editor_, nullptr, nextEditorRect.left, nextEditorRect.top,
                    nextEditorRect.right - nextEditorRect.left, nextEditorRect.bottom - nextEditorRect.top,
                    moveFlags)) {
                lastEditorRect_ = nextEditorRect;
            }
            if (movePreview && SetWindowPos(preview_, nullptr, nextPreviewRect.left, nextPreviewRect.top,
                    nextPreviewRect.right - nextPreviewRect.left, nextPreviewRect.bottom - nextPreviewRect.top,
                    moveFlags)) {
                lastPreviewRect_ = nextPreviewRect;
            }
        }
        if (suppressChildRedraw && !splitDragCompositing_ && !paneRevealPending_) {
            if (movePreview && preview_ && IsWindow(preview_)) {
                InvalidateRect(preview_, nullptr, FALSE);
            }
            if (moveEditor && editor_ && IsWindow(editor_)) {
                InvalidateRect(editor_, nullptr, FALSE);
            }
        }
        syncingScroll_ = prevSyncing;
    }

    if (showEditor) {
        updateEditorMargins();
    }
    updateWorkspaceScrollbars(false);
    if (oldEditorAlpha > 0.005f && !rectEqual(oldEditorTrack, editorScroll_.trackRect) &&
        oldEditorTrack.right > oldEditorTrack.left && oldEditorTrack.bottom > oldEditorTrack.top) {
        RECT dirtyOld = oldEditorTrack;
        InflateRect(&dirtyOld, 2, 2);
        InvalidateRect(window_, &dirtyOld, FALSE);
    }
    if (oldPreviewAlpha > 0.005f && !rectEqual(oldPreviewTrack, previewScroll_.trackRect) &&
        oldPreviewTrack.right > oldPreviewTrack.left && oldPreviewTrack.bottom > oldPreviewTrack.top) {
        RECT dirtyOld = oldPreviewTrack;
        InflateRect(&dirtyOld, 2, 2);
        InvalidateRect(window_, &dirtyOld, FALSE);
    }

    const bool hideChildrenForTransition = pageAnimActive_ || capturingPageSnap_ || splitDragCompositing_;
    const bool visibleEditor = showEditor && !hideChildrenForTransition;
    const bool visiblePreview = showPreview && !hideChildrenForTransition;
    if (!deferChildHideForTransition_) {
        auto setPaneVisible = [this](HWND pane, bool wanted) {
            if (!pane || !IsWindow(pane)) return;
            const bool hasVisibleStyle = (GetWindowLongPtrW(pane, GWL_STYLE) & WS_VISIBLE) != 0;
            if (hasVisibleStyle != wanted) {
                if (paneRevealPending_ || splitDragCompositing_) {
                    SetWindowPos(pane, nullptr, 0, 0, 0, 0,
                        (wanted ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) |
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
                } else {
                    ShowWindow(pane, wanted ? SW_SHOWNA : SW_HIDE);
                    if (wanted) {
                        InvalidateRect(pane, nullptr, FALSE);
                    }
                }
            }
        };
        setPaneVisible(editor_, visibleEditor);
        setPaneVisible(preview_, visiblePreview);
        setPaneVisible(settingsPage_, false);
    }

    if (invalidateOnlyWorkspace) {
        const bool splitMoved = !rectEqual(oldDividerRect, splitDividerRect_);
        if (!moveEditor && !movePreview && !splitMoved) {
            return;
        }
        if (splitDragCompositing_) {
            if (splitOverlayActive_) {
                splitOverlayDirty_ = true;
                if (!inVsyncStep_ && window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
                    RECT cli{};
                    if (GetClientRect(window_, &cli) && cli.right > 0 && cli.bottom > 0) {
                        splitOverlayDirty_ = false;
                        if (!renderAndPresentSplitDragOverlay(cli)) {
                            bool needMainUpdate = false;
                            fallbackSplitOverlayToGdi(needMainUpdate);
                            if (needMainUpdate) {
                                UpdateWindow(window_);
                            }
                        }
                    }
                }
            } else {
                InvalidateRect(window_, &workspaceCardRect_, FALSE);
                if (!inVsyncStep_) {
                    UpdateWindow(window_);
                }
            }
        } else if (oldDividerRect.right > oldDividerRect.left && splitDividerRect_.right > splitDividerRect_.left) {
            const int margin = px::dpiScale(20, dpi);
            RECT seam{
                std::max(workLeft_, static_cast<int>(std::min(oldDividerRect.left, splitDividerRect_.left)) - margin),
                cardsTop_,
                std::min(workRight_, static_cast<int>(std::max(oldDividerRect.right, splitDividerRect_.right)) + margin),
                bodyBottom_
            };
            RECT hdrStrip{workLeft_, cardsTop_, workRight_, cardsTop_ + hdrH + px::dpiScale(6, dpi)};
            InvalidateRect(window_, &seam, FALSE);
            InvalidateRect(window_, &hdrStrip, FALSE);
            if (!inVsyncStep_) {
                if (showPreview && preview_) {
                    RedrawWindow(preview_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                }
                if (showEditor && editor_) {
                    RedrawWindow(editor_, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_UPDATENOW);
                }
                UpdateWindow(window_);
            }
        } else {
            RECT ws{workLeft_, cardsTop_, workRight_, bodyBottom_};
            InvalidateRect(window_, &ws, FALSE);
        }
    }
}

// ----------------------------------------------------------------------------
// [SECTION:MAIN_PAINT_AND_CHROME] Main frame, browser tabs, caption buttons, cards, and scrollbars
// ----------------------------------------------------------------------------

int Application::toastTopClientY(int dpi) const {
    int anchorBottom = bodyBottom_ - px::dpiScale(18, dpi);
    if (settings_.railPosition == RailPosition::Bottom && railExpandedRect_.bottom > railExpandedRect_.top) {
        const int expandedTopClient = railOverlayClientPos_.y + static_cast<int>(railExpandedRect_.top);
        anchorBottom = std::min(anchorBottom, expandedTopClient - px::dpiScale(10, dpi));
    }
    return std::max(cardsTop_ + px::dpiScale(8, dpi), anchorBottom - toastH_);
}

void Application::repositionToast(bool updateSizeAndRegion) {
    if (!toastVisible_ || !toast_ || !window_ || IsIconic(window_)) return;
    RECT rc{};
    GetClientRect(window_, &rc);
    const int dpi = px::windowDpi(window_);
    const int workW = std::max(160, workRight_ - workLeft_);

    if (updateSizeAndRegion || toastW_ <= 0 || toastH_ <= 0) {
        HDC tdc = GetDC(window_);
        const int msgW = tdc ? px::measureTextWidth(tdc, toastMessage_, uiSmallFont_) : px::dpiScale(140, dpi);
        if (tdc) ReleaseDC(window_, tdc);
        toastW_ = std::max(px::dpiScale(120, dpi), std::min(workW - px::dpiScale(24, dpi), msgW + px::dpiScale(64, dpi)));
        toastH_ = px::dpiScale(40, dpi);
        POINT pt{workLeft_ + (workW - toastW_) / 2, toastTopClientY(dpi)};
        ClientToScreen(window_, &pt);
        SetWindowPos(toast_, HWND_TOP, pt.x, pt.y, toastW_, toastH_, SWP_NOACTIVATE);
        if (!toastUsesDwmRound_) {
            const int diam = px::dpiScale(static_cast<int>(apple::kWin11DwmRadiusDp * 2.0f), dpi);
            HRGN rgn = CreateRoundRectRgn(0, 0, toastW_ + 1, toastH_ + 1, diam, diam);
            if (rgn && SetWindowRgn(toast_, rgn, TRUE) == 0) {
                DeleteObject(rgn);
            }
        }
    } else {
        moveToastOnly();
    }
}

void Application::moveToastOnly() {
    if (!toastVisible_ || !toast_ || !window_ || IsIconic(window_) || toastW_ <= 0 || toastH_ <= 0) return;
    const int dpi = px::windowDpi(window_);
    const int workW = std::max(160, workRight_ - workLeft_);
    POINT pt{workLeft_ + (workW - toastW_) / 2, toastTopClientY(dpi)};
    ClientToScreen(window_, &pt);
    SetWindowPos(toast_, nullptr, pt.x, pt.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

RECT Application::windowControlHitRect(UINT id) const {
    RECT r{};
    if (id == ID_WIN_MIN) r = winMinRect_;
    else if (id == ID_WIN_MAX) r = winMaxRect_;
    else if (id == ID_WIN_CLOSE) r = winCloseRect_;
    else return RECT{0, 0, 0, 0};

    if (r.right <= r.left || r.bottom <= r.top) return RECT{0, 0, 0, 0};
    if (window_ && IsZoomed(window_)) {
        r.top = 0;
        r.bottom = std::max(r.bottom, topBarRect_.bottom);
        if (id == ID_WIN_CLOSE) {
            r.right = std::max(r.right, topBarRect_.right);
        }
    }
    return r;
}

void Application::showWindowControlMenu(int screenX, int screenY) {
    if (!window_) return;
    const bool zoomed = IsZoomed(window_) != FALSE;
    const std::wstring maxLbl = zoomed
        ? tr(L"\u8FD8\u539F", L"Restore")
        : tr(L"\u6700\u5927\u5316", L"Maximize");
    const std::wstring minLbl = tr(L"\u6700\u5C0F\u5316", L"Minimize");
    const std::wstring closeLbl = tr(L"\u5173\u95ED", L"Close");
    const std::vector<PixelMenuItem> items = {
        {ID_WIN_MAX, maxLbl, {}, true, zoomed ? px::Icon::Restore : px::Icon::Maximize},
        {ID_WIN_MIN, minLbl, {}, true, px::Icon::Minimize},
        {0, {}, {}, false, px::Icon::None},
        {ID_WIN_CLOSE, closeLbl, L"Alt+F4", true, px::Icon::Close},
    };
    const UINT cmd = showPixelMenu(window_, instance_, palette_, screenX, screenY, items);
    if (cmd != 0) handleCommand(cmd);
}

int Application::hitTestMainId(int x, int y) const {
    if (ptIn(windowControlHitRect(ID_WIN_CLOSE), x, y)) return ID_WIN_CLOSE;
    if (ptIn(windowControlHitRect(ID_WIN_MAX), x, y)) return ID_WIN_MAX;
    if (ptIn(windowControlHitRect(ID_WIN_MIN), x, y)) return ID_WIN_MIN;

    if (!settingsPageVisible_ && !pageAnimActive_ && ptIn(syntaxHeaderRect_, x, y)) {
        if (ptIn(syntaxToggleRect_, x, y)) return ID_SYNTAX_TOGGLE;
        if (syntaxBarExpanded_ && syntaxBarAnimPos_ > 0.5) {
            if (syntaxOverflowRect_.right > syntaxOverflowRect_.left && ptIn(syntaxOverflowRect_, x, y)) {
                return ID_SYNTAX_OVERFLOW;
            }
            for (const auto& item : syntaxHitItems_) {
                if (ptIn(item.rect, x, y)) return static_cast<int>(item.id);
            }
        }
    }

    for (const auto& item : hitItems_) {
        if (item.group == 2) continue;
        if (ptIn(item.rect, x, y)) return static_cast<int>(item.id);
    }
    return 0;
}

RECT Application::rectForMainId(int id) const {
    if (id == 0) return RECT{0, 0, 0, 0};
    if (id == static_cast<int>(ID_SYNTAX_TOGGLE)) return syntaxToggleRect_;
    if (id == static_cast<int>(ID_SYNTAX_OVERFLOW)) return syntaxOverflowRect_;
    for (const auto& item : syntaxHitItems_) {
        if (static_cast<int>(item.id) == id) return item.rect;
    }
    for (const auto& item : hitItems_) {
        if (static_cast<int>(item.id) == id) return item.rect;
    }
    return RECT{0, 0, 0, 0};
}

void Application::invalidateMainItem(int id) {
    if (!window_ || id == 0) return;
    if (id == static_cast<int>(ID_SYNTAX_TOGGLE) ||
        id == static_cast<int>(ID_SYNTAX_OVERFLOW) ||
        (id >= static_cast<int>(ID_FORMAT_H1) && id <= static_cast<int>(ID_FORMAT_HR))) {
        invalidateSyntaxHeader();
        return;
    }
    RECT r = rectForMainId(id);
    if (r.right > r.left && r.bottom > r.top) {
        InflateRect(&r, 4, 4);
        InvalidateRect(window_, &r, FALSE);
    }
}

void Application::invalidateSplitHandle() {
    if (!window_) return;
    RECT r = (splitHandleRect_.right > splitHandleRect_.left) ? splitHandleRect_ : splitDividerRect_;
    if (r.right > r.left) {
        InflateRect(&r, 3, 2);
        InvalidateRect(window_, &r, FALSE);
    }
}

void Application::paintMain(HDC dc, const RECT& client, const RECT& dirty) {
    const int dpi = px::windowDpi(window_);
    paintWindowBackdrop(dc, dirty);

    bool paintedTransition = false;
    if (pageAnimActive_) {
        if (pageSnapClientW_ == client.right && pageSnapClientH_ == client.bottom) {
            if (rectsIntersect(dirty, pageSnapRect_)) {
                paintPageTransition(dc, client, dirty);
            }
            paintedTransition = true;
        } else {
            stopPageAnimation(true, true);
        }
    }
    if (!paintedTransition && !settingsPageVisible_) {
        RECT ws{workLeft_ - 2, cardsTop_ - 2, workRight_ + 2, bodyBottom_ + 3};
        if (rectsIntersect(dirty, ws)) {
            paintWorkspaceCards(dc, dpi, dirty);
        }
    }

    RECT topBarPaintRect = topBarRect_;
    topBarPaintRect.bottom += 3;
    if (!paintedTransition && !settingsPageVisible_ && rectsIntersect(dirty, topBarPaintRect)) {
        paintTopBar(dc, dpi);
    }
    if (rectsIntersect(dirty, topBarRect_)) {
        paintWindowControls(dc, dpi);
    }
}

void Application::paintSingleTab(HDC dc, int index, const RECT& rect, const RECT& closeRect,
    bool isActive, bool isDragged, int dpi, float openProgress) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return;
    const TabState& tab = tabs_[static_cast<size_t>(index)];
    const int w = static_cast<int>(rect.right - rect.left);
    const int h = static_cast<int>(rect.bottom - rect.top);
    if (w <= 2 || h <= 4) return;

    const float p = std::clamp(openProgress, 0.0f, 1.0f);
    const bool animating = (p < 0.999f);
    const float bgFade = animating ? std::clamp(p * 2.2f, 0.0f, 1.0f) : 1.0f;
    const BYTE bgAlpha = static_cast<BYTE>(std::lround(bgFade * 255.0f));
    const float rawContentT = animating ? std::clamp((p - 0.14f) / 0.86f, 0.0f, 1.0f) : 1.0f;
    const float contentT = rawContentT * rawContentT * (3.0f - 2.0f * rawContentT);
    const BYTE contentAlpha = static_cast<BYTE>(std::lround(contentT * 255.0f));

    const bool tabHovered = !draggingTab_ && !animating && hoveredTabHit_.tabIndex == index &&
        (hoveredTabHit_.part == TabHitPart::TabBody || hoveredTabHit_.part == TabHitPart::TabClose);
    const bool tabPressed = !animating && pressedTabHit_.tabIndex == index && pressedTabHit_.part == TabHitPart::TabBody;
    const bool closeHovered = !draggingTab_ && !animating && hoveredTabHit_.tabIndex == index &&
        hoveredTabHit_.part == TabHitPart::TabClose;
    const bool closePressed = !animating && pressedTabHit_.tabIndex == index && pressedTabHit_.part == TabHitPart::TabClose;

    const float topR = px::dpiScaleF(apple::kTabRadiusDp, dpi);
    const float footR = px::dpiScaleF(apple::kTabFootRadiusDp, dpi);
    const int tabInsetPad = px::dpiScale(apple::kTabInsetPadDp, dpi);
    const int closePad = px::dpiScale(apple::kTabClosePadDp, dpi);
    const float pillR = apple::concentricRadius(topR, static_cast<float>(tabInsetPad),
        px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));
    const float closeR = apple::concentricRadius(topR, static_cast<float>(closePad),
        px::dpiScaleF(apple::kMinControlRadiusDp, dpi));

    const int tabInsetV = topBarTabInsetVPx(dpi);

    const COLORREF activeBg = palette_.tabActiveBg;
    if (isActive) {
        const float footWidthGate = std::clamp(
            (static_cast<float>(w) - topR) / std::max(1.0f, topR * 2.0f), 0.0f, 1.0f);
        const float effFootR = footR * footWidthGate;
        const float effFootReach = effFootR * (1.0f + apple::kCornerSmoothing);
        const float cardFlatInset = px::dpiScaleF(
            apple::kWorkspaceCardRadiusDp * (1.0f + apple::kCornerSmoothing), dpi);
        const bool canBridgeWorkspace = !settingsPageVisible_ && (!pageAnimActive_ || capturingPageSnap_) &&
            workspaceCardRect_.right > workspaceCardRect_.left &&
            static_cast<float>(rect.left) - effFootReach >= static_cast<float>(workspaceCardRect_.left) + cardFlatInset - 1.0f &&
            static_cast<float>(rect.right) + effFootReach <= static_cast<float>(workspaceCardRect_.right) - cardFlatInset + 1.0f;
        const float bridgePx = (canBridgeWorkspace && bgAlpha >= 245) ? 2.0f : 0.0f;

        COLORREF rimCol = palette_.outlineVariant;
        BYTE rimAlpha = 0;
        if (isDragged) {
            rimCol = palette_.primary;
            rimAlpha = 220;
        } else if (acrylicBackdrop_) {
            rimCol = palette_.dark
                ? blendColor(palette_.outlineVariant, RGB(255, 255, 255), 0.14f)
                : palette_.outlineVariant;
            rimAlpha = 96;
        } else {
            rimAlpha = palette_.dark ? 72 : 90;
        }
        px::drawBrowserTab(dc, rect, topR, effFootR, activeBg, rimCol, rimAlpha, 1.0f, bridgePx, bgAlpha);
    } else if (tabPressed || tabHovered) {
        RECT pillRect{rect.left, rect.top + tabInsetV, rect.right, rect.bottom - tabInsetV};
        if (pillRect.right > pillRect.left + 4 && pillRect.bottom > pillRect.top + 4) {
            if (acrylicBackdrop_) {
                px::fillRoundRectAlpha(dc, pillRect, pillR, palette_.onSurface,
                    tabPressed ? (palette_.dark ? 34 : 26) : (palette_.dark ? 20 : 14));
            } else {
                px::fillRoundRect(dc, pillRect, pillR,
                    blendColor(palette_.canvasBg, palette_.onSurface, tabPressed ? 0.11f : 0.065f));
            }
        }
    }

    if (contentAlpha == 0) return;

    const int innerPadClip = px::dpiScale(2, dpi);
    if (rect.right - rect.left <= innerPadClip * 2) return;
    px::ScopedClip tabInnerClip(dc, RECT{rect.left + innerPadClip, rect.top, rect.right - innerPadClip, rect.bottom});

    const int slideX = animating ? -static_cast<int>(std::lround((1.0f - contentT) * px::dpiScaleF(8.0f, dpi))) : 0;
    const COLORREF inactiveFg = acrylicBackdrop_
        ? blendColor(palette_.onSurfaceVariant, palette_.onSurface, 0.32f)
        : palette_.onSurfaceVariant;
    const int leftPad = px::dpiScale(12, dpi);
    int iconSz = std::min(px::dpiScale(14, dpi), std::max(1, h - 2));
    if (((h - iconSz) & 1) != 0) {
        if (iconSz + 1 <= h) ++iconSz;
        else if (iconSz > 1) --iconSz;
    }
    const int iconTop = rect.top + (h - iconSz) / 2;
    const int minIconShowW = animating ? px::dpiScale(28, dpi) : px::dpiScale(72, dpi);
    int textLeft = rect.left + leftPad + slideX;
    if (w >= minIconShowW) {
        RECT docIr{rect.left + leftPad + slideX, iconTop,
            rect.left + leftPad + slideX + iconSz, iconTop + iconSz};
        const COLORREF iconCol = isActive
            ? palette_.primary
            : (tabHovered ? palette_.onSurface : inactiveFg);
        px::drawIcon(dc, docIr, px::Icon::Document, iconCol, 1.75f, contentAlpha);
        textLeft = docIr.right + px::dpiScale(7, dpi);
    }

    const bool hasCloseSlot = (closeRect.right > closeRect.left);
    const int textRight = animating
        ? std::max(static_cast<int>(rect.right) - px::dpiScale(8, dpi), textLeft + px::dpiScale(180, dpi))
        : (hasCloseSlot
            ? static_cast<int>(closeRect.left) - px::dpiScale(4, dpi)
            : static_cast<int>(rect.right) - px::dpiScale(8, dpi));

    if (textRight > textLeft) {
        const std::wstring& label = tab.cachedLabel.empty() ? tabDisplayName(index) : tab.cachedLabel;
        const COLORREF textCol = isActive
            ? palette_.onSurface
            : (tabHovered ? palette_.onSurface : inactiveFg);
        RECT nameRect{textLeft, rect.top, textRight, rect.bottom};
        const UINT textFmt = DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | (animating ? 0u : DT_END_ELLIPSIS);
        px::drawTextAlpha(dc, nameRect, label, textCol, contentAlpha, isActive ? uiSmallBoldFont_ : uiSmallFont_, textFmt);
    }

    if (hasCloseSlot) {
        const bool showDirtyDot = tab.dirty && !closeHovered && !closePressed;
        const bool showCloseBtn = closeHovered || closePressed || (!tab.dirty && (isActive || tabHovered));
        const float ccx = (closeRect.left + closeRect.right) * 0.5f;
        const float ccy = (closeRect.top + closeRect.bottom) * 0.5f;

        if (showDirtyDot) {
            const float dotR = px::dpiScaleF(3.5f, dpi);
            px::fillCircleAlpha(dc, ccx, ccy, dotR, palette_.primary, contentAlpha);
        } else if (showCloseBtn) {
            if (closeHovered || closePressed) {
                if (acrylicBackdrop_ && !isActive) {
                    px::fillRoundRectAlpha(dc, closeRect, closeR, palette_.onSurface, closePressed ? 42 : 24);
                } else {
                    const COLORREF baseBg = isActive ? activeBg : palette_.canvasBg;
                    px::fillRoundRect(dc, closeRect, closeR,
                        blendColor(baseBg, palette_.onSurface, closePressed ? 0.16f : 0.09f));
                }
            }
            const RECT xRect = centeredSquareRect(closeRect, px::dpiScale(11, dpi));
            const COLORREF xCol = (closeHovered || closePressed)
                ? palette_.onSurface
                : inactiveFg;
            px::drawIcon(dc, xRect, px::Icon::Close, xCol, 1.8f, contentAlpha);
        }
    }
}

void Application::paintClosingTab(HDC dc, const ClosingTabAnim& anim, int dpi) {
    const RECT& rect = anim.rect;
    const int w = static_cast<int>(rect.right - rect.left);
    const int h = static_cast<int>(rect.bottom - rect.top);
    if (w <= 2 || h <= 4) return;

    const float p = std::clamp(static_cast<float>(anim.animScale), 0.0f, 1.0f);
    if (p <= 0.01f) return;
    const float fade = p * p * (3.0f - 2.0f * p);
    const BYTE contentAlpha = static_cast<BYTE>(std::lround(fade * (anim.wasActive ? 225.0f : 190.0f)));

    const float topR = px::dpiScaleF(apple::kTabRadiusDp, dpi);
    const int tabInsetPad = px::dpiScale(apple::kTabInsetPadDp, dpi);
    const float pillR = apple::concentricRadius(topR, static_cast<float>(tabInsetPad),
        px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));

    const int tabInsetV = topBarTabInsetVPx(dpi);

    if (anim.wasActive) {
        RECT pillRect{rect.left, rect.top + tabInsetV, rect.right, rect.bottom - tabInsetV};
        if (pillRect.right > pillRect.left + 4 && pillRect.bottom > pillRect.top + 4) {
            const BYTE bgA = static_cast<BYTE>(std::lround(fade * (palette_.dark ? 165.0f : 190.0f)));
            px::fillRoundRectAlpha(dc, pillRect, pillR, palette_.tabActiveBg, bgA);
        }
    }

    if (contentAlpha == 0) return;
    const int innerPadClip = px::dpiScale(2, dpi);
    if (rect.right - rect.left <= innerPadClip * 2) return;
    px::ScopedClip clip(dc, RECT{rect.left + innerPadClip, rect.top, rect.right - innerPadClip, rect.bottom});

    const COLORREF fg = anim.wasActive
        ? palette_.onSurface
        : (acrylicBackdrop_ ? blendColor(palette_.onSurfaceVariant, palette_.onSurface, 0.32f) : palette_.onSurfaceVariant);
    const int leftPad = px::dpiScale(12, dpi);
    int iconSz = std::min(px::dpiScale(14, dpi), std::max(1, h - 2));
    if (((h - iconSz) & 1) != 0) {
        if (iconSz + 1 <= h) ++iconSz;
        else if (iconSz > 1) --iconSz;
    }
    const int iconTop = rect.top + (h - iconSz) / 2;
    int textLeft = rect.left + leftPad;
    if (w >= px::dpiScale(24, dpi)) {
        RECT docIr{rect.left + leftPad, iconTop, rect.left + leftPad + iconSz, iconTop + iconSz};
        px::drawIcon(dc, docIr, px::Icon::Document, anim.wasActive ? palette_.primary : fg, 1.75f, contentAlpha);
        textLeft = docIr.right + px::dpiScale(7, dpi);
    }
    const int refRight = rect.left + std::max(w, static_cast<int>(std::lround(anim.startWidth))) - px::dpiScale(12, dpi);
    if (refRight > textLeft && !anim.label.empty()) {
        RECT nameRect{textLeft, rect.top, refRight, rect.bottom};
        px::drawTextAlpha(dc, nameRect, anim.label, fg, contentAlpha,
            anim.wasActive ? uiSmallBoldFont_ : uiSmallFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }
}

void Application::paintTopTabStrip(HDC dc, int dpi) {
    const COLORREF stripFgMuted = acrylicBackdrop_
        ? blendColor(palette_.onSurfaceVariant, palette_.onSurface, 0.35f)
        : palette_.onSurfaceVariant;

    const float topTabR = px::dpiScaleF(apple::kTabRadiusDp, dpi);
    const int tabInsetPad = px::dpiScale(apple::kTabInsetPadDp, dpi);
    const float barControlR = apple::concentricRadius(topTabR, static_cast<float>(tabInsetPad),
        px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));

    auto drawTabControlBtn = [&](const RECT& r, TabHitPart part, px::Icon icon, bool enabled, bool restingSurface = false) {
        if (r.right <= r.left || r.bottom <= r.top) return;
        const bool hov = enabled && hoveredTabHit_.part == part;
        const bool pre = enabled && pressedTabHit_.part == part;
        if (hov || pre || restingSurface) {
            if (acrylicBackdrop_) {
                const BYTE bgAlpha = pre
                    ? static_cast<BYTE>(palette_.dark ? 42 : 34)
                    : (hov ? static_cast<BYTE>(palette_.dark ? 30 : 22)
                           : static_cast<BYTE>(palette_.dark ? 18 : 14));
                px::fillRoundRectAlpha(dc, r, barControlR, palette_.onSurface, bgAlpha);
            } else {
                px::fillRoundRect(dc, r, barControlR,
                    blendColor(palette_.canvasBg, palette_.onSurface, pre ? 0.14f : (hov ? 0.09f : 0.05f)));
            }
        }
        const COLORREF fg = enabled
            ? ((hov || pre) ? palette_.onSurface : stripFgMuted)
            : (acrylicBackdrop_ ? palette_.onSurfaceVariant : blendColor(palette_.canvasBg, palette_.onSurfaceVariant, 0.40f));
        const BYTE fgAlpha = enabled ? static_cast<BYTE>(255) : static_cast<BYTE>(acrylicBackdrop_ ? 105 : 255);
        px::drawIcon(dc, centeredSquareRect(r, px::dpiScale(15, dpi)), icon, fg, 1.8f, fgAlpha);
    };

    const RECT& vp = tabBarLayout_.viewportRect;
    if (vp.right > vp.left && vp.bottom > vp.top && (!tabBarLayout_.tabs.empty() || !closingTabs_.empty())) {
        const float footR = px::dpiScaleF(apple::kTabFootRadiusDp, dpi);
        const int footPad = static_cast<int>(std::ceil(footR * (1.0f + apple::kCornerSmoothing))) + 2;
        int clipLeft = static_cast<int>(vp.left) - footPad;
        int clipRight = static_cast<int>(vp.right) + footPad;
        if (tabBarLayout_.scrollLeftRect.right > tabBarLayout_.scrollLeftRect.left) {
            clipLeft = std::max(clipLeft, static_cast<int>(tabBarLayout_.scrollLeftRect.right) + 1);
        } else {
            clipLeft = std::max(clipLeft, static_cast<int>(tabBarBounds_.left));
        }
        if (tabBarLayout_.scrollRightRect.right > tabBarLayout_.scrollRightRect.left) {
            clipRight = std::min(clipRight, static_cast<int>(tabBarLayout_.scrollRightRect.left) - 1);
        } else {
            clipRight = std::min(clipRight, static_cast<int>(tabBarBounds_.right));
        }
        const RECT clipRc{clipLeft, vp.top - px::dpiScale(2, dpi), clipRight, vp.bottom + 4};
        px::ScopedClip tabViewportClip(dc, clipRc);

        const int tabCount = static_cast<int>(tabBarLayout_.tabs.size());
        const int draggedIdx = (draggingTab_ && dragTabIndex_ >= 0 && dragTabIndex_ < tabCount) ? dragTabIndex_ : -1;

        const int sepH = px::dpiScale(16, dpi);
        const int sepTop = vp.top + (static_cast<int>(vp.bottom - vp.top) - sepH) / 2;
        const COLORREF sepSolidCol = blendColor(palette_.canvasBg, palette_.outlineVariant, 0.85f);
        const int ghostDividerMaxGap = px::dpiScale(4, dpi) + px::dpiScale(4, dpi);
        for (int i = 0; i + 1 < tabCount; ++i) {
            const bool leftSpecial = (i == activeTab_) || (i == draggedIdx) ||
                (!draggingTab_ && hoveredTabHit_.tabIndex == i);
            const bool rightSpecial = (i + 1 == activeTab_) || (i + 1 == draggedIdx) ||
                (!draggingTab_ && hoveredTabHit_.tabIndex == i + 1);
            if (leftSpecial || rightSpecial) continue;
            const RECT& leftR = tabBarLayout_.tabs[static_cast<size_t>(i)].rect;
            const RECT& rightR = tabBarLayout_.tabs[static_cast<size_t>(i + 1)].rect;
            if (rightR.left - leftR.right > ghostDividerMaxGap) continue;
            const int sepX = (leftR.right + rightR.left) / 2;
            if (sepX >= vp.left && sepX < vp.right) {
                if (acrylicBackdrop_) {
                    px::fillSolidAlpha(dc, RECT{sepX, sepTop, sepX + 1, sepTop + sepH},
                        palette_.onSurface, palette_.dark ? 46 : 40);
                } else {
                    px::fillSolid(dc, RECT{sepX, sepTop, sepX + 1, sepTop + sepH}, sepSolidCol);
                }
            }
        }

        for (const auto& closing : closingTabs_) {
            if (closing.rect.right <= vp.left || closing.rect.left >= vp.right) continue;
            paintClosingTab(dc, closing, dpi);
        }

        for (int i = 0; i < tabCount; ++i) {
            if (i == activeTab_ || i == draggedIdx) continue;
            const auto& slot = tabBarLayout_.tabs[static_cast<size_t>(i)];
            if (slot.rect.right <= vp.left || slot.rect.left >= vp.right) continue;
            const float openP = static_cast<float>(tabs_[static_cast<size_t>(i)].animScale);
            paintSingleTab(dc, i, slot.rect, slot.closeRect, false, false, dpi, openP);
        }

        if (activeTab_ >= 0 && activeTab_ < tabCount && activeTab_ != draggedIdx) {
            const auto& slot = tabBarLayout_.tabs[static_cast<size_t>(activeTab_)];
            if (slot.rect.right > clipLeft && slot.rect.left < clipRight) {
                const float openP = static_cast<float>(tabs_[static_cast<size_t>(activeTab_)].animScale);
                paintSingleTab(dc, activeTab_, slot.rect, slot.closeRect, true, false, dpi, openP);
            }
        }

        if (draggedIdx >= 0) {
            const auto& slot = tabBarLayout_.tabs[static_cast<size_t>(draggedIdx)];
            const int dragW = slot.width;
            const int maxLeft = std::max(static_cast<int>(vp.left), static_cast<int>(vp.right) - dragW);
            const int dragLeft = std::clamp(dragCurrentX_ - dragGrabOffset_, static_cast<int>(vp.left), maxLeft);
            const int dx = dragLeft - static_cast<int>(slot.rect.left);
            RECT dragRect{dragLeft, slot.rect.top, dragLeft + dragW, slot.rect.bottom};
            RECT dragClose = slot.closeRect;
            if (dragClose.right > dragClose.left) {
                OffsetRect(&dragClose, dx, 0);
            }
            paintSingleTab(dc, draggedIdx, dragRect, dragClose, true, true, dpi, 1.0f);
        }
    }

    if (tabBarLayout_.dropdownBtnRect.right > tabBarLayout_.dropdownBtnRect.left) {
        const RECT& dr = tabBarLayout_.dropdownBtnRect;
        const bool hov = hoveredTabHit_.part == TabHitPart::DropdownButton;
        const bool pre = pressedTabHit_.part == TabHitPart::DropdownButton;
        const bool active = tabDropdownVisible_;
        if (acrylicBackdrop_) {
            const BYTE ddAlpha = (pre || active)
                ? static_cast<BYTE>(palette_.dark ? 42 : 34)
                : (hov ? static_cast<BYTE>(palette_.dark ? 30 : 22)
                       : static_cast<BYTE>(palette_.dark ? 18 : 14));
            px::fillRoundRectAlpha(dc, dr, barControlR, palette_.onSurface, ddAlpha);
        } else {
            const COLORREF ddBg = blendColor(palette_.canvasBg, palette_.onSurface,
                (pre || active) ? 0.14f : (hov ? 0.09f : 0.05f));
            px::fillRoundRect(dc, dr, barControlR, ddBg);
        }

        const COLORREF ddFg = (hov || pre || active) ? palette_.onSurface : stripFgMuted;
        px::drawIcon(dc, centeredSquareRect(dr, px::dpiScale(14, dpi)), px::Icon::ChevronDown, ddFg, 1.85f);
    }
    if (tabBarLayout_.scrollLeftRect.right > tabBarLayout_.scrollLeftRect.left) {
        drawTabControlBtn(tabBarLayout_.scrollLeftRect, TabHitPart::ScrollLeftButton,
            px::Icon::ChevronLeft, tabBarLayout_.scrollX > 0);
    }
    if (tabBarLayout_.scrollRightRect.right > tabBarLayout_.scrollRightRect.left) {
        drawTabControlBtn(tabBarLayout_.scrollRightRect, TabHitPart::ScrollRightButton,
            px::Icon::ChevronRight, tabBarLayout_.scrollX < tabBarLayout_.maxScrollX);
    }
    if (tabBarLayout_.newBtnRect.right > tabBarLayout_.newBtnRect.left) {
        const RECT& nr = tabBarLayout_.newBtnRect;
        const bool hov = hoveredTabHit_.part == TabHitPart::NewTabButton;
        const bool pre = pressedTabHit_.part == TabHitPart::NewTabButton;
        COLORREF bg = palette_.primary;
        if (pre) {
            bg = blendColor(bg, palette_.dark ? palette_.onPrimary : palette_.onPrimaryContainer, 0.16f);
        } else if (hov) {
            bg = blendColor(bg, RGB(255, 255, 255), palette_.dark ? 0.12f : 0.10f);
        }
        px::fillRoundRect(dc, nr, barControlR, bg);
        px::drawIcon(dc, centeredSquareRect(nr, px::dpiScale(15, dpi)), px::Icon::Plus, palette_.onPrimary, 1.9f);
    }
}

void Application::paintWindowControls(HDC dc, int dpi) {
    const COLORREF restingFg = blendColor(palette_.onSurfaceVariant, palette_.onSurface,
        acrylicBackdrop_ ? 0.72f : 0.55f);
    const BYTE restingAlpha = windowActive_ ? static_cast<BYTE>(245) : static_cast<BYTE>(135);
    const int iconSz = px::dpiScale(kWinCtrlIconDp, dpi);

    auto drawWinBtn = [&](const RECT& r, UINT id, px::Icon icon, bool danger) {
        if (r.right <= r.left || r.bottom <= r.top) return;
        const bool hov = hoveredId_ == static_cast<int>(id);
        const bool pre = pressedId_ == static_cast<int>(id);
        COLORREF fg = restingFg;
        BYTE fgAlpha = restingAlpha;

        if (danger) {
            if (pre) {
                px::fillSolid(dc, r, RGB(196, 25, 40));
                fg = RGB(255, 255, 255);
                fgAlpha = 255;
            } else if (hov) {
                px::fillSolid(dc, r, RGB(232, 17, 35));
                fg = RGB(255, 255, 255);
                fgAlpha = 255;
            }
        } else {
            if (hov || pre) {
                if (acrylicBackdrop_) {
                    const BYTE bgAlpha = pre
                        ? static_cast<BYTE>(palette_.dark ? 44 : 36)
                        : static_cast<BYTE>(palette_.dark ? 28 : 20);
                    px::fillSolidAlpha(dc, r, palette_.onSurface, bgAlpha);
                } else {
                    px::fillSolid(dc, r,
                        blendColor(palette_.canvasBg, palette_.onSurface, pre ? 0.14f : 0.085f));
                }
                fg = palette_.onSurface;
                fgAlpha = 255;
            }
        }
        px::drawIcon(dc, centeredSquareRect(r, iconSz), icon, fg, 1.5f, fgAlpha);
    };

    const bool zoomed = window_ && IsZoomed(window_);
    drawWinBtn(winMinRect_, ID_WIN_MIN, px::Icon::Minimize, false);
    drawWinBtn(winMaxRect_, ID_WIN_MAX, zoomed ? px::Icon::Restore : px::Icon::Maximize, false);
    drawWinBtn(winCloseRect_, ID_WIN_CLOSE, px::Icon::Close, true);
}

void Application::paintTopBar(HDC dc, int dpi) {
    paintTopTabStrip(dc, dpi);
}

void Application::paintSyntaxBar(HDC dc, int dpi) {
    if (syntaxHeaderRect_.right <= syntaxHeaderRect_.left || syntaxHeaderRect_.bottom <= syntaxHeaderRect_.top) return;

    const RECT& collapsedRc = syntaxCollapsedToggleRect_;
    if (collapsedRc.right <= collapsedRc.left || collapsedRc.bottom <= collapsedRc.top) return;

    const RECT expandedRc = (syntaxExpandedStripRect_.right > syntaxExpandedStripRect_.left &&
        syntaxExpandedStripRect_.bottom > syntaxExpandedStripRect_.top)
        ? syntaxExpandedStripRect_
        : ((syntaxExpandedToggleRect_.right > syntaxExpandedToggleRect_.left)
            ? syntaxExpandedToggleRect_
            : collapsedRc);

    const double animT = std::clamp(syntaxBarAnimPos_, 0.0, 1.0);
    const auto smoothstep = [](double x) {
        const double c = std::clamp(x, 0.0, 1.0);
        return c * c * (3.0 - 2.0 * c);
    };

    const float btnR = px::dpiScaleF(apple::kButtonRadiusDp, dpi);
    const float badgeR = px::dpiScaleF(apple::kChipRadiusDp, dpi);

    const int drawerL = static_cast<int>(std::lround(collapsedRc.left + (expandedRc.left - collapsedRc.left) * animT));
    const int drawerT = static_cast<int>(std::lround(collapsedRc.top + (expandedRc.top - collapsedRc.top) * animT));
    const int drawerR = static_cast<int>(std::lround(collapsedRc.right + (expandedRc.right - collapsedRc.right) * animT));
    const int drawerB = static_cast<int>(std::lround(collapsedRc.bottom + (expandedRc.bottom - collapsedRc.bottom) * animT));
    const RECT drawerRc{drawerL, drawerT, std::max(drawerL + 1, drawerR), std::max(drawerT + 1, drawerB)};
    const float drawerRadius = static_cast<float>(badgeR + (btnR - badgeR) * animT);

    const double capsuleFade = std::pow(1.0 - animT, 1.35);
    const BYTE capsuleAlpha = static_cast<BYTE>(std::lround(std::clamp(capsuleFade, 0.0, 1.0) * 255.0));
    if (capsuleAlpha > 1) {
        const bool collapsedInteractive = !syntaxBarExpanded_ && animT < 0.05;
        const bool hov = collapsedInteractive && hoveredId_ == static_cast<int>(ID_SYNTAX_TOGGLE);
        const bool pre = collapsedInteractive && pressedId_ == static_cast<int>(ID_SYNTAX_TOGGLE);
        COLORREF chipBg = palette_.secondaryContainer;
        if (pre) chipBg = blendColor(chipBg, palette_.onSecondaryContainer, 0.14f);
        else if (hov) chipBg = blendColor(chipBg, palette_.onSecondaryContainer, 0.07f);
        const COLORREF trayWash = blendColor(palette_.cardBg, palette_.onSurface, palette_.dark ? 0.08f : 0.05f);
        const COLORREF capsuleBg = (animT > 0.001)
            ? blendColor(chipBg, trayWash, static_cast<float>(smoothstep(animT)))
            : chipBg;
        px::fillRoundRectAlpha(dc, drawerRc, drawerRadius, capsuleBg, capsuleAlpha);
    }

    const RECT clipRc{
        std::max(static_cast<int>(syntaxHeaderRect_.left), static_cast<int>(drawerRc.left)),
        syntaxHeaderRect_.top,
        std::min(static_cast<int>(syntaxHeaderRect_.right), static_cast<int>(drawerRc.right)),
        syntaxHeaderRect_.bottom
    };
    if (clipRc.right <= clipRc.left || clipRc.bottom <= clipRc.top) return;
    px::ScopedClip drawerClip(dc, clipRc);

    const double chipVis = smoothstep(1.0 - animT / 0.42);
    const BYTE chipAlpha = static_cast<BYTE>(std::lround(chipVis * 255.0));
    if (chipAlpha > 2) {
        const int chipSlideX = (animT > 0.001)
            ? static_cast<int>(std::lround((1.0 - chipVis) * px::dpiScaleF(8.0f, dpi)))
            : 0;
        RECT cr = collapsedRc;
        if (chipSlideX != 0) OffsetRect(&cr, chipSlideX, 0);

        const COLORREF chipFg = palette_.onSecondaryContainer;
        const int chevSz = px::dpiScale(12, dpi);
        const int togW = static_cast<int>(collapsedRc.right - collapsedRc.left);
        const int togH = static_cast<int>(collapsedRc.bottom - collapsedRc.top);
        const int cy = (cr.top + cr.bottom) / 2;

        if (togW > togH + px::dpiScale(12, dpi)) {
            const int leftPad = px::dpiScale(10, dpi);
            const int rightPad = px::dpiScale(7, dpi);
            const int chevX = cr.right - rightPad - chevSz;
            const RECT textRc{cr.left + leftPad, cr.top,
                std::max(static_cast<int>(cr.left + leftPad), chevX - px::dpiScale(3, dpi)), cr.bottom};
            px::drawTextAlpha(dc, textRc, tr(L"\u8BED\u6CD5", L"Syntax"), chipFg, chipAlpha,
                uiCaptionFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            px::drawIcon(dc, RECT{chevX, cy - chevSz / 2, chevX + chevSz, cy - chevSz / 2 + chevSz},
                px::Icon::ChevronRight, chipFg, 1.85f, chipAlpha);
        } else {
            px::drawIcon(dc, centeredSquareRect(cr, chevSz), px::Icon::ChevronRight, chipFg, 1.85f, chipAlpha);
        }
    }

    const double barVis = smoothstep((animT - 0.24) / 0.68);
    const BYTE barAlpha = static_cast<BYTE>(std::lround(barVis * 255.0));
    if (barAlpha <= 2) return;

    const int drawerSpan = std::max(0, static_cast<int>(expandedRc.right - collapsedRc.right));
    const double travelPx = std::min(static_cast<double>(drawerSpan) * 0.35, static_cast<double>(px::dpiScale(36, dpi)));
    const int barSlideX = (animT < 0.999)
        ? -static_cast<int>(std::lround((1.0 - animT) * travelPx))
        : 0;

    const bool barInteractive = syntaxBarExpanded_ && animT > 0.95;
    const COLORREF restingFg = blendColor(palette_.onSurfaceVariant, palette_.onSurface,
        palette_.dark ? 0.30f : 0.25f);
    const COLORREF hoverFill = blendColor(palette_.cardBg, palette_.onSurface,
        palette_.dark ? 0.11f : 0.075f);

    if (syntaxExpandedToggleRect_.right > syntaxExpandedToggleRect_.left &&
        syntaxExpandedToggleRect_.bottom > syntaxExpandedToggleRect_.top) {
        RECT trc = syntaxExpandedToggleRect_;
        if (barSlideX != 0) OffsetRect(&trc, barSlideX, 0);
        const bool hov = barInteractive && hoveredId_ == static_cast<int>(ID_SYNTAX_TOGGLE);
        const bool pre = barInteractive && pressedId_ == static_cast<int>(ID_SYNTAX_TOGGLE);
        if (pre) {
            px::fillRoundRectAlpha(dc, trc, btnR, palette_.secondaryContainer, barAlpha);
        } else if (hov) {
            px::fillRoundRectAlpha(dc, trc, btnR, hoverFill, barAlpha);
        }
        const COLORREF fg = pre ? palette_.onSecondaryContainer
            : (hov ? palette_.onSurface : palette_.onSurfaceVariant);
        px::drawIcon(dc, centeredSquareRect(trc, px::dpiScale(15, dpi)), px::Icon::ChevronLeft, fg, 1.8f, barAlpha);
    }

    const int hdrH = static_cast<int>(syntaxHeaderRect_.bottom - syntaxHeaderRect_.top);
    const int divH = std::min(std::max(px::dpiScale(12, dpi), hdrH - px::dpiScale(24, dpi)), px::dpiScale(18, dpi));
    const int divTop = syntaxHeaderRect_.top + (hdrH - divH) / 2;
    const int divW = std::max(1, px::dpiScale(1, dpi));
    const BYTE divAlpha = static_cast<BYTE>(std::lround((palette_.dark ? 0.78 : 0.72) * barVis * 255.0));
    if (divAlpha > 1) {
        for (int divX : syntaxGroupDividerXs_) {
            const int x = divX + barSlideX;
            if (x >= clipRc.left && x < clipRc.right) {
                px::fillSolidAlpha(dc, RECT{x, divTop, x + divW, divTop + divH}, palette_.outlineVariant, divAlpha);
            }
        }
    }

    const int targetIconSz = px::dpiScale(18, dpi);
    for (const auto& item : syntaxHitItems_) {
        RECT drawRc = item.rect;
        if (barSlideX != 0) OffsetRect(&drawRc, barSlideX, 0);
        if (drawRc.right <= clipRc.left || drawRc.left >= clipRc.right) continue;
        const bool hov = barInteractive && hoveredId_ == static_cast<int>(item.id);
        const bool pre = barInteractive && pressedId_ == static_cast<int>(item.id);
        if (pre) {
            px::fillRoundRectAlpha(dc, drawRc, btnR, palette_.secondaryContainer, barAlpha);
        } else if (hov) {
            px::fillRoundRectAlpha(dc, drawRc, btnR, hoverFill, barAlpha);
        }
        const COLORREF fg = pre ? palette_.onSecondaryContainer : (hov ? palette_.onSurface : restingFg);
        const int itemMinSide = std::min(static_cast<int>(drawRc.right - drawRc.left),
            static_cast<int>(drawRc.bottom - drawRc.top));
        const int iconSz = std::min(targetIconSz, std::max(px::dpiScale(12, dpi), itemMinSide - px::dpiScale(8, dpi)));
        px::drawIcon(dc, centeredSquareRect(drawRc, iconSz), item.icon, fg, 1.85f, barAlpha);
    }

    if (syntaxOverflowRect_.right > syntaxOverflowRect_.left && syntaxOverflowRect_.bottom > syntaxOverflowRect_.top) {
        RECT moreRc = syntaxOverflowRect_;
        if (barSlideX != 0) OffsetRect(&moreRc, barSlideX, 0);
        if (moreRc.right > clipRc.left && moreRc.left < clipRc.right) {
            const bool hov = barInteractive && hoveredId_ == static_cast<int>(ID_SYNTAX_OVERFLOW);
            const bool pre = (barInteractive && pressedId_ == static_cast<int>(ID_SYNTAX_OVERFLOW)) || syntaxOverflowMenuOpen_;
            const COLORREF moreRestBg = blendColor(palette_.cardBg, palette_.onSurface, palette_.dark ? 0.055f : 0.042f);
            const COLORREF moreHovBg = blendColor(palette_.cardBg, palette_.onSurface, palette_.dark ? 0.12f : 0.085f);
            if (pre) {
                px::fillRoundRectAlpha(dc, moreRc, btnR, palette_.secondaryContainer, barAlpha);
            } else {
                px::fillRoundRectAlpha(dc, moreRc, btnR, hov ? moreHovBg : moreRestBg, barAlpha);
            }
            const COLORREF moreFg = pre ? palette_.onSecondaryContainer : (hov ? palette_.onSurface : restingFg);
            px::drawIcon(dc, centeredSquareRect(moreRc, targetIconSz), px::Icon::MoreHoriz, moreFg, 1.85f, barAlpha);
        }
    }
}

void Application::paintWorkspaceCards(HDC dc, int dpi, const RECT& dirty) {
    if (workspaceCardRect_.right <= workspaceCardRect_.left || workspaceCardRect_.bottom <= workspaceCardRect_.top) return;
    if (!rectsIntersect(dirty, workspaceCardRect_)) return;

    const float cardR = px::dpiScaleF(apple::kWorkspaceCardRadiusDp, dpi);
    const int hdrH = px::dpiScale(kCardHeaderH, dpi);
    const int hdrPad = px::dpiScale(apple::kCardHeaderPadDp, dpi);
    const float badgeR = px::dpiScaleF(apple::kChipRadiusDp, dpi);

    const int inset = static_cast<int>(std::ceil(cardR * (1.0f + apple::kCornerSmoothing))) + 2;
    const bool insideBorder =
        dirty.left >= workspaceCardRect_.left + 1 &&
        dirty.top >= workspaceCardRect_.top + 1 &&
        dirty.right <= workspaceCardRect_.right - 1 &&
        dirty.bottom <= workspaceCardRect_.bottom - 1;
    const RECT cornerTL{workspaceCardRect_.left, workspaceCardRect_.top,
        workspaceCardRect_.left + inset, workspaceCardRect_.top + inset};
    const RECT cornerTR{workspaceCardRect_.right - inset, workspaceCardRect_.top,
        workspaceCardRect_.right, workspaceCardRect_.top + inset};
    const RECT cornerBL{workspaceCardRect_.left, workspaceCardRect_.bottom - inset,
        workspaceCardRect_.left + inset, workspaceCardRect_.bottom};
    const RECT cornerBR{workspaceCardRect_.right - inset, workspaceCardRect_.bottom - inset,
        workspaceCardRect_.right, workspaceCardRect_.bottom};
    const bool touchesCorner =
        rectsIntersect(dirty, cornerTL) || rectsIntersect(dirty, cornerTR) ||
        rectsIntersect(dirty, cornerBL) || rectsIntersect(dirty, cornerBR);
    if (insideBorder && !touchesCorner) {
        px::fillSolid(dc, dirty, palette_.cardBg);
    } else {
        px::drawCard(dc, workspaceCardRect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
    }

    RECT headerArea{workspaceCardRect_.left, workspaceCardRect_.top + 1,
        workspaceCardRect_.right, workspaceCardRect_.top + hdrH + 2};
    if (rectsIntersect(dirty, headerArea)) {
        const auto drawPaneBadge = [&](const RECT& pane, std::wstring_view badge, COLORREF badgeBg, COLORREF badgeFg) {
            if (pane.right <= pane.left || pane.bottom <= pane.top) return;
            const int badgeH = std::min(hdrH - px::dpiScale(12, dpi), px::dpiScale(28, dpi));
            const int badgeY = pane.top + (hdrH - badgeH) / 2;
            const int maxBadgeW = std::max(0, static_cast<int>(pane.right - pane.left) - hdrPad * 2);
            const int badgeW = std::min(maxBadgeW, px::measureTextWidth(dc, badge, uiCaptionFont_) + px::dpiScale(18, dpi));
            if (badgeW <= 4) return;
            RECT badgeRect{pane.left + hdrPad, badgeY, pane.left + hdrPad + badgeW, badgeY + badgeH};
            px::fillRoundRect(dc, badgeRect, badgeR, badgeBg);
            px::drawText(dc, badgeRect, badge, badgeFg, uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        };

        if (settings_.viewMode != ViewMode::Editor && preview_) {
            drawPaneBadge(previewCardRect_, tr(L"\u9884\u89C8", L"PREVIEW"),
                palette_.tertiaryContainer, palette_.onTertiaryContainer);
        }
        if (settings_.viewMode != ViewMode::Preview) {
            paintSyntaxBar(dc, dpi);
        }

        const COLORREF hdrLineColor = blendColor(palette_.cardBg, palette_.outlineVariant, 0.55f);
        px::fillSolid(dc, RECT{workspaceCardRect_.left + 1, workspaceCardRect_.top + hdrH,
            workspaceCardRect_.right - 1, workspaceCardRect_.top + hdrH + 1}, hdrLineColor);
    }

    if (splitDragCompositing_ && !capturingPageSnap_) {
        paintCompositedWorkspacePanes(dc, dirty);
    }

    if (settings_.viewMode == ViewMode::Split && splitDividerRect_.right > splitDividerRect_.left) {
        const bool draggable = !settings_.limitLineWidth;
        const bool active = draggable && (draggingSplit_ || splitHovered_);
        RECT lineRect = splitDividerRect_;
        if (draggable && draggingSplit_) {
            const int cx = (splitDividerRect_.left + splitDividerRect_.right) / 2;
            const int activeW = std::max(2, px::dpiScale(2, dpi));
            lineRect.left = cx - activeW / 2;
            lineRect.right = lineRect.left + activeW;
        }
        if (rectsIntersect(dirty, lineRect)) {
            const COLORREF divColor = !active
                ? palette_.outlineVariant
                : blendColor(palette_.cardBg, palette_.primary, draggingSplit_ ? 0.78f : 0.48f);
            px::fillSolid(dc, lineRect, divColor);
        }
        if (draggable) {
            const int bodyTop = workspaceCardRect_.top + hdrH + px::dpiScale(8, dpi);
            const int bodyBot = workspaceCardRect_.bottom - px::dpiScale(8, dpi);
            const int availBodyH = bodyBot - bodyTop;
            if (availBodyH >= px::dpiScale(20, dpi)) {
                const float gripW = px::dpiScaleF(draggingSplit_ ? 6.0f : (splitHovered_ ? 5.0f : 4.0f), dpi);
                const float targetH = px::dpiScaleF(draggingSplit_ ? 58.0f : (splitHovered_ ? 52.0f : 44.0f), dpi);
                const float gripH = std::min(targetH, static_cast<float>(availBodyH));
                const float cx = 0.5f * static_cast<float>(lineRect.left + lineRect.right);
                const float cy = 0.5f * static_cast<float>(bodyTop + bodyBot);
                const float gx = cx - gripW * 0.5f;
                const float gy = cy - gripH * 0.5f;
                const RECT gripDirty{
                    static_cast<LONG>(std::floor(gx)) - 1,
                    static_cast<LONG>(std::floor(gy)) - 1,
                    static_cast<LONG>(std::ceil(gx + gripW)) + 1,
                    static_cast<LONG>(std::ceil(gy + gripH)) + 1
                };
                if (rectsIntersect(dirty, gripDirty)) {
                    const COLORREF gripColor = draggingSplit_
                        ? palette_.primary
                        : (splitHovered_
                            ? blendColor(palette_.cardBg, palette_.primary, palette_.dark ? 0.85f : 0.80f)
                            : blendColor(palette_.outlineVariant, palette_.onSurfaceVariant, palette_.dark ? 0.50f : 0.52f));
                    const float r = gripW * 0.5f;
                    px::fillRoundRectRadiiF(dc, gx, gy, gripW, gripH, r, r, r, r, gripColor);
                }
            }
        }
    }

    if (previewScroll_.canScroll && rectsIntersect(dirty, previewScroll_.trackRect)) {
        paintPaneScrollbar(dc, previewScroll_, dpi);
    }
    if (editorScroll_.canScroll && rectsIntersect(dirty, editorScroll_.trackRect)) {
        paintPaneScrollbar(dc, editorScroll_, dpi);
    }
}

void Application::paintPaneScrollbar(HDC dc, const PaneScrollbarState& sb, int dpi) {
    if (!sb.canScroll || sb.alpha <= 0.005f) return;
    if (sb.thumbRect.bottom <= sb.thumbRect.top) return;

    const float baseW = px::dpiScaleF(4.0f, dpi);
    const float expandedW = px::dpiScaleF(6.0f, dpi);
    const float hoverT = std::clamp(sb.hoverT, 0.0f, 1.0f);
    const int drawW = std::max(2, static_cast<int>(std::lround(baseW + (expandedW - baseW) * hoverT)));
    const int rightEdge = static_cast<int>(sb.trackRect.right) - px::dpiScale(2, dpi);
    const RECT pill{rightEdge - drawW, sb.thumbRect.top, rightEdge, sb.thumbRect.bottom};
    if (pill.right <= pill.left || pill.bottom <= pill.top) return;

    const float baseAlpha = palette_.dark ? 0.30f : 0.25f;
    const float hoverAlpha = palette_.dark ? 0.46f : 0.42f;
    const float dragAlpha = palette_.dark ? 0.62f : 0.56f;
    const float targetTint = sb.dragging
        ? dragAlpha
        : (baseAlpha + (hoverAlpha - baseAlpha) * hoverT);
    const float finalBlend = std::clamp(targetTint * sb.alpha, 0.0f, 0.72f);
    if (finalBlend <= 0.004f) return;

    const COLORREF thumbCol = blendColor(palette_.cardBg, palette_.onSurface, finalBlend);
    const float thumbR = static_cast<float>(drawW) * 0.5f;
    px::fillRoundRect(dc, pill, thumbR, thumbCol);
}

// ----------------------------------------------------------------------------
// [SECTION:SETTINGS_LAYOUT_AND_PAINT] Settings root/palette/fonts/hotkeys layout and rendering
// ----------------------------------------------------------------------------

void Application::layoutSettings(const RECT& client) {
    const int dpi = px::windowDpi(settingsPage_ ? settingsPage_ : window_);
    const int W = client.right;
    const int H = client.bottom;
    const int cardGap = panelGapPx(dpi);
    const int scrollbarReserve = px::dpiScale(14, dpi);
    const int availW = std::max(px::dpiScale(280, dpi), W - scrollbarReserve);
    const int colW = std::min(px::dpiScale(760, dpi), availW);
    const int colL = std::max(0, (W - colW) / 2);
    const int colR = colL + colW;
    const int cardPad = px::dpiScale(kCardPadDp, dpi);
    const int rowH = px::dpiScale(kSettingsRowHeightDp, dpi);
    const int rowInset = px::dpiScale(apple::kSettingsRowInsetDp, dpi);

    settingsCard1Rect_ = RECT{0, 0, 0, 0};
    settingsCard2Rect_ = RECT{0, 0, 0, 0};
    settingsPreviewPosCardRect_ = RECT{0, 0, 0, 0};
    settingsCard3Rect_ = RECT{0, 0, 0, 0};
    settingsPreviewPosRowY_ = 0;
    settingsRailPosRowY_ = 0;
    settingsBackdropRowY_ = 0;
    settingsThemeSegRect_ = RECT{0, 0, 0, 0};
    settingsThemeSegItems_.clear();
    settingsBackdropSegRect_ = RECT{0, 0, 0, 0};
    settingsBackdropSegItems_.clear();
    settingsPaletteEntryRowRect_ = RECT{0, 0, 0, 0};
    settingsLangSegRect_ = RECT{0, 0, 0, 0};
    settingsLangSegItems_.clear();
    settingsPreviewPosSegRect_ = RECT{0, 0, 0, 0};
    settingsPreviewPosSegItems_.clear();
    settingsRailPosSegRect_ = RECT{0, 0, 0, 0};
    settingsRailPosSegItems_.clear();
    settingsFontsEntryRowRect_ = RECT{0, 0, 0, 0};
    settingsPaletteHeaderBadgeRect_ = RECT{0, 0, 0, 0};
    settingsPalettePreviewCardRect_ = RECT{0, 0, 0, 0};
    for (size_t i = 0; i < kAccentPresetCount; ++i) {
        settingsSwatchTileRects_[i] = RECT{0, 0, 0, 0};
        settingsSwatchRects_[i] = RECT{0, 0, 0, 0};
    }
    settingsFontsResetAllRect_ = RECT{0, 0, 0, 0};
    settingsFontPreviewCardRect_ = RECT{0, 0, 0, 0};
    settingsFontPreviewCanvasRect_ = RECT{0, 0, 0, 0};
    settingsFontListCardRect_ = RECT{0, 0, 0, 0};
    settingsFontCatSegRect_ = RECT{0, 0, 0, 0};
    fontCatSegWeights_.clear();
    fontCatSegItems_.clear();
    settingsFontMathTipRect_ = RECT{0, 0, 0, 0};
    fontRows_.clear();
    settingsHotkeysEntryRowRect_ = RECT{0, 0, 0, 0};
    settingsHotkeysEntryBadgeRect_ = RECT{0, 0, 0, 0};
    settingsSubBackRect_ = RECT{0, 0, 0, 0};
    settingsSubTitleRect_ = RECT{0, 0, 0, 0};
    settingsHkResetAllRect_ = RECT{0, 0, 0, 0};
    settingsHkStatusBadgeRect_ = RECT{0, 0, 0, 0};
    settingsHkFilterSegRect_ = RECT{0, 0, 0, 0};
    hotkeyFilterSegWeights_.clear();
    hotkeyFilterChips_.clear();
    hotkeyGroupHeaders_.clear();
    hotkeyRows_.clear();
    settingsHits_.clear();

    const bool eng = isEnglishUi();
    const size_t customCount = hotkeys_.customizedCount();
    const size_t conflictCount = hotkeys_.conflictActionCount();

    HWND dcWnd = settingsPage_ ? settingsPage_ : window_;
    HDC dc = dcWnd ? GetDC(dcWnd) : nullptr;
    auto measureW = [&](std::wstring_view text, HFONT font, int fallbackDp) -> int {
        if (!dc || text.empty()) return px::dpiScale(fallbackDp, dpi);
        return px::measureTextWidth(dc, text, font);
    };
    auto hotkeyStatusBadgeText = [&]() -> std::wstring {
        if (conflictCount > 0) {
            return eng
                ? (std::to_wstring(conflictCount) + (conflictCount == 1 ? L" conflict" : L" conflicts"))
                : (std::to_wstring(conflictCount) + L" \u9879\u51B2\u7A81");
        }
        return eng
            ? (std::to_wstring(customCount) + L" custom")
            : (L"\u5DF2\u81EA\u5B9A\u4E49 " + std::to_wstring(customCount) + L" \u9879");
    };

    int y = 0;

    if (settingsSubPage_ == SettingsSubPage::Root) {
        y += px::dpiScale(38, dpi) + cardGap;

        const int card1Top = y;
        const int rowGap = px::dpiScale(2, dpi);
        const int maxSegW = std::max(px::dpiScale(140, dpi), colW - cardPad * 2 - px::dpiScale(96, dpi));
        const int segW = std::min(px::dpiScale(kSettingsSegWidthDp, dpi), maxSegW);
        const int segH = px::dpiScale(kControlHeightDp, dpi);

        const int row1Y = card1Top + rowInset;
        settingsThemeSegRect_ = RECT{colR - cardPad - segW, row1Y + (rowH - segH) / 2,
            colR - cardPad, row1Y + (rowH - segH) / 2 + segH};
        settingsThemeSegItems_ = px::computeSegmentRects(settingsThemeSegRect_, 3);

        int nextCard1RowY = row1Y + rowH + rowGap;
        if (backdropSupported_) {
            settingsBackdropRowY_ = nextCard1RowY;
            settingsBackdropSegRect_ = RECT{colR - cardPad - segW, settingsBackdropRowY_ + (rowH - segH) / 2,
                colR - cardPad, settingsBackdropRowY_ + (rowH - segH) / 2 + segH};
            settingsBackdropSegItems_ = px::computeSegmentRects(settingsBackdropSegRect_, 3);
            nextCard1RowY = settingsBackdropRowY_ + rowH + rowGap;
        }

        const int row2Y = nextCard1RowY;
        settingsLangSegRect_ = RECT{colR - cardPad - segW, row2Y + (rowH - segH) / 2,
            colR - cardPad, row2Y + (rowH - segH) / 2 + segH};
        settingsLangSegItems_ = px::computeSegmentRects(settingsLangSegRect_, 3);

        const int row3Y = row2Y + rowH + rowGap;
        settingsPaletteEntryRowRect_ = RECT{colL + rowInset, row3Y, colR - rowInset, row3Y + rowH};

        const int row4Y = row3Y + rowH + rowGap;
        settingsFontsEntryRowRect_ = RECT{colL + rowInset, row4Y, colR - rowInset, row4Y + rowH};

        const int row5Y = row4Y + rowH + rowGap;
        const int stepSz = px::dpiScale(34, dpi);
        const int stepY = row5Y + (rowH - stepSz) / 2;
        settingsFontPlusRect_ = RECT{colR - cardPad - stepSz, stepY, colR - cardPad, stepY + stepSz};
        settingsFontMinusRect_ = RECT{settingsFontPlusRect_.left - px::dpiScale(44, dpi) - stepSz, stepY,
            settingsFontPlusRect_.left - px::dpiScale(44, dpi), stepY + stepSz};

        const int card1H = (row5Y - card1Top) + rowH + rowInset;
        settingsCard1Rect_ = RECT{colL, card1Top, colR, card1Top + card1H};
        settingsRow1Y_ = row1Y;
        settingsRow2Y_ = row2Y;
        settingsRow3Y_ = row3Y;
        settingsRow4Y_ = row4Y;
        settingsRow5Y_ = row5Y;
        y = card1Top + card1H + cardGap;

        const int card2Top = y;
        const int swW = px::dpiScale(52, dpi);
        const int swH = px::dpiScale(32, dpi);
        const int wrapRowY = card2Top + rowInset;
        settingsWrapRowRect_ = RECT{colL + rowInset, wrapRowY, colR - rowInset, wrapRowY + rowH};
        settingsWrapSwitchRect_ = RECT{colR - cardPad - swW, wrapRowY + (rowH - swH) / 2,
            colR - cardPad, wrapRowY + (rowH + swH) / 2};

        const int syncRowY = wrapRowY + rowH + rowGap;
        settingsSyncRowRect_ = RECT{colL + rowInset, syncRowY, colR - rowInset, syncRowY + rowH};
        settingsSyncSwitchRect_ = RECT{colR - cardPad - swW, syncRowY + (rowH - swH) / 2,
            colR - cardPad, syncRowY + (rowH + swH) / 2};

        const int lineWidthRowY = syncRowY + rowH + rowGap;
        settingsLineWidthRowRect_ = RECT{colL + rowInset, lineWidthRowY, colR - rowInset, lineWidthRowY + rowH};
        settingsLineWidthSwitchRect_ = RECT{colR - cardPad - swW, lineWidthRowY + (rowH - swH) / 2,
            colR - cardPad, lineWidthRowY + (rowH + swH) / 2};

        const int card2H = (lineWidthRowY - card2Top) + rowH + rowInset;
        settingsCard2Rect_ = RECT{colL, card2Top, colR, card2Top + card2H};
        y = card2Top + card2H + cardGap;

        const int previewPosCardTop = y;
        const int previewPosRowY = previewPosCardTop + rowInset;
        settingsPreviewPosRowY_ = previewPosRowY;
        const int segPad = std::max(2, px::dpiScale(apple::kSegmentedPadDp, dpi));
        const int railInnerW = std::max(1, segW - segPad * 2);
        const int previewSegW = (railInnerW - railInnerW / 3) + segPad * 2;
        settingsPreviewPosSegRect_ = RECT{colR - cardPad - previewSegW, previewPosRowY + (rowH - segH) / 2,
            colR - cardPad, previewPosRowY + (rowH - segH) / 2 + segH};
        settingsPreviewPosSegItems_ = px::computeSegmentRects(settingsPreviewPosSegRect_, 2);

        const int railPosRowY = previewPosRowY + rowH + rowGap;
        settingsRailPosRowY_ = railPosRowY;
        settingsRailPosSegRect_ = RECT{colR - cardPad - segW, railPosRowY + (rowH - segH) / 2,
            colR - cardPad, railPosRowY + (rowH - segH) / 2 + segH};
        settingsRailPosSegItems_ = px::computeSegmentRects(settingsRailPosSegRect_, 3);

        const int previewPosCardH = (railPosRowY - previewPosCardTop) + rowH + rowInset;
        settingsPreviewPosCardRect_ = RECT{colL, previewPosCardTop, colR, previewPosCardTop + previewPosCardH};
        y = previewPosCardTop + previewPosCardH + cardGap;

        const int card3Top = y;
        const int entryRowY = card3Top + rowInset;
        settingsHotkeysEntryRowRect_ = RECT{colL + rowInset, entryRowY, colR - rowInset, entryRowY + rowH};
        if (conflictCount > 0 || customCount > 0) {
            const std::wstring badgeText = hotkeyStatusBadgeText();
            const int chevSz = px::dpiScale(16, dpi);
            const int badgeW = measureW(badgeText, uiCaptionFont_, 74) + px::dpiScale(16, dpi);
            const int badgeH = px::dpiScale(22, dpi);
            const int badgeR = colR - cardPad - chevSz - px::dpiScale(8, dpi);
            const int badgeL = badgeR - badgeW;
            if (badgeL >= colL + cardPad + px::dpiScale(80, dpi)) {
                const int cy = entryRowY + rowH / 2;
                settingsHotkeysEntryBadgeRect_ = RECT{badgeL, cy - badgeH / 2, badgeR, cy - badgeH / 2 + badgeH};
            }
        }
        const int card3H = rowInset + rowH + rowInset;
        settingsCard3Rect_ = RECT{colL, card3Top, colR, card3Top + card3H};
        settingsContentH_ = card3Top + card3H + cardGap;

        if (settingsThemeSegItems_.size() == 3) {
            settingsHits_.push_back({ID_THEME_SYSTEM, settingsThemeSegItems_[0]});
            settingsHits_.push_back({ID_THEME_LIGHT, settingsThemeSegItems_[1]});
            settingsHits_.push_back({ID_THEME_DARK, settingsThemeSegItems_[2]});
        }
        if (backdropSupported_ && settingsBackdropSegItems_.size() == 3) {
            settingsHits_.push_back({ID_BACKDROP_SOLID, settingsBackdropSegItems_[0]});
            settingsHits_.push_back({ID_BACKDROP_MICA, settingsBackdropSegItems_[1]});
            settingsHits_.push_back({ID_BACKDROP_ACRYLIC, settingsBackdropSegItems_[2]});
        }
        if (settingsLangSegItems_.size() == 3) {
            settingsHits_.push_back({ID_LANG_SYSTEM, settingsLangSegItems_[0]});
            settingsHits_.push_back({ID_LANG_ZH, settingsLangSegItems_[1]});
            settingsHits_.push_back({ID_LANG_EN, settingsLangSegItems_[2]});
        }
        settingsHits_.push_back({ID_SETTINGS_OPEN_PALETTE, settingsPaletteEntryRowRect_});
        settingsHits_.push_back({ID_SETTINGS_OPEN_FONTS, settingsFontsEntryRowRect_});
        settingsHits_.push_back({ID_FONT_DEC, settingsFontMinusRect_});
        settingsHits_.push_back({ID_FONT_INC, settingsFontPlusRect_});
        settingsHits_.push_back({ID_WRAP_TOGGLE, settingsWrapRowRect_});
        settingsHits_.push_back({ID_SYNC_TOGGLE, settingsSyncRowRect_});
        settingsHits_.push_back({ID_LINE_WIDTH_TOGGLE, settingsLineWidthRowRect_});
        if (settingsPreviewPosSegItems_.size() == 2) {
            settingsHits_.push_back({ID_PREVIEW_POS_LEFT, settingsPreviewPosSegItems_[0]});
            settingsHits_.push_back({ID_PREVIEW_POS_RIGHT, settingsPreviewPosSegItems_[1]});
        }
        if (settingsRailPosSegItems_.size() == 3) {
            settingsHits_.push_back({ID_RAIL_POS_LEFT, settingsRailPosSegItems_[0]});
            settingsHits_.push_back({ID_RAIL_POS_RIGHT, settingsRailPosSegItems_[1]});
            settingsHits_.push_back({ID_RAIL_POS_BOTTOM, settingsRailPosSegItems_[2]});
        }
        settingsHits_.push_back({ID_SETTINGS_OPEN_HOTKEYS, settingsHotkeysEntryRowRect_});
    } else if (settingsSubPage_ == SettingsSubPage::Palette) {
        const int hdrTop = y;
        const int hdrH = px::dpiScale(38, dpi);
        const int backSz = px::dpiScale(kControlHeightDp, dpi);
        settingsSubBackRect_ = RECT{colL, hdrTop + (hdrH - backSz) / 2,
            colL + backSz, hdrTop + (hdrH - backSz) / 2 + backSz};

        const std::wstring_view subTitle = tr(L"\u914D\u8272", L"Color");
        const int titleL = settingsSubBackRect_.right + px::dpiScale(8, dpi);
        const int titleW = measureW(subTitle, displayFont_, 56);
        const auto& presets = accentPresets();
        const size_t activeAccentIdx = std::min(static_cast<size_t>(std::max(0, settings_.accentIndex)), kAccentPresetCount - 1);
        const std::wstring_view activeAccentLabel = accentPresetName(presets[activeAccentIdx], uiLanguage());
        const int badgeW = measureW(activeAccentLabel, uiCaptionFont_, 54) + px::dpiScale(18, dpi);
        const int badgeH = px::dpiScale(22, dpi);
        const int badgeL = titleL + titleW + px::dpiScale(10, dpi);
        int titleR = colR;
        if (badgeL + badgeW <= colR) {
            const int badgeTop = hdrTop + (hdrH - badgeH) / 2 + px::dpiScale(1, dpi);
            settingsPaletteHeaderBadgeRect_ = RECT{badgeL, badgeTop, badgeL + badgeW, badgeTop + badgeH};
            titleR = badgeL - px::dpiScale(6, dpi);
        }
        settingsSubTitleRect_ = RECT{titleL, hdrTop, std::max(titleL, titleR), hdrTop + hdrH};
        y = hdrTop + hdrH + cardGap;

        const int galleryTop = y;
        const int gridPad = px::dpiScale(kCardPadDp, dpi);
        const int tileGap = px::dpiScale(kSwatchTileGapDp, dpi);
        const int tileH = px::dpiScale(kSwatchTileHeightDp, dpi);
        constexpr int cols = kSwatchGridCols;
        const int rows = static_cast<int>((kAccentPresetCount + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols));
        const int gridL = colL + gridPad;
        const int gridR = colR - gridPad;
        const int innerW = std::max(1, gridR - gridL);
        const int availTilesW = std::max(cols, innerW - (cols - 1) * tileGap);
        const int baseTileW = availTilesW / cols;
        const int remTileW = availTilesW % cols;
        const int swatchSz = std::min(px::dpiScale(46, dpi), std::max(1, baseTileW - px::dpiScale(4, dpi)));

        for (size_t i = 0; i < kAccentPresetCount; ++i) {
            const int rIdx = static_cast<int>(i) / cols;
            const int cIdx = static_cast<int>(i) % cols;
            const int tileW = baseTileW + (cIdx < remTileW ? 1 : 0);
            const int tx = gridL + cIdx * (baseTileW + tileGap) + std::min(cIdx, remTileW);
            const int ty = galleryTop + gridPad + rIdx * (tileH + tileGap);
            settingsSwatchTileRects_[i] = RECT{tx, ty, tx + tileW, ty + tileH};
            const int sx = tx + (tileW - swatchSz) / 2;
            const int sy = ty + px::dpiScale(15, dpi);
            settingsSwatchRects_[i] = RECT{sx, sy, sx + swatchSz, sy + swatchSz};
        }

        const int galleryH = gridPad * 2 + rows * tileH + std::max(0, rows - 1) * tileGap;
        settingsCard3Rect_ = RECT{colL, galleryTop, colR, galleryTop + galleryH};
        y = galleryTop + galleryH + cardGap;

        const int previewCardH = px::dpiScale(112, dpi);
        settingsPalettePreviewCardRect_ = RECT{colL, y, colR, y + previewCardH};
        settingsContentH_ = y + previewCardH + cardGap;

        settingsHits_.push_back({ID_SETTINGS_BACK, settingsSubBackRect_});
        for (size_t i = 0; i < kAccentPresetCount; ++i) {
            settingsHits_.push_back({static_cast<UINT>(ID_ACCENT_BASE + i), settingsSwatchTileRects_[i]});
        }
    } else if (settingsSubPage_ == SettingsSubPage::Fonts) {
        const auto catalogPtr = cachedSystemFonts();
        const auto& catalog = *catalogPtr;
        const int hdrTop = y;
        const int hdrH = px::dpiScale(38, dpi);
        const int backSz = px::dpiScale(kControlHeightDp, dpi);
        settingsSubBackRect_ = RECT{colL, hdrTop + (hdrH - backSz) / 2,
            colL + backSz, hdrTop + (hdrH - backSz) / 2 + backSz};

        const std::wstring_view resetLabel = tr(L"\u6062\u590D\u9ED8\u8BA4", L"Reset Defaults");
        const int resetW = measureW(resetLabel, uiCaptionFont_, 58) + px::dpiScale(22, dpi);
        const int resetH = px::dpiScale(kControlHeightDp, dpi);
        settingsFontsResetAllRect_ = RECT{colR - resetW, hdrTop + (hdrH - resetH) / 2,
            colR, hdrTop + (hdrH - resetH) / 2 + resetH};

        const int titleL = settingsSubBackRect_.right + px::dpiScale(8, dpi);
        const int titleR = settingsFontsResetAllRect_.left - px::dpiScale(10, dpi);
        settingsSubTitleRect_ = RECT{titleL, hdrTop, std::max(titleL, titleR), hdrTop + hdrH};
        y = hdrTop + hdrH + cardGap;

        const int prevTop = y;
        const int prevCanvasH = px::dpiScale(132, dpi);
        settingsFontPreviewCanvasRect_ = RECT{
            colL + rowInset,
            prevTop + rowInset,
            colR - rowInset,
            prevTop + rowInset + prevCanvasH
        };
        const int prevCardH = prevCanvasH + rowInset * 2;
        settingsFontPreviewCardRect_ = RECT{colL, prevTop, colR, prevTop + prevCardH};
        y = prevTop + prevCardH + cardGap;

        const int listCardTop = y;
        const int segTop = listCardTop + px::dpiScale(16, dpi);
        const int catSegH = px::dpiScale(kControlHeightDp, dpi);
        const int catSegPad = std::max(2, px::dpiScale(apple::kSegmentedPadDp, dpi));

        const int availCatW = std::max(px::dpiScale(180, dpi), (colR - cardPad) - (colL + cardPad));
        const int catSegW = std::min(availCatW, px::dpiScale(kFontCatSegWidthDp, dpi));
        settingsFontCatSegRect_ = RECT{colL + cardPad, segTop, colL + cardPad + catSegW, segTop + catSegH};

        const RECT innerCatBounds{
            settingsFontCatSegRect_.left + catSegPad,
            settingsFontCatSegRect_.top + catSegPad,
            std::max(settingsFontCatSegRect_.left + catSegPad + 1, settingsFontCatSegRect_.right - catSegPad),
            std::max(settingsFontCatSegRect_.top + catSegPad + 1, settingsFontCatSegRect_.bottom - catSegPad)
        };
        const auto catRects = px::computeSegmentRects(innerCatBounds, kFontCategoryCount);
        fontCatSegItems_.resize(kFontCategoryCount);
        for (size_t i = 0; i < kFontCategoryCount && i < catRects.size(); ++i) {
            const int left = (i == 0) ? static_cast<int>(settingsFontCatSegRect_.left)
                                      : static_cast<int>(catRects[i].left);
            const int right = (i + 1 == kFontCategoryCount) ? static_cast<int>(settingsFontCatSegRect_.right)
                                                            : static_cast<int>(catRects[i].right);
            fontCatSegItems_[i] = RECT{left, settingsFontCatSegRect_.top, right, settingsFontCatSegRect_.bottom};
        }

        const int actCatIdx = static_cast<int>(fontCategory_);
        if (!fontCatAnimActive_) {
            fontCatAnimPos_ = static_cast<double>(actCatIdx);
            fontCatAnimTarget_ = fontCatAnimPos_;
            fontCatAnimFromIndex_ = actCatIdx;
        } else {
            fontCatAnimTarget_ = static_cast<double>(actCatIdx);
            fontCatAnimPos_ = std::clamp(fontCatAnimPos_, 0.0, static_cast<double>(kFontCategoryCount - 1));
            fontCatAnimFromIndex_ = std::clamp(fontCatAnimFromIndex_, 0, static_cast<int>(kFontCategoryCount - 1));
        }

        int listY = segTop + catSegH + px::dpiScale(10, dpi);

        const auto catFonts = fontsForCategory(catalog, fontCategory_);
        if (fontCategory_ == FontCategory::Math) {
            int otMathCount = 0;
            for (const auto* f : catFonts) {
                if (f->isOpenTypeMath) ++otMathCount;
            }
            if (otMathCount <= 1) {
                const int tipH = px::dpiScale(26, dpi);
                settingsFontMathTipRect_ = RECT{colL + cardPad, listY, colR - cardPad, listY + tipH};
                listY += tipH + px::dpiScale(6, dpi);
            }
        }

        const std::wstring& selectedFamily = settings_.fonts.at(fontCategory_);
        const int fRowH = px::dpiScale(kSettingsRowHeightDp, dpi);
        const int fRowGap = px::dpiScale(2, dpi);
        fontRows_.reserve(catFonts.size() + 1);

        {
            FontListRowLayout defRow{};
            defRow.familyName.clear();
            defRow.displayName = tr(L"\u8DDF\u968F\u7CFB\u7EDF", L"System Default");
            const std::wstring resolvedDef = (fontCategory_ == FontCategory::Math)
                ? std::wstring(defaultMathFontFamily())
                : (fontCategory_ == FontCategory::Code)
                    ? std::wstring(defaultCodeFontFamily())
                    : systemDefaultFontFamilyCached();
            defRow.subLabel = fontDisplayName(catalog, resolvedDef, eng);
            defRow.isOpenTypeMath = (fontCategory_ == FontCategory::Math);
            defRow.isDedicatedCode = (fontCategory_ == FontCategory::Code);
            defRow.selected = selectedFamily.empty();
            defRow.id = ID_FONT_ITEM_BASE;
            defRow.rowRect = RECT{colL + rowInset, listY, colR - rowInset, listY + fRowH};
            fontRows_.push_back(std::move(defRow));
            listY += fRowH + fRowGap;
        }

        for (size_t i = 0; i < catFonts.size(); ++i) {
            const InstalledFontInfo* info = catFonts[i];
            FontListRowLayout r{};
            r.familyName = info->familyName;
            r.displayName = eng ? info->displayEn : info->displayZh;
            if (!eng && _wcsicmp(info->displayZh.c_str(), info->familyName.c_str()) != 0) {
                r.subLabel = info->familyName;
            }
            r.isOpenTypeMath = info->isOpenTypeMath;
            r.isDedicatedCode = info->isDedicatedCode;
            r.selected = !selectedFamily.empty() && (_wcsicmp(selectedFamily.c_str(), info->familyName.c_str()) == 0);
            r.id = static_cast<UINT>(ID_FONT_ITEM_BASE + 1 + i);
            r.rowRect = RECT{colL + rowInset, listY, colR - rowInset, listY + fRowH};
            fontRows_.push_back(std::move(r));
            listY += fRowH + fRowGap;
        }

        const int listCardH = (listY - listCardTop) + rowInset;
        settingsFontListCardRect_ = RECT{colL, listCardTop, colR, listCardTop + listCardH};
        settingsCard3Rect_ = settingsFontListCardRect_;
        settingsContentH_ = listCardTop + listCardH + cardGap;

        settingsHits_.push_back({ID_SETTINGS_BACK, settingsSubBackRect_});
        if (!settings_.fonts.isAllDefault()) {
            settingsHits_.push_back({ID_FONT_RESET_ALL, settingsFontsResetAllRect_});
        }
        for (size_t i = 0; i < fontCatSegItems_.size(); ++i) {
            settingsHits_.push_back({static_cast<UINT>(ID_FONT_CAT_BASE + i), fontCatSegItems_[i]});
        }
        for (const auto& fr : fontRows_) {
            settingsHits_.push_back({fr.id, fr.rowRect});
        }
    } else {
        if (hotkeyFilter_ == HotkeyFilter::Customized && customCount == 0) {
            hotkeyFilter_ = HotkeyFilter::FileAndTabs;
        }
        if (hotkeyFilter_ == HotkeyFilter::Conflicts && conflictCount == 0) {
            hotkeyFilter_ = HotkeyFilter::FileAndTabs;
        }

        const int hdrTop = y;
        const int hdrH = px::dpiScale(38, dpi);
        const int backSz = px::dpiScale(kControlHeightDp, dpi);
        settingsSubBackRect_ = RECT{colL, hdrTop + (hdrH - backSz) / 2,
            colL + backSz, hdrTop + (hdrH - backSz) / 2 + backSz};

        const std::wstring_view resetLabel = tr(L"\u6062\u590D\u9ED8\u8BA4", L"Reset Defaults");
        const int resetW = measureW(resetLabel, uiCaptionFont_, 58) + px::dpiScale(22, dpi);
        const int resetH = px::dpiScale(kControlHeightDp, dpi);
        settingsHkResetAllRect_ = RECT{colR - resetW, hdrTop + (hdrH - resetH) / 2,
            colR, hdrTop + (hdrH - resetH) / 2 + resetH};

        const std::wstring_view hkTitle = tr(L"\u5FEB\u6377\u952E", L"Shortcuts");
        const int titleL = settingsSubBackRect_.right + px::dpiScale(8, dpi);
        const int titleW = measureW(hkTitle, displayFont_, 72);
        int titleR = settingsHkResetAllRect_.left - px::dpiScale(10, dpi);
        if (conflictCount > 0 || customCount > 0) {
            const std::wstring statusBadgeText = hotkeyStatusBadgeText();
            const int badgeL = titleL + titleW + px::dpiScale(10, dpi);
            const int badgeW = measureW(statusBadgeText, uiCaptionFont_, 74) + px::dpiScale(16, dpi);
            const int badgeH = px::dpiScale(22, dpi);
            const int badgeMaxR = settingsHkResetAllRect_.left - px::dpiScale(10, dpi);
            if (badgeL + badgeW <= badgeMaxR) {
                const int badgeTop = hdrTop + (hdrH - badgeH) / 2 + px::dpiScale(1, dpi);
                settingsHkStatusBadgeRect_ = RECT{badgeL, badgeTop, badgeL + badgeW, badgeTop + badgeH};
                titleR = badgeL - px::dpiScale(6, dpi);
            }
        }
        settingsSubTitleRect_ = RECT{titleL, hdrTop, std::max(titleL, titleR), hdrTop + hdrH};
        y = hdrTop + hdrH + cardGap;

        const int card3Top = y;

        auto pushFilter = [&](HotkeyFilter f, std::wstring lbl) {
            hotkeyFilterChips_.push_back({f, static_cast<UINT>(ID_HK_FILTER_BASE + static_cast<int>(f)), std::move(lbl), RECT{}});
        };
        pushFilter(HotkeyFilter::FileAndTabs, HotkeyManager::categoryLabel(HotkeyCategory::FileAndTabs, eng));
        pushFilter(HotkeyFilter::ViewAndApp, HotkeyManager::categoryLabel(HotkeyCategory::ViewAndApp, eng));
        pushFilter(HotkeyFilter::Editing, HotkeyManager::categoryLabel(HotkeyCategory::Editing, eng));
        pushFilter(HotkeyFilter::Formatting, HotkeyManager::categoryLabel(HotkeyCategory::Formatting, eng));
        if (customCount > 0) {
            pushFilter(HotkeyFilter::Customized,
                (eng ? std::wstring(L"Custom (") : std::wstring(L"\u5DF2\u81EA\u5B9A\u4E49 (")) +
                std::to_wstring(customCount) + L")");
        }
        if (conflictCount > 0) {
            pushFilter(HotkeyFilter::Conflicts,
                (eng ? std::wstring(L"Conflicts (") : std::wstring(L"\u51B2\u7A81 (")) +
                std::to_wstring(conflictCount) + L")");
        }

        const int fy = card3Top + px::dpiScale(16, dpi);
        const int hkSegH = px::dpiScale(kControlHeightDp, dpi);
        const int hkSegPad = std::max(2, px::dpiScale(apple::kSegmentedPadDp, dpi));
        const int checkSlotW = px::dpiScale(15, dpi) + px::dpiScale(5, dpi);
        const int segTextPadX = px::dpiScale(14, dpi);
        const int minSegW = px::dpiScale(76, dpi);

        hotkeyFilterSegWeights_.reserve(hotkeyFilterChips_.size());
        for (const auto& chip : hotkeyFilterChips_) {
            const int textW = measureW(chip.label, uiCaptionFont_, 52);
            const int segWItem = std::max(minSegW, textW + checkSlotW + segTextPadX);
            hotkeyFilterSegWeights_.push_back(segWItem);
        }

        const int availFilterW = std::max(px::dpiScale(180, dpi), (colR - cardPad) - (colL + cardPad));
        const int hkSegW = availFilterW;
        settingsHkFilterSegRect_ = RECT{colL + cardPad, fy, colL + cardPad + hkSegW, fy + hkSegH};

        const RECT innerFilterBounds{
            settingsHkFilterSegRect_.left + hkSegPad,
            settingsHkFilterSegRect_.top + hkSegPad,
            std::max(settingsHkFilterSegRect_.left + hkSegPad + 1, settingsHkFilterSegRect_.right - hkSegPad),
            std::max(settingsHkFilterSegRect_.top + hkSegPad + 1, settingsHkFilterSegRect_.bottom - hkSegPad)
        };
        const auto filterSegRects = px::computeWeightedSegmentRects(innerFilterBounds, hotkeyFilterSegWeights_);
        for (size_t i = 0; i < hotkeyFilterChips_.size() && i < filterSegRects.size(); ++i) {
            const int left = (i == 0) ? static_cast<int>(settingsHkFilterSegRect_.left)
                                      : static_cast<int>(filterSegRects[i].left);
            const int right = (i + 1 == hotkeyFilterChips_.size()) ? static_cast<int>(settingsHkFilterSegRect_.right)
                                                                   : static_cast<int>(filterSegRects[i].right);
            hotkeyFilterChips_[i].rect = RECT{left, settingsHkFilterSegRect_.top, right, settingsHkFilterSegRect_.bottom};
        }

        const int actFilterIdx = activeHotkeyFilterIndex();
        if (!hkFilterAnimActive_) {
            hkFilterAnimPos_ = static_cast<double>(actFilterIdx);
            hkFilterAnimTarget_ = hkFilterAnimPos_;
            hkFilterAnimFromIndex_ = actFilterIdx;
        } else {
            const int maxIdx = std::max(0, static_cast<int>(hotkeyFilterChips_.size()) - 1);
            hkFilterAnimTarget_ = static_cast<double>(actFilterIdx);
            hkFilterAnimPos_ = std::clamp(hkFilterAnimPos_, 0.0, static_cast<double>(maxIdx));
            hkFilterAnimFromIndex_ = std::clamp(hkFilterAnimFromIndex_, 0, maxIdx);
        }

        int listY = fy + hkSegH + px::dpiScale(12, dpi);

        const bool showGroups = (hotkeyFilter_ == HotkeyFilter::Customized || hotkeyFilter_ == HotkeyFilter::Conflicts);
        bool hasPrevGroup = false;
        HotkeyCategory prevGroup = HotkeyCategory::FileAndTabs;

        const int normalRowH = px::dpiScale(kSettingsRowHeightDp, dpi);
        const int conflictRowH = px::dpiScale(56, dpi);
        const int keyH = px::dpiScale(kCompactControlHeightDp, dpi);
        const int iconBtnSz = px::dpiScale(kCompactControlHeightDp, dpi);
        const int ctrlGap = px::dpiScale(6, dpi);
        const int resolveW = measureW(tr(L"\u4FDD\u7559\u6B64\u9879", L"Keep this"), uiCaptionFont_, 54) + px::dpiScale(16, dpi);
        const int minLabelBudget = px::dpiScale(96, dpi);

        for (const auto& sp : HotkeyManager::specs()) {
            const bool isCustom = hotkeys_.isCustomized(sp.action);
            const bool isConf = hotkeys_.hasConflict(sp.action);
            bool include = false;
            switch (hotkeyFilter_) {
            case HotkeyFilter::FileAndTabs: include = (sp.category == HotkeyCategory::FileAndTabs); break;
            case HotkeyFilter::ViewAndApp: include = (sp.category == HotkeyCategory::ViewAndApp); break;
            case HotkeyFilter::Editing: include = (sp.category == HotkeyCategory::Editing); break;
            case HotkeyFilter::Formatting: include = (sp.category == HotkeyCategory::Formatting); break;
            case HotkeyFilter::Customized: include = isCustom; break;
            case HotkeyFilter::Conflicts: include = isConf; break;
            }
            if (!include) continue;

            if (showGroups && (!hasPrevGroup || prevGroup != sp.category)) {
                if (hasPrevGroup) listY += px::dpiScale(6, dpi);
                const int gh = px::dpiScale(26, dpi);
                hotkeyGroupHeaders_.push_back({sp.category, RECT{colL + cardPad, listY, colR - cardPad, listY + gh}});
                listY += gh + px::dpiScale(2, dpi);
                hasPrevGroup = true;
                prevGroup = sp.category;
            }

            const int rH = isConf ? conflictRowH : normalRowH;
            HotkeyRowLayout row{};
            row.action = sp.action;
            row.rowRect = RECT{colL + rowInset, listY, colR - rowInset, listY + rH};
            row.hasConflict = isConf;
            row.isCustomized = isCustom;

            if (isConf) {
                const auto confs = hotkeys_.conflictsFor(sp.action);
                std::wstring names;
                for (const auto other : confs) {
                    const wchar_t* oLabel = HotkeyManager::actionLabel(other, eng);
                    if (oLabel && oLabel[0] != L'\0') {
                        if (!names.empty()) names += eng ? L", " : L"\u3001";
                        names += oLabel;
                    }
                }
                row.conflictText = eng
                    ? (L"Conflicts with \"" + names + L"\"")
                    : (L"\u4E0E\u201C" + names + L"\u201D\u51B2\u7A81");
            }

            const bool isRec = (recordingAction_ == sp.action);
            const KeyChord chord = hotkeys_.chordFor(sp.action);
            std::wstring keyText;
            if (isRec) {
                keyText = (recordingPreviewMods_ != kModNone)
                    ? (HotkeyManager::formatModifiersPrefix(recordingPreviewMods_) + L"...")
                    : std::wstring(tr(L"\u6309\u4E0B\u6309\u952E...", L"Press keys..."));
            } else if (chord.empty()) {
                keyText = tr(L"\u672A\u8BBE\u7F6E", L"Unset");
            } else {
                keyText = HotkeyManager::formatChord(chord);
            }

            const int minKeyW = isRec ? px::dpiScale(104, dpi) : px::dpiScale(82, dpi);
            const int maxKeyW = px::dpiScale(184, dpi);
            const int keyW = std::clamp(measureW(keyText, uiCaptionFont_, 64) + px::dpiScale(22, dpi), minKeyW, maxKeyW);
            const int cy = listY + rH / 2;
            int rx = colR - cardPad;

            row.keycapRect = RECT{rx - keyW, cy - keyH / 2, rx, cy + keyH / 2};
            rx = row.keycapRect.left - ctrlGap;

            if (!isRec && !chord.empty() && rx - iconBtnSz >= colL + cardPad + minLabelBudget) {
                row.clearRect = RECT{rx - iconBtnSz, cy - iconBtnSz / 2, rx, cy + iconBtnSz / 2};
                rx = row.clearRect.left - ctrlGap;
            }
            if (!isRec && isCustom && rx - iconBtnSz >= colL + cardPad + minLabelBudget) {
                row.resetRect = RECT{rx - iconBtnSz, cy - iconBtnSz / 2, rx, cy + iconBtnSz / 2};
                rx = row.resetRect.left - ctrlGap;
            }
            if (!isRec && isConf && rx - resolveW >= colL + cardPad + minLabelBudget) {
                row.resolveRect = RECT{rx - resolveW, cy - iconBtnSz / 2, rx, cy + iconBtnSz / 2};
            }

            hotkeyRows_.push_back(std::move(row));
            listY += rH + px::dpiScale(2, dpi);
        }

        const int card3H = (listY - card3Top) + rowInset;
        settingsCard3Rect_ = RECT{colL, card3Top, colR, card3Top + card3H};
        settingsContentH_ = card3Top + card3H + cardGap;

        settingsHits_.push_back({ID_SETTINGS_BACK, settingsSubBackRect_});
        if (customCount > 0) {
            settingsHits_.push_back({ID_HK_RESET_ALL, settingsHkResetAllRect_});
        }
        for (const auto& chip : hotkeyFilterChips_) {
            settingsHits_.push_back({chip.id, chip.rect});
        }
        for (const auto& row : hotkeyRows_) {
            const UINT idx = static_cast<UINT>(row.action);
            if (row.resolveRect.right > row.resolveRect.left) {
                settingsHits_.push_back({ID_HK_RESOLVE_BASE + idx, row.resolveRect});
            }
            if (row.resetRect.right > row.resetRect.left) {
                settingsHits_.push_back({ID_HK_RESET_BASE + idx, row.resetRect});
            }
            if (row.clearRect.right > row.clearRect.left) {
                settingsHits_.push_back({ID_HK_CLEAR_BASE + idx, row.clearRect});
            }
            settingsHits_.push_back({ID_HK_RECORD_BASE + idx, row.keycapRect});
        }
    }

    if (dc) ReleaseDC(dcWnd, dc);

    updateSettingsScrollbarGeometry(W, H);
    settingsLayoutValid_ = true;
    settingsBufContentValid_ = false;
}

void Application::updateSettingsScrollbarGeometry(int width, int height) {
    const int dpi = px::windowDpi(settingsPage_ ? settingsPage_ : window_);
    const int maxScroll = std::max(0, settingsContentH_ - height);
    if (maxScroll > 0 && height > px::dpiScale(48, dpi)) {
        const int trackTop = px::dpiScale(8, dpi);
        const int trackBot = height - px::dpiScale(8, dpi);
        const int trackH = std::max(1, trackBot - trackTop);
        const int thumbH = std::clamp(
            static_cast<int>(static_cast<long long>(trackH) * height / std::max(1, settingsContentH_)),
            px::dpiScale(32, dpi), trackH);
        const int travel = std::max(0, trackH - thumbH);
        const int thumbTop = trackTop + static_cast<int>(static_cast<long long>(travel) * settingsScrollY_ / maxScroll);
        const int thumbW = px::dpiScale(6, dpi);
        const int thumbR = width - px::dpiScale(3, dpi);
        settingsScrollTrackRect_ = RECT{width - px::dpiScale(14, dpi), trackTop, width, trackBot};
        settingsScrollThumbRect_ = RECT{thumbR - thumbW, thumbTop, thumbR, thumbTop + thumbH};
    } else {
        settingsScrollTrackRect_ = RECT{0, 0, 0, 0};
        settingsScrollThumbRect_ = RECT{0, 0, 0, 0};
    }
}

int Application::hitTestSettingsId(int x, int y) const {
    const int contentY = y + settingsScrollY_;
    for (const auto& h : settingsHits_) {
        if (ptIn(h.rect, x, contentY)) return static_cast<int>(h.id);
    }
    return 0;
}

RECT Application::rectForSettingsId(int id) const {
    if (id <= 0) return RECT{0, 0, 0, 0};
    for (const auto& h : settingsHits_) {
        if (static_cast<int>(h.id) == id) {
            RECT r = h.rect;
            OffsetRect(&r, 0, -settingsScrollY_);
            InflateRect(&r, 4, 4);
            return r;
        }
    }
    return RECT{0, 0, 0, 0};
}

void Application::invalidateSettingsId(int id) {
    if (!settingsPage_ || id == 0) return;
    settingsBufContentValid_ = false;
    settingsBufClean_ = false;
    const RECT r = rectForSettingsId(id);
    if (r.right > r.left && r.bottom > r.top) {
        InvalidateRect(settingsPage_, &r, FALSE);
    } else {
        InvalidateRect(settingsPage_, nullptr, FALSE);
    }
}

void Application::invalidateSettingsContentRect(const RECT& contentRect) {
    if (!settingsPage_) return;
    settingsBufContentValid_ = false;
    settingsBufClean_ = false;
    if (contentRect.right > contentRect.left && contentRect.bottom > contentRect.top) {
        RECT r = contentRect;
        OffsetRect(&r, 0, -settingsScrollY_);
        InflateRect(&r, 4, 4);
        InvalidateRect(settingsPage_, &r, FALSE);
    } else {
        InvalidateRect(settingsPage_, nullptr, FALSE);
    }
}

void Application::paintSettings(HDC dc, const RECT& client, const RECT* clipDirty) {
    const int dpi = px::windowDpi(settingsPage_ ? settingsPage_ : window_);
    const RECT dirty = clipDirty ? *clipDirty : client;
    paintWindowBackdrop(dc, dirty);

    const int visTop = settingsScrollY_ + static_cast<int>(dirty.top);
    const int visBot = settingsScrollY_ + static_cast<int>(dirty.bottom);
    auto isVis = [&](const RECT& r) {
        return r.bottom >= visTop && r.top <= visBot;
    };

    const RECT& colRef = (settingsSubPage_ == SettingsSubPage::Root) ? settingsCard1Rect_ : settingsCard3Rect_;
    const int colL = colRef.left;
    const int colR = colRef.right;
    const int cardPad = px::dpiScale(kCardPadDp, dpi);
    const int rowH = px::dpiScale(kSettingsRowHeightDp, dpi);
    const int rowInset = px::dpiScale(apple::kSettingsRowInsetDp, dpi);
    const float cardR = px::dpiScaleF(apple::kSettingsCardRadiusDp, dpi);
    const float chipR = px::dpiScaleF(apple::kChipRadiusDp, dpi);
    const float switchRowR = apple::concentricRadius(cardR, static_cast<float>(rowInset),
        px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));

    auto drawRowLabel = [&](int rowTop, int height, int rightBound, std::wstring_view title) {
        const int tx = colL + cardPad;
        if (rightBound <= tx + px::dpiScale(20, dpi)) return;
        px::drawText(dc, RECT{tx, rowTop, rightBound, rowTop + height},
            title, palette_.onSurface, uiMediumFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    };

    auto drawRowDivider = [&](int divY) {
        const COLORREF c = blendColor(palette_.cardBg, palette_.outlineVariant, 0.55f);
        px::fillSolid(dc, RECT{colL + cardPad, divY, colR - cardPad, divY + 1}, c);
    };

    const bool eng = isEnglishUi();
    const size_t customCount = hotkeys_.customizedCount();
    const size_t conflictCount = hotkeys_.conflictActionCount();

    auto drawHotkeyStatusBadge = [&](const RECT& badgeRect) {
        if (badgeRect.right <= badgeRect.left || (conflictCount == 0 && customCount == 0)) return;
        const std::wstring badgeText = (conflictCount > 0)
            ? (eng
                ? (std::to_wstring(conflictCount) + (conflictCount == 1 ? L" conflict" : L" conflicts"))
                : (std::to_wstring(conflictCount) + L" \u9879\u51B2\u7A81"))
            : (eng
                ? (std::to_wstring(customCount) + L" custom")
                : (L"\u5DF2\u81EA\u5B9A\u4E49 " + std::to_wstring(customCount) + L" \u9879"));
        const COLORREF badgeBg = (conflictCount > 0) ? palette_.errorContainer : palette_.secondaryContainer;
        const COLORREF badgeFg = (conflictCount > 0) ? palette_.onErrorContainer : palette_.onSecondaryContainer;
        px::fillRoundRect(dc, badgeRect, chipR, badgeBg);
        px::drawText(dc, badgeRect, badgeText, badgeFg, uiCaptionFont_,
            DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    };

    auto drawSubPageBackButton = [&]() {
        const bool hov = settingsHoverId_ == static_cast<int>(ID_SETTINGS_BACK);
        const bool pre = settingsPressId_ == static_cast<int>(ID_SETTINGS_BACK);
        const float backR = px::dpiScaleF(apple::kButtonRadiusDp, dpi);
        if (hov || pre) {
            if (acrylicBackdrop_) {
                px::fillRoundRectAlpha(dc, settingsSubBackRect_, backR, palette_.onSurface, pre ? 36 : 20);
            } else {
                px::fillRoundRect(dc, settingsSubBackRect_, backR,
                    blendColor(palette_.canvasBg, palette_.onSurface, pre ? 0.13f : 0.07f));
            }
        }
        const int bcx = (settingsSubBackRect_.left + settingsSubBackRect_.right) / 2;
        const int bcy = (settingsSubBackRect_.top + settingsSubBackRect_.bottom) / 2;
        const int isz = px::dpiScale(18, dpi);
        px::drawIcon(dc, RECT{bcx - isz / 2, bcy - isz / 2, bcx - isz / 2 + isz, bcy - isz / 2 + isz},
            px::Icon::ChevronLeft, palette_.onSurface, 2.0f);
    };

    {
        px::ScopedBufferOrigin scrollOrigin(dc, 0, settingsScrollY_);
    if (settingsSubPage_ == SettingsSubPage::Root) {
        const RECT titleRc{colL + px::dpiScale(4, dpi), 0, colR, px::dpiScale(36, dpi)};
        if (isVis(titleRc)) {
            px::drawText(dc, titleRc,
                tr(L"\u8BBE\u7F6E", L"Settings"), palette_.onSurface, displayFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        }

        if (isVis(settingsCard1Rect_)) {
            px::drawCard(dc, settingsCard1Rect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);

        drawRowLabel(settingsRow1Y_, rowH, settingsThemeSegRect_.left - px::dpiScale(12, dpi),
            tr(L"\u4E3B\u9898", L"Theme"));
        {
            const std::vector<px::SegmentedItem> items = {
                {tr(L"\u8DDF\u968F\u7CFB\u7EDF", L"System"), px::Icon::None},
                {tr(L"\u6D45\u8272", L"Light"), px::Icon::None},
                {tr(L"\u6DF1\u8272", L"Dark"), px::Icon::None},
            };
            const int act = static_cast<int>(settings_.themeMode);
            int hov = -1, pre = -1;
            if (settingsHoverId_ >= static_cast<int>(ID_THEME_SYSTEM) && settingsHoverId_ <= static_cast<int>(ID_THEME_DARK))
                hov = settingsHoverId_ - static_cast<int>(ID_THEME_SYSTEM);
            if (settingsPressId_ >= static_cast<int>(ID_THEME_SYSTEM) && settingsPressId_ <= static_cast<int>(ID_THEME_DARK))
                pre = settingsPressId_ - static_cast<int>(ID_THEME_SYSTEM);
            px::drawSegmentedControl(dc, settingsThemeSegRect_, items, act, hov, pre, palette_, uiCaptionFont_, dpi,
                -1.0f, -1, static_cast<float>(themeAnimPos_), themeAnimFromIndex_);
        }

        if (backdropSupported_ && settingsBackdropSegRect_.right > settingsBackdropSegRect_.left) {
            drawRowDivider(settingsBackdropRowY_ - 1);

            drawRowLabel(settingsBackdropRowY_, rowH, settingsBackdropSegRect_.left - px::dpiScale(12, dpi),
                tr(L"\u6750\u8D28", L"Material"));
            const std::vector<px::SegmentedItem> backdropItems = {
                {tr(L"\u7EAF\u8272", L"Solid"), px::Icon::None},
                {tr(L"\u4E91\u6BCD", L"Mica"), px::Icon::None},
                {tr(L"\u4E9A\u514B\u529B", L"Acrylic"), px::Icon::None},
            };
            const int act = static_cast<int>(settings_.backdropMaterial);
            int hov = -1, pre = -1;
            if (settingsHoverId_ >= static_cast<int>(ID_BACKDROP_SOLID) &&
                settingsHoverId_ <= static_cast<int>(ID_BACKDROP_ACRYLIC))
                hov = settingsHoverId_ - static_cast<int>(ID_BACKDROP_SOLID);
            if (settingsPressId_ >= static_cast<int>(ID_BACKDROP_SOLID) &&
                settingsPressId_ <= static_cast<int>(ID_BACKDROP_ACRYLIC))
                pre = settingsPressId_ - static_cast<int>(ID_BACKDROP_SOLID);
            px::drawSegmentedControl(dc, settingsBackdropSegRect_, backdropItems, act, hov, pre, palette_, uiCaptionFont_, dpi,
                -1.0f, -1, static_cast<float>(backdropAnimPos_), backdropAnimFromIndex_);
        }

        drawRowDivider(settingsRow2Y_ - 1);

        drawRowLabel(settingsRow2Y_, rowH, settingsLangSegRect_.left - px::dpiScale(12, dpi),
            tr(L"\u8BED\u8A00", L"Language"));
        {
            const std::vector<px::SegmentedItem> langItems = {
                {tr(L"\u8DDF\u968F\u7CFB\u7EDF", L"System"), px::Icon::None},
                {L"\u4E2D\u6587", px::Icon::None},
                {tr(L"\u82F1\u6587", L"English"), px::Icon::None},
            };
            const int act = static_cast<int>(settings_.languageMode);
            int hov = -1, pre = -1;
            if (settingsHoverId_ >= static_cast<int>(ID_LANG_SYSTEM) && settingsHoverId_ <= static_cast<int>(ID_LANG_EN))
                hov = settingsHoverId_ - static_cast<int>(ID_LANG_SYSTEM);
            if (settingsPressId_ >= static_cast<int>(ID_LANG_SYSTEM) && settingsPressId_ <= static_cast<int>(ID_LANG_EN))
                pre = settingsPressId_ - static_cast<int>(ID_LANG_SYSTEM);
            px::drawSegmentedControl(dc, settingsLangSegRect_, langItems, act, hov, pre, palette_, uiCaptionFont_, dpi,
                -1.0f, -1, static_cast<float>(langAnimPos_), langAnimFromIndex_);
        }

        drawRowDivider(settingsRow3Y_ - 1);

        {
            const bool hov = settingsHoverId_ == static_cast<int>(ID_SETTINGS_OPEN_PALETTE);
            const bool pre = settingsPressId_ == static_cast<int>(ID_SETTINGS_OPEN_PALETTE) && hov;
            if (hov || pre) {
                px::fillRoundRect(dc, settingsPaletteEntryRowRect_, switchRowR,
                    blendColor(palette_.cardBg, palette_.onSurface, pre ? 0.08f : 0.045f));
            }
            const int chevSz = px::dpiScale(16, dpi);
            const int chevL = colR - cardPad - chevSz;
            const int rowCy = (settingsPaletteEntryRowRect_.top + settingsPaletteEntryRowRect_.bottom) / 2;
            px::drawIcon(dc, RECT{chevL, rowCy - chevSz / 2, chevL + chevSz, rowCy - chevSz / 2 + chevSz},
                px::Icon::ChevronRight, (hov || pre) ? palette_.onSurface : palette_.onSurfaceVariant, 1.85f);

            const auto& presets = accentPresets();
            const size_t activeIdx = std::min(static_cast<size_t>(std::max(0, settings_.accentIndex)), kAccentPresetCount - 1);
            const std::wstring_view activeName = accentPresetName(presets[activeIdx], uiLanguage());
            const int nameW = px::measureTextWidth(dc, activeName, uiSmallFont_);
            const int miniSwatchSz = px::dpiScale(20, dpi);
            const int gapSmall = px::dpiScale(8, dpi);
            const int nameR = chevL - gapSmall;
            const int nameL = nameR - nameW;
            const int swatchR = nameL - gapSmall;
            const int swatchL = swatchR - miniSwatchSz;

            int labelRight = chevL - px::dpiScale(12, dpi);
            if (swatchL >= colL + cardPad + px::dpiScale(76, dpi)) {
                if (!sysAccentPreviewValid_) {
                    sysAccentPreview_ = buildMaterialPalette(readSystemAccent(), false);
                    sysAccentPreviewValid_ = true;
                }
                const MaterialPalette& sysPreview = sysAccentPreview_;
                const COLORREF topC = (activeIdx == 0) ? sysPreview.primaryContainer : presets[activeIdx].swatchTop;
                const COLORREF blC = (activeIdx == 0) ? sysPreview.secondaryContainer : presets[activeIdx].swatchBottomLeft;
                const COLORREF brC = (activeIdx == 0) ? sysPreview.primary : presets[activeIdx].swatchBottomRight;
                px::drawPixelSwatch(dc,
                    RECT{swatchL, rowCy - miniSwatchSz / 2, swatchR, rowCy - miniSwatchSz / 2 + miniSwatchSz},
                    topC, blC, brC, false, palette_, dpi);
                px::drawText(dc, RECT{nameL, settingsPaletteEntryRowRect_.top, nameR, settingsPaletteEntryRowRect_.bottom},
                    activeName, palette_.onSurfaceVariant, uiSmallFont_, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
                labelRight = swatchL - px::dpiScale(12, dpi);
            }
            drawRowLabel(settingsPaletteEntryRowRect_.top,
                settingsPaletteEntryRowRect_.bottom - settingsPaletteEntryRowRect_.top,
                labelRight, tr(L"\u914D\u8272", L"Color"));
        }

        drawRowDivider(settingsRow4Y_ - 1);

        {
            const bool hov = settingsHoverId_ == static_cast<int>(ID_SETTINGS_OPEN_FONTS);
            const bool pre = settingsPressId_ == static_cast<int>(ID_SETTINGS_OPEN_FONTS) && hov;
            if (hov || pre) {
                px::fillRoundRect(dc, settingsFontsEntryRowRect_, switchRowR,
                    blendColor(palette_.cardBg, palette_.onSurface, pre ? 0.08f : 0.045f));
            }
            const int chevSz = px::dpiScale(16, dpi);
            const int chevL = colR - cardPad - chevSz;
            const int rowCy = (settingsFontsEntryRowRect_.top + settingsFontsEntryRowRect_.bottom) / 2;
            px::drawIcon(dc, RECT{chevL, rowCy - chevSz / 2, chevL + chevSz, rowCy - chevSz / 2 + chevSz},
                px::Icon::ChevronRight, (hov || pre) ? palette_.onSurface : palette_.onSurfaceVariant, 1.85f);

            const std::wstring activeScheme = activeFontSchemeLabel();
            const int nameW = px::measureTextWidth(dc, activeScheme, uiSmallFont_);
            const int gapSmall = px::dpiScale(8, dpi);
            const int nameR = chevL - gapSmall;
            const int nameL = nameR - nameW;

            int labelRight = chevL - px::dpiScale(12, dpi);
            if (nameL >= colL + cardPad + px::dpiScale(76, dpi)) {
                px::drawText(dc, RECT{nameL, settingsFontsEntryRowRect_.top, nameR, settingsFontsEntryRowRect_.bottom},
                    activeScheme, palette_.onSurfaceVariant, uiSmallFont_, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
                labelRight = nameL - px::dpiScale(12, dpi);
            }
            drawRowLabel(settingsFontsEntryRowRect_.top,
                settingsFontsEntryRowRect_.bottom - settingsFontsEntryRowRect_.top,
                labelRight, tr(L"\u5B57\u4F53", L"Font"));
        }

        drawRowDivider(settingsRow5Y_ - 1);

        drawRowLabel(settingsRow5Y_, rowH, settingsFontMinusRect_.left - px::dpiScale(12, dpi),
            tr(L"\u5B57\u53F7", L"Font Size"));

        auto drawStepBtn = [&](const RECT& r, UINT id, px::Icon icon) {
            const bool hov = settingsHoverId_ == static_cast<int>(id);
            const bool pre = settingsPressId_ == static_cast<int>(id);
            const int cx = (r.left + r.right) / 2;
            const int cy = (r.top + r.bottom) / 2;
            COLORREF fill = palette_.secondaryContainer;
            if (pre) fill = blendColor(fill, palette_.onSecondaryContainer, 0.14f);
            else if (hov) fill = blendColor(fill, palette_.onSecondaryContainer, 0.08f);
            px::fillRoundRect(dc, r, px::dpiScaleF(apple::kButtonRadiusDp, dpi), fill);
            const int isz = px::dpiScale(16, dpi);
            px::drawIcon(dc, RECT{cx - isz / 2, cy - isz / 2, cx + isz / 2, cy + isz / 2},
                icon, palette_.onSecondaryContainer, 2.0f);
        };
        drawStepBtn(settingsFontMinusRect_, ID_FONT_DEC, px::Icon::Minus);
        drawStepBtn(settingsFontPlusRect_, ID_FONT_INC, px::Icon::Plus);
        const std::wstring sizeText = std::to_wstring(settings_.fontSizePt);
        px::drawText(dc, RECT{settingsFontMinusRect_.right, settingsFontMinusRect_.top,
            settingsFontPlusRect_.left, settingsFontMinusRect_.bottom},
            sizeText, palette_.onSurface, uiMediumFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        }

        if (isVis(settingsCard2Rect_)) {
        px::drawCard(dc, settingsCard2Rect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);

        auto drawSwitchRow = [&](const RECT& rowRect, const RECT& swRect, UINT id,
                                 std::wstring_view title, bool checked, const SwitchAnimState& anim) {
            const bool hov = settingsHoverId_ == static_cast<int>(id);
            const bool pre = (settingsPressId_ == static_cast<int>(id)) && hov;
            if (hov || pre) {
                px::fillRoundRect(dc, rowRect, switchRowR,
                    blendColor(palette_.cardBg, palette_.onSurface, pre ? 0.08f : 0.045f));
            }
            drawRowLabel(rowRect.top, rowRect.bottom - rowRect.top, swRect.left - px::dpiScale(12, dpi), title);
            px::drawSwitch(dc, swRect, checked, hov, pre, palette_, dpi,
                static_cast<float>(anim.pos), switchStretchFactor(anim));
        };

        drawSwitchRow(settingsWrapRowRect_, settingsWrapSwitchRect_, ID_WRAP_TOGGLE,
            tr(L"\u81EA\u52A8\u6362\u884C", L"Word Wrap"), settings_.wordWrap, wrapSwitchAnim_);

        drawRowDivider(settingsSyncRowRect_.top - 1);

        drawSwitchRow(settingsSyncRowRect_, settingsSyncSwitchRect_, ID_SYNC_TOGGLE,
            tr(L"\u540C\u6B65\u6EDA\u52A8", L"Sync Scroll"), settings_.syncScroll, syncSwitchAnim_);

        drawRowDivider(settingsLineWidthRowRect_.top - 1);

        drawSwitchRow(settingsLineWidthRowRect_, settingsLineWidthSwitchRect_, ID_LINE_WIDTH_TOGGLE,
            tr(L"\u9650\u5236\u884C\u5BBD", L"Limit Line Width"), settings_.limitLineWidth, lineWidthSwitchAnim_);
        }

        if (isVis(settingsPreviewPosCardRect_)) {
        px::drawCard(dc, settingsPreviewPosCardRect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
        drawRowLabel(settingsPreviewPosRowY_, rowH, settingsPreviewPosSegRect_.left - px::dpiScale(12, dpi),
            tr(L"\u201C\u9884\u89C8\u201D\u6A21\u5757\u4F4D\u7F6E", L"Preview Position"));
        {
            const std::vector<px::SegmentedItem> posItems = {
                {tr(L"\u5C45\u5DE6", L"Left"), px::Icon::None},
                {tr(L"\u5C45\u53F3", L"Right"), px::Icon::None},
            };
            const int act = static_cast<int>(settings_.previewPosition);
            int hov = -1, pre = -1;
            if (settingsHoverId_ >= static_cast<int>(ID_PREVIEW_POS_LEFT) &&
                settingsHoverId_ <= static_cast<int>(ID_PREVIEW_POS_RIGHT))
                hov = settingsHoverId_ - static_cast<int>(ID_PREVIEW_POS_LEFT);
            if (settingsPressId_ >= static_cast<int>(ID_PREVIEW_POS_LEFT) &&
                settingsPressId_ <= static_cast<int>(ID_PREVIEW_POS_RIGHT))
                pre = settingsPressId_ - static_cast<int>(ID_PREVIEW_POS_LEFT);
            px::drawSegmentedControl(dc, settingsPreviewPosSegRect_, posItems, act, hov, pre, palette_, uiCaptionFont_, dpi,
                -1.0f, -1, static_cast<float>(previewPosAnimPos_), previewPosAnimFromIndex_);
        }

        drawRowDivider(settingsRailPosRowY_ - 1);

        drawRowLabel(settingsRailPosRowY_, rowH, settingsRailPosSegRect_.left - px::dpiScale(12, dpi),
            tr(L"\u201C\u60AC\u6D6E\u680F\u201D\u4F4D\u7F6E", L"Floating Bar"));
        {
            const std::vector<px::SegmentedItem> railItems = {
                {tr(L"\u5C45\u5DE6", L"Left"), px::Icon::None},
                {tr(L"\u5C45\u53F3", L"Right"), px::Icon::None},
                {tr(L"\u5E95\u90E8", L"Bottom"), px::Icon::None},
            };
            const int act = static_cast<int>(settings_.railPosition);
            int hov = -1, pre = -1;
            if (settingsHoverId_ >= static_cast<int>(ID_RAIL_POS_LEFT) &&
                settingsHoverId_ <= static_cast<int>(ID_RAIL_POS_BOTTOM))
                hov = settingsHoverId_ - static_cast<int>(ID_RAIL_POS_LEFT);
            if (settingsPressId_ >= static_cast<int>(ID_RAIL_POS_LEFT) &&
                settingsPressId_ <= static_cast<int>(ID_RAIL_POS_BOTTOM))
                pre = settingsPressId_ - static_cast<int>(ID_RAIL_POS_LEFT);
            px::drawSegmentedControl(dc, settingsRailPosSegRect_, railItems, act, hov, pre, palette_, uiCaptionFont_, dpi,
                -1.0f, -1, static_cast<float>(railPosAnimPos_), railPosAnimFromIndex_);
        }
        }

        if (isVis(settingsCard3Rect_)) {
        px::drawCard(dc, settingsCard3Rect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
        {
            const bool hov = settingsHoverId_ == static_cast<int>(ID_SETTINGS_OPEN_HOTKEYS);
            const bool pre = settingsPressId_ == static_cast<int>(ID_SETTINGS_OPEN_HOTKEYS) && hov;
            if (hov || pre) {
                px::fillRoundRect(dc, settingsHotkeysEntryRowRect_, switchRowR,
                    blendColor(palette_.cardBg, palette_.onSurface, pre ? 0.08f : 0.045f));
            }
            const int chevSz = px::dpiScale(16, dpi);
            const int chevL = colR - cardPad - chevSz;
            const int chevTop = (settingsHotkeysEntryRowRect_.top + settingsHotkeysEntryRowRect_.bottom - chevSz) / 2;
            px::drawIcon(dc, RECT{chevL, chevTop, chevL + chevSz, chevTop + chevSz},
                px::Icon::ChevronRight, (hov || pre) ? palette_.onSurface : palette_.onSurfaceVariant, 1.85f);

            const bool hasBadge = settingsHotkeysEntryBadgeRect_.right > settingsHotkeysEntryBadgeRect_.left;
            if (hasBadge) {
                drawHotkeyStatusBadge(settingsHotkeysEntryBadgeRect_);
            }
            const int labelRight = (hasBadge ? settingsHotkeysEntryBadgeRect_.left : chevL) - px::dpiScale(12, dpi);
            drawRowLabel(settingsHotkeysEntryRowRect_.top,
                settingsHotkeysEntryRowRect_.bottom - settingsHotkeysEntryRowRect_.top,
                labelRight, tr(L"\u5FEB\u6377\u952E", L"Shortcuts"));
        }
        }
    } else if (settingsSubPage_ == SettingsSubPage::Palette) {
        const auto& presets = accentPresets();
        const size_t activeIdx = std::min(static_cast<size_t>(std::max(0, settings_.accentIndex)), kAccentPresetCount - 1);
        const std::wstring_view activeName = accentPresetName(presets[activeIdx], uiLanguage());

        if (isVis(settingsSubTitleRect_)) {
            drawSubPageBackButton();
            if (settingsSubTitleRect_.right > settingsSubTitleRect_.left) {
                px::drawText(dc, settingsSubTitleRect_, tr(L"\u914D\u8272", L"Color"),
                    palette_.onSurface, displayFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }
            if (settingsPaletteHeaderBadgeRect_.right > settingsPaletteHeaderBadgeRect_.left) {
                px::fillRoundRect(dc, settingsPaletteHeaderBadgeRect_, chipR, palette_.secondaryContainer);
                px::drawText(dc, settingsPaletteHeaderBadgeRect_, activeName, palette_.onSecondaryContainer,
                    uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
            }
        }

        const float tileR = apple::concentricRadius(cardR, static_cast<float>(rowInset),
            px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));
        if (isVis(settingsCard3Rect_)) {
        px::drawCard(dc, settingsCard3Rect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
        if (!sysAccentPreviewValid_) {
            sysAccentPreview_ = buildMaterialPalette(readSystemAccent(), false);
            sysAccentPreviewValid_ = true;
        }
        const MaterialPalette& sysPreview = sysAccentPreview_;
        for (size_t i = 0; i < kAccentPresetCount; ++i) {
            const RECT& trc = settingsSwatchTileRects_[i];
            if (!isVis(trc)) continue;
            const bool sel = (settings_.accentIndex == static_cast<int>(i));
            const bool hov = (settingsHoverId_ == static_cast<int>(ID_ACCENT_BASE + i));
            const bool pre = (settingsPressId_ == static_cast<int>(ID_ACCENT_BASE + i)) && hov;

            COLORREF tileFill = blendColor(palette_.cardBg, palette_.surfaceContainer, palette_.dark ? 0.42f : 0.36f);
            COLORREF tileStroke = palette_.outlineVariant;
            BYTE strokeAlpha = palette_.dark ? 80 : 95;
            float strokeW = 1.0f;
            if (sel) {
                tileFill = blendColor(palette_.cardBg, palette_.primaryContainer, palette_.dark ? 0.36f : 0.44f);
                if (pre) tileFill = blendColor(tileFill, palette_.primary, 0.10f);
                else if (hov) tileFill = blendColor(tileFill, palette_.primary, 0.05f);
                tileStroke = palette_.primary;
                strokeAlpha = 220;
                strokeW = 1.5f;
            } else if (pre) {
                tileFill = blendColor(palette_.cardBg, palette_.onSurface, 0.09f);
                strokeAlpha = 140;
            } else if (hov) {
                tileFill = blendColor(palette_.cardBg, palette_.onSurface, 0.05f);
                strokeAlpha = 135;
            }
            px::fillStrokeRoundRectAlpha(dc, trc, tileR, tileFill, 255, tileStroke, strokeAlpha, strokeW);

            const COLORREF topC = (i == 0) ? sysPreview.primaryContainer : presets[i].swatchTop;
            const COLORREF blC = (i == 0) ? sysPreview.secondaryContainer : presets[i].swatchBottomLeft;
            const COLORREF brC = (i == 0) ? sysPreview.primary : presets[i].swatchBottomRight;
            px::drawPixelSwatch(dc, settingsSwatchRects_[i], topC, blC, brC, sel, palette_, dpi);

            RECT cap{trc.left + px::dpiScale(6, dpi), settingsSwatchRects_[i].bottom + px::dpiScale(10, dpi),
                trc.right - px::dpiScale(6, dpi), trc.bottom - px::dpiScale(8, dpi)};
            const COLORREF capFg = sel ? palette_.primary : (hov ? palette_.onSurface : palette_.onSurfaceVariant);
            px::drawText(dc, cap, accentPresetName(presets[i], uiLanguage()), capFg,
                sel ? uiSmallBoldFont_ : uiSmallFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        }
        }

        if (isVis(settingsPalettePreviewCardRect_)) {
            px::drawCard(dc, settingsPalettePreviewCardRect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
            const int innerPad = px::dpiScale(kCardPadDp, dpi);
            const int hdrY = settingsPalettePreviewCardRect_.top + px::dpiScale(14, dpi);
            const int hdrLineH = px::dpiScale(22, dpi);
            const std::wstring modeMeta = std::wstring(palette_.dark
                ? tr(L"\u6DF1\u8272", L"Dark")
                : tr(L"\u6D45\u8272", L"Light")) + L" \u00B7 " + std::wstring(activeName);
            const int metaW = px::measureTextWidth(dc, modeMeta, uiCaptionFont_);
            px::drawText(dc, RECT{colL + innerPad, hdrY, colR - innerPad - metaW - px::dpiScale(10, dpi), hdrY + hdrLineH},
                tr(L"\u5B9E\u65F6\u9884\u89C8", L"Live Preview"), palette_.onSurface, uiMediumFont_,
                DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            px::drawText(dc, RECT{colR - innerPad - metaW, hdrY, colR - innerPad, hdrY + hdrLineH},
                modeMeta, palette_.onSurfaceVariant, uiCaptionFont_, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);

            struct RoleChip {
                const wchar_t* label;
                COLORREF bg;
                COLORREF fg;
            };
            const RoleChip roles[4] = {
                {tr(L"\u4E3B\u8272", L"Primary"), palette_.primary, palette_.onPrimary},
                {tr(L"\u4E3B\u5BB9\u5668", L"Container"), palette_.primaryContainer, palette_.onPrimaryContainer},
                {tr(L"\u6B21\u5BB9\u5668", L"Secondary"), palette_.secondaryContainer, palette_.onSecondaryContainer},
                {tr(L"\u5F3A\u8C03\u8272", L"Tertiary"), palette_.tertiaryContainer, palette_.onTertiaryContainer},
            };
            const int chipTop = hdrY + hdrLineH + px::dpiScale(12, dpi);
            const int chipH = px::dpiScale(44, dpi);
            const int chipGap = px::dpiScale(10, dpi);
            const int availChipW = std::max(px::dpiScale(120, dpi), (colR - innerPad) - (colL + innerPad));
            const int chipW = std::max(px::dpiScale(30, dpi), (availChipW - chipGap * 3) / 4);
            for (int i = 0; i < 4; ++i) {
                const int cx0 = colL + innerPad + i * (chipW + chipGap);
                const int cx1 = (i == 3) ? (colR - innerPad) : (cx0 + chipW);
                RECT cr{cx0, chipTop, cx1, chipTop + chipH};
                px::fillRoundRect(dc, cr, tileR, roles[i].bg);
                px::drawText(dc, cr, roles[i].label, roles[i].fg, uiCaptionFont_,
                    DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }
        }
    } else if (settingsSubPage_ == SettingsSubPage::Fonts) {
        if (isVis(settingsSubTitleRect_)) {
            drawSubPageBackButton();
            if (settingsSubTitleRect_.right > settingsSubTitleRect_.left) {
                px::drawText(dc, settingsSubTitleRect_, tr(L"\u5B57\u4F53", L"Font"),
                    palette_.onSurface, displayFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }
            if (settingsFontsResetAllRect_.right > settingsFontsResetAllRect_.left) {
                const std::wstring_view resetLabel = tr(L"\u6062\u590D\u9ED8\u8BA4", L"Reset Defaults");
                const bool enabled = !settings_.fonts.isAllDefault();
                const bool hov = enabled && settingsHoverId_ == static_cast<int>(ID_FONT_RESET_ALL);
                const bool pre = enabled && settingsPressId_ == static_cast<int>(ID_FONT_RESET_ALL);
                if (enabled) {
                    const COLORREF bg = pre
                        ? blendColor(palette_.cardBg, palette_.primary, 0.16f)
                        : (hov ? blendColor(palette_.cardBg, palette_.primary, 0.09f) : palette_.cardBg);
                    const COLORREF stroke = hov ? palette_.primary : palette_.outlineVariant;
                    px::fillStrokeRoundRect(dc, settingsFontsResetAllRect_, chipR, bg, stroke, 1.0f);
                    px::drawText(dc, settingsFontsResetAllRect_, resetLabel, palette_.primary,
                        uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
                } else {
                    if (acrylicBackdrop_) {
                        px::fillStrokeRoundRectAlpha(dc, settingsFontsResetAllRect_, chipR,
                            palette_.cardBg, 115, palette_.outlineVariant, 90, 1.0f);
                    } else {
                        px::fillStrokeRoundRect(dc, settingsFontsResetAllRect_, chipR, palette_.cardBg,
                            blendColor(palette_.cardBg, palette_.outlineVariant, 0.45f), 1.0f);
                    }
                    px::drawText(dc, settingsFontsResetAllRect_, resetLabel,
                        blendColor(palette_.cardBg, palette_.onSurfaceVariant, 0.50f),
                        uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
                }
            }
        }

        if (isVis(settingsFontPreviewCardRect_)) {
            px::drawCard(dc, settingsFontPreviewCardRect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
            paintFontLivePreview(dc, settingsFontPreviewCanvasRect_, dpi);
        }

        if (isVis(settingsFontListCardRect_)) {
        px::drawCard(dc, settingsFontListCardRect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);

        if (isVis(settingsFontCatSegRect_)) {
            std::vector<px::SegmentedItem> catItems;
            catItems.reserve(kFontCategoryCount);
            const int act = static_cast<int>(fontCategory_);
            int hov = -1;
            int pre = -1;
            for (size_t i = 0; i < kFontCategoryCount; ++i) {
                catItems.push_back({fontCategoryLabel(static_cast<FontCategory>(i), eng), px::Icon::None});
                if (settingsHoverId_ == static_cast<int>(ID_FONT_CAT_BASE + i)) hov = static_cast<int>(i);
                if (settingsPressId_ == static_cast<int>(ID_FONT_CAT_BASE + i)) pre = static_cast<int>(i);
            }
                px::drawSegmentedControl(dc, settingsFontCatSegRect_, catItems, act, hov, pre,
                palette_, uiCaptionFont_, dpi, -1.0f, -1,
                static_cast<float>(fontCatAnimPos_), fontCatAnimFromIndex_,
                nullptr);
        }

        if (settingsFontMathTipRect_.bottom > settingsFontMathTipRect_.top &&
            isVis(settingsFontMathTipRect_)) {
            px::drawText(dc, settingsFontMathTipRect_,
                tr(L"\u63D0\u793A\uFF1A\u5B89\u88C5 Latin Modern Math / STIX Two Math \u7B49\u6570\u5B66\u5B57\u4F53\u540E\u5C06\u81EA\u52A8\u8BC6\u522B\uFF0C\u7F3A\u5931\u7B26\u53F7\u4F1A\u81EA\u52A8\u56DE\u9000\u81F3 Cambria Math",
                   L"Tip: Install Latin Modern Math or STIX Two Math for more math styles; missing symbols auto-fallback to Cambria Math"),
                palette_.onSurfaceVariant, uiCaptionFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        }

        const int checkSz = px::dpiScale(15, dpi);
        const int checkSlot = px::dpiScale(22, dpi);
        for (size_t ri = 0; ri < fontRows_.size(); ++ri) {
            const auto& row = fontRows_[ri];
            if (!isVis(row.rowRect)) continue;

            const bool hov = (settingsHoverId_ == static_cast<int>(row.id));
            const bool pre = (settingsPressId_ == static_cast<int>(row.id)) && hov;

            if (row.selected) {
                COLORREF fill = blendColor(palette_.cardBg, palette_.primaryContainer, palette_.dark ? 0.36f : 0.48f);
                if (pre) fill = blendColor(fill, palette_.primary, 0.10f);
                else if (hov) fill = blendColor(fill, palette_.primary, 0.05f);
                px::fillRoundRect(dc, row.rowRect, switchRowR, fill);
            } else if (hov || pre) {
                px::fillRoundRect(dc, row.rowRect, switchRowR,
                    blendColor(palette_.cardBg, palette_.onSurface, pre ? 0.08f : 0.045f));
            }

            if (ri + 1 < fontRows_.size()) {
                drawRowDivider(row.rowRect.bottom);
            }

            const int rowCy = (row.rowRect.top + row.rowRect.bottom) / 2;
            int leftX = colL + cardPad;

            if (row.selected) {
                px::drawIcon(dc,
                    RECT{leftX, rowCy - checkSz / 2, leftX + checkSz, rowCy - checkSz / 2 + checkSz},
                    px::Icon::Check, palette_.primary, 2.0f);
            }
            leftX += checkSlot;

            int labelRight = colR - cardPad;

            const wchar_t* tag = nullptr;
            if (!row.familyName.empty()) {
                if (fontCategory_ == FontCategory::Math && row.isOpenTypeMath) {
                    tag = tr(L"\u6570\u5B66\u4E13\u7528", L"Math");
                } else if (fontCategory_ == FontCategory::Code && row.isDedicatedCode) {
                    tag = tr(L"\u4EE3\u7801\u4E13\u7528", L"Code");
                }
            }
            if (tag) {
                const int tagW = px::measureTextWidth(dc, tag, uiCaptionFont_) + px::dpiScale(14, dpi);
                const int tagH = px::dpiScale(20, dpi);
                if (labelRight - tagW >= leftX + px::dpiScale(90, dpi)) {
                    RECT tagRc{labelRight - tagW, rowCy - tagH / 2, labelRight, rowCy - tagH / 2 + tagH};
                    px::fillRoundRect(dc, tagRc, chipR, palette_.tertiaryContainer);
                    px::drawText(dc, tagRc, tag, palette_.onTertiaryContainer, uiCaptionFont_,
                        DT_CENTER | DT_SINGLELINE | DT_VCENTER);
                    labelRight = tagRc.left - px::dpiScale(8, dpi);
                }
            }

            const COLORREF nameFg = row.selected ? palette_.primary : palette_.onSurface;
            if (!row.subLabel.empty() && labelRight > leftX + px::dpiScale(80, dpi)) {
                RECT mainRc{leftX, row.rowRect.top + px::dpiScale(5, dpi), labelRight, rowCy + px::dpiScale(2, dpi)};
                RECT subRc{leftX, rowCy + px::dpiScale(1, dpi), labelRight, row.rowRect.bottom - px::dpiScale(4, dpi)};
                px::drawText(dc, mainRc, row.displayName, nameFg,
                    row.selected ? uiMediumBoldFont_ : uiMediumFont_,
                    DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
                px::drawText(dc, subRc, row.subLabel, palette_.onSurfaceVariant, uiCaptionFont_,
                    DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            } else if (labelRight > leftX + px::dpiScale(24, dpi)) {
                px::drawText(dc, RECT{leftX, row.rowRect.top, labelRight, row.rowRect.bottom},
                    row.displayName, nameFg,
                    row.selected ? uiMediumBoldFont_ : uiMediumFont_,
                    DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }
        }
        }
    } else {
        if (isVis(settingsSubTitleRect_)) {
            drawSubPageBackButton();

            if (settingsSubTitleRect_.right > settingsSubTitleRect_.left) {
                px::drawText(dc, settingsSubTitleRect_, tr(L"\u5FEB\u6377\u952E", L"Shortcuts"),
                    palette_.onSurface, displayFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }

            drawHotkeyStatusBadge(settingsHkStatusBadgeRect_);

            if (settingsHkResetAllRect_.right > settingsHkResetAllRect_.left) {
                const std::wstring_view resetLabel = tr(L"\u6062\u590D\u9ED8\u8BA4", L"Reset Defaults");
                const bool enabled = customCount > 0;
                const bool hov = enabled && settingsHoverId_ == static_cast<int>(ID_HK_RESET_ALL);
                const bool pre = enabled && settingsPressId_ == static_cast<int>(ID_HK_RESET_ALL);
                if (enabled) {
                    const COLORREF bg = pre
                        ? blendColor(palette_.cardBg, palette_.primary, 0.16f)
                        : (hov ? blendColor(palette_.cardBg, palette_.primary, 0.09f) : palette_.cardBg);
                    const COLORREF stroke = hov ? palette_.primary : palette_.outlineVariant;
                    px::fillStrokeRoundRect(dc, settingsHkResetAllRect_, chipR, bg, stroke, 1.0f);
                    px::drawText(dc, settingsHkResetAllRect_, resetLabel, palette_.primary,
                        uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
                } else {
                    if (acrylicBackdrop_) {
                        px::fillStrokeRoundRectAlpha(dc, settingsHkResetAllRect_, chipR,
                            palette_.cardBg, 115, palette_.outlineVariant, 90, 1.0f);
                    } else {
                        px::fillStrokeRoundRect(dc, settingsHkResetAllRect_, chipR, palette_.cardBg,
                            blendColor(palette_.cardBg, palette_.outlineVariant, 0.45f), 1.0f);
                    }
                    px::drawText(dc, settingsHkResetAllRect_, resetLabel,
                        blendColor(palette_.cardBg, palette_.onSurfaceVariant, 0.50f),
                        uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
                }
            }
        }

        if (isVis(settingsCard3Rect_)) {
        px::drawCard(dc, settingsCard3Rect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);

        if (isVis(settingsHkFilterSegRect_) && !hotkeyFilterChips_.empty()) {
            std::vector<px::SegmentedItem> filterItems;
            filterItems.reserve(hotkeyFilterChips_.size());
            int act = 0;
            int hov = -1;
            int pre = -1;
            for (size_t i = 0; i < hotkeyFilterChips_.size(); ++i) {
                const auto& chip = hotkeyFilterChips_[i];
                filterItems.push_back({chip.label, px::Icon::None});
                if (hotkeyFilter_ == chip.filter) act = static_cast<int>(i);
                if (settingsHoverId_ == static_cast<int>(chip.id)) hov = static_cast<int>(i);
                if (settingsPressId_ == static_cast<int>(chip.id)) pre = static_cast<int>(i);
            }
            px::drawSegmentedControl(dc, settingsHkFilterSegRect_, filterItems, act, hov, pre,
                palette_, uiCaptionFont_, dpi, -1.0f, -1,
                static_cast<float>(hkFilterAnimPos_), hkFilterAnimFromIndex_,
                &hotkeyFilterSegWeights_);
        }

        for (size_t gi = 0; gi < hotkeyGroupHeaders_.size(); ++gi) {
            const auto& gh = hotkeyGroupHeaders_[gi];
            if (!isVis(gh.rect)) continue;
            if (gi > 0) {
                drawRowDivider(gh.rect.top - px::dpiScale(4, dpi));
            }
            px::drawText(dc, gh.rect, HotkeyManager::categoryLabel(gh.category, eng),
                palette_.primary, uiCaptionFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        }

        const int iconDrawSz = px::dpiScale(13, dpi);
        for (size_t ri = 0; ri < hotkeyRows_.size(); ++ri) {
            const auto& row = hotkeyRows_[ri];
            if (!isVis(row.rowRect)) continue;

            const HotkeySpec* sp = HotkeyManager::specFor(row.action);
            if (!sp) continue;

            const UINT idx = static_cast<UINT>(row.action);
            const int idRec = static_cast<int>(ID_HK_RECORD_BASE + idx);
            const int idClr = static_cast<int>(ID_HK_CLEAR_BASE + idx);
            const int idRst = static_cast<int>(ID_HK_RESET_BASE + idx);
            const int idRes = static_cast<int>(ID_HK_RESOLVE_BASE + idx);

            const bool isRecording = (recordingAction_ == row.action);
            const bool rowActiveHover = (settingsHoverId_ == idRec || settingsHoverId_ == idClr ||
                settingsHoverId_ == idRst || settingsHoverId_ == idRes);

            if (isRecording) {
                px::fillRoundRect(dc, row.rowRect, switchRowR,
                    blendColor(palette_.cardBg, palette_.primaryContainer, palette_.dark ? 0.42f : 0.55f));
            } else if (row.hasConflict) {
                px::fillRoundRect(dc, row.rowRect, switchRowR,
                    blendColor(palette_.cardBg, palette_.errorContainer, palette_.dark ? 0.30f : 0.48f));
            } else if (rowActiveHover) {
                px::fillRoundRect(dc, row.rowRect, switchRowR,
                    blendColor(palette_.cardBg, palette_.onSurface, 0.04f));
            }

            if (ri + 1 < hotkeyRows_.size()) {
                const auto* nextSp = HotkeyManager::specFor(hotkeyRows_[ri + 1].action);
                if (nextSp && nextSp->category == sp->category) {
                    drawRowDivider(row.rowRect.bottom);
                }
            }

            int rightCtrlLeft = row.keycapRect.left;
            if (row.clearRect.right > row.clearRect.left) rightCtrlLeft = std::min(rightCtrlLeft, static_cast<int>(row.clearRect.left));
            if (row.resetRect.right > row.resetRect.left) rightCtrlLeft = std::min(rightCtrlLeft, static_cast<int>(row.resetRect.left));
            if (row.resolveRect.right > row.resolveRect.left) rightCtrlLeft = std::min(rightCtrlLeft, static_cast<int>(row.resolveRect.left));

            int labelLeft = colL + cardPad;
            const int labelRight = rightCtrlLeft - px::dpiScale(10, dpi);
            if (labelRight > labelLeft + px::dpiScale(24, dpi)) {
                if (row.isCustomized) {
                    const float dotR = px::dpiScaleF(3.0f, dpi);
                    const float dotY = row.hasConflict
                        ? static_cast<float>(row.rowRect.top + px::dpiScale(18, dpi))
                        : static_cast<float>((row.rowRect.top + row.rowRect.bottom) / 2);
                    px::fillCircle(dc, static_cast<float>(labelLeft) + dotR, dotY, dotR,
                        row.hasConflict ? palette_.error : palette_.primary);
                    labelLeft += px::dpiScale(11, dpi);
                }
                const wchar_t* actionTitle = HotkeyManager::actionLabel(sp->action, eng);
                if (row.hasConflict) {
                    RECT mainLbl{labelLeft, row.rowRect.top + px::dpiScale(6, dpi),
                        labelRight, row.rowRect.top + px::dpiScale(30, dpi)};
                    RECT confLbl{labelLeft, row.rowRect.top + px::dpiScale(29, dpi),
                        labelRight, row.rowRect.bottom - px::dpiScale(5, dpi)};
                    px::drawText(dc, mainLbl, actionTitle, palette_.onSurface, uiMediumFont_,
                        DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
                    px::drawText(dc, confLbl, row.conflictText, palette_.error, uiCaptionFont_,
                        DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
                } else {
                    RECT mainLbl{labelLeft, row.rowRect.top, labelRight, row.rowRect.bottom};
                    px::drawText(dc, mainLbl, actionTitle, palette_.onSurface, uiMediumFont_,
                        DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
                }
            }

            if (row.resolveRect.right > row.resolveRect.left) {
                const bool hov = (settingsHoverId_ == idRes);
                const bool pre = (settingsPressId_ == idRes);
                const COLORREF fill = pre
                    ? palette_.error
                    : (hov ? palette_.errorContainer : palette_.cardBg);
                const COLORREF fg = pre ? palette_.onError : (hov ? palette_.onErrorContainer : palette_.error);
                px::fillStrokeRoundRect(dc, row.resolveRect, chipR, fill, palette_.error, 1.0f);
                px::drawText(dc, row.resolveRect, tr(L"\u4FDD\u7559\u6B64\u9879", L"Keep this"), fg, uiCaptionFont_,
                    DT_CENTER | DT_SINGLELINE | DT_VCENTER);
            }

            auto drawSmallIconBtn = [&](const RECT& r, int btnId, px::Icon icon) {
                if (r.right <= r.left) return;
                const bool hov = (settingsHoverId_ == btnId);
                const bool pre = (settingsPressId_ == btnId);
                if (hov || pre) {
                    px::fillRoundRect(dc, r, chipR,
                        blendColor(palette_.cardBg, palette_.onSurface, pre ? 0.14f : 0.08f));
                }
                const int icx = (r.left + r.right) / 2;
                const int icy = (r.top + r.bottom) / 2;
                const COLORREF ic = (hov || pre) ? palette_.onSurface : palette_.onSurfaceVariant;
                px::drawIcon(dc, RECT{icx - iconDrawSz / 2, icy - iconDrawSz / 2,
                    icx - iconDrawSz / 2 + iconDrawSz, icy - iconDrawSz / 2 + iconDrawSz}, icon, ic, 1.85f);
            };
            drawSmallIconBtn(row.resetRect, idRst, px::Icon::Reset);
            drawSmallIconBtn(row.clearRect, idClr, px::Icon::Close);

            {
                const KeyChord chord = hotkeys_.chordFor(row.action);
                const bool hov = (settingsHoverId_ == idRec);
                const bool pre = (settingsPressId_ == idRec);

                std::wstring keyText;
                COLORREF fill = palette_.toolbarBg;
                COLORREF stroke = palette_.outlineVariant;
                COLORREF fg = palette_.onSurface;
                float strokeW = 1.0f;

                if (isRecording) {
                    keyText = (recordingPreviewMods_ != kModNone)
                        ? (HotkeyManager::formatModifiersPrefix(recordingPreviewMods_) + L"...")
                        : std::wstring(tr(L"\u6309\u4E0B\u6309\u952E...", L"Press keys..."));
                    fill = palette_.primaryContainer;
                    stroke = palette_.primary;
                    fg = palette_.onPrimaryContainer;
                    strokeW = 1.5f;
                } else if (row.hasConflict) {
                    keyText = HotkeyManager::formatChord(chord);
                    fill = palette_.errorContainer;
                    stroke = palette_.error;
                    fg = palette_.onErrorContainer;
                    strokeW = 1.5f;
                    if (pre) fill = blendColor(fill, fg, 0.14f);
                    else if (hov) fill = blendColor(fill, fg, 0.07f);
                } else if (chord.empty()) {
                    keyText = tr(L"\u672A\u8BBE\u7F6E", L"Unset");
                    fill = (hov || pre)
                        ? blendColor(palette_.cardBg, palette_.onSurface, pre ? 0.10f : 0.05f)
                        : palette_.cardBg;
                    stroke = hov ? palette_.outline : palette_.outlineVariant;
                    fg = hov ? palette_.onSurface : palette_.onSurfaceVariant;
                } else if (row.isCustomized) {
                    keyText = HotkeyManager::formatChord(chord);
                    fill = palette_.secondaryContainer;
                    stroke = hov ? palette_.primary : palette_.outlineVariant;
                    fg = palette_.onSecondaryContainer;
                    if (pre) fill = blendColor(fill, fg, 0.14f);
                    else if (hov) fill = blendColor(fill, fg, 0.07f);
                } else {
                    keyText = HotkeyManager::formatChord(chord);
                    fill = palette_.toolbarBg;
                    stroke = hov ? palette_.outline : palette_.outlineVariant;
                    fg = palette_.onSurface;
                    if (pre) fill = blendColor(fill, fg, 0.13f);
                    else if (hov) fill = blendColor(fill, fg, 0.06f);
                }

                px::fillStrokeRoundRect(dc, row.keycapRect, chipR, fill, stroke, strokeW);
                px::drawText(dc, row.keycapRect, keyText, fg, uiCaptionFont_,
                    DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }
        }
        }
    }
    }

    if (settingsScrollThumbRect_.bottom > settingsScrollThumbRect_.top &&
        rectsIntersect(dirty, settingsScrollThumbRect_)) {
        const float thumbR = static_cast<float>(settingsScrollThumbRect_.right - settingsScrollThumbRect_.left) * 0.5f;
        if (acrylicBackdrop_) {
            px::fillRoundRectAlpha(dc, settingsScrollThumbRect_, thumbR, palette_.onSurface,
                draggingSettingsScroll_ ? 132 : 76);
        } else {
            const COLORREF thumbCol = draggingSettingsScroll_
                ? blendColor(palette_.canvasBg, palette_.onSurface, 0.48f)
                : blendColor(palette_.canvasBg, palette_.onSurface, 0.24f);
            px::fillRoundRect(dc, settingsScrollThumbRect_, thumbR, thumbCol);
        }
    }
}

void Application::paintSettingsTransition(HDC dc, const RECT& client) {
    const int dpi = px::windowDpi(settingsPage_ ? settingsPage_ : window_);
    paintWindowBackdrop(dc, client);
    const int W = client.right;
    const int H = client.bottom;
    if (W <= 0 || H <= 0) return;

    const double t = std::clamp(subPageAnimPos_, 0.0, 1.0);
    const double rootSlide = std::clamp(static_cast<double>(W) * 0.08,
        static_cast<double>(px::dpiScale(36, dpi)), static_cast<double>(px::dpiScale(64, dpi)));
    const double subSlide = std::clamp(static_cast<double>(W) * 0.16,
        static_cast<double>(px::dpiScale(68, dpi)), static_cast<double>(px::dpiScale(128, dpi)));

    const int rootOffsetX = -static_cast<int>(std::lround(rootSlide * t));
    const int subOffsetX = static_cast<int>(std::lround(subSlide * (1.0 - t)));

    const double rootAlphaF = std::clamp(1.0 - t * 1.35, 0.0, 1.0);
    const double subAlphaF = std::clamp((t - 0.08) / 0.82, 0.0, 1.0);
    const BYTE rootAlpha = static_cast<BYTE>(std::lround(rootAlphaF * 255.0));
    const BYTE subAlpha = static_cast<BYTE>(std::lround(subAlphaF * 255.0));

    if (rootAlpha > 0) {
        settingsRootSnap_.compositeOnto(dc, W, H, rootOffsetX, 0, settingsSnapW_, settingsSnapH_, rootAlpha);
    }
    if (subAlpha > 0) {
        settingsSubSnap_.compositeOnto(dc, W, H, subOffsetX, 0, settingsSnapW_, settingsSnapH_, subAlpha);
    }
}

// ----------------------------------------------------------------------------
// [SECTION:SETTINGS_WNDPROC_AND_SCROLL] Settings window input, smooth scroll, and buffer trim
// ----------------------------------------------------------------------------

LRESULT Application::handleSettings(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE: {
        if (subPageAnimActive_) stopSubPageAnimation(true);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        layoutSettings(rc);
        const int maxScroll = settingsMaxScroll();
        if (settingsScrollY_ > maxScroll) {
            settingsScrollY_ = maxScroll;
            updateSettingsScrollbarGeometry(rc.right, rc.bottom);
        }
        if (settingsSmoothActive_) {
            settingsSmoothTargetY_ = std::clamp(settingsSmoothTargetY_, 0.0, static_cast<double>(maxScroll));
            settingsSmoothCurY_ = std::clamp(settingsSmoothCurY_, 0.0, static_cast<double>(maxScroll));
        }
        settingsBufContentValid_ = false;
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (subPageAnimActive_) stopSubPageAnimation(true);
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta == 0) return 0;
        UINT wheelLines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &wheelLines, 0);
        if (wheelLines == 0) return 0;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int dpi = px::windowDpi(hwnd);
        const double notchPx = (wheelLines == WHEEL_PAGESCROLL)
            ? std::max(48.0, static_cast<double>(rc.bottom) * 0.85)
            : static_cast<double>(px::dpiScale(32, dpi)) * static_cast<double>(wheelLines);
        const LONGLONG now = qpcNow();
        const bool touchpadLike = std::abs(delta) < WHEEL_DELTA &&
            qpcSeconds(settingsLastWheelQpc_, now) < 0.08;
        settingsLastWheelQpc_ = now;
        smoothScrollSettingsBy(-(static_cast<double>(delta) / WHEEL_DELTA) * notchPx, touchpadLike);
        return 0;
    }
    case WM_TIMER:
        if (wParam == TIMER_SETTINGS_BUF_TRIM) {
            KillTimer(hwnd, TIMER_SETTINGS_BUF_TRIM);
            settingsBufClean_ = false;
            settingsBufContentValid_ = false;
            settingsBuffer_.reset();
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_SETTINGS_BUF_TRIM);
        settingsBufContentValid_ = false;
        settingsScrollDragPending_ = false;
        cancelSettingsSmoothScroll();
        stopThemeAnimation();
        stopBackdropAnimation();
        stopLangAnimation();
        stopPreviewPosAnimation();
        stopRailPosAnimation();
        stopHkFilterAnimation();
        stopFontCatAnimation();
        stopSubPageAnimation(true);
        stopSwitchAnimations(true);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && (settingsHoverId_ != 0 || draggingSettingsScroll_)) {
            SetCursor(LoadCursorW(nullptr, draggingSettingsScroll_ ? IDC_ARROW : IDC_HAND));
            return TRUE;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_MOUSEMOVE: {
        if (draggingSettingsScroll_) {
            MSG nextMsg{};
            while (PeekMessageW(&nextMsg, hwnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {
                lParam = nextMsg.lParam;
            }
            const int y = GET_Y_LPARAM(lParam);
            const int trackH = static_cast<int>(settingsScrollTrackRect_.bottom - settingsScrollTrackRect_.top);
            const int thumbH = static_cast<int>(settingsScrollThumbRect_.bottom - settingsScrollThumbRect_.top);
            const int travel = std::max(1, trackH - thumbH);
            const int maxS = settingsMaxScroll();
            const int desiredTop = std::clamp(y - settingsScrollDragOffset_ - static_cast<int>(settingsScrollTrackRect_.top), 0, travel);
            cancelSettingsSmoothScroll();
            settingsScrollDragTargetY_ = static_cast<int>(std::lround(static_cast<double>(desiredTop) * maxS / travel));
            settingsScrollDragPending_ = true;
            vsyncClock_.requestOneShot();
            return 0;
        }
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        const int hit = hitTestSettingsId(x, y);
        if (hit != settingsHoverId_) {
            const int prevHover = settingsHoverId_;
            settingsHoverId_ = hit;
            if (settingsPressId_ != 0) {
                setSwitchPressedState(hit == settingsPressId_ ? settingsPressId_ : 0);
            }
            if (!subPageAnimActive_) {
                invalidateSettingsId(prevHover);
                invalidateSettingsId(hit);
            }
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (!draggingSettingsScroll_ && (settingsHoverId_ != 0 || settingsPressId_ != 0)) {
            const int prevHover = settingsHoverId_;
            const int prevPress = settingsPressId_;
            settingsHoverId_ = 0;
            settingsPressId_ = 0;
            setSwitchPressedState(0);
            if (!subPageAnimActive_) {
                invalidateSettingsId(prevHover);
                if (prevPress != prevHover) invalidateSettingsId(prevPress);
            }
        }
        return 0;
    case WM_LBUTTONDOWN: {
        SetFocus(hwnd);
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (settingsScrollThumbRect_.bottom > settingsScrollThumbRect_.top && ptIn(settingsScrollTrackRect_, x, y)) {
            if (subPageAnimActive_) stopSubPageAnimation(true);
            cancelHotkeyRecording(true);
            cancelSettingsSmoothScroll();
            if (ptIn(settingsScrollThumbRect_, x, y)) {
                draggingSettingsScroll_ = true;
                settingsScrollDragOffset_ = y - static_cast<int>(settingsScrollThumbRect_.top);
                SetCapture(hwnd);
                RECT sr = settingsScrollTrackRect_;
                InflateRect(&sr, 4, 4);
                InvalidateRect(hwnd, &sr, FALSE);
            } else {
                const int trackH = static_cast<int>(settingsScrollTrackRect_.bottom - settingsScrollTrackRect_.top);
                const int thumbH = static_cast<int>(settingsScrollThumbRect_.bottom - settingsScrollThumbRect_.top);
                const int travel = std::max(1, trackH - thumbH);
                const int targetTop = std::clamp(y - thumbH / 2 - static_cast<int>(settingsScrollTrackRect_.top), 0, travel);
                setSettingsScrollY(static_cast<int>(std::lround(static_cast<double>(targetTop) * settingsMaxScroll() / travel)));
                draggingSettingsScroll_ = true;
                settingsScrollDragOffset_ = thumbH / 2;
                SetCapture(hwnd);
            }
            return 0;
        }
        const int hit = hitTestSettingsId(x, y);
        const bool isRecordHit = (hit >= static_cast<int>(ID_HK_RECORD_BASE) &&
            hit < static_cast<int>(ID_HK_RECORD_BASE + kHotkeyActionCount));
        if (recordingAction_ != HotkeyAction::None && !isRecordHit) {
            cancelHotkeyRecording(true);
        }
        if (hit != 0) {
            const int prevHover = settingsHoverId_;
            const int prevPress = settingsPressId_;
            settingsPressId_ = hit;
            settingsHoverId_ = hit;
            setSwitchPressedState(hit);
            SetCapture(hwnd);
            if (!subPageAnimActive_) {
                if (prevHover != hit) invalidateSettingsId(prevHover);
                if (prevPress != hit && prevPress != prevHover) invalidateSettingsId(prevPress);
                invalidateSettingsId(hit);
            }
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const bool wasDraggingScroll = draggingSettingsScroll_;
        const int prevHover = settingsHoverId_;
        const int wasPressed = settingsPressId_;
        draggingSettingsScroll_ = false;
        settingsPressId_ = 0;
        setSwitchPressedState(0);
        if (GetCapture() == hwnd) ReleaseCapture();
        if (wasDraggingScroll) {
            if (settingsScrollDragPending_) {
                settingsScrollDragPending_ = false;
                setSettingsScrollY(settingsScrollDragTargetY_);
            }
            if (settingsScrollTrackRect_.right > settingsScrollTrackRect_.left) {
                RECT sr = settingsScrollTrackRect_;
                InflateRect(&sr, 4, 4);
                InvalidateRect(hwnd, &sr, FALSE);
            } else {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        const int hit = hitTestSettingsId(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (!subPageAnimActive_) {
            invalidateSettingsId(wasPressed);
            if (prevHover != wasPressed) invalidateSettingsId(prevHover);
            if (hit != wasPressed && hit != prevHover) invalidateSettingsId(hit);
        }
        if (hit != 0 && hit == wasPressed) {
            handleCommand(static_cast<UINT>(hit));
        }
        return 0;
    }
    case WM_XBUTTONDOWN:
        if (GET_XBUTTON_WPARAM(wParam) == XBUTTON1 && settingsSubPage_ != SettingsSubPage::Root) {
            setSettingsSubPage(SettingsSubPage::Root);
            return TRUE;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_CAPTURECHANGED:
        if (draggingSettingsScroll_ || settingsPressId_ != 0) {
            const bool wasDrag = draggingSettingsScroll_;
            const int prevPress = settingsPressId_;
            draggingSettingsScroll_ = false;
            if (wasDrag && settingsScrollDragPending_) {
                settingsScrollDragPending_ = false;
                setSettingsScrollY(settingsScrollDragTargetY_);
            }
            settingsPressId_ = 0;
            setSwitchPressedState(0);
            if (!subPageAnimActive_) {
                if (wasDrag && settingsScrollTrackRect_.right > settingsScrollTrackRect_.left) {
                    RECT sr = settingsScrollTrackRect_;
                    InflateRect(&sr, 4, 4);
                    InvalidateRect(hwnd, &sr, FALSE);
                }
                invalidateSettingsId(prevPress);
            }
        }
        return 0;
    case WM_KEYDOWN: {
        if (recordingAction_ != HotkeyAction::None) return 0;
        if (subPageAnimActive_) stopSubPageAnimation(true);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int dpi = px::windowDpi(hwnd);
        const double lineStep = static_cast<double>(px::dpiScale(48, dpi));
        const double pageStep = std::max(80.0, static_cast<double>(rc.bottom) * 0.82);
        switch (wParam) {
        case VK_DOWN: smoothScrollSettingsBy(lineStep, false); return 0;
        case VK_UP: smoothScrollSettingsBy(-lineStep, false); return 0;
        case VK_NEXT: smoothScrollSettingsBy(pageStep, false); return 0;
        case VK_PRIOR: smoothScrollSettingsBy(-pageStep, false); return 0;
        case VK_HOME: cancelSettingsSmoothScroll(); setSettingsScrollY(0); return 0;
        case VK_END: cancelSettingsSmoothScroll(); setSettingsScrollY(settingsMaxScroll()); return 0;
        default: break;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC rawDc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const RECT dirty = ps.rcPaint;
        if (dirty.right > dirty.left && dirty.bottom > dirty.top && rc.right > 0 && rc.bottom > 0) {
            if (!settingsLayoutValid_) {
                layoutSettings(rc);
            }
            const int dy = settingsScrollY_ - settingsBufScrollY_;
            const bool canScrollShift = settingsBufContentValid_ &&
                settingsBuffer_.hasContent() &&
                settingsBufW_ == rc.right && settingsBufH_ == rc.bottom &&
                dy != 0 && std::abs(dy) < rc.bottom &&
                !subPageAnimActive_ && !themeAnimActive_ && !backdropAnimActive_ && !langAnimActive_ &&
                !previewPosAnimActive_ && !railPosAnimActive_ && !hkFilterAnimActive_ &&
                !fontCatAnimActive_ && !switchAnimActive_ &&
                dirty.left <= 0 && dirty.top <= 0 && dirty.right >= rc.right && dirty.bottom >= rc.bottom;
            const bool alphaAware = acrylicBackdrop_ || forceOpaqueBackdropPaint_;
            if (canScrollShift && settingsBuffer_.shiftVerticalRows(dy, rc.right, rc.bottom)) {
                const int dpi = px::windowDpi(hwnd);
                const int sbLeft = std::max(0, static_cast<int>(rc.right) - px::dpiScale(16, dpi));
                const RECT band1 = (dy > 0)
                    ? RECT{0, std::max<LONG>(0, rc.bottom - dy - 2), sbLeft, rc.bottom}
                    : RECT{0, 0, sbLeft, std::min<LONG>(rc.bottom, -dy + 2)};
                const RECT band2{sbLeft, 0, rc.right, rc.bottom};
                HDC dc = settingsBuffer_.begin(rawDc, rc.right, rc.bottom, rc, alphaAware, nullptr, 0, 0, false);
                if (band1.right > band1.left && band1.bottom > band1.top) {
                    px::ScopedClip sc1(dc, band1);
                    paintSettings(dc, rc, &band1);
                }
                if (band2.right > band2.left && band2.bottom > band2.top) {
                    px::ScopedClip sc2(dc, band2);
                    paintSettings(dc, rc, &band2);
                }
                settingsBuffer_.present(rawDc, rc, false);
            } else {
                HDC dc = settingsBuffer_.begin(rawDc, rc.right, rc.bottom, dirty, alphaAware);
                if (subPageAnimActive_ && settingsSnapW_ == rc.right && settingsSnapH_ == rc.bottom) {
                    paintSettingsTransition(dc, rc);
                } else {
                    if (subPageAnimActive_) stopSubPageAnimation(true);
                    paintSettings(dc, rc, &dirty);
                }
                settingsBuffer_.present(rawDc, dirty, false);
            }
            const bool fullPaint = (dirty.left <= 0 && dirty.top <= 0 && dirty.right >= rc.right && dirty.bottom >= rc.bottom);
            const bool settingsNoControlAnims = !forceOpaqueBackdropPaint_ &&
                !subPageAnimActive_ && !themeAnimActive_ && !backdropAnimActive_ && !langAnimActive_ &&
                !previewPosAnimActive_ && !railPosAnimActive_ && !hkFilterAnimActive_ && !fontCatAnimActive_ &&
                !switchAnimActive_;
            const bool settingsIdle = settingsNoControlAnims &&
                !settingsSmoothActive_ && settingsHoverId_ == 0 && settingsPressId_ == 0 &&
                recordingAction_ == HotkeyAction::None;
            if (fullPaint) {
                settingsBufW_ = rc.right;
                settingsBufH_ = rc.bottom;
                settingsBufScrollY_ = settingsScrollY_;
                settingsBufClean_ = settingsIdle;
                settingsBufContentValid_ = settingsNoControlAnims;
            } else if (!settingsIdle) {
                settingsBufClean_ = false;
                settingsBufContentValid_ = false;
            }
            if (settingsIdle) {
                SetTimer(hwnd, TIMER_SETTINGS_BUF_TRIM, 15000, nullptr);
            } else {
                KillTimer(hwnd, TIMER_SETTINGS_BUF_TRIM);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

int Application::settingsMaxScroll() const {
    if (!settingsPage_) return 0;
    RECT rc{};
    GetClientRect(settingsPage_, &rc);
    return std::max(0, settingsContentH_ - static_cast<int>(rc.bottom));
}

void Application::setSettingsScrollY(int y) {
    if (!settingsPage_) return;
    const int clamped = std::clamp(y, 0, settingsMaxScroll());
    if (clamped == settingsScrollY_) return;
    settingsScrollY_ = clamped;
    RECT rc{};
    GetClientRect(settingsPage_, &rc);
    updateSettingsScrollbarGeometry(rc.right, rc.bottom);
    InvalidateRect(settingsPage_, nullptr, FALSE);
}

void Application::cancelSettingsSmoothScroll() {
    if (settingsSmoothActive_) {
        settingsSmoothActive_ = false;
        settingsSmoothFast_ = false;
        vsyncClock_.clearActive(kVsyncSettingsScroll);
    }
    settingsSmoothCurY_ = static_cast<double>(settingsScrollY_);
    settingsSmoothTargetY_ = settingsSmoothCurY_;
}

void Application::smoothScrollSettingsBy(double deltaPx, bool fastResponse) {
    if (!settingsPage_ || std::abs(deltaPx) < 0.01) return;
    const double maxS = static_cast<double>(settingsMaxScroll());
    if (!IsWindowVisible(settingsPage_)) {
        cancelSettingsSmoothScroll();
        setSettingsScrollY(static_cast<int>(std::lround(settingsScrollY_ + deltaPx)));
        return;
    }
    if (!settingsSmoothActive_) {
        settingsSmoothCurY_ = static_cast<double>(settingsScrollY_);
        settingsSmoothTargetY_ = settingsSmoothCurY_;
    } else {
        const double remaining = settingsSmoothTargetY_ - settingsSmoothCurY_;
        if ((remaining > 2.0 && deltaPx < 0.0) || (remaining < -2.0 && deltaPx > 0.0)) {
            settingsSmoothTargetY_ = settingsSmoothCurY_;
        }
    }
    settingsSmoothTargetY_ = std::clamp(settingsSmoothTargetY_ + deltaPx, 0.0, maxS);
    settingsSmoothFast_ = fastResponse;
    if (std::abs(settingsSmoothTargetY_ - settingsSmoothCurY_) < 0.5) {
        setSettingsScrollY(static_cast<int>(std::lround(settingsSmoothTargetY_)));
        cancelSettingsSmoothScroll();
        vsyncClock_.requestOneShot();
        return;
    }
    if (!settingsSmoothActive_) {
        settingsSmoothActive_ = true;
        const double hz = std::clamp(vsyncClock_.monitorRefreshHz(), 30.0, 500.0);
        const double framePeriod = 1.0 / hz;
        const LONGLONG now = qpcNow();
        const double sinceStep = (settingsLastStepQpc_ > 0) ? qpcSeconds(settingsLastStepQpc_, now) : framePeriod;
        if (sinceStep > 0.5 * framePeriod) {
            const double initDt = std::clamp(sinceStep, 0.002, framePeriod);
            static const LONGLONG freq = [] {
                LARGE_INTEGER f{};
                QueryPerformanceFrequency(&f);
                return f.QuadPart;
            }();
            const LONGLONG deltaTicks = std::max<LONGLONG>(
                1, static_cast<LONGLONG>(std::llround(initDt * static_cast<double>(freq))));
            settingsSmoothLastQpc_ = now - deltaTicks;
            stepSettingsSmoothScroll();
        } else {
            settingsSmoothLastQpc_ = now;
        }
        if (settingsSmoothActive_) {
            vsyncClock_.requestActive(kVsyncSettingsScroll);
        }
        vsyncClock_.requestOneShot();
    }
}

void Application::stepSettingsSmoothScroll() {
    if (!settingsSmoothActive_) {
        vsyncClock_.clearActive(kVsyncSettingsScroll);
        return;
    }
    const double maxS = static_cast<double>(settingsMaxScroll());
    settingsSmoothTargetY_ = std::clamp(settingsSmoothTargetY_, 0.0, maxS);

    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(settingsSmoothLastQpc_, now), 0.001, 0.050);
    settingsSmoothLastQpc_ = now;
    settingsLastStepQpc_ = now;

    const double diff = settingsSmoothTargetY_ - settingsSmoothCurY_;
    if (std::abs(diff) <= 0.6) {
        settingsSmoothCurY_ = settingsSmoothTargetY_;
        setSettingsScrollY(static_cast<int>(std::lround(settingsSmoothTargetY_)));
        cancelSettingsSmoothScroll();
        if (!inVsyncStep_ && settingsPage_) UpdateWindow(settingsPage_);
        return;
    }
    const double lambda = settingsSmoothFast_ ? 44.0 : 25.0;
    double step = diff * (1.0 - std::exp(-lambda * dt));
    const double minStep = std::min(std::abs(diff), 0.75 * (dt * 60.0));
    if (std::abs(step) < minStep) step = (diff > 0.0) ? minStep : -minStep;
    settingsSmoothCurY_ = std::clamp(settingsSmoothCurY_ + step, 0.0, maxS);
    setSettingsScrollY(static_cast<int>(std::lround(settingsSmoothCurY_)));
    if (!inVsyncStep_ && settingsPage_) UpdateWindow(settingsPage_);
}

// ----------------------------------------------------------------------------
// [SECTION:TOAST_AND_FONT_POPOVER] Non-activating toast banner and compact font-size popover
// ----------------------------------------------------------------------------

LRESULT Application::handleToast(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC rawDc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        {
            px::DoubleBuffer buf(rawDc, rc);
            HDC dc = buf.dc();
            const int dpi = px::windowDpi(window_);
            px::fillSolid(dc, rc, palette_.inverseSurface);
            if (!toastUsesDwmRound_) {
                px::strokeRoundRect(dc, rc, px::dpiScaleF(apple::kWin11DwmRadiusDp, dpi),
                    blendColor(palette_.inverseSurface, palette_.inverseOnSurface, 0.22f), 1.0f);
            }
            const int padX = px::dpiScale(16, dpi);
            const int iconSz = px::dpiScale(16, dpi);
            const int cy = (rc.top + rc.bottom) / 2;
            RECT ir{rc.left + padX, cy - iconSz / 2, rc.left + padX + iconSz, cy + iconSz / 2};
            px::drawIcon(dc, ir, px::Icon::Check, palette_.inversePrimary, 2.1f);
            RECT tr{ir.right + px::dpiScale(10, dpi), rc.top, rc.right - padX, rc.bottom};
            px::drawText(dc, tr, toastMessage_, palette_.inverseOnSurface, uiSmallFont_,
                DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void Application::repositionFontPopover() {
    if (!fontPopoverVisible_ || !fontPopover_ || !window_ || IsIconic(window_)) return;
    if (fontBtnRect_.right <= fontBtnRect_.left || fontBtnRect_.bottom <= fontBtnRect_.top) {
        hideFontPopover();
        return;
    }
    const int dpi = px::windowDpi(window_);
    const int pad = px::dpiScale(4, dpi);
    const int btnSz = px::dpiScale(28, dpi);
    const int labelW = px::dpiScale(46, dpi);
    fontPopoverW_ = pad * 2 + btnSz * 2 + labelW;
    fontPopoverH_ = pad * 2 + btnSz;

    fontPopoverDecRect_ = RECT{pad, pad, pad + btnSz, pad + btnSz};
    fontPopoverIncRect_ = RECT{fontPopoverW_ - pad - btnSz, pad, fontPopoverW_ - pad, pad + btnSz};

    const int gap = px::dpiScale(8, dpi);
    const int btnCy = (fontBtnRect_.top + fontBtnRect_.bottom) / 2;
    POINT pt{railIslandRect_.left - gap - fontPopoverW_, btnCy - fontPopoverH_ / 2};
    ClientToScreen(window_, &pt);

    HMONITOR mon = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        const int edgePad = px::dpiScale(4, dpi);
        pt.x = std::clamp(static_cast<int>(pt.x), static_cast<int>(mi.rcWork.left) + edgePad,
            std::max(static_cast<int>(mi.rcWork.left) + edgePad, static_cast<int>(mi.rcWork.right) - fontPopoverW_ - edgePad));
        pt.y = std::clamp(static_cast<int>(pt.y), static_cast<int>(mi.rcWork.top) + edgePad,
            std::max(static_cast<int>(mi.rcWork.top) + edgePad, static_cast<int>(mi.rcWork.bottom) - fontPopoverH_ - edgePad));
    }

    SetWindowPos(fontPopover_, HWND_TOP, pt.x, pt.y, fontPopoverW_, fontPopoverH_, SWP_NOACTIVATE);
    if (!fontPopoverUsesDwmRound_) {
        const int diam = px::dpiScale(static_cast<int>(apple::kWin11DwmRadiusDp * 2.0f), dpi);
        HRGN rgn = CreateRoundRectRgn(0, 0, fontPopoverW_ + 1, fontPopoverH_ + 1, diam, diam);
        if (rgn && SetWindowRgn(fontPopover_, rgn, TRUE) == 0) {
            DeleteObject(rgn);
        }
    }
}

void Application::showFontPopover() {
    if (!window_ || settingsPageVisible_) return;
    ensureFontPopoverWindow();
    if (!fontPopover_) return;
    if (fontBtnRect_.right <= fontBtnRect_.left) return;
    hideTooltip();
    fontPopoverVisible_ = true;
    fontPopoverHoverId_ = 0;
    fontPopoverPressId_ = 0;
    repositionFontPopover();
    ShowWindow(fontPopover_, SW_SHOWNOACTIVATE);
    InvalidateRect(fontPopover_, nullptr, FALSE);
    UpdateWindow(fontPopover_);
    InvalidateRect(window_, &railIslandRect_, FALSE);
}

void Application::hideFontPopover() {
    if (!fontPopoverVisible_) return;
    fontPopoverVisible_ = false;
    fontPopoverHoverId_ = 0;
    fontPopoverPressId_ = 0;
    if (fontPopover_ && IsWindowVisible(fontPopover_)) {
        ShowWindow(fontPopover_, SW_HIDE);
    }
    if (window_) {
        InvalidateRect(window_, &railIslandRect_, FALSE);
    }
}

void Application::toggleFontPopover() {
    if (fontPopoverVisible_) hideFontPopover();
    else showFontPopover();
}

LRESULT Application::handleFontPopover(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && fontPopoverHoverId_ != 0) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_MOUSEMOVE: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        int nextHover = 0;
        if (ptIn(fontPopoverDecRect_, x, y) && settings_.fontSizePt > 10) nextHover = static_cast<int>(ID_FONT_DEC);
        else if (ptIn(fontPopoverIncRect_, x, y) && settings_.fontSizePt < 20) nextHover = static_cast<int>(ID_FONT_INC);
        if (nextHover != fontPopoverHoverId_) {
            fontPopoverHoverId_ = nextHover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (fontPopoverHoverId_ != 0 || (GetCapture() != hwnd && fontPopoverPressId_ != 0)) {
            fontPopoverHoverId_ = 0;
            if (GetCapture() != hwnd) fontPopoverPressId_ = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        int hit = 0;
        if (ptIn(fontPopoverDecRect_, x, y) && settings_.fontSizePt > 10) hit = static_cast<int>(ID_FONT_DEC);
        else if (ptIn(fontPopoverIncRect_, x, y) && settings_.fontSizePt < 20) hit = static_cast<int>(ID_FONT_INC);
        if (hit != 0) {
            fontPopoverPressId_ = hit;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const int wasPress = fontPopoverPressId_;
        fontPopoverPressId_ = 0;
        if (GetCapture() == hwnd) ReleaseCapture();
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        int hit = 0;
        if (ptIn(fontPopoverDecRect_, x, y) && settings_.fontSizePt > 10) hit = static_cast<int>(ID_FONT_DEC);
        else if (ptIn(fontPopoverIncRect_, x, y) && settings_.fontSizePt < 20) hit = static_cast<int>(ID_FONT_INC);
        if (hit != 0 && hit == wasPress) {
            handleCommand(static_cast<UINT>(hit));
        }
        fontPopoverHoverId_ = 0;
        if (ptIn(fontPopoverDecRect_, x, y) && settings_.fontSizePt > 10) fontPopoverHoverId_ = static_cast<int>(ID_FONT_DEC);
        else if (ptIn(fontPopoverIncRect_, x, y) && settings_.fontSizePt < 20) fontPopoverHoverId_ = static_cast<int>(ID_FONT_INC);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (fontPopoverPressId_ != 0) {
            fontPopoverPressId_ = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta > 0) handleCommand(ID_FONT_INC);
        else if (delta < 0) handleCommand(ID_FONT_DEC);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC rawDc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        {
            px::DoubleBuffer buf(rawDc, rc);
            HDC dc = buf.dc();
            const int dpi = px::windowDpi(window_);
            const COLORREF bg = palette_.dark ? palette_.surfaceContainerHigh : palette_.cardBg;
            const COLORREF rim = palette_.dark
                ? blendColor(palette_.outlineVariant, palette_.onSurface, 0.24f)
                : palette_.outlineVariant;
            px::fillSolid(dc, rc, bg);
            if (!fontPopoverUsesDwmRound_) {
                px::strokeRoundRect(dc, rc, px::dpiScaleF(apple::kWin11DwmRadiusDp, dpi), rim, 1.0f);
            }

            const float btnR = px::dpiScaleF(apple::kChipRadiusDp, dpi);
            auto drawStep = [&](const RECT& r, UINT id, px::Icon icon, bool enabled) {
                const bool hov = enabled && fontPopoverHoverId_ == static_cast<int>(id);
                const bool pre = enabled && fontPopoverPressId_ == static_cast<int>(id);
                if (hov || pre) {
                    px::fillRoundRect(dc, r, btnR, blendColor(bg, palette_.onSurface, pre ? 0.14f : 0.08f));
                }
                const COLORREF fg = enabled
                    ? ((hov || pre) ? palette_.onSurface : palette_.onSurfaceVariant)
                    : blendColor(bg, palette_.onSurfaceVariant, 0.35f);
                const int isz = px::dpiScale(14, dpi);
                const int cx = (r.left + r.right) / 2;
                const int cy = (r.top + r.bottom) / 2;
                px::drawIcon(dc, RECT{cx - isz / 2, cy - isz / 2, cx + isz / 2, cy + isz / 2}, icon, fg, 1.9f);
            };

            drawStep(fontPopoverDecRect_, ID_FONT_DEC, px::Icon::Minus, settings_.fontSizePt > 10);
            drawStep(fontPopoverIncRect_, ID_FONT_INC, px::Icon::Plus, settings_.fontSizePt < 20);

            const std::wstring lbl = std::to_wstring(settings_.fontSizePt);
            RECT txtRc{fontPopoverDecRect_.right, rc.top, fontPopoverIncRect_.left, rc.bottom};
            px::drawText(dc, txtRc, lbl, palette_.onSurface, uiSmallBoldFont_,
                DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// ----------------------------------------------------------------------------
// [SECTION:TAB_DROPDOWN_POPOVER] Layered quick-actions, view switcher, and continuous font slider popover
// ----------------------------------------------------------------------------

void Application::layoutTabDropdown(int dpi) {
    tabDropdownFileTiles_.clear();
    tabDropdownViewItems_.clear();

    tabDropdownShadowL_ = px::dpiScale(12, dpi);
    tabDropdownShadowT_ = px::dpiScale(6, dpi);
    tabDropdownShadowR_ = px::dpiScale(12, dpi);
    tabDropdownShadowB_ = px::dpiScale(16, dpi);

    const int cardPad = px::dpiScale(apple::kDropdownCardPadDp, dpi);
    const int contentW = px::dpiScale(264, dpi);
    const int cardW = contentW + cardPad * 2;

    const int cx0 = tabDropdownShadowL_ + cardPad;
    const int cx1 = cx0 + contentW;
    int cy = tabDropdownShadowT_ + cardPad;

    const int tileGap = px::dpiScale(6, dpi);
    const int tileH = px::dpiScale(52, dpi);
    const int tileBaseW = (contentW - tileGap * 3) / 4;
    const int tileRem = (contentW - tileGap * 3) % 4;
    const struct FileTileSpec {
        UINT id;
        px::Icon icon;
        bool primaryTone;
    } fileSpecs[4] = {
        {ID_NEW, px::Icon::Plus, true},
        {ID_OPEN, px::Icon::FolderOpen, false},
        {ID_SAVE, px::Icon::Save, false},
        {ID_SAVE_AS, px::Icon::SaveAs, false},
    };
    int tx = cx0;
    for (int i = 0; i < 4; ++i) {
        const int tw = tileBaseW + (i < tileRem ? 1 : 0);
        tabDropdownFileTiles_.push_back({
            fileSpecs[i].id,
            RECT{tx, cy, tx + tw, cy + tileH},
            fileSpecs[i].icon,
            fileSpecs[i].primaryTone
        });
        tx += tw + tileGap;
    }
    cy += tileH;

    cy += px::dpiScale(14, dpi);

    const int segH = px::dpiScale(kControlHeightDp, dpi);
    tabDropdownViewTrackRect_ = RECT{cx0, cy, cx1, cy + segH};
    const int segPad = px::dpiScale(3, dpi);
    const RECT segInner{cx0 + segPad, cy + segPad, cx1 - segPad, cy + segH - segPad};
    tabDropdownViewItems_ = px::computeSegmentRects(segInner, 3);
    cy += segH;

    cy += px::dpiScale(14, dpi);

    const int hdrH = px::dpiScale(20, dpi);
    tabDropdownFontHeaderRect_ = RECT{cx0, cy, cx1, cy + hdrH};
    cy += hdrH + px::dpiScale(6, dpi);

    const int sliderH = px::dpiScale(40, dpi);
    const int handleOverhang = px::dpiScale(4, dpi);
    tabDropdownSliderRect_ = RECT{cx0, cy, cx1, cy + sliderH};
    cy += sliderH + std::max(px::dpiScale(4, dpi), cardPad - handleOverhang);

    const int cardH = cy - tabDropdownShadowT_;
    tabDropdownCardRect_ = RECT{
        tabDropdownShadowL_,
        tabDropdownShadowT_,
        tabDropdownShadowL_ + cardW,
        tabDropdownShadowT_ + cardH
    };
    tabDropdownW_ = cardW + tabDropdownShadowL_ + tabDropdownShadowR_;
    tabDropdownH_ = cardH + tabDropdownShadowT_ + tabDropdownShadowB_;
}

int Application::hitTestTabDropdown(int x, int y) const {
    if (!ptIn(tabDropdownCardRect_, x, y)) return 0;
    for (const auto& tile : tabDropdownFileTiles_) {
        if (ptIn(tile.rect, x, y)) return static_cast<int>(tile.id);
    }
    if (tabDropdownViewItems_.size() == 3) {
        if (ptIn(tabDropdownViewItems_[0], x, y)) return static_cast<int>(ID_VIEW_EDITOR);
        if (ptIn(tabDropdownViewItems_[1], x, y)) return static_cast<int>(ID_VIEW_SPLIT);
        if (ptIn(tabDropdownViewItems_[2], x, y)) return static_cast<int>(ID_VIEW_PREVIEW);
    }
    return 0;
}

void Application::applyFontSizePt(int nextPt, bool saveNow) {
    const int clamped = std::clamp(nextPt, 10, 20);
    const bool changed = (clamped != settings_.fontSizePt);
    if (changed) {
        settings_.fontSizePt = clamped;
    }
    if (saveNow && (changed || tabDropdownSliderDragging_)) {
        saveSettings(settings_);
    }
    fontSliderTargetT_ = std::clamp((static_cast<double>(settings_.fontSizePt) - 10.0) / 10.0, 0.0, 1.0);
    if (!tabDropdownSliderDragging_) {
        if (tabDropdownWindowShown_) {
            startTabDropdownAnimation(tabDropdownVisible_ ? 1.0 : 0.0);
        } else {
            fontSliderVisualT_ = fontSliderTargetT_;
            fontSliderVel_ = 0.0;
        }
    }
    if (changed) {
        applyEditorTheme();
        restyleEditor();
        refreshPreview();
        updateWorkspaceScrollbars(false);
        if (window_) InvalidateRect(window_, nullptr, FALSE);
        if (settingsPageVisible_ && settingsPage_) InvalidateRect(settingsPage_, nullptr, FALSE);
        if (fontPopoverVisible_ && fontPopover_) InvalidateRect(fontPopover_, nullptr, FALSE);
    }
    if (tabDropdownWindowShown_) {
        tabDropdownContentDirty_ = true;
        renderTabDropdownFrame();
    }
}

void Application::applyFontSizeFromSliderX(int x, bool saveNow) {
    if (!window_ || tabDropdownSliderRect_.right <= tabDropdownSliderRect_.left) return;
    const int dpi = px::windowDpi(window_);
    const float handleW = px::dpiScaleF(tabDropdownSliderDragging_ ? 3.5f : 4.0f, dpi);
    const float gap = px::dpiScaleF(5.0f, dpi);
    const float minStartW = px::dpiScaleF(34.0f, dpi);
    const float minCx = static_cast<float>(tabDropdownSliderRect_.left) + minStartW + gap + handleW * 0.5f;
    const float maxCx = static_cast<float>(tabDropdownSliderRect_.right) - handleW * 0.5f;
    const float span = std::max(1.0f, maxCx - minCx);
    const double t = std::clamp(static_cast<double>(static_cast<float>(x) - minCx) / static_cast<double>(span), 0.0, 1.0);
    fontSliderVisualT_ = t;
    fontSliderVel_ = 0.0;
    const int nextPt = std::clamp(10 + static_cast<int>(std::lround(t * 10.0)), 10, 20);
    applyFontSizePt(nextPt, saveNow);
}

void Application::paintTabDropdownContent(HDC dc, int dpi) {
    const RECT fullRc{0, 0, tabDropdownW_, tabDropdownH_};
    px::clearTransparent(dc, fullRc);

    const float panelR = px::dpiScaleF(apple::kDropdownCardRadiusDp, dpi);
    const int cardPad = px::dpiScale(apple::kDropdownCardPadDp, dpi);
    const float innerR = apple::concentricRadius(panelR, static_cast<float>(cardPad),
        px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));

    const COLORREF cardBg = palette_.dark ? palette_.surfaceContainerHigh : palette_.cardBg;
    const COLORREF cardRim = palette_.dark
        ? blendColor(palette_.outlineVariant, palette_.onSurface, 0.22f)
        : palette_.outlineVariant;

    px::drawFloatingSurface(dc, tabDropdownCardRect_, panelR, cardBg, cardRim, palette_.dark, dpi);

    const COLORREF divCol = blendColor(cardBg, palette_.outlineVariant, palette_.dark ? 0.72f : 0.65f);
    if (!tabDropdownFileTiles_.empty() && tabDropdownViewTrackRect_.top > tabDropdownFileTiles_[0].rect.bottom) {
        const int dy = (tabDropdownFileTiles_[0].rect.bottom + tabDropdownViewTrackRect_.top) / 2;
        px::fillSolid(dc, RECT{tabDropdownViewTrackRect_.left + px::dpiScale(4, dpi), dy,
            tabDropdownViewTrackRect_.right - px::dpiScale(4, dpi), dy + 1}, divCol);
    }
    if (tabDropdownFontHeaderRect_.top > tabDropdownViewTrackRect_.bottom) {
        const int dy = (tabDropdownViewTrackRect_.bottom + tabDropdownFontHeaderRect_.top) / 2;
        px::fillSolid(dc, RECT{tabDropdownViewTrackRect_.left + px::dpiScale(4, dpi), dy,
            tabDropdownViewTrackRect_.right - px::dpiScale(4, dpi), dy + 1}, divCol);
    }

    const auto fileTileLabel = [&](UINT id) -> const wchar_t* {
        switch (id) {
        case ID_NEW: return tr(L"\u65B0\u5EFA", L"New");
        case ID_OPEN: return tr(L"\u6253\u5F00", L"Open");
        case ID_SAVE: return tr(L"\u4FDD\u5B58", L"Save");
        case ID_SAVE_AS: return tr(L"\u53E6\u5B58\u4E3A", L"Save As");
        default: return L"";
        }
    };
    for (const auto& tile : tabDropdownFileTiles_) {
        const bool hov = tabDropdownHoverId_ == static_cast<int>(tile.id);
        const bool pre = tabDropdownPressId_ == static_cast<int>(tile.id);
        COLORREF bg{};
        COLORREF fg{};
        if (tile.primaryTone) {
            const float st = pre ? 0.14f : (hov ? 0.08f : 0.0f);
            bg = st > 0.0f
                ? blendColor(palette_.primaryContainer, palette_.onPrimaryContainer, st)
                : palette_.primaryContainer;
            fg = palette_.onPrimaryContainer;
        } else {
            const float st = pre ? 0.14f : (hov ? 0.095f : (palette_.dark ? 0.052f : 0.038f));
            bg = blendColor(cardBg, palette_.onSurface, st);
            fg = (hov || pre) ? palette_.onSurface : palette_.onSurfaceVariant;
        }
        px::fillRoundRect(dc, tile.rect, innerR, bg);

        const int iconSz = px::dpiScale(17, dpi);
        const int cx = (tile.rect.left + tile.rect.right) / 2;
        const int iconTop = tile.rect.top + px::dpiScale(9, dpi);
        px::drawIcon(dc, RECT{cx - iconSz / 2, iconTop, cx - iconSz / 2 + iconSz, iconTop + iconSz},
            tile.icon, fg, tile.primaryTone ? 2.0f : 1.8f);

        RECT lblRc{tile.rect.left + px::dpiScale(2, dpi), iconTop + iconSz + px::dpiScale(3, dpi),
            tile.rect.right - px::dpiScale(2, dpi), tile.rect.bottom - px::dpiScale(5, dpi)};
        px::drawText(dc, lblRc, fileTileLabel(tile.id), fg, uiCaptionFont_,
            DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    if (tabDropdownViewItems_.size() == 3) {
        const int segPad = px::dpiScale(3, dpi);
        const float thumbR = apple::concentricRadius(innerR, static_cast<float>(segPad),
            px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));
        const COLORREF trackBg = blendColor(cardBg, palette_.onSurface, palette_.dark ? 0.065f : 0.048f);
        px::fillRoundRect(dc, tabDropdownViewTrackRect_, innerR, trackBg);

        const float vp = std::clamp(static_cast<float>(viewAnimPos_), 0.0f, 2.0f);
        const UINT viewIds[3] = {ID_VIEW_EDITOR, ID_VIEW_SPLIT, ID_VIEW_PREVIEW};
        const px::Icon viewIcons[3] = {px::Icon::ViewEditor, px::Icon::ViewSplit, px::Icon::ViewPreview};
        const wchar_t* viewLabels[3] = {
            tr(L"\u6E90\u7801", L"Code"),
            tr(L"\u53CC\u680F", L"Split"),
            tr(L"\u9884\u89C8", L"Preview"),
        };

        for (int i = 0; i < 3; ++i) {
            const float activeW = std::clamp(1.0f - std::abs(vp - static_cast<float>(i)), 0.0f, 1.0f);
            const float inactiveF = 1.0f - activeW;
            const bool hov = tabDropdownHoverId_ == static_cast<int>(viewIds[i]);
            const bool pre = tabDropdownPressId_ == static_cast<int>(viewIds[i]);
            if ((hov || pre) && inactiveF > 0.02f) {
                const float a = (pre ? 0.12f : 0.065f) * inactiveF;
                px::fillRoundRect(dc, tabDropdownViewItems_[i], thumbR, blendColor(trackBg, palette_.onSurface, a));
            }
        }

        const int segIdx0 = std::clamp(static_cast<int>(std::floor(vp)), 0, 1);
        const float segFrac = std::clamp(vp - static_cast<float>(segIdx0), 0.0f, 1.0f);
        const RECT& ra = tabDropdownViewItems_[static_cast<size_t>(segIdx0)];
        const RECT& rb = tabDropdownViewItems_[static_cast<size_t>(segIdx0 + 1)];
        const int thumbL = static_cast<int>(std::lround(ra.left + (rb.left - ra.left) * segFrac));
        const int thumbRgt = static_cast<int>(std::lround(ra.right + (rb.right - ra.right) * segFrac));
        const RECT thumbRect{thumbL, ra.top, thumbRgt, ra.bottom};

        const UINT activeViewId = settings_.viewMode == ViewMode::Editor ? ID_VIEW_EDITOR
            : (settings_.viewMode == ViewMode::Split ? ID_VIEW_SPLIT : ID_VIEW_PREVIEW);
        const bool activeHov = !viewAnimActive_ && tabDropdownHoverId_ == static_cast<int>(activeViewId);
        const bool activePre = !viewAnimActive_ && tabDropdownPressId_ == static_cast<int>(activeViewId);
        COLORREF thumbFill = palette_.secondaryContainer;
        if (activePre) thumbFill = blendColor(thumbFill, palette_.onSecondaryContainer, 0.12f);
        else if (activeHov) thumbFill = blendColor(thumbFill, palette_.onSecondaryContainer, 0.06f);
        px::fillRoundRect(dc, thumbRect, thumbR, thumbFill);

        const float iconSz = px::dpiScaleF(14.0f, dpi);
        const float iconTextGap = px::dpiScaleF(5.0f, dpi);
        const int minEdgePad = px::dpiScale(3, dpi);
        for (int i = 0; i < 3; ++i) {
            const float activeW = std::clamp(1.0f - std::abs(vp - static_cast<float>(i)), 0.0f, 1.0f);
            const bool hov = tabDropdownHoverId_ == static_cast<int>(viewIds[i]);
            const COLORREF inactiveFg = hov ? palette_.onSurface : palette_.onSurfaceVariant;
            const COLORREF fg = blendColor(inactiveFg, palette_.onSecondaryContainer, activeW);
            const float strokeW = 1.75f + 0.2f * activeW;
            const auto ly = px::computeOpticalIconLabelLayout(
                dc, tabDropdownViewItems_[i], viewLabels[i], uiCaptionFont_,
                viewIcons[i], iconSz, iconTextGap, strokeW, 1.0f, minEdgePad);
            const float cy = (tabDropdownViewItems_[i].top + tabDropdownViewItems_[i].bottom) * 0.5f;
            px::drawIconF(dc, ly.iconCenterX - iconSz * 0.5f, cy - iconSz * 0.5f,
                iconSz, iconSz, viewIcons[i], fg, strokeW);
            RECT trc{ly.textLeft, tabDropdownViewItems_[i].top, ly.textRight, tabDropdownViewItems_[i].bottom};
            UINT fmt = DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX;
            if (ly.needsEllipsis) fmt |= DT_END_ELLIPSIS;
            px::drawText(dc, trc, viewLabels[i], fg, uiCaptionFont_, fmt);
        }
    }

    {
        px::drawText(dc, tabDropdownFontHeaderRect_, tr(L"\u5B57\u53F7", L"Font Size"),
            palette_.onSurfaceVariant, uiCaptionFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

        const std::wstring sizeText = std::to_wstring(settings_.fontSizePt);
        const int sizeTextW = px::measureTextWidth(dc, sizeText, uiCaptionFont_);
        const int chipW = std::max(px::dpiScale(30, dpi), sizeTextW + px::dpiScale(16, dpi));
        const RECT chipRc{
            tabDropdownFontHeaderRect_.right - chipW,
            tabDropdownFontHeaderRect_.top,
            tabDropdownFontHeaderRect_.right,
            tabDropdownFontHeaderRect_.bottom
        };
        const float chipR = px::dpiScaleF(apple::kChipRadiusDp, dpi);
        const COLORREF chipBg = tabDropdownSliderDragging_
            ? palette_.primaryContainer
            : blendColor(cardBg, palette_.primary, palette_.dark ? 0.16f : 0.12f);
        const COLORREF chipFg = tabDropdownSliderDragging_ ? palette_.onPrimaryContainer : palette_.primary;
        px::fillRoundRect(dc, chipRc, chipR, chipBg);
        px::drawText(dc, chipRc, sizeText, chipFg, uiCaptionFont_,
            DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

        const RECT& sr = tabDropdownSliderRect_;
        const float trackH = px::dpiScaleF(32.0f, dpi);
        const float trackTop = static_cast<float>(sr.top) + (static_cast<float>(sr.bottom - sr.top) - trackH) * 0.5f;
        const float trackLeft = static_cast<float>(sr.left);
        const float trackRight = static_cast<float>(sr.right);
        const float outerR = innerR;
        const float innerCornerR = px::dpiScaleF(3.0f, dpi);
        const float handleW = px::dpiScaleF(tabDropdownSliderDragging_ ? 3.5f : 4.0f, dpi);
        const float handleH = static_cast<float>(sr.bottom - sr.top);
        const float gap = px::dpiScaleF(5.0f, dpi);
        const float minStartW = px::dpiScaleF(34.0f, dpi);

        const float minCx = trackLeft + minStartW + gap + handleW * 0.5f;
        const float maxCx = trackRight - handleW * 0.5f;
        const float t = std::clamp(static_cast<float>(fontSliderVisualT_), 0.0f, 1.0f);
        const float handleCx = minCx + (maxCx - minCx) * t;
        const float handleLeft = handleCx - handleW * 0.5f;
        const float handleRight = handleCx + handleW * 0.5f;

        const float activeRight = handleLeft - gap;
        const float activeW = activeRight - trackLeft;
        const COLORREF activeFill = tabDropdownSliderDragging_
            ? blendColor(palette_.primary, palette_.onPrimary, 0.07f)
            : (tabDropdownSliderHovered_
                ? blendColor(palette_.primary, palette_.onPrimary, 0.035f)
                : palette_.primary);
        if (activeW > 2.0f) {
            px::fillRoundRectRadiiF(dc, trackLeft, trackTop, activeW, trackH,
                outerR, innerCornerR, innerCornerR, outerR, activeFill, 255);
        }

        const int iconSz = px::dpiScale(16, dpi);
        const int iconCx = static_cast<int>(std::lround(trackLeft + minStartW * 0.5f));
        const int iconCy = static_cast<int>(std::lround(trackTop + trackH * 0.5f));
        px::drawIcon(dc, RECT{iconCx - iconSz / 2, iconCy - iconSz / 2,
            iconCx - iconSz / 2 + iconSz, iconCy - iconSz / 2 + iconSz},
            px::Icon::TextSize, palette_.onPrimary, 1.95f);

        const float inactiveLeft = handleRight + gap;
        const float inactiveW = trackRight - inactiveLeft;
        if (inactiveW > 2.0f) {
            const COLORREF inactiveFill = palette_.dark
                ? blendColor(cardBg, palette_.onSurface, tabDropdownSliderHovered_ ? 0.17f : 0.14f)
                : blendColor(cardBg, palette_.primary, tabDropdownSliderHovered_ ? 0.14f : 0.11f);
            const float effInR = std::min(innerCornerR, inactiveW * 0.42f);
            const float effOutR = std::min(outerR, inactiveW * 0.5f);
            px::fillRoundRectRadiiF(dc, inactiveLeft, trackTop, inactiveW, trackH,
                effInR, effOutR, effOutR, effInR, inactiveFill, 255);

            if (inactiveW >= px::dpiScaleF(16.0f, dpi)) {
                const float dotR = px::dpiScaleF(2.0f, dpi);
                const float dotCx = trackRight - px::dpiScaleF(10.0f, dpi);
                const float dotCy = trackTop + trackH * 0.5f;
                const COLORREF dotCol = palette_.dark
                    ? blendColor(inactiveFill, palette_.primary, 0.55f)
                    : blendColor(inactiveFill, palette_.primary, 0.65f);
                px::fillCircle(dc, dotCx, dotCy, dotR, dotCol);
            }
        }

        const float handleR = handleW * 0.5f;
        const COLORREF handleCol = tabDropdownSliderDragging_
            ? blendColor(palette_.primary, palette_.onPrimary, 0.10f)
            : palette_.primary;
        px::fillRoundRectRadiiF(dc, handleLeft, static_cast<float>(sr.top), handleW, handleH,
            handleR, handleR, handleR, handleR, handleCol, 255);
    }
}

// Perf: Cache full-resolution dropdown content in tabDropdownContentBuf_ and only scale/fade
// it into tabDropdownFrameBuf_ during open/close spring frames.
void Application::renderTabDropdownFrame() {
    if (!tabDropdown_ || !window_ || tabDropdownW_ <= 0 || tabDropdownH_ <= 0) return;
    const int dpi = px::windowDpi(window_);
    const RECT fullRc{0, 0, tabDropdownW_, tabDropdownH_};

    if (tabDropdownContentDirty_ || !tabDropdownContentBuf_.hasContent()) {
        HDC screenDc = GetDC(nullptr);
        if (screenDc) {
            HDC cdc = tabDropdownContentBuf_.beginOffscreen(screenDc, tabDropdownW_, tabDropdownH_, fullRc, true);
            if (cdc) {
                paintTabDropdownContent(cdc, dpi);
                tabDropdownContentBuf_.finish();
                tabDropdownContentDirty_ = false;
            }
            ReleaseDC(nullptr, screenDc);
        }
    }
    if (!tabDropdownContentBuf_.hasContent()) return;

    const float t = std::clamp(static_cast<float>(tabDropdownAnimPos_), 0.0f, 1.0f);
    const SIZE sz{tabDropdownW_, tabDropdownH_};

    if (t >= 0.999f) {
        tabDropdownContentBuf_.presentLayered(tabDropdown_, tabDropdownScreenPos_, sz, 255);
        return;
    }

    if (t <= 0.002f) {
        HDC screenDc = GetDC(nullptr);
        if (screenDc) {
            HDC fdc = tabDropdownFrameBuf_.beginOffscreen(screenDc, tabDropdownW_, tabDropdownH_, fullRc, true);
            if (fdc) {
                px::clearTransparent(fdc, fullRc);
                tabDropdownFrameBuf_.presentLayered(tabDropdown_, tabDropdownScreenPos_, sz, 0);
            }
            ReleaseDC(nullptr, screenDc);
        }
        return;
    }

    const float scaleX = 0.90f + 0.10f * t;
    const float scaleY = 0.82f + 0.18f * t;
    const float offsetY = -px::dpiScaleF(8.0f, dpi) * (1.0f - t);
    const float anchorX = static_cast<float>(tabDropdownCardRect_.left) + px::dpiScaleF(14.0f, dpi);
    const float anchorY = static_cast<float>(tabDropdownCardRect_.top);
    const float dstX = anchorX * (1.0f - scaleX);
    const float dstY = anchorY * (1.0f - scaleY) + offsetY;
    const float dstW = static_cast<float>(tabDropdownW_) * scaleX;
    const float dstH = static_cast<float>(tabDropdownH_) * scaleY;
    const BYTE opacity = static_cast<BYTE>(std::lround(std::clamp(t * 1.35f, 0.0f, 1.0f) * 255.0f));

    HDC screenDc = GetDC(nullptr);
    if (screenDc) {
        HDC fdc = tabDropdownFrameBuf_.beginOffscreen(screenDc, tabDropdownW_, tabDropdownH_, fullRc, true);
        if (fdc) {
            px::clearTransparent(fdc, fullRc);
            tabDropdownFrameBuf_.drawScaledFrom(tabDropdownContentBuf_, tabDropdownW_, tabDropdownH_,
                dstX, dstY, dstW, dstH);
            tabDropdownFrameBuf_.presentLayered(tabDropdown_, tabDropdownScreenPos_, sz, opacity);
        }
        ReleaseDC(nullptr, screenDc);
    }
}

void Application::repositionTabDropdown() {
    if ((!tabDropdownVisible_ && !tabDropdownWindowShown_) || !tabDropdown_ || !window_ || IsIconic(window_)) return;
    const RECT& btn = tabBarLayout_.dropdownBtnRect;
    if (btn.right <= btn.left || btn.bottom <= btn.top) {
        hideTabDropdown(false);
        return;
    }
    const int dpi = px::windowDpi(window_);
    layoutTabDropdown(dpi);

    POINT cardPt{btn.left, topBarRect_.bottom + px::dpiScale(6, dpi)};
    ClientToScreen(window_, &cardPt);

    const int cardW = static_cast<int>(tabDropdownCardRect_.right - tabDropdownCardRect_.left);
    const int cardH = static_cast<int>(tabDropdownCardRect_.bottom - tabDropdownCardRect_.top);
    HMONITOR mon = MonitorFromPoint(cardPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        cardPt.x = std::clamp(static_cast<int>(cardPt.x), static_cast<int>(mi.rcWork.left) + 4,
            std::max(static_cast<int>(mi.rcWork.left) + 4, static_cast<int>(mi.rcWork.right) - cardW - 4));
        cardPt.y = std::clamp(static_cast<int>(cardPt.y), static_cast<int>(mi.rcWork.top) + 4,
            std::max(static_cast<int>(mi.rcWork.top) + 4, static_cast<int>(mi.rcWork.bottom) - cardH - 4));
    }

    tabDropdownScreenPos_ = POINT{cardPt.x - tabDropdownShadowL_, cardPt.y - tabDropdownShadowT_};
    tabDropdownContentDirty_ = true;
    renderTabDropdownFrame();
}

void Application::startTabDropdownAnimation(double targetPos) {
    tabDropdownAnimTarget_ = std::clamp(targetPos, 0.0, 1.0);
    if (!window_ || !IsWindowVisible(window_) || IsIconic(window_)) {
        stopTabDropdownAnimation(true);
        return;
    }
    if (!tabDropdownAnimActive_) {
        tabDropdownAnimActive_ = true;
        tabDropdownAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncDropdownAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopTabDropdownAnimation(bool snapToTarget) {
    if (tabDropdownAnimActive_) {
        tabDropdownAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncDropdownAnim);
    }
    tabDropdownAnimVel_ = 0.0;
    fontSliderVel_ = 0.0;
    if (snapToTarget) {
        tabDropdownAnimPos_ = tabDropdownAnimTarget_;
        if (!tabDropdownSliderDragging_) {
            fontSliderVisualT_ = fontSliderTargetT_;
        }
        if (tabDropdownAnimPos_ <= 0.005) {
            tabDropdownAnimPos_ = 0.0;
            if (tabDropdown_ && IsWindowVisible(tabDropdown_)) {
                ShowWindow(tabDropdown_, SW_HIDE);
            }
            tabDropdownWindowShown_ = false;
            tabDropdownContentBuf_.reset();
            tabDropdownFrameBuf_.reset();
            tabDropdownContentDirty_ = true;
            px::trimScratchBuffers();
        } else if (tabDropdownWindowShown_) {
            renderTabDropdownFrame();
            if (tabDropdownAnimPos_ >= 0.999) {
                tabDropdownFrameBuf_.reset();
            }
        }
    }
}

void Application::stepTabDropdownAnimation() {
    if (!tabDropdownAnimActive_ || !window_) {
        stopTabDropdownAnimation(true);
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(tabDropdownAnimLastQpc_, now), 0.001, 0.033);
    tabDropdownAnimLastQpc_ = now;

    constexpr double kStiffness = 460.0;
    constexpr double kDamping = 42.9;
    const double subDt = dt * 0.5;
    auto integrate = [&](double& pos, double& vel, double tgt) {
        for (int s = 0; s < 2; ++s) {
            const double force = (tgt - pos) * kStiffness - vel * kDamping;
            vel += force * subDt;
            pos += vel * subDt;
        }
    };

    bool anyMoving = false;
    if (std::abs(tabDropdownAnimTarget_ - tabDropdownAnimPos_) > 0.0025 || std::abs(tabDropdownAnimVel_) > 0.012) {
        integrate(tabDropdownAnimPos_, tabDropdownAnimVel_, tabDropdownAnimTarget_);
        tabDropdownAnimPos_ = std::clamp(tabDropdownAnimPos_, 0.0, 1.0);
        if (std::abs(tabDropdownAnimTarget_ - tabDropdownAnimPos_) <= 0.0025 && std::abs(tabDropdownAnimVel_) <= 0.012) {
            tabDropdownAnimPos_ = tabDropdownAnimTarget_;
            tabDropdownAnimVel_ = 0.0;
        } else {
            anyMoving = true;
        }
    } else {
        tabDropdownAnimPos_ = tabDropdownAnimTarget_;
        tabDropdownAnimVel_ = 0.0;
    }

    if (!tabDropdownSliderDragging_) {
        if (std::abs(fontSliderTargetT_ - fontSliderVisualT_) > 0.0015 || std::abs(fontSliderVel_) > 0.01) {
            integrate(fontSliderVisualT_, fontSliderVel_, fontSliderTargetT_);
            fontSliderVisualT_ = std::clamp(fontSliderVisualT_, 0.0, 1.0);
            tabDropdownContentDirty_ = true;
            if (std::abs(fontSliderTargetT_ - fontSliderVisualT_) <= 0.0015 && std::abs(fontSliderVel_) <= 0.01) {
                fontSliderVisualT_ = fontSliderTargetT_;
                fontSliderVel_ = 0.0;
            } else {
                anyMoving = true;
            }
        } else {
            fontSliderVisualT_ = fontSliderTargetT_;
            fontSliderVel_ = 0.0;
        }
    }

    if (tabDropdownAnimPos_ <= 0.004 && tabDropdownAnimTarget_ <= 0.001) {
        tabDropdownAnimPos_ = 0.0;
        tabDropdownAnimVel_ = 0.0;
        stopTabDropdownAnimation(true);
        return;
    }

    if (tabDropdownWindowShown_ && !inVsyncStep_) {
        renderTabDropdownFrame();
    }

    if (!anyMoving) {
        stopTabDropdownAnimation(true);
    }
}

void Application::showTabDropdown() {
    if (settingsPageVisible_ || !window_) return;
    ensureTabDropdownWindow();
    if (!tabDropdown_) return;
    if (tabBarLayout_.dropdownBtnRect.right <= tabBarLayout_.dropdownBtnRect.left) return;
    hideFontPopover();
    hideTooltip();

    const bool resumingFromClose = tabDropdownWindowShown_ && !tabDropdownVisible_ && tabDropdownAnimPos_ > 0.01;
    tabDropdownVisible_ = true;
    tabDropdownHoverId_ = 0;
    tabDropdownPressId_ = 0;
    tabDropdownSliderHovered_ = false;
    tabDropdownSliderDragging_ = false;
    fontSliderTargetT_ = std::clamp((static_cast<double>(settings_.fontSizePt) - 10.0) / 10.0, 0.0, 1.0);
    fontSliderVisualT_ = fontSliderTargetT_;
    fontSliderVel_ = 0.0;

    if (!resumingFromClose) {
        tabDropdownAnimPos_ = 0.0;
        tabDropdownAnimVel_ = 0.0;
    }
    tabDropdownWindowShown_ = true;
    repositionTabDropdown();
    SetWindowPos(tabDropdown_, HWND_TOP, tabDropdownScreenPos_.x, tabDropdownScreenPos_.y,
        tabDropdownW_, tabDropdownH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    startTabDropdownAnimation(1.0);
    invalidateTopBar();
}

void Application::hideTabDropdown(bool animate) {
    if (tabDropdownSliderDragging_) {
        tabDropdownSliderDragging_ = false;
        if (tabDropdown_ && GetCapture() == tabDropdown_) ReleaseCapture();
        saveSettings(settings_);
    }
    if (!tabDropdownVisible_ && !tabDropdownWindowShown_) return;
    tabDropdownVisible_ = false;
    tabDropdownHoverId_ = 0;
    tabDropdownPressId_ = 0;
    tabDropdownSliderHovered_ = false;
    if (!animate || !window_ || !IsWindowVisible(window_) || IsIconic(window_)) {
        tabDropdownAnimTarget_ = 0.0;
        stopTabDropdownAnimation(true);
    } else if (tabDropdownWindowShown_) {
        tabDropdownContentDirty_ = true;
        startTabDropdownAnimation(0.0);
    }
    invalidateTopBar();
}

void Application::toggleTabDropdown() {
    if (tabDropdownVisible_) hideTabDropdown(true);
    else showTabDropdown();
}

LRESULT Application::handleTabDropdown(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            if (tabDropdownSliderDragging_ || tabDropdownSliderHovered_ || tabDropdownHoverId_ != 0) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_MOUSEMOVE: {
        if (tabDropdownSliderDragging_) {
            MSG nextMsg{};
            while (PeekMessageW(&nextMsg, hwnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {
                lParam = nextMsg.lParam;
            }
            applyFontSizeFromSliderX(GET_X_LPARAM(lParam), false);
            return 0;
        }
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        const bool nextSliderHover = tabDropdownVisible_ && ptIn(tabDropdownSliderRect_, x, y);
        const int nextHover = (!nextSliderHover && tabDropdownVisible_) ? hitTestTabDropdown(x, y) : 0;
        if (nextSliderHover != tabDropdownSliderHovered_ || nextHover != tabDropdownHoverId_) {
            tabDropdownSliderHovered_ = nextSliderHover;
            tabDropdownHoverId_ = nextHover;
            tabDropdownContentDirty_ = true;
            renderTabDropdownFrame();
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (!tabDropdownSliderDragging_ && (tabDropdownHoverId_ != 0 || tabDropdownSliderHovered_ ||
            (GetCapture() != hwnd && tabDropdownPressId_ != 0))) {
            tabDropdownHoverId_ = 0;
            tabDropdownSliderHovered_ = false;
            if (GetCapture() != hwnd) tabDropdownPressId_ = 0;
            tabDropdownContentDirty_ = true;
            renderTabDropdownFrame();
        }
        return 0;
    case WM_LBUTTONDOWN: {
        if (!tabDropdownVisible_) return 0;
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (!ptIn(tabDropdownCardRect_, x, y)) {
            hideTabDropdown(true);
            return 0;
        }
        if (ptIn(tabDropdownSliderRect_, x, y)) {
            tabDropdownSliderDragging_ = true;
            tabDropdownSliderHovered_ = true;
            tabDropdownHoverId_ = 0;
            tabDropdownPressId_ = 0;
            SetCapture(hwnd);
            applyFontSizeFromSliderX(x, false);
            return 0;
        }
        if (ptIn(tabDropdownFontHeaderRect_, x, y) && x >= tabDropdownFontHeaderRect_.right - px::scaleFor(window_, 48)) {
            if (settings_.fontSizePt != 12) {
                applyFontSizePt(12, true);
                showToast(tr(L"\u5B57\u53F7\u5DF2\u91CD\u7F6E\u4E3A 12", L"Font size reset to 12"));
            }
            return 0;
        }
        const int hit = hitTestTabDropdown(x, y);
        if (hit != 0) {
            tabDropdownPressId_ = hit;
            tabDropdownHoverId_ = hit;
            SetCapture(hwnd);
            tabDropdownContentDirty_ = true;
            renderTabDropdownFrame();
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const bool wasSliderDrag = tabDropdownSliderDragging_;
        const int wasPress = tabDropdownPressId_;
        tabDropdownSliderDragging_ = false;
        tabDropdownPressId_ = 0;
        if (GetCapture() == hwnd) ReleaseCapture();

        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (wasSliderDrag) {
            tabDropdownSliderHovered_ = ptIn(tabDropdownSliderRect_, x, y);
            saveSettings(settings_);
            fontSliderTargetT_ = std::clamp((static_cast<double>(settings_.fontSizePt) - 10.0) / 10.0, 0.0, 1.0);
            tabDropdownContentDirty_ = true;
            startTabDropdownAnimation(tabDropdownVisible_ ? 1.0 : 0.0);
            renderTabDropdownFrame();
            return 0;
        }
        const int hit = hitTestTabDropdown(x, y);
        tabDropdownHoverId_ = hit;
        tabDropdownSliderHovered_ = ptIn(tabDropdownSliderRect_, x, y);
        if (hit != 0 && hit == wasPress) {
            const UINT cmd = static_cast<UINT>(hit);
            const bool isViewCmd = (cmd == ID_VIEW_EDITOR || cmd == ID_VIEW_SPLIT || cmd == ID_VIEW_PREVIEW);
            const bool opensModalDialog = (cmd == ID_OPEN || cmd == ID_SAVE_AS);
            if (!isViewCmd) {
                hideTabDropdown(!opensModalDialog);
            } else {
                tabDropdownContentDirty_ = true;
                renderTabDropdownFrame();
            }
            handleCommand(cmd);
            if (isViewCmd && tabDropdownWindowShown_) {
                tabDropdownContentDirty_ = true;
                renderTabDropdownFrame();
            }
        } else {
            tabDropdownContentDirty_ = true;
            renderTabDropdownFrame();
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (tabDropdownSliderDragging_) {
            tabDropdownSliderDragging_ = false;
            saveSettings(settings_);
            fontSliderTargetT_ = std::clamp((static_cast<double>(settings_.fontSizePt) - 10.0) / 10.0, 0.0, 1.0);
            tabDropdownContentDirty_ = true;
            if (tabDropdownWindowShown_) startTabDropdownAnimation(tabDropdownVisible_ ? 1.0 : 0.0);
        }
        if (tabDropdownPressId_ != 0) {
            tabDropdownPressId_ = 0;
            tabDropdownContentDirty_ = true;
            if (tabDropdownWindowShown_) renderTabDropdownFrame();
        }
        return 0;
    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta > 0) applyFontSizePt(settings_.fontSizePt + 1, true);
        else if (delta < 0) applyFontSizePt(settings_.fontSizePt - 1, true);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// ----------------------------------------------------------------------------
// [SECTION:TOOLTIPS_AND_OVERLAY_SCROLLBARS] Hover tooltips and auto-hiding workspace overlay scrollbars
// ----------------------------------------------------------------------------

std::wstring Application::tooltipLabelForId(int id) const {
    switch (static_cast<UINT>(id)) {
    case ID_NEW: return tr(L"\u65B0\u5EFA", L"New");
    case ID_OPEN: return tr(L"\u6253\u5F00", L"Open");
    case ID_SAVE: return tr(L"\u4FDD\u5B58", L"Save");
    case ID_SAVE_AS: return tr(L"\u53E6\u5B58\u4E3A / \u5BFC\u51FA PDF", L"Save As / Export PDF");
    case ID_VIEW_EDITOR: return tr(L"\u6E90\u7801\u89C6\u56FE", L"Code View");
    case ID_VIEW_SPLIT: return tr(L"\u53CC\u680F\u89C6\u56FE", L"Split View");
    case ID_VIEW_PREVIEW: return tr(L"\u9884\u89C8\u89C6\u56FE", L"Preview");
    case ID_FORMAT_H1:
    case ID_FORMAT_H2:
    case ID_FORMAT_BOLD:
    case ID_FORMAT_ITALIC:
    case ID_FORMAT_CODE:
    case ID_FORMAT_QUOTE:
    case ID_FORMAT_UL:
    case ID_FORMAT_LINK:
    case ID_FORMAT_HR: {
        std::wstring lbl = formatItemLabel(static_cast<UINT>(id));
        for (const auto& spec : kFormatSpecs) {
            if (spec.id == static_cast<UINT>(id)) {
                const std::wstring sc = HotkeyManager::formatChord(hotkeys_.chordFor(spec.hotkey));
                if (!sc.empty()) {
                    lbl += L"  ";
                    lbl += sc;
                }
                break;
            }
        }
        return lbl;
    }
    case ID_WIN_MIN:
        return tr(L"\u6700\u5C0F\u5316", L"Minimize");
    case ID_WIN_CLOSE:
        return tr(L"\u5173\u95ED", L"Close");
    case ID_SYNTAX_OVERFLOW:
        return tr(L"\u66F4\u591A\u8BED\u6CD5", L"More formatting");
    case ID_SYNTAX_TOGGLE:
        return syntaxBarExpanded_
            ? tr(L"\u6536\u8D77\u8BED\u6CD5\u680F", L"Collapse syntax bar")
            : tr(L"\u5C55\u5F00\u8BED\u6CD5\u680F", L"Expand syntax bar");
    case ID_FONT_POPOVER:
        return isEnglishUi()
            ? (L"Font Size (" + std::to_wstring(settings_.fontSizePt) + L")")
            : (L"\u5B57\u53F7\uFF08" + std::to_wstring(settings_.fontSizePt) + L"\uFF09");
    default: return {};
    }
}

void Application::updateTooltipForHover(int nextHoverId) {
    if (!window_) return;
    if (nextHoverId == 0 || (fontPopoverVisible_ && nextHoverId == static_cast<int>(ID_FONT_POPOVER))) {
        hideTooltip();
        return;
    }
    const std::wstring lbl = tooltipLabelForId(nextHoverId);
    if (lbl.empty()) {
        hideTooltip();
        return;
    }
    if (tooltipVisible_) {
        if (tooltipTargetId_ != nextHoverId) {
            showTooltipForId(nextHoverId);
        }
        return;
    }
    tooltipPendingId_ = nextHoverId;
    KillTimer(window_, TIMER_TOOLTIP);
    SetTimer(window_, TIMER_TOOLTIP, 340, nullptr);
}

void Application::showTooltipForId(int id) {
    if (!window_ || IsIconic(window_)) return;
    ensureTooltipWindow();
    if (!tooltip_) return;
    if (fontPopoverVisible_ && id == static_cast<int>(ID_FONT_POPOVER)) {
        hideTooltip();
        return;
    }
    const std::wstring lbl = tooltipLabelForId(id);
    if (lbl.empty()) {
        hideTooltip();
        return;
    }
    const RECT anchor = rectForMainId(id);
    if (anchor.right <= anchor.left || anchor.bottom <= anchor.top) {
        hideTooltip();
        return;
    }

    const bool isSyntaxHeaderItem =
        id == static_cast<int>(ID_SYNTAX_TOGGLE) ||
        id == static_cast<int>(ID_SYNTAX_OVERFLOW) ||
        (id >= static_cast<int>(ID_FORMAT_H1) && id <= static_cast<int>(ID_FORMAT_HR));
    const bool isWindowCtrlItem =
        id == static_cast<int>(ID_WIN_MIN) ||
        id == static_cast<int>(ID_WIN_CLOSE);
    if (isSyntaxHeaderItem) {
        if (settingsPageVisible_ || syntaxHeaderRect_.right <= syntaxHeaderRect_.left) {
            hideTooltip();
            return;
        }
    } else if (!isWindowCtrlItem && (anchor.bottom <= railClipRect_.top || anchor.top >= railClipRect_.bottom)) {
        hideTooltip();
        return;
    }

    const int dpi = px::windowDpi(window_);
    HDC tdc = GetDC(window_);
    const int txtW = tdc ? px::measureTextWidth(tdc, lbl, uiCaptionFont_) : px::dpiScale(60, dpi);
    if (tdc) ReleaseDC(window_, tdc);

    tooltipText_ = lbl;
    tooltipTargetId_ = id;
    tooltipVisible_ = true;
    tooltipW_ = txtW + px::dpiScale(20, dpi);
    tooltipH_ = px::dpiScale(26, dpi);

    const int gap = px::dpiScale(8, dpi);
    POINT pt{};
    if (isSyntaxHeaderItem || isWindowCtrlItem) {
        const int cx = (anchor.left + anchor.right) / 2;
        pt = POINT{cx - tooltipW_ / 2, static_cast<int>(anchor.bottom) + px::dpiScale(6, dpi)};
    } else {
        const int cy = (anchor.top + anchor.bottom) / 2;
        pt = POINT{railIslandRect_.left - gap - tooltipW_, cy - tooltipH_ / 2};
    }
    ClientToScreen(window_, &pt);

    HMONITOR mon = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        const int edgePad = px::dpiScale(4, dpi);
        pt.x = std::clamp(static_cast<int>(pt.x), static_cast<int>(mi.rcWork.left) + edgePad,
            std::max(static_cast<int>(mi.rcWork.left) + edgePad, static_cast<int>(mi.rcWork.right) - tooltipW_ - edgePad));
        pt.y = std::clamp(static_cast<int>(pt.y), static_cast<int>(mi.rcWork.top) + edgePad,
            std::max(static_cast<int>(mi.rcWork.top) + edgePad, static_cast<int>(mi.rcWork.bottom) - tooltipH_ - edgePad));
    }

    SetWindowPos(tooltip_, HWND_TOP, pt.x, pt.y, tooltipW_, tooltipH_, SWP_NOACTIVATE);
    if (!tooltipUsesDwmRound_) {
        const int diam = px::dpiScale(static_cast<int>(apple::kChipRadiusDp * 2.0f), dpi);
        HRGN rgn = CreateRoundRectRgn(0, 0, tooltipW_ + 1, tooltipH_ + 1, diam, diam);
        if (rgn && SetWindowRgn(tooltip_, rgn, TRUE) == 0) {
            DeleteObject(rgn);
        }
    }
    ShowWindow(tooltip_, SW_SHOWNOACTIVATE);
    InvalidateRect(tooltip_, nullptr, FALSE);
    UpdateWindow(tooltip_);
}

void Application::hideTooltip() {
    if (window_) KillTimer(window_, TIMER_TOOLTIP);
    tooltipPendingId_ = 0;
    tooltipTargetId_ = 0;
    if (!tooltipVisible_) return;
    tooltipVisible_ = false;
    if (tooltip_ && IsWindowVisible(tooltip_)) {
        ShowWindow(tooltip_, SW_HIDE);
    }
}

LRESULT Application::handleTooltip(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC rawDc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        {
            px::DoubleBuffer buf(rawDc, rc);
            HDC dc = buf.dc();
            const int dpi = px::windowDpi(window_);
            px::fillSolid(dc, rc, palette_.inverseSurface);
            if (!tooltipUsesDwmRound_) {
                px::strokeRoundRect(dc, rc, px::dpiScaleF(apple::kChipRadiusDp, dpi),
                    blendColor(palette_.inverseSurface, palette_.inverseOnSurface, 0.22f), 1.0f);
            }
            px::drawText(dc, rc, tooltipText_, palette_.inverseOnSurface, uiCaptionFont_,
                DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

Application::PaneScrollbarState& Application::paneScrollbar(ScrollPane pane) {
    return (pane == ScrollPane::Preview) ? previewScroll_ : editorScroll_;
}

const Application::PaneScrollbarState& Application::paneScrollbar(ScrollPane pane) const {
    return (pane == ScrollPane::Preview) ? previewScroll_ : editorScroll_;
}

Application::ScrollPane Application::activeDraggingScrollPane() const {
    if (previewScroll_.dragging) return ScrollPane::Preview;
    if (editorScroll_.dragging) return ScrollPane::Editor;
    return ScrollPane::None;
}

bool Application::isDraggingAnyScrollbar() const {
    return editorScroll_.dragging || previewScroll_.dragging;
}

void Application::resetPaneScrollbar(PaneScrollbarState& sb) {
    const bool wasDragging = sb.dragging;
    sb.trackRect = RECT{0, 0, 0, 0};
    sb.thumbRect = RECT{0, 0, 0, 0};
    sb.canScroll = false;
    sb.hovered = false;
    sb.thumbHovered = false;
    sb.dragging = false;
    sb.dragOffset = 0;
    sb.ratio = 0.0;
    sb.thumbFrac = 1.0;
    sb.alpha = 0.0f;
    sb.hoverT = 0.0f;
    sb.holdUntilQpc = 0;
    if (wasDragging && window_ && !isDraggingAnyScrollbar() &&
        !draggingSplit_ && !draggingTab_ && !tabDragPending_ && GetCapture() == window_) {
        ReleaseCapture();
    }
}

void Application::invalidatePaneScrollbar(const PaneScrollbarState& sb) {
    if (!window_ || settingsPageVisible_) return;
    if (sb.trackRect.right <= sb.trackRect.left || sb.trackRect.bottom <= sb.trackRect.top) return;
    RECT dirty{
        sb.trackRect.left - 1,
        sb.trackRect.top - 1,
        sb.trackRect.right,
        sb.trackRect.bottom + 1
    };
    if (workspaceCardRect_.right > workspaceCardRect_.left && workspaceCardRect_.bottom > workspaceCardRect_.top) {
        dirty.left = std::max(dirty.left, workspaceCardRect_.left + 1);
        dirty.top = std::max(dirty.top, workspaceCardRect_.top + 1);
        dirty.right = std::min(dirty.right, workspaceCardRect_.right - 1);
        dirty.bottom = std::min(dirty.bottom, workspaceCardRect_.bottom - 1);
    }
    if (dirty.right > dirty.left && dirty.bottom > dirty.top) {
        InvalidateRect(window_, &dirty, FALSE);
    }
}

void Application::updatePaneScrollbar(ScrollPane pane, bool wake) {
    if (pane == ScrollPane::None) return;
    PaneScrollbarState& sb = paneScrollbar(pane);
    if (!window_ || settingsPageVisible_) {
        sb.canScroll = false;
        sb.thumbRect = RECT{0, 0, 0, 0};
        return;
    }

    const bool isPreview = (pane == ScrollPane::Preview);
    const bool showPane = isPreview
        ? (settings_.viewMode != ViewMode::Editor && preview_ != nullptr)
        : (settings_.viewMode != ViewMode::Preview && editor_ != nullptr);

    double maxPx = 0.0;
    double posPx = 0.0;
    double viewH = 1.0;
    if (showPane) {
        if (isPreview) {
            maxPx = static_cast<double>(previewView_.maxScrollPx());
            posPx = static_cast<double>(previewView_.scrollYPx());
            viewH = std::max(1.0, static_cast<double>(previewView_.viewportHeightPx()));
        } else {
            maxPx = static_cast<double>(sciSend(SCI_GETVSCROLLPIXELMAX, 0, 0));
            posPx = static_cast<double>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
            RECT ec{};
            GetClientRect(editor_, &ec);
            viewH = std::max(1.0, static_cast<double>(ec.bottom - ec.top));
        }
    }

    const bool useWindowedGlobalBar = isPreview && previewWindowActive_ && previewWindowTotalLines_ > 1;
    const bool canScroll = showPane && sb.trackRect.bottom > sb.trackRect.top &&
        (maxPx > 0.5 || (useWindowedGlobalBar && (previewWindowTruncTop_ || previewWindowTruncBot_)));
    const bool prevCan = sb.canScroll;
    const RECT prevThumb = sb.thumbRect;
    sb.canScroll = canScroll;

    if (!canScroll) {
        const bool hadVisual = prevCan || sb.alpha > 0.0f;
        const bool wasDragging = sb.dragging;
        sb.thumbRect = RECT{0, 0, 0, 0};
        sb.ratio = 0.0;
        sb.thumbFrac = 1.0;
        sb.hovered = false;
        sb.thumbHovered = false;
        sb.dragging = false;
        sb.alpha = 0.0f;
        sb.hoverT = 0.0f;
        sb.holdUntilQpc = 0;
        if (wasDragging && window_ && !isDraggingAnyScrollbar() &&
            !draggingSplit_ && !draggingTab_ && !tabDragPending_ && GetCapture() == window_) {
            ReleaseCapture();
        }
        if (hadVisual) {
            invalidatePaneScrollbar(sb);
        }
        if (!editorScroll_.canScroll && !previewScroll_.canScroll) {
            stopWorkspaceScrollAnim();
        }
        return;
    }

    if (useWindowedGlobalBar) {
        const double curGlobal = previewCurrentGlobalDocLine();
        const WindowedScrollbarMetrics wm = computeWindowedPreviewScrollbarMetrics(
            curGlobal,
            previewWindowStartLine_,
            previewWindowEndLine_,
            previewWindowTotalLines_,
            posPx,
            maxPx,
            viewH,
            previewWindowTruncTop_,
            previewWindowTruncBot_);
        if (!sb.dragging) {
            if (previewWindowHasInFlightDragTarget_) {
                sb.ratio = std::clamp(
                    previewWindowInFlightDragTargetLine_ / static_cast<double>(std::max(1, previewWindowTotalLines_ - 1)),
                    0.0, 1.0);
            } else {
                sb.ratio = wm.ratio;
            }
        }
        sb.thumbFrac = wm.thumbFrac;
    } else {
        if (!sb.dragging) {
            sb.ratio = std::clamp(posPx / maxPx, 0.0, 1.0);
        }
        sb.thumbFrac = std::clamp(viewH / (viewH + maxPx), 0.02, 1.0);
    }

    const int dpi = px::windowDpi(window_);
    const int trackTop = static_cast<int>(sb.trackRect.top);
    const int trackH = std::max(1, static_cast<int>(sb.trackRect.bottom - sb.trackRect.top));
    const int minThumbH = std::min(trackH, px::dpiScale(30, dpi));
    const int thumbH = std::clamp(static_cast<int>(std::lround(trackH * sb.thumbFrac)), minThumbH, trackH);
    const int travel = std::max(0, trackH - thumbH);
    const int thumbTop = trackTop + static_cast<int>(std::lround(travel * sb.ratio));
    sb.thumbRect = RECT{sb.trackRect.left, thumbTop, sb.trackRect.right, thumbTop + thumbH};

    if (wake) {
        wakePaneScrollbar(pane, true);
    } else if (!rectEqual(prevThumb, sb.thumbRect) && sb.alpha > 0.005f) {
        invalidatePaneScrollbar(sb);
    }
}

void Application::updateWorkspaceScrollbars(bool wake) {
    updatePaneScrollbar(ScrollPane::Editor, wake);
    updatePaneScrollbar(ScrollPane::Preview, wake);
}

void Application::applyPaneScrollRatio(ScrollPane pane, double ratio, bool allowUpdateWindow) {
    if (pane == ScrollPane::None) return;
    const double clamped = std::clamp(ratio, 0.0, 1.0);
    PaneScrollbarState& activeSb = paneScrollbar(pane);
    activeSb.ratio = clamped;

    const bool showEditor = settings_.viewMode != ViewMode::Preview && editor_ != nullptr;
    const bool showPreview = settings_.viewMode != ViewMode::Editor && preview_ != nullptr;
    bool scrollEditor = false;
    bool scrollPreview = false;

    claimScrollSyncLeader(pane);

    const bool prevSyncing = syncingScroll_;
    syncingScroll_ = true;
    if (pane == ScrollPane::Editor && showEditor) {
        lastProgrammaticEditorScrollPx_ = -1;
        const auto edMaxPx = static_cast<double>(sciSend(SCI_GETVSCROLLPIXELMAX, 0, 0));
        if (edMaxPx > 0.5) {
            const auto targetPx = static_cast<WPARAM>(std::llround(clamped * edMaxPx));
            sciSend(SCI_SETVSCROLLPIXELPOS, targetPx, 0);
        } else {
            sciSend(SCI_SETVSCROLLPIXELPOS, 0, 0);
        }
        scrollEditor = true;
        const size_t docLen = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
        if (shouldUseWindowedSyntax(docLen)) {
            if (window_) {
                if (!restylePending_) {
                    restylePending_ = true;
                    SetTimer(window_, TIMER_RESTYLE_DEBOUNCE, 45, nullptr);
                }
            } else {
                restyleEditor();
            }
        }
        if (showPreview && settings_.syncScroll) {
            syncPreviewToEditor(false);
            scheduleWindowedPreviewRecenterIfNeeded(editorTopDocLine());
            scrollPreview = true;
        }
    } else if (pane == ScrollPane::Preview && showPreview) {
        if (previewWindowActive_ && previewWindowTotalLines_ > 1) {
            const double targetLine = clamped * static_cast<double>(std::max(1, previewWindowTotalLines_ - 1));
            if (showEditor && settings_.syncScroll) {
                const int beforePx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
                const int edTargetPx = editorScrollPxForDocLine(targetLine);
                sciSend(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(edTargetPx), 0);
                const int actualPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
                lastProgrammaticEditorScrollPx_ = (actualPx != beforePx) ? actualPx : -1;
                scrollPreviewToGlobalDocLine(targetLine, false);
                scheduleWindowedPreviewRecenterIfNeeded(targetLine, true);
                scrollEditor = true;
                scrollPreview = true;
            } else {
                if (settings_.viewMode == ViewMode::Preview && settings_.syncScroll && editor_) {
                    const int beforePx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
                    const int edTargetPx = editorScrollPxForDocLine(targetLine);
                    sciSend(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(edTargetPx), 0);
                    const int actualPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
                    lastProgrammaticEditorScrollPx_ = (actualPx != beforePx) ? actualPx : -1;
                }
                scrollPreviewToGlobalDocLine(targetLine, false);
                scheduleWindowedPreviewRecenterIfNeeded(targetLine, true);
                scrollPreview = true;
            }
        } else {
            previewView_.setScrollRatio(clamped, false);
            scrollPreview = true;
            if (showEditor && settings_.syncScroll) {
                syncEditorToPreview();
                scrollEditor = true;
            }
        }
    }
    if (allowUpdateWindow) {
        if (scrollEditor && IsWindowVisible(editor_)) {
            UpdateWindow(editor_);
        }
        if (scrollPreview && IsWindowVisible(preview_)) {
            UpdateWindow(preview_);
        }
    }
    syncingScroll_ = prevSyncing;

    updatePaneScrollbar(pane, false);
    invalidatePaneScrollbar(activeSb);
    if (settings_.syncScroll) {
        const ScrollPane other = (pane == ScrollPane::Editor) ? ScrollPane::Preview : ScrollPane::Editor;
        if ((other == ScrollPane::Editor && scrollEditor) || (other == ScrollPane::Preview && scrollPreview)) {
            updatePaneScrollbar(other, true);
        }
    }
    if (allowUpdateWindow && window_ && (editorScroll_.alpha > 0.005f || previewScroll_.alpha > 0.005f)) {
        UpdateWindow(window_);
    } else if (!allowUpdateWindow) {
        vsyncClock_.requestOneShot();
    }
}

void Application::wakePaneScrollbar(ScrollPane pane, bool extendHold) {
    if (pane == ScrollPane::None || !window_ || settingsPageVisible_) return;
    PaneScrollbarState& sb = paneScrollbar(pane);
    if (!sb.canScroll) return;
    const LONGLONG now = qpcNow();
    if (extendHold) {
        static const LONGLONG freq = [] {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            return f.QuadPart;
        }();
        sb.holdUntilQpc = now + (freq * 115) / 100;
    }
    if (!wsScrollAnimActive_ || wsScrollHoldPending_) {
        wsScrollAnimActive_ = true;
        wsScrollHoldPending_ = false;
        wsScrollAnimLastQpc_ = now;
        KillTimer(window_, TIMER_WS_SCROLL_HOLD);
        vsyncClock_.requestActive(kVsyncWsScrollbars);
        vsyncClock_.requestOneShot();
    }
    invalidatePaneScrollbar(sb);
}

void Application::stopWorkspaceScrollAnim() {
    wsScrollHoldPending_ = false;
    if (wsScrollAnimActive_) {
        wsScrollAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncWsScrollbars);
        if (window_) KillTimer(window_, TIMER_WS_SCROLL_HOLD);
    }
}

void Application::stepWorkspaceScrollAnim() {
    if (!wsScrollAnimActive_ || !window_ || settingsPageVisible_) {
        stopWorkspaceScrollAnim();
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(wsScrollAnimLastQpc_, now), 0.001, 0.05);
    wsScrollAnimLastQpc_ = now;

    bool anyAnimating = false;
    bool anyHoldWaiting = false;
    UINT minHoldRemMs = 0xFFFFFFFFu;
    bool anyDirty = false;
    auto stepOne = [&](PaneScrollbarState& sb) {
        if (!sb.canScroll) {
            if (sb.alpha > 0.001f || sb.hoverT > 0.001f) {
                sb.alpha = 0.0f;
                sb.hoverT = 0.0f;
                invalidatePaneScrollbar(sb);
                anyDirty = true;
            }
            return;
        }
        const bool activeHoverOrDrag = sb.hovered || sb.dragging;
        const bool holdActive = (now < sb.holdUntilQpc);
        const float targetAlpha = (activeHoverOrDrag || holdActive) ? 1.0f : 0.0f;
        const float targetHover = activeHoverOrDrag ? 1.0f : 0.0f;

        const float prevAlpha = sb.alpha;
        const float prevHover = sb.hoverT;

        if (targetAlpha > sb.alpha) {
            sb.alpha = std::min(targetAlpha, sb.alpha + static_cast<float>(dt / 0.11));
        } else if (targetAlpha < sb.alpha) {
            sb.alpha = std::max(targetAlpha, sb.alpha - static_cast<float>(dt / 0.32));
        }

        if (targetHover > sb.hoverT) {
            sb.hoverT = std::min(targetHover, sb.hoverT + static_cast<float>(dt / 0.10));
        } else if (targetHover < sb.hoverT) {
            sb.hoverT = std::max(targetHover, sb.hoverT - static_cast<float>(dt / 0.16));
        }

        if (std::abs(sb.alpha - prevAlpha) > 0.001f || std::abs(sb.hoverT - prevHover) > 0.001f) {
            invalidatePaneScrollbar(sb);
            anyDirty = true;
        }

        const bool settled = (std::abs(sb.alpha - targetAlpha) < 0.002f) &&
                             (std::abs(sb.hoverT - targetHover) < 0.002f);
        if (settled) {
            sb.alpha = targetAlpha;
            sb.hoverT = targetHover;
            if (!activeHoverOrDrag && holdActive) {
                const double remSec = std::max(0.0, qpcSeconds(now, sb.holdUntilQpc));
                const UINT remMs = std::max<UINT>(16u, static_cast<UINT>(std::ceil(remSec * 1000.0)) + 8u);
                minHoldRemMs = std::min(minHoldRemMs, remMs);
                anyHoldWaiting = true;
            }
        } else {
            anyAnimating = true;
        }
    };

    stepOne(editorScroll_);
    stepOne(previewScroll_);

    if (anyDirty && !inVsyncStep_) {
        UpdateWindow(window_);
    }
    // Perf: While settled at full opacity waiting for holdUntilQpc to expire, arm a single
    // one-shot timer for the remaining hold duration instead of running VSync ticks while idle.
    if (anyAnimating) {
        if (wsScrollHoldPending_) {
            wsScrollHoldPending_ = false;
            KillTimer(window_, TIMER_WS_SCROLL_HOLD);
            vsyncClock_.requestActive(kVsyncWsScrollbars);
        }
    } else if (anyHoldWaiting) {
        wsScrollHoldPending_ = true;
        vsyncClock_.clearActive(kVsyncWsScrollbars);
        SetTimer(window_, TIMER_WS_SCROLL_HOLD, minHoldRemMs, nullptr);
    } else {
        stopWorkspaceScrollAnim();
    }
}

// ----------------------------------------------------------------------------
// [SECTION:LANGUAGE_AND_THEME_REFRESH] Runtime UI localization and Material theme rebuild
// ----------------------------------------------------------------------------

void Application::refreshLanguage() {
    hideTooltip();
    const bool eng = isEnglishUi();
    constexpr std::wstring_view kZhPrefix = L"\u672A\u547D\u540D";
    constexpr std::wstring_view kEnPrefix = L"Untitled";
    const std::wstring_view fromPrefix = eng ? kZhPrefix : kEnPrefix;
    const std::wstring_view toPrefix = eng ? kEnPrefix : kZhPrefix;
    for (auto& tab : tabs_) {
        if (tab.path.empty() && tab.untitledName.size() >= fromPrefix.size() + 3 &&
            tab.untitledName.compare(0, fromPrefix.size(), fromPrefix) == 0 &&
            tab.untitledName.compare(tab.untitledName.size() - 3, 3, L".md") == 0) {
            tab.untitledName = std::wstring(toPrefix) + tab.untitledName.substr(fromPrefix.size());
        }
        tab.cachedLabel.clear();
        tab.cachedDpi = 0;
    }
    tabLabelsDirty_ = true;
    if (preview_) {
        previewView_.setEnglishUi(eng);
    }
    if (tabDropdown_) {
        tabDropdownContentDirty_ = true;
    }
    stopSubPageAnimation(true);
    stopPageAnimation(true, false);
    settingsBufClean_ = false;
    updateTitle();
    layout();
    RedrawWindow(window_, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    repositionRailOverlay();
    if (langAnimActive_) {
        langAnimLastQpc_ = qpcNow();
    }
    if (themeAnimActive_) {
        themeAnimLastQpc_ = qpcNow();
    }
    if (backdropAnimActive_) {
        backdropAnimLastQpc_ = qpcNow();
    }
    if (previewPosAnimActive_) {
        previewPosAnimLastQpc_ = qpcNow();
    }
    if (railPosAnimActive_) {
        railPosAnimLastQpc_ = qpcNow();
    }
    if (switchAnimActive_) {
        switchAnimLastQpc_ = qpcNow();
    }
}

// Perf: Ignore noisy WM_SETTINGCHANGE broadcasts unless dark mode, accent seed, or system UI font actually changed.
void Application::handleSystemThemeRefresh() {
    const MaterialPalette nextPalette = buildPaletteForSettings(settings_);
    const std::wstring prevSysFont(px::systemDefaultFontFamily());
    px::refreshSystemDefaultFont();
    const bool sysFontChanged = (prevSysFont != px::systemDefaultFontFamily());
    bool fontsChanged = false;
    if (sysFontChanged) {
        invalidateSystemFontCache();
        refreshSystemDefaultFontCache();
        const ResolvedFonts nextFonts = resolveFontConfig(settings_.fonts);
        fontsChanged = (nextFonts != resolvedFonts_);
    }
    const bool paletteChanged = (nextPalette.dark != palette_.dark) || (nextPalette.seed != palette_.seed);
    if (!paletteChanged && !fontsChanged && !sysFontChanged) {
        sysAccentPreviewValid_ = false;
        return;
    }
    refreshTheme(false);
}

void Application::refreshTheme(bool showFeedback) {
    ++fontVerifyGen_;
    {
        std::lock_guard<std::mutex> lock(fontVerifyMutex_);
        pendingVerifiedFonts_.reset();
    }
    px::refreshSystemDefaultFont();
    updateResolvedFonts();
    if (window_) {
        createFonts(px::windowDpi(window_));
        for (auto& tab : tabs_) tab.cachedDpi = 0;
    tabLabelsDirty_ = true;
    }
    palette_ = buildPaletteForSettings(settings_);
    sysAccentPreview_ = buildMaterialPalette(readSystemAccent(), false);
    sysAccentPreviewValid_ = true;
    settingsBufClean_ = false;
    settingsBufContentValid_ = false;
    if (toast_ && toastUsesDwmRound_) {
        const COLORREF borderCol = palette_.inverseSurface;
        DwmSetWindowAttribute(toast_, kDwmBorderColor, &borderCol, sizeof(borderCol));
    }
    if (fontPopover_) {
        if (fontPopoverUsesDwmRound_) {
            const COLORREF borderCol = palette_.dark
                ? blendColor(palette_.outlineVariant, palette_.onSurface, 0.24f)
                : palette_.outlineVariant;
            DwmSetWindowAttribute(fontPopover_, kDwmBorderColor, &borderCol, sizeof(borderCol));
        }
        if (fontPopoverVisible_) InvalidateRect(fontPopover_, nullptr, FALSE);
    }
    if (tabDropdown_) {
        tabDropdownContentDirty_ = true;
        if (tabDropdownWindowShown_) {
            repositionTabDropdown();
        }
    }
    if (tooltip_) {
        if (tooltipUsesDwmRound_) {
            const COLORREF borderCol = palette_.inverseSurface;
            DwmSetWindowAttribute(tooltip_, kDwmBorderColor, &borderCol, sizeof(borderCol));
        }
        if (tooltipVisible_) InvalidateRect(tooltip_, nullptr, FALSE);
    }

    const wchar_t* themeName = palette_.dark ? L"DarkMode_Explorer" : L"Explorer";
    if (editor_) {
        SetWindowTheme(editor_, themeName, nullptr);
        syncEditorTechnology();
        applyEditorTheme();
        restyleEditor();
    }
    if (preview_) {
        previewView_.setFonts(resolvedFonts_);
        previewView_.setEnglishUi(isEnglishUi());
        previewView_.setTheme(palette_);
    }
    if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
    stopSubPageAnimation(true);
    stopPageAnimation(true, false);
    layout();
    applyDwmAttributes();
    RedrawWindow(window_, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    repositionRailOverlay();
    if (themeAnimActive_) {
        themeAnimLastQpc_ = qpcNow();
    }
    if (backdropAnimActive_) {
        backdropAnimLastQpc_ = qpcNow();
    }
    if (langAnimActive_) {
        langAnimLastQpc_ = qpcNow();
    }
    if (previewPosAnimActive_) {
        previewPosAnimLastQpc_ = qpcNow();
    }
    if (railPosAnimActive_) {
        railPosAnimLastQpc_ = qpcNow();
    }
    if (switchAnimActive_) {
        switchAnimLastQpc_ = qpcNow();
    }
    if (showFeedback) {
        showToast(palette_.dark
            ? tr(L"\u5DF2\u5207\u6362\u81F3\u6DF1\u8272\u4E3B\u9898", L"Switched to Dark theme")
            : tr(L"\u5DF2\u5207\u6362\u81F3\u6D45\u8272\u4E3B\u9898", L"Switched to Light theme"));
    }
}

// ----------------------------------------------------------------------------
// [SECTION:TAB_LIFECYCLE_AND_STRIP_ANIMATION] Multi-tab Scintilla docs, spring strip layout, close/reopen
// ----------------------------------------------------------------------------

Application::TabState* Application::activeTabPtr() {
    if (activeTab_ < 0 || activeTab_ >= static_cast<int>(tabs_.size())) return nullptr;
    return &tabs_[static_cast<size_t>(activeTab_)];
}

const Application::TabState* Application::activeTabPtr() const {
    if (activeTab_ < 0 || activeTab_ >= static_cast<int>(tabs_.size())) return nullptr;
    return &tabs_[static_cast<size_t>(activeTab_)];
}

bool Application::isActiveDirty() const {
    const TabState* tab = activeTabPtr();
    return tab && tab->dirty;
}

bool Application::hasDirtyTabs() const {
    for (const auto& tab : tabs_) {
        if (tab.dirty) return true;
    }
    return false;
}

intptr_t Application::createScintillaDoc() {
    if (!editor_) return 0;
    return static_cast<intptr_t>(sciSend(SCI_CREATEDOCUMENT, 0, SC_DOCUMENTOPTION_DEFAULT));
}

void Application::configureScintillaDoc() {
    if (!editor_) return;
    sciSend(SCI_SETCODEPAGE, SC_CP_UTF8, 0);
    sciSend(SCI_SETEOLMODE, SC_EOL_CRLF, 0);
    sciSend(SCI_SETTABWIDTH, 4, 0);
    sciSend(SCI_SETUNDOCOLLECTION, 1, 0);
}

// Invariant: Release every Scintilla document pointer before editor_ is destroyed;
// SCI_SETDOCPOINTER(0) detaches the active view first so the final SCI_RELEASEDOCUMENT frees it.
void Application::releaseAllTabDocs() {
    if (editor_ && IsWindow(editor_)) {
        sciSend(SCI_SETDOCPOINTER, 0, 0);
        for (auto& tab : tabs_) {
            if (tab.sciDoc != 0) {
                sciSend(SCI_RELEASEDOCUMENT, 0, tab.sciDoc);
                tab.sciDoc = 0;
            }
        }
    }
    tabs_.clear();
    activeTab_ = 0;
}

void Application::resetTabSwitchScrollState() {
    if (editor_ && IsWindow(editor_)) {
        sciSend(SCI_WIN_CANCEL_SMOOTH_SCROLL, 0, 0);
    }
    editorSmoothActive_ = false;
    vsyncClock_.clearActive(kVsyncEditorScroll);
    if (preview_) {
        previewView_.cancelSmoothScroll();
    }
    scrollSyncLeaderPane_ = static_cast<int>(ScrollPane::None);
    scrollSyncLeaderQpc_ = 0;
    lastProgrammaticEditorScrollPx_ = -1;
    needSyncEditorFromPreview_ = false;
    needSyncPreviewFromEditor_ = false;
    needWindowedPreviewCheckFromPreview_ = false;
}

void Application::restoreEditorSelectionAndScroll(
    intptr_t anchorPos,
    intptr_t caretPos,
    bool hasSavedTopDocLine,
    double editorTopDocLine,
    int editorScrollPx,
    int editorXOffset) {
    if (!editor_) return;
    const auto docLen = static_cast<intptr_t>(std::max<LRESULT>(0, sciSend(SCI_GETTEXTLENGTH, 0, 0)));
    const auto clampedCaret = std::clamp(caretPos, intptr_t{0}, docLen);
    const auto clampedAnchor = std::clamp(anchorPos, intptr_t{0}, docLen);
    // Use SCI_SETEMPTYSELECTION + SCI_SETANCHOR instead of SCI_SETSEL so an offscreen caret
    // never triggers EnsureCaretVisible() or spurious smooth-scroll wakes.
    sciSend(SCI_SETEMPTYSELECTION, static_cast<WPARAM>(clampedCaret), 0);
    if (clampedAnchor != clampedCaret) {
        sciSend(SCI_SETANCHOR, static_cast<WPARAM>(clampedAnchor), 0);
    }
    const int beforeScrollPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
    const int restoreScrollPx = hasSavedTopDocLine
        ? editorScrollPxForDocLine(editorTopDocLine, true)
        : std::max(0, editorScrollPx);
    sciSend(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(restoreScrollPx), 0);
    const int actualScrollPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
    lastProgrammaticEditorScrollPx_ = (actualScrollPx != beforeScrollPx) ? actualScrollPx : -1;
    sciSend(SCI_SETXOFFSET, static_cast<WPARAM>(std::max(0, editorXOffset)), 0);
}

void Application::saveActiveTabViewState() {
    TabState* tab = activeTabPtr();
    if (!tab || !editor_) return;
    tab->caretPos = static_cast<intptr_t>(sciSend(SCI_GETCURRENTPOS, 0, 0));
    tab->anchorPos = static_cast<intptr_t>(sciSend(SCI_GETANCHOR, 0, 0));
    tab->editorScrollPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
    tab->editorTopDocLine = editorDocLineAtScrollPx(tab->editorScrollPx);
    tab->hasSavedTopDocLine = true;
    tab->editorXOffset = static_cast<int>(sciSend(SCI_GETXOFFSET, 0, 0));
    tab->approxBytes = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    if (preview_) {
        tab->previewScrollRatio = previewView_.scrollRatio();
        if (previewWindowActive_ && previewWindowTabId_ == tab->id) {
            tab->previewTopDocLine = previewCurrentGlobalDocLine();
            tab->hasSavedPreviewTopDocLine = true;
        } else {
            tab->hasSavedPreviewTopDocLine = false;
        }
    }
    if (tab->sciDoc != 0) {
        std::string().swap(tab->document.utf8);
    }
}

// Invariant: To save RAM, inactive tabs keep text only inside their Scintilla document;
// temporarily swap SCI_SETDOCPOINTER (with initializing_/syncingScroll_ guarded) to extract UTF-8 on demand.
void Application::ensureTabDocumentLoaded(TabState& tab) {
    if (!editor_) return;
    TabState* active = activeTabPtr();
    if (&tab == active) {
        readEditor();
        return;
    }
    if (tab.sciDoc == 0 || !tab.document.utf8.empty()) return;

    const intptr_t activeDoc = active ? active->sciDoc : 0;
    const intptr_t prevCaret = static_cast<intptr_t>(sciSend(SCI_GETCURRENTPOS, 0, 0));
    const intptr_t prevAnchor = static_cast<intptr_t>(sciSend(SCI_GETANCHOR, 0, 0));
    const int prevScrollPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
    const double prevTopDocLine = editorDocLineAtScrollPx(prevScrollPx);
    const int prevXOffset = static_cast<int>(sciSend(SCI_GETXOFFSET, 0, 0));

    initializing_ = true;
    syncingScroll_ = true;
    sciSend(SCI_SETDOCPOINTER, 0, tab.sciDoc);
    const auto length = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    if (length > 0) {
        const char* ptr = reinterpret_cast<const char*>(sciSend(SCI_GETCHARACTERPOINTER, 0, 0));
        if (ptr) {
            tab.document.utf8.assign(ptr, length);
        } else {
            tab.document.utf8.resize(length + 1);
            sciSend(SCI_GETTEXT, length + 1, reinterpret_cast<LPARAM>(tab.document.utf8.data()));
            tab.document.utf8.resize(length);
        }
    }
    if (activeDoc != 0) {
        sciSend(SCI_SETDOCPOINTER, 0, activeDoc);
        restoreEditorSelectionAndScroll(prevAnchor, prevCaret, true, prevTopDocLine, prevScrollPx, prevXOffset);
    }
    syncingScroll_ = false;
    initializing_ = false;
}

void Application::bindTabToEditor(int index) {
    if (index < 0 || index >= static_cast<int>(tabs_.size()) || !editor_) return;
    activeTab_ = index;
    TabState& tab = tabs_[static_cast<size_t>(index)];
    previewParseGen_.fetch_add(1, std::memory_order_acq_rel);
    invalidateAppliedStyles();
    blockStateCache_.bindTab(tab.id);
    resetTabSwitchScrollState();

    initializing_ = true;
    syncingScroll_ = true;
    if (tab.sciDoc != 0) {
        sciSend(SCI_SETDOCPOINTER, 0, tab.sciDoc);
        if (!tab.document.utf8.empty()) {
            std::string().swap(tab.document.utf8);
        }
    }
    configureScintillaDoc();
    // Apply final line-number and readable-width margins BEFORE computing wrapped scroll offsets
    // so SCI_ENSUREVISIBLE wraps at the final text width and does not re-wrap after scroll restore.
    updateEditorMargins();
    const size_t docLen = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    const bool windowedSyntax = shouldUseWindowedSyntax(docLen);
    if (!windowedSyntax && (tab.sciDoc == 0 || tab.needsRestyle)) {
        restyleEditor();
    }
    restoreEditorSelectionAndScroll(
        tab.anchorPos,
        tab.caretPos,
        tab.hasSavedTopDocLine,
        tab.editorTopDocLine,
        tab.editorScrollPx,
        tab.editorXOffset);
    if (windowedSyntax) {
        restyleEditor();
    }
    initializing_ = false;
    InvalidateRect(editor_, nullptr, FALSE);

    if (preview_) {
        if (window_) {
            KillTimer(window_, TIMER_PREVIEW_DEBOUNCE);
            KillTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE);
        }
        resetLargeDocPreviewWindow();
        if (settings_.viewMode == ViewMode::Editor) {
            previewPendingSync_ = true;
            pendingRestorePreviewTabId_ = 0;
        } else {
            pendingRestorePreviewTabId_ = !settings_.syncScroll ? tab.id : 0;
            if (docLen > 64u * 1024u) {
                previewView_.setLoadingPlaceholder(true);
            }
            refreshPreview();
            if (!settings_.syncScroll && !previewWindowActive_) {
                previewView_.setScrollRatio(tab.previewScrollRatio, false);
            }
        }
    }
    syncingScroll_ = false;

    updateTitle();
    updateMetrics();
    updateWorkspaceScrollbars(false);
    layoutTabBar(false);
    ensureActiveTabVisible();
    if (window_) {
        invalidateTopBar();
        InvalidateRect(window_, &railIslandRect_, FALSE);
    }
}

void Application::refreshTabLabels() {
    if (!window_) return;
    const int dpi = px::windowDpi(window_);
    std::vector<std::wstring> paths;
    std::vector<std::wstring> untitled;
    paths.reserve(tabs_.size());
    untitled.reserve(tabs_.size());
    for (const auto& t : tabs_) {
        paths.push_back(t.path);
        untitled.push_back(t.untitledName);
    }
    const auto labels = buildTabDisplayLabels(paths, untitled, tr(L"\u672A\u547D\u540D.md", L"Untitled.md"));

    HDC tmpDc = nullptr;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto& tab = tabs_[i];
        const std::wstring& nextLabel = labels[i];
        if (tab.cachedLabel != nextLabel || tab.cachedDpi != dpi) {
            if (!tmpDc && uiSmallBoldFont_) tmpDc = GetDC(window_);
            tab.cachedLabel = nextLabel;
            if (tmpDc && uiSmallBoldFont_) {
                tab.cachedDpi = dpi;
                tab.cachedLabelW = px::measureTextWidth(tmpDc, nextLabel, uiSmallBoldFont_);
            } else {
                tab.cachedDpi = 0;
                tab.cachedLabelW = px::dpiScale(88, dpi);
            }
        }
    }
    if (tmpDc) ReleaseDC(window_, tmpDc);
}

TabBarMetrics Application::buildTabBarMetrics(int dpi) const {
    const int btnSz = topBarBtnSizePx(dpi);
    const int tabInsetV = topBarTabInsetVPx(dpi);
    const float footR = px::dpiScaleF(apple::kTabFootRadiusDp, dpi);
    const int footReachPx = static_cast<int>(std::ceil(footR * (1.0f + apple::kCornerSmoothing)));
    const int btnToTabGap = px::dpiScale(6, dpi);
    const int tabGap = px::dpiScale(4, dpi);
    const int overflowCtrlGap = px::dpiScale(4, dpi);
    const int overflowScrollGap = std::max(btnToTabGap, footReachPx + px::dpiScale(1, dpi));

    TabBarMetrics metrics{};
    metrics.bounds = tabBarBounds_;
    metrics.dropdownBtnSize = btnSz;
    metrics.dropdownBtnGap = btnToTabGap;
    metrics.tabGap = tabGap;
    metrics.minTabWidth = px::dpiScale(114, dpi);
    metrics.maxTabWidth = px::dpiScale(232, dpi);
    metrics.newBtnSize = btnSz;
    metrics.newBtnGap = btnToTabGap;
    metrics.scrollBtnWidth = px::dpiScale(26, dpi);
    metrics.scrollBtnGap = overflowScrollGap;
    metrics.overflowControlGap = overflowCtrlGap;
    metrics.buttonTopInset = tabInsetV;
    metrics.contentBottomInset = 0;
    metrics.closeBtnSize = px::dpiScale(20, dpi);
    metrics.closeRightPad = px::dpiScale(apple::kTabClosePadDp, dpi);
    return metrics;
}

void Application::layoutTabBar(bool invalidate) {
    if (!window_) return;
    if (settingsPageVisible_) {
        stopTabBarAnimation(true);
        tabBarLayout_ = {};
        hoveredTabHit_ = {};
        pressedTabHit_ = {};
        draggingTab_ = false;
        tabDragPending_ = false;
        dragTabIndex_ = -1;
        middlePressTabIndex_ = -1;
        if (invalidate) {
            invalidateTopBar();
        }
        return;
    }
    const int dpi = px::windowDpi(window_);
    if (tabLabelsDirty_ || lastTabLabelsDpi_ != dpi) {
        refreshTabLabels();
        tabLabelsDirty_ = false;
        lastTabLabelsDpi_ = dpi;
    }

    const TabBarMetrics metrics = buildTabBarMetrics(dpi);

    const int chromeW = px::dpiScale(66, dpi);
    const int naturalFloorW = px::dpiScale(200, dpi);
    std::vector<int> naturalWidths;
    naturalWidths.reserve(tabs_.size());
    for (const auto& t : tabs_) {
        naturalWidths.push_back(std::max(naturalFloorW, t.cachedLabelW + chromeW));
    }

    const int reqScroll = tabScrollAnimActive_
        ? static_cast<int>(std::lround(tabScrollAnimCur_))
        : tabScrollX_;
    TabBarLayout target = computeTabBarLayout(metrics, naturalWidths, reqScroll);

    bool needAnimLayout = tabAnimActive_ || !closingTabs_.empty() || tabScrollAnimActive_;
    if (!needAnimLayout && target.tabs.size() == tabs_.size()) {
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].animScale < 0.999 ||
                (tabs_[i].animWidth >= 0.0 && std::abs(tabs_[i].animWidth - static_cast<double>(target.tabs[i].width)) > 0.5)) {
                needAnimLayout = true;
                break;
            }
        }
    }

    if (!needAnimLayout || draggingTab_) {
        tabBarLayout_ = std::move(target);
        tabScrollX_ = tabBarLayout_.scrollX;
        tabScrollAnimCur_ = static_cast<double>(tabScrollX_);
        tabScrollAnimTarget_ = tabScrollAnimCur_;
        for (size_t i = 0; i < tabs_.size() && i < tabBarLayout_.tabs.size(); ++i) {
            tabs_[i].animScale = 1.0;
            tabs_[i].animScaleVel = 0.0;
            tabs_[i].animWidth = static_cast<double>(tabBarLayout_.tabs[i].width);
            tabs_[i].animWidthVel = 0.0;
        }
        if (invalidate) {
            invalidateTopBar();
        }
        return;
    }

    struct VisualSlot {
        bool isClosing = false;
        int index = -1;
        int width = 0;
        double scale = 1.0;
        int contentLeft = 0;
    };
    std::vector<VisualSlot> visualSlots;
    visualSlots.reserve(tabs_.size() + closingTabs_.size());
    std::vector<bool> closingPlaced(closingTabs_.size(), false);

    for (size_t i = 0; i < tabs_.size(); ++i) {
        const uint64_t tid = tabs_[i].id;
        for (size_t c = 0; c < closingTabs_.size(); ++c) {
            if (!closingPlaced[c] && closingTabs_[c].beforeTabId == tid) {
                const double sc = std::clamp(closingTabs_[c].animScale, 0.0, 1.0);
                const int w = std::max(0, static_cast<int>(std::lround(closingTabs_[c].startWidth * sc)));
                visualSlots.push_back({true, static_cast<int>(c), w, sc, 0});
                closingPlaced[c] = true;
            }
        }
        const int targetW = (i < target.tabs.size()) ? target.tabs[i].width : naturalFloorW;
        if (tabs_[i].animWidth < 0.0) {
            tabs_[i].animWidth = static_cast<double>(targetW) * std::clamp(tabs_[i].animScale, 0.0, 1.0);
        }
        const double sc = std::clamp(tabs_[i].animScale, 0.0, 1.0);
        const int w = std::max(0, static_cast<int>(std::lround(tabs_[i].animWidth)));
        visualSlots.push_back({false, static_cast<int>(i), w, sc, 0});
    }
    for (size_t c = 0; c < closingTabs_.size(); ++c) {
        if (!closingPlaced[c]) {
            const double sc = std::clamp(closingTabs_[c].animScale, 0.0, 1.0);
            const int w = std::max(0, static_cast<int>(std::lround(closingTabs_[c].startWidth * sc)));
            visualSlots.push_back({true, static_cast<int>(c), w, sc, 0});
            closingPlaced[c] = true;
        }
    }

    int curContentX = 0;
    for (size_t k = 0; k < visualSlots.size(); ++k) {
        visualSlots[k].contentLeft = curContentX;
        curContentX += visualSlots[k].width;
        if (k + 1 < visualSlots.size()) {
            const double gapScale = std::min(visualSlots[k].scale, visualSlots[k + 1].scale);
            curContentX += static_cast<int>(std::lround(static_cast<double>(metrics.tabGap) * gapScale));
        }
    }
    const int totalVisualW = curContentX;

    TabBarLayout out{};
    const int top = static_cast<int>(metrics.bounds.top);
    const int bottom = static_cast<int>(metrics.bounds.bottom);
    const int barH = bottom - top;
    out.dropdownBtnRect = target.dropdownBtnRect;
    const int tabsAreaLeft = (out.dropdownBtnRect.right > out.dropdownBtnRect.left)
        ? std::min(static_cast<int>(metrics.bounds.right), static_cast<int>(out.dropdownBtnRect.right) + std::max(0, metrics.dropdownBtnGap))
        : static_cast<int>(metrics.bounds.left);
    const int tabsAvailW = std::max(0, static_cast<int>(metrics.bounds.right) - tabsAreaLeft);
    const int newSz = std::min(std::max(16, metrics.newBtnSize), tabsAvailW);
    const int newH = std::min(newSz, barH);
    const int newTop = (metrics.buttonTopInset >= 0)
        ? std::clamp(top + metrics.buttonTopInset, top, bottom - newH)
        : (top + (barH - newH) / 2);
    const int newGap = (metrics.newBtnGap >= 0) ? metrics.newBtnGap : metrics.tabGap;
    const int maxTabsNoArrows = std::max(0, tabsAvailW - newGap - newSz);

    if (!target.overflowing && totalVisualW <= maxTabsNoArrows) {
        out.overflowing = false;
        out.viewportRect = RECT{tabsAreaLeft, top, tabsAreaLeft + totalVisualW, bottom};
        out.newBtnRect = RECT{out.viewportRect.right + newGap, newTop,
            out.viewportRect.right + newGap + newSz, newTop + newH};
        out.stripRect = RECT{metrics.bounds.left, top, out.newBtnRect.right, bottom};
        out.totalContentWidth = totalVisualW;
        out.maxScrollX = 0;
        out.scrollX = 0;
    } else if (target.overflowing) {
        out.overflowing = true;
        out.scrollLeftRect = target.scrollLeftRect;
        out.scrollRightRect = target.scrollRightRect;
        out.viewportRect = target.viewportRect;
        out.newBtnRect = target.newBtnRect;
        out.stripRect = target.stripRect;
        out.totalContentWidth = totalVisualW;
        const int vpW = std::max(0, static_cast<int>(out.viewportRect.right - out.viewportRect.left));
        out.maxScrollX = std::max(0, totalVisualW - vpW);
        out.scrollX = std::clamp(reqScroll, 0, out.maxScrollX);
    } else {
        out.overflowing = false;
        const int clampedVpW = std::min(totalVisualW, maxTabsNoArrows);
        out.viewportRect = RECT{tabsAreaLeft, top, tabsAreaLeft + clampedVpW, bottom};
        out.newBtnRect = RECT{out.viewportRect.right + newGap, newTop,
            out.viewportRect.right + newGap + newSz, newTop + newH};
        out.stripRect = RECT{metrics.bounds.left, top, out.newBtnRect.right, bottom};
        out.totalContentWidth = totalVisualW;
        out.maxScrollX = std::max(0, totalVisualW - clampedVpW);
        out.scrollX = std::clamp(reqScroll, 0, out.maxScrollX);
    }

    out.tabs.resize(tabs_.size());
    const int contentBottom = std::max(top + 1, bottom - std::max(0, metrics.contentBottomInset));
    const int closeSz = std::max(12, metrics.closeBtnSize);
    const int closePad = std::max(2, metrics.closeRightPad);
    const int ct = top + (contentBottom - top - closeSz) / 2;
    for (const auto& vs : visualSlots) {
        const int x0 = out.viewportRect.left + vs.contentLeft - out.scrollX;
        const int x1 = x0 + vs.width;
        const RECT slotRect{x0, top, x1, bottom};
        RECT cRect{};
        const int cr = x1 - closePad;
        const int cl = cr - closeSz;
        if (cl > x0 + closePad) {
            cRect = RECT{cl, ct, cr, ct + closeSz};
        }
        if (vs.isClosing) {
            auto& clAnim = closingTabs_[static_cast<size_t>(vs.index)];
            clAnim.rect = slotRect;
            clAnim.closeRect = cRect;
        } else {
            TabSlotLayout slot{};
            slot.contentLeft = vs.contentLeft;
            slot.width = vs.width;
            slot.rect = slotRect;
            slot.closeRect = cRect;
            out.tabs[static_cast<size_t>(vs.index)] = slot;
        }
    }

    tabBarLayout_ = std::move(out);
    tabScrollX_ = tabBarLayout_.scrollX;

    if (invalidate) {
        invalidateTopBar();
    }
}

void Application::startTabBarAnimation() {
    if (!window_ || !IsWindowVisible(window_) || IsIconic(window_) || settingsPageVisible_) {
        stopTabBarAnimation(true);
        return;
    }
    if (!tabAnimActive_) {
        tabAnimActive_ = true;
        tabAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncTabAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopTabBarAnimation(bool snapToTarget) {
    if (tabAnimActive_) {
        tabAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncTabAnim);
    }
    if (snapToTarget) {
        closingTabs_.clear();
        for (auto& t : tabs_) {
            t.animScale = 1.0;
            t.animScaleVel = 0.0;
            t.animWidth = -1.0;
            t.animWidthVel = 0.0;
        }
        if (tabScrollAnimActive_) {
            tabScrollX_ = static_cast<int>(std::lround(tabScrollAnimTarget_));
            tabScrollAnimCur_ = tabScrollAnimTarget_;
            tabScrollAnimVel_ = 0.0;
            tabScrollAnimActive_ = false;
        }
    }
}

void Application::stepTabBarAnimation() {
    if (!tabAnimActive_ || !window_ || settingsPageVisible_ || draggingTab_) {
        stopTabBarAnimation(true);
        layoutTabBar(true);
        return;
    }

    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(tabAnimLastQpc_, now), 0.001, 0.033);
    tabAnimLastQpc_ = now;

    const int dpi = px::windowDpi(window_);
    const TabBarMetrics metrics = buildTabBarMetrics(dpi);

    const int chromeW = px::dpiScale(66, dpi);
    const int naturalFloorW = px::dpiScale(200, dpi);
    std::vector<int> naturalWidths;
    naturalWidths.reserve(tabs_.size());
    for (const auto& t : tabs_) {
        naturalWidths.push_back(std::max(naturalFloorW, t.cachedLabelW + chromeW));
    }
    const TabBarLayout target = computeTabBarLayout(metrics, naturalWidths,
        tabScrollAnimActive_ ? static_cast<int>(std::lround(tabScrollAnimTarget_)) : tabScrollX_);

    constexpr double kStiffness = 380.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    auto integrate = [&](double& pos, double& vel, double tgt) {
        for (int s = 0; s < 2; ++s) {
            const double force = (tgt - pos) * kStiffness - vel * kDamping;
            vel += force * subDt;
            pos += vel * subDt;
        }
    };

    bool anyMoving = false;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto& t = tabs_[i];
        const double targetW = (i < target.tabs.size()) ? static_cast<double>(target.tabs[i].width) : static_cast<double>(naturalFloorW);
        if (t.animWidth < 0.0) {
            t.animWidth = targetW * std::clamp(t.animScale, 0.0, 1.0);
        }
        if (std::abs(1.0 - t.animScale) > 0.0025 || std::abs(t.animScaleVel) > 0.015) {
            integrate(t.animScale, t.animScaleVel, 1.0);
            t.animScale = std::clamp(t.animScale, 0.0, 1.0);
            if (std::abs(1.0 - t.animScale) <= 0.0025 && std::abs(t.animScaleVel) <= 0.015) {
                t.animScale = 1.0;
                t.animScaleVel = 0.0;
            } else {
                anyMoving = true;
            }
        } else {
            t.animScale = 1.0;
            t.animScaleVel = 0.0;
        }

        if (std::abs(targetW - t.animWidth) > 0.35 || std::abs(t.animWidthVel) > 1.5) {
            integrate(t.animWidth, t.animWidthVel, targetW);
            t.animWidth = std::max(0.0, t.animWidth);
            if (std::abs(targetW - t.animWidth) <= 0.35 && std::abs(t.animWidthVel) <= 1.5) {
                t.animWidth = targetW;
                t.animWidthVel = 0.0;
            } else {
                anyMoving = true;
            }
        } else {
            t.animWidth = targetW;
            t.animWidthVel = 0.0;
        }
    }

    for (auto it = closingTabs_.begin(); it != closingTabs_.end(); ) {
        integrate(it->animScale, it->animVel, 0.0);
        it->animScale = std::max(0.0, it->animScale);
        if (it->animScale <= 0.006 || it->startWidth * it->animScale <= 0.6) {
            it = closingTabs_.erase(it);
        } else {
            anyMoving = true;
            ++it;
        }
    }

    if (tabScrollAnimActive_) {
        tabScrollAnimTarget_ = std::clamp(tabScrollAnimTarget_, 0.0, static_cast<double>(std::max(0, target.maxScrollX)));
        integrate(tabScrollAnimCur_, tabScrollAnimVel_, tabScrollAnimTarget_);
        tabScrollAnimCur_ = std::clamp(tabScrollAnimCur_, 0.0, static_cast<double>(std::max(0, target.maxScrollX)));
        if (std::abs(tabScrollAnimTarget_ - tabScrollAnimCur_) <= 0.4 && std::abs(tabScrollAnimVel_) <= 1.5) {
            tabScrollAnimCur_ = tabScrollAnimTarget_;
            tabScrollAnimVel_ = 0.0;
            tabScrollAnimActive_ = false;
        } else {
            anyMoving = true;
        }
        tabScrollX_ = static_cast<int>(std::lround(tabScrollAnimCur_));
    }

    if (!anyMoving) {
        stopTabBarAnimation(true);
    }

    layoutTabBar(true);
    if (window_ && !inVsyncStep_) {
        UpdateWindow(window_);
    }
}

void Application::ensureActiveTabVisible(bool animateScroll) {
    if (settingsPageVisible_ || tabs_.empty()) return;
    int nextScroll = ensureTabVisibleScrollX(tabBarLayout_, activeTab_);
    if (tabAnimActive_ || !closingTabs_.empty()) {
        const int dpi = px::windowDpi(window_);
        const TabBarMetrics metrics = buildTabBarMetrics(dpi);
        const int chromeW = px::dpiScale(66, dpi);
        const int naturalFloorW = px::dpiScale(200, dpi);
        std::vector<int> naturalWidths;
        naturalWidths.reserve(tabs_.size());
        for (const auto& t : tabs_) naturalWidths.push_back(std::max(naturalFloorW, t.cachedLabelW + chromeW));
        const TabBarLayout target = computeTabBarLayout(metrics, naturalWidths, tabScrollX_);
        nextScroll = ensureTabVisibleScrollX(target, activeTab_);
    }
    if (nextScroll != tabScrollX_) {
        if (animateScroll && window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
            tabScrollAnimCur_ = static_cast<double>(tabScrollX_);
            tabScrollAnimTarget_ = static_cast<double>(nextScroll);
            tabScrollAnimActive_ = true;
            startTabBarAnimation();
        } else {
            tabScrollAnimActive_ = false;
            tabScrollAnimVel_ = 0.0;
            tabScrollX_ = nextScroll;
            tabScrollAnimCur_ = static_cast<double>(nextScroll);
            tabScrollAnimTarget_ = tabScrollAnimCur_;
            layoutTabBar(true);
        }
    }
}

void Application::scrollTabBarBy(int deltaPx) {
    if (!tabBarLayout_.overflowing || deltaPx == 0) return;
    tabScrollAnimActive_ = false;
    tabScrollAnimVel_ = 0.0;
    const int clamped = std::clamp(tabScrollX_ + deltaPx, 0, tabBarLayout_.maxScrollX);
    if (clamped == tabScrollX_) return;
    tabScrollX_ = clamped;
    tabScrollAnimCur_ = static_cast<double>(clamped);
    tabScrollAnimTarget_ = tabScrollAnimCur_;
    layoutTabBar(true);
}

int Application::findTabByPath(std::wstring_view path) const {
    const std::wstring target = canonicalFilePathKey(path);
    if (target.empty()) return -1;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (!tabs_[i].path.empty() && canonicalFilePathKey(tabs_[i].path) == target) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int Application::findTabById(uint64_t id) const {
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

void Application::activateTab(int index, bool exitSettings) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return;
    if (index != activeTab_) {
        if (pageAnimActive_ && !settingsPageVisible_) {
            stopPageAnimation(true, true);
        }
        resetTabSwitchScrollState();
        saveActiveTabViewState();
        bindTabToEditor(index);
        if (pageAnimActive_ && settingsPageVisible_) {
            pageEditSnapValid_ = false;
        }
    } else {
        ensureActiveTabVisible();
    }
    if (exitSettings && settingsPageVisible_) {
        showPage(false);
        return;
    }
    if (!settingsPageVisible_ && !pageAnimActive_ && settings_.viewMode != ViewMode::Preview && editor_) {
        SetFocus(editor_);
    }
}

int Application::createNewTab(
    std::string_view initialContent,
    bool reusablePlaceholder,
    bool activate,
    bool deferHeavyWork,
    const std::vector<unsigned char>* preStyled) {
    if (!editor_) return activeTab_;
    resetTabSwitchScrollState();
    saveActiveTabViewState();
    const sptr_t sciDoc = createScintillaDoc();
    if (sciDoc == 0) return activeTab_;

    const bool canAnimate = window_ && IsWindowVisible(window_) && !IsIconic(window_) && !settingsPageVisible_;
    if (canAnimate) {
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].animWidth < 0.0 && i < tabBarLayout_.tabs.size()) {
                tabs_[i].animWidth = static_cast<double>(tabBarLayout_.tabs[i].width);
            }
        }
    }

    std::vector<std::wstring> existingUntitled;
    existingUntitled.reserve(tabs_.size());
    for (const auto& t : tabs_) {
        if (t.path.empty() && !t.untitledName.empty()) {
            existingUntitled.push_back(t.untitledName);
        }
    }

    TabState tab{};
    tab.id = nextTabId_++;
    tab.untitledName = allocateUntitledTabName(existingUntitled, tr(L"\u672A\u547D\u540D", L"Untitled"));
    tab.document.bom = false;
    tab.sciDoc = sciDoc;
    tab.approxBytes = initialContent.size();
    tab.dirty = false;
    tab.reusablePlaceholder = reusablePlaceholder;
    tab.needsRestyle = true;
    if (canAnimate) {
        tab.animScale = 0.0;
        tab.animScaleVel = 0.0;
        tab.animWidth = 0.0;
        tab.animWidthVel = 0.0;
    }

    const int newIdx = static_cast<int>(tabs_.size());
    tabs_.push_back(std::move(tab));
    tabLabelsDirty_ = true;

    const int prevActive = activeTab_;
    initializing_ = true;
    syncingScroll_ = true;
    sciSend(SCI_SETDOCPOINTER, 0, sciDoc);
    configureScintillaDoc();
    setEditorText(initialContent);
    initializing_ = false;
    syncingScroll_ = false;

    if (activate) {
        activeTab_ = newIdx;
        restyleEditor(preStyled);
        updateEditorMargins();
        if (editor_) {
            InvalidateRect(editor_, nullptr, FALSE);
        }
        if (preview_) {
            previewView_.resetScroll();
            if (!deferHeavyWork) {
                refreshPreview();
            }
        }
        updateTitle();
        updateMetrics();
        if (canAnimate) {
            startTabBarAnimation();
        }
        layoutTabBar(false);
        ensureActiveTabVisible(canAnimate);
        if (window_) {
            invalidateTopBar();
            InvalidateRect(window_, &railIslandRect_, FALSE);
        }
        if (!settingsPageVisible_ && settings_.viewMode != ViewMode::Preview) {
            SetFocus(editor_);
        }
        updateWorkspaceScrollbars(false);
    } else if (prevActive >= 0 && prevActive < static_cast<int>(tabs_.size())) {
        bindTabToEditor(prevActive);
        if (canAnimate) {
            startTabBarAnimation();
            layoutTabBar(true);
        }
    }
    return newIdx;
}

bool Application::confirmDiscardTab(int index, bool closingApp) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return true;
    if (!tabs_[static_cast<size_t>(index)].dirty) return true;

    const uint64_t targetId = tabs_[static_cast<size_t>(index)].id;
    activateTab(index, true);
    if (pageAnimActive_) stopPageAnimation(true, true);
    const std::wstring name = tabDisplayName(index);

    PixelDialogSpec spec{};
    spec.title = tr(L"\u4FDD\u5B58\u66F4\u6539\uFF1F", L"Save changes?");
    const std::wstring body = isEnglishUi()
        ? (L"\"" + name + L"\" has unsaved changes. Save before " + (closingApp ? L"exiting?" : L"closing?"))
        : (L"\u201C" + name + L"\u201D \u6709\u672A\u4FDD\u5B58\u7684\u4FEE\u6539\u3002\u662F\u5426\u5728" +
            (closingApp ? L"\u9000\u51FA\u524D\u4FDD\u5B58\uFF1F" : L"\u5173\u95ED\u524D\u4FDD\u5B58\uFF1F"));
    spec.body = body;
    spec.icon = px::Icon::Save;
    spec.primaryLabel = tr(L"\u4FDD\u5B58", L"Save");
    spec.secondaryLabel = tr(L"\u4E0D\u4FDD\u5B58", L"Don't Save");
    spec.cancelLabel = tr(L"\u53D6\u6D88", L"Cancel");

    const auto choice = showPixelDialog(window_, instance_, palette_, spec);
    if (choice == DialogChoice::Cancel) return false;
    if (choice == DialogChoice::Primary) {
        const int resolvedIdx = findTabById(targetId);
        if (resolvedIdx < 0) return true;
        activateTab(resolvedIdx, false);
        return save(false);
    }
    return true;
}

bool Application::confirmCloseAll() {
    std::vector<uint64_t> dirtyIds;
    dirtyIds.reserve(tabs_.size());
    for (const auto& tab : tabs_) {
        if (tab.dirty) dirtyIds.push_back(tab.id);
    }
    for (const uint64_t id : dirtyIds) {
        const int idx = findTabById(id);
        if (idx < 0) continue;
        if (tabs_[static_cast<size_t>(idx)].dirty) {
            if (!confirmDiscardTab(idx, true)) {
                return false;
            }
        }
    }
    return true;
}

bool Application::closeTab(int index) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return false;
    const uint64_t targetId = tabs_[static_cast<size_t>(index)].id;
    if (!confirmDiscardTab(index, false)) return false;

    // Invariant: Re-resolve tab index by stable tab ID because confirmDiscardTab() can run
    // modal dialogs / re-entrant events that reorder or close tabs.
    const int idx = findTabById(targetId);
    if (idx < 0) return true;

    {
        if (idx == activeTab_) {
            saveActiveTabViewState();
        }
        TabState& closing = tabs_[static_cast<size_t>(idx)];
        const bool needBodySnapshot = closing.path.empty() || closing.dirty;
        constexpr size_t kMaxClosedTabUtf8Bytes = 4u * 1024u * 1024u;
        const size_t approxDocBytes = (idx == activeTab_ && editor_)
            ? static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0))
            : std::max(closing.approxBytes, closing.document.utf8.size());
        bool hasBodyText = false;
        const bool canTakeSnapshot = needBodySnapshot && approxDocBytes <= kMaxClosedTabUtf8Bytes;
        std::string transientSnapshot;
        if (canTakeSnapshot) {
            if (idx == activeTab_ && closing.sciDoc != 0 && editor_) {
                const std::string_view sv = activeEditorView();
                if (!sv.empty()) {
                    transientSnapshot.assign(sv.data(), sv.size());
                    hasBodyText = true;
                } else if (sciSend(SCI_GETTEXTLENGTH, 0, 0) > 0) {
                    readEditor();
                    transientSnapshot = std::move(closing.document.utf8);
                    std::string().swap(closing.document.utf8);
                    hasBodyText = !transientSnapshot.empty();
                }
            } else if (closing.document.utf8.empty() && closing.sciDoc != 0) {
                ensureTabDocumentLoaded(closing);
                transientSnapshot = std::move(closing.document.utf8);
                std::string().swap(closing.document.utf8);
                hasBodyText = !transientSnapshot.empty();
            } else if (!closing.document.utf8.empty()) {
                transientSnapshot = std::move(closing.document.utf8);
                std::string().swap(closing.document.utf8);
                hasBodyText = !transientSnapshot.empty();
            }
        } else {
            std::string().swap(closing.document.utf8);
        }
        if (!closing.path.empty() || hasBodyText) {
            ClosedTabRecord rec{};
            rec.path = closing.path;
            rec.untitledName = closing.untitledName;
            rec.dirty = closing.dirty;
            rec.hasSnapshot = canTakeSnapshot;
            if (canTakeSnapshot) {
                rec.document.utf8 = std::move(transientSnapshot);
            }
            rec.document.bom = closing.document.bom;
            rec.caretPos = closing.caretPos;
            rec.anchorPos = closing.anchorPos;
            rec.editorScrollPx = closing.editorScrollPx;
            rec.editorTopDocLine = closing.editorTopDocLine;
            rec.hasSavedTopDocLine = closing.hasSavedTopDocLine;
            rec.editorXOffset = closing.editorXOffset;
            rec.previewScrollRatio = closing.previewScrollRatio;
            closedTabs_.push_back(std::move(rec));
            // Perf: Cap undo-close memory to 20 entries and 4 MiB total UTF-8; disk-backed
            // entries drop cached text first because reopenClosedTab() can reload them from disk.
            constexpr size_t kMaxClosedTabHistory = 20;
            while (closedTabs_.size() > kMaxClosedTabHistory) {
                closedTabs_.pop_front();
            }
            size_t totalClosedBytes = 0;
            for (const auto& item : closedTabs_) {
                totalClosedBytes += item.document.utf8.size();
            }
            for (auto it = closedTabs_.begin(); it != closedTabs_.end() && totalClosedBytes > kMaxClosedTabUtf8Bytes;) {
                if (!it->document.utf8.empty()) {
                    totalClosedBytes -= it->document.utf8.size();
                    if (it->path.empty()) {
                        it = closedTabs_.erase(it);
                        continue;
                    }
                    std::string().swap(it->document.utf8);
                    it->hasSnapshot = false;
                    it->dirty = false;
                }
                ++it;
            }
        }
    }

    if (tabs_.size() == 1) {
        TabState& tab = tabs_[0];
        const size_t closingDocBytes = std::max(tab.approxBytes,
            editor_ ? static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0)) : size_t{0});
        const intptr_t oldDoc = tab.sciDoc;
        tab.path.clear();
        tab.untitledName = tr(L"\u672A\u547D\u540D.md", L"Untitled.md");
        tab.dirty = false;
        tab.savepointInvalid = false;
        tab.reusablePlaceholder = true;
        tab.caretPos = 0;
        tab.anchorPos = 0;
        tab.editorScrollPx = 0;
        tab.editorTopDocLine = 0.0;
        tab.hasSavedTopDocLine = false;
        tab.editorXOffset = 0;
        tab.previewScrollRatio = 0.0;
        tab.previewTopDocLine = 0.0;
        tab.hasSavedPreviewTopDocLine = false;
        tab.approxBytes = 0;
        tab.cachedLabel.clear();
        tab.cachedDpi = 0;
        tabLabelsDirty_ = true;
        if (editor_ && oldDoc != 0) {
            const intptr_t freshDoc = createScintillaDoc();
            if (freshDoc != 0) {
                initializing_ = true;
                syncingScroll_ = true;
                sciSend(SCI_SETDOCPOINTER, 0, freshDoc);
                tab.sciDoc = freshDoc;
                configureScintillaDoc();
                sciSend(SCI_RELEASEDOCUMENT, 0, oldDoc);
                initializing_ = false;
                syncingScroll_ = false;
            }
        }
        setContent("", true);
        if (closingDocBytes > 512u * 1024u) {
            HeapCompact(GetProcessHeap(), 0);
            SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
        }
        return true;
    }

    const bool closingActive = (idx == activeTab_);
    const int nextActive = nextActiveTabAfterClose(static_cast<int>(tabs_.size()), activeTab_, idx);
    const intptr_t closingDoc = tabs_[static_cast<size_t>(idx)].sciDoc;
    const size_t closingDocBytes = std::max(tabs_[static_cast<size_t>(idx)].approxBytes,
        (closingActive && editor_) ? static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0)) : size_t{0});
    const bool canAnimate = window_ && IsWindowVisible(window_) && !IsIconic(window_) && !settingsPageVisible_;

    if (canAnimate) {
        const uint64_t closingId = tabs_[static_cast<size_t>(idx)].id;
        const uint64_t nextAnchorId = (idx + 1 < static_cast<int>(tabs_.size()))
            ? tabs_[static_cast<size_t>(idx + 1)].id
            : 0;
        for (auto& existingGhost : closingTabs_) {
            if (existingGhost.beforeTabId == closingId) {
                existingGhost.beforeTabId = nextAnchorId;
            }
        }
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].animWidth < 0.0 && i < tabBarLayout_.tabs.size()) {
                tabs_[i].animWidth = static_cast<double>(tabBarLayout_.tabs[i].width);
            }
        }
        ClosingTabAnim ghost{};
        ghost.beforeTabId = nextAnchorId;
        ghost.label = tabDisplayName(idx);
        ghost.wasActive = closingActive;
        ghost.dirty = tabs_[static_cast<size_t>(idx)].dirty;
        ghost.startWidth = (idx < static_cast<int>(tabBarLayout_.tabs.size()) && tabBarLayout_.tabs[static_cast<size_t>(idx)].width > 0)
            ? static_cast<double>(tabBarLayout_.tabs[static_cast<size_t>(idx)].width)
            : std::max(0.0, tabs_[static_cast<size_t>(idx)].animWidth);
        ghost.animScale = std::clamp(tabs_[static_cast<size_t>(idx)].animScale, 0.0, 1.0);
        ghost.animVel = 0.0;
        if (ghost.startWidth > 4.0 && ghost.animScale > 0.05) {
            closingTabs_.push_back(std::move(ghost));
        }
    }

    // Win32: When closing the active tab, switch Scintilla to the surviving tab's sciDoc
    // before calling SCI_RELEASEDOCUMENT on closingDoc so Scintilla never holds a dangling doc.
    if (!closingActive) {
        saveActiveTabViewState();
    } else if (editor_) {
        const int survivorPreErase = (idx + 1 < static_cast<int>(tabs_.size())) ? (idx + 1) : (idx - 1);
        const intptr_t nextDoc = tabs_[static_cast<size_t>(survivorPreErase)].sciDoc;
        initializing_ = true;
        sciSend(SCI_SETDOCPOINTER, 0, nextDoc);
        initializing_ = false;
    }

    if (editor_ && closingDoc != 0) {
        sciSend(SCI_RELEASEDOCUMENT, 0, closingDoc);
    }

    tabs_.erase(tabs_.begin() + idx);
    tabLabelsDirty_ = true;
    activeTab_ = std::clamp(nextActive, 0, static_cast<int>(tabs_.size()) - 1);
    hoveredTabHit_ = {};
    pressedTabHit_ = {};

    if (canAnimate && !closingTabs_.empty()) {
        startTabBarAnimation();
    }

    if (closingActive) {
        bindTabToEditor(activeTab_);
    } else {
        layoutTabBar(false);
        ensureActiveTabVisible(canAnimate);
        updateTitle();
        invalidateTopBar();
    }
    if (closingDocBytes > 512u * 1024u) {
        HeapCompact(GetProcessHeap(), 0);
        SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    }
    return true;
}

void Application::reopenClosedTab() {
    if (closedTabs_.empty()) {
        showToast(tr(L"\u6CA1\u6709\u53EF\u6062\u590D\u7684\u5DF2\u5173\u95ED\u6807\u7B7E\u9875", L"No closed tabs to reopen"));
        return;
    }

    auto restoreViewState = [&](TabState& tab, const ClosedTabRecord& rec) {
        tab.caretPos = rec.caretPos;
        tab.anchorPos = rec.anchorPos;
        tab.editorScrollPx = rec.editorScrollPx;
        tab.editorTopDocLine = rec.editorTopDocLine;
        tab.hasSavedTopDocLine = rec.hasSavedTopDocLine;
        tab.editorXOffset = rec.editorXOffset;
        tab.previewScrollRatio = rec.previewScrollRatio;
        if (editor_) {
            initializing_ = true;
            syncingScroll_ = true;
            updateEditorMargins();
            restoreEditorSelectionAndScroll(
                rec.anchorPos,
                rec.caretPos,
                rec.hasSavedTopDocLine,
                rec.editorTopDocLine,
                rec.editorScrollPx,
                rec.editorXOffset);
            initializing_ = false;
            syncingScroll_ = false;
        }
        if (preview_) {
            if (settings_.syncScroll) syncPreviewToEditor(false);
            else previewView_.setScrollRatio(rec.previewScrollRatio, false);
        }
        updateMetrics();
    };

    auto restoreFromSnapshot = [&](ClosedTabRecord&& rec, const std::wstring& restorePath, const std::wstring& fallbackUntitled, bool keepDirty) {
        TabState* active = activeTabPtr();
        const bool activeEmpty = editor_ ? (sciSend(SCI_GETTEXTLENGTH, 0, 0) == 0)
                                         : (active ? active->document.utf8.empty() : false);
        const bool reuseActive = active && active->reusablePlaceholder && !active->dirty &&
            active->path.empty() && activeEmpty;
        if (reuseActive) {
            active->path = restorePath;
            if (restorePath.empty() && !fallbackUntitled.empty()) {
                active->untitledName = fallbackUntitled;
            }
            active->document.bom = rec.document.bom;
            active->reusablePlaceholder = false;
            active->cachedLabel.clear();
            active->cachedDpi = 0;
            tabLabelsDirty_ = true;
            initializing_ = true;
            setEditorText(rec.document.utf8);
            if (active->sciDoc == 0) {
                active->document.utf8 = std::move(rec.document.utf8);
            } else {
                std::string().swap(active->document.utf8);
            }
            initializing_ = false;
            active->dirty = keepDirty;
            active->savepointInvalid = keepDirty;
            restyleEditor();
            refreshPreview();
            restoreViewState(*active, rec);
            updateTitle();
            layoutTabBar(true);
            ensureActiveTabVisible();
            InvalidateRect(window_, &railIslandRect_, FALSE);
        } else {
            const int newIdx = createNewTab(rec.document.utf8, false, true);
            if (newIdx >= 0 && newIdx < static_cast<int>(tabs_.size())) {
                TabState& tab = tabs_[static_cast<size_t>(newIdx)];
                tab.path = restorePath;
                if (restorePath.empty() && !fallbackUntitled.empty()) {
                    tab.untitledName = fallbackUntitled;
                }
                tab.document.bom = rec.document.bom;
                tab.dirty = keepDirty;
                tab.savepointInvalid = keepDirty;
                tab.cachedLabel.clear();
                tab.cachedDpi = 0;
                tabLabelsDirty_ = true;
                restoreViewState(tab, rec);
                updateTitle();
                layoutTabBar(true);
                ensureActiveTabVisible();
                InvalidateRect(window_, &railIslandRect_, FALSE);
            }
        }
    };

    const ClosedTabRecord& top = closedTabs_.back();
    if (!top.path.empty()) {
        const int existing = findTabByPath(top.path);
        if (existing >= 0 && !(top.dirty && top.hasSnapshot)) {
            closedTabs_.pop_back();
            if (closedTabs_.empty()) closedTabs_.shrink_to_fit();
            activateTab(existing, true);
            updateWorkspaceScrollbars(false);
            showToast(std::wstring(tr(L"\u5DF2\u5207\u6362\u81F3 ", L"Switched to ")) + displayFileName());
            return;
        }
        const DWORD attrs = GetFileAttributesW(top.path.c_str());
        const bool fileExists = (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);

        // Preserve unsaved edits captured on close instead of silently reloading stale disk text
        // or discarding the snapshot when the original disk file was moved/deleted.
        if (top.dirty && top.hasSnapshot) {
            ClosedTabRecord rec = std::move(closedTabs_.back());
            closedTabs_.pop_back();
            if (closedTabs_.empty()) closedTabs_.shrink_to_fit();
            const std::wstring targetPath = (fileExists && existing < 0) ? rec.path : std::wstring{};
            const std::wstring fallbackName = targetPath.empty() ? fileBaseName(rec.path) : std::wstring{};
            restoreFromSnapshot(std::move(rec), targetPath, fallbackName, true);
            if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
            else if (pageAnimActive_ && settingsPageVisible_) pageEditSnapValid_ = false;
            showPage(false);
            updateWorkspaceScrollbars(false);
            if (!fileExists) {
                showToast(std::wstring(tr(L"\u539F\u6587\u4EF6\u5DF2\u4E0D\u5B58\u5728\uFF0C\u5DF2\u4ECE\u672A\u4FDD\u5B58\u5FEB\u7167\u6062\u590D ",
                    L"Original file missing; restored unsaved snapshot ")) + displayFileName());
            } else {
                showToast(std::wstring(tr(L"\u5DF2\u6062\u590D\u672A\u4FDD\u5B58\u6807\u7B7E\u9875 ", L"Reopened unsaved tab ")) + displayFileName());
            }
            return;
        }

        if (!fileExists) {
            const std::wstring missingPath = top.path;
            PixelDialogSpec errSpec{
                tr(L"\u65E0\u6CD5\u6062\u590D\u6807\u7B7E\u9875", L"Cannot Reopen Tab"),
                tr(L"\u6587\u4EF6\u4E0D\u5B58\u5728\u6216\u5DF2\u88AB\u79FB\u52A8\uFF1A\n",
                   L"The file no longer exists or was moved:\n") + missingPath,
                px::Icon::Info,
                tr(L"\u79FB\u9664\u8BB0\u5F55", L"Remove Entry"),
                {},
                tr(L"\u4FDD\u7559\u8BB0\u5F55", L"Keep"),
                true};
            if (showPixelDialog(window_, instance_, palette_, errSpec) == DialogChoice::Primary &&
                !closedTabs_.empty() && closedTabs_.back().path == missingPath) {
                closedTabs_.pop_back();
                if (closedTabs_.empty()) closedTabs_.shrink_to_fit();
            }
            return;
        }

        // Keep record on stack until openFile succeeds so transient read errors don't destroy history.
        const ClosedTabRecord viewCopy = top;
        if (openFile(viewCopy.path)) {
            if (!closedTabs_.empty() && closedTabs_.back().path == viewCopy.path) {
                closedTabs_.pop_back();
                if (closedTabs_.empty()) closedTabs_.shrink_to_fit();
            }
            if (TabState* active = activeTabPtr()) {
                restoreViewState(*active, viewCopy);
            }
            if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
            else if (pageAnimActive_ && settingsPageVisible_) pageEditSnapValid_ = false;
            showPage(false);
            updateWorkspaceScrollbars(false);
            showToast(std::wstring(tr(L"\u5DF2\u6062\u590D\u6807\u7B7E\u9875 ", L"Reopened ")) + displayFileName());
        }
        return;
    }

    ClosedTabRecord rec = std::move(closedTabs_.back());
    closedTabs_.pop_back();
    if (closedTabs_.empty()) {
        closedTabs_.shrink_to_fit();
    }
    const bool keepDirty = rec.dirty || !rec.document.utf8.empty();
    const std::wstring untitledFallback = rec.untitledName;
    restoreFromSnapshot(std::move(rec), {}, untitledFallback, keepDirty);
    if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
    else if (pageAnimActive_ && settingsPageVisible_) pageEditSnapValid_ = false;
    showPage(false);
    updateWorkspaceScrollbars(false);
    showToast(std::wstring(tr(L"\u5DF2\u6062\u590D\u6807\u7B7E\u9875 ", L"Reopened ")) + displayFileName());
}

void Application::closeOtherTabs(int keepIndex) {
    if (keepIndex < 0 || keepIndex >= static_cast<int>(tabs_.size()) || tabs_.size() <= 1) return;
    const uint64_t keepId = tabs_[static_cast<size_t>(keepIndex)].id;

    bool cancelled = false;
    while (tabs_.size() > 1) {
        int victim = -1;
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].id != keepId) {
                victim = static_cast<int>(i);
                break;
            }
        }
        if (victim < 0) break;
        if (!closeTab(victim)) {
            cancelled = true;
            break;
        }
    }
    if (!cancelled) {
        const int finalKeep = findTabById(keepId);
        if (finalKeep >= 0) {
            activateTab(finalKeep, false);
        }
    }
}

void Application::closeTabsToRight(int anchorIndex) {
    if (anchorIndex < 0 || anchorIndex + 1 >= static_cast<int>(tabs_.size())) return;
    const uint64_t anchorId = tabs_[static_cast<size_t>(anchorIndex)].id;

    while (true) {
        const int pos = findTabById(anchorId);
        if (pos < 0 || pos + 1 >= static_cast<int>(tabs_.size())) break;
        if (!closeTab(pos + 1)) break;
    }
}

void Application::showTabContextMenu(int tabIndex, int screenX, int screenY) {
    if (tabIndex < 0 || tabIndex >= static_cast<int>(tabs_.size())) return;
    const uint64_t targetId = tabs_[static_cast<size_t>(tabIndex)].id;

    const std::wstring scClose = HotkeyManager::formatChord(hotkeys_.chordFor(HotkeyAction::CloseTab));
    const std::wstring scCloseOthers = HotkeyManager::formatChord(hotkeys_.chordFor(HotkeyAction::CloseOtherTabs));
    const std::wstring scNew = HotkeyManager::formatChord(hotkeys_.chordFor(HotkeyAction::NewTab));
    const std::vector<PixelMenuItem> items = {
        {ID_TAB_CTX_CLOSE, tr(L"\u5173\u95ED", L"Close"), scClose, true},
        {ID_TAB_CTX_CLOSE_OTHERS, tr(L"\u5173\u95ED\u5176\u4ED6\u6807\u7B7E\u9875", L"Close other tabs"), scCloseOthers, tabs_.size() > 1},
        {ID_TAB_CTX_CLOSE_RIGHT, tr(L"\u5173\u95ED\u53F3\u4FA7\u6807\u7B7E\u9875", L"Close tabs to the right"), {}, tabIndex + 1 < static_cast<int>(tabs_.size())},
        {0, {}, {}, false},
        {ID_TAB_CTX_NEW, tr(L"\u65B0\u5EFA\u6807\u7B7E\u9875", L"New tab"), scNew, true},
    };

    const UINT cmd = showPixelMenu(window_, instance_, palette_, screenX, screenY, items);
    const int idx = findTabById(targetId);
    if (cmd == ID_TAB_CTX_CLOSE && idx >= 0) {
        closeTab(idx);
    } else if (cmd == ID_TAB_CTX_CLOSE_OTHERS && idx >= 0) {
        closeOtherTabs(idx);
    } else if (cmd == ID_TAB_CTX_CLOSE_RIGHT && idx >= 0) {
        closeTabsToRight(idx);
    } else if (cmd == ID_TAB_CTX_NEW) {
        handleCommand(ID_TAB_NEW);
    }
}

void Application::handleTabBarLeftPress(int x, int y) {
    const TabHit hit = hitTestTabBarLayout(tabBarLayout_, x, y);
    if (hit.part == TabHitPart::None) return;

    if (hit.part == TabHitPart::TabBody && hit.tabIndex >= 0 &&
        hit.tabIndex < static_cast<int>(tabs_.size())) {
        activateTab(hit.tabIndex, true);
        pressedTabHit_ = {TabHitPart::TabBody, activeTab_};
        hoveredTabHit_ = pressedTabHit_;
        tabDragPending_ = (tabs_.size() > 1);
        draggingTab_ = false;
        dragTabIndex_ = activeTab_;
        dragStartX_ = x;
        dragCurrentX_ = x;
        if (dragTabIndex_ >= 0 && dragTabIndex_ < static_cast<int>(tabBarLayout_.tabs.size())) {
            const auto& slot = tabBarLayout_.tabs[static_cast<size_t>(dragTabIndex_)];
            dragGrabOffset_ = std::clamp(x - static_cast<int>(slot.rect.left), 0, std::max(1, slot.width));
        } else {
            dragGrabOffset_ = 0;
        }
        SetCapture(window_);
        invalidateTopBar();
        return;
    }

    if (hit.part == TabHitPart::ScrollLeftButton && tabBarLayout_.scrollX <= 0) return;
    if (hit.part == TabHitPart::ScrollRightButton && tabBarLayout_.scrollX >= tabBarLayout_.maxScrollX) return;

    pressedTabHit_ = hit;
    hoveredTabHit_ = hit;
    SetCapture(window_);
    invalidateTopBar();
}

bool Application::isTabHitInteractive(const TabHit& hit) const {
    switch (hit.part) {
    case TabHitPart::DropdownButton:
    case TabHitPart::TabBody:
    case TabHitPart::TabClose:
    case TabHitPart::NewTabButton:
        return true;
    case TabHitPart::ScrollLeftButton:
        return tabBarLayout_.scrollX > 0;
    case TabHitPart::ScrollRightButton:
        return tabBarLayout_.scrollX < tabBarLayout_.maxScrollX;
    default:
        return false;
    }
}

std::wstring Application::tabDisplayName(int index) const {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return tr(L"\u672A\u547D\u540D.md", L"Untitled.md");
    const auto& tab = tabs_[static_cast<size_t>(index)];
    if (!tab.cachedLabel.empty()) return tab.cachedLabel;
    if (tab.path.empty()) {
        return tab.untitledName.empty() ? std::wstring(tr(L"\u672A\u547D\u540D.md", L"Untitled.md")) : tab.untitledName;
    }
    return fileBaseName(tab.path);
}

// ----------------------------------------------------------------------------
// [SECTION:EDITOR_STYLING_PREVIEW_AND_MEMORY] Scintilla styling, margins, preview debounce, and memory trim
// ----------------------------------------------------------------------------

void Application::setContent(std::string_view content, bool reusablePlaceholder) {
    TabState* tab = activeTabPtr();
    if (!tab) return;
    initializing_ = true;
    if (tab->sciDoc != 0) {
        std::string().swap(tab->document.utf8);
    } else {
        tab->document.utf8 = content;
    }
    tab->document.bom = false;
    tab->reusablePlaceholder = reusablePlaceholder;
    tab->caretPos = 0;
    tab->anchorPos = 0;
    tab->editorScrollPx = 0;
    tab->editorTopDocLine = 0.0;
    tab->hasSavedTopDocLine = false;
    tab->editorXOffset = 0;
    tab->previewScrollRatio = 0.0;
    setEditorText(content);
    if (preview_) previewView_.resetScroll();
    initializing_ = false;
    tab->dirty = false;
    tab->savepointInvalid = false;
    restyleEditor();
    refreshPreview();
    updateTitle();
    updateMetrics();
    layout();
}

void Application::setEditorText(std::string_view textValue) {
    previewParseGen_.fetch_add(1, std::memory_order_acq_rel);
    invalidateAppliedStyles();
    blockStateCache_.clear();
    styledWindowStartLine_ = 0;
    styledWindowEndLine_ = 0;
    styledWindowTabId_ = 0;
    resetLargeDocPreviewWindow();
    // Perf: Suspend undo recording and pre-allocate Scintilla's gap buffer before loading
    // large files so 20 MiB–100 MiB+ loads avoid repeated reallocations and undo-history bloat.
    sciSend(SCI_SETUNDOCOLLECTION, 0, 0);
    sciSend(SCI_CLEARALL, 0, 0);
    if (!textValue.empty()) {
        sciSend(SCI_ALLOCATE, static_cast<WPARAM>(textValue.size()), 0);
        sciSend(SCI_ADDTEXT, static_cast<WPARAM>(textValue.size()),
                reinterpret_cast<LPARAM>(textValue.data()));
        sciSend(SCI_GOTOPOS, 0, 0);
    }
    sciSend(SCI_EMPTYUNDOBUFFER, 0, 0);
    sciSend(SCI_SETUNDOCOLLECTION, 1, 0);
    sciSend(SCI_SETSAVEPOINT, 0, 0);
}

// Perf: Direct read-only view into Scintilla's internal buffer (zero copy); invalidated on any subsequent edit.
std::string_view Application::activeEditorView() const {
    if (!editor_) return {};
    const auto length = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    if (length == 0) return {};
    const char* ptr = reinterpret_cast<const char*>(sciSend(SCI_GETCHARACTERPOINTER, 0, 0));
    return ptr ? std::string_view(ptr, length) : std::string_view{};
}

void Application::readEditor() {
    TabState* tab = activeTabPtr();
    if (!tab || !editor_) return;
    const auto length = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    std::string& value = tab->document.utf8;
    if (length == 0) {
        value.clear();
    } else {
        const char* ptr = reinterpret_cast<const char*>(sciSend(SCI_GETCHARACTERPOINTER, 0, 0));
        if (ptr) {
            value.assign(ptr, length);
        } else {
            value.resize(length + 1);
            sciSend(SCI_GETTEXT, length + 1, reinterpret_cast<LPARAM>(value.data()));
            value.resize(length);
        }
    }
    if (value.capacity() > 65536u && length * 4u < value.capacity()) {
        value.shrink_to_fit();
    }
}

void Application::updateLineNumberMargin() {
    updateEditorMargins();
}

void Application::updateEditorMargins() {
    if (!editor_ || !window_) return;
    const int dpi = px::windowDpi(window_);
    const auto lines = static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0));
    lineCount_ = std::max(1, lines);
    int digits = 1;
    for (int n = lines; n >= 10; n /= 10) ++digits;
    digits = std::max(3, digits);
    const std::string sample(static_cast<size_t>(digits) + 1, '9');
    const int lineNumW = static_cast<int>(sciSend(SCI_TEXTWIDTH, STYLE_LINENUMBER,
        reinterpret_cast<LPARAM>(sample.c_str()))) + px::dpiScale(16, dpi);
    const int gapAfterNum = px::dpiScale(12, dpi);
    const int baseRightPad = px::dpiScale(6, dpi);

    int padLeftMargin0 = 0;
    int rightMarginW = baseRightPad;

    if (settings_.limitLineWidth) {
        RECT edClient{};
        GetClientRect(editor_, &edClient);
        int clientW = static_cast<int>(edClient.right - edClient.left);
        if (clientW <= 1 && lastEditorRect_.right > lastEditorRect_.left) {
            clientW = std::max(1, static_cast<int>(lastEditorRect_.right - lastEditorRect_.left));
        }
        const int maxTextW = px::dpiScale(kReadableLineWidthDp, dpi);
        const int gutterTotal = lineNumW + gapAfterNum;
        const int availTextW = clientW - gutterTotal - baseRightPad;
        if (availTextW > maxTextW) {
            const int centeredRight = (clientW - maxTextW) / 2;
            const int maxRightForText = clientW - gutterTotal - maxTextW;
            rightMarginW = std::clamp(centeredRight, baseRightPad, std::max(baseRightPad, maxRightForText));
            padLeftMargin0 = std::max(0, clientW - gutterTotal - maxTextW - rightMarginW);
        }
    }

    if (padLeftMargin0 != lastEdMargin0_) {
        lastEdMargin0_ = padLeftMargin0;
        sciSend(SCI_SETMARGINWIDTHN, 0, padLeftMargin0);
    }
    if (lineNumW != lastEdMargin1_) {
        lastEdMargin1_ = lineNumW;
        sciSend(SCI_SETMARGINWIDTHN, 1, lineNumW);
    }
    if (gapAfterNum != lastEdMarginLeft_) {
        lastEdMarginLeft_ = gapAfterNum;
        sciSend(SCI_SETMARGINLEFT, 0, gapAfterNum);
    }
    if (rightMarginW != lastEdMarginRight_) {
        lastEdMarginRight_ = rightMarginW;
        sciSend(SCI_SETMARGINRIGHT, 0, rightMarginW);
    }
}

void Application::syncEditorTechnology() {
    if (!editor_) return;
    // Prefer hardware-accelerated DirectWrite1 (D3D11 + Direct2D 1.1 + DXGI Flip-Model SwapChain),
    // which natively supports mixed-script Latin/CJK font fallback without CPU software DC rendering
    // or Acrylic DIB alpha patching; ScintillaWin automatically falls back if D3D11/DXGI fails.
    const int targetTech = SC_TECHNOLOGY_DIRECT_WRITE_1;
    if (sciSend(SCI_GETTECHNOLOGY, 0, 0) != targetTech) {
        sciSend(SCI_SETTECHNOLOGY, targetTech, 0);
    }
    syncEditorBufferedDraw();
}

// Win32: Scintilla's internal double-buffering conflicts with DirectWrite DC and Acrylic
// alpha patching; disable SCI_SETBUFFEREDDRAW whenever either is active.
void Application::syncEditorBufferedDraw() {
    if (!editor_) return;
    const bool useDWrite = (sciSend(SCI_GETTECHNOLOGY, 0, 0) != SC_TECHNOLOGY_DEFAULT);
    sciSend(SCI_SETBUFFEREDDRAW, (useDWrite || acrylicBackdrop_ || forceOpaqueBackdropPaint_) ? 0 : 1, 0);
}

void Application::setEditorHiddenCacheState(bool hidden) {
    if (!editor_) return;
    if (hidden) {
        sciSend(SCI_SETLAYOUTCACHE, SC_CACHE_NONE, 0);
        sciSend(SCI_SETPOSITIONCACHE, 0, 0);
        sciSend(SCI_WIN_TRIM_GRAPHICS, 1, 0);
        editorCacheTrimmed_ = true;
    } else if (editorCacheTrimmed_) {
        sciSend(SCI_SETLAYOUTCACHE, SC_CACHE_PAGE, 0);
        sciSend(SCI_SETPOSITIONCACHE, 4096, 0);
        sciSend(SCI_SETLAYOUTTHREADS,
            static_cast<WPARAM>(std::clamp(std::thread::hardware_concurrency(), 1u, 4u)), 0);
        editorCacheTrimmed_ = false;
    }
}

// Perf: Release transient GDI/D2D buffers and compact process working set on background idle
// or minimize; Minimized tier also drops snapshots, font preview surfaces, and Scintilla layout cache.
void Application::trimMemory(TrimLevel level) {
    if (window_ && IsWindow(window_)) {
        KillTimer(window_, TIMER_MAIN_BUF_TRIM);
        KillTimer(window_, TIMER_RAIL_BUF_TRIM);
    }
    if (settingsPage_ && IsWindow(settingsPage_)) {
        KillTimer(settingsPage_, TIMER_SETTINGS_BUF_TRIM);
    }
    if (!inMainPaint_ && !pageAnimActive_ && !splitDragCompositing_) {
        mainBuffer_.reset();
        mainLocalDirtyBuf_.reset();
    }
    settingsBuffer_.reset();
    settingsBufClean_ = false;
    settingsBufContentValid_ = false;
    if (!railExpandAnimActive_ && !navAnimActive_) {
        railOverlayBuf_.reset();
    }
    releaseEditorNcDib();
    std::vector<unsigned char>().swap(styles_);
    px::trimScratchBuffers();

    if (level == TrimLevel::Idle) {
        previewView_.releaseTransientBuffers(false, false);
        if (editor_) {
            sciSend(SCI_WIN_TRIM_GRAPHICS, 0, 0);
        }
    } else {
        stopWorkspaceScrollAnim();
        if (window_ && IsWindow(window_)) {
            KillTimer(window_, TIMER_PANE_REVEAL);
            KillTimer(window_, TIMER_PREVIEW_DEBOUNCE);
            KillTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE);
            KillTimer(window_, TIMER_RESTYLE_DEBOUNCE);
            KillTimer(window_, TIMER_IDLE_TRIM);
        }
        tabDropdownContentBuf_.reset();
        tabDropdownFrameBuf_.reset();
        tabDropdownContentDirty_ = true;
        pageEditSnap_.reset();
        pageSettingsSnap_.reset();
        pageChildScratchBuf_.reset();
        mainBuffer_.reset();
        mainLocalDirtyBuf_.reset();
        settingsRootSnap_.reset();
        settingsSubSnap_.reset();
        fontPreviewSurface_.reset();
        pageEditSnapValid_ = false;
        pageSettingsSnapValid_ = false;
        if (!splitDragCompositing_ && splitOverlay_) {
            splitOverlay_->discardDeviceResources();
        }
        if (railVisual_) {
            railVisual_->discardDeviceResources();
            railOverlayRenderKey_.valid = false;
        }
        previewView_.releaseTransientBuffers(true, true);
        setEditorHiddenCacheState(true);
        trimSystemFontCache();
    }
    HeapCompact(GetProcessHeap(), 0);
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

void Application::applyEditorTheme() {
    if (!editor_) return;
    const ResolvedFonts& rf = resolvedFonts_;
    const bool useDWrite = (sciSend(SCI_GETTECHNOLOGY, 0, 0) != SC_TECHNOLOGY_DEFAULT);
    const std::string bodyFontSpec = useDWrite ? formatScintillaFontSpec(rf.en, rf.zh) : wideToUtf8(rf.en);
    const std::string codeFontSpec = useDWrite ? formatScintillaFontSpec(rf.code, rf.zh) : wideToUtf8(rf.code);
    const std::string localeUtf8 = wideToUtf8(px::systemDefaultLocaleName());
    sciSend(SCI_SETFONTLOCALE, 0, reinterpret_cast<LPARAM>(localeUtf8.c_str()));
    sciSend(SCI_STYLESETFORE, STYLE_DEFAULT, palette_.onSurface);
    sciSend(SCI_STYLESETBACK, STYLE_DEFAULT, palette_.cardBg);
    sciSend(SCI_STYLESETSIZE, STYLE_DEFAULT, settings_.fontSizePt);
    sciSend(SCI_STYLESETFONT, STYLE_DEFAULT, reinterpret_cast<LPARAM>(bodyFontSpec.c_str()));
    sciSend(SCI_STYLECLEARALL, 0, 0);

    sciSend(SCI_STYLESETFORE, STYLE_LINENUMBER, palette_.gutterText);
    sciSend(SCI_STYLESETBACK, STYLE_LINENUMBER, palette_.cardBg);
    sciSend(SCI_SETEXTRAASCENT, px::scaleFor(window_, 3), 0);
    sciSend(SCI_SETEXTRADESCENT, px::scaleFor(window_, 3), 0);

    sciSend(SCI_SETCARETLINEBACK, palette_.caretLine, 0);
    sciSend(SCI_SETCARETFORE, palette_.primary, 0);
    sciSend(SCI_SETSELBACK, 1, palette_.selectionBg);

    const VsCodePalette vs = vscodeCodePalette(palette_.dark);
    const COLORREF codeLineBg = blendColor(palette_.cardBg, vs.bg, palette_.dark ? 0.65f : 0.80f);

    for (int style = 0; style < kSyntaxStyleCount; ++style) {
        if (style >= CodePlain && style < CodePlain + static_cast<int>(kCodeTokenCount)) {
            const size_t tokIdx = static_cast<size_t>(style - CodePlain);
            sciSend(SCI_STYLESETFONT, style, reinterpret_cast<LPARAM>(codeFontSpec.c_str()));
            sciSend(SCI_STYLESETFORE, style, vs.tokens[tokIdx]);
            sciSend(SCI_STYLESETBACK, style, codeLineBg);
            sciSend(SCI_STYLESETEOLFILLED, style, 1);
            sciSend(SCI_STYLESETBOLD, style, 0);
            sciSend(SCI_STYLESETITALIC, style, style == CodeComment ? 1 : 0);
            sciSend(SCI_STYLESETUNDERLINE, style, 0);
            continue;
        }
        if (style == Code || style == Fence || style == Math) {
            sciSend(SCI_STYLESETFONT, style, reinterpret_cast<LPARAM>(codeFontSpec.c_str()));
        }
        if (style == StrongItalic) {
            sciSend(SCI_STYLESETFORE, style, palette_.onSurface);
            sciSend(SCI_STYLESETBACK, style, palette_.cardBg);
            sciSend(SCI_STYLESETEOLFILLED, style, 0);
            sciSend(SCI_STYLESETBOLD, style, 1);
            sciSend(SCI_STYLESETITALIC, style, 1);
            sciSend(SCI_STYLESETUNDERLINE, style, 0);
            continue;
        }
        if (style == Strikethrough) {
            sciSend(SCI_STYLESETFORE, style, blendColor(palette_.onSurface, palette_.cardBg, 0.45f));
            sciSend(SCI_STYLESETBACK, style, palette_.cardBg);
            sciSend(SCI_STYLESETEOLFILLED, style, 0);
            sciSend(SCI_STYLESETBOLD, style, 0);
            sciSend(SCI_STYLESETITALIC, style, 0);
            sciSend(SCI_STYLESETUNDERLINE, style, 0);
            continue;
        }
        if (style == Highlight) {
            sciSend(SCI_STYLESETFORE, style, palette_.onSurface);
            sciSend(SCI_STYLESETBACK, style,
                    palette_.dark ? blendColor(palette_.cardBg, RGB(0xFF, 0xD5, 0x4F), 0.25f)
                                  : blendColor(palette_.cardBg, RGB(0xFF, 0xEB, 0x3B), 0.42f));
            sciSend(SCI_STYLESETEOLFILLED, style, 0);
            sciSend(SCI_STYLESETBOLD, style, 0);
            sciSend(SCI_STYLESETITALIC, style, 0);
            sciSend(SCI_STYLESETUNDERLINE, style, 0);
            continue;
        }
        if (style == Comment) {
            sciSend(SCI_STYLESETFORE, style, palette_.dark ? RGB(0x6A, 0x99, 0x55) : RGB(0x00, 0x80, 0x00));
            sciSend(SCI_STYLESETBACK, style, palette_.cardBg);
            sciSend(SCI_STYLESETEOLFILLED, style, 0);
            sciSend(SCI_STYLESETBOLD, style, 0);
            sciSend(SCI_STYLESETITALIC, style, 1);
            sciSend(SCI_STYLESETUNDERLINE, style, 0);
            continue;
        }
        if (style == HtmlTag) {
            sciSend(SCI_STYLESETFORE, style, vs.tokens[static_cast<size_t>(CodeToken::Tag)]);
            sciSend(SCI_STYLESETBACK, style, palette_.cardBg);
            sciSend(SCI_STYLESETEOLFILLED, style, 0);
            sciSend(SCI_STYLESETBOLD, style, 0);
            sciSend(SCI_STYLESETITALIC, style, 0);
            sciSend(SCI_STYLESETUNDERLINE, style, 0);
            continue;
        }
        const COLORREF color =
            style == Heading ? palette_.syntaxHeading :
            style == Marker ? palette_.syntaxMarker :
            style == TablePipe ? palette_.syntaxMarker :
            style == Link ? palette_.syntaxLink :
            style == Code ? palette_.syntaxCode :
            style == Fence ? palette_.syntaxFence :
            style == Quote ? palette_.syntaxQuote : palette_.onSurface;
        const COLORREF bg =
            style == Code ? blendColor(palette_.cardBg, palette_.codeSurface, 0.55f) : palette_.cardBg;
        sciSend(SCI_STYLESETFORE, style, color);
        sciSend(SCI_STYLESETBACK, style, bg);
        sciSend(SCI_STYLESETEOLFILLED, style, 0);
        sciSend(SCI_STYLESETBOLD, style, style == Heading || style == Strong || style == TablePipe);
        sciSend(SCI_STYLESETITALIC, style, style == Italic);
        sciSend(SCI_STYLESETUNDERLINE, style, style == Link);
    }

    const auto setMathTokenStyle = [&](int style, COLORREF fg, bool bold = false, bool italic = false) {
        sciSend(SCI_STYLESETFONT, style, reinterpret_cast<LPARAM>(codeFontSpec.c_str()));
        sciSend(SCI_STYLESETFORE, style, fg);
        sciSend(SCI_STYLESETBACK, style, palette_.cardBg);
        sciSend(SCI_STYLESETEOLFILLED, style, 0);
        sciSend(SCI_STYLESETBOLD, style, bold ? 1 : 0);
        sciSend(SCI_STYLESETITALIC, style, italic ? 1 : 0);
        sciSend(SCI_STYLESETUNDERLINE, style, 0);
    };
    if (palette_.dark) {
        setMathTokenStyle(MathDelim,    RGB(0xE5, 0xC0, 0x7B), true,  false);
        setMathTokenStyle(MathCommand,  RGB(0x56, 0x9C, 0xD6), false, false);
        setMathTokenStyle(MathKeyword,  RGB(0xC5, 0x86, 0xC0), false, false);
        setMathTokenStyle(MathEnv,      RGB(0x4E, 0xC9, 0xB0), true,  false);
        setMathTokenStyle(MathBracket,  RGB(0xDC, 0xDC, 0xAA), false, false);
        setMathTokenStyle(MathOperator, RGB(0xCE, 0x91, 0x78), false, false);
        setMathTokenStyle(MathEscape,   RGB(0xD7, 0xBA, 0x7D), false, false);
        setMathTokenStyle(MathNumber,   RGB(0xB5, 0xCE, 0xA8), false, false);
        setMathTokenStyle(MathComment,  RGB(0x6A, 0x99, 0x55), false, true);
    } else {
        setMathTokenStyle(MathDelim,    RGB(0xB4, 0x53, 0x09), true,  false);
        setMathTokenStyle(MathCommand,  RGB(0x00, 0x5C, 0xC5), false, false);
        setMathTokenStyle(MathKeyword,  RGB(0x9A, 0x1B, 0xC4), false, false);
        setMathTokenStyle(MathEnv,      RGB(0x0F, 0x76, 0x6E), true,  false);
        setMathTokenStyle(MathBracket,  RGB(0x9A, 0x67, 0x00), false, false);
        setMathTokenStyle(MathOperator, RGB(0xC2, 0x41, 0x0C), false, false);
        setMathTokenStyle(MathEscape,   RGB(0xC5, 0x30, 0x30), false, false);
        setMathTokenStyle(MathNumber,   RGB(0x09, 0x86, 0x58), false, false);
        setMathTokenStyle(MathComment,  RGB(0x00, 0x80, 0x00), false, true);
    }
    sciSend(SCI_SETWRAPMODE, settings_.wordWrap ? SC_WRAP_WORD : SC_WRAP_NONE, 0);
    sciSend(SCI_SETHSCROLLBAR, settings_.wordWrap ? 0 : 1, 0);
    sciSend(SCI_SETZOOM, 0, 0);
    lastEdMargin0_ = -1;
    lastEdMargin1_ = -1;
    lastEdMarginLeft_ = -1;
    lastEdMarginRight_ = -1;
    if (initialLayoutDone_) {
        updateEditorMargins();
    }
}

void Application::invalidateAppliedStyles() {
    appliedEditorStylesValid_ = false;
    appliedEditorStyles_.clear();
}

std::string Application::readEditorByteRange(size_t byteStart, size_t byteEnd) const {
    if (!editor_ || byteEnd <= byteStart) return {};
    const auto docLen = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    const size_t s = std::min(byteStart, docLen);
    const size_t e = std::min(byteEnd, docLen);
    if (e <= s) return {};
    const size_t len = e - s;
    std::string out(len + 1u, '\0');
    Sci_TextRangeFull tr{};
    tr.chrg.cpMin = static_cast<Sci_Position>(s);
    tr.chrg.cpMax = static_cast<Sci_Position>(e);
    tr.lpstrText = out.data();
    const auto copied = static_cast<size_t>(std::max<LRESULT>(0,
        sciSend(SCI_GETTEXTRANGEFULL, 0, reinterpret_cast<LPARAM>(&tr))));
    out.resize(std::min(len, copied));
    return out;
}

std::string Application::readEditorLineText(int zeroBasedLine) const {
    if (!editor_ || zeroBasedLine < 0) return {};
    const auto totalLines = static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0));
    if (zeroBasedLine >= totalLines) return {};
    const auto lineStart = static_cast<size_t>(std::max<LRESULT>(0,
        sciSend(SCI_POSITIONFROMLINE, static_cast<WPARAM>(zeroBasedLine), 0)));
    const auto lineEnd = static_cast<size_t>(std::max<LRESULT>(0,
        sciSend(SCI_GETLINEENDPOSITION, static_cast<WPARAM>(zeroBasedLine), 0)));
    if (lineEnd <= lineStart) return {};
    // Cap line probes used for fence/heading boundary checks so a 50 MiB single line never allocates 50 MiB.
    const size_t cappedEnd = std::min(lineEnd, lineStart + 512u);
    return readEditorByteRange(lineStart, cappedEnd);
}

void Application::resetLargeDocPreviewWindow() {
    if (window_) KillTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE);
    previewWindowActive_ = false;
    previewWindowStartLine_ = 0;
    previewWindowEndLine_ = 0;
    previewWindowTotalLines_ = 1;
    previewWindowPrefixLines_ = 0;
    previewWindowTabId_ = 0;
    previewWindowTruncTop_ = false;
    previewWindowTruncBot_ = false;
    previewWindowByteStart_ = 0;
    previewWindowByteEnd_ = 0;
    previewWindowLastAnchoredLine_ = -1.0;
    previewWindowEnterState_ = {};
    previewSlideScheduler_.resetAll();
    previewWindowActiveSlideSeq_ = 0;
    pendingWindowedEditKind_ = PendingWindowedEditKind::None;
    previewWindowHasInFlightDragTarget_ = false;
    previewWindowInFlightDragTargetLine_ = 0.0;
}

BlockScanState Application::scanBlockStateBeforeLine(int line, int totalLines, size_t docLen) {
    if (!editor_ || line <= 0) return {};
    return blockStateCache_.stateBeforeLineChunked(
        line,
        totalLines,
        docLen,
        [this](int ln) -> size_t {
            return static_cast<size_t>(std::max<LRESULT>(0,
                sciSend(SCI_POSITIONFROMLINE, static_cast<WPARAM>(ln), 0)));
        },
        [this](size_t b0, size_t b1) -> std::string {
            return readEditorByteRange(b0, b1);
        },
        [this](int ln) -> std::string {
            return readEditorLineText(ln);
        });
}

BoundedBlockScanResult Application::scanBlockStateBeforeLineBounded(
    int line, int totalLines, size_t docLen, size_t maxNewChunks) {
    if (!editor_ || line <= 0) return {};
    return blockStateCache_.stateBeforeLineChunkedBounded(
        line,
        totalLines,
        docLen,
        [this](int ln) -> size_t {
            return static_cast<size_t>(std::max<LRESULT>(0,
                sciSend(SCI_POSITIONFROMLINE, static_cast<WPARAM>(ln), 0)));
        },
        [this](size_t b0, size_t b1) -> std::string {
            return readEditorByteRange(b0, b1);
        },
        [this](int ln) -> std::string {
            return readEditorLineText(ln);
        },
        maxNewChunks);
}

void Application::maybeNotifyLargeFileProtection(TabState& tab, size_t docBytes) {
    if (tab.largeFileNotified || !shouldUseWindowedPreview(docBytes)) return;
    tab.largeFileNotified = true;
    const double mb = static_cast<double>(docBytes) / (1024.0 * 1024.0);
    wchar_t sizeBuf[32]{};
    std::swprintf(sizeBuf, std::size(sizeBuf), L"%.1f MB", mb);
    const std::wstring msg = isEnglishUi()
        ? (L"Large file protection (" + std::wstring(sizeBuf) + L"): windowed preview & on-demand highlighting")
        : (L"\u5DF2\u5F00\u542F\u5927\u6587\u4EF6\u4FDD\u62A4\uFF08" + std::wstring(sizeBuf) +
           L"\uFF09\uFF1A\u5206\u6BB5\u9884\u89C8\u4E0E\u6309\u9700\u8BED\u6CD5\u9AD8\u4EAE");
    showToast(msg, 3600);
}

void Application::restyleEditor(const std::vector<unsigned char>* precomputedStyles) {
    restylePending_ = false;
    if (window_) KillTimer(window_, TIMER_RESTYLE_DEBOUNCE);
    TabState* tab = activeTabPtr();
    if (!editor_ || !tab) return;
    const auto length = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    tab->approxBytes = length;
    if (length == 0) {
        styles_.clear();
        appliedEditorStyles_.clear();
        appliedEditorStylesValid_ = true;
        styledWindowStartLine_ = 0;
        styledWindowEndLine_ = 0;
        styledWindowTabId_ = tab->id;
        tab->needsRestyle = false;
        updateLineNumberMargin();
        return;
    }

    // Large/huge file fast path (> 2 MiB): highlight only a bounded UTF-8 window around the
    // visible viewport using SCI_GETTEXTRANGEFULL (zero gap-buffer move, < 2 ms, < 256 KiB RAM).
    if (shouldUseWindowedSyntax(length)) {
        if (!appliedEditorStyles_.empty()) {
            std::vector<unsigned char>().swap(appliedEditorStyles_);
        }
        appliedEditorStylesValid_ = false;

        const int totalLines = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
        const int firstVis = std::max(0, static_cast<int>(sciSend(SCI_GETFIRSTVISIBLELINE, 0, 0)));
        const int linesOnScreen = std::max(1, static_cast<int>(sciSend(SCI_LINESONSCREEN, 0, 0)));
        const int visFirstDoc = std::clamp(
            static_cast<int>(sciSend(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(firstVis), 0)),
            0, totalLines - 1);
        const int visLastDoc = std::clamp(
            static_cast<int>(sciSend(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(firstVis + linesOnScreen + 1), 0)),
            visFirstDoc, totalLines - 1);

        const EditorStyleWindow win = computeEditorStyleWindow(
            totalLines, length, visFirstDoc, visLastDoc,
            [this](int line) -> size_t {
                return static_cast<size_t>(std::max<LRESULT>(0,
                    sciSend(SCI_POSITIONFROMLINE, static_cast<WPARAM>(line), 0)));
            });

        if (win.byteEnd > win.byteStart) {
            std::string slice = readEditorByteRange(win.byteStart, win.byteEnd);
            size_t relStart = 0;
            size_t relEnd = slice.size();
            if (win.partialLine) {
                clampUtf8ByteRange(slice, relStart, relEnd);
            }
            const std::string_view safeView = (relEnd > relStart)
                ? std::string_view(slice.data() + relStart, relEnd - relStart)
                : std::string_view{};
            bool blockScanIncomplete = false;
            if (!safeView.empty()) {
                blockStateCache_.bindTab(tab->id);
                std::string synthPrefix;
                if (!win.partialLine && win.startLine > 0) {
                    const BoundedBlockScanResult scan = scanBlockStateBeforeLineBounded(
                        win.startLine, totalLines, length, 6u);
                    blockScanIncomplete = !scan.complete;
                    int prefixLines = 0;
                    synthPrefix = detail::buildSyntheticBlockPrefix(scan.state, prefixLines);
                }
                if (!synthPrefix.empty()) {
                    std::string prefixed;
                    prefixed.reserve(synthPrefix.size() + safeView.size());
                    prefixed.append(synthPrefix);
                    prefixed.append(safeView);
                    highlightInto(prefixed, styles_);
                    if (styles_.size() == prefixed.size()) {
                        sciSend(SCI_STARTSTYLING, static_cast<WPARAM>(win.byteStart + relStart), 0);
                        sciSend(SCI_SETSTYLINGEX, static_cast<WPARAM>(safeView.size()),
                            reinterpret_cast<LPARAM>(styles_.data() + synthPrefix.size()));
                    }
                } else {
                    highlightInto(safeView, styles_);
                    if (styles_.size() == safeView.size()) {
                        sciSend(SCI_STARTSTYLING, static_cast<WPARAM>(win.byteStart + relStart), 0);
                        sciSend(SCI_SETSTYLINGEX, static_cast<WPARAM>(styles_.size()),
                            reinterpret_cast<LPARAM>(styles_.data()));
                    }
                }
            }
            if (blockScanIncomplete && window_) {
                restylePending_ = true;
                SetTimer(window_, TIMER_RESTYLE_DEBOUNCE, 20, nullptr);
            }
        }
        if (styles_.capacity() > 512u * 1024u) {
            styles_.clear();
            styles_.shrink_to_fit();
        }
        styledWindowStartLine_ = win.startLine;
        styledWindowEndLine_ = win.endLine;
        styledWindowTabId_ = tab->id;
        tab->needsRestyle = false;
        updateLineNumberMargin();
        return;
    }

    styledWindowStartLine_ = 0;
    styledWindowEndLine_ = 0;
    styledWindowTabId_ = 0;

    const unsigned char* targetStyles = nullptr;
    if (precomputedStyles && precomputedStyles->size() == length) {
        targetStyles = precomputedStyles->data();
        appliedEditorStyles_ = *precomputedStyles;
        appliedEditorStylesValid_ = true;
        sciSend(SCI_STARTSTYLING, 0, 0);
        sciSend(SCI_SETSTYLINGEX, length, reinterpret_cast<LPARAM>(targetStyles));
        tab->needsRestyle = false;
        updateLineNumberMargin();
        return;
    }

    const char* ptr = reinterpret_cast<const char*>(sciSend(SCI_GETCHARACTERPOINTER, 0, 0));
    if (ptr) {
        highlightInto(std::string_view(ptr, length), styles_);
    } else {
        std::string tmp(length + 1, '\0');
        sciSend(SCI_GETTEXT, length + 1, reinterpret_cast<LPARAM>(tmp.data()));
        highlightInto(std::string_view(tmp.data(), length), styles_);
    }
    if (styles_.capacity() > 262144u && length * 4u < styles_.capacity()) {
        styles_.shrink_to_fit();
    }

    if (styles_.size() == length) {
        size_t firstDiff = 0;
        size_t lastDiff = length;
        if (appliedEditorStylesValid_ && appliedEditorStyles_.size() == length) {
            while (firstDiff < length && appliedEditorStyles_[firstDiff] == styles_[firstDiff]) {
                ++firstDiff;
            }
            if (firstDiff < length) {
                while (lastDiff > firstDiff && appliedEditorStyles_[lastDiff - 1] == styles_[lastDiff - 1]) {
                    --lastDiff;
                }
            }
        }
        if (firstDiff < lastDiff) {
            sciSend(SCI_STARTSTYLING, static_cast<WPARAM>(firstDiff), 0);
            sciSend(SCI_SETSTYLINGEX, static_cast<WPARAM>(lastDiff - firstDiff),
                reinterpret_cast<LPARAM>(styles_.data() + firstDiff));
        }
        appliedEditorStyles_ = styles_;
        if (appliedEditorStyles_.capacity() > 262144u && length * 4u < appliedEditorStyles_.capacity()) {
            appliedEditorStyles_.shrink_to_fit();
        }
        appliedEditorStylesValid_ = true;
    } else {
        invalidateAppliedStyles();
    }
    tab->needsRestyle = false;
    updateLineNumberMargin();
}

void Application::refreshPreview() {
    if (window_) {
        KillTimer(window_, TIMER_PREVIEW_DEBOUNCE);
        KillTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE);
    }
    previewParseGen_.fetch_add(1, std::memory_order_acq_rel);
    TabState* tab = activeTabPtr();
    if (!preview_ || !tab) {
        previewPendingSync_ = false;
        return;
    }
    if (settings_.viewMode == ViewMode::Editor) {
        previewPendingSync_ = true;
        return;
    }
    previewPendingSync_ = false;
    previewView_.setFonts(resolvedFonts_);
    previewView_.setFontSizePt(settings_.fontSizePt);

    const size_t docLen = editor_
        ? static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0))
        : tab->document.utf8.size();
    tab->approxBytes = docLen;

    // Tier 3 (> 8 MiB): Always use bounded, fence-safe windowed async preview so 20–100+ MiB
    // files render in milliseconds without freezing the UI thread or exploding memory.
    if (editor_ && shouldUseWindowedPreview(docLen)) {
        maybeNotifyLargeFileProtection(*tab, docLen);
        const bool keepPreviewPinned = !settings_.syncScroll &&
            previewWindowActive_ && previewWindowTabId_ == tab->id;
        const double anchor = keepPreviewPinned
            ? previewCurrentGlobalDocLine()
            : ((!settings_.syncScroll && tab->hasSavedPreviewTopDocLine)
                ? tab->previewTopDocLine
                : editorTopDocLine());
        enqueueWindowedPreviewParse(tab->id, anchor, false, false, true);
        return;
    }

    resetLargeDocPreviewWindow();

    // Tier 2 (64 KiB–8 MiB): Parse asynchronously off the UI thread so opening or switching
    // medium-to-large documents never stalls the UI thread while scrolling starts.
    constexpr size_t kAsyncRefreshPreviewBytes = 64u * 1024u;
    if (editor_ && (shouldForceAsyncPreview(docLen) || docLen > kAsyncRefreshPreviewBytes)) {
        std::string_view mdView = activeEditorView();
        if (!mdView.empty()) {
            enqueueAsyncPreviewParse(tab->id, mdView, hashMarkdownUtf8(mdView));
            return;
        }
    }

    std::string_view mdView = activeEditorView();
    if (mdView.empty() && editor_ && docLen > 0) {
        readEditor();
        mdView = tab->document.utf8;
    }
    LARGE_INTEGER rebuildT0{}, rebuildT1{}, rebuildFreq{};
    QueryPerformanceFrequency(&rebuildFreq);
    QueryPerformanceCounter(&rebuildT0);
    previewView_.setMarkdown(mdView);
    if (tab->sciDoc != 0 && !tab->document.utf8.empty()) {
        std::string().swap(tab->document.utf8);
    }
    QueryPerformanceCounter(&rebuildT1);
    if (rebuildFreq.QuadPart > 0) {
        lastPreviewRebuildMs_ = static_cast<double>(rebuildT1.QuadPart - rebuildT0.QuadPart) * 1000.0 /
            static_cast<double>(rebuildFreq.QuadPart);
    }
    if (settings_.syncScroll) {
        syncPreviewToEditor();
    }
}

void Application::ensurePreviewParseWorkerLocked(HWND targetHwnd) {
    if (previewParseThread_.joinable() || previewParseStopping_ || !targetHwnd) return;
    // Capture targetHwnd by value and check atomic shutdownRequested_ to avoid data races
    // against non-atomic window_/windowClosing_ on the UI thread.
    previewParseThread_ = std::thread([this, targetHwnd]() {
        for (;;) {
            PreviewParseJob cur{};
            {
                std::unique_lock<std::mutex> lk(previewParseMutex_);
                previewParseCv_.wait(lk, [this]() {
                    return previewParseStopping_ || pendingPreviewJob_.has_value();
                });
                if (previewParseStopping_) return;
                cur = std::move(*pendingPreviewJob_);
                pendingPreviewJob_.reset();
            }
            if (cur.gen != previewParseGen_.load(std::memory_order_acquire) ||
                shutdownRequested_.load(std::memory_order_acquire)) {
                continue;
            }
            ParsedMarkdownDoc parsedDoc = parseMarkdownDocument(cur.utf8, cur.englishUi);
            if (cur.gen != previewParseGen_.load(std::memory_order_acquire) ||
                shutdownRequested_.load(std::memory_order_acquire)) {
                continue;
            }
            bool shouldPost = false;
            {
                std::lock_guard<std::mutex> lk(previewParseMutex_);
                if (!previewParseStopping_ &&
                    cur.gen == previewParseGen_.load(std::memory_order_acquire)) {
                    PreviewParseResult res{};
                    res.gen = cur.gen;
                    res.slideSeq = cur.slideSeq;
                    res.tabId = cur.tabId;
                    res.len = cur.len;
                    res.hash = cur.hash;
                    res.englishUi = cur.englishUi;
                    res.isWindowed = cur.isWindowed;
                    res.windowStartLine = cur.windowStartLine;
                    res.windowEndLine = cur.windowEndLine;
                    res.windowByteStart = cur.windowByteStart;
                    res.windowByteEnd = cur.windowByteEnd;
                    res.windowTotalLines = cur.windowTotalLines;
                    res.windowPrefixLines = cur.windowPrefixLines;
                    res.windowTruncTop = cur.windowTruncTop;
                    res.windowTruncBot = cur.windowTruncBot;
                    res.windowEnterState = std::move(cur.windowEnterState);
                    res.anchorDocLine = cur.anchorDocLine;
                    res.anchorFromDrag = cur.anchorFromDrag;
                    res.anchorFromOverscroll = cur.anchorFromOverscroll;
                    if (cur.isWindowed) {
                        res.sliceUtf8 = std::move(cur.utf8);
                    }
                    res.parsed = std::move(parsedDoc);
                    completedPreviewResult_ = std::move(res);
                    shouldPost = true;
                }
            }
            if (shouldPost && !shutdownRequested_.load(std::memory_order_acquire)) {
                PostMessageW(targetHwnd, WM_APP_PREVIEW_PARSED, 0, 0);
            }
        }
    });
}

void Application::enqueueWindowedPreviewParse(
    uint64_t tabId,
    double anchorDocLine,
    bool fromDrag,
    bool fromOverscroll,
    bool invalidateExisting) {
    if (!window_ || !editor_ || shutdownRequested_.load(std::memory_order_acquire)) return;
    const size_t docLen = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    const int totalLines = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
    const double clampedAnchor = std::clamp(std::isfinite(anchorDocLine) ? anchorDocLine : 0.0,
        0.0, static_cast<double>(std::max(0, totalLines - 1)));
    const int anchor = std::clamp(static_cast<int>(std::floor(clampedAnchor)), 0, totalLines - 1);

    blockStateCache_.bindTab(tabId);
    // Warm checkpoints with a strict per-call chunk cap so jumping 50,000+ lines deep into a
    // 50+ MiB document never stalls the UI thread; use bounded local lookback until caught up.
    BoundedBlockScanResult boundedScan{};
    const BlockScanState* overrideEnter = nullptr;
    if (anchor > 0) {
        const int probeLine = std::max(0, anchor - 110);
        boundedScan = scanBlockStateBeforeLineBounded(probeLine, totalLines, docLen, 10u);
        if (!boundedScan.complete) {
            overrideEnter = &boundedScan.state;
        }
    }

    auto lineStartFn = [this](int line) -> size_t {
        return static_cast<size_t>(std::max<LRESULT>(0,
            sciSend(SCI_POSITIONFROMLINE, static_cast<WPARAM>(line), 0)));
    };

    // Single bulk read around the slice window to eliminate 340+ per-line Scintilla queries.
    const int cacheStartLine = std::max(0, anchor - 160);
    const int cacheEndLine = std::min(totalLines, anchor + 360);
    const size_t cacheByteStart = lineStartFn(cacheStartLine);
    const size_t cacheByteEnd = (cacheEndLine < totalLines) ? lineStartFn(cacheEndLine) : docLen;
    constexpr size_t kMaxLineCacheBytes = 512u * 1024u;
    std::string bulkLineBuf;
    bool hasBulkLineBuf = false;
    if (cacheByteEnd > cacheByteStart && (cacheByteEnd - cacheByteStart) <= kMaxLineCacheBytes) {
        bulkLineBuf = readEditorByteRange(cacheByteStart, cacheByteEnd);
        hasBulkLineBuf = (bulkLineBuf.size() == (cacheByteEnd - cacheByteStart));
    }
    auto readLineCached = [&](int line) -> std::string {
        if (hasBulkLineBuf && line >= cacheStartLine && line < cacheEndLine) {
            const size_t ls = lineStartFn(line);
            const size_t le = (line + 1 < totalLines) ? lineStartFn(line + 1) : docLen;
            if (ls >= cacheByteStart && le <= cacheByteEnd && le > ls) {
                size_t len = std::min<size_t>(le - ls, 512u);
                const char* p = bulkLineBuf.data() + (ls - cacheByteStart);
                while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r')) {
                    --len;
                }
                return std::string(p, len);
            }
            return {};
        }
        return readEditorLineText(line);
    };

    const PreviewWindowSlice sliceMeta = computePreviewWindowSlice(
        totalLines,
        docLen,
        anchor,
        lineStartFn,
        readLineCached,
        110,
        230,
        160u * 1024u,
        256u * 1024u,
        &blockStateCache_,
        overrideEnter);

    // Anti-oscillation short-circuit: if a scroll-triggered slide resolves to the exact same byte
    // and line slice already rendered for this tab, avoid redundant worker parses / infinite loops.
    if (!invalidateExisting && previewWindowActive_ && previewWindowTabId_ == tabId &&
        sliceMeta.startLine == previewWindowStartLine_ &&
        sliceMeta.endLine == previewWindowEndLine_ &&
        sliceMeta.byteStart == previewWindowByteStart_ &&
        sliceMeta.byteEnd == previewWindowByteEnd_) {
        previewWindowLastAnchoredLine_ = clampedAnchor;
        previewWindowHasInFlightDragTarget_ = false;
        previewSlideScheduler_.onParseCompleted(qpcNowMs(), false);
        return;
    }

    std::string sliceText = readEditorByteRange(sliceMeta.byteStart, sliceMeta.byteEnd);
    if (sliceMeta.partialLine && !sliceText.empty()) {
        size_t s = 0;
        size_t e = sliceText.size();
        clampUtf8ByteRange(sliceText, s, e);
        if (s > 0 || e < sliceText.size()) {
            sliceText = sliceText.substr(s, e - s);
        }
    }
    int prefixLines = 0;
    if (!sliceMeta.syntheticPrefix.empty() && !sliceMeta.partialLine) {
        sliceText.insert(0, sliceMeta.syntheticPrefix);
        prefixLines = sliceMeta.syntheticPrefixLines;
    }

    const uint64_t gen = invalidateExisting
        ? (previewParseGen_.fetch_add(1, std::memory_order_acq_rel) + 1)
        : previewParseGen_.load(std::memory_order_acquire);
    const uint64_t slideSeq = ++previewWindowSliceSeq_;
    previewWindowActiveSlideSeq_ = slideSeq;
    if (invalidateExisting) {
        previewSlideScheduler_.reset();
        if (window_) KillTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE);
    }
    previewSlideScheduler_.markDispatched(qpcNowMs());

    PreviewParseJob job{};
    job.gen = gen;
    job.slideSeq = slideSeq;
    job.tabId = tabId;
    job.len = sliceText.size();
    job.hash = hashMarkdownUtf8(sliceText);
    job.englishUi = isEnglishUi();
    job.isWindowed = true;
    job.windowStartLine = sliceMeta.startLine;
    job.windowEndLine = sliceMeta.endLine;
    job.windowByteStart = sliceMeta.byteStart;
    job.windowByteEnd = sliceMeta.byteEnd;
    job.windowTotalLines = sliceMeta.totalLines;
    job.windowPrefixLines = prefixLines;
    job.windowTruncTop = sliceMeta.truncatedTop;
    job.windowTruncBot = sliceMeta.truncatedBottom;
    job.windowEnterState = sliceMeta.enterState;
    job.anchorDocLine = clampedAnchor;
    job.anchorFromDrag = fromDrag;
    job.anchorFromOverscroll = fromOverscroll;
    job.utf8 = std::move(sliceText);

    {
        std::lock_guard<std::mutex> lock(previewParseMutex_);
        ensurePreviewParseWorkerLocked(window_);
        pendingPreviewJob_ = std::move(job);
    }
    previewParseCv_.notify_one();
}

bool Application::activePreviewWindowNeedsRecenter(double targetDocLine, bool checkPixelEdges) const {
    const TabState* tab = activeTabPtr();
    if (!tab || !previewWindowActive_ || previewWindowTabId_ != tab->id) {
        return true;
    }
    const int totalLines = editor_
        ? std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)))
        : std::max(1, previewWindowTotalLines_);
    if (!checkPixelEdges || !preview_) {
        return previewWindowNeedsRecenter(
            targetDocLine, previewWindowStartLine_, previewWindowEndLine_, totalLines);
    }
    const double targetY = static_cast<double>(previewScrollYForGlobalDocLine(targetDocLine));
    const double maxS = static_cast<double>(previewView_.maxScrollPx());
    const double viewH = static_cast<double>(previewView_.viewportHeightPx());
    return previewWindowNeedsRecenter(
        targetDocLine,
        previewWindowStartLine_,
        previewWindowEndLine_,
        totalLines,
        targetY,
        maxS,
        viewH,
        previewWindowTruncTop_,
        previewWindowTruncBot_);
}

void Application::scheduleWindowedPreviewRecenterIfNeeded(
    double curTopDocLine,
    bool fromDrag,
    bool fromOverscroll) {
    if (!window_ || !editor_ || !preview_ || settingsPageVisible_ || settings_.viewMode == ViewMode::Editor) {
        return;
    }
    const size_t docLen = static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0));
    if (!shouldUseWindowedPreview(docLen)) return;
    const TabState* tab = activeTabPtr();
    if (!tab) return;
    const int totalLines = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
    const double safeLine = std::clamp(std::isfinite(curTopDocLine) ? curTopDocLine : 0.0,
        0.0, static_cast<double>(std::max(0, totalLines - 1)));
    // Prevent re-triggering pixel-edge slides on the exact anchor we just centered on.
    if (previewWindowActive_ && previewWindowTabId_ == tab->id &&
        !fromDrag && !fromOverscroll &&
        previewWindowLastAnchoredLine_ >= 0.0 &&
        std::abs(safeLine - previewWindowLastAnchoredLine_) < 4.0) {
        return;
    }
    const bool needsSlide = fromOverscroll || activePreviewWindowNeedsRecenter(safeLine, !fromDrag);
    if (!needsSlide) return;

    if (fromDrag) {
        previewWindowHasInFlightDragTarget_ = true;
        previewWindowInFlightDragTargetLine_ = safeLine;
    }

    WindowedSlideRequest req{};
    req.anchorLine = safeLine;
    req.fromDrag = fromDrag;
    req.fromOverscroll = fromOverscroll;
    req.outOfBounds = !previewWindowActive_ || fromDrag || fromOverscroll ||
        safeLine < static_cast<double>(previewWindowStartLine_) ||
        safeLine >= static_cast<double>(previewWindowEndLine_);

    const double nowMs = qpcNowMs();
    const WindowedSlideDecision dec = previewSlideScheduler_.request(req, nowMs);
    if (dec.action == WindowedSlideAction::DispatchNow) {
        KillTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE);
        WindowedSlideRequest dispatchReq{};
        if (previewSlideScheduler_.consumePendingForDispatch(nowMs, dispatchReq)) {
            enqueueWindowedPreviewParse(
                tab->id, dispatchReq.anchorLine, dispatchReq.fromDrag, dispatchReq.fromOverscroll, false);
        }
    } else if (dec.action == WindowedSlideAction::ArmTimer) {
        SetTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE, std::max<UINT>(10u, dec.timerDelayMs), nullptr);
    }
}

void Application::enqueueAsyncPreviewParse(uint64_t tabId, std::string_view mdView, uint64_t mdHash) {
    if (!window_ || shutdownRequested_.load(std::memory_order_acquire)) return;
    previewSlideScheduler_.reset();
    const uint64_t gen = previewParseGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    PreviewParseJob job{};
    job.gen = gen;
    job.tabId = tabId;
    job.len = mdView.size();
    job.hash = mdHash;
    job.englishUi = isEnglishUi();
    job.isWindowed = false;
    job.utf8.assign(mdView.data(), mdView.size());

    {
        std::lock_guard<std::mutex> lock(previewParseMutex_);
        ensurePreviewParseWorkerLocked(window_);
        pendingPreviewJob_ = std::move(job);
    }
    previewParseCv_.notify_one();
}

void Application::handleAsyncPreviewParsed() {
    std::optional<PreviewParseResult> res;
    {
        std::lock_guard<std::mutex> lock(previewParseMutex_);
        if (completedPreviewResult_) {
            res = std::move(completedPreviewResult_);
            completedPreviewResult_.reset();
        }
    }
    if (!res) return;
    const bool matchesActiveSlide = res->isWindowed && (res->slideSeq == previewWindowActiveSlideSeq_);
    if (windowClosing_ || !preview_ || settingsPageVisible_ || settings_.viewMode == ViewMode::Editor) {
        if (matchesActiveSlide) {
            previewSlideScheduler_.reset();
        }
        return;
    }
    TabState* tab = activeTabPtr();
    if (!tab || tab->id != res->tabId ||
        res->gen != previewParseGen_.load(std::memory_order_acquire) ||
        res->englishUi != isEnglishUi()) {
        if (matchesActiveSlide) {
            previewSlideScheduler_.reset();
        }
        return;
    }

    previewView_.setFonts(resolvedFonts_);
    previewView_.setFontSizePt(settings_.fontSizePt);

    if (res->isWindowed) {
        const bool hadSameTabWindow = previewWindowActive_ && previewWindowTabId_ == res->tabId;
        const double livePreviewGlobalLine = hadSameTabWindow ? previewCurrentGlobalDocLine() : res->anchorDocLine;
        const double remainingPreviewSmoothPx = previewView_.remainingSmoothScrollDeltaPx();

        previewWindowActive_ = true;
        previewWindowStartLine_ = res->windowStartLine;
        previewWindowEndLine_ = res->windowEndLine;
        previewWindowByteStart_ = res->windowByteStart;
        previewWindowByteEnd_ = res->windowByteEnd;
        previewWindowLastAnchoredLine_ = res->anchorDocLine;
        previewWindowTotalLines_ = std::max(1, res->windowTotalLines);
        previewWindowPrefixLines_ = std::max(0, res->windowPrefixLines);
        previewWindowTabId_ = res->tabId;
        previewWindowTruncTop_ = res->windowTruncTop;
        previewWindowTruncBot_ = res->windowTruncBot;
        previewWindowEnterState_ = res->windowEnterState;
        previewWindowHasInFlightDragTarget_ = false;

        LARGE_INTEGER rebuildT0{}, rebuildT1{}, rebuildFreq{};
        QueryPerformanceFrequency(&rebuildFreq);
        QueryPerformanceCounter(&rebuildT0);
        previewView_.setParsedMarkdown(res->sliceUtf8, std::move(res->parsed));
        QueryPerformanceCounter(&rebuildT1);
        if (rebuildFreq.QuadPart > 0) {
            lastPreviewRebuildMs_ = static_cast<double>(rebuildT1.QuadPart - rebuildT0.QuadPart) * 1000.0 /
                static_cast<double>(rebuildFreq.QuadPart);
        }

        auto positionPreviewAtGlobal = [&](double globalLine, bool preserveSmooth) {
            if (preserveSmooth && std::abs(remainingPreviewSmoothPx) > 1.0) {
                const bool prevSyncing = syncingScroll_;
                syncingScroll_ = true;
                const float targetY = previewScrollYForGlobalDocLine(globalLine);
                previewView_.continueSmoothScrollAt(targetY, remainingPreviewSmoothPx);
                syncingScroll_ = prevSyncing;
                if (!inVsyncStep_) {
                    vsyncClock_.requestOneShot();
                }
            } else {
                scrollPreviewToGlobalDocLine(globalLine, false);
            }
        };

        auto syncEditorSilentlyToLine = [&](double targetLine) {
            if (!editor_) return;
            const bool prevSyncing = syncingScroll_;
            syncingScroll_ = true;
            const int beforePx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
            const int targetPx = editorScrollPxForDocLine(targetLine);
            if (targetPx != beforePx) {
                sciSend(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(targetPx), 0);
                const int actualPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
                lastProgrammaticEditorScrollPx_ = (actualPx != beforePx) ? actualPx : -1;
            } else {
                lastProgrammaticEditorScrollPx_ = -1;
            }
            syncingScroll_ = prevSyncing;
        };

        if (settings_.syncScroll && settings_.viewMode != ViewMode::Preview) {
            const bool previewLeading = (scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Preview));
            if (previewLeading) {
                const double targetGlobal = (res->anchorFromDrag || res->anchorFromOverscroll || !hadSameTabWindow)
                    ? res->anchorDocLine
                    : livePreviewGlobalLine;
                positionPreviewAtGlobal(targetGlobal, !res->anchorFromDrag);
                syncEditorSilentlyToLine(targetGlobal);
            } else {
                syncPreviewToEditor(false);
            }
        } else {
            const double targetGlobal = (res->anchorFromDrag || res->anchorFromOverscroll || !hadSameTabWindow)
                ? res->anchorDocLine
                : livePreviewGlobalLine;
            positionPreviewAtGlobal(targetGlobal, !res->anchorFromDrag);
            if (settings_.viewMode == ViewMode::Preview && settings_.syncScroll) {
                syncEditorSilentlyToLine(targetGlobal);
            }
        }
        updateWorkspaceScrollbars(false);

        if (matchesActiveSlide) {
            const double nowMs = qpcNowMs();
            bool stillNeeds = false;
            double followUpAnchor = 0.0;
            bool followUpFromDrag = false;
            bool followUpFromOverscroll = false;
            if (previewSlideScheduler_.hasPending()) {
                const WindowedSlideRequest& pend = previewSlideScheduler_.pendingRequest();
                followUpAnchor = pend.anchorLine;
                followUpFromDrag = pend.fromDrag;
                followUpFromOverscroll = pend.fromOverscroll;
                if (!followUpFromDrag && !followUpFromOverscroll && settings_.syncScroll &&
                    settings_.viewMode != ViewMode::Preview &&
                    scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Editor)) {
                    followUpAnchor = editorTopDocLine();
                }
                stillNeeds = (std::abs(followUpAnchor - res->anchorDocLine) >= 2.0 || followUpFromOverscroll) &&
                    activePreviewWindowNeedsRecenter(followUpAnchor, !followUpFromDrag);
            }
            const WindowedSlideDecision followUp = previewSlideScheduler_.onParseCompleted(nowMs, stillNeeds);
            if (followUp.action == WindowedSlideAction::DispatchNow) {
                KillTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE);
                WindowedSlideRequest nextReq{};
                if (previewSlideScheduler_.consumePendingForDispatch(nowMs, nextReq)) {
                    double anchor = nextReq.anchorLine;
                    if (!nextReq.fromDrag && !nextReq.fromOverscroll && settings_.syncScroll &&
                        settings_.viewMode != ViewMode::Preview &&
                        scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Editor)) {
                        anchor = editorTopDocLine();
                    }
                    enqueueWindowedPreviewParse(tab->id, anchor, nextReq.fromDrag, nextReq.fromOverscroll, false);
                }
            } else if (followUp.action == WindowedSlideAction::ArmTimer) {
                SetTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE, std::max<UINT>(10u, followUp.timerDelayMs), nullptr);
            } else if (settings_.syncScroll && settings_.viewMode != ViewMode::Preview &&
                       scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Editor)) {
                // If editor moved further while the slice was parsing without queueing a pending slot, catch up now.
                const double liveEdLine = editorTopDocLine();
                if (std::abs(liveEdLine - res->anchorDocLine) >= 4.0 &&
                    activePreviewWindowNeedsRecenter(liveEdLine, true)) {
                    scheduleWindowedPreviewRecenterIfNeeded(liveEdLine, false, false);
                }
            }
        }
        return;
    }

    resetLargeDocPreviewWindow();

    std::string_view mdView = activeEditorView();
    if (mdView.empty() && editor_ && sciSend(SCI_GETTEXTLENGTH, 0, 0) > 0) {
        readEditor();
        mdView = tab->document.utf8;
    }
    if (mdView.size() != res->len || hashMarkdownUtf8(mdView) != res->hash) {
        return;
    }

    LARGE_INTEGER rebuildT0{}, rebuildT1{}, rebuildFreq{};
    QueryPerformanceFrequency(&rebuildFreq);
    QueryPerformanceCounter(&rebuildT0);
    previewView_.setParsedMarkdown(mdView, std::move(res->parsed));
    if (tab->sciDoc != 0 && !tab->document.utf8.empty()) {
        std::string().swap(tab->document.utf8);
    }
    QueryPerformanceCounter(&rebuildT1);
    if (rebuildFreq.QuadPart > 0) {
        lastPreviewRebuildMs_ = static_cast<double>(rebuildT1.QuadPart - rebuildT0.QuadPart) * 1000.0 /
            static_cast<double>(rebuildFreq.QuadPart);
    }
    if (settings_.syncScroll) {
        syncPreviewToEditor(false);
    } else if (pendingRestorePreviewTabId_ == tab->id) {
        previewView_.setScrollRatio(tab->previewScrollRatio, false);
    }
    pendingRestorePreviewTabId_ = 0;
    updateWorkspaceScrollbars(false);
}

void Application::stopPreviewParseWorker() {
    previewSlideScheduler_.resetAll();
    previewParseGen_.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(previewParseMutex_);
        previewParseStopping_ = true;
        pendingPreviewJob_.reset();
        completedPreviewResult_.reset();
    }
    previewParseCv_.notify_all();
    if (previewParseThread_.joinable()) {
        previewParseThread_.join();
    }
}

// Perf: Scale typing-to-preview debounce from both document byte size and last measured
// Markdown rebuild duration to keep typing latency smooth from small notes up to 100 MiB+ files.
void Application::schedulePreviewRefresh() {
    previewPendingSync_ = true;
    if (!window_ || !preview_) return;
    if (settingsPageVisible_ || settings_.viewMode == ViewMode::Editor) {
        KillTimer(window_, TIMER_PREVIEW_DEBOUNCE);
        return;
    }
    const TabState* tab = activeTabPtr();
    const size_t bytes = editor_
        ? static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0))
        : (tab ? tab->document.utf8.size() : 0);
    const UINT delayMs = computePreviewDebounceMs(bytes, lastPreviewRebuildMs_, shouldUseWindowedPreview(bytes));
    SetTimer(window_, TIMER_PREVIEW_DEBOUNCE, delayMs, nullptr);
}

void Application::flushPendingPreview() {
    if (!previewPendingSync_) return;
    if (settingsPageVisible_ || settings_.viewMode == ViewMode::Editor) return;
    refreshPreview();
}

std::wstring Application::displayFileName() const {
    return tabDisplayName(activeTab_);
}

void Application::updateTitle() {
    const auto title = (isActiveDirty() ? std::wstring(L"\u2022 ") : std::wstring()) + displayFileName() + L" \u00B7 Edit Markdown";
    SetWindowTextW(window_, title.c_str());
}

void Application::updateMetrics() {
    if (!editor_) return;
    lineCount_ = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
}

void Application::showToast(std::wstring_view message, UINT durationMs) {
    if (!window_) return;
    ensureToastWindow();
    if (!toast_) return;
    toastMessage_ = std::wstring(message);
    toastVisible_ = true;
    repositionToast();
    ShowWindow(toast_, SW_SHOWNOACTIVATE);
    InvalidateRect(toast_, nullptr, FALSE);
    UpdateWindow(toast_);
    KillTimer(window_, TIMER_TOAST);
    SetTimer(window_, TIMER_TOAST, std::max<UINT>(800, durationMs), nullptr);
}

void Application::hideToast() {
    toastVisible_ = false;
    KillTimer(window_, TIMER_TOAST);
    if (toast_) ShowWindow(toast_, SW_HIDE);
}

// ----------------------------------------------------------------------------
// [SECTION:CONTROL_SPRING_ANIMATIONS_AND_FONT_PREVIEW] Segmented/switch springs and D2D font live preview
// ----------------------------------------------------------------------------

void Application::startNavAnimation(double targetPos) {
    navAnimTarget_ = std::clamp(targetPos, 0.0, 1.0);
    if (!window_ || !IsWindowVisible(window_) || IsIconic(window_) || !isRailVisuallyExpanded()) {
        stopNavAnimation();
        navAnimPos_ = navAnimTarget_;
        return;
    }
    if (std::abs(navAnimTarget_ - navAnimPos_) < 0.002 && std::abs(navAnimVel_) < 0.01) {
        stopNavAnimation();
        navAnimPos_ = navAnimTarget_;
        return;
    }
    if (!navAnimActive_) {
        navAnimActive_ = true;
        navAnimLastQpc_ = qpcNow();
        ensureRailAnimTimer();
    }
}

void Application::stopNavAnimation() {
    if (navAnimActive_) {
        navAnimActive_ = false;
        if (!railExpandAnimActive_) {
            vsyncClock_.clearActive(kVsyncRailAnim);
        }
    }
    navAnimVel_ = 0.0;
}

void Application::stepNavAnimation() {
    stepRailAnimations();
}

void Application::startViewAnimation(double targetPos) {
    viewAnimTarget_ = std::clamp(targetPos, 0.0, 2.0);
    if (!window_ || !IsWindowVisible(window_)) {
        stopViewAnimation();
        viewAnimPos_ = viewAnimTarget_;
        return;
    }
    if (std::abs(viewAnimTarget_ - viewAnimPos_) < 0.002 && std::abs(viewAnimVel_) < 0.01) {
        stopViewAnimation();
        viewAnimPos_ = viewAnimTarget_;
        return;
    }
    if (!viewAnimActive_) {
        viewAnimActive_ = true;
        viewAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncViewAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopViewAnimation() {
    if (viewAnimActive_) {
        viewAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncViewAnim);
    }
    viewAnimVel_ = 0.0;
}

void Application::stepViewAnimation() {
    if (!viewAnimActive_ || !window_) {
        stopViewAnimation();
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(viewAnimLastQpc_, now), 0.001, 0.033);
    viewAnimLastQpc_ = now;

    if (stepSpringScalar(viewAnimPos_, viewAnimVel_, viewAnimTarget_, dt, 420.0, 39.0, 0.002, 0.01)) {
        stopViewAnimation();
    }

    if (tabDropdownWindowShown_) {
        tabDropdownContentDirty_ = true;
        if (!inVsyncStep_) {
            renderTabDropdownFrame();
        }
    }
}

void Application::stepSegmentedSpring(
    bool& active,
    double& pos,
    double& vel,
    double target,
    LONGLONG& lastQpc,
    int& fromIndex,
    int settledIndex,
    uint32_t vsyncMask,
    const RECT& segRect,
    bool subPageActive) {
    if (!active || !settingsPage_) {
        if (active) {
            active = false;
            vsyncClock_.clearActive(vsyncMask);
        }
        vel = 0.0;
        return;
    }
    if (!IsWindowVisible(settingsPage_) || !subPageActive) {
        pos = target;
        fromIndex = settledIndex;
        active = false;
        vsyncClock_.clearActive(vsyncMask);
        vel = 0.0;
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(lastQpc, now), 0.001, 0.033);
    lastQpc = now;

    if (stepSpringScalar(pos, vel, target, dt, 420.0, 39.0, 0.002, 0.01)) {
        fromIndex = settledIndex;
        active = false;
        vsyncClock_.clearActive(vsyncMask);
    }

    if (segRect.right > segRect.left) {
        invalidateSettingsContentRect(segRect);
        if (!inVsyncStep_) UpdateWindow(settingsPage_);
    }
}

void Application::startThemeAnimation(int fromIndex, int targetIndex) {
    themeAnimFromIndex_ = std::clamp(fromIndex, 0, 2);
    themeAnimTarget_ = std::clamp(static_cast<double>(targetIndex), 0.0, 2.0);
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        stopThemeAnimation();
        themeAnimPos_ = themeAnimTarget_;
        themeAnimFromIndex_ = targetIndex;
        return;
    }
    if (std::abs(themeAnimTarget_ - themeAnimPos_) < 0.002 && std::abs(themeAnimVel_) < 0.01) {
        stopThemeAnimation();
        themeAnimPos_ = themeAnimTarget_;
        themeAnimFromIndex_ = targetIndex;
        return;
    }
    if (!themeAnimActive_) {
        themeAnimActive_ = true;
        themeAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncThemeAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopThemeAnimation() {
    if (themeAnimActive_) {
        themeAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncThemeAnim);
    }
    themeAnimVel_ = 0.0;
}

void Application::stepThemeAnimation() {
    stepSegmentedSpring(themeAnimActive_, themeAnimPos_, themeAnimVel_, themeAnimTarget_,
        themeAnimLastQpc_, themeAnimFromIndex_, static_cast<int>(settings_.themeMode),
        kVsyncThemeAnim, settingsThemeSegRect_, settingsSubPage_ == SettingsSubPage::Root);
}

void Application::startBackdropAnimation(int fromIndex, int targetIndex) {
    backdropAnimFromIndex_ = std::clamp(fromIndex, 0, 2);
    backdropAnimTarget_ = std::clamp(static_cast<double>(targetIndex), 0.0, 2.0);
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root || !backdropSupported_) {
        stopBackdropAnimation();
        backdropAnimPos_ = backdropAnimTarget_;
        backdropAnimFromIndex_ = std::clamp(targetIndex, 0, 2);
        return;
    }
    if (std::abs(backdropAnimTarget_ - backdropAnimPos_) < 0.002 && std::abs(backdropAnimVel_) < 0.01) {
        stopBackdropAnimation();
        backdropAnimPos_ = backdropAnimTarget_;
        backdropAnimFromIndex_ = std::clamp(targetIndex, 0, 2);
        return;
    }
    if (!backdropAnimActive_) {
        backdropAnimActive_ = true;
        backdropAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncBackdropAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopBackdropAnimation() {
    if (backdropAnimActive_) {
        backdropAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncBackdropAnim);
    }
    backdropAnimVel_ = 0.0;
}

void Application::stepBackdropAnimation() {
    stepSegmentedSpring(backdropAnimActive_, backdropAnimPos_, backdropAnimVel_, backdropAnimTarget_,
        backdropAnimLastQpc_, backdropAnimFromIndex_, static_cast<int>(settings_.backdropMaterial),
        kVsyncBackdropAnim, settingsBackdropSegRect_, settingsSubPage_ == SettingsSubPage::Root && backdropSupported_);
}

void Application::startLangAnimation(int fromIndex, int targetIndex) {
    langAnimFromIndex_ = std::clamp(fromIndex, 0, 2);
    langAnimTarget_ = std::clamp(static_cast<double>(targetIndex), 0.0, 2.0);
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        stopLangAnimation();
        langAnimPos_ = langAnimTarget_;
        langAnimFromIndex_ = targetIndex;
        return;
    }
    if (std::abs(langAnimTarget_ - langAnimPos_) < 0.002 && std::abs(langAnimVel_) < 0.01) {
        stopLangAnimation();
        langAnimPos_ = langAnimTarget_;
        langAnimFromIndex_ = targetIndex;
        return;
    }
    if (!langAnimActive_) {
        langAnimActive_ = true;
        langAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncLangAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopLangAnimation() {
    if (langAnimActive_) {
        langAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncLangAnim);
    }
    langAnimVel_ = 0.0;
}

void Application::stepLangAnimation() {
    stepSegmentedSpring(langAnimActive_, langAnimPos_, langAnimVel_, langAnimTarget_,
        langAnimLastQpc_, langAnimFromIndex_, static_cast<int>(settings_.languageMode),
        kVsyncLangAnim, settingsLangSegRect_, settingsSubPage_ == SettingsSubPage::Root);
}

void Application::startPreviewPosAnimation(int fromIndex, int targetIndex) {
    previewPosAnimFromIndex_ = std::clamp(fromIndex, 0, 1);
    previewPosAnimTarget_ = std::clamp(static_cast<double>(targetIndex), 0.0, 1.0);
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        stopPreviewPosAnimation();
        previewPosAnimPos_ = previewPosAnimTarget_;
        previewPosAnimFromIndex_ = std::clamp(targetIndex, 0, 1);
        return;
    }
    if (std::abs(previewPosAnimTarget_ - previewPosAnimPos_) < 0.002 && std::abs(previewPosAnimVel_) < 0.01) {
        stopPreviewPosAnimation();
        previewPosAnimPos_ = previewPosAnimTarget_;
        previewPosAnimFromIndex_ = std::clamp(targetIndex, 0, 1);
        return;
    }
    if (!previewPosAnimActive_) {
        previewPosAnimActive_ = true;
        previewPosAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncPreviewPosAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopPreviewPosAnimation() {
    if (previewPosAnimActive_) {
        previewPosAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncPreviewPosAnim);
    }
    previewPosAnimVel_ = 0.0;
}

void Application::stepPreviewPosAnimation() {
    stepSegmentedSpring(previewPosAnimActive_, previewPosAnimPos_, previewPosAnimVel_, previewPosAnimTarget_,
        previewPosAnimLastQpc_, previewPosAnimFromIndex_, static_cast<int>(settings_.previewPosition),
        kVsyncPreviewPosAnim, settingsPreviewPosSegRect_, settingsSubPage_ == SettingsSubPage::Root);
}

void Application::startRailPosAnimation(int fromIndex, int targetIndex) {
    railPosAnimFromIndex_ = std::clamp(fromIndex, 0, 2);
    railPosAnimTarget_ = std::clamp(static_cast<double>(targetIndex), 0.0, 2.0);
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        stopRailPosAnimation();
        railPosAnimPos_ = railPosAnimTarget_;
        railPosAnimFromIndex_ = std::clamp(targetIndex, 0, 2);
        return;
    }
    if (std::abs(railPosAnimTarget_ - railPosAnimPos_) < 0.002 && std::abs(railPosAnimVel_) < 0.01) {
        stopRailPosAnimation();
        railPosAnimPos_ = railPosAnimTarget_;
        railPosAnimFromIndex_ = std::clamp(targetIndex, 0, 2);
        return;
    }
    if (!railPosAnimActive_) {
        railPosAnimActive_ = true;
        railPosAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncRailPosAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopRailPosAnimation() {
    if (railPosAnimActive_) {
        railPosAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncRailPosAnim);
    }
    railPosAnimVel_ = 0.0;
}

void Application::stepRailPosAnimation() {
    stepSegmentedSpring(railPosAnimActive_, railPosAnimPos_, railPosAnimVel_, railPosAnimTarget_,
        railPosAnimLastQpc_, railPosAnimFromIndex_, static_cast<int>(settings_.railPosition),
        kVsyncRailPosAnim, settingsRailPosSegRect_, settingsSubPage_ == SettingsSubPage::Root);
}

int Application::activeHotkeyFilterIndex() const {
    for (size_t i = 0; i < hotkeyFilterChips_.size(); ++i) {
        if (hotkeyFilterChips_[i].filter == hotkeyFilter_) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

void Application::startHkFilterAnimation(int fromIndex, int targetIndex) {
    const int maxIdx = std::max(0, static_cast<int>(hotkeyFilterChips_.size()) - 1);
    hkFilterAnimFromIndex_ = std::clamp(fromIndex, 0, maxIdx);
    hkFilterAnimTarget_ = std::clamp(static_cast<double>(targetIndex), 0.0, static_cast<double>(maxIdx));
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Hotkeys) {
        stopHkFilterAnimation();
        hkFilterAnimPos_ = hkFilterAnimTarget_;
        hkFilterAnimFromIndex_ = std::clamp(targetIndex, 0, maxIdx);
        return;
    }
    if (std::abs(hkFilterAnimTarget_ - hkFilterAnimPos_) < 0.002 && std::abs(hkFilterAnimVel_) < 0.01) {
        stopHkFilterAnimation();
        hkFilterAnimPos_ = hkFilterAnimTarget_;
        hkFilterAnimFromIndex_ = std::clamp(targetIndex, 0, maxIdx);
        return;
    }
    if (!hkFilterAnimActive_) {
        hkFilterAnimActive_ = true;
        hkFilterAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncHkFilterAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopHkFilterAnimation() {
    if (hkFilterAnimActive_) {
        hkFilterAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncHkFilterAnim);
    }
    hkFilterAnimVel_ = 0.0;
}

void Application::stepHkFilterAnimation() {
    stepSegmentedSpring(hkFilterAnimActive_, hkFilterAnimPos_, hkFilterAnimVel_, hkFilterAnimTarget_,
        hkFilterAnimLastQpc_, hkFilterAnimFromIndex_, activeHotkeyFilterIndex(),
        kVsyncHkFilterAnim, settingsHkFilterSegRect_, settingsSubPage_ == SettingsSubPage::Hotkeys);
}

void Application::startFontCatAnimation(int fromIndex, int targetIndex) {
    const int maxIdx = static_cast<int>(kFontCategoryCount) - 1;
    fontCatAnimFromIndex_ = std::clamp(fromIndex, 0, maxIdx);
    fontCatAnimTarget_ = std::clamp(static_cast<double>(targetIndex), 0.0, static_cast<double>(maxIdx));
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Fonts) {
        stopFontCatAnimation();
        fontCatAnimPos_ = fontCatAnimTarget_;
        fontCatAnimFromIndex_ = std::clamp(targetIndex, 0, maxIdx);
        return;
    }
    if (std::abs(fontCatAnimTarget_ - fontCatAnimPos_) < 0.002 && std::abs(fontCatAnimVel_) < 0.01) {
        stopFontCatAnimation();
        fontCatAnimPos_ = fontCatAnimTarget_;
        fontCatAnimFromIndex_ = std::clamp(targetIndex, 0, maxIdx);
        return;
    }
    if (!fontCatAnimActive_) {
        fontCatAnimActive_ = true;
        fontCatAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncFontCatAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopFontCatAnimation() {
    if (fontCatAnimActive_) {
        fontCatAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncFontCatAnim);
    }
    fontCatAnimVel_ = 0.0;
}

void Application::stepFontCatAnimation() {
    stepSegmentedSpring(fontCatAnimActive_, fontCatAnimPos_, fontCatAnimVel_, fontCatAnimTarget_,
        fontCatAnimLastQpc_, fontCatAnimFromIndex_, static_cast<int>(fontCategory_),
        kVsyncFontCatAnim, settingsFontCatSegRect_, settingsSubPage_ == SettingsSubPage::Fonts);
}

std::wstring Application::activeFontSchemeLabel() const {
    return settings_.fonts.isAllDefault()
        ? tr(L"\u7CFB\u7EDF\u9ED8\u8BA4", L"System Default")
        : tr(L"\u81EA\u5B9A\u4E49", L"Custom");
}

void Application::applyFontSettings(std::wstring_view toastMsg) {
    ++fontVerifyGen_;
    saveSettings(settings_);
    updateResolvedFonts();
    if (window_) {
        createFonts(px::windowDpi(window_));
        for (auto& tab : tabs_) tab.cachedDpi = 0;
    tabLabelsDirty_ = true;
    }
    if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
    // Win32: GDI Scintilla technology supports only a single font face per style; keep
    // hardware DirectWrite1 synced when fonts change so mixed-script fallback stays active.
    if (editor_) {
        syncEditorTechnology();
        applyEditorTheme();
        restyleEditor();
    }
    if (preview_) {
        previewView_.setFonts(resolvedFonts_);
    }
    if (window_) {
        layout();
    }
    if (settingsPage_) {
        RECT sc{};
        GetClientRect(settingsPage_, &sc);
        layoutSettings(sc);
        const int maxScroll = settingsMaxScroll();
        if (settingsScrollY_ > maxScroll) {
            settingsScrollY_ = maxScroll;
            layoutSettings(sc);
        }
    }
    if (window_) {
        RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
    if (!toastMsg.empty()) {
        showToast(toastMsg);
    }
}

void Application::paintFontLivePreview(HDC dc, const RECT& bounds, int dpi) {
    if (!fontPreviewSurface_) {
        fontPreviewSurface_ = std::make_unique<FontPreviewSurface>();
    }
    fontPreviewSurface_->paint(dc, bounds, dpi, palette_, resolvedFonts_, settings_.fontSizePt, isEnglishUi());
}

bool Application::captureSettingsTransitionSnapshots(const RECT& client,
    SettingsSubPage subPage, int rootScrollY, int subScrollY) {
    if (!settingsPage_ || client.right <= 0 || client.bottom <= 0 || subPage == SettingsSubPage::Root) return false;
    HDC refDc = GetDC(settingsPage_);
    if (!refDc) return false;

    const SettingsSubPage savedPage = settingsSubPage_;
    const int savedScroll = settingsScrollY_;
    const int savedHover = settingsHoverId_;
    const int savedPress = settingsPressId_;

    settingsHoverId_ = 0;
    settingsPressId_ = 0;

    settingsSubPage_ = SettingsSubPage::Root;
    settingsScrollY_ = std::max(0, rootScrollY);
    layoutSettings(client);
    const int clampedRoot = std::clamp(settingsScrollY_, 0, settingsMaxScroll());
    if (clampedRoot != settingsScrollY_) {
        settingsScrollY_ = clampedRoot;
        layoutSettings(client);
    }
    const bool canStealRootBuf = (savedPage == SettingsSubPage::Root) &&
        settingsBufClean_ && settingsBuffer_.hasContent() &&
        settingsBufW_ == client.right && settingsBufH_ == client.bottom &&
        savedScroll == clampedRoot && savedHover == 0 && savedPress == 0 &&
        !GetUpdateRect(settingsPage_, nullptr, FALSE);
    if (canStealRootBuf) {
        std::swap(settingsRootSnap_, settingsBuffer_);
        settingsBufClean_ = false;
        settingsBufContentValid_ = false;
    } else {
        HDC rdc = settingsRootSnap_.beginOffscreen(refDc, client.right, client.bottom, client, acrylicBackdrop_);
        if (rdc) {
            paintSettings(rdc, client);
            settingsRootSnap_.finish();
        } else {
            settingsRootSnap_.reset();
        }
    }

    settingsSubPage_ = subPage;
    settingsScrollY_ = std::max(0, subScrollY);
    layoutSettings(client);
    const int clampedSub = std::clamp(settingsScrollY_, 0, settingsMaxScroll());
    if (clampedSub != settingsScrollY_) {
        settingsScrollY_ = clampedSub;
        layoutSettings(client);
    }
    HDC sdc = settingsSubSnap_.beginOffscreen(refDc, client.right, client.bottom, client, acrylicBackdrop_);
    if (sdc) {
        paintSettings(sdc, client);
        settingsSubSnap_.finish();
    } else {
        settingsSubSnap_.reset();
    }

    ReleaseDC(settingsPage_, refDc);

    settingsSnapW_ = client.right;
    settingsSnapH_ = client.bottom;

    settingsSubPage_ = savedPage;
    settingsScrollY_ = savedScroll;
    settingsHoverId_ = savedHover;
    settingsPressId_ = savedPress;
    const bool ready = settingsRootSnap_.hasContent() && settingsSubSnap_.hasContent();
    if (!ready) {
        settingsRootSnap_.reset();
        settingsSubSnap_.reset();
    }
    return ready;
}

void Application::startSubPageAnimation(double targetPos) {
    subPageAnimTarget_ = std::clamp(targetPos, 0.0, 1.0);
    if (!settingsPage_ || !IsWindowVisible(settingsPage_)) {
        stopSubPageAnimation(true);
        return;
    }
    if (std::abs(subPageAnimTarget_ - subPageAnimPos_) < 0.002 && std::abs(subPageAnimVel_) < 0.01) {
        stopSubPageAnimation(true);
        return;
    }
    if (!subPageAnimActive_) {
        subPageAnimActive_ = true;
        subPageAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncSubPageAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopSubPageAnimation(bool snapToTarget) {
    if (subPageAnimActive_) {
        subPageAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncSubPageAnim);
    }
    if (snapToTarget) {
        subPageAnimPos_ = subPageAnimTarget_;
    }
    subPageAnimVel_ = 0.0;
    settingsRootSnap_.reset();
    settingsSubSnap_.reset();
    settingsSnapW_ = 0;
    settingsSnapH_ = 0;
    if (settingsSubPage_ != SettingsSubPage::Fonts) {
        fontPreviewSurface_.reset();
    }
}

void Application::stepSubPageAnimation() {
    if (!subPageAnimActive_ || !settingsPage_) {
        stopSubPageAnimation(true);
        return;
    }
    if (!IsWindowVisible(settingsPage_)) {
        stopSubPageAnimation(true);
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(subPageAnimLastQpc_, now), 0.001, 0.033);
    subPageAnimLastQpc_ = now;

    constexpr double kStiffness = 380.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (subPageAnimTarget_ - subPageAnimPos_) * kStiffness - subPageAnimVel_ * kDamping;
        subPageAnimVel_ += force * subDt;
        subPageAnimPos_ += subPageAnimVel_ * subDt;
    }

    if (std::abs(subPageAnimTarget_ - subPageAnimPos_) < 0.002 && std::abs(subPageAnimVel_) < 0.01) {
        stopSubPageAnimation(true);
    }

    InvalidateRect(settingsPage_, nullptr, FALSE);
    if (!inVsyncStep_) UpdateWindow(settingsPage_);
}

float Application::switchStretchFactor(const SwitchAnimState& anim) {
    const float p = std::clamp(static_cast<float>(anim.pressPos), 0.0f, 1.0f);
    const float v = std::clamp(static_cast<float>(std::abs(anim.vel)) / 7.2f, 0.0f, 1.0f) * 0.55f;
    return std::clamp(1.0f - (1.0f - p) * (1.0f - v), 0.0f, 1.0f);
}

void Application::ensureSwitchAnimTimer() {
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        return;
    }
    if (!switchAnimActive_) {
        switchAnimActive_ = true;
        switchAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncSwitchAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::startSwitchAnimation(SwitchAnimState& anim, bool targetChecked) {
    anim.target = targetChecked ? 1.0 : 0.0;
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        anim.pos = anim.target;
        anim.vel = 0.0;
        anim.pressTarget = 0.0;
        anim.pressPos = 0.0;
        anim.pressVel = 0.0;
        return;
    }
    if (std::abs(anim.target - anim.pos) < 0.0015 && std::abs(anim.vel) < 0.01 &&
        std::abs(anim.pressTarget - anim.pressPos) < 0.0015 && std::abs(anim.pressVel) < 0.01) {
        anim.pos = anim.target;
        anim.vel = 0.0;
        return;
    }
    if (switchAnimActive_) {
        switchAnimLastQpc_ = qpcNow();
    } else {
        ensureSwitchAnimTimer();
    }
}

void Application::setSwitchPressedState(int activePressId) {
    const double nextWrapPress = (activePressId == static_cast<int>(ID_WRAP_TOGGLE)) ? 1.0 : 0.0;
    const double nextSyncPress = (activePressId == static_cast<int>(ID_SYNC_TOGGLE)) ? 1.0 : 0.0;
    const double nextLineWidthPress = (activePressId == static_cast<int>(ID_LINE_WIDTH_TOGGLE)) ? 1.0 : 0.0;
    if (wrapSwitchAnim_.pressTarget == nextWrapPress &&
        syncSwitchAnim_.pressTarget == nextSyncPress &&
        lineWidthSwitchAnim_.pressTarget == nextLineWidthPress) {
        return;
    }
    wrapSwitchAnim_.pressTarget = nextWrapPress;
    syncSwitchAnim_.pressTarget = nextSyncPress;
    lineWidthSwitchAnim_.pressTarget = nextLineWidthPress;
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        wrapSwitchAnim_.pressPos = wrapSwitchAnim_.pressTarget;
        wrapSwitchAnim_.pressVel = 0.0;
        syncSwitchAnim_.pressPos = syncSwitchAnim_.pressTarget;
        syncSwitchAnim_.pressVel = 0.0;
        lineWidthSwitchAnim_.pressPos = lineWidthSwitchAnim_.pressTarget;
        lineWidthSwitchAnim_.pressVel = 0.0;
        return;
    }
    ensureSwitchAnimTimer();
}

void Application::stopSwitchAnimations(bool snapToTarget) {
    if (switchAnimActive_) {
        switchAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncSwitchAnim);
    }
    auto settle = [snapToTarget](SwitchAnimState& anim, bool checked) {
        anim.target = checked ? 1.0 : 0.0;
        if (snapToTarget) {
            anim.pos = anim.target;
        }
        anim.vel = 0.0;
        anim.pressTarget = 0.0;
        anim.pressPos = 0.0;
        anim.pressVel = 0.0;
    };
    settle(wrapSwitchAnim_, settings_.wordWrap);
    settle(syncSwitchAnim_, settings_.syncScroll);
    settle(lineWidthSwitchAnim_, settings_.limitLineWidth);
}

void Application::stepSwitchAnimations() {
    if (!switchAnimActive_ || !settingsPage_) {
        stopSwitchAnimations(true);
        return;
    }
    if (!IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        stopSwitchAnimations(true);
        return;
    }

    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(switchAnimLastQpc_, now), 0.001, 0.033);
    switchAnimLastQpc_ = now;

    static constexpr double kPosStiffness = 360.0;
    static constexpr double kPosDamping = 32.0;
    static constexpr double kPressStiffness = 440.0;
    static constexpr double kPressDamping = 42.0;

    auto stepOne = [dt](SwitchAnimState& anim, bool& stillRunning) -> bool {
        const bool posNeeds = std::abs(anim.target - anim.pos) >= 0.0015 || std::abs(anim.vel) >= 0.01;
        const bool pressNeeds = std::abs(anim.pressTarget - anim.pressPos) >= 0.0015 || std::abs(anim.pressVel) >= 0.01;
        if (!posNeeds && !pressNeeds) {
            const bool changed = (anim.pos != anim.target || anim.vel != 0.0 ||
                anim.pressPos != anim.pressTarget || anim.pressVel != 0.0);
            anim.pos = anim.target;
            anim.vel = 0.0;
            anim.pressPos = anim.pressTarget;
            anim.pressVel = 0.0;
            return changed;
        }

        constexpr int kSubSteps = 4;
        const double subDt = dt / static_cast<double>(kSubSteps);
        for (int s = 0; s < kSubSteps; ++s) {
            if (posNeeds) {
                const double fPos = (anim.target - anim.pos) * kPosStiffness - anim.vel * kPosDamping;
                anim.vel += fPos * subDt;
                anim.pos += anim.vel * subDt;
            }
            if (pressNeeds) {
                const double fPre = (anim.pressTarget - anim.pressPos) * kPressStiffness - anim.pressVel * kPressDamping;
                anim.pressVel += fPre * subDt;
                anim.pressPos += anim.pressVel * subDt;
            }
        }

        const bool posDone = !posNeeds || (std::abs(anim.target - anim.pos) < 0.0015 && std::abs(anim.vel) < 0.01);
        if (posDone) {
            anim.pos = anim.target;
            anim.vel = 0.0;
        }
        const bool pressDone = !pressNeeds || (std::abs(anim.pressTarget - anim.pressPos) < 0.0015 && std::abs(anim.pressVel) < 0.01);
        if (pressDone) {
            anim.pressPos = anim.pressTarget;
            anim.pressVel = 0.0;
        }
        if (!posDone || !pressDone) {
            stillRunning = true;
        }
        return true;
    };

    bool anyRunning = false;
    const bool wrapDirty = stepOne(wrapSwitchAnim_, anyRunning);
    const bool syncDirty = stepOne(syncSwitchAnim_, anyRunning);
    const bool lineWidthDirty = stepOne(lineWidthSwitchAnim_, anyRunning);

    if (!anyRunning) {
        switchAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncSwitchAnim);
    }

    bool invalidated = false;
    if (wrapDirty && settingsWrapSwitchRect_.right > settingsWrapSwitchRect_.left) {
        invalidateSettingsContentRect(settingsWrapSwitchRect_);
        invalidated = true;
    }
    if (syncDirty && settingsSyncSwitchRect_.right > settingsSyncSwitchRect_.left) {
        invalidateSettingsContentRect(settingsSyncSwitchRect_);
        invalidated = true;
    }
    if (lineWidthDirty && settingsLineWidthSwitchRect_.right > settingsLineWidthSwitchRect_.left) {
        invalidateSettingsContentRect(settingsLineWidthSwitchRect_);
        invalidated = true;
    }
    if (invalidated && !inVsyncStep_) {
        UpdateWindow(settingsPage_);
    }
}

// ----------------------------------------------------------------------------
// [SECTION:PAGE_TRANSITIONS_AND_NAVIGATION] Offscreen Edit/Settings page transitions and view modes
// ----------------------------------------------------------------------------

void Application::captureChildIntoDc(HWND child, HDC refDc, HDC targetDc, const RECT& childRect, COLORREF fallbackBg) {
    if (!child || !IsWindow(child) || !refDc || !targetDc) return;
    const int w = static_cast<int>(childRect.right - childRect.left);
    const int h = static_cast<int>(childRect.bottom - childRect.top);
    if (w <= 0 || h <= 0) return;

    const RECT fullRc{0, 0, w, h};
    HDC scratchDc = pageChildScratchBuf_.beginOffscreen(refDc, w, h, fullRc, false);
    if (!scratchDc) return;

    const COLORREF prevBk = SetBkColor(scratchDc, fallbackBg);
    ExtTextOutW(scratchDc, 0, 0, ETO_OPAQUE, &fullRc, nullptr, 0, nullptr);
    SetBkColor(scratchDc, prevBk);

    if (child == editor_) {
        const LONG_PTR style = GetWindowLongPtrW(child, GWL_STYLE);
        if ((style & (WS_HSCROLL | WS_VSCROLL | WS_BORDER)) != 0) {
            const int savedDc = SaveDC(scratchDc);
            SendMessageW(child, WM_PRINT, reinterpret_cast<WPARAM>(scratchDc), PRF_NONCLIENT);
            if (savedDc != 0) RestoreDC(scratchDc, savedDc);
        }
    }
    SendMessageW(child, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(scratchDc), PRF_CLIENT);

    pageChildScratchBuf_.finish();
    pageChildScratchBuf_.blitSubRectTo(targetDc, childRect.left, childRect.top, 0, 0, w, h);
}

bool Application::captureEditPageSnapshot(HDC refDc, const RECT& client, const RECT& pageRect) {
    if (!window_ || !refDc || client.right <= 0 || client.bottom <= 0) return false;
    if (pageRect.right <= pageRect.left || pageRect.bottom <= pageRect.top) return false;

    const int savedHover = hoveredId_;
    const int savedPress = pressedId_;
    const TabHit savedTabHover = hoveredTabHit_;
    const TabHit savedTabPress = pressedTabHit_;
    const bool savedSplitHover = splitHovered_;
    const bool savedDraggingSplit = draggingSplit_;
    const bool savedCapturing = capturingPageSnap_;
    hoveredId_ = 0;
    pressedId_ = 0;
    hoveredTabHit_ = {};
    pressedTabHit_ = {};
    splitHovered_ = false;
    draggingSplit_ = false;
    capturingPageSnap_ = true;

    const int dpi = px::windowDpi(window_);
    const int pageW = static_cast<int>(pageRect.right - pageRect.left);
    const int pageH = static_cast<int>(pageRect.bottom - pageRect.top);
    HDC edc = pageEditSnap_.beginOffscreen(refDc, pageW, pageH, pageRect, true, nullptr, pageRect.left, pageRect.top);
    if (!edc) {
        pageChildScratchBuf_.reset();
        hoveredId_ = savedHover;
        pressedId_ = savedPress;
        hoveredTabHit_ = savedTabHover;
        pressedTabHit_ = savedTabPress;
        splitHovered_ = savedSplitHover;
        draggingSplit_ = savedDraggingSplit;
        capturingPageSnap_ = savedCapturing;
        pageEditSnapValid_ = false;
        return false;
    }

    px::clearTransparent(edc, pageRect);

    paintWorkspaceCards(edc, dpi, pageRect);

    auto capturePane = [&](HWND child, bool isPreview) {
        if (!child || !IsWindow(child)) return;
        RECT cr{};
        if (!GetWindowRect(child, &cr)) return;
        MapWindowPoints(HWND_DESKTOP, window_, reinterpret_cast<POINT*>(&cr), 2);
        const int cw = static_cast<int>(cr.right - cr.left);
        const int ch = static_cast<int>(cr.bottom - cr.top);
        if (cw <= 0 || ch <= 0) return;
        if (!(isPreview && previewView_.blitBackbuffer(edc, cr.left, cr.top, 0, 0, cw, ch))) {
            captureChildIntoDc(child, refDc, edc, cr, palette_.cardBg);
        }
        pageEditSnap_.makeRectOpaque(cr);
    };

    if (settings_.viewMode != ViewMode::Preview) {
        capturePane(editor_, false);
    }
    if (settings_.viewMode != ViewMode::Editor) {
        capturePane(preview_, true);
    }

    paintTopTabStrip(edc, dpi);
    pageEditSnap_.finish();
    pageChildScratchBuf_.reset();

    hoveredId_ = savedHover;
    pressedId_ = savedPress;
    hoveredTabHit_ = savedTabHover;
    pressedTabHit_ = savedTabPress;
    splitHovered_ = savedSplitHover;
    draggingSplit_ = savedDraggingSplit;
    capturingPageSnap_ = savedCapturing;
    pageEditSnapValid_ = pageEditSnap_.hasContent();
    return pageEditSnapValid_;
}

bool Application::captureSettingsPageSnapshot(HDC refDc, const RECT& settingsRect, bool reuseExistingBuffer) {
    ensureSettingsPageWindow();
    if (!settingsPage_ || !refDc) return false;
    const int sw = static_cast<int>(settingsRect.right - settingsRect.left);
    const int sh = static_cast<int>(settingsRect.bottom - settingsRect.top);
    if (sw <= 0 || sh <= 0) return false;

    if (reuseExistingBuffer && settingsBufClean_ && settingsBuffer_.hasContent() &&
        settingsBufW_ == sw && settingsBufH_ == sh) {
        std::swap(pageSettingsSnap_, settingsBuffer_);
        settingsBufClean_ = false;
        settingsBufContentValid_ = false;
    } else {
        const RECT sc{0, 0, sw, sh};
        HDC sdc = pageSettingsSnap_.beginOffscreen(refDc, sw, sh, sc, acrylicBackdrop_);
        if (!sdc) {
            pageSettingsSnapValid_ = false;
            return false;
        }
        paintSettings(sdc, sc);
        pageSettingsSnap_.finish();
    }

    pageSettingsSnapX_ = settingsRect.left;
    pageSettingsSnapY_ = settingsRect.top;
    pageSettingsSnapW_ = sw;
    pageSettingsSnapH_ = sh;
    pageSettingsSnapValid_ = pageSettingsSnap_.hasContent();
    return pageSettingsSnapValid_;
}

bool Application::capturePageTransitionSnapshots(const RECT& client, bool toSettings) {
    if (!window_ || !settingsPage_ || client.right <= 0 || client.bottom <= 0) return false;
    const RECT pageRect{
        std::max(0, workLeft_ - 4),
        0,
        std::min(static_cast<int>(client.right), std::max(workRight_ + 4, static_cast<int>(tabBarLayout_.stripRect.right) + 4)),
        client.bottom
    };
    if (pageRect.right <= pageRect.left + 16 || pageRect.bottom <= pageRect.top + 16) return false;

    HDC refDc = GetDC(window_);
    if (!refDc) return false;

    const int settingsTop = topBarHeightPx(px::windowDpi(window_));
    const int settingsBottom = (settings_.railPosition == RailPosition::Bottom)
        ? std::min(static_cast<int>(client.bottom), bodyBottom_)
        : static_cast<int>(client.bottom);
    const RECT nextSettings{
        workLeft_,
        settingsTop,
        workLeft_ + std::max(100, workRight_ - workLeft_),
        settingsTop + std::max(100, settingsBottom - settingsTop)
    };

    bool editOk = false;
    bool settingsOk = false;

    if (toSettings) {
        flushPendingPreview();
        editOk = captureEditPageSnapshot(refDc, client, pageRect);
        if (editOk) {
            previewView_.releaseTransientBuffers(true, true);
        }

        settingsSubPage_ = SettingsSubPage::Root;
        settingsScrollY_ = 0;
        settingsRootScrollY_ = 0;
        settingsHoverId_ = 0;
        settingsPressId_ = 0;
        draggingSettingsScroll_ = false;
        settingsLayoutValid_ = false;

        if (settingsPage_ && IsWindow(settingsPage_) && !rectEqual(nextSettings, lastSettingsRect_)) {
            if (SetWindowPos(settingsPage_, nullptr, nextSettings.left, nextSettings.top,
                    nextSettings.right - nextSettings.left, nextSettings.bottom - nextSettings.top,
                    SWP_NOZORDER | SWP_NOACTIVATE)) {
                lastSettingsRect_ = nextSettings;
            }
        }
        RECT sc{};
        GetClientRect(settingsPage_, &sc);
        layoutSettings(sc);
        settingsOk = captureSettingsPageSnapshot(refDc, nextSettings);

        ReleaseDC(window_, refDc);

        if (!editOk || !settingsOk) {
            pageEditSnap_.reset();
            pageSettingsSnap_.reset();
            pageChildScratchBuf_.reset();
            pageEditSnapValid_ = false;
            pageSettingsSnapValid_ = false;
            return false;
        }

        settingsPageVisible_ = true;
        capturingPageSnap_ = true;
        deferChildHideForTransition_ = true;
        layout();
        deferChildHideForTransition_ = false;
        capturingPageSnap_ = false;

        pageSnapClientW_ = client.right;
        pageSnapClientH_ = client.bottom;
        pageSnapRect_ = pageRect;
        return true;
    }

    const bool canReuseSettingsBuf = settingsLayoutValid_ &&
        settingsHoverId_ == 0 && settingsPressId_ == 0 && !draggingSettingsScroll_ &&
        recordingAction_ == HotkeyAction::None &&
        !subPageAnimActive_ && !themeAnimActive_ && !backdropAnimActive_ && !langAnimActive_ && !previewPosAnimActive_ &&
        !railPosAnimActive_ && !hkFilterAnimActive_ && !fontCatAnimActive_ && !switchAnimActive_ &&
        !settingsSmoothActive_ &&
        !GetUpdateRect(settingsPage_, nullptr, FALSE);
    settingsHoverId_ = 0;
    settingsPressId_ = 0;
    draggingSettingsScroll_ = false;
    if (settingsPage_ && IsWindow(settingsPage_) && !rectEqual(nextSettings, lastSettingsRect_)) {
        settingsBufClean_ = false;
        if (SetWindowPos(settingsPage_, nullptr, nextSettings.left, nextSettings.top,
                nextSettings.right - nextSettings.left, nextSettings.bottom - nextSettings.top,
                SWP_NOZORDER | SWP_NOACTIVATE)) {
            lastSettingsRect_ = nextSettings;
        }
    }
    RECT sc{};
    GetClientRect(settingsPage_, &sc);
    if (!settingsLayoutValid_) {
        layoutSettings(sc);
    }
    settingsOk = captureSettingsPageSnapshot(refDc, nextSettings, canReuseSettingsBuf);

    settingsSubPage_ = SettingsSubPage::Root;
    settingsScrollY_ = 0;
    settingsRootScrollY_ = 0;
    settingsLayoutValid_ = false;
    settingsBufClean_ = false;
    settingsPageVisible_ = false;
    capturingPageSnap_ = true;
    deferChildHideForTransition_ = true;
    layout();
    deferChildHideForTransition_ = false;
    capturingPageSnap_ = false;
    if (!tabs_.empty()) {
        const int nextScroll = ensureTabVisibleScrollX(tabBarLayout_, activeTab_);
        if (nextScroll != tabScrollX_) {
            tabScrollX_ = nextScroll;
            layoutTabBar(false);
        }
    }
    if (settings_.viewMode != ViewMode::Editor) {
        refreshPreview();
    }

    if (settings_.viewMode != ViewMode::Preview) {
        setEditorHiddenCacheState(false);
    }
    editOk = captureEditPageSnapshot(refDc, client, pageRect);

    ReleaseDC(window_, refDc);

    if (!editOk || !settingsOk) {
        pageEditSnap_.reset();
        pageSettingsSnap_.reset();
        pageChildScratchBuf_.reset();
        mainBuffer_.reset();
        mainLocalDirtyBuf_.reset();
        pageEditSnapValid_ = false;
        pageSettingsSnapValid_ = false;
        return false;
    }

    pageSnapClientW_ = client.right;
    pageSnapClientH_ = client.bottom;
    pageSnapRect_ = pageRect;
    return true;
}

// Win32: Render frame 0 offscreen while WS_CLIPCHILDREN remains intact, then temporarily
// strip WS_CLIPCHILDREN only for the sub-millisecond BitBlt so child SendMessageW/readback
// never runs unclipped and the parent GDI surface is fully covered prior to hiding children.
void Application::presentMainFrameUnclipped(const RECT& client) {
    if (!window_ || client.right <= 0 || client.bottom <= 0) return;
    HDC refDc = GetDC(window_);
    if (!refDc) return;
    HDC dc = mainBuffer_.beginOffscreen(refDc, client.right, client.bottom, client, acrylicBackdrop_, nullptr);
    ReleaseDC(window_, refDc);
    if (!dc) return;

    inMainPaint_ = true;
    paintMain(dc, client, client);
    inMainPaint_ = false;
    mainBuffer_.finish();

    const LONG_PTR prevStyle = GetWindowLongPtrW(window_, GWL_STYLE);
    const bool hadClipChildren = (prevStyle & WS_CLIPCHILDREN) != 0;
    if (hadClipChildren) {
        SetWindowLongPtrW(window_, GWL_STYLE, prevStyle & ~WS_CLIPCHILDREN);
    }
    HDC rawDc = GetDCEx(window_, nullptr, DCX_CACHE);
    if (rawDc) {
        mainBuffer_.present(rawDc, client, !acrylicBackdrop_);
        GdiFlush();
        ReleaseDC(window_, rawDc);
    }
    if (hadClipChildren) {
        SetWindowLongPtrW(window_, GWL_STYLE, prevStyle);
    }
}

// Win32: Hide all transitioning child HWNDs in one BeginDeferWindowPos batch with SWP_NOREDRAW
// right after presentMainFrameUnclipped() has covered them with their captured snapshots.
void Application::hideTransitionChildrenAtomically() {
    HWND toHide[3]{};
    int count = 0;
    auto pushIfVisible = [&](HWND h) {
        if (h && IsWindow(h) && IsWindowVisible(h)) {
            toHide[count++] = h;
        }
    };
    pushIfVisible(editor_);
    pushIfVisible(preview_);
    pushIfVisible(settingsPage_);
    if (count == 0) return;

    constexpr UINT kHideFlags = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE |
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW;
    HDWP dwp = BeginDeferWindowPos(count);
    if (dwp) {
        for (int i = 0; i < count; ++i) {
            dwp = DeferWindowPos(dwp, toHide[i], nullptr, 0, 0, 0, 0, kHideFlags);
            if (!dwp) break;
        }
        if (dwp) {
            EndDeferWindowPos(dwp);
            return;
        }
    }
    for (int i = 0; i < count; ++i) {
        SetWindowPos(toHide[i], nullptr, 0, 0, 0, 0, kHideFlags);
    }
}

void Application::startPageAnimation(double targetPos) {
    pageAnimTarget_ = std::clamp(targetPos, 0.0, 1.0);
    if (!window_ || !IsWindowVisible(window_) || IsIconic(window_)) {
        stopPageAnimation(true, true);
        return;
    }
    if (std::abs(pageAnimTarget_ - pageAnimPos_) < 0.002 && std::abs(pageAnimVel_) < 0.01) {
        stopPageAnimation(true, true);
        return;
    }
    if (!pageAnimActive_) {
        pageAnimActive_ = true;
        pageAnimLastQpc_ = qpcNow();
        vsyncClock_.requestActive(kVsyncPageAnim);
        vsyncClock_.requestOneShot();
    }
}

void Application::stopPageAnimation(bool snapToTarget, bool restoreVisibility) {
    const bool wasActive = pageAnimActive_;
    if (pageAnimActive_) {
        pageAnimActive_ = false;
        vsyncClock_.clearActive(kVsyncPageAnim);
    }
    if (snapToTarget) {
        pageAnimPos_ = pageAnimTarget_;
    }
    pageAnimVel_ = 0.0;
    pageEditSnap_.reset();
    pageSettingsSnap_.reset();
    pageChildScratchBuf_.reset();
    pageEditSnapValid_ = false;
    pageSettingsSnapValid_ = false;
    pageSnapClientW_ = 0;
    pageSnapClientH_ = 0;
    pageSnapRect_ = RECT{0, 0, 0, 0};
    pageSettingsSnapX_ = 0;
    pageSettingsSnapY_ = 0;
    pageSettingsSnapW_ = 0;
    pageSettingsSnapH_ = 0;

    if (!pageAnimActive_) {
        if (settingsPageVisible_) {
            previewView_.releaseTransientBuffers(true, true);
            setEditorHiddenCacheState(true);
            releaseEditorNcDib();
        } else {
            if (settings_.viewMode != ViewMode::Preview) {
                setEditorHiddenCacheState(false);
            }
            settingsBuffer_.reset();
            settingsBufClean_ = false;
            settingsBufContentValid_ = false;
            fontPreviewSurface_.reset();
            trimSystemFontCache();
            px::trimScratchBuffers();
        }
    }

    if (wasActive && restoreVisibility && window_ && IsWindow(window_)) {
        auto hideNoRedraw = [](HWND child) {
            if (child && IsWindow(child) && (GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) != 0) {
                SetWindowPos(child, nullptr, 0, 0, 0, 0,
                    SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
            }
        };
        auto showChildSynced = [](HWND child, bool) {
            if (!child || !IsWindow(child)) return;
            const bool alreadyVis = (GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) != 0;
            if (!alreadyVis) {
                SetWindowPos(child, nullptr, 0, 0, 0, 0,
                    SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
            }
            RedrawWindow(child, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        };

        if (settingsPageVisible_) {
            hideNoRedraw(editor_);
            hideNoRedraw(preview_);
            if (settingsPage_) {
                RECT sc{};
                GetClientRect(settingsPage_, &sc);
                if (!settingsLayoutValid_) layoutSettings(sc);
                showChildSynced(settingsPage_, false);
                if (GetActiveWindow() == window_) SetFocus(settingsPage_);
            }
        } else {
            hideNoRedraw(settingsPage_);
            const bool showEditor = settings_.viewMode != ViewMode::Preview;
            const bool showPreview = settings_.viewMode != ViewMode::Editor;
            revealWorkspacePanesAtomically(showPreview, showEditor, showEditor);
        }
        InvalidateRect(window_, nullptr, FALSE);
        if (!inMainPaint_ && !inVsyncStep_) {
            UpdateWindow(window_);
        }
    }
}

void Application::stepPageAnimation() {
    if (!pageAnimActive_ || !window_) {
        stopPageAnimation(true, true);
        return;
    }
    if (!IsWindowVisible(window_) || IsIconic(window_)) {
        stopPageAnimation(true, false);
        return;
    }

    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(pageAnimLastQpc_, now), 0.001, 0.033);
    pageAnimLastQpc_ = now;

    constexpr double kStiffness = 430.0;
    constexpr double kDamping = 41.5;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (pageAnimTarget_ - pageAnimPos_) * kStiffness - pageAnimVel_ * kDamping;
        pageAnimVel_ += force * subDt;
        pageAnimPos_ += pageAnimVel_ * subDt;
    }

    if (std::abs(pageAnimTarget_ - pageAnimPos_) < 0.003 && std::abs(pageAnimVel_) < 0.015) {
        stopPageAnimation(true, true);
        return;
    }

    if (pageSnapRect_.right > pageSnapRect_.left && pageSnapRect_.bottom > pageSnapRect_.top) {
        InvalidateRect(window_, &pageSnapRect_, FALSE);
    } else {
        InvalidateRect(window_, nullptr, FALSE);
    }
    if (!inVsyncStep_) {
        UpdateWindow(window_);
    }
}

void Application::paintPageTransition(HDC dc, const RECT&, const RECT& dirty) {
    const int dpi = px::windowDpi(window_);
    const int pageW = static_cast<int>(pageSnapRect_.right - pageSnapRect_.left);
    const int pageH = static_cast<int>(pageSnapRect_.bottom - pageSnapRect_.top);
    if (pageW <= 0 || pageH <= 0) return;

    RECT clipRect{};
    if (!IntersectRect(&clipRect, &pageSnapRect_, &dirty)) return;

    const double t = std::clamp(pageAnimPos_, 0.0, 1.0);
    const double slideY = std::clamp(static_cast<double>(pageH) * 0.045,
        static_cast<double>(px::dpiScale(20, dpi)),
        static_cast<double>(px::dpiScale(36, dpi)));

    const int editOffsetY = -static_cast<int>(std::lround(slideY * t));
    const int settingsOffsetY = static_cast<int>(std::lround(slideY * (1.0 - t)));

    const double editAlphaF = std::clamp((0.95 - t) / 0.80, 0.0, 1.0);
    const double settingsAlphaF = std::clamp((t - 0.05) / 0.80, 0.0, 1.0);
    const BYTE editAlpha = static_cast<BYTE>(std::lround(editAlphaF * 255.0));
    const BYTE settingsAlpha = static_cast<BYTE>(std::lround(settingsAlphaF * 255.0));

    const int settingsTop = topBarHeightPx(dpi);
    const int settingsBottom = (settings_.railPosition == RailPosition::Bottom)
        ? std::min(static_cast<int>(clipRect.bottom), bodyBottom_)
        : static_cast<int>(clipRect.bottom);
    const RECT settingsClip{
        clipRect.left,
        std::max(static_cast<int>(clipRect.top), settingsTop),
        clipRect.right,
        settingsBottom
    };

    auto drawEdit = [&]() {
        if (editAlpha > 0) {
            pageEditSnap_.compositeSubRectOnto(
                dc, clipRect,
                pageSnapRect_.left, pageSnapRect_.top + editOffsetY,
                0, 0,
                pageW, pageH,
                editAlpha);
        }
    };
    auto drawSettings = [&]() {
        if (settingsAlpha > 0 && settingsClip.bottom > settingsClip.top) {
            pageSettingsSnap_.compositeSubRectOnto(
                dc, settingsClip,
                pageSettingsSnapX_, pageSettingsSnapY_ + settingsOffsetY,
                0, 0,
                pageSettingsSnapW_, pageSettingsSnapH_,
                settingsAlpha);
        }
    };

    if (pageAnimTarget_ > 0.5) {
        drawEdit();
        drawSettings();
    } else {
        drawSettings();
        drawEdit();
    }
}

void Application::showPage(bool settings, bool animate) {
    if (settingsPageVisible_ == settings) return;
    if (settings) {
        ensureSettingsPageWindow();
    }
    hideFontPopover();
    hideTabDropdown(false);
    hideTooltip();
    if (draggingSplit_ || splitDragCompositing_ || splitInteractiveResizeActive_) {
        draggingSplit_ = false;
        flushPendingSplitDrag();
        splitDragPending_ = false;
        vsyncClock_.clearActive(kVsyncSplitDrag);
        if (GetCapture() == window_) ReleaseCapture();
        endSplitDragCompositing(true);
        if (splitInteractiveResizeActive_) {
            splitInteractiveResizeActive_ = false;
            if (!inSizeMove_) {
                endInteractivePaneResize();
            }
        }
    }
    if (draggingTab_ || tabDragPending_ || pressedTabHit_.part != TabHitPart::None || middlePressTabIndex_ != -1) {
        draggingTab_ = false;
        tabDragPending_ = false;
        dragTabIndex_ = -1;
        pressedTabHit_ = {};
        middlePressTabIndex_ = -1;
        if (GetCapture() == window_) ReleaseCapture();
    }
    if (isDraggingAnyScrollbar()) {
        resetPaneScrollbar(editorScroll_);
        resetPaneScrollbar(previewScroll_);
    }

    RECT client{};
    const bool validClient = window_ && GetClientRect(window_, &client) &&
        client.right > 0 && client.bottom > 0;

    if (animate && pageAnimActive_ && validClient &&
        pageSnapClientW_ == client.right && pageSnapClientH_ == client.bottom) {
        bool snapsOk = pageSettingsSnapValid_ && pageSettingsSnap_.hasContent();
        if (snapsOk && (!pageEditSnapValid_ || !pageEditSnap_.hasContent())) {
            const bool prevVis = settingsPageVisible_;
            settingsPageVisible_ = false;
            capturingPageSnap_ = true;
            layout();
            capturingPageSnap_ = false;
            if (settings_.viewMode != ViewMode::Editor) refreshPreview();
            HDC refDc = GetDC(window_);
            if (refDc) {
                snapsOk = captureEditPageSnapshot(refDc, client, pageSnapRect_);
                ReleaseDC(window_, refDc);
            } else {
                snapsOk = false;
            }
            settingsPageVisible_ = prevVis;
            pageAnimLastQpc_ = qpcNow();
        }
        if (snapsOk) {
            if (!settings) {
                cancelHotkeyRecording(false);
                stopThemeAnimation();
                backdropAnimPos_ = backdropAnimTarget_;
                backdropAnimFromIndex_ = static_cast<int>(settings_.backdropMaterial);
                stopBackdropAnimation();
                stopLangAnimation();
                previewPosAnimPos_ = previewPosAnimTarget_;
                previewPosAnimFromIndex_ = static_cast<int>(settings_.previewPosition);
                stopPreviewPosAnimation();
                railPosAnimPos_ = railPosAnimTarget_;
                railPosAnimFromIndex_ = static_cast<int>(settings_.railPosition);
                stopRailPosAnimation();
                stopHkFilterAnimation();
                stopFontCatAnimation();
                stopSwitchAnimations(true);
                cancelSettingsSmoothScroll();
                stopSubPageAnimation(true);
                subPageAnimPos_ = 0.0;
                subPageAnimTarget_ = 0.0;
                settingsSubPage_ = SettingsSubPage::Root;
                settingsScrollY_ = 0;
                settingsRootScrollY_ = 0;
                settingsHoverId_ = 0;
                settingsPressId_ = 0;
                draggingSettingsScroll_ = false;
                if (settingsPage_ && GetCapture() == settingsPage_) ReleaseCapture();
                settingsLayoutValid_ = false;
            }
            settingsPageVisible_ = settings;
            startNavAnimation(settings ? 1.0 : 0.0);
            layout();
            if (!settings) {
                ensureActiveTabVisible();
                if (settings_.viewMode != ViewMode::Editor) flushPendingPreview();
            }
            startPageAnimation(settings ? 1.0 : 0.0);
            InvalidateRect(window_, nullptr, FALSE);
            UpdateWindow(window_);
            return;
        }
    }

    if (pageAnimActive_) {
        stopPageAnimation(true, false);
    }

    if (!settings) {
        cancelHotkeyRecording(false);
        stopThemeAnimation();
        backdropAnimPos_ = backdropAnimTarget_;
        backdropAnimFromIndex_ = static_cast<int>(settings_.backdropMaterial);
        stopBackdropAnimation();
        stopLangAnimation();
        previewPosAnimPos_ = previewPosAnimTarget_;
        previewPosAnimFromIndex_ = static_cast<int>(settings_.previewPosition);
        stopPreviewPosAnimation();
        railPosAnimPos_ = railPosAnimTarget_;
        railPosAnimFromIndex_ = static_cast<int>(settings_.railPosition);
        stopRailPosAnimation();
        stopHkFilterAnimation();
        stopFontCatAnimation();
        stopSwitchAnimations(true);
        cancelSettingsSmoothScroll();
    }
    stopSubPageAnimation(true);
    subPageAnimPos_ = 0.0;
    subPageAnimTarget_ = 0.0;

    const int settingsTop = topBarHeightPx(px::windowDpi(window_));
    const bool canAnimate = animate && validClient && IsWindowVisible(window_) && !IsIconic(window_) &&
        settingsPage_ && workRight_ > workLeft_ + 20 && client.bottom > settingsTop + 20;

    if (canAnimate && capturePageTransitionSnapshots(client, settings)) {
        pageAnimPos_ = settings ? 0.0 : 1.0;
        pageAnimVel_ = 0.0;
        startNavAnimation(settings ? 1.0 : 0.0);
        startPageAnimation(settings ? 1.0 : 0.0);
        if (pageAnimActive_) {
            presentMainFrameUnclipped(client);
            ValidateRect(window_, nullptr);
            DwmFlush();
            hideTransitionChildrenAtomically();
            pageAnimLastQpc_ = qpcNow();
            if (navAnimActive_) navAnimLastQpc_ = pageAnimLastQpc_;
        } else {
            layout();
            RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        }
        return;
    }

    settingsPageVisible_ = settings;
    settingsSubPage_ = SettingsSubPage::Root;
    settingsScrollY_ = 0;
    settingsRootScrollY_ = 0;
    settingsHoverId_ = 0;
    settingsPressId_ = 0;
    draggingSettingsScroll_ = false;
    if (settingsPage_ && GetCapture() == settingsPage_) ReleaseCapture();
    settingsLayoutValid_ = false;
    pageAnimPos_ = settings ? 1.0 : 0.0;
    pageAnimTarget_ = pageAnimPos_;
    pageAnimVel_ = 0.0;
    startNavAnimation(settings ? 1.0 : 0.0);
    layout();
    if (!settings) {
        ensureActiveTabVisible();
        if (settings_.viewMode != ViewMode::Editor) refreshPreview();
        if (settings_.viewMode != ViewMode::Preview) {
            setEditorHiddenCacheState(false);
            SetFocus(editor_);
        }
        settingsBuffer_.reset();
        settingsBufClean_ = false;
        settingsBufContentValid_ = false;
        fontPreviewSurface_.reset();
        trimSystemFontCache();
    } else if (settingsPage_) {
        SetFocus(settingsPage_);
        std::vector<unsigned char>().swap(styles_);
        previewView_.releaseTransientBuffers(true, true);
        setEditorHiddenCacheState(true);
        releaseEditorNcDib();
    }
    if (window_ && IsWindowVisible(window_) && !IsIconic(window_)) {
        RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
}

void Application::setSettingsSubPage(SettingsSubPage subPage) {
    if (settingsSubPage_ == subPage) return;
    if (subPage == SettingsSubPage::Fonts) {
        prewarmSystemFontsAsync();
    }
    cancelHotkeyRecording(false);
    cancelSettingsSmoothScroll();
    if (themeAnimActive_) {
        themeAnimPos_ = themeAnimTarget_;
        themeAnimFromIndex_ = static_cast<int>(settings_.themeMode);
        stopThemeAnimation();
    }
    if (backdropAnimActive_) {
        backdropAnimPos_ = backdropAnimTarget_;
        backdropAnimFromIndex_ = static_cast<int>(settings_.backdropMaterial);
        stopBackdropAnimation();
    }
    if (langAnimActive_) {
        langAnimPos_ = langAnimTarget_;
        langAnimFromIndex_ = static_cast<int>(settings_.languageMode);
        stopLangAnimation();
    }
    if (previewPosAnimActive_) {
        previewPosAnimPos_ = previewPosAnimTarget_;
        previewPosAnimFromIndex_ = static_cast<int>(settings_.previewPosition);
        stopPreviewPosAnimation();
    }
    if (railPosAnimActive_) {
        railPosAnimPos_ = railPosAnimTarget_;
        railPosAnimFromIndex_ = static_cast<int>(settings_.railPosition);
        stopRailPosAnimation();
    }
    if (hkFilterAnimActive_) {
        hkFilterAnimPos_ = hkFilterAnimTarget_;
        hkFilterAnimFromIndex_ = activeHotkeyFilterIndex();
        stopHkFilterAnimation();
    }
    if (fontCatAnimActive_) {
        fontCatAnimPos_ = fontCatAnimTarget_;
        fontCatAnimFromIndex_ = static_cast<int>(fontCategory_);
        stopFontCatAnimation();
    }
    if (switchAnimActive_) {
        stopSwitchAnimations(true);
    }

    const SettingsSubPage prevPage = settingsSubPage_;
    const int prevScrollY = settingsScrollY_;
    if (prevPage == SettingsSubPage::Root) {
        settingsRootScrollY_ = prevScrollY;
    }
    const SettingsSubPage animSubPage = (subPage != SettingsSubPage::Root) ? subPage : prevPage;
    const int subScrollForSnap = (prevPage != SettingsSubPage::Root) ? prevScrollY : 0;

    RECT sc{};
    const bool canAnimate = settingsPage_ && IsWindowVisible(settingsPage_) && GetClientRect(settingsPage_, &sc) &&
        sc.right > 0 && sc.bottom > 0 && animSubPage != SettingsSubPage::Root &&
        (prevPage == SettingsSubPage::Root || subPage == SettingsSubPage::Root);
    bool snapsReady = false;
    if (canAnimate) {
        if (subPageAnimActive_ && settingsTransitionSubPage_ == animSubPage &&
            settingsSnapW_ == sc.right && settingsSnapH_ == sc.bottom) {
            snapsReady = true;
        } else {
            settingsTransitionSubPage_ = animSubPage;
            snapsReady = captureSettingsTransitionSnapshots(sc, animSubPage, settingsRootScrollY_, subScrollForSnap);
        }
    }

    settingsSubPage_ = subPage;
    settingsHoverId_ = 0;
    settingsPressId_ = 0;
    draggingSettingsScroll_ = false;
    if (settingsPage_ && GetCapture() == settingsPage_) ReleaseCapture();
    settingsScrollY_ = (subPage == SettingsSubPage::Root) ? settingsRootScrollY_ : 0;
    settingsLayoutValid_ = false;

    const double targetPos = (subPage != SettingsSubPage::Root) ? 1.0 : 0.0;
    if (settingsPage_) {
        GetClientRect(settingsPage_, &sc);
        layoutSettings(sc);
        const int maxScroll = settingsMaxScroll();
        if (settingsScrollY_ > maxScroll) {
            settingsScrollY_ = maxScroll;
            layoutSettings(sc);
        }
        if (snapsReady) {
            startSubPageAnimation(targetPos);
        } else {
            subPageAnimTarget_ = targetPos;
            stopSubPageAnimation(true);
        }
        InvalidateRect(settingsPage_, nullptr, FALSE);
        SetFocus(settingsPage_);
    } else {
        subPageAnimTarget_ = targetPos;
        stopSubPageAnimation(true);
    }
}

void Application::setViewMode(ViewMode mode) {
    if (!preview_ && mode != ViewMode::Editor) {
        showToast(tr(
            L"\u9884\u89C8\u89C6\u56FE\u4E0D\u53EF\u7528\uFF0C\u5F53\u524D\u4EC5\u652F\u6301\u7EAF\u7F16\u8F91\u6A21\u5F0F",
            L"Preview view is unavailable; staying in Code-only mode"), 3600);
        mode = ViewMode::Editor;
    }
    const bool wasSettings = settingsPageVisible_;
    if (mode != ViewMode::Preview) {
        lastEditViewMode_ = mode;
    }
    const bool modeChanged = (settings_.viewMode != mode);
    if (!wasSettings && !modeChanged) return;
    if (modeChanged) {
        if (draggingSplit_ || splitDragPending_ || splitDragCompositing_ || splitInteractiveResizeActive_) {
            draggingSplit_ = false;
            splitDragPending_ = false;
            vsyncClock_.clearActive(kVsyncSplitDrag);
            if (GetCapture() == window_) ReleaseCapture();
            endSplitDragCompositing(false);
            if (splitInteractiveResizeActive_) {
                splitInteractiveResizeActive_ = false;
                if (!inSizeMove_) {
                    endInteractivePaneResize();
                }
            }
        }
        if (isDraggingAnyScrollbar()) {
            resetPaneScrollbar(editorScroll_);
            resetPaneScrollbar(previewScroll_);
        }
        settings_.viewMode = mode;
        if (!previewUnavailable_) {
            saveSettings(settings_);
        }
        startViewAnimation(viewModeToAnimPos(mode));
        if (mode == ViewMode::Preview) {
            stopSyntaxBarAnimation(true);
            hideTooltip();
            if (hoveredId_ == static_cast<int>(ID_SYNTAX_TOGGLE) ||
                hoveredId_ == static_cast<int>(ID_SYNTAX_OVERFLOW) ||
                (hoveredId_ >= static_cast<int>(ID_FORMAT_H1) && hoveredId_ <= static_cast<int>(ID_FORMAT_HR))) {
                hoveredId_ = 0;
            }
            if (pressedId_ == static_cast<int>(ID_SYNTAX_TOGGLE) ||
                pressedId_ == static_cast<int>(ID_SYNTAX_OVERFLOW) ||
                (pressedId_ >= static_cast<int>(ID_FORMAT_H1) && pressedId_ <= static_cast<int>(ID_FORMAT_HR))) {
                pressedId_ = 0;
            }
        }
    }
    if (wasSettings) {
        if (pageAnimActive_ && modeChanged) {
            pageEditSnapValid_ = false;
        }
        showPage(false);
        return;
    }
    if (pageAnimActive_) {
        stopPageAnimation(true, true);
    }
    if (mode != ViewMode::Preview) {
        setEditorHiddenCacheState(false);
    }
    applyViewModeLayoutSynced();
    if (mode == ViewMode::Editor) {
        previewView_.releaseTransientBuffers(true, true);
    } else if (mode == ViewMode::Preview) {
        std::vector<unsigned char>().swap(styles_);
        setEditorHiddenCacheState(true);
        releaseEditorNcDib();
    }
    if (mode != ViewMode::Preview && editor_) {
        SetFocus(editor_);
    }
}

void Application::toggleReadingView() {
    if (!preview_) {
        showToast(tr(
            L"\u9884\u89C8\u89C6\u56FE\u4E0D\u53EF\u7528\uFF0C\u5F53\u524D\u4EC5\u652F\u6301\u7EAF\u7F16\u8F91\u6A21\u5F0F",
            L"Preview view is unavailable; staying in Code-only mode"), 3600);
        return;
    }
    if (settings_.viewMode == ViewMode::Preview) {
        const ViewMode target = (lastEditViewMode_ == ViewMode::Preview) ? ViewMode::Split : lastEditViewMode_;
        setViewMode(target);
        showToast(target == ViewMode::Editor
            ? tr(L"\u5DF2\u5207\u6362\u81F3\u6E90\u7801\u7F16\u8F91\u89C6\u56FE", L"Switched to Code view")
            : tr(L"\u5DF2\u5207\u6362\u81F3\u53CC\u680F\u7F16\u8F91\u89C6\u56FE", L"Switched to Split view"));
    } else {
        lastEditViewMode_ = settings_.viewMode;
        setViewMode(ViewMode::Preview);
        showToast(tr(L"\u5DF2\u5207\u6362\u81F3\u9605\u8BFB\u9884\u89C8\u89C6\u56FE", L"Switched to Reading preview"));
    }
}

// ----------------------------------------------------------------------------
// [SECTION:HOTKEYS_AND_COMMANDS] Hotkey recording/dispatch and central command router
// ----------------------------------------------------------------------------

void Application::cancelHotkeyRecording(bool repaint) {
    if (recordingAction_ == HotkeyAction::None && recordingPreviewMods_ == kModNone) return;
    recordingAction_ = HotkeyAction::None;
    recordingPreviewMods_ = kModNone;
    if (repaint && settingsPage_) {
        RECT sc{};
        GetClientRect(settingsPage_, &sc);
        layoutSettings(sc);
        InvalidateRect(settingsPage_, nullptr, FALSE);
    }
}

bool Application::saveHotkeysOrWarn() {
    hotkeysUserModified_ = true;
    std::wstring err;
    if (!hotkeys_.saveToFile(hotkeysPath_, &err)) {
        showToast(std::wstring(tr(L"\u65E0\u6CD5\u5199\u5165\u5FEB\u6377\u952E\u914D\u7F6E hotkeys.json\uFF1A", L"Failed to write hotkeys.json: ")) + err);
        return false;
    }
    return true;
}

// Invariant: Runs in the main message loop before TranslateMessage so Esc/Backspace/modifier
// chords are captured without leaking WM_CHAR or triggering global commands while recording.
bool Application::handleHotkeyRecordMessage(const MSG& msg) {
    if (recordingAction_ == HotkeyAction::None) return false;
    if (!window_ || !settingsPageVisible_ || settingsSubPage_ != SettingsSubPage::Hotkeys) {
        cancelHotkeyRecording(false);
        return false;
    }
    if (msg.hwnd != window_ && !IsChild(window_, msg.hwnd)) {
        return false;
    }

    auto readMods = []() -> uint8_t {
        uint8_t m = kModNone;
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) m |= kModCtrl;
        if ((GetKeyState(VK_MENU) & 0x8000) != 0) m |= kModAlt;
        if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) m |= kModShift;
        return m;
    };

    if (msg.message == WM_KEYUP || msg.message == WM_SYSKEYUP) {
        const uint16_t upVk = static_cast<uint16_t>(msg.wParam);
        if (upVk == VK_LWIN || upVk == VK_RWIN) return false;
        uint8_t mods = readMods();
        if (upVk == VK_CONTROL || upVk == VK_LCONTROL || upVk == VK_RCONTROL) mods &= static_cast<uint8_t>(~kModCtrl);
        if (upVk == VK_MENU || upVk == VK_LMENU || upVk == VK_RMENU) mods &= static_cast<uint8_t>(~kModAlt);
        if (upVk == VK_SHIFT || upVk == VK_LSHIFT || upVk == VK_RSHIFT) mods &= static_cast<uint8_t>(~kModShift);
        if (mods != recordingPreviewMods_) {
            recordingPreviewMods_ = mods;
            if (settingsPage_) {
                RECT sc{};
                GetClientRect(settingsPage_, &sc);
                layoutSettings(sc);
                InvalidateRect(settingsPage_, nullptr, FALSE);
            }
        }
        return true;
    }

    if (msg.message == WM_CHAR || msg.message == WM_SYSCHAR || msg.message == WM_DEADCHAR) {
        return true;
    }

    if (msg.message != WM_KEYDOWN && msg.message != WM_SYSKEYDOWN) {
        return false;
    }

    const uint16_t vk = static_cast<uint16_t>(msg.wParam);
    if (vk == VK_PROCESSKEY || vk == VK_LWIN || vk == VK_RWIN ||
        (GetKeyState(VK_LWIN) & 0x8000) != 0 || (GetKeyState(VK_RWIN) & 0x8000) != 0) {
        return false;
    }

    uint8_t mods = readMods();
    if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL) mods |= kModCtrl;
    if (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU) mods |= kModAlt;
    if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT) mods |= kModShift;
    if (HotkeyManager::isModifierVk(vk)) {
        if (mods != recordingPreviewMods_) {
            recordingPreviewMods_ = mods;
            if (settingsPage_) {
                RECT sc{};
                GetClientRect(settingsPage_, &sc);
                layoutSettings(sc);
                InvalidateRect(settingsPage_, nullptr, FALSE);
            }
        }
        return true;
    }

    if ((msg.lParam & 0x40000000) != 0) return true;

    const bool eng = isEnglishUi();
    const HotkeyAction target = recordingAction_;
    const std::wstring targetLabel = HotkeyManager::actionLabel(target, eng);

    if (vk == VK_ESCAPE && mods == kModNone) {
        cancelHotkeyRecording(true);
        return true;
    }

    if ((vk == VK_BACK || vk == VK_DELETE) && mods == kModNone) {
        hotkeys_.clearChord(target);
        const bool saved = saveHotkeysOrWarn();
        cancelHotkeyRecording(true);
        if (saved) {
            showToast(eng
                ? (L"Cleared shortcut for \"" + targetLabel + L"\"")
                : (L"\u5DF2\u6E05\u9664\u201C" + targetLabel + L"\u201D\u7684\u5FEB\u6377\u952E"));
        }
        return true;
    }

    const KeyChord chord{mods, vk};
    if (!HotkeyManager::isValidChord(chord)) {
        showToast(tr(
            L"\u666E\u901A\u6309\u952E\u8BF7\u642D\u914D Ctrl \u6216 Alt \u4F7F\u7528\uFF08F1\u2013F12 \u53EF\u5355\u72EC\u7ED1\u5B9A\uFF09",
            L"Use Ctrl or Alt with standard keys (F1-F12 can be bound alone)"));
        return true;
    }

    hotkeys_.setChord(target, chord);
    const bool saved = saveHotkeysOrWarn();
    cancelHotkeyRecording(true);

    if (saved) {
        const std::wstring chordStr = HotkeyManager::formatChord(chord);
        const auto conflicts = hotkeys_.conflictsFor(target);
        if (!conflicts.empty()) {
            std::wstring names;
            for (size_t i = 0; i < conflicts.size(); ++i) {
                const wchar_t* cLabel = HotkeyManager::actionLabel(conflicts[i], eng);
                if (cLabel && cLabel[0] != L'\0') {
                    if (!names.empty()) names += eng ? L", " : L"\u3001";
                    names += cLabel;
                }
            }
            showToast(eng
                ? (L"Shortcut " + chordStr + L" conflicts with \"" + names + L"\"")
                : (L"\u5FEB\u6377\u952E " + chordStr + L" \u4E0E\u201C" + names + L"\u201D\u51B2\u7A81\uFF0C\u53EF\u70B9\u51FB\u4FDD\u7559\u6216\u6E05\u9664"));
        } else {
            showToast(eng
                ? (L"Set \"" + targetLabel + L"\" to " + chordStr)
                : (L"\u5DF2\u5C06\u201C" + targetLabel + L"\u201D\u8BBE\u4E3A " + chordStr));
        }
    }
    return true;
}

bool Application::dispatchHotkeyMessage(const MSG& msg) {
    if (msg.message != WM_KEYDOWN && msg.message != WM_SYSKEYDOWN) return false;
    if (!window_ || (msg.hwnd != window_ && !IsChild(window_, msg.hwnd))) return false;

    const uint16_t vk = static_cast<uint16_t>(msg.wParam);
    if (vk == VK_PROCESSKEY || vk == VK_LWIN || vk == VK_RWIN || HotkeyManager::isModifierVk(vk)) return false;
    if ((GetKeyState(VK_LWIN) & 0x8000) != 0 || (GetKeyState(VK_RWIN) & 0x8000) != 0) return false;

    const bool isAltGr = ((GetKeyState(VK_RMENU) & 0x8000) != 0) &&
                         ((GetKeyState(VK_LCONTROL) & 0x8000) != 0);
    if (isAltGr) {
        BYTE ks[256]{};
        if (GetKeyboardState(ks)) {
            wchar_t ch[8]{};
            const UINT scan = static_cast<UINT>((msg.lParam >> 16) & 0xFF);
            if (ToUnicode(vk, scan, ks, ch, 8, 4) > 0 && ch[0] >= 0x20) {
                return false;
            }
        }
    }

    uint8_t mods = kModNone;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= kModCtrl;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) mods |= kModAlt;
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) mods |= kModShift;

    if (vk == VK_F4 && mods == kModAlt) {
        PostMessageW(window_, WM_CLOSE, 0, 0);
        return true;
    }
    if (vk == VK_SPACE && mods == kModAlt) {
        POINT pt{0, topBarRect_.bottom};
        ClientToScreen(window_, &pt);
        showWindowControlMenu(pt.x, pt.y);
        return true;
    }

    if (vk == VK_ESCAPE && mods == kModNone) {
        if (tabDropdownVisible_) {
            hideTabDropdown();
            return true;
        }
        if (fontPopoverVisible_) {
            hideFontPopover();
            return true;
        }
        if (settingsPageVisible_) {
            if (settingsSubPage_ != SettingsSubPage::Root) {
                setSettingsSubPage(SettingsSubPage::Root);
            } else {
                showPage(false);
            }
            return true;
        }
    }

    const KeyChord chord{mods, vk};
    if (!HotkeyManager::isValidChord(chord)) return false;

    std::array<HotkeyAction, 4> matches{};
    const size_t matchCount = hotkeys_.matchChordInto(chord, matches);
    if (matchCount == 0) return false;

    const bool isRepeat = (msg.lParam & 0x40000000) != 0;
    const bool editorBlocked = settingsPageVisible_ || settings_.viewMode == ViewMode::Preview;

    HotkeyAction chosen = HotkeyAction::None;
    for (size_t i = 0; i < matchCount; ++i) {
        const HotkeyAction act = matches[i];
        const HotkeySpec* sp = HotkeyManager::specFor(act);
        if (!sp) continue;
        if (sp->editorOnly && editorBlocked) continue;
        chosen = act;
        break;
    }
    if (chosen == HotkeyAction::None) {
        return false;
    }

    const HotkeySpec* sp = HotkeyManager::specFor(chosen);
    if (isRepeat && sp && !sp->allowRepeat) {
        return true;
    }

    executeHotkeyAction(chosen);
    return true;
}

void Application::executeHotkeyAction(HotkeyAction action) {
    switch (action) {
    case HotkeyAction::NewNote:
        handleCommand(ID_NEW);
        break;
    case HotkeyAction::OpenFile:
        handleCommand(ID_OPEN);
        break;
    case HotkeyAction::Save:
        handleCommand(ID_SAVE);
        break;
    case HotkeyAction::SaveAs:
        handleCommand(ID_SAVE_AS);
        break;
    case HotkeyAction::NewTab:
        handleCommand(ID_TAB_NEW);
        break;
    case HotkeyAction::CloseTab:
        handleCommand(ID_TAB_CLOSE);
        break;
    case HotkeyAction::ReopenClosedTab:
        reopenClosedTab();
        break;
    case HotkeyAction::NextTab:
        handleCommand(ID_TAB_NEXT);
        break;
    case HotkeyAction::PrevTab:
        handleCommand(ID_TAB_PREV);
        break;
    case HotkeyAction::Tab1:
    case HotkeyAction::Tab2:
    case HotkeyAction::Tab3:
    case HotkeyAction::Tab4:
    case HotkeyAction::Tab5:
    case HotkeyAction::Tab6:
    case HotkeyAction::Tab7:
    case HotkeyAction::Tab8: {
        const int idx = static_cast<int>(action) - static_cast<int>(HotkeyAction::Tab1);
        if (idx >= 0 && idx < static_cast<int>(tabs_.size())) {
            activateTab(idx, true);
        }
        break;
    }
    case HotkeyAction::TabLast:
        if (!tabs_.empty()) {
            activateTab(static_cast<int>(tabs_.size()) - 1, true);
        }
        break;
    case HotkeyAction::CloseOtherTabs:
        closeOtherTabs(activeTab_);
        break;
    case HotkeyAction::ToggleReadEdit:
        toggleReadingView();
        break;
    case HotkeyAction::ViewEditor:
        setViewMode(ViewMode::Editor);
        break;
    case HotkeyAction::ViewSplit:
        setViewMode(ViewMode::Split);
        break;
    case HotkeyAction::ViewPreview:
        setViewMode(ViewMode::Preview);
        break;
    case HotkeyAction::ZoomIn:
        handleCommand(ID_FONT_INC);
        break;
    case HotkeyAction::ZoomOut:
        handleCommand(ID_FONT_DEC);
        break;
    case HotkeyAction::ZoomReset:
        if (settings_.fontSizePt != 12) {
            applyFontSizePt(12, true);
        }
        showToast(tr(L"\u5B57\u53F7\u5DF2\u91CD\u7F6E\u4E3A 12", L"Font size reset to 12"));
        break;
    case HotkeyAction::OpenSettings:
        showPage(!settingsPageVisible_);
        break;
    case HotkeyAction::ToggleTheme:
        handleCommand(ID_QUICK_THEME);
        break;
    case HotkeyAction::ToggleWordWrap:
        handleCommand(ID_WRAP_TOGGLE);
        break;
    case HotkeyAction::ToggleSyncScroll:
        handleCommand(ID_SYNC_TOGGLE);
        break;
    case HotkeyAction::ToggleLineWidth:
        handleCommand(ID_LINE_WIDTH_TOGGLE);
        break;
    case HotkeyAction::Redo:
        if (ensureEditorReadyForEdit(false)) {
            sciSend(SCI_REDO, 0, 0);
        }
        break;
    case HotkeyAction::PastePlain:
        if (ensureEditorReadyForEdit(false)) {
            sciSend(SCI_PASTE, 0, 0);
        }
        break;
    case HotkeyAction::DeleteLine:
        deleteSelectedLines();
        break;
    case HotkeyAction::Indent:
        indentSelection(true);
        break;
    case HotkeyAction::Unindent:
        indentSelection(false);
        break;
    case HotkeyAction::SwapLineUp:
        if (ensureEditorReadyForEdit(false)) {
            sciSend(SCI_MOVESELECTEDLINESUP, 0, 0);
            SetFocus(editor_);
        }
        break;
    case HotkeyAction::SwapLineDown:
        if (ensureEditorReadyForEdit(false)) {
            sciSend(SCI_MOVESELECTEDLINESDOWN, 0, 0);
            SetFocus(editor_);
        }
        break;
    case HotkeyAction::DuplicateLine:
        if (ensureEditorReadyForEdit(false)) {
            sciSend(SCI_LINEDUPLICATE, 0, 0);
            SetFocus(editor_);
        }
        break;
    case HotkeyAction::ToggleBold:
        toggleWrapSelection("**", "**");
        break;
    case HotkeyAction::ToggleItalic:
        toggleWrapSelection("*", "*");
        break;
    case HotkeyAction::InsertLink:
        insertMarkdownLink();
        break;
    case HotkeyAction::ToggleCheckbox:
        toggleCheckboxLines();
        break;
    case HotkeyAction::ToggleComment:
        toggleWrapSelection("%%", "%%", true);
        break;
    case HotkeyAction::ToggleStrike:
        toggleWrapSelection("~~", "~~");
        break;
    case HotkeyAction::ToggleHighlight:
        toggleWrapSelection("==", "==");
        break;
    case HotkeyAction::ToggleCode:
        toggleWrapSelection("`", "`");
        break;
    case HotkeyAction::InsertCodeBlock:
        insertCodeBlock();
        break;
    case HotkeyAction::ToggleQuote:
        toggleQuoteLines();
        break;
    case HotkeyAction::ToggleBulletList:
        toggleBulletListLines();
        break;
    case HotkeyAction::ToggleOrderedList:
        toggleOrderedListLines();
        break;
    case HotkeyAction::InsertHr:
        insertBlock("\n---\n");
        break;
    case HotkeyAction::ToggleHeading1: toggleHeadingLevel(1); break;
    case HotkeyAction::ToggleHeading2: toggleHeadingLevel(2); break;
    case HotkeyAction::ToggleHeading3: toggleHeadingLevel(3); break;
    case HotkeyAction::ToggleHeading4: toggleHeadingLevel(4); break;
    case HotkeyAction::ToggleHeading5: toggleHeadingLevel(5); break;
    case HotkeyAction::ToggleHeading6: toggleHeadingLevel(6); break;
    default:
        break;
    }
}

void Application::handleCommand(UINT id) {
    if (subPageAnimActive_ && id != ID_SETTINGS_OPEN_HOTKEYS && id != ID_SETTINGS_OPEN_PALETTE &&
        id != ID_SETTINGS_OPEN_FONTS && id != ID_SETTINGS_BACK && id != ID_NAV_SETTINGS) {
        stopSubPageAnimation(true);
    }
    if (pageAnimActive_ && id != ID_NAV_EDIT && id != ID_NAV_SETTINGS &&
        id != ID_VIEW_EDITOR && id != ID_VIEW_SPLIT && id != ID_VIEW_PREVIEW &&
        id != ID_NEW && id != ID_TAB_NEW && id != ID_OPEN &&
        id != ID_TAB_NEXT && id != ID_TAB_PREV && id != ID_TAB_SCROLL_LEFT && id != ID_TAB_SCROLL_RIGHT) {
        stopPageAnimation(true, true);
    }

    const bool eng = isEnglishUi();

    if (id >= ID_ACCENT_BASE && id < ID_ACCENT_BASE + kAccentPresetCount) {
        settings_.accentIndex = static_cast<int>(id - ID_ACCENT_BASE);
        saveSettings(settings_);
        refreshTheme(false);
        const auto& presets = accentPresets();
        const wchar_t* presetLbl = accentPresetName(presets[static_cast<size_t>(settings_.accentIndex)], uiLanguage());
        showToast(std::wstring(tr(L"\u5DF2\u5E94\u7528\u914D\u8272\uFF1A", L"Color: ")) + presetLbl);
        return;
    }

    if (id >= ID_FONT_CAT_BASE && id < ID_FONT_CAT_BASE + kFontCategoryCount) {
        const int prevIdx = static_cast<int>(fontCategory_);
        const int nextIdx = static_cast<int>(id - ID_FONT_CAT_BASE);
        if (prevIdx != nextIdx) {
            fontCategory_ = static_cast<FontCategory>(nextIdx);
            startFontCatAnimation(prevIdx, nextIdx);
            if (settingsPage_) {
                RECT sc{};
                GetClientRect(settingsPage_, &sc);
                layoutSettings(sc);
                const int maxScroll = settingsMaxScroll();
                if (settingsScrollY_ > maxScroll) {
                    settingsScrollY_ = maxScroll;
                    layoutSettings(sc);
                }
                InvalidateRect(settingsPage_, nullptr, FALSE);
            }
        }
        return;
    }
    if (id == ID_FONT_RESET_ALL) {
        if (settings_.fonts.isAllDefault()) return;
        settings_.fonts = FontConfig{};
        applyFontSettings(tr(L"\u5DF2\u6062\u590D\u9ED8\u8BA4\u5B57\u4F53", L"Fonts reset to defaults"));
        return;
    }
    if (id >= ID_FONT_ITEM_BASE && id < ID_FONT_ITEM_BASE + fontRows_.size()) {
        const size_t rowIdx = static_cast<size_t>(id - ID_FONT_ITEM_BASE);
        const auto& row = fontRows_[rowIdx];
        settings_.fonts.at(fontCategory_) = row.familyName;
        const std::wstring catLbl = fontCategoryLabel(fontCategory_, eng);
        const std::wstring msg = eng
            ? (catLbl + L" font: " + row.displayName)
            : (catLbl + L"\u5B57\u4F53\uFF1A" + row.displayName);
        applyFontSettings(msg);
        return;
    }

    if (id >= ID_HK_FILTER_BASE && id <= ID_HK_FILTER_BASE + 5) {
        cancelHotkeyRecording(false);
        const int prevIdx = activeHotkeyFilterIndex();
        hotkeyFilter_ = static_cast<HotkeyFilter>(id - ID_HK_FILTER_BASE);
        const int nextIdx = activeHotkeyFilterIndex();
        startHkFilterAnimation(prevIdx, nextIdx);
        if (settingsPage_) {
            RECT sc{};
            GetClientRect(settingsPage_, &sc);
            layoutSettings(sc);
            const int maxScroll = settingsMaxScroll();
            if (settingsScrollY_ > maxScroll) {
                settingsScrollY_ = maxScroll;
                layoutSettings(sc);
            }
            InvalidateRect(settingsPage_, nullptr, FALSE);
        }
        return;
    }
    if (id == ID_HK_RESET_ALL) {
        cancelHotkeyRecording(false);
        if (!hotkeys_.hasAnyCustomization()) return;
        PixelDialogSpec spec{};
        spec.title = tr(L"\u6062\u590D\u9ED8\u8BA4\u5FEB\u6377\u952E\uFF1F", L"Reset default shortcuts?");
        spec.body = tr(L"\u5C06\u6240\u6709\u5FEB\u6377\u952E\u6062\u590D\u4E3A\u9ED8\u8BA4\u8BBE\u7F6E\u3002", L"All customized keyboard shortcuts will be restored to defaults.");
        spec.icon = px::Icon::Reset;
        spec.primaryLabel = tr(L"\u6062\u590D\u9ED8\u8BA4", L"Reset");
        spec.cancelLabel = tr(L"\u53D6\u6D88", L"Cancel");
        spec.dangerPrimary = true;
        if (showPixelDialog(window_, instance_, palette_, spec) == DialogChoice::Primary) {
            hotkeys_.resetAll();
            const bool saved = saveHotkeysOrWarn();
            if (settingsPage_) {
                RECT sc{};
                GetClientRect(settingsPage_, &sc);
                layoutSettings(sc);
                const int maxScroll = settingsMaxScroll();
                if (settingsScrollY_ > maxScroll) {
                    settingsScrollY_ = maxScroll;
                    layoutSettings(sc);
                }
                InvalidateRect(settingsPage_, nullptr, FALSE);
            }
            if (saved) showToast(tr(L"\u5DF2\u6062\u590D\u9ED8\u8BA4\u5FEB\u6377\u952E", L"Shortcuts reset to defaults"));
        }
        return;
    }
    if (id >= ID_HK_RECORD_BASE && id < ID_HK_RECORD_BASE + kHotkeyActionCount) {
        const auto act = static_cast<HotkeyAction>(id - ID_HK_RECORD_BASE);
        if (recordingAction_ == act) {
            cancelHotkeyRecording(true);
        } else {
            recordingAction_ = act;
            recordingPreviewMods_ = kModNone;
            if (settingsPage_) {
                SetFocus(settingsPage_);
                RECT sc{};
                GetClientRect(settingsPage_, &sc);
                layoutSettings(sc);
                InvalidateRect(settingsPage_, nullptr, FALSE);
            }
        }
        return;
    }
    if (id >= ID_HK_CLEAR_BASE && id < ID_HK_CLEAR_BASE + kHotkeyActionCount) {
        const auto act = static_cast<HotkeyAction>(id - ID_HK_CLEAR_BASE);
        cancelHotkeyRecording(false);
        hotkeys_.clearChord(act);
        const bool saved = saveHotkeysOrWarn();
        if (settingsPage_) {
            RECT sc{};
            GetClientRect(settingsPage_, &sc);
            layoutSettings(sc);
            const int maxScroll = settingsMaxScroll();
            if (settingsScrollY_ > maxScroll) {
                settingsScrollY_ = maxScroll;
                layoutSettings(sc);
            }
            InvalidateRect(settingsPage_, nullptr, FALSE);
        }
        if (saved) {
            const std::wstring actLabel = HotkeyManager::actionLabel(act, eng);
            if (!actLabel.empty()) {
                showToast(eng
                    ? (L"Cleared shortcut for \"" + actLabel + L"\"")
                    : (L"\u5DF2\u6E05\u9664\u201C" + actLabel + L"\u201D\u7684\u5FEB\u6377\u952E"));
            }
        }
        return;
    }
    if (id >= ID_HK_RESET_BASE && id < ID_HK_RESET_BASE + kHotkeyActionCount) {
        const auto act = static_cast<HotkeyAction>(id - ID_HK_RESET_BASE);
        cancelHotkeyRecording(false);
        hotkeys_.resetAction(act);
        const bool saved = saveHotkeysOrWarn();
        if (settingsPage_) {
            RECT sc{};
            GetClientRect(settingsPage_, &sc);
            layoutSettings(sc);
            const int maxScroll = settingsMaxScroll();
            if (settingsScrollY_ > maxScroll) {
                settingsScrollY_ = maxScroll;
                layoutSettings(sc);
            }
            InvalidateRect(settingsPage_, nullptr, FALSE);
        }
        if (saved) {
            const std::wstring actLabel = HotkeyManager::actionLabel(act, eng);
            if (!actLabel.empty()) {
                showToast(eng
                    ? (L"Restored default shortcut for \"" + actLabel + L"\"")
                    : (L"\u5DF2\u6062\u590D\u201C" + actLabel + L"\u201D\u7684\u9ED8\u8BA4\u5FEB\u6377\u952E"));
            }
        }
        return;
    }
    if (id >= ID_HK_RESOLVE_BASE && id < ID_HK_RESOLVE_BASE + kHotkeyActionCount) {
        const auto act = static_cast<HotkeyAction>(id - ID_HK_RESOLVE_BASE);
        cancelHotkeyRecording(false);
        const int cleared = hotkeys_.resolveConflictsKeeping(act);
        if (cleared > 0) {
            const bool saved = saveHotkeysOrWarn();
            if (settingsPage_) {
                RECT sc{};
                GetClientRect(settingsPage_, &sc);
                layoutSettings(sc);
                const int maxScroll = settingsMaxScroll();
                if (settingsScrollY_ > maxScroll) {
                    settingsScrollY_ = maxScroll;
                    layoutSettings(sc);
                }
                InvalidateRect(settingsPage_, nullptr, FALSE);
            }
            if (saved) {
                const std::wstring actLabel = HotkeyManager::actionLabel(act, eng);
                if (!actLabel.empty()) {
                    showToast(eng
                        ? (L"Kept \"" + actLabel + L"\" and resolved " + std::to_wstring(cleared) + (cleared == 1 ? L" conflict" : L" conflicts"))
                        : (L"\u5DF2\u4E3A\u201C" + actLabel + L"\u201D\u4FDD\u7559\u5FEB\u6377\u952E\u5E76\u89E3\u9664 " +
                            std::to_wstring(cleared) + L" \u9879\u51B2\u7A81"));
                }
            }
        }
        return;
    }

    switch (id) {
    case ID_NEW:
    case ID_TAB_NEW:
        if (pageAnimActive_ && !settingsPageVisible_) {
            stopPageAnimation(true, true);
        }
        createNewTab({}, true, true);
        if (pageAnimActive_ && settingsPageVisible_) {
            pageEditSnapValid_ = false;
        }
        showPage(false);
        showToast(std::wstring(tr(L"\u5DF2\u65B0\u5EFA ", L"Created ")) + displayFileName());
        break;
    case ID_TAB_CLOSE:
        closeTab(activeTab_);
        break;
    case ID_TAB_NEXT:
        if (tabs_.size() > 1) {
            activateTab((activeTab_ + 1) % static_cast<int>(tabs_.size()), true);
        }
        break;
    case ID_TAB_PREV:
        if (tabs_.size() > 1) {
            const int n = static_cast<int>(tabs_.size());
            activateTab((activeTab_ - 1 + n) % n, true);
        }
        break;
    case ID_TAB_SCROLL_LEFT:
        scrollTabBarBy(-px::scaleFor(window_, 140));
        break;
    case ID_TAB_SCROLL_RIGHT:
        scrollTabBarBy(px::scaleFor(window_, 140));
        break;
    case ID_OPEN:
        if (open()) {
            if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
            else if (pageAnimActive_ && settingsPageVisible_) pageEditSnapValid_ = false;
            showPage(false);
            showToast(std::wstring(tr(L"\u5DF2\u6253\u5F00 ", L"Opened ")) + displayFileName());
        }
        break;
    case ID_SAVE:
        if (save(false)) showToast(std::wstring(tr(L"\u5DF2\u4FDD\u5B58 ", L"Saved ")) + displayFileName());
        break;
    case ID_SAVE_AS: {
        std::wstring exportedPdfName;
        if (save(true, &exportedPdfName)) {
            if (!exportedPdfName.empty()) {
                showToast(std::wstring(tr(L"\u5DF2\u5BFC\u51FA PDF ", L"Exported PDF ")) + exportedPdfName);
            } else {
                showToast(std::wstring(tr(L"\u5DF2\u53E6\u5B58\u4E3A ", L"Saved as ")) + displayFileName());
            }
        }
        break;
    }
    case ID_NAV_EDIT:
        showPage(false);
        break;
    case ID_NAV_SETTINGS:
        if (settingsPageVisible_ && settingsSubPage_ != SettingsSubPage::Root) {
            setSettingsSubPage(SettingsSubPage::Root);
        } else {
            showPage(true);
        }
        break;
    case ID_RAIL_TOGGLE:
        setRailHoverExpanded(!railExpanded_);
        break;
    case ID_SETTINGS_OPEN_PALETTE:
        setSettingsSubPage(SettingsSubPage::Palette);
        break;
    case ID_SETTINGS_OPEN_FONTS:
        setSettingsSubPage(SettingsSubPage::Fonts);
        break;
    case ID_SETTINGS_OPEN_HOTKEYS:
        setSettingsSubPage(SettingsSubPage::Hotkeys);
        break;
    case ID_SETTINGS_BACK:
        setSettingsSubPage(SettingsSubPage::Root);
        break;
    case ID_QUICK_THEME: {
        const int prev = static_cast<int>(settings_.themeMode);
        settings_.themeMode = palette_.dark ? ThemeMode::Light : ThemeMode::Dark;
        saveSettings(settings_);
        startThemeAnimation(prev, static_cast<int>(settings_.themeMode));
        refreshTheme(true);
        break;
    }
    case ID_THEME_SYSTEM: {
        const int prev = static_cast<int>(settings_.themeMode);
        settings_.themeMode = ThemeMode::System;
        saveSettings(settings_);
        startThemeAnimation(prev, static_cast<int>(settings_.themeMode));
        refreshTheme(false);
        showToast(tr(L"\u4E3B\u9898\u5DF2\u8BBE\u4E3A\u8DDF\u968F\u7CFB\u7EDF", L"Theme set to follow system"));
        break;
    }
    case ID_THEME_LIGHT: {
        const int prev = static_cast<int>(settings_.themeMode);
        settings_.themeMode = ThemeMode::Light;
        saveSettings(settings_);
        startThemeAnimation(prev, static_cast<int>(settings_.themeMode));
        refreshTheme(true);
        break;
    }
    case ID_THEME_DARK: {
        const int prev = static_cast<int>(settings_.themeMode);
        settings_.themeMode = ThemeMode::Dark;
        saveSettings(settings_);
        startThemeAnimation(prev, static_cast<int>(settings_.themeMode));
        refreshTheme(true);
        break;
    }
    case ID_BACKDROP_SOLID:
    case ID_BACKDROP_MICA:
    case ID_BACKDROP_ACRYLIC: {
        if (!backdropSupported_) break;
        const BackdropMaterial nextMaterial = (id == ID_BACKDROP_SOLID)
            ? BackdropMaterial::Solid
            : ((id == ID_BACKDROP_MICA) ? BackdropMaterial::Mica : BackdropMaterial::Acrylic);
        if (settings_.backdropMaterial == nextMaterial && appliedDwmMaterial_ == nextMaterial && backdropApplied_) {
            break;
        }
        const int prev = static_cast<int>(settings_.backdropMaterial);
        settings_.backdropMaterial = nextMaterial;
        saveSettings(settings_);
        settingsBufClean_ = false;
        startBackdropAnimation(prev, static_cast<int>(nextMaterial));
        if (applyBackdropMaterial(nextMaterial)) {
            if (backdropAnimActive_) {
                backdropAnimLastQpc_ = qpcNow();
            }
            if (nextMaterial == BackdropMaterial::Solid) {
                showToast(tr(L"\u6750\u8D28\u5DF2\u5207\u6362\u4E3A\u7EAF\u8272", L"Material switched to Solid"));
            } else if (nextMaterial == BackdropMaterial::Mica) {
                showToast(tr(L"\u6750\u8D28\u5DF2\u5207\u6362\u4E3A\u4E91\u6BCD", L"Material switched to Mica"));
            } else {
                showToast(tr(L"\u6750\u8D28\u5DF2\u5207\u6362\u4E3A\u4E9A\u514B\u529B", L"Material switched to Acrylic"));
            }
        } else {
            stopBackdropAnimation();
            backdropAnimPos_ = 0.0;
            backdropAnimTarget_ = 0.0;
            backdropAnimFromIndex_ = 0;
        }
        break;
    }
    case ID_LANG_SYSTEM: {
        const int prev = static_cast<int>(settings_.languageMode);
        settings_.languageMode = LanguageMode::System;
        saveSettings(settings_);
        startLangAnimation(prev, static_cast<int>(settings_.languageMode));
        refreshLanguage();
        showToast(tr(L"\u8BED\u8A00\u5DF2\u8BBE\u4E3A\u8DDF\u968F\u7CFB\u7EDF", L"Language set to follow system"));
        break;
    }
    case ID_LANG_ZH: {
        const int prev = static_cast<int>(settings_.languageMode);
        settings_.languageMode = LanguageMode::Chinese;
        saveSettings(settings_);
        startLangAnimation(prev, static_cast<int>(settings_.languageMode));
        refreshLanguage();
        showToast(L"\u5DF2\u5207\u6362\u81F3\u4E2D\u6587");
        break;
    }
    case ID_LANG_EN: {
        const int prev = static_cast<int>(settings_.languageMode);
        settings_.languageMode = LanguageMode::English;
        saveSettings(settings_);
        startLangAnimation(prev, static_cast<int>(settings_.languageMode));
        refreshLanguage();
        showToast(L"Switched to English");
        break;
    }
    case ID_PREVIEW_POS_LEFT:
    case ID_PREVIEW_POS_RIGHT: {
        const PreviewPosition nextPos = (id == ID_PREVIEW_POS_LEFT)
            ? PreviewPosition::Left
            : PreviewPosition::Right;
        if (settings_.previewPosition == nextPos) {
            break;
        }
        const int prev = static_cast<int>(settings_.previewPosition);
        settings_.previewPosition = nextPos;
        saveSettings(settings_);
        settingsBufClean_ = false;
        startPreviewPosAnimation(prev, static_cast<int>(nextPos));
        if (settingsPage_ && !previewPosAnimActive_) {
            InvalidateRect(settingsPage_, nullptr, FALSE);
        }
        if (!settingsPageVisible_) {
            layoutWorkspacePanes(false);
            InvalidateRect(window_, nullptr, FALSE);
        }
        showToast(nextPos == PreviewPosition::Left
            ? tr(L"\u201C\u9884\u89C8\u201D\u6A21\u5757\u5DF2\u79FB\u81F3\u5DE6\u4FA7", L"Preview moved to left")
            : tr(L"\u201C\u9884\u89C8\u201D\u6A21\u5757\u5DF2\u79FB\u81F3\u53F3\u4FA7", L"Preview moved to right"));
        break;
    }
    case ID_RAIL_POS_LEFT:
    case ID_RAIL_POS_RIGHT:
    case ID_RAIL_POS_BOTTOM: {
        const RailPosition nextPos = (id == ID_RAIL_POS_LEFT)
            ? RailPosition::Left
            : ((id == ID_RAIL_POS_RIGHT) ? RailPosition::Right : RailPosition::Bottom);
        if (settings_.railPosition == nextPos) {
            break;
        }
        const int prev = static_cast<int>(settings_.railPosition);
        settings_.railPosition = nextPos;
        saveSettings(settings_);
        if (window_) KillTimer(window_, TIMER_RAIL_COLLAPSE);
        railHovered_ = false;
        railExpanded_ = false;
        railOverlayHoverId_ = 0;
        railOverlayPressId_ = 0;
        railExpandAnimTarget_ = 0.0;
        stopRailExpandAnimation(true);
        settingsBufClean_ = false;
        startRailPosAnimation(prev, static_cast<int>(nextPos));
        layout();
        if (railPosAnimActive_) {
            railPosAnimLastQpc_ = qpcNow();
        }
        if (nextPos == RailPosition::Left) {
            showToast(tr(L"\u201C\u60AC\u6D6E\u680F\u201D\u5DF2\u79FB\u81F3\u5DE6\u4FA7", L"Floating bar moved to left"));
        } else if (nextPos == RailPosition::Right) {
            showToast(tr(L"\u201C\u60AC\u6D6E\u680F\u201D\u5DF2\u79FB\u81F3\u53F3\u4FA7", L"Floating bar moved to right"));
        } else {
            showToast(tr(L"\u201C\u60AC\u6D6E\u680F\u201D\u5DF2\u79FB\u81F3\u5E95\u90E8", L"Floating bar moved to bottom"));
        }
        break;
    }
    case ID_VIEW_EDITOR:
        setViewMode(ViewMode::Editor);
        break;
    case ID_VIEW_SPLIT:
        setViewMode(ViewMode::Split);
        break;
    case ID_VIEW_PREVIEW:
        setViewMode(ViewMode::Preview);
        break;
    case ID_WIN_MIN:
        if (window_) PostMessageW(window_, WM_SYSCOMMAND, SC_MINIMIZE, 0);
        break;
    case ID_WIN_MAX:
        if (window_) PostMessageW(window_, WM_SYSCOMMAND, IsZoomed(window_) ? SC_RESTORE : SC_MAXIMIZE, 0);
        break;
    case ID_WIN_CLOSE:
        if (window_) PostMessageW(window_, WM_CLOSE, 0, 0);
        break;
    case ID_WRAP_TOGGLE:
        settings_.wordWrap = !settings_.wordWrap;
        saveSettings(settings_);
        sciSend(SCI_SETWRAPMODE, settings_.wordWrap ? SC_WRAP_WORD : SC_WRAP_NONE, 0);
        sciSend(SCI_SETHSCROLLBAR, settings_.wordWrap ? 0 : 1, 0);
        if (settings_.wordWrap) {
            releaseEditorNcDib();
        }
        updateEditorMargins();
        updatePaneScrollbar(ScrollPane::Editor, false);
        if (!settingsPageVisible_) {
            InvalidateRect(window_, nullptr, FALSE);
        }
        showToast(settings_.wordWrap
            ? tr(L"\u5DF2\u5F00\u542F\u81EA\u52A8\u6362\u884C", L"Word wrap enabled")
            : tr(L"\u5DF2\u5173\u95ED\u81EA\u52A8\u6362\u884C", L"Word wrap disabled"));
        startSwitchAnimation(wrapSwitchAnim_, settings_.wordWrap);
        break;
    case ID_SYNC_TOGGLE:
        settings_.syncScroll = !settings_.syncScroll;
        saveSettings(settings_);
        if (settings_.syncScroll) {
            syncPreviewToEditor(true);
            scheduleWindowedPreviewRecenterIfNeeded(editorTopDocLine());
        } else if (scrollSyncLeaderPane_ == static_cast<int>(ScrollPane::Editor) &&
                   previewSlideScheduler_.hasPending() &&
                   !previewSlideScheduler_.pendingRequest().fromDrag) {
            previewSlideScheduler_.clearPending();
            if (window_) KillTimer(window_, TIMER_WINDOWED_PREVIEW_SLIDE);
        }
        updateWorkspaceScrollbars(false);
        if (!settingsPageVisible_) {
            InvalidateRect(window_, nullptr, FALSE);
        }
        showToast(settings_.syncScroll
            ? tr(L"\u5DF2\u5F00\u542F\u53CC\u680F\u540C\u6B65\u6EDA\u52A8", L"Sync scroll enabled")
            : tr(L"\u5DF2\u5173\u95ED\u53CC\u680F\u540C\u6B65\u6EDA\u52A8", L"Sync scroll disabled"));
        startSwitchAnimation(syncSwitchAnim_, settings_.syncScroll);
        break;
    case ID_LINE_WIDTH_TOGGLE:
        settings_.limitLineWidth = !settings_.limitLineWidth;
        saveSettings(settings_);
        if (settings_.limitLineWidth) {
            draggingSplit_ = false;
            splitHovered_ = false;
            splitDragPending_ = false;
            vsyncClock_.clearActive(kVsyncSplitDrag);
            if (GetCapture() == window_) ReleaseCapture();
            if (splitDragCompositing_) {
                endSplitDragCompositing(false);
            }
            if (splitInteractiveResizeActive_) {
                splitInteractiveResizeActive_ = false;
                if (!inSizeMove_) {
                    endInteractivePaneResize();
                }
            }
        }
        if (preview_) {
            previewView_.setLimitLineWidth(settings_.limitLineWidth);
        }
        if (!settingsPageVisible_) {
            layoutWorkspacePanes(false);
            if (settings_.syncScroll) syncPreviewToEditor(false);
            updateWorkspaceScrollbars(false);
            InvalidateRect(window_, nullptr, FALSE);
        } else {
            updateEditorMargins();
        }
        showToast(settings_.limitLineWidth
            ? tr(L"\u5DF2\u5F00\u542F\u9650\u5236\u884C\u5BBD", L"Line width limit enabled")
            : tr(L"\u5DF2\u5173\u95ED\u9650\u5236\u884C\u5BBD", L"Line width limit disabled"));
        startSwitchAnimation(lineWidthSwitchAnim_, settings_.limitLineWidth);
        break;
    case ID_FONT_POPOVER:
        toggleTabDropdown();
        break;
    case ID_FONT_DEC:
        if (settings_.fontSizePt > 10) {
            applyFontSizePt(settings_.fontSizePt - 1, true);
        }
        break;
    case ID_FONT_INC:
        if (settings_.fontSizePt < 20) {
            applyFontSizePt(settings_.fontSizePt + 1, true);
        }
        break;
    case ID_FORMAT_H1: toggleHeadingLevel(1); break;
    case ID_FORMAT_H2: toggleHeadingLevel(2); break;
    case ID_FORMAT_BOLD: toggleWrapSelection("**", "**"); break;
    case ID_FORMAT_ITALIC: toggleWrapSelection("*", "*"); break;
    case ID_FORMAT_CODE: toggleWrapSelection("`", "`"); break;
    case ID_FORMAT_QUOTE: toggleQuoteLines(); break;
    case ID_FORMAT_UL: toggleBulletListLines(); break;
    case ID_FORMAT_LINK: insertMarkdownLink(); break;
    case ID_FORMAT_HR: insertBlock("\n---\n"); break;
    case ID_SYNTAX_TOGGLE: toggleSyntaxBarExpanded(); break;
    case ID_SYNTAX_OVERFLOW: showSyntaxOverflowMenu(); break;
    default:
        break;
    }
}

// ----------------------------------------------------------------------------
// [SECTION:FILE_IO_AND_EXTERNAL_IPC] Open/save/PDF COM dialogs and single-instance external file queue
// ----------------------------------------------------------------------------

bool Application::save(bool saveAs, std::wstring* exportedPdfName) {
    if (exportedPdfName) exportedPdfName->clear();
    TabState* tab = activeTabPtr();
    if (!tab) return false;
    if (restylePending_) {
        restyleEditor();
    }
    if (saveAs) return chooseFile(true, true, exportedPdfName);
    if (tab->path.empty()) return chooseFile(true, false, nullptr);
    std::string_view contentView = (tab->sciDoc != 0 && editor_) ? activeEditorView() : std::string_view(tab->document.utf8);
    if (contentView.empty() && editor_ && sciSend(SCI_GETTEXTLENGTH, 0, 0) > 0) {
        readEditor();
        contentView = tab->document.utf8;
    }
    std::wstring error;
    const bool writeOk = writeDocument(tab->path, contentView, tab->document.bom, error);
    if (tab->sciDoc != 0 && !tab->document.utf8.empty()) {
        std::string().swap(tab->document.utf8);
    }
    if (!writeOk) {
        PixelDialogSpec errSpec{tr(L"\u4FDD\u5B58\u5931\u8D25", L"Save Failed"), error, px::Icon::Info,
            tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
        showPixelDialog(window_, instance_, palette_, errSpec);
        return false;
    }
    tab->dirty = false;
    tab->savepointInvalid = false;
    tab->reusablePlaceholder = false;
    sciSend(SCI_SETSAVEPOINT, 0, 0);
    updateTitle();
    updateMetrics();
    layoutTabBar(true);
    InvalidateRect(window_, &railIslandRect_, FALSE);
    return true;
}

void Application::activateWindowFromExternalRequest() {
    if (!window_ || !IsWindow(window_)) return;
    if (IsIconic(window_)) {
        ShowWindow(window_, SW_RESTORE);
    } else if (!IsWindowVisible(window_)) {
        ShowWindow(window_, SW_SHOW);
    }
    BringWindowToTop(window_);
    SetForegroundWindow(window_);
}

// Invariant: Defers external WM_COPYDATA file opens while a modal dialog disables window_
// (WM_ENABLE re-posts WM_OPEN_EXTERNAL_FILES once the modal dialog closes).
void Application::processPendingExternalFiles() {
    if (!externalOpenReady_ || windowClosing_ || exportingPdf_ || isPixelMenuOpen() || !window_) return;
    if (!IsWindowEnabled(window_)) return;
    if (!pendingExternalActivate_ && pendingExternalFiles_.empty()) return;

    std::vector<std::wstring> batch;
    batch.swap(pendingExternalFiles_);
    const bool shouldActivate = pendingExternalActivate_;
    pendingExternalActivate_ = false;

    if (shouldActivate) {
        activateWindowFromExternalRequest();
    }
    if (batch.empty()) return;

    if (recordingAction_ != HotkeyAction::None) {
        cancelHotkeyRecording(true);
    }
    hideTabDropdown(false);
    hideFontPopover();
    hideTooltip();

    int openedCount = 0;
    bool lastSwitched = false;
    std::wstring lastName;
    for (const auto& path : batch) {
        if (windowClosing_) return;
        bool switched = false;
        if (openFile(path, &switched)) {
            ++openedCount;
            lastSwitched = switched;
            lastName = displayFileName();
        }
    }

    if (openedCount >= 1) {
        if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
        else if (pageAnimActive_ && settingsPageVisible_) pageEditSnapValid_ = false;
    }
    if (openedCount == 1) {
        showPage(false);
        showToast((lastSwitched
            ? std::wstring(tr(L"\u5DF2\u5207\u6362\u81F3 ", L"Switched to "))
            : std::wstring(tr(L"\u5DF2\u6253\u5F00 ", L"Opened "))) + lastName);
    } else if (openedCount > 1) {
        showPage(false);
        showToast(isEnglishUi()
            ? (L"Opened " + std::to_wstring(openedCount) + L" documents")
            : (L"\u5DF2\u6253\u5F00 " + std::to_wstring(openedCount) + L" \u4E2A\u6587\u6863"));
    }

    if (!windowClosing_ && (pendingExternalActivate_ || !pendingExternalFiles_.empty())) {
        PostMessageW(window_, WM_OPEN_EXTERNAL_FILES, 0, 0);
    }
}

bool Application::open() {
    return chooseFile(false);
}

bool Application::openFile(const std::wstring& selectedPath, bool* switchedExisting) {
    if (switchedExisting) *switchedExisting = false;
    const int existingIdx = findTabByPath(selectedPath);
    if (existingIdx >= 0) {
        activateTab(existingIdx, false);
        if (switchedExisting) *switchedExisting = true;
        return true;
    }

    Document data;
    std::wstring error;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const bool largeRead = GetFileAttributesExW(selectedPath.c_str(), GetFileExInfoStandard, &fad) &&
        ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow)) >
            kWindowedPreviewThresholdBytes;
    HCURSOR prevCursor = largeRead ? SetCursor(LoadCursorW(nullptr, IDC_WAIT)) : nullptr;
    const bool readOk = readDocument(selectedPath, data, error);
    if (largeRead) {
        SetCursor(prevCursor);
    }
    if (!readOk) {
        PixelDialogSpec errSpec{tr(L"\u6253\u5F00\u5931\u8D25", L"Open Failed"), error, px::Icon::Info,
            tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
        showPixelDialog(window_, instance_, palette_, errSpec);
        return false;
    }

    return applyOpenedDocument(selectedPath, std::move(data), nullptr, false, nullptr);
}

bool Application::applyOpenedDocument(
    const std::wstring& selectedPath,
    Document&& data,
    ParsedMarkdownDoc* preParsed,
    bool deferHeavyWork,
    uint64_t* outTabId,
    const std::vector<unsigned char>* preStyled) {
    if (outTabId) *outTabId = 0;
    const size_t preParsedLen = data.utf8.size();
    const uint64_t preParsedHash = (preParsed && *preParsed) ? hashMarkdownUtf8(data.utf8) : 0;

    auto scheduleDeferredPreview = [&](uint64_t tabId) {
        if (window_) {
            if (preview_ && preParsed && *preParsed) {
                pendingStartupPreviewTabId_ = tabId;
                pendingStartupPreviewLen_ = preParsedLen;
                pendingStartupPreviewHash_ = preParsedHash;
                pendingStartupPreviewDoc_ = std::move(*preParsed);
                PostMessageW(window_, WM_STARTUP_PREVIEW_READY, 0, 0);
            } else if (preview_) {
                previewView_.setLoadingPlaceholder(false);
                refreshPreview();
            }
        }
    };

    TabState* active = activeTabPtr();
    const bool reuseActive = active && active->reusablePlaceholder && !active->dirty && active->path.empty();
    if (reuseActive) {
        active->path = selectedPath;
        active->document.bom = data.bom;
        active->reusablePlaceholder = false;
        active->needsRestyle = true;
        active->caretPos = 0;
        active->anchorPos = 0;
        active->editorScrollPx = 0;
        active->editorTopDocLine = 0.0;
        active->hasSavedTopDocLine = false;
        active->editorXOffset = 0;
        active->previewScrollRatio = 0.0;
        active->approxBytes = data.utf8.size();
        active->largeFileNotified = false;
        active->cachedLabel.clear();
        active->cachedDpi = 0;
        tabLabelsDirty_ = true;
        initializing_ = true;
        setEditorText(data.utf8);
        if (active->sciDoc == 0) {
            active->document = std::move(data);
        } else {
            std::string().swap(active->document.utf8);
            std::string().swap(data.utf8);
        }
        if (preview_) previewView_.resetScroll();
        initializing_ = false;
        active->dirty = false;
        active->savepointInvalid = false;
        const uint64_t tabId = active->id;
        if (outTabId) *outTabId = tabId;
        restyleEditor(preStyled);
        updateEditorMargins();
        if (editor_) {
            InvalidateRect(editor_, nullptr, FALSE);
        }
        if (deferHeavyWork) {
            scheduleDeferredPreview(tabId);
        } else {
            refreshPreview();
        }
        updateTitle();
        updateMetrics();
        layoutTabBar(true);
        ensureActiveTabVisible();
        updateWorkspaceScrollbars(false);
        InvalidateRect(window_, &railIslandRect_, FALSE);
        return true;
    }

    const int newIdx = createNewTab(data.utf8, false, true, deferHeavyWork, preStyled);
    if (newIdx >= 0 && newIdx < static_cast<int>(tabs_.size())) {
        TabState& tab = tabs_[static_cast<size_t>(newIdx)];
        tab.path = selectedPath;
        tab.document.bom = data.bom;
        tab.cachedLabel.clear();
        tab.cachedDpi = 0;
        tabLabelsDirty_ = true;
        const uint64_t tabId = tab.id;
        if (outTabId) *outTabId = tabId;
        if (deferHeavyWork) {
            scheduleDeferredPreview(tabId);
        }
        updateTitle();
        updateMetrics();
        layoutTabBar(true);
        ensureActiveTabVisible();
    }
    return true;
}

bool Application::chooseFile(bool saveAs, bool allowPdf, std::wstring* exportedPdfName) {
    if (exportedPdfName) exportedPdfName->clear();
    if (exportingPdf_) return false;
    TabState* initTab = activeTabPtr();

    if (saveAs) {
        if (!initTab) return false;
        const uint64_t targetTabId = initTab->id;
        const std::wstring seedPath = initTab->path.empty() ? initTab->untitledName : initTab->path;

        std::wstring selectedPath;
        bool exportAsPdf = false;
        bool picked = false;

        runtime_.ensureCom();
        IFileSaveDialog* saveDlg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                IID_IFileSaveDialog, reinterpret_cast<void**>(&saveDlg))) && saveDlg) {
            DWORD opts = 0;
            if (SUCCEEDED(saveDlg->GetOptions(&opts))) {
                saveDlg->SetOptions(opts | FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
            }
            saveDlg->SetTitle(allowPdf
                ? tr(L"\u53E6\u5B58\u4E3A", L"Save As")
                : tr(L"\u4FDD\u5B58 Markdown \u6587\u4EF6", L"Save Markdown File"));

            const bool en = isEnglishUi();
            if (allowPdf) {
                const COMDLG_FILTERSPEC specs[] = {
                    {en ? L"Markdown Files (*.md;*.markdown)" : L"Markdown \u6587\u4EF6 (*.md;*.markdown)", L"*.md;*.markdown"},
                    {en ? L"PDF Document (*.pdf)" : L"PDF \u6587\u6863 (*.pdf)", L"*.pdf"},
                    {en ? L"Text Files (*.txt)" : L"\u6587\u672C\u6587\u4EF6 (*.txt)", L"*.txt"},
                    {en ? L"All Files (*.*)" : L"\u6240\u6709\u6587\u4EF6 (*.*)", L"*.*"},
                };
                saveDlg->SetFileTypes(static_cast<UINT>(std::size(specs)), specs);
            } else {
                const COMDLG_FILTERSPEC specs[] = {
                    {en ? L"Markdown Files (*.md;*.markdown)" : L"Markdown \u6587\u4EF6 (*.md;*.markdown)", L"*.md;*.markdown"},
                    {en ? L"Text Files (*.txt)" : L"\u6587\u672C\u6587\u4EF6 (*.txt)", L"*.txt"},
                    {en ? L"All Files (*.*)" : L"\u6240\u6709\u6587\u4EF6 (*.*)", L"*.*"},
                };
                saveDlg->SetFileTypes(static_cast<UINT>(std::size(specs)), specs);
            }
            saveDlg->SetFileTypeIndex(1);
            saveDlg->SetDefaultExtension(L"md");

            if (!seedPath.empty()) {
                const size_t slash = seedPath.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    const std::wstring folder = seedPath.substr(0, slash);
                    IShellItem* folderItem = nullptr;
                    if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr,
                            IID_IShellItem, reinterpret_cast<void**>(&folderItem))) && folderItem) {
                        saveDlg->SetFolder(folderItem);
                        folderItem->Release();
                    }
                    saveDlg->SetFileName(seedPath.substr(slash + 1).c_str());
                } else {
                    saveDlg->SetFileName(seedPath.c_str());
                }
            }

            const HRESULT showHr = saveDlg->Show(window_);
            if (SUCCEEDED(showHr)) {
                IShellItem* resultItem = nullptr;
                if (SUCCEEDED(saveDlg->GetResult(&resultItem)) && resultItem) {
                    PWSTR rawPath = nullptr;
                    if (SUCCEEDED(resultItem->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) && rawPath) {
                        selectedPath.assign(rawPath);
                        CoTaskMemFree(rawPath);
                        picked = true;
                        UINT filterIdx = 1;
                        if (allowPdf && SUCCEEDED(saveDlg->GetFileTypeIndex(&filterIdx)) && filterIdx == 2) {
                            exportAsPdf = true;
                        } else if (allowPdf && hasPdfExtension(selectedPath)) {
                            exportAsPdf = true;
                        }
                    }
                    resultItem->Release();
                }
            }
            saveDlg->Release();
            if (!picked) return false;
        // Fallback: If COM IFileSaveDialog fails to instantiate, load comdlg32.dll dynamically.
        } else {
            ScopedModule comdlg{LoadLibraryExW(L"comdlg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
            using GetSaveFileNameWFn = BOOL(WINAPI*)(LPOPENFILENAMEW);
            const auto getSaveFileName = loadSystemProc<GetSaveFileNameWFn>(comdlg.h, "GetSaveFileNameW");
            if (!getSaveFileName) return false;

            std::vector<wchar_t> buffer(32768, L'\0');
            if (!seedPath.empty()) wcsncpy_s(buffer.data(), buffer.size(), seedPath.c_str(), _TRUNCATE);
            OPENFILENAMEW dialog{};
            dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = window_;
            dialog.lpstrFilter = allowPdf
                ? (isEnglishUi() ? saveAsPdfFilterEn : saveAsPdfFilterZh)
                : (isEnglishUi() ? openFilterEn : openFilterZh);
            dialog.lpstrFile = buffer.data();
            dialog.nMaxFile = static_cast<DWORD>(buffer.size());
            dialog.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
            dialog.lpstrDefExt = L"md";
            dialog.lpstrTitle = allowPdf
                ? tr(L"\u53E6\u5B58\u4E3A", L"Save As")
                : tr(L"\u4FDD\u5B58 Markdown \u6587\u4EF6", L"Save Markdown File");
            if (!getSaveFileName(&dialog)) return false;
            selectedPath.assign(buffer.data());
            exportAsPdf = allowPdf && (dialog.nFilterIndex == 2 || hasPdfExtension(selectedPath));
        }

        int resolvedIdx = findTabById(targetTabId);
        if (resolvedIdx < 0) return false;
        auto acquireTargetContentView = [&](int idx, TabState*& outTab, std::string_view& outView) {
            outTab = &tabs_[static_cast<size_t>(idx)];
            const bool isActiveTarget = (idx == activeTab_);
            if (isActiveTarget && outTab->sciDoc != 0 && editor_) {
                outView = activeEditorView();
                if (outView.empty() && sciSend(SCI_GETTEXTLENGTH, 0, 0) > 0) {
                    readEditor();
                    outView = outTab->document.utf8;
                }
            } else {
                if (!isActiveTarget) ensureTabDocumentLoaded(*outTab);
                outView = outTab->document.utf8;
            }
        };

        if (exportAsPdf) {
            const TabState& sizeTab = tabs_[static_cast<size_t>(resolvedIdx)];
            const size_t approxSize = (resolvedIdx == activeTab_ && editor_)
                ? static_cast<size_t>(sciSend(SCI_GETTEXTLENGTH, 0, 0))
                : std::max(sizeTab.approxBytes, sizeTab.document.utf8.size());
            if (shouldUseWindowedPreview(approxSize)) {
                const double mb = static_cast<double>(approxSize) / (1024.0 * 1024.0);
                wchar_t sizeBuf[32]{};
                std::swprintf(sizeBuf, std::size(sizeBuf), L"%.1f MB", mb);
                const std::wstring body = isEnglishUi()
                    ? (L"This document is " + std::wstring(sizeBuf) +
                       L". Exporting a very large Markdown file to PDF may take a long time and consume substantial memory. Continue?")
                    : (L"\u5F53\u524D\u6587\u6863\u4F53\u79EF\u4E3A " + std::wstring(sizeBuf) +
                       L"\uFF0C\u5BFC\u51FA\u8D85\u5927 PDF \u53EF\u80FD\u8017\u65F6\u8F83\u957F\u5E76\u5360\u7528\u8F83\u591A\u5185\u5B58\u3002\u662F\u5426\u7EE7\u7EED\uFF1F");
                PixelDialogSpec warnSpec{
                    tr(L"\u5BFC\u51FA\u5927\u6587\u4EF6 PDF", L"Export Large PDF"),
                    body,
                    px::Icon::Info,
                    tr(L"\u7EE7\u7EED\u5BFC\u51FA", L"Export"),
                    {},
                    tr(L"\u53D6\u6D88", L"Cancel"),
                    true
                };
                if (showPixelDialog(window_, instance_, palette_, warnSpec) != DialogChoice::Primary) {
                    return false;
                }
            }

            // Re-resolve tab and acquire Scintilla buffer view AFTER modal dialog + PdfExportGuard
            // so nested messages during showPixelDialog cannot invalidate TabState* or contentView.
            resolvedIdx = findTabById(targetTabId);
            if (resolvedIdx < 0) return false;
            selectedPath = ensurePdfExtension(std::move(selectedPath));
            PdfExportOptions pdfOpts{};
            pdfOpts.outputPath = selectedPath;
            pdfOpts.documentTitle = tabDisplayName(resolvedIdx);
            pdfOpts.accentSeed = palette_.seed;
            pdfOpts.baseFontPt = settings_.fontSizePt;
            pdfOpts.fonts = resolvedFonts_;
            pdfOpts.englishUi = isEnglishUi();

            struct PdfExportGuard {
                Application* app;
                bool reenable = false;
                explicit PdfExportGuard(Application* a) : app(a) {
                    app->exportingPdf_ = true;
                    if (app->window_ && IsWindow(app->window_) && IsWindowEnabled(app->window_)) {
                        EnableWindow(app->window_, FALSE);
                        reenable = true;
                    }
                }
                ~PdfExportGuard() {
                    app->exportingPdf_ = false;
                    if (reenable && app->window_ && IsWindow(app->window_)) {
                        EnableWindow(app->window_, TRUE);
                        SetForegroundWindow(app->window_);
                    }
                    if (!app->windowClosing_ && app->window_ && IsWindow(app->window_) && IsWindowEnabled(app->window_)) {
                        bool hasStartupReady = false;
                        {
                            std::lock_guard<std::mutex> lock(app->startupIoMutex_);
                            hasStartupReady = !app->completedStartupFiles_.empty();
                        }
                        if (hasStartupReady) {
                            PostMessageW(app->window_, WM_STARTUP_FILE_READY, 0, 0);
                        }
                        if (app->externalOpenReady_ &&
                            (app->pendingExternalActivate_ || !app->pendingExternalFiles_.empty())) {
                            PostMessageW(app->window_, WM_OPEN_EXTERNAL_FILES, 0, 0);
                        }
                    }
                }
            } exportGuard(this);

            TabState* tab = nullptr;
            std::string_view contentView;
            acquireTargetContentView(resolvedIdx, tab, contentView);

            HCURSOR prevCursor = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
            std::wstring error;
            const bool ok = exportMarkdownToPdf(contentView, pdfOpts, error);
            const int postIdx = findTabById(targetTabId);
            if (postIdx >= 0) {
                TabState& postTab = tabs_[static_cast<size_t>(postIdx)];
                if (postTab.sciDoc != 0 && !postTab.document.utf8.empty()) {
                    std::string().swap(postTab.document.utf8);
                }
            }
            SetCursor(prevCursor);
            HeapCompact(GetProcessHeap(), 0);
            SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));

            if (!ok) {
                if (window_ && IsWindow(window_)) {
                    EnableWindow(window_, TRUE);
                    exportGuard.reenable = false;
                }
                PixelDialogSpec errSpec{tr(L"\u5BFC\u51FA PDF \u5931\u8D25", L"PDF Export Failed"), error, px::Icon::Info,
                    tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
                showPixelDialog(window_, instance_, palette_, errSpec);
                return false;
            }
            if (exportedPdfName) *exportedPdfName = extractFileName(selectedPath);
            return true;
        }

        // Guard against silently discarding unsaved edits in another open tab with the same target path.
        const std::wstring preTargetKey = canonicalFilePathKey(selectedPath);
        if (!preTargetKey.empty()) {
            bool hasDirtyDup = false;
            std::wstring dupName;
            for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
                if (i == resolvedIdx) continue;
                if (!tabs_[static_cast<size_t>(i)].dirty || tabs_[static_cast<size_t>(i)].path.empty()) continue;
                if (canonicalFilePathKey(tabs_[static_cast<size_t>(i)].path) == preTargetKey) {
                    hasDirtyDup = true;
                    dupName = tabDisplayName(i);
                    break;
                }
            }
            if (hasDirtyDup) {
                PixelDialogSpec dupSpec{
                    tr(L"\u8986\u76D6\u5DF2\u6253\u5F00\u7684\u672A\u4FDD\u5B58\u6807\u7B7E\u9875",
                       L"Overwrite Open Unsaved Tab"),
                    isEnglishUi()
                        ? (L"Another tab (" + dupName + L") already has this file open with unsaved changes. "
                           L"Saving here will close that tab and discard its unsaved edits. Continue?")
                        : (L"\u53E6\u4E00\u4E2A\u6807\u7B7E\u9875\uFF08" + dupName +
                           L"\uFF09\u5DF2\u6253\u5F00\u6B64\u6587\u4EF6\u4E14\u5305\u542B\u672A\u4FDD\u5B58\u7684\u4FEE\u6539\u3002"
                           L"\u7EE7\u7EED\u53E6\u5B58\u4E3A\u5C06\u5173\u95ED\u8BE5\u6807\u7B7E\u9875\u5E76\u4E22\u5F03\u5176\u672A\u4FDD\u5B58\u5185\u5BB9\uFF0C\u662F\u5426\u7EE7\u7EED\uFF1F"),
                    px::Icon::Info,
                    tr(L"\u8986\u76D6\u5E76\u4E22\u5F03", L"Overwrite & Discard"),
                    {},
                    tr(L"\u53D6\u6D88", L"Cancel"),
                    true};
                if (showPixelDialog(window_, instance_, palette_, dupSpec) != DialogChoice::Primary) {
                    return false;
                }
                resolvedIdx = findTabById(targetTabId);
                if (resolvedIdx < 0) return false;
            }
        }

        TabState* tab = nullptr;
        std::string_view contentView;
        acquireTargetContentView(resolvedIdx, tab, contentView);

        std::wstring error;
        const bool writeOk = writeDocument(selectedPath, contentView, tab->document.bom, error);
        if (tab->sciDoc != 0 && !tab->document.utf8.empty()) {
            std::string().swap(tab->document.utf8);
        }
        if (!writeOk) {
            PixelDialogSpec errSpec{tr(L"\u4FDD\u5B58\u5931\u8D25", L"Save Failed"), error, px::Icon::Info,
                tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
            showPixelDialog(window_, instance_, palette_, errSpec);
            return false;
        }
        int afterWriteIdx = findTabById(targetTabId);
        if (afterWriteIdx < 0) return true;
        {
            TabState& savedTab = tabs_[static_cast<size_t>(afterWriteIdx)];
            savedTab.path = selectedPath;
            savedTab.dirty = false;
            savedTab.savepointInvalid = false;
            savedTab.reusablePlaceholder = false;
            savedTab.cachedLabel.clear();
            savedTab.cachedDpi = 0;
            if (editor_ && savedTab.sciDoc != 0) {
                if (afterWriteIdx == activeTab_) {
                    sciSend(SCI_SETSAVEPOINT, 0, 0);
                } else {
                    const intptr_t activeDoc = (activeTab_ >= 0 && activeTab_ < static_cast<int>(tabs_.size()))
                        ? tabs_[static_cast<size_t>(activeTab_)].sciDoc : 0;
                    const intptr_t prevCaret = static_cast<intptr_t>(sciSend(SCI_GETCURRENTPOS, 0, 0));
                    const intptr_t prevAnchor = static_cast<intptr_t>(sciSend(SCI_GETANCHOR, 0, 0));
                    const int prevScrollPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
                    const double prevTopDocLine = editorDocLineAtScrollPx(prevScrollPx);
                    const int prevXOffset = static_cast<int>(sciSend(SCI_GETXOFFSET, 0, 0));
                    initializing_ = true;
                    syncingScroll_ = true;
                    sciSend(SCI_SETDOCPOINTER, 0, savedTab.sciDoc);
                    sciSend(SCI_SETSAVEPOINT, 0, 0);
                    if (activeDoc != 0) {
                        sciSend(SCI_SETDOCPOINTER, 0, activeDoc);
                        restoreEditorSelectionAndScroll(prevAnchor, prevCaret, true, prevTopDocLine, prevScrollPx, prevXOffset);
                    }
                    initializing_ = false;
                    syncingScroll_ = false;
                }
            }
        }
        const std::wstring targetKey = canonicalFilePathKey(selectedPath);
        bool reboundActive = false;
        if (!targetKey.empty()) {
            for (int i = static_cast<int>(tabs_.size()) - 1; i >= 0; --i) {
                if (i == afterWriteIdx) continue;
                if (tabs_[static_cast<size_t>(i)].path.empty()) continue;
                if (canonicalFilePathKey(tabs_[static_cast<size_t>(i)].path) != targetKey) continue;
                const intptr_t dupDoc = tabs_[static_cast<size_t>(i)].sciDoc;
                if (i == activeTab_ && editor_) {
                    const intptr_t keepDoc = tabs_[static_cast<size_t>(afterWriteIdx)].sciDoc;
                    initializing_ = true;
                    sciSend(SCI_SETDOCPOINTER, 0, keepDoc);
                    initializing_ = false;
                    reboundActive = true;
                }
                if (editor_ && dupDoc != 0) {
                    sciSend(SCI_RELEASEDOCUMENT, 0, dupDoc);
                }
                tabs_.erase(tabs_.begin() + i);
                if (i < afterWriteIdx) --afterWriteIdx;
                if (i < activeTab_) --activeTab_;
                else if (i == activeTab_) activeTab_ = afterWriteIdx;
            }
        }
        tabLabelsDirty_ = true;
        if (reboundActive) {
            bindTabToEditor(activeTab_);
        }
        updateTitle();
        updateMetrics();
        layoutTabBar(true);
        ensureActiveTabVisible();
        InvalidateRect(window_, &railIslandRect_, FALSE);
        return true;
    }

    runtime_.ensureCom();
    std::vector<std::wstring> selectedFiles;
    IFileOpenDialog* openDlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
            IID_IFileOpenDialog, reinterpret_cast<void**>(&openDlg))) && openDlg) {
        DWORD opts = 0;
        if (SUCCEEDED(openDlg->GetOptions(&opts))) {
            openDlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
        }
        openDlg->SetTitle(tr(L"\u6253\u5F00 Markdown \u6587\u4EF6", L"Open Markdown File"));
        const bool en = isEnglishUi();
        const COMDLG_FILTERSPEC specs[] = {
            {en ? L"Markdown Files (*.md;*.markdown;*.mdown;*.mkd)" : L"Markdown \u6587\u4EF6 (*.md;*.markdown;*.mdown;*.mkd)", L"*.md;*.markdown;*.mdown;*.mkd"},
            {en ? L"Text Files (*.txt)" : L"\u6587\u672C\u6587\u4EF6 (*.txt)", L"*.txt"},
            {en ? L"All Files (*.*)" : L"\u6240\u6709\u6587\u4EF6 (*.*)", L"*.*"},
        };
        openDlg->SetFileTypes(static_cast<UINT>(std::size(specs)), specs);
        openDlg->SetFileTypeIndex(1);
        openDlg->SetDefaultExtension(L"md");

        if (SUCCEEDED(openDlg->Show(window_))) {
            IShellItemArray* results = nullptr;
            if (SUCCEEDED(openDlg->GetResults(&results)) && results) {
                DWORD count = 0;
                if (SUCCEEDED(results->GetCount(&count))) {
                    selectedFiles.reserve(count);
                    for (DWORD i = 0; i < count; ++i) {
                        IShellItem* item = nullptr;
                        if (SUCCEEDED(results->GetItemAt(i, &item)) && item) {
                            PWSTR rawPath = nullptr;
                            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) && rawPath) {
                                selectedFiles.emplace_back(rawPath);
                                CoTaskMemFree(rawPath);
                            }
                            item->Release();
                        }
                    }
                }
                results->Release();
            }
        }
        openDlg->Release();
    // Fallback: If COM IFileOpenDialog fails to instantiate, fall back to GetOpenFileNameW.
    } else {
        ScopedModule comdlg{LoadLibraryExW(L"comdlg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
        using GetOpenFileNameWFn = BOOL(WINAPI*)(LPOPENFILENAMEW);
        const auto getOpenFileName = loadSystemProc<GetOpenFileNameWFn>(comdlg.h, "GetOpenFileNameW");
        if (!getOpenFileName) return false;

        std::vector<wchar_t> buffer(32768, L'\0');
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = window_;
        dialog.lpstrFilter = isEnglishUi() ? openFilterEn : openFilterZh;
        dialog.lpstrFile = buffer.data();
        dialog.nMaxFile = static_cast<DWORD>(buffer.size());
        dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_NOCHANGEDIR;
        dialog.lpstrDefExt = L"md";
        dialog.lpstrTitle = tr(L"\u6253\u5F00 Markdown \u6587\u4EF6", L"Open Markdown File");
        if (!getOpenFileName(&dialog)) return false;

        const wchar_t* p = buffer.data();
        const std::wstring first(p);
        p += first.size() + 1;
        if (*p == L'\0') {
            selectedFiles.push_back(first);
        } else {
            while (*p != L'\0') {
                const std::wstring name(p);
                p += name.size() + 1;
                std::wstring full = first;
                if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full.push_back(L'\\');
                full += name;
                selectedFiles.push_back(std::move(full));
            }
        }
    }

    if (selectedFiles.empty()) return false;
    bool anyOpened = false;
    for (const auto& path : selectedFiles) {
        if (!path.empty() && openFile(path)) anyOpened = true;
    }
    return anyOpened;
}

// ----------------------------------------------------------------------------
// [SECTION:MARKDOWN_EDITING_AND_SCROLL_SYNC] Markdown inline/block edits and bidirectional scroll sync
// ----------------------------------------------------------------------------

bool Application::ensureEditorReadyForEdit(bool switchFromPreview) {
    if (!editor_) return false;
    if (settingsPageVisible_) {
        if (!switchFromPreview) return false;
        showPage(false, false);
    }
    if (pageAnimActive_) {
        stopPageAnimation(true, true);
    }
    if (settings_.viewMode == ViewMode::Preview) {
        if (!switchFromPreview) return false;
        setViewMode((lastEditViewMode_ == ViewMode::Preview) ? ViewMode::Split : lastEditViewMode_);
    }
    return true;
}

void Application::deleteSelectedLines() {
    if (!ensureEditorReadyForEdit(false)) return;
    const auto selStart = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = sciSend(SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = sciSend(SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = sciSend(SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == sciSend(SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    const auto lineCount = sciSend(SCI_GETLINECOUNT, 0, 0);
    const auto docLen = sciSend(SCI_GETTEXTLENGTH, 0, 0);
    auto delStart = sciSend(SCI_POSITIONFROMLINE, firstLine, 0);
    auto delEnd = (lastLine + 1 < lineCount)
        ? sciSend(SCI_POSITIONFROMLINE, lastLine + 1, 0)
        : docLen;
    if (lastLine + 1 >= lineCount && firstLine > 0) {
        delStart = sciSend(SCI_GETLINEENDPOSITION, firstLine - 1, 0);
    }
    sciSend(SCI_SETTARGETSTART, static_cast<WPARAM>(delStart), 0);
    sciSend(SCI_SETTARGETEND, static_cast<WPARAM>(delEnd), 0);
    sciSend(SCI_REPLACETARGET, 0, reinterpret_cast<LPARAM>(""));
    const auto nextPos = std::min(delStart, static_cast<LRESULT>(sciSend(SCI_GETTEXTLENGTH, 0, 0)));
    sciSend(SCI_GOTOPOS, static_cast<WPARAM>(nextPos), 0);
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::indentSelection(bool indent) {
    if (!ensureEditorReadyForEdit(false)) return;
    const auto selStart = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = sciSend(SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = sciSend(SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = sciSend(SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == sciSend(SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    LRESULT firstDelta = 0;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const auto lineStart = sciSend(SCI_POSITIONFROMLINE, line, 0);
        const auto lineEnd = sciSend(SCI_GETLINEENDPOSITION, line, 0);
        if (indent) {
            sciSend(SCI_INSERTTEXT, static_cast<WPARAM>(lineStart), reinterpret_cast<LPARAM>("\t"));
            if (line == firstLine) firstDelta = 1;
        } else if (lineEnd > lineStart) {
            const char firstCh = static_cast<char>(sciSend(SCI_GETCHARAT, static_cast<WPARAM>(lineStart), 0));
            LRESULT removeLen = 0;
            if (firstCh == '\t') {
                removeLen = 1;
            } else if (firstCh == ' ') {
                while (removeLen < 4 && lineStart + removeLen < lineEnd &&
                       static_cast<char>(sciSend(SCI_GETCHARAT, static_cast<WPARAM>(lineStart + removeLen), 0)) == ' ') {
                    ++removeLen;
                }
            }
            if (removeLen > 0) {
                sciSend(SCI_SETTARGETSTART, static_cast<WPARAM>(lineStart), 0);
                sciSend(SCI_SETTARGETEND, static_cast<WPARAM>(lineStart + removeLen), 0);
                sciSend(SCI_REPLACETARGET, 0, reinterpret_cast<LPARAM>(""));
                if (line == firstLine) firstDelta = -removeLen;
            }
        }
    }
    if (firstLine == lastLine && selStart == selEnd) {
        const auto newStart = sciSend(SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = sciSend(SCI_GETLINEENDPOSITION, firstLine, 0);
        const auto caret = std::clamp(selStart + firstDelta, newStart, newEnd);
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(caret), 0);
    } else {
        const auto newStart = sciSend(SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = sciSend(SCI_GETLINEENDPOSITION, lastLine, 0);
        sciSend(SCI_SETSEL, static_cast<WPARAM>(newStart), static_cast<LPARAM>(newEnd));
    }
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// Toggles inline Markdown delimiters around selection (or inserts empty pair),
// distinguishing *italic* from **bold** and optionally unwrapping <!-- HTML comments -->.
void Application::toggleWrapSelection(std::string_view prefix, std::string_view suffix, bool unwrapHtmlComment) {
    if (!ensureEditorReadyForEdit(true)) return;

    const auto docLen = sciSend(SCI_GETTEXTLENGTH, 0, 0);
    const auto start = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto end = sciSend(SCI_GETSELECTIONEND, 0, 0);
    std::string sel;
    if (end > start) {
        const auto len = static_cast<size_t>(end - start);
        sel.assign(len + 1, '\0');
        sciSend(SCI_GETSELTEXT, 0, reinterpret_cast<LPARAM>(sel.data()));
        sel.resize(len);
    }

    auto charAt = [&](LRESULT pos) -> char {
        return static_cast<char>(sciSend(SCI_GETCHARAT, static_cast<WPARAM>(pos), 0));
    };

    auto matchesAt = [&](LRESULT pos, std::string_view token) -> bool {
        if (pos < 0 || pos + static_cast<LRESULT>(token.size()) > docLen) return false;
        for (size_t i = 0; i < token.size(); ++i) {
            if (charAt(pos + static_cast<LRESULT>(i)) != token[i]) return false;
        }
        return true;
    };

    auto isBoldNotItalic = [&](LRESULT leftPos, LRESULT rightPos) -> bool {
        if (prefix != "*" || suffix != "*") return false;
        int leftStars = 0;
        while (leftPos - 1 - leftStars >= 0 && charAt(leftPos - 1 - leftStars) == '*') ++leftStars;
        int rightStars = 0;
        while (rightPos + rightStars < docLen && charAt(rightPos + rightStars) == '*') ++rightStars;
        return leftStars == 2 && rightStars == 2;
    };

    sciSend(SCI_BEGINUNDOACTION, 0, 0);

    if (unwrapHtmlComment) {
        if (sel.size() >= 7 && sel.rfind("<!--", 0) == 0 && sel.compare(sel.size() - 3, 3, "-->") == 0) {
            std::string inner = sel.substr(4, sel.size() - 7);
            if (!inner.empty() && inner.front() == ' ' && inner.back() == ' ' && inner.size() >= 2) {
                inner = inner.substr(1, inner.size() - 2);
            }
            sciSend(SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(inner.c_str()));
            sciSend(SCI_SETSEL, static_cast<WPARAM>(start),
                static_cast<LPARAM>(start + static_cast<LRESULT>(inner.size())));
            sciSend(SCI_ENDUNDOACTION, 0, 0);
            SetFocus(editor_);
            return;
        }
        if (matchesAt(start - 4, "<!--") && matchesAt(end, "-->")) {
            sciSend(SCI_SETTARGETSTART, static_cast<WPARAM>(start - 4), 0);
            sciSend(SCI_SETTARGETEND, static_cast<WPARAM>(end + 3), 0);
            sciSend(SCI_REPLACETARGET, static_cast<WPARAM>(sel.size()), reinterpret_cast<LPARAM>(sel.data()));
            sciSend(SCI_SETSEL, static_cast<WPARAM>(start - 4),
                static_cast<LPARAM>(start - 4 + static_cast<LRESULT>(sel.size())));
            sciSend(SCI_ENDUNDOACTION, 0, 0);
            SetFocus(editor_);
            return;
        }
    }

    const LRESULT preLen = static_cast<LRESULT>(prefix.size());
    const LRESULT sufLen = static_cast<LRESULT>(suffix.size());

    bool selHasMarkers = sel.size() >= prefix.size() + suffix.size() &&
        sel.compare(0, prefix.size(), prefix) == 0 &&
        sel.compare(sel.size() - suffix.size(), suffix.size(), suffix) == 0;
    if (selHasMarkers && prefix == "*" && suffix == "*" && sel.size() >= 4 &&
        sel[0] == '*' && sel[1] == '*' && sel[sel.size() - 1] == '*' && sel[sel.size() - 2] == '*' &&
        !(sel.size() >= 6 && sel[2] == '*' && sel[sel.size() - 3] == '*')) {
        selHasMarkers = false;
    }
    if (selHasMarkers) {
        const std::string inner = sel.substr(prefix.size(), sel.size() - prefix.size() - suffix.size());
        sciSend(SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(inner.c_str()));
        sciSend(SCI_SETSEL, static_cast<WPARAM>(start),
            static_cast<LPARAM>(start + static_cast<LRESULT>(inner.size())));
        sciSend(SCI_ENDUNDOACTION, 0, 0);
        SetFocus(editor_);
        return;
    }

    if (matchesAt(start - preLen, prefix) && matchesAt(end, suffix) && !isBoldNotItalic(start, end)) {
        sciSend(SCI_SETTARGETSTART, static_cast<WPARAM>(start - preLen), 0);
        sciSend(SCI_SETTARGETEND, static_cast<WPARAM>(end + sufLen), 0);
        sciSend(SCI_REPLACETARGET, static_cast<WPARAM>(sel.size()), reinterpret_cast<LPARAM>(sel.data()));
        sciSend(SCI_SETSEL, static_cast<WPARAM>(start - preLen),
            static_cast<LPARAM>(start - preLen + static_cast<LRESULT>(sel.size())));
        sciSend(SCI_ENDUNDOACTION, 0, 0);
        SetFocus(editor_);
        return;
    }

    std::string replacement;
    replacement.reserve(prefix.size() + sel.size() + suffix.size());
    replacement.append(prefix);
    replacement.append(sel);
    replacement.append(suffix);
    sciSend(SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(replacement.c_str()));
    const LRESULT selStart = start + preLen;
    const LRESULT selEnd = selStart + static_cast<LRESULT>(sel.size());
    sciSend(SCI_SETSEL, static_cast<WPARAM>(selStart), static_cast<LPARAM>(selEnd));
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::insertMarkdownLink() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto start = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto end = sciSend(SCI_GETSELECTIONEND, 0, 0);
    std::string sel;
    if (end > start) {
        const auto len = static_cast<size_t>(end - start);
        sel.assign(len + 1, '\0');
        sciSend(SCI_GETSELTEXT, 0, reinterpret_cast<LPARAM>(sel.data()));
        sel.resize(len);
    }

    const bool looksLikeUrl = (sel.rfind("http://", 0) == 0 || sel.rfind("https://", 0) == 0) &&
        sel.find_first_of(" \t\r\n") == std::string::npos;

    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    if (looksLikeUrl) {
        const std::string rep = "[](" + sel + ")";
        sciSend(SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(rep.c_str()));
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(start + 1), 0);
    } else if (!sel.empty()) {
        const std::string rep = "[" + sel + "]()";
        sciSend(SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(rep.c_str()));
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(start + 1 + static_cast<LRESULT>(sel.size()) + 2), 0);
    } else {
        sciSend(SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>("[]()"));
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(start + 1), 0);
    }
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

namespace {

std::string readScintillaLine(HWND editor, LRESULT line) {
    const auto start = SendMessageW(editor, SCI_POSITIONFROMLINE, static_cast<WPARAM>(line), 0);
    const auto end = SendMessageW(editor, SCI_GETLINEENDPOSITION, static_cast<WPARAM>(line), 0);
    if (end <= start) return {};
    const auto fullLen = SendMessageW(editor, SCI_LINELENGTH, static_cast<WPARAM>(line), 0);
    if (fullLen <= 0) return {};
    std::string buf(static_cast<size_t>(fullLen) + 1, '\0');
    SendMessageW(editor, SCI_GETLINE, static_cast<WPARAM>(line), reinterpret_cast<LPARAM>(buf.data()));
    buf.resize(static_cast<size_t>(end - start));
    return buf;
}

void writeScintillaLine(HWND editor, LRESULT line, const std::string& content) {
    const auto start = SendMessageW(editor, SCI_POSITIONFROMLINE, static_cast<WPARAM>(line), 0);
    const auto end = SendMessageW(editor, SCI_GETLINEENDPOSITION, static_cast<WPARAM>(line), 0);
    SendMessageW(editor, SCI_SETTARGETSTART, static_cast<WPARAM>(start), 0);
    SendMessageW(editor, SCI_SETTARGETEND, static_cast<WPARAM>(end), 0);
    SendMessageW(editor, SCI_REPLACETARGET, static_cast<WPARAM>(content.size()), reinterpret_cast<LPARAM>(content.data()));
}

size_t leadingIndentLen(std::string_view line) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    return i;
}

size_t orderedMarkerLen(std::string_view sv) {
    size_t i = 0;
    while (i < sv.size() && sv[i] >= '0' && sv[i] <= '9') ++i;
    if (i > 0 && i + 1 < sv.size() && sv[i] == '.' && sv[i + 1] == ' ') {
        return i + 2;
    }
    return 0;
}

size_t bulletMarkerLen(std::string_view sv) {
    if (sv.size() >= 2 && (sv[0] == '-' || sv[0] == '*' || sv[0] == '+') && sv[1] == ' ') {
        return 2;
    }
    return 0;
}

}

void Application::toggleHeadingLevel(int level) {
    if (level < 1 || level > 6 || !ensureEditorReadyForEdit(true)) return;
    const auto selStart = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = sciSend(SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = sciSend(SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = sciSend(SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == sciSend(SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    const std::string targetPrefix(static_cast<size_t>(level), '#');
    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    LRESULT singleDelta = 0;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const std::string text = readScintillaLine(editor_, line);
        const size_t indent = leadingIndentLen(text);
        size_t hashes = 0;
        while (indent + hashes < text.size() && hashes < 6 && text[indent + hashes] == '#') {
            ++hashes;
        }
        const bool isHeading = hashes >= 1 &&
            (indent + hashes == text.size() || text[indent + hashes] == ' ');

        std::string next;
        if (isHeading) {
            size_t bodyStart = indent + hashes;
            if (bodyStart < text.size() && text[bodyStart] == ' ') ++bodyStart;
            if (static_cast<int>(hashes) == level) {
                next = text.substr(0, indent) + text.substr(bodyStart);
            } else {
                next = text.substr(0, indent) + targetPrefix + " " + text.substr(bodyStart);
            }
        } else {
            next = text.substr(0, indent) + targetPrefix + " " + text.substr(indent);
        }
        if (line == firstLine) {
            singleDelta = static_cast<LRESULT>(next.size()) - static_cast<LRESULT>(text.size());
        }
        writeScintillaLine(editor_, line, next);
    }

    if (firstLine == lastLine && selStart == selEnd) {
        const auto newStart = sciSend(SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = sciSend(SCI_GETLINEENDPOSITION, firstLine, 0);
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        sciSend(SCI_SETSEL,
            static_cast<WPARAM>(sciSend(SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(sciSend(SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::toggleQuoteLines() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto selStart = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = sciSend(SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = sciSend(SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = sciSend(SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == sciSend(SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    bool allQuoted = true;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const std::string text = readScintillaLine(editor_, line);
        const size_t indent = leadingIndentLen(text);
        if (indent >= text.size() || text[indent] != '>') {
            allQuoted = false;
            break;
        }
    }

    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    LRESULT singleDelta = 0;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const std::string text = readScintillaLine(editor_, line);
        const size_t indent = leadingIndentLen(text);
        std::string next;
        if (allQuoted) {
            size_t body = indent + 1;
            if (body < text.size() && text[body] == ' ') ++body;
            next = text.substr(0, indent) + text.substr(body);
        } else {
            next = text.substr(0, indent) + "> " + text.substr(indent);
        }
        if (line == firstLine) {
            singleDelta = static_cast<LRESULT>(next.size()) - static_cast<LRESULT>(text.size());
        }
        writeScintillaLine(editor_, line, next);
    }

    if (firstLine == lastLine && selStart == selEnd) {
        const auto newStart = sciSend(SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = sciSend(SCI_GETLINEENDPOSITION, firstLine, 0);
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        sciSend(SCI_SETSEL,
            static_cast<WPARAM>(sciSend(SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(sciSend(SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::toggleBulletListLines() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto selStart = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = sciSend(SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = sciSend(SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = sciSend(SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == sciSend(SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    bool allBullets = true;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const std::string text = readScintillaLine(editor_, line);
        const size_t indent = leadingIndentLen(text);
        if (bulletMarkerLen(std::string_view(text).substr(indent)) == 0) {
            allBullets = false;
            break;
        }
    }

    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    LRESULT singleDelta = 0;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const std::string text = readScintillaLine(editor_, line);
        const size_t indent = leadingIndentLen(text);
        const std::string_view rest = std::string_view(text).substr(indent);
        std::string next;
        if (allBullets) {
            const size_t bLen = bulletMarkerLen(rest);
            next = text.substr(0, indent) + std::string(rest.substr(bLen));
        } else if (const size_t oLen = orderedMarkerLen(rest); oLen > 0) {
            next = text.substr(0, indent) + "- " + std::string(rest.substr(oLen));
        } else if (bulletMarkerLen(rest) > 0) {
            next = text;
        } else {
            next = text.substr(0, indent) + "- " + std::string(rest);
        }
        if (line == firstLine) {
            singleDelta = static_cast<LRESULT>(next.size()) - static_cast<LRESULT>(text.size());
        }
        writeScintillaLine(editor_, line, next);
    }

    if (firstLine == lastLine && selStart == selEnd) {
        const auto newStart = sciSend(SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = sciSend(SCI_GETLINEENDPOSITION, firstLine, 0);
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        sciSend(SCI_SETSEL,
            static_cast<WPARAM>(sciSend(SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(sciSend(SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::toggleOrderedListLines() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto selStart = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = sciSend(SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = sciSend(SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = sciSend(SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == sciSend(SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    bool allOrdered = true;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const std::string text = readScintillaLine(editor_, line);
        const size_t indent = leadingIndentLen(text);
        if (orderedMarkerLen(std::string_view(text).substr(indent)) == 0) {
            allOrdered = false;
            break;
        }
    }

    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    LRESULT singleDelta = 0;
    int num = 1;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const std::string text = readScintillaLine(editor_, line);
        const size_t indent = leadingIndentLen(text);
        const std::string_view rest = std::string_view(text).substr(indent);
        std::string next;
        if (allOrdered) {
            const size_t oLen = orderedMarkerLen(rest);
            next = text.substr(0, indent) + std::string(rest.substr(oLen));
        } else {
            size_t stripLen = orderedMarkerLen(rest);
            if (stripLen == 0) stripLen = bulletMarkerLen(rest);
            next = text.substr(0, indent) + std::to_string(num++) + ". " + std::string(rest.substr(stripLen));
        }
        if (line == firstLine) {
            singleDelta = static_cast<LRESULT>(next.size()) - static_cast<LRESULT>(text.size());
        }
        writeScintillaLine(editor_, line, next);
    }

    if (firstLine == lastLine && selStart == selEnd) {
        const auto newStart = sciSend(SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = sciSend(SCI_GETLINEENDPOSITION, firstLine, 0);
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        sciSend(SCI_SETSEL,
            static_cast<WPARAM>(sciSend(SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(sciSend(SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::toggleCheckboxLines() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto selStart = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = sciSend(SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = sciSend(SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = sciSend(SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == sciSend(SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    LRESULT singleDelta = 0;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const std::string text = readScintillaLine(editor_, line);
        const size_t indent = leadingIndentLen(text);
        const std::string_view rest = std::string_view(text).substr(indent);
        size_t markerLen = bulletMarkerLen(rest);
        if (markerLen == 0) markerLen = orderedMarkerLen(rest);

        std::string next;
        if (markerLen > 0) {
            const std::string_view afterMarker = rest.substr(markerLen);
            if (afterMarker.size() >= 3 && afterMarker[0] == '[' && afterMarker[2] == ']' &&
                (afterMarker.size() == 3 || afterMarker[3] == ' ')) {
                const char nextState = (afterMarker[1] == ' ') ? 'x' : ' ';
                const std::string_view tail = (afterMarker.size() >= 4) ? afterMarker.substr(4) : std::string_view{};
                next = text.substr(0, indent + markerLen) + "[" + nextState + "] " + std::string(tail);
            } else {
                next = text.substr(0, indent + markerLen) + "[ ] " + std::string(afterMarker);
            }
        } else {
            next = text.substr(0, indent) + "- [ ] " + std::string(rest);
        }
        if (line == firstLine) {
            singleDelta = static_cast<LRESULT>(next.size()) - static_cast<LRESULT>(text.size());
        }
        writeScintillaLine(editor_, line, next);
    }

    if (firstLine == lastLine && selStart == selEnd) {
        const auto newStart = sciSend(SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = sciSend(SCI_GETLINEENDPOSITION, firstLine, 0);
        sciSend(SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        sciSend(SCI_SETSEL,
            static_cast<WPARAM>(sciSend(SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(sciSend(SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::insertCodeBlock() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto start = sciSend(SCI_GETSELECTIONSTART, 0, 0);
    const auto end = sciSend(SCI_GETSELECTIONEND, 0, 0);
    std::string sel;
    if (end > start) {
        const auto len = static_cast<size_t>(end - start);
        sel.assign(len + 1, '\0');
        sciSend(SCI_GETSELTEXT, 0, reinterpret_cast<LPARAM>(sel.data()));
        sel.resize(len);
    }

    const auto line = sciSend(SCI_LINEFROMPOSITION, start, 0);
    const auto lineStart = sciSend(SCI_POSITIONFROMLINE, line, 0);
    const bool needLeadNl = (start > lineStart);
    const std::string lead = needLeadNl ? "\n" : "";

    sciSend(SCI_BEGINUNDOACTION, 0, 0);
    const std::string block = lead + "```\n" + sel + "\n```";
    sciSend(SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(block.c_str()));
    sciSend(SCI_GOTOPOS, static_cast<WPARAM>(start + static_cast<LRESULT>(lead.size()) + 3), 0);
    sciSend(SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::insertBlock(std::string_view value) {
    if (!ensureEditorReadyForEdit(true)) return;
    const std::string text(value);
    sciSend(SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(text.c_str()));
    SetFocus(editor_);
}

double Application::editorDocLineAtScrollPx(int scrollPx) const {
    if (!editor_ || scrollPx <= 0) return 0.0;
    const int lineH = std::max(1, static_cast<int>(sciSend(SCI_TEXTHEIGHT, 0, 0)));
    const double visFloat = static_cast<double>(scrollPx) / static_cast<double>(lineH);
    const int topVis = static_cast<int>(std::floor(visFloat));
    const int docLine = static_cast<int>(sciSend(SCI_DOCLINEFROMVISIBLE, static_cast<WPARAM>(topVis), 0));
    const int firstVis = static_cast<int>(sciSend(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(docLine), 0));
    const int wrapCnt = std::max(1, static_cast<int>(sciSend(SCI_WRAPCOUNT, static_cast<WPARAM>(docLine), 0)));
    const double frac = std::clamp(
        (static_cast<double>(topVis - firstVis) + (visFloat - static_cast<double>(topVis))) /
            static_cast<double>(wrapCnt),
        0.0, 1.0);
    return static_cast<double>(docLine) + frac;
}

double Application::editorTopDocLine() const {
    if (!editor_) return 0.0;
    return editorDocLineAtScrollPx(static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0)));
}

double Application::editorMaxTopDocLine() const {
    if (!editor_) return 0.0;
    return editorDocLineAtScrollPx(static_cast<int>(sciSend(SCI_GETVSCROLLPIXELMAX, 0, 0)));
}

int Application::editorScrollPxForDocLine(double targetDocLine, bool ensureWrap) const {
    if (!editor_ || !std::isfinite(targetDocLine) || targetDocLine <= 0.0) return 0;
    const int totalLines = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
    const double clampedLine = std::clamp(targetDocLine, 0.0, static_cast<double>(totalLines));
    const int lineIdx = std::clamp(static_cast<int>(std::floor(clampedLine)), 0, totalLines - 1);
    const double frac = std::clamp(clampedLine - static_cast<double>(lineIdx), 0.0, 1.0);
    if (ensureWrap && settings_.wordWrap) {
        sciSend(SCI_ENSUREVISIBLE, static_cast<WPARAM>(lineIdx), 0);
    }
    const int firstVis = static_cast<int>(sciSend(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(lineIdx), 0));
    const int wrapCnt = std::max(1, static_cast<int>(sciSend(SCI_WRAPCOUNT, static_cast<WPARAM>(lineIdx), 0)));
    const int lineH = std::max(1, static_cast<int>(sciSend(SCI_TEXTHEIGHT, 0, 0)));
    const int maxPx = std::max(0, static_cast<int>(sciSend(SCI_GETVSCROLLPIXELMAX, 0, 0)));
    const auto targetPx = static_cast<int>(std::llround(
        (static_cast<double>(firstVis) + frac * static_cast<double>(wrapCnt)) * static_cast<double>(lineH)));
    return std::clamp(targetPx, 0, maxPx);
}

void Application::claimScrollSyncLeader(ScrollPane pane) {
    if (!settings_.syncScroll || pane == ScrollPane::None) return;
    scrollSyncLeaderPane_ = static_cast<int>(pane);
    scrollSyncLeaderQpc_ = qpcNow();
    if (pane == ScrollPane::Editor) {
        lastProgrammaticEditorScrollPx_ = -1;
        needSyncEditorFromPreview_ = false;
        if (preview_) {
            previewView_.cancelSmoothScroll();
        }
    } else if (pane == ScrollPane::Preview) {
        needSyncPreviewFromEditor_ = false;
        if (editor_ && IsWindow(editor_)) {
            sciSend(SCI_WIN_CANCEL_SMOOTH_SCROLL, 0, 0);
        }
        editorSmoothActive_ = false;
        vsyncClock_.clearActive(kVsyncEditorScroll);
    }
}

double Application::previewCurrentGlobalDocLine() const {
    if (!preview_) return 0.0;
    if (!previewWindowActive_ || previewWindowEndLine_ <= previewWindowStartLine_) {
        return previewView_.sourceLineForScrollY(previewView_.scrollYPx(), editorMaxTopDocLine());
    }
    const double winLines = static_cast<double>(previewWindowEndLine_ - previewWindowStartLine_);
    const double sliceLines = winLines + static_cast<double>(previewWindowPrefixLines_);
    // Disable end-of-document tail-blend distortion on truncated mid-document slices so top-line
    // mapping remains an exact 1:1 bijection across slice boundaries.
    double localMaxLine = 0.0;
    if (!previewWindowTruncBot_ && settings_.viewMode != ViewMode::Preview && editor_) {
        localMaxLine = std::max(1.0, std::min(sliceLines,
            editorMaxTopDocLine() - static_cast<double>(previewWindowStartLine_) +
            static_cast<double>(previewWindowPrefixLines_)));
    }
    const double sliceLocalLine = previewView_.sourceLineForScrollY(previewView_.scrollYPx(), localMaxLine);
    const double globalLine = static_cast<double>(previewWindowStartLine_) +
        std::max(0.0, sliceLocalLine - static_cast<double>(previewWindowPrefixLines_));
    return std::clamp(globalLine, 0.0, static_cast<double>(std::max(0, previewWindowTotalLines_ - 1)));
}

float Application::previewScrollYForGlobalDocLine(double globalDocLine) const {
    if (!preview_) return 0.0f;
    if (previewWindowActive_ && previewWindowEndLine_ > previewWindowStartLine_) {
        const double winLines = static_cast<double>(previewWindowEndLine_ - previewWindowStartLine_);
        const double sliceLines = winLines + static_cast<double>(previewWindowPrefixLines_);
        const double localLine = std::clamp(
            globalDocLine - static_cast<double>(previewWindowStartLine_) + static_cast<double>(previewWindowPrefixLines_),
            0.0, sliceLines);
        double localMaxLine = 0.0;
        if (!previewWindowTruncBot_ && settings_.viewMode != ViewMode::Preview && editor_) {
            localMaxLine = std::max(1.0, std::min(sliceLines,
                editorMaxTopDocLine() - static_cast<double>(previewWindowStartLine_) +
                static_cast<double>(previewWindowPrefixLines_)));
        }
        return previewView_.scrollYForSourceLine(localLine, localMaxLine);
    }
    return previewView_.scrollYForSourceLine(globalDocLine, editorMaxTopDocLine());
}

void Application::scrollPreviewToGlobalDocLine(double globalDocLine, bool animate) {
    if (!preview_) return;
    const bool prevSyncing = syncingScroll_;
    syncingScroll_ = true;
    const float targetY = previewScrollYForGlobalDocLine(globalDocLine);
    previewView_.setScrollYPx(targetY, animate);
    syncingScroll_ = prevSyncing;
    if (!animate && !inVsyncStep_) {
        vsyncClock_.requestOneShot();
    }
}

void Application::syncPreviewToEditor(bool animate) {
    if (!preview_ || !editor_) return;
    scrollPreviewToGlobalDocLine(editorTopDocLine(), animate);
}

void Application::syncEditorToPreview() {
    if (!preview_ || !editor_) return;
    const bool prevSyncing = syncingScroll_;
    syncingScroll_ = true;
    const double targetDocLine = previewCurrentGlobalDocLine();
    const int beforePx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
    const int targetPx = editorScrollPxForDocLine(targetDocLine);
    if (targetPx != beforePx) {
        sciSend(SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(targetPx), 0);
        const int actualPx = static_cast<int>(sciSend(SCI_GETVSCROLLPIXELPOS, 0, 0));
        lastProgrammaticEditorScrollPx_ = (actualPx != beforePx) ? actualPx : -1;
    } else {
        lastProgrammaticEditorScrollPx_ = -1;
    }
    syncingScroll_ = prevSyncing;
    if (previewWindowActive_) {
        scheduleWindowedPreviewRecenterIfNeeded(targetDocLine, false);
    }
    if (!inVsyncStep_) {
        vsyncClock_.requestOneShot();
    }
}

void Application::jumpToSourceLine(int zeroBasedLine) {
    if (!editor_ || zeroBasedLine < 0) return;
    if (previewWindowActive_) {
        zeroBasedLine = std::max(0, zeroBasedLine - previewWindowPrefixLines_) + previewWindowStartLine_;
    }
    if (settingsPageVisible_) {
        showPage(false, false);
    }
    if (settings_.viewMode == ViewMode::Preview) {
        setViewMode(preview_ ? ViewMode::Split : ViewMode::Editor);
    }

    const int totalLines = std::max(1, static_cast<int>(sciSend(SCI_GETLINECOUNT, 0, 0)));
    const int targetLine = std::clamp(zeroBasedLine, 0, totalLines - 1);
    const auto lineStart = sciSend(SCI_POSITIONFROMLINE, static_cast<WPARAM>(targetLine), 0);
    const auto lineEnd = sciSend(SCI_GETLINEENDPOSITION, static_cast<WPARAM>(targetLine), 0);

    LRESULT selStart = lineStart;
    while (selStart < lineEnd) {
        const int ch = static_cast<int>(sciSend(SCI_GETCHARAT, static_cast<WPARAM>(selStart), 0));
        if (ch == ' ' || ch == '\t') ++selStart;
        else break;
    }

    syncingScroll_ = true;
    sciSend(SCI_ENSUREVISIBLEENFORCEPOLICY, static_cast<WPARAM>(targetLine), 0);
    sciSend(SCI_SETSEL, static_cast<WPARAM>(selStart), lineEnd);
    const int linesOnScreen = std::max(1, static_cast<int>(sciSend(SCI_LINESONSCREEN, 0, 0)));
    const int visLine = static_cast<int>(sciSend(SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(targetLine), 0));
    const int desiredTop = std::max(0, visLine - std::max(1, linesOnScreen / 3));
    sciSend(SCI_SETFIRSTVISIBLELINE, static_cast<WPARAM>(desiredTop), 0);
    if (IsWindowVisible(editor_)) {
        UpdateWindow(editor_);
    }
    SetFocus(editor_);
    syncingScroll_ = false;
    updatePaneScrollbar(ScrollPane::Editor, true);
}

void Application::openRelativeMarkdownLink(std::wstring_view relPath, std::wstring_view fragment) {
    if (relPath.empty() || windowClosing_ || exportingPdf_) return;
    const TabState* tab = activeTabPtr();
    if (!tab || tab->path.empty()) {
        showToast(tr(L"\u672A\u4FDD\u5B58\u6587\u6863\u65E0\u6CD5\u89E3\u6790\u76F8\u5BF9\u94FE\u63A5",
                     L"Save document first to open relative Markdown links"));
        return;
    }
    const size_t slash = tab->path.find_last_of(L"\\/");
    std::wstring combined = (slash != std::wstring::npos) ? tab->path.substr(0, slash + 1) : std::wstring{};
    for (wchar_t ch : relPath) {
        combined.push_back(ch == L'/' ? L'\\' : ch);
    }

    const DWORD needed = GetFullPathNameW(combined.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
        showToast(tr(L"\u65E0\u6CD5\u89E3\u6790\u76F8\u5BF9\u8DEF\u5F84", L"Failed to resolve relative path"));
        return;
    }
    std::wstring fullPath(static_cast<size_t>(needed), L'\0');
    const DWORD len = GetFullPathNameW(combined.c_str(), needed, fullPath.data(), nullptr);
    if (len == 0 || len >= needed) {
        showToast(tr(L"\u65E0\u6CD5\u89E3\u6790\u76F8\u5BF9\u8DEF\u5F84", L"Failed to resolve relative path"));
        return;
    }
    fullPath.resize(static_cast<size_t>(len));

    const DWORD attrs = GetFileAttributesW(fullPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        showToast(tr(L"\u672A\u627E\u5230\u94FE\u63A5\u7684 Markdown \u6587\u4EF6",
                     L"Linked Markdown file not found"));
        return;
    }
    bool switched = false;
    if (openFile(fullPath, &switched)) {
        if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
        else if (pageAnimActive_ && settingsPageVisible_) pageEditSnapValid_ = false;
        showPage(false);
        if (!fragment.empty() && preview_) {
            previewView_.scrollToHeadingAnchor(fragment, false);
        }
        showToast((switched
            ? std::wstring(tr(L"\u5DF2\u5207\u6362\u81F3 ", L"Switched to "))
            : std::wstring(tr(L"\u5DF2\u6253\u5F00 ", L"Opened "))) + displayFileName());
    }
}

}

// ----------------------------------------------------------------------------
// [SECTION:WINMAIN_ENTRY] Process entry point, CLI parsing, and single-instance handoff
// ----------------------------------------------------------------------------

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    if (HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll")) {
        using SetDefaultDllDirectoriesFn = BOOL(WINAPI*)(DWORD);
        if (const FARPROC raw = GetProcAddress(kernel32, "SetDefaultDllDirectories")) {
            SetDefaultDllDirectoriesFn setDllDirs = nullptr;
            std::memcpy(&setDllDirs, &raw, sizeof(setDllDirs));
            if (setDllDirs) {
                setDllDirs(LOAD_LIBRARY_SEARCH_SYSTEM32);
            }
        }
    }
    LARGE_INTEGER entryQpc{};
    QueryPerformanceCounter(&entryQpc);

    std::vector<std::wstring> rawArgs;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            if (argv[i] && argv[i][0] != L'\0') {
                rawArgs.emplace_back(argv[i]);
            }
        }
        LocalFree(argv);
    }

    const moying::LaunchRequest launch = moying::parseLaunchArguments(
        rawArgs, true, false);
    LONGLONG argsQpc = 0;
    if (launch.profileStartup) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        argsQpc = now.QuadPart;
    }

    moying::SingleInstanceLock startupLock;
    if (!launch.forceNewWindow) {
        startupLock.acquire();
        if (moying::forwardLaunchToExistingInstance(launch.files)) {
            return 0;
        }
    }

    return moying::Application(instance, launch.profileStartup, entryQpc.QuadPart, argsQpc, launch.profileFrames)
        .run(show, launch.files, std::move(startupLock));
}
