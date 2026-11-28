// ============================================================================
// app.cpp — Edit Markdown 主应用程序实现
//
// 负责统筹 Win32 无边框主窗口、DWM 亚克力材质、多标签页与 Scintilla 多文档管理、
// 响应式双栏/拖拽分栏布局、自绘 UI（侧边浮动导航岛、顶栏标签条、格式工具栏、
// 设置页及配色/字体/快捷键子页、Toast 浮层）、弹簧动画与页面离屏快照转场、
// 快捷键录制与分发、文档读写/PDF 导出以及 Markdown 快捷格式化辅助等功能。
// ============================================================================

#include "app.h"
#include "math_render.h"
#include "pixel_dialog.h"
#include "syntax.h"
#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <commdlg.h>
#include <cstring>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <windowsx.h>
#include "Scintilla.h"

namespace moying {
namespace {

// ---------------------------------------------------------------------------
// 控件 ID、命令 ID 与定时器常量
// ---------------------------------------------------------------------------

// 子窗口控件 ID（Scintilla 编辑器 / 自绘预览视图）
constexpr int ID_EDITOR = 1001;
constexpr int ID_PREVIEW = 1002;

// 文件操作命令 ID
constexpr UINT ID_NEW = 2001;
constexpr UINT ID_OPEN = 2002;
constexpr UINT ID_SAVE = 2003;
constexpr UINT ID_SAVE_AS = 2004;

// 页面导航与主题快捷切换 ID
constexpr UINT ID_NAV_EDIT = 2010;
constexpr UINT ID_NAV_SETTINGS = 2011;
constexpr UINT ID_QUICK_THEME = 2012;

// 视图模式切换 ID（源码 / 双栏 / 预览）
constexpr UINT ID_VIEW_EDITOR = 2020;
constexpr UINT ID_VIEW_SPLIT = 2021;
constexpr UINT ID_VIEW_PREVIEW = 2022;

// 无边框标题栏自定义窗口按钮 ID
constexpr UINT ID_WIN_MIN = 2030;
constexpr UINT ID_WIN_MAX = 2031;
constexpr UINT ID_WIN_CLOSE = 2032;

// 多标签页栏控制与右键菜单命令 ID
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

// 设置项与子页入口命令 ID（换行、同步滚动、字号、主题、语言、配色、字体）
constexpr UINT ID_WRAP_TOGGLE = 2101;
constexpr UINT ID_SYNC_TOGGLE = 2102;
constexpr UINT ID_FONT_DEC = 2103;
constexpr UINT ID_FONT_INC = 2104;

constexpr UINT ID_THEME_SYSTEM = 2110;
constexpr UINT ID_THEME_LIGHT = 2111;
constexpr UINT ID_THEME_DARK = 2112;
constexpr UINT ID_LANG_SYSTEM = 2115;
constexpr UINT ID_LANG_ZH = 2116;
constexpr UINT ID_LANG_EN = 2117;
constexpr UINT ID_ACCENT_BASE = 2120; // 2120..2126
constexpr UINT ID_SETTINGS_OPEN_PALETTE = 2129;
constexpr UINT ID_SETTINGS_OPEN_HOTKEYS = 2130;
constexpr UINT ID_SETTINGS_BACK = 2131;
constexpr UINT ID_SETTINGS_OPEN_FONTS = 2132;
constexpr UINT ID_FONT_RESET_ALL = 2133;
constexpr UINT ID_FONT_CAT_BASE = 2150;    // 2150..2153
constexpr UINT ID_FONT_ITEM_BASE = 4000;   // 4000 = System Default, 4001+ = installed fonts

// Markdown 快捷格式工具栏按钮 ID
constexpr UINT ID_FORMAT_H1 = 2201;
constexpr UINT ID_FORMAT_H2 = 2202;
constexpr UINT ID_FORMAT_BOLD = 2203;
constexpr UINT ID_FORMAT_ITALIC = 2204;
constexpr UINT ID_FORMAT_CODE = 2205;
constexpr UINT ID_FORMAT_QUOTE = 2206;
constexpr UINT ID_FORMAT_UL = 2207;
constexpr UINT ID_FORMAT_LINK = 2208;
constexpr UINT ID_FORMAT_HR = 2209;

// 快捷键子页分段筛选与行级操作 ID 区间
constexpr UINT ID_HK_FILTER_BASE = 3000;  // 3000..3005
constexpr UINT ID_HK_RESET_ALL = 3020;
constexpr UINT ID_HK_RECORD_BASE = 3100;  // + HotkeyAction index
constexpr UINT ID_HK_CLEAR_BASE = 3300;   // + HotkeyAction index
constexpr UINT ID_HK_RESET_BASE = 3500;   // + HotkeyAction index
constexpr UINT ID_HK_RESOLVE_BASE = 3700; // + HotkeyAction index

// 自定义消息与动画/节流定时器 ID
constexpr UINT WM_REFRESH_THEME = WM_APP + 1;
constexpr UINT_PTR TIMER_TOAST = 101;
constexpr UINT_PTR TIMER_SETTINGS_SCROLL = 102;
constexpr UINT_PTR TIMER_NAV_ANIM = 103;
constexpr UINT_PTR TIMER_VIEW_ANIM = 104;
constexpr UINT_PTR TIMER_THEME_ANIM = 105;
constexpr UINT_PTR TIMER_HK_FILTER_ANIM = 106;
constexpr UINT_PTR TIMER_SUBPAGE_ANIM = 107;
constexpr UINT_PTR TIMER_SWITCH_ANIM = 108;
constexpr UINT_PTR TIMER_LANG_ANIM = 109;
constexpr UINT_PTR TIMER_FONT_CAT_ANIM = 110;
constexpr UINT_PTR TIMER_PAGE_ANIM = 111;
constexpr UINT_PTR TIMER_SPLIT_DRAG = 112;

// ---------------------------------------------------------------------------
// 内部辅助函数、DWM 属性及界面常量
// ---------------------------------------------------------------------------

// 将视图模式映射为侧边滑块动画的逻辑槽位（0: 源码，1: 双栏，2: 预览）
double viewModeToAnimPos(ViewMode mode) {
    if (mode == ViewMode::Editor) return 0.0;
    if (mode == ViewMode::Split) return 1.0;
    return 2.0;
}

// 高精度计时器采样与时间差换算（秒），驱动物理弹簧动画与拖拽节流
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

// DWM 窗口属性常量（兼容不同版本 Windows SDK 头文件）
constexpr DWORD kDwmUseImmersiveDarkMode = 20;
constexpr DWORD kDwmWindowCornerPreference = 33;
constexpr DWORD kDwmBorderColor = 34;
constexpr DWORD kDwmSystemBackdropType = 38;
constexpr DWORD kDwmCornerRound = 2;
constexpr DWORD kDwmBackdropTransientWindow = 3; // Windows 11 native Acrylic backdrop

constexpr int kPanelGap = 8;
constexpr int kCompactPanelGap = 6;
constexpr int kTopControlHeight = 34;
constexpr int kCompactTopControlHeight = 30;
constexpr int kCardHeaderH = 38;

constexpr wchar_t windowClass[] = L"MoyingPixelWindow";
constexpr wchar_t settingsClass[] = L"MoyingPixelSettings";
constexpr wchar_t toastClass[] = L"MoyingPixelToast";
constexpr wchar_t openFilterZh[] =
    L"Markdown \u6587\u4EF6 (*.md;*.markdown)\0*.md;*.markdown\0\u6587\u672C\u6587\u4EF6 (*.txt)\0*.txt\0\u6240\u6709\u6587\u4EF6 (*.*)\0*.*\0\0";
constexpr wchar_t openFilterEn[] =
    L"Markdown Files (*.md;*.markdown)\0*.md;*.markdown\0Text Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0\0";
constexpr wchar_t saveAsPdfFilterZh[] =
    L"Markdown \u6587\u4EF6 (*.md;*.markdown)\0*.md;*.markdown\0PDF \u6587\u6863 (*.pdf)\0*.pdf\0\u6587\u672C\u6587\u4EF6 (*.txt)\0*.txt\0\u6240\u6709\u6587\u4EF6 (*.*)\0*.*\0\0";
constexpr wchar_t saveAsPdfFilterEn[] =
    L"Markdown Files (*.md;*.markdown)\0*.md;*.markdown\0PDF Document (*.pdf)\0*.pdf\0Text Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0\0";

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
    int width;
    bool sepBefore;
};

constexpr FormatSpec kFormatSpecs[] = {
    {ID_FORMAT_H1, L"H1", px::Icon::None, 36, false},
    {ID_FORMAT_H2, L"H2", px::Icon::None, 36, false},
    {ID_FORMAT_BOLD, L"", px::Icon::Bold, 34, true},
    {ID_FORMAT_ITALIC, L"", px::Icon::Italic, 34, false},
    {ID_FORMAT_CODE, L"", px::Icon::Code, 34, false},
    {ID_FORMAT_QUOTE, L"", px::Icon::Quote, 34, true},
    {ID_FORMAT_UL, L"", px::Icon::List, 34, false},
    {ID_FORMAT_LINK, L"", px::Icon::Link, 34, false},
    {ID_FORMAT_HR, L"", px::Icon::Hr, 34, false},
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

int metricsForDpi(int index, UINT dpi) {
    return GetSystemMetricsForDpi(index, dpi ? dpi : 96u);
}

} // namespace

// ---------------------------------------------------------------------------
// 字体设置子页离屏实时预览缓存（Direct2D / DirectWrite -> 32bpp DIB）
// 通过缓存键比对尺寸、DPI、主题色与字体配置，避免设置页滚动时逐帧重绘 D2D 排版。
// ---------------------------------------------------------------------------
struct Application::FontPreviewSurface {
    ID2D1Factory* d2dFactory = nullptr;
    IDWriteFactory* dwriteFactory = nullptr;
    ID2D1DCRenderTarget* dcTarget = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;

    HDC memDc = nullptr;
    HBITMAP bmp = nullptr;
    HBITMAP oldBmp = nullptr;
    void* bits = nullptr;
    int capW = 0;
    int capH = 0;

    // Cache key to avoid per-frame D2D redraw during scrolling
    bool valid = false;
    int cachedW = 0;
    int cachedH = 0;
    int cachedDpi = 0;
    bool cachedDark = false;
    bool cachedEng = false;
    int cachedFontSizePt = 0;
    COLORREF cachedCardBg = 0;
    COLORREF cachedSubBg = 0;
    COLORREF cachedBorder = 0;
    COLORREF cachedFg = 0;
    COLORREF cachedCodeBg = 0;
    COLORREF cachedCodeFg = 0;
    ResolvedFonts cachedFonts{};

    ~FontPreviewSurface() { resetAll(); }

    void invalidate() { valid = false; }

    void resetBitmap() {
        if (memDc) {
            if (oldBmp) {
                SelectObject(memDc, oldBmp);
                oldBmp = nullptr;
            }
            DeleteDC(memDc);
            memDc = nullptr;
        }
        if (bmp) {
            DeleteObject(bmp);
            bmp = nullptr;
        }
        bits = nullptr;
        capW = 0;
        capH = 0;
        valid = false;
    }

    void resetAll() {
        resetBitmap();
        if (brush) { brush->Release(); brush = nullptr; }
        if (dcTarget) { dcTarget->Release(); dcTarget = nullptr; }
        if (dwriteFactory) { dwriteFactory->Release(); dwriteFactory = nullptr; }
        if (d2dFactory) { d2dFactory->Release(); d2dFactory = nullptr; }
    }

    bool ensureResources(HDC refDc, int w, int h) {
        if (!d2dFactory) {
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2dFactory)) || !d2dFactory) {
                return false;
            }
        }
        if (!dwriteFactory) {
            if (FAILED(DWriteCreateFactory(
                    DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(&dwriteFactory))) || !dwriteFactory) {
                return false;
            }
        }
        if (!dcTarget) {
            D2D1_RENDER_TARGET_PROPERTIES props{};
            props.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
            props.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
            props.dpiX = 96.0f;
            props.dpiY = 96.0f;
            props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
            props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;
            if (FAILED(d2dFactory->CreateDCRenderTarget(&props, &dcTarget)) || !dcTarget) {
                return false;
            }
            dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        }
        if (!brush) {
            const D2D1_COLOR_F black{0.0f, 0.0f, 0.0f, 1.0f};
            if (FAILED(dcTarget->CreateSolidColorBrush(black, &brush)) || !brush) {
                return false;
            }
        }
        if (!memDc || !bmp || !bits || w > capW || h > capH) {
            resetBitmap();
            memDc = CreateCompatibleDC(refDc);
            if (!memDc) return false;
            const int allocW = ((std::max(1, w) + 63) / 64) * 64;
            const int allocH = ((std::max(1, h) + 31) / 32) * 32;
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = allocW;
            bmi.bmiHeader.biHeight = -allocH;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (!bmp || !bits) {
                resetBitmap();
                return false;
            }
            oldBmp = static_cast<HBITMAP>(SelectObject(memDc, bmp));
            capW = allocW;
            capH = allocH;
        }
        return true;
    }
};

// ---------------------------------------------------------------------------
// Application 生命周期、图标加载、主消息循环与窗口过程路由
// ---------------------------------------------------------------------------

// 初始化 COM / Scintilla / 通用控件，载入用户配置、快捷键、调色板与默认动画状态
Application::Application(HINSTANCE instance) : instance_(instance) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Scintilla_RegisterClasses(instance_);
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);

    settings_ = loadSettings();
    lastEditViewMode_ = (settings_.viewMode == ViewMode::Preview) ? ViewMode::Split : settings_.viewMode;
    hotkeysPath_ = defaultHotkeysFilePath();
    hotkeys_.loadFromFile(hotkeysPath_);
    splitRatio_ = std::clamp(settings_.splitPercent / 100.0, 0.20, 0.80);
    viewAnimPos_ = viewModeToAnimPos(settings_.viewMode);
    viewAnimTarget_ = viewAnimPos_;
    themeAnimPos_ = static_cast<double>(settings_.themeMode);
    themeAnimTarget_ = themeAnimPos_;
    themeAnimFromIndex_ = static_cast<int>(settings_.themeMode);
    langAnimPos_ = static_cast<double>(settings_.languageMode);
    langAnimTarget_ = langAnimPos_;
    langAnimFromIndex_ = static_cast<int>(settings_.languageMode);
    wrapSwitchAnim_.pos = settings_.wordWrap ? 1.0 : 0.0;
    wrapSwitchAnim_.target = wrapSwitchAnim_.pos;
    syncSwitchAnim_.pos = settings_.syncScroll ? 1.0 : 0.0;
    syncSwitchAnim_.target = syncSwitchAnim_.pos;
    palette_ = buildPaletteForSettings(settings_);
    {
        const ResolvedFonts initFonts = resolveFontConfig(settings_.fonts);
        px::setGlobalUiFonts(initFonts.zh, initFonts.en);
    }
    createFonts(static_cast<int>(GetDpiForSystem()));
    loadAppIcons(GetDpiForSystem());
}

// 按当前 DPI 加载并更新大/小窗口图标，避免高分屏缩放模糊
void Application::loadAppIcons(UINT dpi) {
    const UINT safeDpi = dpi ? dpi : 96u;
    const int bigW = metricsForDpi(SM_CXICON, safeDpi);
    const int bigH = metricsForDpi(SM_CYICON, safeDpi);
    const int smW = metricsForDpi(SM_CXSMICON, safeDpi);
    const int smH = metricsForDpi(SM_CYSMICON, safeDpi);

    auto loadAt = [&](int w, int h) -> HICON {
        HICON ico = nullptr;
        if (FAILED(LoadIconWithScaleDown(instance_, MAKEINTRESOURCEW(101), w, h, &ico)) || !ico) {
            ico = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(101), IMAGE_ICON, w, h, LR_DEFAULTCOLOR));
        }
        return ico;
    };

    HICON newBig = loadAt(bigW, bigH);
    HICON newSmall = loadAt(smW, smH);
    HICON oldBig = iconLarge_;
    HICON oldSmall = iconSmall_;
    if (newBig) iconLarge_ = newBig;
    if (newSmall) iconSmall_ = newSmall;

    if (window_) {
        if (iconLarge_) SendMessageW(window_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconLarge_));
        if (iconSmall_) SendMessageW(window_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall_));
    }
    if (oldBig && oldBig != iconLarge_) DestroyIcon(oldBig);
    if (oldSmall && oldSmall != iconSmall_) DestroyIcon(oldSmall);
}

Application::~Application() {
    fontPreviewSurface_.reset();
    auto killFont = [](HFONT& f) {
        if (f) { DeleteObject(f); f = nullptr; }
    };
    killFont(displayFont_);
    killFont(titleFont_);
    killFont(uiFont_);
    killFont(uiMediumFont_);
    killFont(uiSmallFont_);
    killFont(uiSmallBoldFont_);
    killFont(uiCaptionFont_);
    if (iconLarge_) DestroyIcon(iconLarge_);
    if (iconSmall_) DestroyIcon(iconSmall_);
}

// 注册窗口类、创建主窗口、载入初始文档或欢迎示例并进入主消息循环
int Application::run(int show, const std::vector<std::wstring>& initialFiles) {
    // Omit CS_HREDRAW | CS_VREDRAW so resizing doesn't force redundant full-client invalidations
    WNDCLASSEXW wc{sizeof(wc), CS_DBLCLKS, wndProc, 0, 0, instance_, iconLarge_,
        LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, windowClass, iconSmall_};
    RegisterClassExW(&wc);

    WNDCLASSEXW sc{sizeof(sc), 0, settingsProc, 0, 0, instance_, nullptr,
        LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, settingsClass, nullptr};
    RegisterClassExW(&sc);

    WNDCLASSEXW tc{sizeof(tc), CS_HREDRAW | CS_VREDRAW, toastProc, 0, 0, instance_, nullptr,
        LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, toastClass, nullptr};
    RegisterClassExW(&tc);

    const int sysDpi = std::max(96, static_cast<int>(GetDpiForSystem()));
    RECT workArea{0, 0, 1440, 900};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int waW = static_cast<int>(workArea.right - workArea.left);
    const int waH = static_cast<int>(workArea.bottom - workArea.top);
    const int initW = std::min(std::max(960, waW - MulDiv(56, sysDpi, 96)), MulDiv(1340, sysDpi, 96));
    const int initH = std::min(std::max(620, waH - MulDiv(56, sysDpi, 96)), MulDiv(860, sysDpi, 96));
    const int initX = static_cast<int>(workArea.left) + (waW - initW) / 2;
    const int initY = static_cast<int>(workArea.top) + (waH - initH) / 2;

    window_ = CreateWindowExW(0, windowClass, L"Edit Markdown",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, initX, initY, initW, initH, nullptr, nullptr, instance_, this);
    if (!window_) return 1;

    loadAppIcons(static_cast<UINT>(px::windowDpi(window_)));
    DragAcceptFiles(window_, TRUE);
    applyDwmAttributes();

    // Trigger WM_NCCALCSIZE immediately for frameless Pixel Top App Bar
    SetWindowPos(window_, nullptr, 0, 0, 0, 0,
        SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    ShowWindow(window_, show);
    UpdateWindow(window_);

    bool openedAny = false;
    for (const auto& f : initialFiles) {
        if (!f.empty() && openFile(f)) {
            openedAny = true;
        }
    }
    if (!openedAny) {
        const auto initial = isEnglishUi()
            ? std::string_view(
                "# Welcome to Edit Markdown\n\n"
                "| Shortcut (Obsidian Defaults) | Action |\n"
                "| --- | --- |\n"
                "| `Ctrl + T` / `Ctrl + W` / `Ctrl + Shift + T` | New / Close / Reopen tab |\n"
                "| `Ctrl + Tab` / `Ctrl + 1~9` | Switch tabs |\n"
                "| `Ctrl + E` | Toggle reading / editing view |\n"
                "| `Ctrl + B` / `Ctrl + I` / `Ctrl + K` / `Ctrl + L` | Bold / Italic / Link / Checkbox |\n"
                "| `Ctrl + D` / `Ctrl + /` / `Ctrl + [` / `Ctrl + ]` | Delete line / Comment / Indent |\n"
                "| `Ctrl + ,` | Open Settings (custom shortcuts supported) |\n\n"
                "```mermaid\n"
                "flowchart LR\n"
                "    C{Condition true?} -->|True| S[Loop body] --> C\n"
                "    C -->|False| E([Loop end])\n"
                "```\n\n"
                "```cpp\n"
                "#include <iostream>\n"
                "using namespace std ;\n\n"
                "int main()\n"
                "{\n"
                "    int num = 0 ;\n"
                "    while ( num <= 10 )\n"
                "    {\n"
                "        cout << num << endl;\n"
                "        num++;\n"
                "    }\n"
                "    return 0 ;\n"
                "}\n"
                "```\n")
            : std::string_view(
                "# \u6B22\u8FCE\u4F7F\u7528 Edit Markdown\n\n"
                "| \u5FEB\u6377\u952E\uFF08Obsidian \u9ED8\u8BA4\uFF09 | \u529F\u80FD |\n"
                "| --- | --- |\n"
                "| `Ctrl + T` / `Ctrl + W` / `Ctrl + Shift + T` | \u65B0\u5EFA / \u5173\u95ED / \u6062\u590D\u6807\u7B7E\u9875 |\n"
                "| `Ctrl + Tab` / `Ctrl + 1~9` | \u5207\u6362\u6807\u7B7E\u9875 |\n"
                "| `Ctrl + E` | \u5207\u6362\u9605\u8BFB / \u7F16\u8F91\u89C6\u56FE |\n"
                "| `Ctrl + B` / `Ctrl + I` / `Ctrl + K` / `Ctrl + L` | \u52A0\u7C97 / \u659C\u4F53 / \u94FE\u63A5 / \u5F85\u529E\u590D\u9009\u6846 |\n"
                "| `Ctrl + D` / `Ctrl + /` / `Ctrl + [` / `Ctrl + ]` | \u5220\u884C / \u6CE8\u91CA / \u7F29\u8FDB |\n"
                "| `Ctrl + ,` | \u6253\u5F00\u8BBE\u7F6E\uFF08\u652F\u6301\u81EA\u5B9A\u4E49\u5FEB\u6377\u952E\uFF09 |\n\n"
                "```mermaid\n"
                "flowchart LR\n"
                "    C{\u8868\u8FBE\u5F0F \u771F?} -->|\u771F| S[\u5FAA\u73AF\u4F53] --> C\n"
                "    C -->|\u5047| E([\u5FAA\u73AF\u7ED3\u675F])\n"
                "```\n\n"
                "```cpp\n"
                "#include <iostream>\n"
                "using namespace std ;\n\n"
                "int main()\n"
                "{\n"
                "    int num = 0 ;\n"
                "    while ( num <= 10 )\n"
                "    {\n"
                "        cout << num << endl;\n"
                "        num++;\n"
                "    }\n"
                "    return 0 ;\n"
                "}\n"
                "```\n");
        setContent(initial, true);
    }

    // 主消息循环：依次优先拦截快捷键录制、全局快捷键分发，以及页面转场动画中的按键打断
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (recordingAction_ != HotkeyAction::None && handleHotkeyRecordMessage(message)) continue;
        if (dispatchHotkeyMessage(message)) continue;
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
    Scintilla_ReleaseResources();
    CoUninitialize();
    return static_cast<int>(message.wParam);
}

// 静态窗口过程转发：在 WM_NCCREATE 时绑定 Application* 到 GWLP_USERDATA
LRESULT CALLBACK Application::wndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->window_ = hwnd;
    }
    return app ? app->handle(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT CALLBACK Application::settingsProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->settingsPage_ = hwnd;
    }
    return app ? app->handleSettings(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT CALLBACK Application::toastProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<Application*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->toast_ = hwnd;
    }
    return app ? app->handleToast(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
}

// ---------------------------------------------------------------------------
// DWM 亚克力材质、子窗口透明层同步与系统标题菜单
// ---------------------------------------------------------------------------

// 根据当前深浅色主题与系统版本配置 DWM 圆角、暗色模式及 Windows 11 原生亚克力背景
void Application::applyDwmAttributes() {
    if (!window_) return;
    const BOOL useDark = palette_.dark ? TRUE : FALSE;
    DwmSetWindowAttribute(window_, kDwmUseImmersiveDarkMode, &useDark, sizeof(useDark));
    const DWORD corner = kDwmCornerRound;
    const HRESULT cornerHr = DwmSetWindowAttribute(window_, kDwmWindowCornerPreference, &corner, sizeof(corner));
    // On Windows 10 (where DWMWCP_ROUND fails), keep the exact 1px top margin fallback unchanged.
    extendedTopFrame_ = FAILED(cornerHr);
    if (extendedTopFrame_) {
        acrylicBackdrop_ = false;
        const MARGINS margins{0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(window_, &margins);
        syncChildWindowAlphaLayer();
        return;
    }

    // On Windows 11 (22H2+), enable native system Acrylic backdrop (DWMSBT_TRANSIENTWINDOW)
    // across the full client area. Extending exclusively from the bottom edge (cyTopHeight = 0)
    // covers the entire window with pure Acrylic while preventing DWM from painting ghost native
    // caption buttons (- [] X) behind our custom transparent top bar, without stripping WS_SYSMENU.
    const DWORD backdrop = kDwmBackdropTransientWindow;
    const HRESULT backdropHr = DwmSetWindowAttribute(window_, kDwmSystemBackdropType, &backdrop, sizeof(backdrop));
    acrylicBackdrop_ = SUCCEEDED(backdropHr);
    const MARGINS margins = acrylicBackdrop_ ? MARGINS{0, 0, 0, 65536} : MARGINS{0, 0, 0, 0};
    DwmExtendFrameIntoClientArea(window_, &margins);
    syncChildWindowAlphaLayer();
}

// 亚克力开启时为编辑器/预览子窗口附加 WS_EX_LAYERED（不透明 Alpha=255），
// 防止 DWM 透明帧合成穿透 GDI/DirectWrite 子窗口造成透明破洞或残影。
void Application::syncChildWindowAlphaLayer() {
    auto syncChild = [this](HWND child) {
        if (!child || !IsWindow(child)) return;
        const LONG_PTR ex = GetWindowLongPtrW(child, GWL_EXSTYLE);
        const bool hasLayered = (ex & WS_EX_LAYERED) != 0;
        if (acrylicBackdrop_) {
            if (!hasLayered) {
                SetWindowLongPtrW(child, GWL_EXSTYLE, ex | WS_EX_LAYERED);
            }
            SetLayeredWindowAttributes(child, 0, 255, LWA_ALPHA);
        } else if (hasLayered) {
            SetWindowLongPtrW(child, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
        }
    };
    syncChild(editor_);
    syncChild(preview_);
}

// 在无边框顶栏空白处右键时弹出原生窗口系统菜单（还原/移动/大小/最小化/最大化）
void Application::showSystemMenu(int screenX, int screenY) {
    HMENU menu = GetSystemMenu(window_, FALSE);
    if (!menu) return;
    const bool zoomed = IsZoomed(window_) != FALSE;
    EnableMenuItem(menu, SC_RESTORE, MF_BYCOMMAND | (zoomed ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(menu, SC_MOVE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
    EnableMenuItem(menu, SC_SIZE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
    EnableMenuItem(menu, SC_MINIMIZE, MF_BYCOMMAND | MF_ENABLED);
    EnableMenuItem(menu, SC_MAXIMIZE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
        screenX, screenY, 0, window_, nullptr));
    if (cmd != 0) {
        PostMessageW(window_, WM_SYSCOMMAND, cmd, 0);
    }
}

// ---------------------------------------------------------------------------
// 无边框主窗口消息分发
// 涵盖非客户区裁剪与命中测试（兼容 Win11 贴靠布局）、分栏/标签拖拽、文件拖放、
// Scintilla 变更通知、跨子窗口滚轮转发、动画定时器及双缓冲绘制。
// ---------------------------------------------------------------------------
LRESULT Application::handle(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE:
        applyDwmAttributes();
        createControls();
        return 0;

    // 去除系统默认标题栏，最大化时补偿边框偏移并为自动隐藏任务栏预留 2px 触发条
    case WM_NCCALCSIZE: {
        if (wParam == TRUE) {
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            const int originalTop = params->rgrc[0].top;
            const LRESULT defRes = DefWindowProcW(hwnd, message, wParam, lParam);
            if (defRes != 0) return defRes;

            if (IsZoomed(hwnd)) {
                const UINT dpi = static_cast<UINT>(px::windowDpi(hwnd));
                const int fy = metricsForDpi(SM_CYSIZEFRAME, dpi) + metricsForDpi(SM_CXPADDEDBORDER, dpi);
                params->rgrc[0].top = originalTop + fy;

                HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (mon && GetMonitorInfoW(mon, &mi)) {
                    if (params->rgrc[0].top < mi.rcWork.top) {
                        params->rgrc[0].top = mi.rcWork.top;
                    }
                    // Preserve a 2px hover strip when the monitor has an auto-hide taskbar
                    if (EqualRect(&mi.rcMonitor, &mi.rcWork)) {
                        APPBARDATA stateData{};
                        stateData.cbSize = sizeof(stateData);
                        if ((SHAppBarMessage(ABM_GETSTATE, &stateData) & ABS_AUTOHIDE) != 0) {
                            constexpr DWORD kAbmGetAutoHideBarEx = 0x0000000b;
                            const UINT edges[] = {ABE_BOTTOM, ABE_TOP, ABE_LEFT, ABE_RIGHT};
                            for (UINT edge : edges) {
                                APPBARDATA edgeData{};
                                edgeData.cbSize = sizeof(edgeData);
                                edgeData.uEdge = edge;
                                edgeData.rc = mi.rcMonitor;
                                HWND tb = reinterpret_cast<HWND>(SHAppBarMessage(kAbmGetAutoHideBarEx, &edgeData));
                                if (!tb) tb = reinterpret_cast<HWND>(SHAppBarMessage(ABM_GETAUTOHIDEBAR, &edgeData));
                                if (tb && MonitorFromWindow(tb, MONITOR_DEFAULTTONEAREST) == mon) {
                                    if (edge == ABE_BOTTOM) params->rgrc[0].bottom -= 2;
                                    else if (edge == ABE_TOP) params->rgrc[0].top += 2;
                                    else if (edge == ABE_LEFT) params->rgrc[0].left += 2;
                                    else if (edge == ABE_RIGHT) params->rgrc[0].right -= 2;
                                    break;
                                }
                            }
                        }
                    }
                }
            } else {
                // Keep DefWindowProc's exact native invisible left/right/bottom DWM frame borders
                // for pixel-accurate Windows Aero Snap, Snap Layouts, and tiling alignment,
                // while removing the standard OS top title bar.
                params->rgrc[0].top = originalTop;
            }
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE && recordingAction_ != HotkeyAction::None) {
            cancelHotkeyRecording(true);
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_NCACTIVATE:
        if (IsIconic(hwnd)) return DefWindowProcW(hwnd, message, wParam, lParam);
        // Pass -1 so Windows updates internal activation state without painting legacy NC chrome
        return DefWindowProcW(hwnd, message, wParam, -1);

    // 划分缩放边框、自定义最大化按钮（HTMAXBUTTON 支持 Win11 Snap Layouts）、
    // 可拖拽标题栏（HTCAPTION）与客户区交互控件（HTCLIENT）
    case WM_NCHITTEST: {
        const LRESULT defHit = DefWindowProcW(hwnd, message, wParam, lParam);
        if (!IsZoomed(hwnd)) {
            if (defHit == HTLEFT || defHit == HTRIGHT) {
                RECT wr{};
                GetWindowRect(hwnd, &wr);
                if (GET_Y_LPARAM(lParam) < wr.top + px::scaleFor(hwnd, 12)) {
                    return defHit == HTLEFT ? HTTOPLEFT : HTTOPRIGHT;
                }
                return defHit;
            }
            switch (defHit) {
            case HTTOP:
            case HTTOPLEFT:
            case HTTOPRIGHT:
            case HTBOTTOM:
            case HTBOTTOMLEFT:
            case HTBOTTOMRIGHT:
                return defHit;
            default:
                break;
            }
        }

        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        POINT clientPt = pt;
        ScreenToClient(hwnd, &clientPt);
        RECT clientRc{};
        GetClientRect(hwnd, &clientRc);

        if (!IsZoomed(hwnd)) {
            const UINT dpi = static_cast<UINT>(px::windowDpi(hwnd));
            const int topBorder = std::max(px::dpiScale(5, static_cast<int>(dpi)),
                metricsForDpi(SM_CYSIZEFRAME, dpi));
            const int cornerW = px::dpiScale(12, static_cast<int>(dpi));
            if (clientPt.y >= 0 && clientPt.y < topBorder) {
                if (clientPt.x < cornerW) return HTTOPLEFT;
                if (clientPt.x >= clientRc.right - cornerW) return HTTOPRIGHT;
                return HTTOP;
            }
        }

        // Return HTMAXBUTTON over the custom maximize/restore button to trigger Windows 11 Snap Layouts
        if (ptIn(maxButtonRect_, clientPt.x, clientPt.y)) {
            return HTMAXBUTTON;
        }

        // Top tab strip (tabs, scroll arrows, '+' button) stays HTCLIENT; trailing blank space stays HTCAPTION
        if (ptIn(tabBarLayout_.stripRect, clientPt.x, clientPt.y) ||
            hitTestTabBarLayout(tabBarLayout_, clientPt.x, clientPt.y).part != TabHitPart::None) {
            return HTCLIENT;
        }

        // Any other interactive control or floating sidebar island group stays HTCLIENT
        if (hitTestMainId(clientPt.x, clientPt.y) != 0 ||
            ptIn(railFileCardRect_, clientPt.x, clientPt.y) ||
            ptIn(railViewCardRect_, clientPt.x, clientPt.y) ||
            ptIn(railNavCardRect_, clientPt.x, clientPt.y)) return HTCLIENT;
        if (clientPt.y >= 0 && clientPt.y < topBarRect_.bottom) return HTCAPTION;
        return HTCLIENT;
    }

    case WM_NCMOUSEMOVE: {
        if (hoveredTabHit_.part != TabHitPart::None) {
            hoveredTabHit_ = {};
            InvalidateRect(hwnd, &topBarRect_, FALSE);
        }
        if (wParam == HTMAXBUTTON) {
            if (hoveredId_ != static_cast<int>(ID_WIN_MAX) || splitHovered_) {
                const int oldHover = hoveredId_;
                const bool oldSplit = splitHovered_;
                hoveredId_ = static_cast<int>(ID_WIN_MAX);
                splitHovered_ = false;
                invalidateMainItem(oldHover);
                if (oldSplit) invalidateSplitHandle();
                invalidateMainItem(static_cast<int>(ID_WIN_MAX));
            }
            if (!ncTracking_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE | TME_NONCLIENT, hwnd, 0};
                TrackMouseEvent(&tme);
                ncTracking_ = true;
            }
            return 0;
        }
        if (hoveredId_ != 0 || splitHovered_) {
            const int oldHover = hoveredId_;
            const bool oldSplit = splitHovered_;
            hoveredId_ = 0;
            splitHovered_ = false;
            invalidateMainItem(oldHover);
            if (oldSplit) invalidateSplitHandle();
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    case WM_NCMOUSELEAVE:
        ncTracking_ = false;
        if (hoveredId_ == static_cast<int>(ID_WIN_MAX)) {
            hoveredId_ = 0;
            invalidateMainItem(static_cast<int>(ID_WIN_MAX));
        }
        if (hoveredTabHit_.part != TabHitPart::None) {
            hoveredTabHit_ = {};
            InvalidateRect(hwnd, &topBarRect_, FALSE);
        }
        return 0;

    case WM_NCLBUTTONDOWN:
        if (wParam == HTMAXBUTTON) {
            const int prevPressed = pressedId_;
            pressedId_ = static_cast<int>(ID_WIN_MAX);
            hoveredId_ = static_cast<int>(ID_WIN_MAX);
            SetCapture(hwnd);
            if (prevPressed != 0) invalidateMainItem(prevPressed);
            invalidateMainItem(static_cast<int>(ID_WIN_MAX));
            // Do not pass to DefWindowProc: prevents painting legacy Win32 maximize button
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_NCLBUTTONUP:
        if (wParam == HTMAXBUTTON) {
            const bool wasMax = (pressedId_ == static_cast<int>(ID_WIN_MAX));
            pressedId_ = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            invalidateMainItem(static_cast<int>(ID_WIN_MAX));
            if (wasMax) handleCommand(ID_WIN_MAX);
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_NCLBUTTONDBLCLK:
        if (wParam == HTMAXBUTTON) return 0;
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_NCRBUTTONUP:
        if (wParam == HTCAPTION) {
            showSystemMenu(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        const UINT dpi = static_cast<UINT>(px::windowDpi(hwnd));
        const int fx = metricsForDpi(SM_CXSIZEFRAME, dpi) + metricsForDpi(SM_CXPADDEDBORDER, dpi);
        const int fy = metricsForDpi(SM_CYSIZEFRAME, dpi) + metricsForDpi(SM_CXPADDEDBORDER, dpi);
        // Compact 420x320 dp minimum client area so 1/2, 1/3, and 2x2 Snap Layouts fit even at 150% DPI
        mmi->ptMinTrackSize.x = px::dpiScale(420, static_cast<int>(dpi)) + fx * 2;
        mmi->ptMinTrackSize.y = px::dpiScale(320, static_cast<int>(dpi)) + fy;
        return 0;
    }

    case WM_ENTERSIZEMOVE:
        inSizeMove_ = true;
        return 0;

    case WM_EXITSIZEMOVE:
        inSizeMove_ = false;
        return 0;

    case WM_SIZE:
        if (pageAnimActive_) {
            stopPageAnimation(true, wParam != SIZE_MINIMIZED);
        }
        if (wParam == SIZE_MINIMIZED) {
            if (toast_ && IsWindowVisible(toast_)) ShowWindow(toast_, SW_HIDE);
        } else {
            layout();
            if (toastVisible_ && toast_ && !IsWindowVisible(toast_)) {
                ShowWindow(toast_, SW_SHOWNOACTIVATE);
            }
        }
        return 0;

    case WM_MOVE:
        if (toastVisible_) moveToastOnly();
        return 0;

    case WM_DPICHANGED: {
        if (pageAnimActive_) {
            stopPageAnimation(true, true);
        }
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        for (auto& tab : tabs_) tab.cachedDpi = 0;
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
        return 0;
    }

    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        const UINT fileCount = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        int openedCount = 0;
        bool lastSwitched = false;
        std::wstring lastName;
        for (UINT i = 0; i < fileCount; ++i) {
            const UINT len = DragQueryFileW(drop, i, nullptr, 0);
            if (len == 0) continue;
            std::wstring dropped(static_cast<size_t>(len) + 1, L'\0');
            DragQueryFileW(drop, i, dropped.data(), len + 1);
            dropped.resize(len);
            bool switched = false;
            if (openFile(dropped, &switched)) {
                ++openedCount;
                lastSwitched = switched;
                lastName = displayFileName();
            }
        }
        DragFinish(drop);
        if (openedCount >= 1) {
            if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
            else if (pageAnimActive_ && settingsPageVisible_) pageEditSnap_.reset();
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
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        if (hit == HTCLIENT) {
            if (draggingSplit_ || splitHovered_) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
            if (draggingTab_ || isTabHitInteractive(hoveredTabHit_)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            if (hoveredId_ != 0) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    // 处理分栏手柄实时拖拽（带 QPC 节流）、标签页水平拖拽排序及常规悬停命中更新
    case WM_MOUSEMOVE: {
        if (draggingSplit_) {
            // 合并排队中的鼠标移动消息，避免高回报率鼠标导致分栏手柄滞后
            MSG nextMsg{};
            while (PeekMessageW(&nextMsg, hwnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {
                lParam = nextMsg.lParam;
            }
            const int mx = GET_X_LPARAM(lParam);
            const int dpi = px::windowDpi(hwnd);
            const int gap = panelGapPx(dpi);
            const int avail = std::max(120, (workRight_ - workLeft_) - gap);
            const int minPane = std::min(px::dpiScale(200, dpi), std::max(px::dpiScale(110, dpi), avail / 3));
            const int maxPane = std::max(minPane, avail - minPane);
            const int desiredLeft = std::clamp(mx - workLeft_ - gap / 2, minPane, maxPane);
            const int curLeft = static_cast<int>(previewCardRect_.right - previewCardRect_.left);
            if (!splitDragPending_ && desiredLeft == curLeft) {
                return 0;
            }
            const double nextRatio = std::clamp(static_cast<double>(desiredLeft) / avail, 0.20, 0.80);
            const int nextPct = std::clamp(static_cast<int>(std::lround(nextRatio * 100.0)), 20, 80);
            // 限制超高回报率鼠标（如 1000Hz）下的同步重绘频率，防止过度占用 DWM 合成；
            // 4ms 间隔可完整覆盖 60~240Hz 显示器，同时通过短定时器确保最终位置必达。
            const LONGLONG nowQpc = qpcNow();
            if (lastSplitDragQpc_ > 0 && qpcSeconds(lastSplitDragQpc_, nowQpc) < 0.004) {
                pendingSplitRatio_ = nextRatio;
                pendingSplitPct_ = nextPct;
                if (!splitDragPending_) {
                    splitDragPending_ = true;
                    SetTimer(hwnd, TIMER_SPLIT_DRAG, 4, nullptr);
                }
                return 0;
            }
            splitDragPending_ = false;
            KillTimer(hwnd, TIMER_SPLIT_DRAG);
            lastSplitDragQpc_ = nowQpc;
            splitRatio_ = nextRatio;
            settings_.splitPercent = nextPct;
            layoutWorkspacePanes(true);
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
                InvalidateRect(hwnd, &topBarRect_, FALSE);
                UpdateWindow(hwnd);
            }
            return 0;
        }

        ncTracking_ = false;
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        const bool nextSplitHover = !settingsPageVisible_ && !pageAnimActive_ && settings_.viewMode == ViewMode::Split &&
            ptIn(splitHandleRect_, x, y);
        const TabHit nextTabHit = nextSplitHover ? TabHit{} : hitTestTabBarLayout(tabBarLayout_, x, y);
        const int nextHover = (nextSplitHover || nextTabHit.part != TabHitPart::None) ? 0 : hitTestMainId(x, y);
        if (nextTabHit != hoveredTabHit_) {
            hoveredTabHit_ = nextTabHit;
            InvalidateRect(hwnd, &topBarRect_, FALSE);
        }
        if (nextHover != hoveredId_ || nextSplitHover != splitHovered_) {
            const int oldHover = hoveredId_;
            const bool oldSplit = splitHovered_;
            hoveredId_ = nextHover;
            splitHovered_ = nextSplitHover;
            invalidateMainItem(oldHover);
            invalidateMainItem(nextHover);
            if (oldSplit || nextSplitHover) invalidateSplitHandle();
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }

    case WM_MOUSELEAVE:
        if (!draggingSplit_ && !draggingTab_) {
            if (hoveredId_ != 0 || pressedId_ != 0 || splitHovered_) {
                const int oldHover = hoveredId_;
                const int oldPress = pressedId_;
                const bool oldSplit = splitHovered_;
                hoveredId_ = 0;
                if (GetCapture() != hwnd) pressedId_ = 0;
                splitHovered_ = false;
                invalidateMainItem(oldHover);
                invalidateMainItem(oldPress);
                if (oldSplit) invalidateSplitHandle();
            }
            if (hoveredTabHit_.part != TabHitPart::None ||
                (GetCapture() != hwnd && pressedTabHit_.part != TabHitPart::None)) {
                hoveredTabHit_ = {};
                if (GetCapture() != hwnd) pressedTabHit_ = {};
                InvalidateRect(hwnd, &topBarRect_, FALSE);
            }
        }
        return 0;

    case WM_LBUTTONDOWN: {
        if (recordingAction_ != HotkeyAction::None) {
            cancelHotkeyRecording(true);
        }
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (!settingsPageVisible_ && !pageAnimActive_ && settings_.viewMode == ViewMode::Split && ptIn(splitHandleRect_, x, y)) {
            draggingSplit_ = true;
            splitDragPending_ = false;
            lastSplitDragQpc_ = 0;
            SetCapture(hwnd);
            invalidateSplitHandle();
            return 0;
        }
        if (hitTestTabBarLayout(tabBarLayout_, x, y).part != TabHitPart::None) {
            handleTabBarLeftPress(x, y);
            return 0;
        }
        const int hit = hitTestMainId(x, y);
        if (hit != 0) {
            const int prevPress = pressedId_;
            pressedId_ = hit;
            SetCapture(hwnd);
            invalidateMainItem(prevPress);
            invalidateMainItem(hit);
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
        if (!settingsPageVisible_ && !pageAnimActive_ && settings_.viewMode == ViewMode::Split && ptIn(splitHandleRect_, x, y)) {
            splitDragPending_ = false;
            KillTimer(hwnd, TIMER_SPLIT_DRAG);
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
        // Save interaction state BEFORE ReleaseCapture(), because ReleaseCapture()
        // synchronously dispatches WM_CAPTURECHANGED which resets active capture fields.
        const bool wasDraggingSplit = draggingSplit_;
        const bool wasDraggingTab = draggingTab_;
        const bool wasTabDragPending = tabDragPending_;
        const TabHit wasPressedTab = pressedTabHit_;
        const int wasPressed = pressedId_;
        draggingSplit_ = false;
        draggingTab_ = false;
        tabDragPending_ = false;
        dragTabIndex_ = -1;
        pressedTabHit_ = {};
        pressedId_ = 0;
        if (GetCapture() == hwnd) ReleaseCapture();

        if (wasDraggingSplit) {
            flushPendingSplitDrag();
            saveSettings(settings_);
            invalidateSplitHandle();
            return 0;
        }
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (wasDraggingTab || wasTabDragPending) {
            hoveredTabHit_ = hitTestTabBarLayout(tabBarLayout_, x, y);
            ensureActiveTabVisible();
            InvalidateRect(hwnd, &topBarRect_, FALSE);
            return 0;
        }
        if (wasPressedTab.part != TabHitPart::None) {
            const TabHit curHit = hitTestTabBarLayout(tabBarLayout_, x, y);
            hoveredTabHit_ = curHit;
            InvalidateRect(hwnd, &topBarRect_, FALSE);
            if (curHit == wasPressedTab) {
                switch (curHit.part) {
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
        if (draggingSplit_) {
            flushPendingSplitDrag();
            draggingSplit_ = false;
            saveSettings(settings_);
            invalidateSplitHandle();
        }
        if (draggingTab_ || tabDragPending_ || pressedTabHit_.part != TabHitPart::None || middlePressTabIndex_ != -1) {
            draggingTab_ = false;
            tabDragPending_ = false;
            dragTabIndex_ = -1;
            pressedTabHit_ = {};
            middlePressTabIndex_ = -1;
            InvalidateRect(hwnd, &topBarRect_, FALSE);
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

    // 接收 Scintilla 编辑通知：同步脏标记、重新高亮语法、刷新预览与双向滚动联动
    case WM_NOTIFY: {
        auto* header = reinterpret_cast<NMHDR*>(lParam);
        if (header && header->hwndFrom == editor_) {
            const auto* scn = reinterpret_cast<SCNotification*>(lParam);
            TabState* tab = activeTabPtr();
            if (header->code == SCN_SAVEPOINTREACHED && !initializing_ && tab) {
                tab->dirty = false;
                updateTitle();
                updateMetrics();
                InvalidateRect(hwnd, &topBarRect_, FALSE);
                InvalidateRect(hwnd, &railFileCardRect_, FALSE);
            } else if (header->code == SCN_SAVEPOINTLEFT && !initializing_ && tab) {
                tab->dirty = true;
                tab->reusablePlaceholder = false;
                updateTitle();
                updateMetrics();
                InvalidateRect(hwnd, &topBarRect_, FALSE);
                InvalidateRect(hwnd, &railFileCardRect_, FALSE);
            } else if (header->code == SCN_MODIFIED && !initializing_ && tab &&
                       (scn->modificationType & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT))) {
                tab->dirty = true;
                tab->reusablePlaceholder = false;
                readEditor();
                updateTitle();
                updateMetrics();
                restyleEditor();
                refreshPreview();
                InvalidateRect(hwnd, &topBarRect_, FALSE);
                InvalidateRect(hwnd, &railFileCardRect_, FALSE);
                RECT hdr{editorCardRect_.left, editorCardRect_.top,
                    editorCardRect_.right, editorCardRect_.top + px::scaleFor(hwnd, kCardHeaderH)};
                InvalidateRect(hwnd, &hdr, FALSE);
            } else if (header->code == SCN_UPDATEUI && !initializing_) {
                if (scn->updated & SC_UPDATE_CONTENT) {
                    updateMetrics();
                }
                if (settings_.syncScroll && !syncingScroll_ && !draggingSplit_ && (scn->updated & SC_UPDATE_V_SCROLL)) {
                    syncPreviewToEditor();
                }
            }
        }
        return 0;
    }

    // 滚轮事件路由：顶栏溢出时横向滚动标签条，其余按指针位置转发至设置页/编辑器/预览窗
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

        if (pageAnimActive_) {
            stopPageAnimation(true, true);
        }

        HWND target = nullptr;
        if (settingsPageVisible_ && settingsPage_ && IsWindowVisible(settingsPage_)) {
            target = settingsPage_;
        } else if (!settingsPageVisible_) {
            if (editor_ && IsWindowVisible(editor_) && ptIn(editorCardRect_, clientPt.x, clientPt.y)) {
                target = editor_;
            } else if (preview_ && IsWindowVisible(preview_) && ptIn(previewCardRect_, clientPt.x, clientPt.y)) {
                target = preview_;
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
                forwardingWheel_ = true;
                SendMessageW(target, WM_MOUSEWHEEL, wParam, MAKELPARAM(cx, cy));
                forwardingWheel_ = false;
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

    case WM_TIMER:
        if (wParam == TIMER_TOAST) {
            hideToast();
        } else if (wParam == TIMER_NAV_ANIM) {
            stepNavAnimation();
        } else if (wParam == TIMER_VIEW_ANIM) {
            stepViewAnimation();
        } else if (wParam == TIMER_PAGE_ANIM) {
            stepPageAnimation();
        } else if (wParam == TIMER_SPLIT_DRAG) {
            flushPendingSplitDrag();
        }
        return 0;

    case WM_FONTCHANGE:
        invalidateSystemFontCache();
        if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
        PostMessageW(hwnd, WM_REFRESH_THEME, 0, 0);
        return 0;

    case WM_SETTINGCHANGE:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
        PostMessageW(hwnd, WM_REFRESH_THEME, 0, 0);
        return 0;

    case WM_REFRESH_THEME:
        refreshTheme(false);
        return 0;

    case WM_CLOSE:
        if (confirmCloseAll()) DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, TIMER_TOAST);
        KillTimer(hwnd, TIMER_NAV_ANIM);
        KillTimer(hwnd, TIMER_VIEW_ANIM);
        KillTimer(hwnd, TIMER_SPLIT_DRAG);
        stopPageAnimation(false, false);
        releaseAllTabDocs();
        PostQuitMessage(0);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        // 在 BeginPaint 清空无效区域前先抓取精确的更新区域（可能由多个离散矩形组成，
        // 如拖拽分栏时的 seam + hdrStrip），避免仅用外接包围盒重绘整块工作区背景。
        HRGN updateRgn = CreateRectRgn(0, 0, 0, 0);
        const int rgnType = updateRgn ? GetUpdateRgn(hwnd, updateRgn, FALSE) : ERROR;
        PAINTSTRUCT paint{};
        HDC rawDc = BeginPaint(hwnd, &paint);
        RECT client{};
        GetClientRect(hwnd, &client);
        const RECT dirty = paint.rcPaint;
        if (dirty.right > dirty.left && dirty.bottom > dirty.top &&
            client.right > 0 && client.bottom > 0) {
            HDC dc = mainBuffer_.begin(rawDc, client.right, client.bottom, dirty, acrylicBackdrop_,
                rgnType == COMPLEXREGION ? updateRgn : nullptr);
            auto excludeChild = [&](HWND child) {
                if (child && IsWindowVisible(child)) {
                    RECT cr{};
                    GetWindowRect(child, &cr);
                    MapWindowPoints(HWND_DESKTOP, hwnd, reinterpret_cast<POINT*>(&cr), 2);
                    mainBuffer_.excludeRect(cr);
                }
            };
            // On Win11 Acrylic, editor_ and preview_ are opaque WS_EX_LAYERED children; keep their
            // underlying card interiors painted with opaque cardBg to prevent transparent resize seams.
            if (!acrylicBackdrop_) {
                excludeChild(editor_);
                excludeChild(preview_);
            }
            excludeChild(settingsPage_);
            paintMain(dc, client, dirty);
            mainBuffer_.present(rawDc, dirty, extendedTopFrame_);
        }
        if (updateRgn) DeleteObject(updateRgn);
        EndPaint(hwnd, &paint);
        return 0;
    }

    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// ---------------------------------------------------------------------------
// 界面字体创建与子控件初始化
// ---------------------------------------------------------------------------

// 按指定 DPI 重建主界面各字号等级的 GDI 字体句柄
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
    replace(uiSmallFont_, px::createUiFont(px::dpiScale(13, d), FW_NORMAL, uiFace));
    replace(uiSmallBoldFont_, px::createUiFont(px::dpiScale(13, d), FW_SEMIBOLD, uiFace));
    replace(uiCaptionFont_, px::createUiFont(px::dpiScale(12, d), FW_MEDIUM, uiFace));
}

// 创建 Scintilla 编辑器、Direct2D 预览视图、设置页与 Toast 浮层，
// 并初始化 DirectWriteDC 渲染、Obsidian 风格快捷键映射及初始标签文档。
void Application::createControls() {
    createFonts(px::windowDpi(window_));

    editor_ = CreateWindowExW(0, L"Scintilla", nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | WS_HSCROLL,
        0, 0, 1, 1, window_, ctrlId(ID_EDITOR), instance_, nullptr);

    previewView_.create(window_, instance_, ID_PREVIEW, palette_, settings_.fontSizePt);
    previewView_.setFonts(resolveFontConfig(settings_.fonts));
    previewView_.setEnglishUi(isEnglishUi());
    preview_ = previewView_.hwnd();
    previewView_.setScrollCallback([this]() {
        if (settings_.syncScroll && !syncingScroll_) syncEditorToPreview();
    });
    previewView_.setSourceLineCallback([this](int zeroBasedLine) {
        jumpToSourceLine(zeroBasedLine);
    });

    settingsPage_ = CreateWindowExW(0, settingsClass, nullptr,
        WS_CHILD | WS_CLIPCHILDREN,
        0, 0, 1, 1, window_, nullptr, instance_, this);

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

    // Configure Scintilla with DirectWriteDC + GDI buffered draw so CJK glyphs render crisp
    // and child-window splitter resizing stays 100% tear-free without DXGI swapchain stalls.
    SendMessageW(editor_, SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DIRECTWRITEDC, 0);
    SendMessageW(editor_, SCI_SETBUFFEREDDRAW, 0, 0);
    SendMessageW(editor_, SCI_SETFONTQUALITY, SC_EFF_QUALITY_LCD_OPTIMIZED, 0);
    const std::string localeUtf8 = wideToUtf8(px::systemDefaultLocaleName());
    SendMessageW(editor_, SCI_SETFONTLOCALE, 0, reinterpret_cast<LPARAM>(localeUtf8.c_str()));
    SendMessageW(editor_, SCI_SETCODEPAGE, SC_CP_UTF8, 0);
    SendMessageW(editor_, SCI_SETMARGINTYPEN, 0, SC_MARGIN_NUMBER);
    SendMessageW(editor_, SCI_SETMARGINWIDTHN, 1, 0);
    SendMessageW(editor_, SCI_SETCARETLINEVISIBLE, 1, 0);
    SendMessageW(editor_, SCI_SETCARETWIDTH, 2, 0);
    SendMessageW(editor_, SCI_SETMODEVENTMASK, SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT, 0);
    configureScintillaDoc();
    SendMessageW(editor_, SCI_SETSCROLLWIDTHTRACKING, 1, 0);
    SendMessageW(editor_, SCI_SETLAYOUTCACHE, SC_CACHE_PAGE, 0);
    SendMessageW(editor_, SCI_SETMOUSEWHEELCAPTURES, 0, 0);

    // Align Scintilla's internal keymap with Obsidian Windows editing defaults and clear
    // non-Obsidian Ctrl defaults so unbinding a custom hotkey won't trigger unexpected actions.
    auto sciKey = [](int key, int mod) -> WPARAM {
        return static_cast<WPARAM>((key & 0xFFFF) | ((mod & 0xFFFF) << 16));
    };
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('D', SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('L', SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('L', SCMOD_CTRL | SCMOD_SHIFT), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('T', SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('T', SCMOD_CTRL | SCMOD_SHIFT), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('/', SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('\\', SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('[', SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey(']', SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('U', SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey('U', SCMOD_CTRL | SCMOD_SHIFT), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey(SCK_ADD, SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey(SCK_SUBTRACT, SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_CLEARCMDKEY, sciKey(SCK_DIVIDE, SCMOD_CTRL), 0);
    SendMessageW(editor_, SCI_ASSIGNCMDKEY, sciKey('C', SCMOD_CTRL), SCI_COPYALLOWLINE);
    SendMessageW(editor_, SCI_ASSIGNCMDKEY, sciKey('X', SCMOD_CTRL), SCI_CUTALLOWLINE);
    SendMessageW(editor_, SCI_ASSIGNCMDKEY, sciKey('Y', SCMOD_CTRL), SCI_REDO);
    SendMessageW(editor_, SCI_ASSIGNCMDKEY, sciKey('K', SCMOD_CTRL | SCMOD_SHIFT), SCI_LINEDELETE);

    // Adopt Scintilla's initial document into Tab 0 so tabs_ is always non-empty
    tabs_.clear();
    TabState initialTab{};
    initialTab.id = nextTabId_++;
    initialTab.untitledName = tr(L"\u672A\u547D\u540D.md", L"Untitled.md");
    initialTab.reusablePlaceholder = true;
    initialTab.sciDoc = static_cast<intptr_t>(SendMessageW(editor_, SCI_GETDOCPOINTER, 0, 0));
    if (initialTab.sciDoc != 0) {
        SendMessageW(editor_, SCI_ADDREFDOCUMENT, 0, initialTab.sciDoc);
    }
    tabs_.push_back(std::move(initialTab));
    activeTab_ = 0;

    applyEditorTheme();
    const wchar_t* themeName = palette_.dark ? L"DarkMode_Explorer" : L"Explorer";
    SetWindowTheme(editor_, themeName, nullptr);
    if (preview_) SetWindowTheme(preview_, themeName, nullptr);
    syncChildWindowAlphaLayer();

    layout();
    SendMessageW(editor_, SCI_SETFOCUS, 1, 0);
}

// ---------------------------------------------------------------------------
// 主窗口响应式布局、双栏拖拽分栏、Toast 定位与命中测试
// ---------------------------------------------------------------------------

// 返回当前侧栏紧凑模式下的统一面板间距（像素）
int Application::panelGapPx(int dpi) const {
    return px::dpiScale(compactRail_ ? kCompactPanelGap : kPanelGap, dpi);
}

// 统一计算主窗口所有区域几何：侧边三组浮动导航岛、顶栏标签条与窗口按钮、
// 快捷格式工具栏，以及编辑/预览卡片或设置子窗口位置，适配不同窗口宽度断点。
void Application::layout() {
    if (!window_) return;
    RECT rc{};
    GetClientRect(window_, &rc);
    const int W = rc.right;
    const int H = rc.bottom;
    if (W <= 0 || H <= 0) return;
    const int dpi = px::windowDpi(window_);
    const int wDp = MulDiv(W, 96, dpi);

    // Responsive breakpoints for Windows 11 Snap Layouts (1/2, 1/3, 2x2 quadrants)
    compactRail_ = (wDp < 760);
    const bool ultraCompact = (wDp < 540);

    // Unified spacing between all panels and outer edges (8dp normal, 6dp compact)
    const int gap = panelGapPx(dpi);
    const int tabH = px::dpiScale(ultraCompact ? kCompactTopControlHeight : kTopControlHeight, dpi);
    const int th = gap + tabH + gap;

    hitItems_.clear();
    maxButtonRect_ = RECT{0, 0, 0, 0};

    // 1. Floating Sidebar Islands (3 separate vertically-centered group cards: File / View / Navigation)
    const int railMarginX = gap;
    const int islandPad = px::dpiScale(apple::kRailIslandPadDp, dpi);
    const int itemW = px::dpiScale(compactRail_ ? 46 : 54, dpi);
    const int islandW = itemW + islandPad * 2;
    const int railColRight = railMarginX + islandW + railMarginX; // symmetric gap on left & right of islands

    const int minIslandMargin = gap;

    const int fullTileH = px::dpiScale(compactRail_ ? 42 : 44, dpi);
    const int fullGap = px::dpiScale(compactRail_ ? 6 : 8, dpi);
    const int fullGroupGap = gap;
    const int fullFileCardH = islandPad * 2 + fullTileH * 4 + fullGap * 3;
    const int fullViewCardH = islandPad * 2 + fullTileH * 3 + fullGap * 2;
    const int fullNavCardH = islandPad * 2 + fullTileH * 2 + fullGap;
    const int fullStackH = fullFileCardH + fullGroupGap + fullViewCardH + fullGroupGap + fullNavCardH;

    compactRailHeight_ = (fullStackH + minIslandMargin * 2 > H);

    int tileH = fullTileH;
    int tileGap = fullGap;
    int groupGap = fullGroupGap;
    int fileCardH = fullFileCardH;
    int viewCardH = fullViewCardH;
    int navCardH = fullNavCardH;
    int stackH = fullStackH;
    if (compactRailHeight_) {
        tileGap = px::dpiScale(4, dpi);
        groupGap = gap;
        const int overhead = islandPad * 6 + tileGap * 6 + groupGap * 2;
        const int maxStackH = std::max(px::dpiScale(180, dpi), H - minIslandMargin * 2);
        tileH = std::clamp((maxStackH - overhead) / 9,
            px::dpiScale(20, dpi), px::dpiScale(32, dpi));
        fileCardH = islandPad * 2 + tileH * 4 + tileGap * 3;
        viewCardH = islandPad * 2 + tileH * 3 + tileGap * 2;
        navCardH = islandPad * 2 + tileH * 2 + tileGap;
        stackH = fileCardH + groupGap + viewCardH + groupGap + navCardH;
    }

    const int stackTop = std::max(minIslandMargin, (H - stackH) / 2);
    const int cardLeft = railMarginX;
    const int cardRight = railMarginX + islandW;
    railRect_ = RECT{0, 0, railColRight, H};

    // Group 1 Card: File Actions (新建 / 打开 / 保存 / 另存为)
    railFileCardRect_ = RECT{cardLeft, stackTop, cardRight, stackTop + fileCardH};
    const int ix0 = cardLeft + islandPad;
    const int ix1 = cardRight - islandPad;
    int iy = railFileCardRect_.top + islandPad;

    fabRect_ = RECT{ix0, iy, ix1, iy + tileH};
    iy = fabRect_.bottom + tileGap;

    const auto pushRailFileAction = [&](UINT id, std::wstring_view lbl, px::Icon icon, px::ButtonVariant variant) {
        RECT br{ix0, iy, ix1, iy + tileH};
        hitItems_.push_back({id, br, lbl, icon, variant, 0});
        iy += tileH + tileGap;
    };
    pushRailFileAction(ID_OPEN, tr(L"\u6253\u5F00", L"Open"), px::Icon::FolderOpen, px::ButtonVariant::Outlined);
    pushRailFileAction(ID_SAVE, tr(L"\u4FDD\u5B58", L"Save"), px::Icon::Save, px::ButtonVariant::Outlined);
    pushRailFileAction(ID_SAVE_AS, tr(L"\u53E6\u5B58\u4E3A", L"Save As"), px::Icon::SaveAs, px::ButtonVariant::Outlined);

    // Group 2 Card: View Mode Switcher (源码 / 双栏 / 预览)
    const int viewCardTop = railFileCardRect_.bottom + groupGap;
    railViewCardRect_ = RECT{cardLeft, viewCardTop, cardRight, viewCardTop + viewCardH};
    viewSegItemRects_.clear();
    viewSegItemRects_.reserve(3);
    int vy = railViewCardRect_.top + islandPad;
    for (int i = 0; i < 3; ++i) {
        viewSegItemRects_.push_back(RECT{ix0, vy, ix1, vy + tileH});
        vy += tileH + tileGap;
    }

    // Group 3 Card: Navigation Pages (编辑 / 设置)
    const int navCardTop = railViewCardRect_.bottom + groupGap;
    railNavCardRect_ = RECT{cardLeft, navCardTop, cardRight, navCardTop + navCardH};
    const int navEditTop = railNavCardRect_.top + islandPad;
    navEditRect_ = RECT{ix0, navEditTop, ix1, navEditTop + tileH};
    navSettingsRect_ = RECT{ix0, navEditRect_.bottom + tileGap, ix1, navEditRect_.bottom + tileGap + tileH};

    // 2. Top App Bar Geometry (Multi-Tab Strip + Draggable Caption Space + Window Controls)
    topBarRect_ = RECT{railColRight, 0, W, th};
    ultraCompactTopBar_ = ultraCompact;

    const int rightPad = gap;
    const int winBtnSz = tabH;
    const int winBtnGap = px::dpiScale(ultraCompact ? 2 : 4, dpi);
    const int winBtnY = gap;

    int rx = W - rightPad;
    const auto pushRightWinBtn = [&](UINT id, px::Icon icon) {
        RECT br{rx - winBtnSz, winBtnY, rx, winBtnY + winBtnSz};
        if (id == ID_WIN_MAX) maxButtonRect_ = br;
        hitItems_.push_back({id, br, {}, icon, px::ButtonVariant::Text, 2});
        rx -= winBtnSz + winBtnGap;
    };
    pushRightWinBtn(ID_WIN_CLOSE, px::Icon::Close);
    pushRightWinBtn(ID_WIN_MAX, IsZoomed(window_) ? px::Icon::Restore : px::Icon::Maximize);
    pushRightWinBtn(ID_WIN_MIN, px::Icon::Minimize);

    // Reserve a guaranteed draggable HTCAPTION area between the tab bar and window controls
    const int tabY = gap;
    const int tabLeft = railColRight;
    const int dragReserve = px::dpiScale(ultraCompact ? 28 : 56, dpi);
    const int tabMaxRight = std::max(tabLeft, rx - dragReserve);
    tabBarBounds_ = RECT{tabLeft, tabY, tabMaxRight, tabY + tabH};
    layoutTabBar(false);

    // 3. Workspace Body (Formatting Toolbar + Rounded Cards OR Settings Page)
    workLeft_ = railColRight;
    workRight_ = W - gap;
    bodyBottom_ = H - gap;

    const bool showFormatBar = !settingsPageVisible_ && settings_.viewMode != ViewMode::Preview;
    cardsTop_ = th;

    formatBarRect_ = RECT{0, 0, 0, 0};
    if (showFormatBar) {
        // 与上方标签栏及窗口控制按钮保持一致高度（34dp，超紧凑宽度 30dp）
        const int fbH = tabH;
        const int fbPad = px::dpiScale(apple::kFormatBarPadDp, dpi);
        formatBarRect_ = RECT{workLeft_, cardsTop_, workRight_, cardsTop_ + fbH};
        cardsTop_ += fbH + gap;

        // Uniform concentric inset `fbPad` on all 4 edges: R_btn = R_bar - fbPad
        const int btnY = formatBarRect_.top + fbPad;
        const int btnH = std::max(px::dpiScale(18, dpi), fbH - fbPad * 2);
        int fx = formatBarRect_.left + fbPad;
        const int stepperReserve = (workRight_ - workLeft_ >= px::dpiScale(300, dpi)) ? px::dpiScale(102, dpi) : px::dpiScale(12, dpi);
        for (const auto& spec : kFormatSpecs) {
            if (spec.sepBefore) fx += px::dpiScale(8, dpi);
            const int bw = px::dpiScale(spec.width, dpi);
            if (fx + bw > formatBarRect_.right - stepperReserve) break;
            hitItems_.push_back({spec.id, RECT{fx, btnY, fx + bw, btnY + btnH}, spec.label, spec.icon,
                px::ButtonVariant::Text, 1});
            fx += bw + px::dpiScale(4, dpi);
        }

        const int stepBtnW = btnH;
        int srx = formatBarRect_.right - fbPad;
        if (srx - px::dpiScale(84, dpi) > fx) {
            hitItems_.push_back({ID_FONT_INC, RECT{srx - stepBtnW, btnY, srx, btnY + btnH},
                {}, px::Icon::Plus, px::ButtonVariant::Text, 4});
            srx -= stepBtnW + px::dpiScale(26, dpi);
            hitItems_.push_back({ID_FONT_DEC, RECT{srx - stepBtnW, btnY, srx, btnY + btnH},
                {}, px::Icon::Minus, px::ButtonVariant::Text, 4});
        }
    }

    // 4. Editor & Preview Rounded Cards OR Settings Page
    const bool hideChildrenForTransition = pageAnimActive_ || capturingPageSnap_;
    if (!settingsPageVisible_) {
        layoutWorkspacePanes(false);
    } else {
        editorCardRect_ = RECT{0, 0, 0, 0};
        previewCardRect_ = RECT{0, 0, 0, 0};
        splitHandleRect_ = RECT{0, 0, 0, 0};
        if (IsWindowVisible(editor_)) ShowWindow(editor_, SW_HIDE);
        if (IsWindowVisible(preview_)) ShowWindow(preview_, SW_HIDE);
        const RECT nextSettings{workLeft_, th, workLeft_ + std::max(100, workRight_ - workLeft_), th + std::max(100, H - th)};
        if (!rectEqual(nextSettings, lastSettingsRect_)) {
            lastSettingsRect_ = nextSettings;
            SetWindowPos(settingsPage_, nullptr, nextSettings.left, nextSettings.top,
                nextSettings.right - nextSettings.left, nextSettings.bottom - nextSettings.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }
        RECT sc{};
        GetClientRect(settingsPage_, &sc);
        layoutSettings(sc);
        if (hideChildrenForTransition) {
            if (IsWindowVisible(settingsPage_)) ShowWindow(settingsPage_, SW_HIDE);
        } else if (!IsWindowVisible(settingsPage_)) {
            ShowWindow(settingsPage_, SW_SHOW);
        }
    }

    // 5. Reposition floating toast if visible (position-only during resize/layout)
    if (toastVisible_) repositionToast(false);

    InvalidateRect(window_, nullptr, FALSE);
    if (settingsPageVisible_ && !hideChildrenForTransition) InvalidateRect(settingsPage_, nullptr, FALSE);
}

// 提交拖拽分栏节流期间暂存的最新比例并立即刷新工作区布局
void Application::flushPendingSplitDrag() {
    if (window_) KillTimer(window_, TIMER_SPLIT_DRAG);
    if (!splitDragPending_) return;
    splitDragPending_ = false;
    splitRatio_ = pendingSplitRatio_;
    settings_.splitPercent = pendingSplitPct_;
    lastSplitDragQpc_ = qpcNow();
    layoutWorkspacePanes(true);
}

// 根据当前视图模式与 splitRatio_ 布局编辑/预览卡片及子窗口，
// 使用 DeferWindowPos 原子移动并在仅更新工作区时做局部无缝重绘。
void Application::layoutWorkspacePanes(bool invalidateOnlyWorkspace) {
    if (!window_ || settingsPageVisible_) return;
    const int dpi = px::windowDpi(window_);
    const int workW = std::max(140, workRight_ - workLeft_);
    const int cardH = std::max(100, bodyBottom_ - cardsTop_);
    const int hdrH = px::dpiScale(kCardHeaderH, dpi);
    const int insetX = px::dpiScale(apple::kCardHeaderPadDp, dpi);
    const int insetBottom = px::dpiScale(10, dpi);
    const RECT oldSplitRect = splitHandleRect_;

    editorCardRect_ = RECT{0, 0, 0, 0};
    previewCardRect_ = RECT{0, 0, 0, 0};
    splitHandleRect_ = RECT{0, 0, 0, 0};

    if (settings_.viewMode == ViewMode::Split) {
        const int gap = panelGapPx(dpi);
        const int avail = std::max(120, workW - gap);
        const int minPane = std::min(px::dpiScale(200, dpi), std::max(px::dpiScale(110, dpi), avail / 3));
        const int maxPane = std::max(minPane, avail - minPane);
        const int leftW = std::clamp(static_cast<int>(std::lround(avail * splitRatio_)), minPane, maxPane);
        // 双栏布局：左侧为预览卡片，中间为拖拽分栏手柄，右侧为语法编辑卡片
        previewCardRect_ = RECT{workLeft_, cardsTop_, workLeft_ + leftW, cardsTop_ + cardH};
        splitHandleRect_ = RECT{previewCardRect_.right, cardsTop_, previewCardRect_.right + gap, cardsTop_ + cardH};
        editorCardRect_ = RECT{splitHandleRect_.right, cardsTop_, workRight_, cardsTop_ + cardH};
    } else if (settings_.viewMode == ViewMode::Editor) {
        editorCardRect_ = RECT{workLeft_, cardsTop_, workRight_, cardsTop_ + cardH};
    } else {
        previewCardRect_ = RECT{workLeft_, cardsTop_, workRight_, cardsTop_ + cardH};
    }

    const bool showEditor = settings_.viewMode != ViewMode::Preview;
    const bool showPreview = settings_.viewMode != ViewMode::Editor;

    RECT nextEditorRect{};
    RECT nextPreviewRect{};
    bool moveEditor = false;
    bool movePreview = false;

    if (showEditor) {
        const int ex = editorCardRect_.left + insetX;
        const int ey = editorCardRect_.top + hdrH + px::dpiScale(4, dpi);
        const int ew = std::max(40, static_cast<int>(editorCardRect_.right - editorCardRect_.left) - insetX * 2);
        const int eh = std::max(40, static_cast<int>(editorCardRect_.bottom - editorCardRect_.top) - hdrH - insetBottom - px::dpiScale(4, dpi));
        nextEditorRect = RECT{ex, ey, ex + ew, ey + eh};
        moveEditor = !rectEqual(nextEditorRect, lastEditorRect_);
    }
    if (showPreview) {
        // 将内边距直接纳入预览子窗口位置（与 cardBg 无缝融合），避免窗口缩放时反复重设内边距
        const int padLeft = px::dpiScale(12, dpi);
        const int padTop = px::dpiScale(8, dpi);
        const int px0 = previewCardRect_.left + insetX + padLeft;
        const int py0 = previewCardRect_.top + hdrH + padTop;
        const int pw = std::max(40, static_cast<int>(previewCardRect_.right - insetX) - px0);
        const int ph = std::max(40, static_cast<int>(previewCardRect_.bottom - insetBottom) - py0);
        nextPreviewRect = RECT{px0, py0, px0 + pw, py0 + ph};
        movePreview = !rectEqual(nextPreviewRect, lastPreviewRect_);
    }

    if (moveEditor || movePreview) {
        // 批量调整子窗口期间屏蔽同步滚动回环，防止 Scintilla WM_SIZE 触发额外的一次预览重绘
        const bool prevSyncing = syncingScroll_;
        syncingScroll_ = true;
        HDWP dwp = BeginDeferWindowPos((moveEditor ? 1 : 0) + (movePreview ? 1 : 0));
        if (dwp) {
            constexpr UINT kMoveFlags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS;
            if (moveEditor) {
                dwp = DeferWindowPos(dwp, editor_, nullptr, nextEditorRect.left, nextEditorRect.top,
                    nextEditorRect.right - nextEditorRect.left, nextEditorRect.bottom - nextEditorRect.top,
                    kMoveFlags);
                lastEditorRect_ = nextEditorRect;
            }
            if (movePreview && dwp) {
                dwp = DeferWindowPos(dwp, preview_, nullptr, nextPreviewRect.left, nextPreviewRect.top,
                    nextPreviewRect.right - nextPreviewRect.left, nextPreviewRect.bottom - nextPreviewRect.top,
                    kMoveFlags);
                lastPreviewRect_ = nextPreviewRect;
            }
            if (dwp) EndDeferWindowPos(dwp);
        }
        syncingScroll_ = prevSyncing;
    }

    const bool hideChildrenForTransition = pageAnimActive_ || capturingPageSnap_;
    const bool visibleEditor = showEditor && !hideChildrenForTransition;
    const bool visiblePreview = showPreview && !hideChildrenForTransition;
    if (IsWindowVisible(editor_) != (visibleEditor ? TRUE : FALSE)) {
        ShowWindow(editor_, visibleEditor ? SW_SHOW : SW_HIDE);
    }
    if (IsWindowVisible(preview_) != (visiblePreview ? TRUE : FALSE)) {
        ShowWindow(preview_, visiblePreview ? SW_SHOW : SW_HIDE);
    }
    if (IsWindowVisible(settingsPage_)) {
        ShowWindow(settingsPage_, SW_HIDE);
    }

    if (invalidateOnlyWorkspace) {
        const bool splitMoved = !rectEqual(oldSplitRect, splitHandleRect_);
        if (!moveEditor && !movePreview && !splitMoved) {
            return;
        }
        if (oldSplitRect.right > oldSplitRect.left && splitHandleRect_.right > splitHandleRect_.left) {
            const int margin = px::dpiScale(26, dpi);
            RECT seam{
                std::max(workLeft_, static_cast<int>(std::min(oldSplitRect.left, splitHandleRect_.left)) - margin),
                cardsTop_,
                std::min(workRight_, static_cast<int>(std::max(oldSplitRect.right, splitHandleRect_.right)) + margin),
                bodyBottom_
            };
            RECT hdrStrip{workLeft_, cardsTop_, workRight_, cardsTop_ + hdrH + px::dpiScale(6, dpi)};
            InvalidateRect(window_, &seam, FALSE);
            InvalidateRect(window_, &hdrStrip, FALSE);
            // 同步刷新父窗口、预览与编辑器，确保拖拽分栏时三者帧同步、无接缝残影
            UpdateWindow(window_);
            if (showPreview && preview_) UpdateWindow(preview_);
            if (showEditor && editor_) UpdateWindow(editor_);
        } else {
            RECT ws{workLeft_, cardsTop_, workRight_, bodyBottom_};
            InvalidateRect(window_, &ws, FALSE);
        }
    }
}

// 计算底部居中 Toast 浮层尺寸与屏幕坐标（Win10 降级使用圆角 HRGN 裁剪）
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
        POINT pt{workLeft_ + (workW - toastW_) / 2, bodyBottom_ - toastH_ - px::dpiScale(18, dpi)};
        ClientToScreen(window_, &pt);
        SetWindowPos(toast_, HWND_TOP, pt.x, pt.y, toastW_, toastH_, SWP_NOACTIVATE);
        // On Windows 11, let native DWMWCP_ROUND render smooth AA corners & drop shadow without jagged HRGN clipping.
        if (!toastUsesDwmRound_) {
            const int diam = px::dpiScale(static_cast<int>(apple::kWin11DwmRadiusDp * 2.0f), dpi);
            HRGN rgn = CreateRoundRectRgn(0, 0, toastW_ + 1, toastH_ + 1, diam, diam);
            SetWindowRgn(toast_, rgn, TRUE);
        }
    } else {
        moveToastOnly();
    }
}

void Application::moveToastOnly() {
    if (!toastVisible_ || !toast_ || !window_ || IsIconic(window_) || toastW_ <= 0 || toastH_ <= 0) return;
    const int dpi = px::windowDpi(window_);
    const int workW = std::max(160, workRight_ - workLeft_);
    POINT pt{workLeft_ + (workW - toastW_) / 2, bodyBottom_ - toastH_ - px::dpiScale(18, dpi)};
    ClientToScreen(window_, &pt);
    SetWindowPos(toast_, nullptr, pt.x, pt.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// 主窗口客户区交互元素命中测试（返回控件命令 ID，未命中返回 0）
int Application::hitTestMainId(int x, int y) const {
    if (ptIn(fabRect_, x, y)) return ID_NEW;
    if (ptIn(navEditRect_, x, y)) return ID_NAV_EDIT;
    if (ptIn(navSettingsRect_, x, y)) return ID_NAV_SETTINGS;

    if (viewSegItemRects_.size() == 3) {
        if (ptIn(viewSegItemRects_[0], x, y)) return ID_VIEW_EDITOR;
        if (ptIn(viewSegItemRects_[1], x, y)) return ID_VIEW_SPLIT;
        if (ptIn(viewSegItemRects_[2], x, y)) return ID_VIEW_PREVIEW;
    }

    for (const auto& item : hitItems_) {
        if (pageAnimActive_ && (item.group == 1 || item.group == 4)) continue;
        if (ptIn(item.rect, x, y)) return static_cast<int>(item.id);
    }
    return 0;
}

RECT Application::rectForMainId(int id) const {
    if (id == 0) return RECT{0, 0, 0, 0};
    if (id == static_cast<int>(ID_NEW)) return fabRect_;
    if (id == static_cast<int>(ID_NAV_EDIT)) return navEditRect_;
    if (id == static_cast<int>(ID_NAV_SETTINGS)) return navSettingsRect_;
    if (id == static_cast<int>(ID_VIEW_EDITOR) || id == static_cast<int>(ID_VIEW_SPLIT) ||
        id == static_cast<int>(ID_VIEW_PREVIEW)) {
        return railViewCardRect_;
    }
    for (const auto& item : hitItems_) {
        if (static_cast<int>(item.id) == id) return item.rect;
    }
    return RECT{0, 0, 0, 0};
}

void Application::invalidateMainItem(int id) {
    if (!window_ || id == 0) return;
    RECT r = rectForMainId(id);
    if (r.right > r.left && r.bottom > r.top) {
        InflateRect(&r, 4, 4);
        InvalidateRect(window_, &r, FALSE);
    }
}

void Application::invalidateSplitHandle() {
    if (!window_) return;
    if (splitHandleRect_.right > splitHandleRect_.left) {
        RECT r = splitHandleRect_;
        InflateRect(&r, 2, 2);
        InvalidateRect(window_, &r, FALSE);
    }
}

// ---------------------------------------------------------------------------
// 主界面各区域自绘（背景、侧边浮动岛、顶栏多标签条、格式工具栏、工作区卡片）
// ---------------------------------------------------------------------------

// 主窗口绘制总入口：按脏矩形分块绘制侧栏、顶栏、页面转场动画或工作区卡片
void Application::paintMain(HDC dc, const RECT& client, const RECT& dirty) {
    const int dpi = px::windowDpi(window_);
    if (acrylicBackdrop_) {
        px::clearTransparent(dc, dirty);
    } else {
        px::fillSolid(dc, dirty, palette_.canvasBg);
    }

    if (rectsIntersect(dirty, railRect_)) {
        paintRail(dc, dpi);
    }
    if (rectsIntersect(dirty, topBarRect_)) {
        paintTopBar(dc, dpi);
    }
    if (pageAnimActive_) {
        if (pageSnapClientW_ == client.right && pageSnapClientH_ == client.bottom) {
            if (rectsIntersect(dirty, pageSnapRect_)) {
                paintPageTransition(dc, client, dirty);
            }
            return;
        }
        stopPageAnimation(true, true);
    }
    if (!settingsPageVisible_) {
        if (formatBarRect_.right > formatBarRect_.left && rectsIntersect(dirty, formatBarRect_)) {
            paintFormatBar(dc, dpi);
        }
        RECT ws{workLeft_ - 2, cardsTop_ - 2, workRight_ + 2, bodyBottom_ + 3};
        if (rectsIntersect(dirty, ws)) {
            paintWorkspaceCards(dc, dpi, dirty);
        }
    }
}

// 绘制左侧三组垂直居中的浮动卡片（文件操作 / 视图模式滑块 / 编辑与设置导航）
void Application::paintRail(HDC dc, int dpi) {
    if (railFileCardRect_.right <= railFileCardRect_.left) return;

    // 3 separate vertically-centered floating sidebar island groups with unified Apple concentricity:
    // 12dp outer card - 4dp uniform pad = 8dp inner items (matches all 8dp buttons across the app)
    const float islandR = px::dpiScaleF(apple::kRailIslandRadiusDp, dpi);
    const int islandPad = px::dpiScale(apple::kRailIslandPadDp, dpi);
    const float innerR = apple::concentricRadius(islandR, static_cast<float>(islandPad),
        px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));

    const COLORREF islandBg = palette_.dark ? palette_.toolbarBg : palette_.cardBg;
    const COLORREF islandRim = palette_.dark
        ? blendColor(palette_.outlineVariant, palette_.onSurface, 0.16f)
        : palette_.outlineVariant;

    const auto drawRailTile = [&](const RECT& itemRect, px::Icon icon, std::wstring_view label,
                                  COLORREF fg, float iconStroke, int targetIconDp) {
        const int itemH = static_cast<int>(itemRect.bottom - itemRect.top);
        const int cx = (itemRect.left + itemRect.right) / 2;
        if (compactRailHeight_ || label.empty()) {
            const int iconSz = std::min(px::dpiScale(targetIconDp, dpi),
                std::max(px::dpiScale(11, dpi), itemH - px::dpiScale(10, dpi)));
            const int ix0 = cx - iconSz / 2;
            const int iy0 = itemRect.top + (itemH - iconSz) / 2;
            px::drawIcon(dc, RECT{ix0, iy0, ix0 + iconSz, iy0 + iconSz}, icon, fg, iconStroke);
            return;
        }
        const int iconSz = std::min(px::dpiScale(targetIconDp, dpi),
            std::max(px::dpiScale(12, dpi), itemH - px::dpiScale(20, dpi)));
        const int labelH = px::dpiScale(14, dpi);
        const int gap = px::dpiScale(2, dpi);
        const int contentH = iconSz + gap + labelH;
        const int startY = itemRect.top + std::max(px::dpiScale(2, dpi), (itemH - contentH) / 2);
        const int ix0 = cx - iconSz / 2;
        px::drawIcon(dc, RECT{ix0, startY, ix0 + iconSz, startY + iconSz}, icon, fg, iconStroke);
        RECT lr{itemRect.left, startY + iconSz + gap, itemRect.right,
            std::min(static_cast<int>(itemRect.bottom), startY + contentH + px::dpiScale(2, dpi))};
        px::drawText(dc, lr, label, fg, uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    };

    // --- Group 1 Floating Card: File Actions (新建 / 打开 / 保存 / 另存为) ---
    px::drawFloatingSurface(dc, railFileCardRect_, islandR, islandBg, islandRim, palette_.dark, dpi);

    {
        const bool hov = hoveredId_ == static_cast<int>(ID_NEW);
        const bool pre = pressedId_ == static_cast<int>(ID_NEW);
        const float stateAlpha = pre ? 0.14f : (hov ? 0.08f : 0.0f);
        const COLORREF bg = stateAlpha > 0.0f
            ? blendColor(palette_.primaryContainer, palette_.onPrimaryContainer, stateAlpha)
            : palette_.primaryContainer;
        px::fillRoundRect(dc, fabRect_, innerR, bg);
        drawRailTile(fabRect_, px::Icon::Plus, tr(L"\u65B0\u5EFA", L"New"), palette_.onPrimaryContainer,
            2.0f, compactRail_ ? 16 : 18);
    }

    for (const auto& item : hitItems_) {
        if (item.group != 0) continue;
        const bool hov = hoveredId_ == static_cast<int>(item.id);
        const bool pre = pressedId_ == static_cast<int>(item.id);

        const COLORREF fg = (hov || pre) ? palette_.onSurface : palette_.onSurfaceVariant;
        if (hov || pre) {
            px::fillRoundRect(dc, item.rect, innerR,
                blendColor(islandBg, palette_.onSurface, pre ? 0.12f : 0.065f));
        }
        drawRailTile(item.rect, item.icon, item.label, fg, 1.8f, compactRail_ ? 15 : 16);
    }

    // --- Group 2 Floating Card: View Mode Switcher (源码 / 双栏 / 预览) ---
    if (railViewCardRect_.bottom > railViewCardRect_.top && viewSegItemRects_.size() == 3) {
        px::drawFloatingSurface(dc, railViewCardRect_, islandR, islandBg, islandRim, palette_.dark, dpi);

        const float vp = std::clamp(static_cast<float>(viewAnimPos_), 0.0f, 2.0f);
        const UINT viewIds[3] = {ID_VIEW_EDITOR, ID_VIEW_SPLIT, ID_VIEW_PREVIEW};
        const px::Icon viewIcons[3] = {px::Icon::ViewEditor, px::Icon::ViewSplit, px::Icon::ViewPreview};
        const std::wstring_view viewLabels[3] = {
            tr(L"\u6E90\u7801", L"Code"),
            tr(L"\u53CC\u680F", L"Split"),
            tr(L"\u9884\u89C8", L"Preview"),
        };

        for (int i = 0; i < 3; ++i) {
            const float activeWeight = std::clamp(1.0f - std::abs(vp - static_cast<float>(i)), 0.0f, 1.0f);
            const float inactiveFactor = 1.0f - activeWeight;
            const bool hovered = hoveredId_ == static_cast<int>(viewIds[i]);
            const bool pressed = pressedId_ == static_cast<int>(viewIds[i]);
            if ((hovered || pressed) && inactiveFactor > 0.02f) {
                const float a = (pressed ? 0.12f : 0.065f) * inactiveFactor;
                px::fillRoundRect(dc, viewSegItemRects_[i], innerR, blendColor(islandBg, palette_.onSurface, a));
            }
        }

        // Smoothly animated sliding concentric active highlight across 源码 (0.0) / 双栏 (1.0) / 预览 (2.0)
        const int segH = static_cast<int>(viewSegItemRects_[0].bottom - viewSegItemRects_[0].top);
        const int stepY = static_cast<int>(viewSegItemRects_[1].top - viewSegItemRects_[0].top);
        const int thumbTop = std::clamp(
            static_cast<int>(viewSegItemRects_[0].top) + static_cast<int>(std::lround(stepY * static_cast<double>(vp))),
            static_cast<int>(viewSegItemRects_[0].top),
            static_cast<int>(viewSegItemRects_[2].top));
        const RECT thumbRect{viewSegItemRects_[0].left, thumbTop, viewSegItemRects_[0].right, thumbTop + segH};

        const UINT activeViewId = settings_.viewMode == ViewMode::Editor ? ID_VIEW_EDITOR
            : (settings_.viewMode == ViewMode::Split ? ID_VIEW_SPLIT : ID_VIEW_PREVIEW);
        const bool activeHov = !viewAnimActive_ && hoveredId_ == static_cast<int>(activeViewId);
        const bool activePre = !viewAnimActive_ && pressedId_ == static_cast<int>(activeViewId);

        const float navT = std::clamp(static_cast<float>(navAnimPos_), 0.0f, 1.0f);
        const COLORREF settingsDimThumb = blendColor(islandBg, palette_.secondaryContainer, palette_.dark ? 0.45f : 0.55f);
        COLORREF thumbFill = blendColor(palette_.secondaryContainer, settingsDimThumb, navT);
        if (activePre) thumbFill = blendColor(thumbFill, palette_.onSecondaryContainer, 0.12f);
        else if (activeHov) thumbFill = blendColor(thumbFill, palette_.onSecondaryContainer, 0.06f);
        px::fillRoundRect(dc, thumbRect, innerR, thumbFill);

        const COLORREF settingsDimFg = blendColor(palette_.onSurfaceVariant, palette_.onSecondaryContainer, 0.65f);
        const COLORREF activeFg = blendColor(palette_.onSecondaryContainer, settingsDimFg, navT);
        for (int i = 0; i < 3; ++i) {
            const float activeWeight = std::clamp(1.0f - std::abs(vp - static_cast<float>(i)), 0.0f, 1.0f);
            const bool hovered = hoveredId_ == static_cast<int>(viewIds[i]);
            const COLORREF inactiveFg = hovered ? palette_.onSurface : palette_.onSurfaceVariant;
            const COLORREF fg = blendColor(inactiveFg, activeFg, activeWeight);
            drawRailTile(viewSegItemRects_[i], viewIcons[i], viewLabels[i], fg,
                1.75f + 0.25f * activeWeight, compactRail_ ? 16 : 17);
        }
    }

    // --- Group 3 Floating Card: Navigation Pages (编辑 / 设置) ---
    px::drawFloatingSurface(dc, railNavCardRect_, islandR, islandBg, islandRim, palette_.dark, dpi);

    const float t = std::clamp(static_cast<float>(navAnimPos_), 0.0f, 1.0f);
    const float editWeight = 1.0f - t;
    const float settingsWeight = t;

    const auto drawHoverLayer = [&](const RECT& itemRect, UINT id, float activeWeight) {
        const bool hovered = hoveredId_ == static_cast<int>(id);
        const bool pressed = pressedId_ == static_cast<int>(id);
        const float inactiveFactor = 1.0f - activeWeight;
        if ((hovered || pressed) && inactiveFactor > 0.02f) {
            const float a = (pressed ? 0.12f : 0.065f) * inactiveFactor;
            px::fillRoundRect(dc, itemRect, innerR, blendColor(islandBg, palette_.onSurface, a));
        }
    };
    drawHoverLayer(navEditRect_, ID_NAV_EDIT, editWeight);
    drawHoverLayer(navSettingsRect_, ID_NAV_SETTINGS, settingsWeight);

    const int navH = static_cast<int>(navEditRect_.bottom - navEditRect_.top);
    const int travel = static_cast<int>(navSettingsRect_.top - navEditRect_.top);
    const int indTop = std::clamp(
        static_cast<int>(navEditRect_.top) + static_cast<int>(std::lround(travel * static_cast<double>(t))),
        static_cast<int>(navEditRect_.top),
        static_cast<int>(navSettingsRect_.top));
    const RECT indRect{navEditRect_.left, indTop, navEditRect_.right, indTop + navH};
    const UINT activeId = settingsPageVisible_ ? ID_NAV_SETTINGS : ID_NAV_EDIT;
    const bool activeHov = !navAnimActive_ && hoveredId_ == static_cast<int>(activeId);
    const bool activePre = !navAnimActive_ && pressedId_ == static_cast<int>(activeId);
    COLORREF indFill = palette_.secondaryContainer;
    if (activePre) indFill = blendColor(indFill, palette_.onSecondaryContainer, 0.12f);
    else if (activeHov) indFill = blendColor(indFill, palette_.onSecondaryContainer, 0.06f);
    px::fillRoundRect(dc, indRect, innerR, indFill);

    const auto drawNavContent = [&](const RECT& itemRect, UINT id, float activeWeight, px::Icon icon, std::wstring_view label) {
        const bool hovered = hoveredId_ == static_cast<int>(id);
        const COLORREF inactiveFg = hovered ? palette_.onSurface : palette_.onSurfaceVariant;
        const COLORREF fg = blendColor(inactiveFg, palette_.onSecondaryContainer, activeWeight);
        drawRailTile(itemRect, icon, label, fg, 1.75f + 0.25f * activeWeight, compactRail_ ? 17 : 18);
    };

    drawNavContent(navEditRect_, ID_NAV_EDIT, editWeight, px::Icon::Edit, tr(L"\u7F16\u8F91", L"Edit"));
    drawNavContent(navSettingsRect_, ID_NAV_SETTINGS, settingsWeight, px::Icon::Settings, tr(L"\u8BBE\u7F6E", L"Settings"));
}

// 绘制单个标签页（亚克力玻璃态/实色态背景、文档图标、截断文件名、未保存圆点与关闭按钮）
void Application::paintSingleTab(HDC dc, int index, const RECT& rect, const RECT& closeRect,
    bool isActive, bool isDragged, int dpi) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return;
    const TabState& tab = tabs_[static_cast<size_t>(index)];
    const int w = static_cast<int>(rect.right - rect.left);
    const int h = static_cast<int>(rect.bottom - rect.top);
    if (w <= 4 || h <= 4) return;

    const float tabHDp = static_cast<float>(h) * 96.0f / static_cast<float>(std::max(96, dpi));
    const float tabR = px::dpiScaleF(tabHDp <= 31.0f ? apple::kButtonCompactRadiusDp : apple::kButtonRadiusDp, dpi);

    const bool tabHovered = !draggingTab_ && hoveredTabHit_.tabIndex == index &&
        (hoveredTabHit_.part == TabHitPart::TabBody || hoveredTabHit_.part == TabHitPart::TabClose);
    const bool tabPressed = pressedTabHit_.tabIndex == index && pressedTabHit_.part == TabHitPart::TabBody;
    const bool closeHovered = !draggingTab_ && hoveredTabHit_.tabIndex == index &&
        hoveredTabHit_.part == TabHitPart::TabClose;
    const bool closePressed = pressedTabHit_.tabIndex == index && pressedTabHit_.part == TabHitPart::TabClose;

    const COLORREF activeBg = palette_.dark ? palette_.toolbarBg : palette_.cardBg;
    if (acrylicBackdrop_) {
        if (isActive) {
            const COLORREF glassFill = palette_.dark ? RGB(48, 52, 58) : RGB(255, 255, 255);
            const BYTE glassAlpha = isDragged
                ? static_cast<BYTE>(palette_.dark ? 210 : 204)
                : static_cast<BYTE>(palette_.dark ? 152 : 158);
            const COLORREF glassRim = isDragged
                ? palette_.primary
                : (palette_.dark ? RGB(255, 255, 255) : RGB(0, 0, 0));
            const BYTE rimAlpha = isDragged
                ? static_cast<BYTE>(220)
                : static_cast<BYTE>(palette_.dark ? 38 : 30);
            px::fillStrokeRoundRectAlpha(dc, rect, tabR, glassFill, glassAlpha, glassRim, rimAlpha, 1.0f);
        } else if (tabPressed) {
            px::fillRoundRectAlpha(dc, rect, tabR, palette_.onSurface, palette_.dark ? 30 : 24);
        } else if (tabHovered) {
            px::fillRoundRectAlpha(dc, rect, tabR, palette_.onSurface, palette_.dark ? 18 : 14);
        }
    } else {
        if (isActive) {
            const COLORREF rim = isDragged
                ? palette_.primary
                : (palette_.dark
                    ? blendColor(palette_.outlineVariant, palette_.onSurface, 0.18f)
                    : palette_.outlineVariant);
            px::fillStrokeRoundRect(dc, rect, tabR, activeBg, rim, 1.0f);
        } else if (tabPressed) {
            px::fillRoundRect(dc, rect, tabR, blendColor(palette_.canvasBg, palette_.onSurface, 0.11f));
        } else if (tabHovered) {
            px::fillRoundRect(dc, rect, tabR, blendColor(palette_.canvasBg, palette_.onSurface, 0.065f));
        }
    }

    const COLORREF inactiveFg = acrylicBackdrop_
        ? blendColor(palette_.onSurfaceVariant, palette_.onSurface, 0.32f)
        : palette_.onSurfaceVariant;
    const int cy = (rect.top + rect.bottom) / 2;
    const int leftPad = px::dpiScale(10, dpi);
    const int iconSz = px::dpiScale(14, dpi);
    int textLeft = rect.left + leftPad;
    if (w >= px::dpiScale(72, dpi)) {
        RECT docIr{rect.left + leftPad, cy - iconSz / 2,
            rect.left + leftPad + iconSz, cy - iconSz / 2 + iconSz};
        const COLORREF iconCol = isActive
            ? palette_.primary
            : (tabHovered ? palette_.onSurface : inactiveFg);
        px::drawIcon(dc, docIr, px::Icon::Document, iconCol, 1.75f);
        textLeft = docIr.right + px::dpiScale(6, dpi);
    }

    const bool hasCloseSlot = (closeRect.right > closeRect.left);
    const int textRight = hasCloseSlot
        ? static_cast<int>(closeRect.left) - px::dpiScale(4, dpi)
        : static_cast<int>(rect.right) - px::dpiScale(8, dpi);

    if (textRight > textLeft) {
        const std::wstring& label = tab.cachedLabel.empty() ? tabDisplayName(index) : tab.cachedLabel;
        const COLORREF textCol = isActive
            ? palette_.onSurface
            : (tabHovered ? palette_.onSurface : inactiveFg);
        RECT nameRect{textLeft, rect.top, textRight, rect.bottom};
        px::drawText(dc, nameRect, label, textCol, isActive ? uiSmallBoldFont_ : uiSmallFont_,
            DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    if (hasCloseSlot) {
        const bool showDirtyDot = tab.dirty && !closeHovered && !closePressed;
        const bool showCloseBtn = closeHovered || closePressed || (!tab.dirty && (isActive || tabHovered));
        const int ccx = (closeRect.left + closeRect.right) / 2;
        const int ccy = (closeRect.top + closeRect.bottom) / 2;

        if (showDirtyDot) {
            const float dotR = px::dpiScaleF(3.6f, dpi);
            px::fillCircle(dc, static_cast<float>(ccx), static_cast<float>(ccy), dotR, palette_.primary);
        } else if (showCloseBtn) {
            if (closeHovered || closePressed) {
                const float closeR = px::dpiScaleF(apple::kChipRadiusDp, dpi);
                if (acrylicBackdrop_) {
                    px::fillRoundRectAlpha(dc, closeRect, closeR, palette_.onSurface, closePressed ? 42 : 24);
                } else {
                    const COLORREF baseBg = isActive ? activeBg : palette_.canvasBg;
                    px::fillRoundRect(dc, closeRect, closeR,
                        blendColor(baseBg, palette_.onSurface, closePressed ? 0.16f : 0.09f));
                }
            }
            const int xSz = px::dpiScale(11, dpi);
            RECT xRect{ccx - xSz / 2, ccy - xSz / 2, ccx - xSz / 2 + xSz, ccy - xSz / 2 + xSz};
            const COLORREF xCol = (closeHovered || closePressed)
                ? palette_.onSurface
                : inactiveFg;
            px::drawIcon(dc, xRect, px::Icon::Close, xCol, 1.85f);
        }
    }
}

// 绘制顶部应用栏：标签左右滚动按钮、裁剪视口内的多标签条（含拖拽浮层）、新建按钮与窗口控制按钮
void Application::paintTopBar(HDC dc, int dpi) {
    const float barHDp = (tabBarBounds_.bottom > tabBarBounds_.top)
        ? static_cast<float>(tabBarBounds_.bottom - tabBarBounds_.top) * 96.0f / static_cast<float>(std::max(96, dpi))
        : 34.0f;
    const float btnR = px::dpiScaleF(barHDp <= 31.0f ? apple::kButtonCompactRadiusDp : apple::kButtonRadiusDp, dpi);

    auto drawTabControlBtn = [&](const RECT& r, TabHitPart part, px::Icon icon, bool enabled) {
        if (r.right <= r.left || r.bottom <= r.top) return;
        const bool hov = enabled && hoveredTabHit_.part == part;
        const bool pre = enabled && pressedTabHit_.part == part;
        if (hov || pre) {
            if (acrylicBackdrop_) {
                px::fillRoundRectAlpha(dc, r, btnR, palette_.onSurface, pre ? 36 : 20);
            } else {
                px::fillRoundRect(dc, r, btnR,
                    blendColor(palette_.canvasBg, palette_.onSurface, pre ? 0.14f : 0.08f));
            }
        }
        const COLORREF fg = acrylicBackdrop_
            ? ((hov || pre) ? palette_.onSurface : blendColor(palette_.onSurfaceVariant, palette_.onSurface, 0.30f))
            : (enabled
                ? ((hov || pre) ? palette_.onSurface : palette_.onSurfaceVariant)
                : blendColor(palette_.canvasBg, palette_.onSurfaceVariant, 0.35f));
        const BYTE iconAlpha = (acrylicBackdrop_ && !enabled) ? static_cast<BYTE>(95) : static_cast<BYTE>(255);
        const int isz = px::dpiScale(15, dpi);
        const int cx = (r.left + r.right) / 2;
        const int cy = (r.top + r.bottom) / 2;
        px::drawIcon(dc, RECT{cx - isz / 2, cy - isz / 2, cx - isz / 2 + isz, cy - isz / 2 + isz},
            icon, fg, 1.85f, iconAlpha);
    };

    // 1. Overflow Left Scroll Button (<)
    if (tabBarLayout_.scrollLeftRect.right > tabBarLayout_.scrollLeftRect.left) {
        drawTabControlBtn(tabBarLayout_.scrollLeftRect, TabHitPart::ScrollLeftButton,
            px::Icon::ChevronLeft, tabBarLayout_.scrollX > 0);
    }

    // 2. Clipped Multi-Tab Viewport (clips BOTH GDI text/fills and GDI+ icons/rounded rects)
    const RECT& vp = tabBarLayout_.viewportRect;
    if (vp.right > vp.left && vp.bottom > vp.top && !tabBarLayout_.tabs.empty()) {
        const RECT clipRc{vp.left, vp.top - px::dpiScale(2, dpi), vp.right, vp.bottom + px::dpiScale(2, dpi)};
        px::ScopedClip tabViewportClip(dc, clipRc);

        const int tabCount = static_cast<int>(tabBarLayout_.tabs.size());
        const int draggedIdx = (draggingTab_ && dragTabIndex_ >= 0 && dragTabIndex_ < tabCount) ? dragTabIndex_ : -1;

        // Subtle vertical dividers between adjacent inactive, non-hovered tabs
        const int sepInsetY = px::dpiScale(8, dpi);
        const COLORREF sepCol = blendColor(palette_.canvasBg, palette_.outlineVariant, 0.72f);
        for (int i = 0; i + 1 < tabCount; ++i) {
            const bool leftSpecial = (i == activeTab_) || (i == draggedIdx) ||
                (!draggingTab_ && hoveredTabHit_.tabIndex == i);
            const bool rightSpecial = (i + 1 == activeTab_) || (i + 1 == draggedIdx) ||
                (!draggingTab_ && hoveredTabHit_.tabIndex == i + 1);
            if (leftSpecial || rightSpecial) continue;
            const RECT& leftR = tabBarLayout_.tabs[static_cast<size_t>(i)].rect;
            const RECT& rightR = tabBarLayout_.tabs[static_cast<size_t>(i + 1)].rect;
            const int sepX = (leftR.right + rightR.left) / 2;
            if (sepX >= vp.left && sepX < vp.right) {
                const RECT sepRc{sepX, vp.top + sepInsetY, sepX + 1, vp.bottom - sepInsetY};
                if (acrylicBackdrop_) {
                    px::fillSolidAlpha(dc, sepRc, palette_.onSurface, palette_.dark ? 42 : 38);
                } else {
                    px::fillSolid(dc, sepRc, sepCol);
                }
            }
        }

        // Draw all non-dragged tabs
        for (int i = 0; i < tabCount; ++i) {
            if (i == draggedIdx) continue;
            const auto& slot = tabBarLayout_.tabs[static_cast<size_t>(i)];
            if (slot.rect.right <= vp.left || slot.rect.left >= vp.right) continue;
            paintSingleTab(dc, i, slot.rect, slot.closeRect, i == activeTab_, false, dpi);
        }

        // Draw the actively dragged tab floating on top at its clamped cursor-tracked X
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
            paintSingleTab(dc, draggedIdx, dragRect, dragClose, true, true, dpi);
        }
    }

    // 3. Overflow Right Scroll Button (>) and New Tab Button (+)
    if (tabBarLayout_.scrollRightRect.right > tabBarLayout_.scrollRightRect.left) {
        drawTabControlBtn(tabBarLayout_.scrollRightRect, TabHitPart::ScrollRightButton,
            px::Icon::ChevronRight, tabBarLayout_.scrollX < tabBarLayout_.maxScrollX);
    }
    if (tabBarLayout_.newBtnRect.right > tabBarLayout_.newBtnRect.left) {
        drawTabControlBtn(tabBarLayout_.newBtnRect, TabHitPart::NewTabButton, px::Icon::Plus, true);
    }

    // 4. Custom Window Controls
    for (const auto& item : hitItems_) {
        if (item.group != 2) continue;
        const bool hov = hoveredId_ == static_cast<int>(item.id);
        const bool pre = pressedId_ == static_cast<int>(item.id);
        const float cx = (item.rect.left + item.rect.right) * 0.5f;
        const float wcy = (item.rect.top + item.rect.bottom) * 0.5f;
        const float btnHDp = static_cast<float>(item.rect.bottom - item.rect.top) * 96.0f / static_cast<float>(std::max(96, dpi));
        const float winBtnR = px::dpiScaleF(btnHDp <= 31.0f ? apple::kButtonCompactRadiusDp : apple::kButtonRadiusDp, dpi);
        COLORREF fg = acrylicBackdrop_
            ? blendColor(palette_.onSurfaceVariant, palette_.onSurface, 0.35f)
            : palette_.onSurfaceVariant;
        if (item.id == ID_WIN_CLOSE && (hov || pre)) {
            const COLORREF bg = pre ? palette_.error : palette_.errorContainer;
            fg = pre ? palette_.onError : palette_.onErrorContainer;
            px::fillRoundRect(dc, item.rect, winBtnR, bg);
        } else if (hov || pre) {
            if (acrylicBackdrop_) {
                px::fillRoundRectAlpha(dc, item.rect, winBtnR, palette_.onSurface, pre ? 38 : 22);
            } else {
                px::fillRoundRect(dc, item.rect, winBtnR,
                    blendColor(palette_.canvasBg, palette_.onSurface, pre ? 0.15f : 0.09f));
            }
            fg = palette_.onSurface;
        }
        const int wiSz = px::dpiScale(16, dpi);
        RECT wir{static_cast<int>(cx) - wiSz / 2, static_cast<int>(wcy) - wiSz / 2,
            static_cast<int>(cx) + wiSz / 2, static_cast<int>(wcy) + wiSz / 2};
        px::drawIcon(dc, wir, item.icon, fg, 1.75f);
    }
}

// 绘制 Markdown 快捷格式工具栏及右侧字号步进器
void Application::paintFormatBar(HDC dc, int dpi) {
    if (formatBarRect_.right <= formatBarRect_.left) return;

    // Classic macOS toolbar (10dp) + uniform 4dp inset -> concentric 6dp inner buttons
    const float barR = px::dpiScaleF(apple::kToolbarRadiusDp, dpi);
    const int fbPad = px::dpiScale(apple::kFormatBarPadDp, dpi);
    const float btnR = apple::concentricRadius(barR, static_cast<float>(fbPad),
        px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));
    if (acrylicBackdrop_) {
        const COLORREF glassFill = palette_.dark ? RGB(42, 45, 50) : RGB(255, 255, 255);
        const BYTE glassAlpha = palette_.dark ? static_cast<BYTE>(132) : static_cast<BYTE>(126);
        const COLORREF glassRim = palette_.dark ? RGB(255, 255, 255) : RGB(0, 0, 0);
        const BYTE rimAlpha = palette_.dark ? static_cast<BYTE>(30) : static_cast<BYTE>(28);
        px::fillStrokeRoundRectAlpha(dc, formatBarRect_, barR, glassFill, glassAlpha, glassRim, rimAlpha, 1.0f);
    } else {
        px::fillStrokeRoundRect(dc, formatBarRect_, barR, palette_.toolbarBg, palette_.outlineVariant, 1.0f);
    }

    const COLORREF idleFg = acrylicBackdrop_
        ? blendColor(palette_.onSurfaceVariant, palette_.onSurface, 0.30f)
        : palette_.onSurfaceVariant;

    // Draw group dividers & concentric format buttons
    RECT minusRect{}, plusRect{};
    int prevRight = 0;
    for (const auto& item : hitItems_) {
        if (item.group != 1 && item.group != 4) continue;
        const bool hov = hoveredId_ == static_cast<int>(item.id);
        const bool pre = pressedId_ == static_cast<int>(item.id);

        if (item.group == 1) {
            if (prevRight > 0 && (item.rect.left - prevRight) >= px::dpiScale(10, dpi)) {
                const int sepX = (prevRight + item.rect.left) / 2;
                const int sepPad = fbPad + px::dpiScale(4, dpi);
                const RECT sepRc{sepX, formatBarRect_.top + sepPad, sepX + 1, formatBarRect_.bottom - sepPad};
                if (acrylicBackdrop_) {
                    px::fillSolidAlpha(dc, sepRc, palette_.onSurface, palette_.dark ? 44 : 38);
                } else {
                    px::fillSolid(dc, sepRc, palette_.outlineVariant);
                }
            }
            prevRight = item.rect.right;

            if (pre) {
                if (acrylicBackdrop_) {
                    px::fillRoundRectAlpha(dc, item.rect, btnR, palette_.secondaryContainer, 225);
                } else {
                    px::fillRoundRect(dc, item.rect, btnR, palette_.secondaryContainer);
                }
            } else if (hov) {
                if (acrylicBackdrop_) {
                    px::fillRoundRectAlpha(dc, item.rect, btnR, palette_.onSurface, palette_.dark ? 28 : 20);
                } else {
                    px::fillRoundRect(dc, item.rect, btnR, blendColor(palette_.toolbarBg, palette_.onSurface, 0.09f));
                }
            }
            const COLORREF fg = pre ? palette_.onSecondaryContainer : (hov ? palette_.onSurface : idleFg);
            if (item.icon != px::Icon::None) {
                const int isz = px::dpiScale(16, dpi);
                const int cx = (item.rect.left + item.rect.right) / 2;
                const int cy = (item.rect.top + item.rect.bottom) / 2;
                px::drawIcon(dc, RECT{cx - isz / 2, cy - isz / 2, cx + isz / 2, cy + isz / 2}, item.icon, fg, 1.85f);
            } else {
                px::drawText(dc, item.rect, item.label, fg, uiSmallBoldFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
            }
        } else if (item.group == 4) {
            if (item.id == ID_FONT_DEC) minusRect = item.rect;
            if (item.id == ID_FONT_INC) plusRect = item.rect;
            const float cx = (item.rect.left + item.rect.right) * 0.5f;
            const float cy = (item.rect.top + item.rect.bottom) * 0.5f;
            if (hov || pre) {
                if (acrylicBackdrop_) {
                    px::fillRoundRectAlpha(dc, item.rect, btnR, palette_.onSurface, pre ? 36 : 20);
                } else {
                    px::fillRoundRect(dc, item.rect, btnR,
                        blendColor(palette_.toolbarBg, palette_.onSurface, pre ? 0.14f : 0.08f));
                }
            }
            const int isz = px::dpiScale(14, dpi);
            px::drawIcon(dc, RECT{static_cast<int>(cx) - isz / 2, static_cast<int>(cy) - isz / 2,
                static_cast<int>(cx) + isz / 2, static_cast<int>(cy) + isz / 2},
                item.icon, idleFg, 1.9f);
        }
    }

    if (minusRect.right > 0 && plusRect.left > minusRect.right) {
        const std::wstring fsLabel = std::to_wstring(settings_.fontSizePt);
        RECT lbl{minusRect.right, formatBarRect_.top, plusRect.left, formatBarRect_.bottom};
        px::drawText(dc, lbl, fsLabel, idleFg, uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    }
}

// 绘制预览/语法编辑圆角卡片外壳（含顶栏徽章、状态元信息）以及双栏中间的拖拽胶囊手柄
void Application::paintWorkspaceCards(HDC dc, int dpi, const RECT& dirty) {
    // Classic macOS pane card (14dp) + uniform 8dp header badge inset -> concentric 6dp badge
    const float cardR = px::dpiScaleF(apple::kWorkspaceCardRadiusDp, dpi);
    const int hdrH = px::dpiScale(kCardHeaderH, dpi);
    const int hdrPad = px::dpiScale(apple::kCardHeaderPadDp, dpi);
    const float badgeR = apple::concentricRadius(cardR, static_cast<float>(hdrPad),
        px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));

    const auto drawCardShell = [&](const RECT& card, std::wstring_view badge, COLORREF badgeBg, COLORREF badgeFg,
                                   std::wstring_view metaText) {
        if (card.right <= card.left || card.bottom <= card.top) return;
        if (!rectsIntersect(dirty, card)) return;
        px::drawCard(dc, card, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);

        RECT headerArea{card.left, card.top, card.right, card.top + hdrH + 2};
        if (rectsIntersect(dirty, headerArea)) {
            const int badgeH = std::max(px::dpiScale(18, dpi), hdrH - hdrPad * 2);
            const int badgeY = card.top + hdrPad;
            const int badgeW = px::measureTextWidth(dc, badge, uiCaptionFont_) + px::dpiScale(16, dpi);
            RECT badgeRect{card.left + hdrPad, badgeY, card.left + hdrPad + badgeW, badgeY + badgeH};
            px::fillRoundRect(dc, badgeRect, badgeR, badgeBg);
            px::drawText(dc, badgeRect, badge, badgeFg, uiCaptionFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER);

            const int rightPad = px::dpiScale(12, dpi);
            if (!metaText.empty() && (card.right - rightPad) - (badgeRect.right + px::dpiScale(10, dpi)) >= px::dpiScale(48, dpi)) {
                RECT metaRect{badgeRect.right + px::dpiScale(10, dpi), card.top,
                    card.right - rightPad, card.top + hdrH};
                px::drawText(dc, metaRect, metaText, palette_.onSurfaceVariant, uiCaptionFont_,
                    DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }

            const COLORREF lineColor = blendColor(palette_.cardBg, palette_.outlineVariant, 0.55f);
            px::fillSolid(dc, RECT{card.left + hdrPad, card.top + hdrH, card.right - hdrPad, card.top + hdrH + 1}, lineColor);
        }
    };

    if (settings_.viewMode != ViewMode::Editor) {
        const std::wstring meta = settings_.syncScroll
            ? tr(L"\u540C\u6B65\u6EDA\u52A8\u5DF2\u5F00\u542F", L"Sync scroll on")
            : tr(L"\u72EC\u7ACB\u6EDA\u52A8", L"Independent scroll");
        drawCardShell(previewCardRect_, tr(L"\u9884\u89C8", L"PREVIEW"),
            palette_.tertiaryContainer, palette_.onTertiaryContainer, meta);
    }

    if (settings_.viewMode != ViewMode::Preview) {
        const std::wstring meta = isEnglishUi()
            ? (std::to_wstring(lineCount_) + (lineCount_ == 1 ? L" line" : L" lines"))
            : (std::to_wstring(lineCount_) + L" \u884C");
        drawCardShell(editorCardRect_, tr(L"\u8BED\u6CD5", L"SYNTAX"),
            palette_.secondaryContainer, palette_.onSecondaryContainer, meta);
    }

    // Draggable Pixel Tablet Split Pill Handle
    if (settings_.viewMode == ViewMode::Split && splitHandleRect_.right > splitHandleRect_.left &&
        rectsIntersect(dirty, splitHandleRect_)) {
        const bool active = draggingSplit_ || splitHovered_;
        const int handleAvailW = static_cast<int>(splitHandleRect_.right - splitHandleRect_.left);
        const int maxPillW = std::max(px::dpiScale(2, dpi), handleAvailW - px::dpiScale(2, dpi));
        const int pillW = std::min(maxPillW, active ? px::dpiScale(5, dpi) : px::dpiScale(3, dpi));
        const int pillH = active ? px::dpiScale(54, dpi) : px::dpiScale(36, dpi);
        const int cx = (splitHandleRect_.left + splitHandleRect_.right) / 2;
        const int cy = (splitHandleRect_.top + splitHandleRect_.bottom) / 2;
        RECT handle{cx - pillW / 2, cy - pillH / 2, cx - pillW / 2 + pillW, cy - pillH / 2 + pillH};
        if (acrylicBackdrop_ && !active) {
            px::fillRoundRectAlpha(dc, handle, pillW * 0.5f, palette_.onSurface, palette_.dark ? 78 : 68);
        } else {
            px::fillRoundRect(dc, handle, pillW * 0.5f, active ? palette_.primary : palette_.outlineVariant);
        }
    }
}

// ---------------------------------------------------------------------------
// Pixel Settings Page (MoyingPixelSettings)
// ---------------------------------------------------------------------------

// 计算设置页根页及各子页（配色 / 字体 / 快捷键）卡片、控件与悬浮滚动条布局，并更新命中表
void Application::layoutSettings(const RECT& client) {
    const int dpi = px::windowDpi(settingsPage_ ? settingsPage_ : window_);
    const int W = client.right;
    const int H = client.bottom;
    const int wDp = MulDiv(W, 96, dpi);
    const int cardGap = panelGapPx(dpi);
    const int scrollbarReserve = px::dpiScale(14, dpi);
    const int availW = std::max(px::dpiScale(280, dpi), W - scrollbarReserve);
    const int colW = std::min(px::dpiScale(760, dpi), availW);
    const int colL = std::max(0, (W - colW) / 2);
    const int colR = colL + colW;
    const int cardPad = px::dpiScale(wDp < 540 ? 14 : 20, dpi);
    const int rowH = px::dpiScale(50, dpi);
    const int rowInset = px::dpiScale(apple::kSettingsRowInsetDp, dpi);

    settingsCard1Rect_ = RECT{0, 0, 0, 0};
    settingsCard2Rect_ = RECT{0, 0, 0, 0};
    settingsCard3Rect_ = RECT{0, 0, 0, 0};
    settingsThemeSegRect_ = RECT{0, 0, 0, 0};
    settingsThemeSegItems_.clear();
    settingsPaletteEntryRowRect_ = RECT{0, 0, 0, 0};
    settingsLangSegRect_ = RECT{0, 0, 0, 0};
    settingsLangSegItems_.clear();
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

    int y = -settingsScrollY_;

    if (settingsSubPage_ == SettingsSubPage::Root) {
        y += px::dpiScale(38, dpi) + cardGap; // Page headline ("设置" / "Settings") + unified panel gap

        // Card 1: Theme, Language, Color, Font & Font Size
        const int card1Top = y;
        const int rowGap = px::dpiScale(2, dpi);
        const int segW = std::min(px::dpiScale(236, dpi), std::max(px::dpiScale(164, dpi), colW - px::dpiScale(120, dpi)));
        const int segH = px::dpiScale(34, dpi);

        // Row 1: Theme Mode (主题)
        const int row1Y = card1Top + rowInset;
        settingsThemeSegRect_ = RECT{colR - cardPad - segW, row1Y + (rowH - segH) / 2,
            colR - cardPad, row1Y + (rowH - segH) / 2 + segH};
        settingsThemeSegItems_ = px::computeSegmentRects(settingsThemeSegRect_, 3);

        // Row 2: Language (语言 — 跟随系统 / 中文 / 英文)
        const int row2Y = row1Y + rowH + rowGap;
        settingsLangSegRect_ = RECT{colR - cardPad - segW, row2Y + (rowH - segH) / 2,
            colR - cardPad, row2Y + (rowH - segH) / 2 + segH};
        settingsLangSegItems_ = px::computeSegmentRects(settingsLangSegRect_, 3);

        // Row 3: Color (配色 — navigation entry into Palette sub-page)
        const int row3Y = row2Y + rowH + rowGap;
        settingsPaletteEntryRowRect_ = RECT{colL + rowInset, row3Y, colR - rowInset, row3Y + rowH};

        // Row 4: Font (字体 — navigation entry into Fonts sub-page)
        const int row4Y = row3Y + rowH + rowGap;
        settingsFontsEntryRowRect_ = RECT{colL + rowInset, row4Y, colR - rowInset, row4Y + rowH};

        // Row 5: Font Size Stepper (字号)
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

        // Card 2: Switches (uniform 8dp inset on all 4 sides -> concentric 8dp hover row inside 16dp card)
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

        const int card2H = (syncRowY - card2Top) + rowH + rowInset;
        settingsCard2Rect_ = RECT{colL, card2Top, colR, card2Top + card2H};
        y = card2Top + card2H + cardGap;

        // Card 3: Hotkeys (single-row navigation entry into Hotkeys sub-page)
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
        settingsContentH_ = (card3Top + settingsScrollY_) + card3H + cardGap;

        if (settingsThemeSegItems_.size() == 3) {
            settingsHits_.push_back({ID_THEME_SYSTEM, settingsThemeSegItems_[0]});
            settingsHits_.push_back({ID_THEME_LIGHT, settingsThemeSegItems_[1]});
            settingsHits_.push_back({ID_THEME_DARK, settingsThemeSegItems_[2]});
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
        settingsHits_.push_back({ID_SETTINGS_OPEN_HOTKEYS, settingsHotkeysEntryRowRect_});
    } else if (settingsSubPage_ == SettingsSubPage::Palette) {
        // Sub-page: Color (配色)
        const int hdrTop = y;
        const int hdrH = px::dpiScale(38, dpi);
        const int backSz = px::dpiScale(32, dpi);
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

        // Preset Gallery Card (responsive 4 / 3 / 2-column continuous-corner swatch tiles)
        const int galleryTop = y;
        const int gridPad = px::dpiScale(wDp < 540 ? 12 : 16, dpi);
        const int tileGap = px::dpiScale(wDp < 540 ? 8 : 12, dpi);
        const int innerW = std::max(px::dpiScale(160, dpi), colW - gridPad * 2);
        const int innerDp = MulDiv(innerW, 96, dpi);
        const int cols = (innerDp >= 460) ? 4 : ((innerDp >= 300) ? 3 : 2);
        const int rows = static_cast<int>((kAccentPresetCount + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols));
        const int tileW = std::max(px::dpiScale(76, dpi), (innerW - (cols - 1) * tileGap) / cols);
        const int tileH = px::dpiScale(104, dpi);
        const int swatchSz = px::dpiScale(46, dpi);
        const int totalGridW = cols * tileW + (cols - 1) * tileGap;
        const int gridStartX = colL + (colW - totalGridW) / 2;

        for (size_t i = 0; i < kAccentPresetCount; ++i) {
            const int rIdx = static_cast<int>(i) / cols;
            const int cIdx = static_cast<int>(i) % cols;
            const int tx = gridStartX + cIdx * (tileW + tileGap);
            const int ty = galleryTop + gridPad + rIdx * (tileH + tileGap);
            settingsSwatchTileRects_[i] = RECT{tx, ty, tx + tileW, ty + tileH};
            const int sx = tx + (tileW - swatchSz) / 2;
            const int sy = ty + px::dpiScale(15, dpi);
            settingsSwatchRects_[i] = RECT{sx, sy, sx + swatchSz, sy + swatchSz};
        }

        const int galleryH = gridPad * 2 + rows * tileH + std::max(0, rows - 1) * tileGap;
        settingsCard3Rect_ = RECT{colL, galleryTop, colR, galleryTop + galleryH};
        y = galleryTop + galleryH + cardGap;

        // Live Material You Tonal Preview Card
        const int previewCardH = px::dpiScale(112, dpi);
        settingsPalettePreviewCardRect_ = RECT{colL, y, colR, y + previewCardH};
        settingsContentH_ = (y + settingsScrollY_) + previewCardH + cardGap;

        if (settingsSubBackRect_.bottom >= 0 && settingsSubBackRect_.top <= H) {
            settingsHits_.push_back({ID_SETTINGS_BACK, settingsSubBackRect_});
        }
        for (size_t i = 0; i < kAccentPresetCount; ++i) {
            if (settingsSwatchTileRects_[i].bottom >= 0 && settingsSwatchTileRects_[i].top <= H) {
                settingsHits_.push_back({static_cast<UINT>(ID_ACCENT_BASE + i), settingsSwatchTileRects_[i]});
            }
        }
    } else if (settingsSubPage_ == SettingsSubPage::Fonts) {
        // Sub-page: Font (字体)
        const auto& catalog = cachedSystemFonts();
        const int hdrTop = y;
        const int hdrH = px::dpiScale(38, dpi);
        const int backSz = px::dpiScale(32, dpi);
        settingsSubBackRect_ = RECT{colL, hdrTop + (hdrH - backSz) / 2,
            colL + backSz, hdrTop + (hdrH - backSz) / 2 + backSz};

        const std::wstring_view resetLabel = tr(L"\u6062\u590D\u9ED8\u8BA4", L"Reset Defaults");
        const int resetW = measureW(resetLabel, uiCaptionFont_, 58) + px::dpiScale(22, dpi);
        const int resetH = px::dpiScale(28, dpi);
        settingsFontsResetAllRect_ = RECT{colR - resetW, hdrTop + (hdrH - resetH) / 2,
            colR, hdrTop + (hdrH - resetH) / 2 + resetH};

        const int titleL = settingsSubBackRect_.right + px::dpiScale(8, dpi);
        const int titleR = settingsFontsResetAllRect_.left - px::dpiScale(10, dpi);
        settingsSubTitleRect_ = RECT{titleL, hdrTop, std::max(titleL, titleR), hdrTop + hdrH};
        y = hdrTop + hdrH + cardGap;

        // Card 1: Live Mixed-Typography Preview (Direct2D / DirectWrite, headerless concentric inset)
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

        // Card 2: Category Segmented Switcher + Installed System Font List
        const int listCardTop = y;
        const int segTop = listCardTop + px::dpiScale(wDp < 540 ? 12 : 16, dpi);
        const int catSegH = px::dpiScale(34, dpi);
        const int catSegPad = std::max(2, px::dpiScale(apple::kSegmentedPadDp, dpi));
        const int checkSlotW = px::dpiScale(15, dpi) + px::dpiScale(5, dpi);
        const int segTextPadX = px::dpiScale(14, dpi);
        const int minSegW = px::dpiScale(68, dpi);

        fontCatSegWeights_.reserve(kFontCategoryCount);
        int desiredInnerW = 0;
        for (size_t i = 0; i < kFontCategoryCount; ++i) {
            const wchar_t* lbl = fontCategoryLabel(static_cast<FontCategory>(i), eng);
            const int tw = measureW(lbl, uiCaptionFont_, 44);
            const int sw = std::max(minSegW, tw + checkSlotW + segTextPadX);
            fontCatSegWeights_.push_back(sw);
            desiredInnerW += sw;
        }

        const int availCatW = std::max(px::dpiScale(180, dpi), (colR - cardPad) - (colL + cardPad));
        const int catSegW = std::min(availCatW, desiredInnerW + catSegPad * 2);
        settingsFontCatSegRect_ = RECT{colL + cardPad, segTop, colL + cardPad + catSegW, segTop + catSegH};

        const RECT innerCatBounds{
            settingsFontCatSegRect_.left + catSegPad,
            settingsFontCatSegRect_.top + catSegPad,
            std::max(settingsFontCatSegRect_.left + catSegPad + 1, settingsFontCatSegRect_.right - catSegPad),
            std::max(settingsFontCatSegRect_.top + catSegPad + 1, settingsFontCatSegRect_.bottom - catSegPad)
        };
        const auto catRects = px::computeWeightedSegmentRects(innerCatBounds, fontCatSegWeights_);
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
        const int fRowH = px::dpiScale(46, dpi);
        const int fRowGap = px::dpiScale(2, dpi);
        fontRows_.reserve(catFonts.size() + 1);

        // Row 0: Follow System Default
        {
            FontListRowLayout defRow{};
            defRow.familyName.clear();
            defRow.displayName = tr(L"\u8DDF\u968F\u7CFB\u7EDF", L"System Default");
            const std::wstring resolvedDef = (fontCategory_ == FontCategory::Math)
                ? std::wstring(defaultMathFontFamily())
                : readSystemDefaultFontFamily();
            defRow.subLabel = fontDisplayName(catalog, resolvedDef, eng);
            defRow.isOpenTypeMath = (fontCategory_ == FontCategory::Math);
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
            r.selected = !selectedFamily.empty() && (_wcsicmp(selectedFamily.c_str(), info->familyName.c_str()) == 0);
            r.id = static_cast<UINT>(ID_FONT_ITEM_BASE + 1 + i);
            r.rowRect = RECT{colL + rowInset, listY, colR - rowInset, listY + fRowH};
            fontRows_.push_back(std::move(r));
            listY += fRowH + fRowGap;
        }

        const int listCardH = (listY - listCardTop) + rowInset;
        settingsFontListCardRect_ = RECT{colL, listCardTop, colR, listCardTop + listCardH};
        settingsCard3Rect_ = settingsFontListCardRect_;
        settingsContentH_ = (listCardTop + settingsScrollY_) + listCardH + cardGap;

        if (settingsSubBackRect_.bottom >= 0 && settingsSubBackRect_.top <= H) {
            settingsHits_.push_back({ID_SETTINGS_BACK, settingsSubBackRect_});
        }
        if (!settings_.fonts.isAllDefault() &&
            settingsFontsResetAllRect_.bottom >= 0 && settingsFontsResetAllRect_.top <= H) {
            settingsHits_.push_back({ID_FONT_RESET_ALL, settingsFontsResetAllRect_});
        }
        for (size_t i = 0; i < fontCatSegItems_.size(); ++i) {
            if (fontCatSegItems_[i].bottom >= 0 && fontCatSegItems_[i].top <= H) {
                settingsHits_.push_back({static_cast<UINT>(ID_FONT_CAT_BASE + i), fontCatSegItems_[i]});
            }
        }
        for (const auto& fr : fontRows_) {
            if (fr.rowRect.bottom < 0 || fr.rowRect.top > H) continue;
            settingsHits_.push_back({fr.id, fr.rowRect});
        }
    } else {
        // Sub-page: Shortcuts (快捷键)
        if (hotkeyFilter_ == HotkeyFilter::Customized && customCount == 0) {
            hotkeyFilter_ = HotkeyFilter::FileAndTabs;
        }
        if (hotkeyFilter_ == HotkeyFilter::Conflicts && conflictCount == 0) {
            hotkeyFilter_ = HotkeyFilter::FileAndTabs;
        }

        const int hdrTop = y;
        const int hdrH = px::dpiScale(38, dpi);
        const int backSz = px::dpiScale(32, dpi);
        settingsSubBackRect_ = RECT{colL, hdrTop + (hdrH - backSz) / 2,
            colL + backSz, hdrTop + (hdrH - backSz) / 2 + backSz};

        const std::wstring_view resetLabel = tr(L"\u6062\u590D\u9ED8\u8BA4", L"Reset Defaults");
        const int resetW = measureW(resetLabel, uiCaptionFont_, 58) + px::dpiScale(22, dpi);
        const int resetH = px::dpiScale(28, dpi);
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

        // Category filter segmented control (matches Theme Mode segmented control height, radii & proportions)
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

        const int fy = card3Top + px::dpiScale(wDp < 540 ? 12 : 16, dpi);
        const int hkSegH = px::dpiScale(34, dpi);
        const int hkSegPad = std::max(2, px::dpiScale(apple::kSegmentedPadDp, dpi));
        const int checkSlotW = px::dpiScale(15, dpi) + px::dpiScale(5, dpi);
        const int segTextPadX = px::dpiScale(14, dpi);
        const int minSegW = px::dpiScale(76, dpi);

        hotkeyFilterSegWeights_.reserve(hotkeyFilterChips_.size());
        int desiredInnerW = 0;
        for (const auto& chip : hotkeyFilterChips_) {
            const int textW = measureW(chip.label, uiCaptionFont_, 52);
            const int segWItem = std::max(minSegW, textW + checkSlotW + segTextPadX);
            hotkeyFilterSegWeights_.push_back(segWItem);
            desiredInnerW += segWItem;
        }

        const int availFilterW = std::max(px::dpiScale(180, dpi), (colR - cardPad) - (colL + cardPad));
        const int hkSegW = std::min(availFilterW, desiredInnerW + hkSegPad * 2);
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

        // Filtered hotkey command rows
        int listY = fy + hkSegH + px::dpiScale(12, dpi);

        const bool showGroups = (hotkeyFilter_ == HotkeyFilter::Customized || hotkeyFilter_ == HotkeyFilter::Conflicts);
        bool hasPrevGroup = false;
        HotkeyCategory prevGroup = HotkeyCategory::FileAndTabs;

        const int normalRowH = px::dpiScale(42, dpi);
        const int conflictRowH = px::dpiScale(56, dpi);
        const int keyH = px::dpiScale(28, dpi);
        const int iconBtnSz = px::dpiScale(26, dpi);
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
        settingsContentH_ = (card3Top + settingsScrollY_) + card3H + cardGap;

        if (settingsSubBackRect_.bottom >= 0 && settingsSubBackRect_.top <= H) {
            settingsHits_.push_back({ID_SETTINGS_BACK, settingsSubBackRect_});
        }
        if (customCount > 0 && settingsHkResetAllRect_.bottom >= 0 && settingsHkResetAllRect_.top <= H) {
            settingsHits_.push_back({ID_HK_RESET_ALL, settingsHkResetAllRect_});
        }
        for (const auto& chip : hotkeyFilterChips_) {
            if (chip.rect.bottom >= 0 && chip.rect.top <= H) {
                settingsHits_.push_back({chip.id, chip.rect});
            }
        }
        for (const auto& row : hotkeyRows_) {
            if (row.rowRect.bottom < 0 || row.rowRect.top > H) continue;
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

    // Overlay vertical scrollbar geometry
    const int maxScroll = std::max(0, settingsContentH_ - H);
    if (maxScroll > 0 && H > px::dpiScale(48, dpi)) {
        const int trackTop = px::dpiScale(8, dpi);
        const int trackBot = H - px::dpiScale(8, dpi);
        const int trackH = std::max(1, trackBot - trackTop);
        const int thumbH = std::clamp(
            static_cast<int>(static_cast<long long>(trackH) * H / std::max(1, settingsContentH_)),
            px::dpiScale(32, dpi), trackH);
        const int travel = std::max(0, trackH - thumbH);
        const int thumbTop = trackTop + (maxScroll > 0 ? static_cast<int>(static_cast<long long>(travel) * settingsScrollY_ / maxScroll) : 0);
        const int thumbW = px::dpiScale(6, dpi);
        const int thumbR = W - px::dpiScale(3, dpi);
        settingsScrollTrackRect_ = RECT{W - px::dpiScale(14, dpi), trackTop, W, trackBot};
        settingsScrollThumbRect_ = RECT{thumbR - thumbW, thumbTop, thumbR, thumbTop + thumbH};
    } else {
        settingsScrollTrackRect_ = RECT{0, 0, 0, 0};
        settingsScrollThumbRect_ = RECT{0, 0, 0, 0};
    }

    settingsLayoutValid_ = true;
}

// 设置页视口内交互项命中测试
int Application::hitTestSettingsId(int x, int y) const {
    for (const auto& h : settingsHits_) {
        if (ptIn(h.rect, x, y)) return static_cast<int>(h.id);
    }
    return 0;
}

// 绘制设置页当前页面（根页卡片 / 配色预览图库 / 字体实时预览与列表 / 快捷键筛选与按键帽）及悬浮滚动条
void Application::paintSettings(HDC dc, const RECT& client) {
    const int dpi = px::windowDpi(settingsPage_ ? settingsPage_ : window_);
    if (acrylicBackdrop_) {
        px::clearTransparent(dc, client);
    } else {
        px::fillSolid(dc, client, palette_.canvasBg);
    }

    const int W = client.right;
    const int wDp = MulDiv(W, 96, dpi);
    const RECT& colRef = (settingsSubPage_ == SettingsSubPage::Root) ? settingsCard1Rect_ : settingsCard3Rect_;
    const int colL = colRef.left;
    const int colR = colRef.right;
    const int cardPad = px::dpiScale(wDp < 540 ? 14 : 20, dpi);
    const int rowH = px::dpiScale(50, dpi);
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

    if (settingsSubPage_ == SettingsSubPage::Root) {
        // Page Headline ("设置" / "Settings")
        const int titleY = -settingsScrollY_;
        px::drawText(dc, RECT{colL + px::dpiScale(4, dpi), titleY, colR, titleY + px::dpiScale(36, dpi)},
            tr(L"\u8BBE\u7F6E", L"Settings"), palette_.onSurface, displayFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

        // --- Card 1 ---
        px::drawCard(dc, settingsCard1Rect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);

        // Row 1: Theme Mode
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

        drawRowDivider(settingsRow2Y_ - 1);

        // Row 2: Language (语言 — 跟随系统 / 中文 / 英文)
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

        // Row 3: Color (配色 — navigation entry into Palette sub-page)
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
                const MaterialPalette sysPreview = buildMaterialPalette(readSystemAccent(), false);
                const COLORREF topC = (activeIdx == 0) ? sysPreview.primaryContainer : presets[activeIdx].swatchTop;
                const COLORREF blC = (activeIdx == 0) ? sysPreview.secondaryContainer : presets[activeIdx].swatchBottomLeft;
                const COLORREF brC = (activeIdx == 0) ? sysPreview.primary : presets[activeIdx].swatchBottomRight;
                px::drawPixelSwatch(dc,
                    RECT{swatchL, rowCy - miniSwatchSz / 2, swatchR, rowCy - miniSwatchSz / 2 + miniSwatchSz},
                    topC, blC, brC, false, false, palette_, dpi);
                px::drawText(dc, RECT{nameL, settingsPaletteEntryRowRect_.top, nameR, settingsPaletteEntryRowRect_.bottom},
                    activeName, palette_.onSurfaceVariant, uiSmallFont_, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
                labelRight = swatchL - px::dpiScale(12, dpi);
            }
            drawRowLabel(settingsPaletteEntryRowRect_.top,
                settingsPaletteEntryRowRect_.bottom - settingsPaletteEntryRowRect_.top,
                labelRight, tr(L"\u914D\u8272", L"Color"));
        }

        drawRowDivider(settingsRow4Y_ - 1);

        // Row 4: Font (字体 — navigation entry into Fonts sub-page)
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

        // Row 5: Editor Font Size Stepper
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

        // --- Card 2 ---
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

        // --- Card 3: Shortcuts (navigation entry into sub-page) ---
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
    } else if (settingsSubPage_ == SettingsSubPage::Palette) {
        // --- Sub-page Header: [<] 配色 [Active Preset Badge] ---
        const auto& presets = accentPresets();
        const size_t activeIdx = std::min(static_cast<size_t>(std::max(0, settings_.accentIndex)), kAccentPresetCount - 1);
        const std::wstring_view activeName = accentPresetName(presets[activeIdx], uiLanguage());

        if (settingsSubTitleRect_.bottom >= 0 && settingsSubTitleRect_.top <= client.bottom) {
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

        // --- Card 1: Preset Swatch Gallery ---
        px::drawCard(dc, settingsCard3Rect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
        const MaterialPalette sysPreview = buildMaterialPalette(readSystemAccent(), false);
        const float tileR = apple::concentricRadius(cardR, static_cast<float>(rowInset),
            px::dpiScaleF(apple::kMinNestedRadiusDp, dpi));
        for (size_t i = 0; i < kAccentPresetCount; ++i) {
            const RECT& trc = settingsSwatchTileRects_[i];
            if (trc.bottom < 0 || trc.top > client.bottom) continue;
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
            px::drawPixelSwatch(dc, settingsSwatchRects_[i], topC, blC, brC, sel, hov, palette_, dpi);

            RECT cap{trc.left + px::dpiScale(6, dpi), settingsSwatchRects_[i].bottom + px::dpiScale(10, dpi),
                trc.right - px::dpiScale(6, dpi), trc.bottom - px::dpiScale(8, dpi)};
            const COLORREF capFg = sel ? palette_.primary : (hov ? palette_.onSurface : palette_.onSurfaceVariant);
            px::drawText(dc, cap, accentPresetName(presets[i], uiLanguage()), capFg,
                sel ? uiSmallBoldFont_ : uiSmallFont_, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        }

        // --- Card 2: Live Material You Tonal Preview ---
        if (settingsPalettePreviewCardRect_.bottom >= 0 && settingsPalettePreviewCardRect_.top <= client.bottom) {
            px::drawCard(dc, settingsPalettePreviewCardRect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
            const int innerPad = px::dpiScale(wDp < 540 ? 14 : 20, dpi);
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
        // --- Sub-page Header: [<] 字体   [恢复默认] ---
        if (settingsSubTitleRect_.bottom >= 0 && settingsSubTitleRect_.top <= client.bottom) {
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

        // --- Card 1: Live Mixed-Typography Preview (Direct2D / DirectWrite) ---
        if (settingsFontPreviewCardRect_.bottom >= 0 && settingsFontPreviewCardRect_.top <= client.bottom) {
            px::drawCard(dc, settingsFontPreviewCardRect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);
            paintFontLivePreview(dc, settingsFontPreviewCanvasRect_, dpi);
        }

        // --- Card 2: Category Segmented Control + Installed System Font List ---
        px::drawCard(dc, settingsFontListCardRect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);

        if (settingsFontCatSegRect_.bottom >= 0 && settingsFontCatSegRect_.top <= client.bottom) {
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
                &fontCatSegWeights_);
        }

        // Optional helpful hint on Math tab when only 1 OpenType Math font is installed on Windows
        if (settingsFontMathTipRect_.bottom > settingsFontMathTipRect_.top &&
            settingsFontMathTipRect_.bottom >= 0 && settingsFontMathTipRect_.top <= client.bottom) {
            px::drawText(dc, settingsFontMathTipRect_,
                tr(L"\u63D0\u793A\uFF1A\u5B89\u88C5 Latin Modern Math / STIX Two Math \u7B49\u6570\u5B66\u5B57\u4F53\u540E\u5C06\u81EA\u52A8\u8BC6\u522B\uFF0C\u7F3A\u5931\u7B26\u53F7\u4F1A\u81EA\u52A8\u56DE\u9000\u81F3 Cambria Math",
                   L"Tip: Install Latin Modern Math or STIX Two Math for more math styles; missing symbols auto-fallback to Cambria Math"),
                palette_.onSurfaceVariant, uiCaptionFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        }

        const int checkSz = px::dpiScale(15, dpi);
        const int checkSlot = px::dpiScale(22, dpi);
        for (size_t ri = 0; ri < fontRows_.size(); ++ri) {
            const auto& row = fontRows_[ri];
            if (row.rowRect.bottom < 0 || row.rowRect.top > client.bottom) continue;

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

            // Optional OpenType Math pill badge on Math tab
            if (fontCategory_ == FontCategory::Math && row.isOpenTypeMath && !row.familyName.empty()) {
                const wchar_t* tag = tr(L"\u6570\u5B66\u4E13\u7528", L"Math");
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
                    row.selected ? uiSmallBoldFont_ : uiMediumFont_,
                    DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
                px::drawText(dc, subRc, row.subLabel, palette_.onSurfaceVariant, uiCaptionFont_,
                    DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            } else if (labelRight > leftX + px::dpiScale(24, dpi)) {
                px::drawText(dc, RECT{leftX, row.rowRect.top, labelRight, row.rowRect.bottom},
                    row.displayName, nameFg,
                    row.selected ? uiSmallBoldFont_ : uiMediumFont_,
                    DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }
        }
    } else {
        // --- Sub-page Header: [<] 快捷键 [Badge]   [恢复默认] ---
        if (settingsSubTitleRect_.bottom >= 0 && settingsSubTitleRect_.top <= client.bottom) {
            drawSubPageBackButton();

            // Sub-page title
            if (settingsSubTitleRect_.right > settingsSubTitleRect_.left) {
                px::drawText(dc, settingsSubTitleRect_, tr(L"\u5FEB\u6377\u952E", L"Shortcuts"),
                    palette_.onSurface, displayFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
            }

            // Optional status badge (only when customized or conflicting)
            drawHotkeyStatusBadge(settingsHkStatusBadgeRect_);

            // Reset-all button on right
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

        // --- Hotkeys Content Card ---
        px::drawCard(dc, settingsCard3Rect_, cardR, palette_.cardBg, palette_.outlineVariant, palette_.dark);

        // Category filter segmented control (exact same Apple concentric style & size as Theme Mode switcher)
        if (settingsHkFilterSegRect_.bottom >= 0 && settingsHkFilterSegRect_.top <= client.bottom &&
            !hotkeyFilterChips_.empty()) {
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

        // Category group headers (viewport-culled)
        for (size_t gi = 0; gi < hotkeyGroupHeaders_.size(); ++gi) {
            const auto& gh = hotkeyGroupHeaders_[gi];
            if (gh.rect.bottom < 0 || gh.rect.top > client.bottom) continue;
            if (gi > 0) {
                drawRowDivider(gh.rect.top - px::dpiScale(4, dpi));
            }
            px::drawText(dc, gh.rect, HotkeyManager::categoryLabel(gh.category, eng),
                palette_.primary, uiCaptionFont_, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        }

        // Hotkey rows (viewport-culled for silky scrolling)
        const int iconDrawSz = px::dpiScale(13, dpi);
        for (size_t ri = 0; ri < hotkeyRows_.size(); ++ri) {
            const auto& row = hotkeyRows_[ri];
            if (row.rowRect.bottom < 0 || row.rowRect.top > client.bottom) continue;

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

            // Subtle divider below row when followed by another row in the same group
            if (ri + 1 < hotkeyRows_.size()) {
                const auto* nextSp = HotkeyManager::specFor(hotkeyRows_[ri + 1].action);
                if (nextSp && nextSp->category == sp->category) {
                    drawRowDivider(row.rowRect.bottom);
                }
            }

            // Leftmost right-side control determines label right boundary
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

            // Resolve conflict pill ("保留此项" / "Keep this")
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

            // Small icon button helper (Reset / Clear)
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

            // Keycap / Recorder pill button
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

    // Sleek Apple/Pixel overlay vertical scrollbar thumb
    if (settingsScrollThumbRect_.bottom > settingsScrollThumbRect_.top) {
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

// 绘制设置根页与子页之间的离屏快照滑动 + 淡入淡出过渡帧
void Application::paintSettingsTransition(HDC dc, const RECT& client) {
    const int dpi = px::windowDpi(settingsPage_ ? settingsPage_ : window_);
    if (acrylicBackdrop_) {
        px::clearTransparent(dc, client);
    } else {
        px::fillSolid(dc, client, palette_.canvasBg);
    }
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

// 设置子窗口消息处理：平滑滚轮/键盘滚动、拖拽悬浮滚动条、悬停/点击分发、侧键返回及双缓冲绘制
LRESULT Application::handleSettings(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE: {
        if (subPageAnimActive_) stopSubPageAnimation(true);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        layoutSettings(rc);
        // Growing the window can leave the old offset past the new end of content.
        const int maxScroll = settingsMaxScroll();
        if (settingsScrollY_ > maxScroll) {
            settingsScrollY_ = maxScroll;
            layoutSettings(rc);
        }
        if (settingsSmoothActive_) {
            settingsSmoothTargetY_ = std::clamp(settingsSmoothTargetY_, 0.0, static_cast<double>(maxScroll));
            settingsSmoothCurY_ = std::clamp(settingsSmoothCurY_, 0.0, static_cast<double>(maxScroll));
        }
        return 0;
    }
    // 滚轮滚动设置页：区分精密触控板与传统滚轮，驱动指数衰减平滑滚动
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
        // Precision touchpads send many small deltas in quick succession: follow them tightly.
        const LONGLONG now = qpcNow();
        const bool touchpadLike = std::abs(delta) < WHEEL_DELTA &&
            qpcSeconds(settingsLastWheelQpc_, now) < 0.08;
        settingsLastWheelQpc_ = now;
        smoothScrollSettingsBy(-(static_cast<double>(delta) / WHEEL_DELTA) * notchPx, touchpadLike);
        return 0;
    }
    case WM_TIMER:
        if (wParam == TIMER_SETTINGS_SCROLL) {
            stepSettingsSmoothScroll();
            return 0;
        }
        if (wParam == TIMER_THEME_ANIM) {
            stepThemeAnimation();
            return 0;
        }
        if (wParam == TIMER_LANG_ANIM) {
            stepLangAnimation();
            return 0;
        }
        if (wParam == TIMER_HK_FILTER_ANIM) {
            stepHkFilterAnimation();
            return 0;
        }
        if (wParam == TIMER_FONT_CAT_ANIM) {
            stepFontCatAnimation();
            return 0;
        }
        if (wParam == TIMER_SUBPAGE_ANIM) {
            stepSubPageAnimation();
            return 0;
        }
        if (wParam == TIMER_SWITCH_ANIM) {
            stepSwitchAnimations();
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_DESTROY:
        cancelSettingsSmoothScroll();
        stopThemeAnimation();
        stopLangAnimation();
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
    // 处理悬浮滚动条滑块拖拽，或更新设置项悬停态与开关按压弹性拉伸状态
    case WM_MOUSEMOVE: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (draggingSettingsScroll_) {
            const int trackH = static_cast<int>(settingsScrollTrackRect_.bottom - settingsScrollTrackRect_.top);
            const int thumbH = static_cast<int>(settingsScrollThumbRect_.bottom - settingsScrollThumbRect_.top);
            const int travel = std::max(1, trackH - thumbH);
            const int maxS = settingsMaxScroll();
            const int desiredTop = std::clamp(y - settingsScrollDragOffset_ - static_cast<int>(settingsScrollTrackRect_.top), 0, travel);
            cancelSettingsSmoothScroll();
            setSettingsScrollY(static_cast<int>(std::lround(static_cast<double>(desiredTop) * maxS / travel)));
            return 0;
        }
        const int hit = hitTestSettingsId(x, y);
        if (hit != settingsHoverId_) {
            settingsHoverId_ = hit;
            if (settingsPressId_ != 0) {
                setSwitchPressedState(hit == settingsPressId_ ? settingsPressId_ : 0);
            }
            if (!subPageAnimActive_) InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (!draggingSettingsScroll_ && (settingsHoverId_ != 0 || settingsPressId_ != 0)) {
            settingsHoverId_ = 0;
            settingsPressId_ = 0;
            setSwitchPressedState(0);
            if (!subPageAnimActive_) InvalidateRect(hwnd, nullptr, FALSE);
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
                InvalidateRect(hwnd, nullptr, FALSE);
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
            settingsPressId_ = hit;
            settingsHoverId_ = hit;
            setSwitchPressedState(hit);
            SetCapture(hwnd);
            if (!subPageAnimActive_) InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const bool wasDraggingScroll = draggingSettingsScroll_;
        const int wasPressed = settingsPressId_;
        draggingSettingsScroll_ = false;
        settingsPressId_ = 0;
        setSwitchPressedState(0);
        if (GetCapture() == hwnd) ReleaseCapture();
        if (wasDraggingScroll) {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        const int hit = hitTestSettingsId(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (!subPageAnimActive_) InvalidateRect(hwnd, nullptr, FALSE);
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
            draggingSettingsScroll_ = false;
            settingsPressId_ = 0;
            setSwitchPressedState(0);
            if (!subPageAnimActive_) InvalidateRect(hwnd, nullptr, FALSE);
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
            HDC dc = settingsBuffer_.begin(rawDc, rc.right, rc.bottom, dirty, acrylicBackdrop_);
            if (subPageAnimActive_ && settingsSnapW_ == rc.right && settingsSnapH_ == rc.bottom) {
                paintSettingsTransition(dc, rc);
            } else {
                if (subPageAnimActive_) stopSubPageAnimation(true);
                paintSettings(dc, rc);
            }
            settingsBuffer_.present(rawDc, dirty, false);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// ---------------------------------------------------------------------------
// 设置页平滑滚动与 Toast 浮层绘制
// ---------------------------------------------------------------------------

// 计算设置页可纵向滚动的最大偏移像素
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
    layoutSettings(rc);
    InvalidateRect(settingsPage_, nullptr, FALSE);
}

void Application::cancelSettingsSmoothScroll() {
    if (settingsSmoothActive_) {
        settingsSmoothActive_ = false;
        settingsSmoothFast_ = false;
        if (settingsPage_) KillTimer(settingsPage_, TIMER_SETTINGS_SCROLL);
    }
    settingsSmoothCurY_ = static_cast<double>(settingsScrollY_);
    settingsSmoothTargetY_ = settingsSmoothCurY_;
}

// 累加平滑滚动目标偏移量并启动定时器；若途中反向滚动则从当前实位重新起步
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
        // Reversing direction mid-flight: restart from where the content currently is.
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
        return;
    }
    if (!settingsSmoothActive_) {
        settingsSmoothActive_ = true;
        settingsSmoothLastQpc_ = qpcNow();
        SetTimer(settingsPage_, TIMER_SETTINGS_SCROLL, 8, nullptr);
    }
}

// 按指数衰减步进设置页平滑滚动位置并同步重绘
void Application::stepSettingsSmoothScroll() {
    if (!settingsSmoothActive_) {
        if (settingsPage_) KillTimer(settingsPage_, TIMER_SETTINGS_SCROLL);
        return;
    }
    const double maxS = static_cast<double>(settingsMaxScroll());
    settingsSmoothTargetY_ = std::clamp(settingsSmoothTargetY_, 0.0, maxS);

    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(settingsSmoothLastQpc_, now), 0.001, 0.050);
    settingsSmoothLastQpc_ = now;

    const double diff = settingsSmoothTargetY_ - settingsSmoothCurY_;
    if (std::abs(diff) <= 0.6) {
        settingsSmoothCurY_ = settingsSmoothTargetY_;
        setSettingsScrollY(static_cast<int>(std::lround(settingsSmoothTargetY_)));
        cancelSettingsSmoothScroll();
        UpdateWindow(settingsPage_);
        return;
    }
    const double lambda = settingsSmoothFast_ ? 44.0 : 25.0;
    double step = diff * (1.0 - std::exp(-lambda * dt));
    const double minStep = std::min(std::abs(diff), 0.75 * (dt * 60.0));
    if (std::abs(step) < minStep) step = (diff > 0.0) ? minStep : -minStep;
    settingsSmoothCurY_ = std::clamp(settingsSmoothCurY_ + step, 0.0, maxS);
    setSettingsScrollY(static_cast<int>(std::lround(settingsSmoothCurY_)));
    UpdateWindow(settingsPage_);
}

// Toast 浮层消息处理：反色卡片背景、勾选图标与提示文案双缓冲绘制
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

// ---------------------------------------------------------------------------
// 全局语言与主题刷新
// ---------------------------------------------------------------------------

// 切换中英文界面：同步更新未命名标签前缀、预览视图文案、标题栏并全量重绘
void Application::refreshLanguage() {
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
    if (preview_) {
        previewView_.setEnglishUi(eng);
    }
    stopSubPageAnimation(true);
    stopPageAnimation(true, false);
    updateTitle();
    layout();
    RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    if (langAnimActive_) {
        langAnimLastQpc_ = qpcNow();
    }
    if (themeAnimActive_) {
        themeAnimLastQpc_ = qpcNow();
    }
    if (switchAnimActive_) {
        switchAnimLastQpc_ = qpcNow();
    }
}

// 重建调色板、刷新系统字体与 DWM 材质，并同步应用到编辑器、预览窗、Toast 与设置页
void Application::refreshTheme(bool showFeedback) {
    px::refreshSystemDefaultFont();
    {
        const ResolvedFonts rf = resolveFontConfig(settings_.fonts);
        px::setGlobalUiFonts(rf.zh, rf.en);
    }
    if (window_) {
        createFonts(px::windowDpi(window_));
        for (auto& tab : tabs_) tab.cachedDpi = 0;
    }
    palette_ = buildPaletteForSettings(settings_);
    applyDwmAttributes();
    if (toast_ && toastUsesDwmRound_) {
        const COLORREF borderCol = palette_.inverseSurface;
        DwmSetWindowAttribute(toast_, kDwmBorderColor, &borderCol, sizeof(borderCol));
    }

    const wchar_t* themeName = palette_.dark ? L"DarkMode_Explorer" : L"Explorer";
    if (editor_) {
        SetWindowTheme(editor_, themeName, nullptr);
        applyEditorTheme();
        restyleEditor();
    }
    if (preview_) {
        previewView_.setFonts(resolveFontConfig(settings_.fonts));
        previewView_.setEnglishUi(isEnglishUi());
        previewView_.setTheme(palette_);
    }
    if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
    stopSubPageAnimation(true);
    stopPageAnimation(true, false);
    layout();
    RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    if (themeAnimActive_) {
        themeAnimLastQpc_ = qpcNow();
    }
    if (langAnimActive_) {
        langAnimLastQpc_ = qpcNow();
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

// ---------------------------------------------------------------------------
// 多标签页与 Scintilla 多文档指针管理
// 每个标签页持有独立的 Scintilla 文档引用计数（sciDoc），切换时通过
// SCI_SETDOCPOINTER 零拷贝切文档，并持久化光标、选区与双栏滚动位置。
// ---------------------------------------------------------------------------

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

intptr_t Application::createScintillaDoc() {
    if (!editor_) return 0;
    return static_cast<intptr_t>(SendMessageW(editor_, SCI_CREATEDOCUMENT, 0, SC_DOCUMENTOPTION_DEFAULT));
}

void Application::configureScintillaDoc() {
    if (!editor_) return;
    SendMessageW(editor_, SCI_SETCODEPAGE, SC_CP_UTF8, 0);
    SendMessageW(editor_, SCI_SETEOLMODE, SC_EOL_CRLF, 0);
    SendMessageW(editor_, SCI_SETTABWIDTH, 4, 0);
    SendMessageW(editor_, SCI_SETUNDOCOLLECTION, 1, 0);
}

// 退出前解除编辑器当前文档绑定并释放所有标签页持有的 Scintilla 文档引用
void Application::releaseAllTabDocs() {
    if (editor_ && IsWindow(editor_)) {
        SendMessageW(editor_, SCI_SETDOCPOINTER, 0, 0);
        for (auto& tab : tabs_) {
            if (tab.sciDoc != 0) {
                SendMessageW(editor_, SCI_RELEASEDOCUMENT, 0, tab.sciDoc);
                tab.sciDoc = 0;
            }
        }
    }
    tabs_.clear();
    activeTab_ = 0;
}

// 保存当前活动标签页的光标、选区及编辑器/预览窗滚动状态
void Application::saveActiveTabViewState() {
    TabState* tab = activeTabPtr();
    if (!tab || !editor_) return;
    tab->caretPos = static_cast<intptr_t>(SendMessageW(editor_, SCI_GETCURRENTPOS, 0, 0));
    tab->anchorPos = static_cast<intptr_t>(SendMessageW(editor_, SCI_GETANCHOR, 0, 0));
    tab->editorScrollPx = static_cast<int>(SendMessageW(editor_, SCI_GETVSCROLLPIXELPOS, 0, 0));
    tab->editorXOffset = static_cast<int>(SendMessageW(editor_, SCI_GETXOFFSET, 0, 0));
    if (preview_) {
        tab->previewScrollRatio = previewView_.scrollRatio();
    }
}

// 将指定标签页的 Scintilla 文档与视图状态绑定至编辑器和预览窗
void Application::bindTabToEditor(int index) {
    if (index < 0 || index >= static_cast<int>(tabs_.size()) || !editor_) return;
    activeTab_ = index;
    TabState& tab = tabs_[static_cast<size_t>(index)];

    initializing_ = true;
    syncingScroll_ = true;
    if (tab.sciDoc != 0) {
        SendMessageW(editor_, SCI_SETDOCPOINTER, 0, tab.sciDoc);
    }
    configureScintillaDoc();
    readEditor();
    restyleEditor();
    SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(tab.anchorPos), static_cast<LPARAM>(tab.caretPos));
    SendMessageW(editor_, SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(std::max(0, tab.editorScrollPx)), 0);
    SendMessageW(editor_, SCI_SETXOFFSET, static_cast<WPARAM>(std::max(0, tab.editorXOffset)), 0);
    initializing_ = false;

    if (preview_) {
        previewView_.setFontSizePt(settings_.fontSizePt);
        previewView_.setMarkdown(tab.document.utf8);
        if (settings_.syncScroll) {
            syncPreviewToEditor(false);
        } else {
            previewView_.setScrollRatio(tab.previewScrollRatio, false);
        }
    }
    syncingScroll_ = false;

    updateTitle();
    updateMetrics();
    layoutTabBar(false);
    ensureActiveTabVisible();
    if (window_) {
        InvalidateRect(window_, &topBarRect_, FALSE);
        InvalidateRect(window_, &railFileCardRect_, FALSE);
        if (!settingsPageVisible_ && editorCardRect_.right > editorCardRect_.left) {
            RECT hdr{editorCardRect_.left, editorCardRect_.top,
                editorCardRect_.right, editorCardRect_.top + px::scaleFor(window_, kCardHeaderH)};
            InvalidateRect(window_, &hdr, FALSE);
        }
    }
}

// 刷新并按当前 DPI 缓存所有标签页的显示标题及文本宽度（含同名文件消歧）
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
            if (!tmpDc) tmpDc = GetDC(window_);
            tab.cachedLabel = nextLabel;
            tab.cachedDpi = dpi;
            tab.cachedLabelW = tmpDc ? px::measureTextWidth(tmpDc, nextLabel, uiSmallBoldFont_)
                                     : px::dpiScale(88, dpi);
        }
    }
    if (tmpDc) ReleaseDC(window_, tmpDc);
}

// 计算顶栏多标签条几何槽位、溢出滚动按钮与新建按钮区域
void Application::layoutTabBar(bool invalidate) {
    if (!window_) return;
    const int dpi = px::windowDpi(window_);
    refreshTabLabels();

    const int tabH = std::max(0, static_cast<int>(tabBarBounds_.bottom - tabBarBounds_.top));
    TabBarMetrics metrics{};
    metrics.bounds = tabBarBounds_;
    metrics.tabGap = px::dpiScale(6, dpi);
    metrics.minTabWidth = px::dpiScale(ultraCompactTopBar_ ? 100 : 136, dpi);
    metrics.maxTabWidth = px::dpiScale(ultraCompactTopBar_ ? 176 : 220, dpi);
    metrics.newBtnSize = tabH > 0 ? tabH : px::dpiScale(ultraCompactTopBar_ ? kCompactTopControlHeight : kTopControlHeight, dpi);
    metrics.scrollBtnWidth = px::dpiScale(ultraCompactTopBar_ ? 22 : 26, dpi);
    metrics.scrollBtnGap = px::dpiScale(6, dpi);
    metrics.closeBtnSize = px::dpiScale(ultraCompactTopBar_ ? 18 : 20, dpi);
    metrics.closeRightPad = px::dpiScale(7, dpi);

    // Chrome budget per tab: leftPad(10) + icon(14) + iconGap(6) + text + closeGap(4) + close(20) + rightPad(7) = 61dp
    const int chromeW = px::dpiScale(64, dpi);
    std::vector<int> naturalWidths;
    naturalWidths.reserve(tabs_.size());
    for (const auto& t : tabs_) {
        naturalWidths.push_back(t.cachedLabelW + chromeW);
    }

    tabBarLayout_ = computeTabBarLayout(metrics, naturalWidths, tabScrollX_);
    tabScrollX_ = tabBarLayout_.scrollX;

    if (invalidate) {
        InvalidateRect(window_, &topBarRect_, FALSE);
    }
}

void Application::ensureActiveTabVisible() {
    if (tabs_.empty()) return;
    const int nextScroll = ensureTabVisibleScrollX(tabBarLayout_, activeTab_);
    if (nextScroll != tabScrollX_) {
        tabScrollX_ = nextScroll;
        layoutTabBar(true);
    }
}

void Application::scrollTabBarBy(int deltaPx) {
    if (!tabBarLayout_.overflowing || deltaPx == 0) return;
    const int clamped = std::clamp(tabScrollX_ + deltaPx, 0, tabBarLayout_.maxScrollX);
    if (clamped == tabScrollX_) return;
    tabScrollX_ = clamped;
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

// 切换活动标签页，必要时自动退出设置页并将焦点交回编辑器
void Application::activateTab(int index, bool exitSettings) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return;
    if (index != activeTab_) {
        if (pageAnimActive_ && !settingsPageVisible_) {
            stopPageAnimation(true, true);
        }
        saveActiveTabViewState();
        bindTabToEditor(index);
        if (pageAnimActive_ && settingsPageVisible_) {
            pageEditSnap_.reset();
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

// 新建带独立 Scintilla 文档的标签页，自动分配不重复的“未命名”编号并可选立即激活
int Application::createNewTab(std::string_view initialContent, bool reusablePlaceholder, bool activate) {
    if (!editor_) return activeTab_;
    saveActiveTabViewState();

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
    tab.document.utf8 = std::string(initialContent);
    tab.document.bom = false;
    tab.sciDoc = createScintillaDoc();
    tab.dirty = false;
    tab.reusablePlaceholder = reusablePlaceholder;

    const int newIdx = static_cast<int>(tabs_.size());
    tabs_.push_back(std::move(tab));

    const int prevActive = activeTab_;
    initializing_ = true;
    syncingScroll_ = true;
    if (tabs_[static_cast<size_t>(newIdx)].sciDoc != 0) {
        SendMessageW(editor_, SCI_SETDOCPOINTER, 0, tabs_[static_cast<size_t>(newIdx)].sciDoc);
    }
    configureScintillaDoc();
    setEditorText(initialContent);
    initializing_ = false;
    syncingScroll_ = false;

    if (activate) {
        activeTab_ = newIdx;
        restyleEditor();
        if (preview_) {
            previewView_.resetScroll();
            refreshPreview();
        }
        updateTitle();
        updateMetrics();
        layoutTabBar(false);
        ensureActiveTabVisible();
        if (window_) {
            InvalidateRect(window_, &topBarRect_, FALSE);
            InvalidateRect(window_, &railFileCardRect_, FALSE);
            if (!settingsPageVisible_ && editorCardRect_.right > editorCardRect_.left) {
                RECT hdr{editorCardRect_.left, editorCardRect_.top,
                    editorCardRect_.right, editorCardRect_.top + px::scaleFor(window_, kCardHeaderH)};
                InvalidateRect(window_, &hdr, FALSE);
            }
        }
        if (!settingsPageVisible_ && settings_.viewMode != ViewMode::Preview) {
            SetFocus(editor_);
        }
    } else if (prevActive >= 0 && prevActive < static_cast<int>(tabs_.size())) {
        bindTabToEditor(prevActive);
    }
    return newIdx;
}

// 若标签页存在未保存修改，则切至该页并弹出保存/不保存/取消确认框
bool Application::confirmDiscardTab(int index, bool closingApp) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return true;
    if (!tabs_[static_cast<size_t>(index)].dirty) return true;

    // Activate the dirty tab so the user visually sees which document is being prompted
    activateTab(index, /*exitSettings=*/true);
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
    return choice == DialogChoice::Primary ? save(false) : true;
}

bool Application::confirmCloseAll() {
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].dirty) {
            if (!confirmDiscardTab(static_cast<int>(i), /*closingApp=*/true)) {
                return false;
            }
        }
    }
    return true;
}

// 关闭指定标签页：确认丢弃变更、记录关闭历史（供 Ctrl+Shift+T 恢复）并释放对应 Scintilla 文档；
// 若为最后一个标签页则重置为空白未命名占位页。
bool Application::closeTab(int index) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return false;
    const uint64_t targetId = tabs_[static_cast<size_t>(index)].id;
    if (!confirmDiscardTab(index, /*closingApp=*/false)) return false;

    const int idx = findTabById(targetId);
    if (idx < 0) return true;

    // Snapshot closed tab into history for Obsidian-style Ctrl+Shift+T recovery
    {
        if (idx == activeTab_) {
            readEditor();
            saveActiveTabViewState();
        }
        const TabState& closing = tabs_[static_cast<size_t>(idx)];
        if (!closing.path.empty() || !closing.document.utf8.empty()) {
            ClosedTabRecord rec{};
            rec.path = closing.path;
            rec.untitledName = closing.untitledName;
            rec.document = closing.document;
            rec.caretPos = closing.caretPos;
            rec.anchorPos = closing.anchorPos;
            rec.editorScrollPx = closing.editorScrollPx;
            rec.editorXOffset = closing.editorXOffset;
            rec.previewScrollRatio = closing.previewScrollRatio;
            closedTabs_.push_back(std::move(rec));
            constexpr size_t kMaxClosedTabHistory = 20;
            if (closedTabs_.size() > kMaxClosedTabHistory) {
                closedTabs_.erase(closedTabs_.begin());
            }
        }
    }

    // Closing the last remaining tab: reset cleanly to a fresh blank untitled tab
    if (tabs_.size() == 1) {
        TabState& tab = tabs_[0];
        tab.path.clear();
        tab.untitledName = tr(L"\u672A\u547D\u540D.md", L"Untitled.md");
        tab.dirty = false;
        tab.reusablePlaceholder = true;
        tab.caretPos = 0;
        tab.anchorPos = 0;
        tab.editorScrollPx = 0;
        tab.editorXOffset = 0;
        tab.previewScrollRatio = 0.0;
        tab.cachedLabel.clear();
        tab.cachedDpi = 0;
        setContent("", true);
        return true;
    }

    const bool closingActive = (idx == activeTab_);
    const int nextActive = nextActiveTabAfterClose(static_cast<int>(tabs_.size()), activeTab_, idx);
    const intptr_t closingDoc = tabs_[static_cast<size_t>(idx)].sciDoc;

    if (!closingActive) {
        saveActiveTabViewState();
    } else if (editor_) {
        // Attach survivor's Scintilla document BEFORE releasing the closing document
        const int survivorPreErase = (idx + 1 < static_cast<int>(tabs_.size())) ? (idx + 1) : (idx - 1);
        const intptr_t nextDoc = tabs_[static_cast<size_t>(survivorPreErase)].sciDoc;
        initializing_ = true;
        SendMessageW(editor_, SCI_SETDOCPOINTER, 0, nextDoc);
        initializing_ = false;
    }

    if (editor_ && closingDoc != 0) {
        SendMessageW(editor_, SCI_RELEASEDOCUMENT, 0, closingDoc);
    }

    tabs_.erase(tabs_.begin() + idx);
    activeTab_ = std::clamp(nextActive, 0, static_cast<int>(tabs_.size()) - 1);
    hoveredTabHit_ = {};
    pressedTabHit_ = {};

    if (closingActive) {
        bindTabToEditor(activeTab_);
    } else {
        layoutTabBar(false);
        ensureActiveTabVisible();
        updateTitle();
        if (window_) InvalidateRect(window_, &topBarRect_, FALSE);
    }
    return true;
}

// 恢复最近关闭的标签页（磁盘文件优先重新打开，否则从关闭快照还原文本与光标/滚动位置）
void Application::reopenClosedTab() {
    if (closedTabs_.empty()) {
        showToast(tr(L"\u6CA1\u6709\u53EF\u6062\u590D\u7684\u5DF2\u5173\u95ED\u6807\u7B7E\u9875", L"No closed tabs to reopen"));
        return;
    }
    ClosedTabRecord rec = std::move(closedTabs_.back());
    closedTabs_.pop_back();

    auto restoreViewState = [&](TabState& tab) {
        tab.caretPos = rec.caretPos;
        tab.anchorPos = rec.anchorPos;
        tab.editorScrollPx = rec.editorScrollPx;
        tab.editorXOffset = rec.editorXOffset;
        tab.previewScrollRatio = rec.previewScrollRatio;
        if (editor_) {
            const auto docLen = static_cast<intptr_t>(SendMessageW(editor_, SCI_GETTEXTLENGTH, 0, 0));
            const auto a = std::clamp(rec.anchorPos, intptr_t{0}, docLen);
            const auto c = std::clamp(rec.caretPos, intptr_t{0}, docLen);
            SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(a), static_cast<LPARAM>(c));
            SendMessageW(editor_, SCI_SETVSCROLLPIXELPOS, static_cast<WPARAM>(std::max(0, rec.editorScrollPx)), 0);
            SendMessageW(editor_, SCI_SETXOFFSET, static_cast<WPARAM>(std::max(0, rec.editorXOffset)), 0);
        }
        if (preview_) {
            if (settings_.syncScroll) syncPreviewToEditor(false);
            else previewView_.setScrollRatio(rec.previewScrollRatio, false);
        }
        updateMetrics();
    };

    if (!rec.path.empty()) {
        const int existing = findTabByPath(rec.path);
        if (existing >= 0) {
            activateTab(existing, /*exitSettings=*/true);
            showToast(std::wstring(tr(L"\u5DF2\u5207\u6362\u81F3 ", L"Switched to ")) + displayFileName());
            return;
        }
        const DWORD attrs = GetFileAttributesW(rec.path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            if (openFile(rec.path)) {
                if (TabState* active = activeTabPtr()) {
                    restoreViewState(*active);
                }
                if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
                else if (pageAnimActive_ && settingsPageVisible_) pageEditSnap_.reset();
                showPage(false);
                showToast(std::wstring(tr(L"\u5DF2\u6062\u590D\u6807\u7B7E\u9875 ", L"Reopened ")) + displayFileName());
                return;
            }
        }
    }

    // Reopen untitled (or moved/deleted) tab from its snapshotted content
    TabState* active = activeTabPtr();
    const bool reuseActive = active && active->reusablePlaceholder && !active->dirty &&
        active->path.empty() && active->document.utf8.empty();
    if (reuseActive) {
        active->document = std::move(rec.document);
        active->reusablePlaceholder = false;
        initializing_ = true;
        setEditorText(active->document.utf8);
        initializing_ = false;
        active->dirty = !active->document.utf8.empty();
        restyleEditor();
        refreshPreview();
        restoreViewState(*active);
        updateTitle();
        layoutTabBar(true);
        ensureActiveTabVisible();
        InvalidateRect(window_, &railFileCardRect_, FALSE);
    } else {
        const int newIdx = createNewTab(rec.document.utf8, /*reusablePlaceholder=*/false, /*activate=*/true);
        if (newIdx >= 0 && newIdx < static_cast<int>(tabs_.size())) {
            TabState& tab = tabs_[static_cast<size_t>(newIdx)];
            tab.document.bom = rec.document.bom;
            tab.dirty = !tab.document.utf8.empty();
            restoreViewState(tab);
            updateTitle();
            InvalidateRect(window_, &topBarRect_, FALSE);
            InvalidateRect(window_, &railFileCardRect_, FALSE);
        }
    }
    if (pageAnimActive_ && !settingsPageVisible_) stopPageAnimation(true, true);
    else if (pageAnimActive_ && settingsPageVisible_) pageEditSnap_.reset();
    showPage(false);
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

// 弹出自定义样式标签页右键菜单（关闭 / 关闭其他 / 关闭右侧 / 新建）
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

// 处理标签栏左键按下：激活标签页并准备拖拽排序，或进入滚动/关闭/新建按钮按压态
void Application::handleTabBarLeftPress(int x, int y) {
    const TabHit hit = hitTestTabBarLayout(tabBarLayout_, x, y);
    if (hit.part == TabHitPart::None) return;

    if (hit.part == TabHitPart::TabBody && hit.tabIndex >= 0 &&
        hit.tabIndex < static_cast<int>(tabs_.size())) {
        activateTab(hit.tabIndex, /*exitSettings=*/true);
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
        InvalidateRect(window_, &topBarRect_, FALSE);
        return;
    }

    if (hit.part == TabHitPart::ScrollLeftButton && tabBarLayout_.scrollX <= 0) return;
    if (hit.part == TabHitPart::ScrollRightButton && tabBarLayout_.scrollX >= tabBarLayout_.maxScrollX) return;

    pressedTabHit_ = hit;
    hoveredTabHit_ = hit;
    SetCapture(window_);
    InvalidateRect(window_, &topBarRect_, FALSE);
}

bool Application::isTabHitInteractive(const TabHit& hit) const {
    switch (hit.part) {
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

// ---------------------------------------------------------------------------
// 编辑器内容同步、语法主题着色、预览刷新与 Toast 提示控制
// ---------------------------------------------------------------------------

// 用指定 UTF-8 文本重置当前活动标签页内容、撤销栈、滚动位置与预览视图
void Application::setContent(std::string_view content, bool reusablePlaceholder) {
    TabState* tab = activeTabPtr();
    if (!tab) return;
    initializing_ = true;
    tab->document.utf8 = content;
    tab->document.bom = false;
    tab->reusablePlaceholder = reusablePlaceholder;
    tab->caretPos = 0;
    tab->anchorPos = 0;
    tab->editorScrollPx = 0;
    tab->editorXOffset = 0;
    tab->previewScrollRatio = 0.0;
    setEditorText(content);
    previewView_.resetScroll();
    initializing_ = false;
    tab->dirty = false;
    restyleEditor();
    refreshPreview();
    updateTitle();
    updateMetrics();
    layout();
}

void Application::setEditorText(std::string_view textValue) {
    const std::string buf(textValue);
    SendMessageW(editor_, SCI_SETTEXT, 0, reinterpret_cast<LPARAM>(buf.c_str()));
    SendMessageW(editor_, SCI_EMPTYUNDOBUFFER, 0, 0);
    SendMessageW(editor_, SCI_SETSAVEPOINT, 0, 0);
}

void Application::readEditor() {
    TabState* tab = activeTabPtr();
    if (!tab || !editor_) return;
    const auto length = static_cast<size_t>(SendMessageW(editor_, SCI_GETTEXTLENGTH, 0, 0));
    std::string value(length, '\0');
    if (!value.empty()) SendMessageW(editor_, SCI_GETTEXT, length + 1, reinterpret_cast<LPARAM>(value.data()));
    tab->document.utf8 = std::move(value);
}

void Application::updateLineNumberMargin() {
    if (!editor_) return;
    const auto lines = static_cast<int>(SendMessageW(editor_, SCI_GETLINECOUNT, 0, 0));
    lineCount_ = std::max(1, lines);
    int digits = 1;
    for (int n = lines; n >= 10; n /= 10) ++digits;
    digits = std::max(3, digits);
    const std::string sample(static_cast<size_t>(digits) + 1, '9');
    const int width = static_cast<int>(SendMessageW(editor_, SCI_TEXTWIDTH, STYLE_LINENUMBER,
        reinterpret_cast<LPARAM>(sample.c_str()))) + px::scaleFor(window_, 16);
    SendMessageW(editor_, SCI_SETMARGINWIDTHN, 0, width);
}

// 应用 Scintilla 字体组合、调色板配色、Markdown 与 VS Code 风格代码块样式、换行与行号宽度
void Application::applyEditorTheme() {
    if (!editor_) return;
    const ResolvedFonts rf = resolveFontConfig(settings_.fonts);
    const std::string bodyFontSpec = formatScintillaFontSpec(rf.en, rf.zh);
    const std::string codeFontSpec = formatScintillaFontSpec(rf.code, rf.zh);
    const std::string localeUtf8 = wideToUtf8(px::systemDefaultLocaleName());
    SendMessageW(editor_, SCI_SETFONTLOCALE, 0, reinterpret_cast<LPARAM>(localeUtf8.c_str()));
    SendMessageW(editor_, SCI_STYLESETFORE, STYLE_DEFAULT, palette_.onSurface);
    SendMessageW(editor_, SCI_STYLESETBACK, STYLE_DEFAULT, palette_.cardBg);
    SendMessageW(editor_, SCI_STYLESETSIZE, STYLE_DEFAULT, settings_.fontSizePt);
    SendMessageW(editor_, SCI_STYLESETFONT, STYLE_DEFAULT, reinterpret_cast<LPARAM>(bodyFontSpec.c_str()));
    SendMessageW(editor_, SCI_STYLECLEARALL, 0, 0);

    SendMessageW(editor_, SCI_STYLESETFORE, STYLE_LINENUMBER, palette_.gutterText);
    SendMessageW(editor_, SCI_STYLESETBACK, STYLE_LINENUMBER, palette_.cardBg);
    SendMessageW(editor_, SCI_SETMARGINLEFT, 0, px::scaleFor(window_, 12));
    SendMessageW(editor_, SCI_SETMARGINRIGHT, 0, px::scaleFor(window_, 10));
    SendMessageW(editor_, SCI_SETEXTRAASCENT, px::scaleFor(window_, 3), 0);
    SendMessageW(editor_, SCI_SETEXTRADESCENT, px::scaleFor(window_, 3), 0);

    SendMessageW(editor_, SCI_SETCARETLINEBACK, palette_.caretLine, 0);
    SendMessageW(editor_, SCI_SETCARETFORE, palette_.primary, 0);
    SendMessageW(editor_, SCI_SETSELBACK, 1, palette_.selectionBg);

    const VsCodePalette vs = vscodeCodePalette(palette_.dark);
    const COLORREF codeLineBg = blendColor(palette_.cardBg, vs.bg, palette_.dark ? 0.65f : 0.80f);
    const COLORREF mathBg = blendColor(palette_.cardBg, palette_.tertiaryContainer, palette_.dark ? 0.28f : 0.42f);
    const COLORREF mathFg = palette_.dark ? RGB(0xD8, 0xB4, 0xFE) : RGB(0x6D, 0x28, 0xD9);

    for (int style = 0; style < kSyntaxStyleCount; ++style) {
        if (style >= CodePlain && style < CodePlain + static_cast<int>(kCodeTokenCount)) {
            const size_t tokIdx = static_cast<size_t>(style - CodePlain);
            SendMessageW(editor_, SCI_STYLESETFONT, style, reinterpret_cast<LPARAM>(codeFontSpec.c_str()));
            SendMessageW(editor_, SCI_STYLESETFORE, style, vs.tokens[tokIdx]);
            SendMessageW(editor_, SCI_STYLESETBACK, style, codeLineBg);
            SendMessageW(editor_, SCI_STYLESETEOLFILLED, style, 1);
            SendMessageW(editor_, SCI_STYLESETBOLD, style, 0);
            SendMessageW(editor_, SCI_STYLESETITALIC, style, style == CodeComment ? 1 : 0);
            SendMessageW(editor_, SCI_STYLESETUNDERLINE, style, 0);
            continue;
        }
        if (style == Code || style == Fence || style == Math) {
            SendMessageW(editor_, SCI_STYLESETFONT, style, reinterpret_cast<LPARAM>(codeFontSpec.c_str()));
        }
        const COLORREF color =
            style == Heading ? palette_.syntaxHeading :
            style == Marker ? palette_.syntaxMarker :
            style == TablePipe ? palette_.syntaxMarker :
            style == Link ? palette_.syntaxLink :
            style == Code ? palette_.syntaxCode :
            style == Fence ? palette_.syntaxFence :
            style == Quote ? palette_.syntaxQuote :
            style == Math ? mathFg : palette_.onSurface;
        const COLORREF bg =
            style == Code ? blendColor(palette_.cardBg, palette_.codeSurface, 0.55f) :
            style == Math ? mathBg : palette_.cardBg;
        SendMessageW(editor_, SCI_STYLESETFORE, style, color);
        SendMessageW(editor_, SCI_STYLESETBACK, style, bg);
        SendMessageW(editor_, SCI_STYLESETEOLFILLED, style, 0);
        SendMessageW(editor_, SCI_STYLESETBOLD, style, style == Heading || style == Strong || style == TablePipe);
        SendMessageW(editor_, SCI_STYLESETITALIC, style, style == Italic);
        SendMessageW(editor_, SCI_STYLESETUNDERLINE, style, style == Link);
    }
    SendMessageW(editor_, SCI_SETWRAPMODE, settings_.wordWrap ? SC_WRAP_WORD : SC_WRAP_NONE, 0);
    updateLineNumberMargin();
}

// 调用语法高亮器计算全文字节级样式数组并一次性写入 Scintilla
void Application::restyleEditor() {
    const TabState* tab = activeTabPtr();
    if (!editor_ || !tab) return;
    styles_ = highlight(tab->document.utf8);
    if (!styles_.empty()) {
        SendMessageW(editor_, SCI_STARTSTYLING, 0, 0);
        SendMessageW(editor_, SCI_SETSTYLINGEX, styles_.size(), reinterpret_cast<LPARAM>(styles_.data()));
    }
    updateLineNumberMargin();
}

// 将当前文档推送至 Direct2D 预览视图重新排版，必要时保持滚动位置同步
void Application::refreshPreview() {
    const TabState* tab = activeTabPtr();
    if (!preview_ || !tab) return;
    previewView_.setFonts(resolveFontConfig(settings_.fonts));
    previewView_.setFontSizePt(settings_.fontSizePt);
    previewView_.setMarkdown(tab->document.utf8);
    if (settings_.syncScroll) {
        syncPreviewToEditor();
    }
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
    lineCount_ = std::max(1, static_cast<int>(SendMessageW(editor_, SCI_GETLINECOUNT, 0, 0)));
}

// 在底部居中显示自动消失的 Toast 通知浮层（2.4 秒后隐藏）
void Application::showToast(std::wstring_view message) {
    if (!toast_ || !window_) return;
    toastMessage_ = std::wstring(message);
    toastVisible_ = true;
    repositionToast();
    ShowWindow(toast_, SW_SHOWNOACTIVATE);
    InvalidateRect(toast_, nullptr, FALSE);
    UpdateWindow(toast_);
    KillTimer(window_, TIMER_TOAST);
    SetTimer(window_, TIMER_TOAST, 2400, nullptr);
}

void Application::hideToast() {
    toastVisible_ = false;
    KillTimer(window_, TIMER_TOAST);
    if (toast_) ShowWindow(toast_, SW_HIDE);
}

// ---------------------------------------------------------------------------
// 物理弹簧动画系统（侧栏导航、视图滑块、主题/语言/快捷键筛选/字体分类分段控件）
// 统一采用临界阻尼二阶弹簧 + QPC 自适应子步积分，保证高刷屏下流畅无抖动。
// ---------------------------------------------------------------------------

void Application::startNavAnimation(double targetPos) {
    navAnimTarget_ = std::clamp(targetPos, 0.0, 1.0);
    if (!window_ || !IsWindowVisible(window_)) {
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
        SetTimer(window_, TIMER_NAV_ANIM, 8, nullptr);
    }
}

void Application::stopNavAnimation() {
    if (navAnimActive_) {
        navAnimActive_ = false;
        if (window_) KillTimer(window_, TIMER_NAV_ANIM);
    }
    navAnimVel_ = 0.0;
}

void Application::stepNavAnimation() {
    if (!navAnimActive_ || !window_) {
        stopNavAnimation();
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(navAnimLastQpc_, now), 0.001, 0.033);
    navAnimLastQpc_ = now;

    // Critically damped Apple-style spring (snappy ~220ms glide with zero jitter)
    constexpr double kStiffness = 420.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (navAnimTarget_ - navAnimPos_) * kStiffness - navAnimVel_ * kDamping;
        navAnimVel_ += force * subDt;
        navAnimPos_ += navAnimVel_ * subDt;
    }

    if (std::abs(navAnimTarget_ - navAnimPos_) < 0.002 && std::abs(navAnimVel_) < 0.01) {
        navAnimPos_ = navAnimTarget_;
        stopNavAnimation();
    }

    bool invalidated = false;
    if (railNavCardRect_.right > railNavCardRect_.left) {
        RECT dirty = railNavCardRect_;
        InflateRect(&dirty, 2, 2);
        InvalidateRect(window_, &dirty, FALSE);
        invalidated = true;
    }
    if (railViewCardRect_.right > railViewCardRect_.left) {
        RECT dirty = railViewCardRect_;
        InflateRect(&dirty, 2, 2);
        InvalidateRect(window_, &dirty, FALSE);
        invalidated = true;
    }
    if (invalidated && !pageAnimActive_) {
        UpdateWindow(window_);
    }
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
        SetTimer(window_, TIMER_VIEW_ANIM, 8, nullptr);
    }
}

void Application::stopViewAnimation() {
    if (viewAnimActive_) {
        viewAnimActive_ = false;
        if (window_) KillTimer(window_, TIMER_VIEW_ANIM);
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

    constexpr double kStiffness = 420.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (viewAnimTarget_ - viewAnimPos_) * kStiffness - viewAnimVel_ * kDamping;
        viewAnimVel_ += force * subDt;
        viewAnimPos_ += viewAnimVel_ * subDt;
    }

    if (std::abs(viewAnimTarget_ - viewAnimPos_) < 0.002 && std::abs(viewAnimVel_) < 0.01) {
        viewAnimPos_ = viewAnimTarget_;
        stopViewAnimation();
    }

    if (railViewCardRect_.right > railViewCardRect_.left) {
        RECT dirty = railViewCardRect_;
        InflateRect(&dirty, 2, 2);
        InvalidateRect(window_, &dirty, FALSE);
        UpdateWindow(window_);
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
        SetTimer(settingsPage_, TIMER_THEME_ANIM, 8, nullptr);
    }
}

void Application::stopThemeAnimation() {
    if (themeAnimActive_) {
        themeAnimActive_ = false;
        if (settingsPage_) KillTimer(settingsPage_, TIMER_THEME_ANIM);
    }
    themeAnimVel_ = 0.0;
}

void Application::stepThemeAnimation() {
    if (!themeAnimActive_ || !settingsPage_) {
        stopThemeAnimation();
        return;
    }
    if (!IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        themeAnimPos_ = themeAnimTarget_;
        themeAnimFromIndex_ = static_cast<int>(settings_.themeMode);
        stopThemeAnimation();
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(themeAnimLastQpc_, now), 0.001, 0.033);
    themeAnimLastQpc_ = now;

    // Critically damped Apple-style spring matching sidebar view/nav transitions (~220ms glide)
    constexpr double kStiffness = 420.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (themeAnimTarget_ - themeAnimPos_) * kStiffness - themeAnimVel_ * kDamping;
        themeAnimVel_ += force * subDt;
        themeAnimPos_ += themeAnimVel_ * subDt;
    }

    if (std::abs(themeAnimTarget_ - themeAnimPos_) < 0.002 && std::abs(themeAnimVel_) < 0.01) {
        themeAnimPos_ = themeAnimTarget_;
        themeAnimFromIndex_ = static_cast<int>(settings_.themeMode);
        stopThemeAnimation();
    }

    if (settingsThemeSegRect_.right > settingsThemeSegRect_.left) {
        RECT dirty = settingsThemeSegRect_;
        InflateRect(&dirty, 4, 4);
        InvalidateRect(settingsPage_, &dirty, FALSE);
        UpdateWindow(settingsPage_);
    }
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
        SetTimer(settingsPage_, TIMER_LANG_ANIM, 8, nullptr);
    }
}

void Application::stopLangAnimation() {
    if (langAnimActive_) {
        langAnimActive_ = false;
        if (settingsPage_) KillTimer(settingsPage_, TIMER_LANG_ANIM);
    }
    langAnimVel_ = 0.0;
}

void Application::stepLangAnimation() {
    if (!langAnimActive_ || !settingsPage_) {
        stopLangAnimation();
        return;
    }
    if (!IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        langAnimPos_ = langAnimTarget_;
        langAnimFromIndex_ = static_cast<int>(settings_.languageMode);
        stopLangAnimation();
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(langAnimLastQpc_, now), 0.001, 0.033);
    langAnimLastQpc_ = now;

    // Critically damped Apple-style spring identical to Theme Mode segmented control (~220ms glide)
    constexpr double kStiffness = 420.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (langAnimTarget_ - langAnimPos_) * kStiffness - langAnimVel_ * kDamping;
        langAnimVel_ += force * subDt;
        langAnimPos_ += langAnimVel_ * subDt;
    }

    if (std::abs(langAnimTarget_ - langAnimPos_) < 0.002 && std::abs(langAnimVel_) < 0.01) {
        langAnimPos_ = langAnimTarget_;
        langAnimFromIndex_ = static_cast<int>(settings_.languageMode);
        stopLangAnimation();
    }

    if (settingsLangSegRect_.right > settingsLangSegRect_.left) {
        RECT dirty = settingsLangSegRect_;
        InflateRect(&dirty, 4, 4);
        InvalidateRect(settingsPage_, &dirty, FALSE);
        UpdateWindow(settingsPage_);
    }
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
        SetTimer(settingsPage_, TIMER_HK_FILTER_ANIM, 8, nullptr);
    }
}

void Application::stopHkFilterAnimation() {
    if (hkFilterAnimActive_) {
        hkFilterAnimActive_ = false;
        if (settingsPage_) KillTimer(settingsPage_, TIMER_HK_FILTER_ANIM);
    }
    hkFilterAnimVel_ = 0.0;
}

void Application::stepHkFilterAnimation() {
    if (!hkFilterAnimActive_ || !settingsPage_) {
        stopHkFilterAnimation();
        return;
    }
    if (!IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Hotkeys) {
        hkFilterAnimPos_ = hkFilterAnimTarget_;
        hkFilterAnimFromIndex_ = activeHotkeyFilterIndex();
        stopHkFilterAnimation();
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(hkFilterAnimLastQpc_, now), 0.001, 0.033);
    hkFilterAnimLastQpc_ = now;

    // Critically damped Apple-style spring matching Theme Mode segmented control (~220ms glide)
    constexpr double kStiffness = 420.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (hkFilterAnimTarget_ - hkFilterAnimPos_) * kStiffness - hkFilterAnimVel_ * kDamping;
        hkFilterAnimVel_ += force * subDt;
        hkFilterAnimPos_ += hkFilterAnimVel_ * subDt;
    }

    if (std::abs(hkFilterAnimTarget_ - hkFilterAnimPos_) < 0.002 && std::abs(hkFilterAnimVel_) < 0.01) {
        hkFilterAnimPos_ = hkFilterAnimTarget_;
        hkFilterAnimFromIndex_ = activeHotkeyFilterIndex();
        stopHkFilterAnimation();
    }

    if (settingsHkFilterSegRect_.right > settingsHkFilterSegRect_.left) {
        RECT dirty = settingsHkFilterSegRect_;
        InflateRect(&dirty, 4, 4);
        InvalidateRect(settingsPage_, &dirty, FALSE);
        UpdateWindow(settingsPage_);
    }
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
        SetTimer(settingsPage_, TIMER_FONT_CAT_ANIM, 8, nullptr);
    }
}

void Application::stopFontCatAnimation() {
    if (fontCatAnimActive_) {
        fontCatAnimActive_ = false;
        if (settingsPage_) KillTimer(settingsPage_, TIMER_FONT_CAT_ANIM);
    }
    fontCatAnimVel_ = 0.0;
}

void Application::stepFontCatAnimation() {
    if (!fontCatAnimActive_ || !settingsPage_) {
        stopFontCatAnimation();
        return;
    }
    if (!IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Fonts) {
        fontCatAnimPos_ = fontCatAnimTarget_;
        fontCatAnimFromIndex_ = static_cast<int>(fontCategory_);
        stopFontCatAnimation();
        return;
    }
    const LONGLONG now = qpcNow();
    const double dt = std::clamp(qpcSeconds(fontCatAnimLastQpc_, now), 0.001, 0.033);
    fontCatAnimLastQpc_ = now;

    constexpr double kStiffness = 420.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (fontCatAnimTarget_ - fontCatAnimPos_) * kStiffness - fontCatAnimVel_ * kDamping;
        fontCatAnimVel_ += force * subDt;
        fontCatAnimPos_ += fontCatAnimVel_ * subDt;
    }

    if (std::abs(fontCatAnimTarget_ - fontCatAnimPos_) < 0.002 && std::abs(fontCatAnimVel_) < 0.01) {
        fontCatAnimPos_ = fontCatAnimTarget_;
        fontCatAnimFromIndex_ = static_cast<int>(fontCategory_);
        stopFontCatAnimation();
    }

    if (settingsFontCatSegRect_.right > settingsFontCatSegRect_.left) {
        RECT dirty = settingsFontCatSegRect_;
        InflateRect(&dirty, 4, 4);
        InvalidateRect(settingsPage_, &dirty, FALSE);
        UpdateWindow(settingsPage_);
    }
}

// ---------------------------------------------------------------------------
// 字体设置应用与 Direct2D / DirectWrite 混合排版实时预览
// ---------------------------------------------------------------------------

std::wstring Application::activeFontSchemeLabel() const {
    return settings_.fonts.isAllDefault()
        ? tr(L"\u7CFB\u7EDF\u9ED8\u8BA4", L"System Default")
        : tr(L"\u81EA\u5B9A\u4E49", L"Custom");
}

// 持久化字体配置并同步刷新全局 UI 字体、Scintilla、预览视图及字体实时预览缓存
void Application::applyFontSettings(std::wstring_view toastMsg) {
    saveSettings(settings_);
    const ResolvedFonts rf = resolveFontConfig(settings_.fonts);
    px::setGlobalUiFonts(rf.zh, rf.en);
    if (window_) {
        createFonts(px::windowDpi(window_));
        for (auto& tab : tabs_) tab.cachedDpi = 0;
    }
    if (fontPreviewSurface_) fontPreviewSurface_->invalidate();
    if (editor_) {
        applyEditorTheme();
        restyleEditor();
    }
    if (preview_) {
        previewView_.setFonts(rf);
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

// 渲染字体设置子页的中英混排正文、代码块及 LaTeX 数学公式实时预览（命中缓存时直接 BitBlt）
void Application::paintFontLivePreview(HDC dc, const RECT& bounds, int dpi) {
    const int w = static_cast<int>(bounds.right - bounds.left);
    const int h = static_cast<int>(bounds.bottom - bounds.top);
    if (w <= 4 || h <= 4) return;

    if (!fontPreviewSurface_) {
        fontPreviewSurface_ = std::make_unique<FontPreviewSurface>();
    }
    auto& surf = *fontPreviewSurface_;

    const ResolvedFonts rf = resolveFontConfig(settings_.fonts);
    const COLORREF subBg = blendColor(palette_.cardBg, palette_.surfaceContainer, palette_.dark ? 0.42f : 0.38f);
    const COLORREF borderCol = blendColor(palette_.cardBg, palette_.outlineVariant, 0.72f);
    const COLORREF fgCol = palette_.onSurface;
    const COLORREF codeBg = palette_.codeSurface;
    const COLORREF codeFg = palette_.syntaxCode;
    const bool eng = isEnglishUi();

    const bool cacheHit = surf.valid &&
        surf.cachedW == w && surf.cachedH == h && surf.cachedDpi == dpi &&
        surf.cachedDark == palette_.dark && surf.cachedEng == eng &&
        surf.cachedFontSizePt == settings_.fontSizePt &&
        surf.cachedCardBg == palette_.cardBg && surf.cachedSubBg == subBg &&
        surf.cachedBorder == borderCol && surf.cachedFg == fgCol &&
        surf.cachedCodeBg == codeBg && surf.cachedCodeFg == codeFg &&
        surf.cachedFonts == rf;

    if (!cacheHit) {
        if (!surf.ensureResources(dc, w, h)) return;
        const RECT localRc{0, 0, w, h};
        if (FAILED(surf.dcTarget->BindDC(surf.memDc, &localRc))) return;

        auto toD2d = [](COLORREF c, float a = 1.0f) {
            return D2D1_COLOR_F{GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a};
        };

        const float s = std::max(96, dpi) / 96.0f;
        const float r = std::max(6.0f * s, px::dpiScaleF(apple::kSettingsCardRadiusDp - apple::kSettingsRowInsetDp, dpi));
        const float padX = 14.0f * s;
        const float contentW = std::max(40.0f, static_cast<float>(w) - padX * 2.0f);

        surf.dcTarget->BeginDraw();
        surf.dcTarget->Clear(toD2d(palette_.cardBg));

        // Rounded preview sub-surface inside Card 2
        const D2D1_ROUNDED_RECT bgRr{D2D1_RECT_F{0.5f, 0.5f, static_cast<float>(w) - 0.5f, static_cast<float>(h) - 0.5f}, r, r};
        surf.brush->SetColor(toD2d(subBg));
        surf.dcTarget->FillRoundedRectangle(&bgRr, surf.brush);
        surf.brush->SetColor(toD2d(borderCol, palette_.dark ? 0.55f : 0.70f));
        surf.dcTarget->DrawRoundedRectangle(&bgRr, surf.brush, 1.0f);

        // Clip text cleanly inside the sub-surface
        surf.dcTarget->PushAxisAlignedClip(
            D2D1_RECT_F{padX * 0.5f, 4.0f * s, static_cast<float>(w) - padX * 0.5f, static_cast<float>(h) - 4.0f * s},
            D2D1_ANTIALIAS_MODE_ALIASED);

        const float bodyPx = std::clamp(settings_.fontSizePt, 11, 15) * (std::max(96, dpi) / 72.0f) * 0.96f;
        const float codePx = bodyPx * 0.88f;
        const float mathPx = bodyPx * 1.04f;

        // Line 1: Mixed Chinese + English prose
        const std::wstring proseSample = eng
            ? L"Preview: Hello Markdown 2026, \u6625\u98CE\u62C2\u9762\u3002"
            : L"\u9884\u89C8\uFF1A\u6625\u98CE\u62C2\u9762\uFF0CHello Markdown 2026.";
        {
            IDWriteTextFormat* fmt = nullptr;
            if (SUCCEEDED(surf.dwriteFactory->CreateTextFormat(
                    rf.en.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL, bodyPx, px::systemDefaultLocaleName(), &fmt)) && fmt) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                applyFontFallback(surf.dwriteFactory, fmt, rf.zh);
                IDWriteTextLayout* tl = nullptr;
                if (SUCCEEDED(surf.dwriteFactory->CreateTextLayout(
                        proseSample.c_str(), static_cast<UINT32>(proseSample.size()), fmt, contentW, 40.0f * s, &tl)) && tl) {
                    applyMixedScriptFonts(tl, proseSample, 0, rf.en, rf.zh);
                    surf.brush->SetColor(toD2d(fgCol));
                    surf.dcTarget->DrawTextLayout(D2D1_POINT_2F{padX, 11.0f * s}, tl, surf.brush);
                    tl->Release();
                }
                fmt->Release();
            }
        }

        // Line 2: Code font + Chinese comment inside a subtle code pill strip
        const std::wstring codeSample = eng
            ? L"const auto sum = compute(n); // Code & \u4E2D\u6587\u6CE8\u91CA"
            : L"const auto sum = compute(n); // \u4EE3\u7801\u4E0E\u4E2D\u6587\u6CE8\u91CA";
        {
            const float stripTop = 41.0f * s;
            const float stripH = 26.0f * s;
            const float pillR = 6.0f * s;
            const D2D1_ROUNDED_RECT codeRr{
                D2D1_RECT_F{padX, stripTop, static_cast<float>(w) - padX, stripTop + stripH}, pillR, pillR};
            surf.brush->SetColor(toD2d(codeBg));
            surf.dcTarget->FillRoundedRectangle(&codeRr, surf.brush);

            IDWriteTextFormat* fmt = nullptr;
            if (SUCCEEDED(surf.dwriteFactory->CreateTextFormat(
                    rf.code.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL, codePx, px::systemDefaultLocaleName(), &fmt)) && fmt) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                applyFontFallback(surf.dwriteFactory, fmt, rf.zh);
                IDWriteTextLayout* tl = nullptr;
                if (SUCCEEDED(surf.dwriteFactory->CreateTextLayout(
                        codeSample.c_str(), static_cast<UINT32>(codeSample.size()), fmt,
                        std::max(20.0f, contentW - 16.0f * s), stripH, &tl)) && tl) {
                    applyMixedScriptFonts(tl, codeSample, 0, rf.code, rf.zh);
                    surf.brush->SetColor(toD2d(codeFg));
                    surf.dcTarget->DrawTextLayout(D2D1_POINT_2F{padX + 8.0f * s, stripTop}, tl, surf.brush);
                    tl->Release();
                }
                fmt->Release();
            }
        }

        // Line 3: 2D LaTeX Math Formula rendered via our live MathBox engine
        {
            const auto mathBox = layoutLatexMath(
                L"f(x) = \\sum_{k=1}^{n} \\frac{\\alpha_k x^k}{k!} + \\int_{0}^{\\pi} \\sin(t)\\,dt",
                surf.dwriteFactory, mathPx, false, s, &rf);
            if (mathBox) {
                const float bandTop = 73.0f * s;
                const float bandBot = static_cast<float>(h) - 8.0f * s;
                const float bandH = std::max(10.0f, bandBot - bandTop);
                const float originY = bandTop + (bandH - mathBox->height()) * 0.5f + mathBox->ascent;
                mathBox->draw(surf.dcTarget, surf.brush, padX, originY, toD2d(fgCol));
            }
        }

        surf.dcTarget->PopAxisAlignedClip();
        const HRESULT endHr = surf.dcTarget->EndDraw();
        if (endHr == D2DERR_RECREATE_TARGET) {
            if (surf.brush) { surf.brush->Release(); surf.brush = nullptr; }
            if (surf.dcTarget) { surf.dcTarget->Release(); surf.dcTarget = nullptr; }
            return;
        }

        // Force opaque alpha channel so BitBlt onto alpha-aware Win11 Acrylic backbuffer never punches holes
        GdiFlush();
        auto* pixels = static_cast<uint32_t*>(surf.bits);
        for (int row = 0; row < h; ++row) {
            uint32_t* pxRow = pixels + static_cast<size_t>(row) * static_cast<size_t>(surf.capW);
            for (int col = 0; col < w; ++col) {
                pxRow[col] |= 0xFF000000u;
            }
        }

        surf.valid = true;
        surf.cachedW = w;
        surf.cachedH = h;
        surf.cachedDpi = dpi;
        surf.cachedDark = palette_.dark;
        surf.cachedEng = eng;
        surf.cachedFontSizePt = settings_.fontSizePt;
        surf.cachedCardBg = palette_.cardBg;
        surf.cachedSubBg = subBg;
        surf.cachedBorder = borderCol;
        surf.cachedFg = fgCol;
        surf.cachedCodeBg = codeBg;
        surf.cachedCodeFg = codeFg;
        surf.cachedFonts = rf;
    }

    if (surf.valid && surf.memDc) {
        BitBlt(dc, bounds.left, bounds.top, w, h, surf.memDc, 0, 0, SRCCOPY);
    }
}

// ---------------------------------------------------------------------------
// 设置子页离屏快照滑动转场与开关弹性拉伸动画
// ---------------------------------------------------------------------------

// 分别渲染设置根页与目标子页到离屏位图，供 push/pop 滑动过渡合成使用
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

    // Snapshot 1: Settings Root
    settingsSubPage_ = SettingsSubPage::Root;
    settingsScrollY_ = std::max(0, rootScrollY);
    layoutSettings(client);
    const int clampedRoot = std::clamp(settingsScrollY_, 0, settingsMaxScroll());
    if (clampedRoot != settingsScrollY_) {
        settingsScrollY_ = clampedRoot;
        layoutSettings(client);
    }
    HDC rdc = settingsRootSnap_.begin(refDc, client.right, client.bottom, client, acrylicBackdrop_);
    paintSettings(rdc, client);
    settingsRootSnap_.finish();

    // Snapshot 2: Target Sub-page (Color Scheme or Shortcuts)
    settingsSubPage_ = subPage;
    settingsScrollY_ = std::max(0, subScrollY);
    layoutSettings(client);
    const int clampedSub = std::clamp(settingsScrollY_, 0, settingsMaxScroll());
    if (clampedSub != settingsScrollY_) {
        settingsScrollY_ = clampedSub;
        layoutSettings(client);
    }
    HDC sdc = settingsSubSnap_.begin(refDc, client.right, client.bottom, client, acrylicBackdrop_);
    paintSettings(sdc, client);
    settingsSubSnap_.finish();

    ReleaseDC(settingsPage_, refDc);

    settingsSnapW_ = client.right;
    settingsSnapH_ = client.bottom;

    settingsSubPage_ = savedPage;
    settingsScrollY_ = savedScroll;
    settingsHoverId_ = savedHover;
    settingsPressId_ = savedPress;
    return true;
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
        SetTimer(settingsPage_, TIMER_SUBPAGE_ANIM, 8, nullptr);
    }
}

void Application::stopSubPageAnimation(bool snapToTarget) {
    if (subPageAnimActive_) {
        subPageAnimActive_ = false;
        if (settingsPage_) KillTimer(settingsPage_, TIMER_SUBPAGE_ANIM);
    }
    if (snapToTarget) {
        subPageAnimPos_ = subPageAnimTarget_;
    }
    subPageAnimVel_ = 0.0;
    settingsRootSnap_.reset();
    settingsSubSnap_.reset();
    settingsSnapW_ = 0;
    settingsSnapH_ = 0;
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

    // Critically damped Apple-style navigation push/pop spring (~320ms smooth glide, zero overshoot)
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
    UpdateWindow(settingsPage_);
}

// 综合开关按压形变与滑动速度，计算 Apple 风格胶囊滑块的动态拉伸系数 [0, 1]
float Application::switchStretchFactor(const SwitchAnimState& anim) {
    const float p = std::clamp(static_cast<float>(anim.pressPos), 0.0f, 1.0f);
    // Subtle velocity-coupled kinetic elongation during glide (peaks ~0.55 mid-flight)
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
        SetTimer(settingsPage_, TIMER_SWITCH_ANIM, 8, nullptr);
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
    // Reset frame clock after synchronous command work (e.g. SCI_SETWRAPMODE / toast) so frame 1 never jumps.
    if (switchAnimActive_) {
        switchAnimLastQpc_ = qpcNow();
    } else {
        ensureSwitchAnimTimer();
    }
}

void Application::setSwitchPressedState(int activePressId) {
    const double nextWrapPress = (activePressId == static_cast<int>(ID_WRAP_TOGGLE)) ? 1.0 : 0.0;
    const double nextSyncPress = (activePressId == static_cast<int>(ID_SYNC_TOGGLE)) ? 1.0 : 0.0;
    if (wrapSwitchAnim_.pressTarget == nextWrapPress && syncSwitchAnim_.pressTarget == nextSyncPress) {
        return;
    }
    wrapSwitchAnim_.pressTarget = nextWrapPress;
    syncSwitchAnim_.pressTarget = nextSyncPress;
    if (!settingsPage_ || !IsWindowVisible(settingsPage_) || settingsSubPage_ != SettingsSubPage::Root) {
        wrapSwitchAnim_.pressPos = wrapSwitchAnim_.pressTarget;
        wrapSwitchAnim_.pressVel = 0.0;
        syncSwitchAnim_.pressPos = syncSwitchAnim_.pressTarget;
        syncSwitchAnim_.pressVel = 0.0;
        return;
    }
    ensureSwitchAnimTimer();
}

void Application::stopSwitchAnimations(bool snapToTarget) {
    if (switchAnimActive_) {
        switchAnimActive_ = false;
        if (settingsPage_) KillTimer(settingsPage_, TIMER_SWITCH_ANIM);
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

    // Apple-style organic spring for switch toggle (~240ms glide with gentle micro-settle)
    // and critically damped spring for smooth tactile press elongation (~140ms).
    constexpr double kPosStiffness = 360.0;
    constexpr double kPosDamping = 32.0;
    constexpr double kPressStiffness = 440.0;
    constexpr double kPressDamping = 42.0;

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

    if (!anyRunning) {
        switchAnimActive_ = false;
        KillTimer(settingsPage_, TIMER_SWITCH_ANIM);
    }

    bool invalidated = false;
    if (wrapDirty && settingsWrapSwitchRect_.right > settingsWrapSwitchRect_.left) {
        RECT dirty = settingsWrapSwitchRect_;
        InflateRect(&dirty, 4, 4);
        InvalidateRect(settingsPage_, &dirty, FALSE);
        invalidated = true;
    }
    if (syncDirty && settingsSyncSwitchRect_.right > settingsSyncSwitchRect_.left) {
        RECT dirty = settingsSyncSwitchRect_;
        InflateRect(&dirty, 4, 4);
        InvalidateRect(settingsPage_, &dirty, FALSE);
        invalidated = true;
    }
    if (invalidated) {
        UpdateWindow(settingsPage_);
    }
}

// ---------------------------------------------------------------------------
// 主页面（编辑区 <-> 设置页）离屏快照捕获、共享轴转场动画与页面/视图切换
// 转场期间隐藏原生子窗口，利用捕获的离屏快照执行纵向位移 + 对称交叉淡入淡出。
// ---------------------------------------------------------------------------

// 通过 WM_PRINT + WM_PRINTCLIENT 将子窗口（含滚动条与 D2D/DW 内容）抓取到目标 DC 并强制不透明 Alpha
void Application::captureChildIntoDc(HWND child, HDC refDc, HDC targetDc, const RECT& childRect, COLORREF fallbackBg) {
    if (!child || !IsWindow(child) || !refDc || !targetDc) return;
    const int w = static_cast<int>(childRect.right - childRect.left);
    const int h = static_cast<int>(childRect.bottom - childRect.top);
    if (w <= 0 || h <= 0) return;

    HDC scratchDc = CreateCompatibleDC(refDc);
    if (!scratchDc) return;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down 32bpp B8G8R8A8
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(scratchDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp && bits) {
        HGDIOBJ oldBmp = SelectObject(scratchDc, bmp);

        // Fill with cardBg so scrollbar edges or unprinted strips blend seamlessly into the card
        const RECT fullRc{0, 0, w, h};
        const COLORREF prevBk = SetBkColor(scratchDc, fallbackBg);
        ExtTextOutW(scratchDc, 0, 0, ETO_OPAQUE, &fullRc, nullptr, 0, nullptr);
        SetBkColor(scratchDc, prevBk);

        // Print non-client (scrollbars) first, then explicitly print client content so both
        // visible and currently-hidden DirectWriteDC / Direct2D child windows render reliably.
        SendMessageW(child, WM_PRINT, reinterpret_cast<WPARAM>(scratchDc), PRF_NONCLIENT);
        SendMessageW(child, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(scratchDc), PRF_CLIENT);

        GdiFlush();
        auto* pixels = static_cast<uint32_t*>(bits);
        const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < count; ++i) {
            pixels[i] |= 0xFF000000u;
        }

        BitBlt(targetDc, childRect.left, childRect.top, w, h, scratchDc, 0, 0, SRCCOPY);
        GdiFlush();

        SelectObject(scratchDc, oldBmp);
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(scratchDc);
}

bool Application::captureEditPageSnapshot(HDC refDc, const RECT& client, const RECT& pageRect) {
    if (!window_ || !refDc || client.right <= 0 || client.bottom <= 0) return false;
    if (pageRect.right <= pageRect.left || pageRect.bottom <= pageRect.top) return false;

    const int savedHover = hoveredId_;
    const int savedPress = pressedId_;
    const bool savedSplitHover = splitHovered_;
    const bool savedDraggingSplit = draggingSplit_;
    hoveredId_ = 0;
    pressedId_ = 0;
    splitHovered_ = false;
    draggingSplit_ = false;

    const int dpi = px::windowDpi(window_);
    HDC edc = pageEditSnap_.begin(refDc, client.right, client.bottom, pageRect, acrylicBackdrop_);
    if (!edc) {
        hoveredId_ = savedHover;
        pressedId_ = savedPress;
        splitHovered_ = savedSplitHover;
        draggingSplit_ = savedDraggingSplit;
        return false;
    }

    if (acrylicBackdrop_) {
        px::clearTransparent(edc, pageRect);
    } else {
        px::fillSolid(edc, pageRect, palette_.canvasBg);
    }

    if (formatBarRect_.right > formatBarRect_.left) {
        paintFormatBar(edc, dpi);
    }
    paintWorkspaceCards(edc, dpi, pageRect);
    GdiFlush();

    auto capturePane = [&](HWND child) {
        if (!child || !IsWindow(child)) return;
        RECT cr{};
        if (!GetWindowRect(child, &cr)) return;
        MapWindowPoints(HWND_DESKTOP, window_, reinterpret_cast<POINT*>(&cr), 2);
        if (cr.right <= cr.left || cr.bottom <= cr.top) return;
        captureChildIntoDc(child, refDc, edc, cr, palette_.cardBg);
        pageEditSnap_.makeRectOpaque(cr);
    };

    if (settings_.viewMode != ViewMode::Preview) {
        capturePane(editor_);
    }
    if (settings_.viewMode != ViewMode::Editor) {
        capturePane(preview_);
    }

    pageEditSnap_.finish();

    hoveredId_ = savedHover;
    pressedId_ = savedPress;
    splitHovered_ = savedSplitHover;
    draggingSplit_ = savedDraggingSplit;
    return pageEditSnap_.hasContent();
}

bool Application::captureSettingsPageSnapshot(HDC refDc, const RECT& settingsRect) {
    if (!settingsPage_ || !refDc) return false;
    const int sw = static_cast<int>(settingsRect.right - settingsRect.left);
    const int sh = static_cast<int>(settingsRect.bottom - settingsRect.top);
    if (sw <= 0 || sh <= 0) return false;

    const RECT sc{0, 0, sw, sh};
    HDC sdc = pageSettingsSnap_.begin(refDc, sw, sh, sc, acrylicBackdrop_);
    if (!sdc) return false;
    paintSettings(sdc, sc);
    pageSettingsSnap_.finish();

    pageSettingsSnapX_ = settingsRect.left;
    pageSettingsSnapY_ = settingsRect.top;
    pageSettingsSnapW_ = sw;
    pageSettingsSnapH_ = sh;
    return pageSettingsSnap_.hasContent();
}

// 捕获编辑区与设置页两张离屏快照，为编辑 <-> 设置页面切换动画做准备
bool Application::capturePageTransitionSnapshots(const RECT& client, bool toSettings) {
    if (!window_ || !settingsPage_ || client.right <= 0 || client.bottom <= 0) return false;
    const RECT pageRect{
        std::max(0, workLeft_ - 2),
        topBarRect_.bottom,
        client.right,
        client.bottom
    };
    if (pageRect.right <= pageRect.left + 16 || pageRect.bottom <= pageRect.top + 16) return false;

    HDC refDc = GetDC(window_);
    if (!refDc) return false;

    const int th = topBarRect_.bottom;
    const RECT nextSettings{
        workLeft_,
        th,
        workLeft_ + std::max(100, workRight_ - workLeft_),
        th + std::max(100, static_cast<int>(client.bottom) - th)
    };

    bool editOk = false;
    bool settingsOk = false;

    if (toSettings) {
        // 1. Capture live Edit workspace while its layout and child panes are current
        editOk = captureEditPageSnapshot(refDc, client, pageRect);

        // 2. Prepare Settings Root (scroll 0) at target geometry without showing it, then capture
        settingsSubPage_ = SettingsSubPage::Root;
        settingsScrollY_ = 0;
        settingsRootScrollY_ = 0;
        settingsHoverId_ = 0;
        settingsPressId_ = 0;
        draggingSettingsScroll_ = false;
        settingsLayoutValid_ = false;

        if (!rectEqual(nextSettings, lastSettingsRect_)) {
            lastSettingsRect_ = nextSettings;
            SetWindowPos(settingsPage_, nullptr, nextSettings.left, nextSettings.top,
                nextSettings.right - nextSettings.left, nextSettings.bottom - nextSettings.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }
        RECT sc{};
        GetClientRect(settingsPage_, &sc);
        layoutSettings(sc);
        settingsOk = captureSettingsPageSnapshot(refDc, nextSettings);

        ReleaseDC(window_, refDc);

        if (!editOk || !settingsOk) {
            pageEditSnap_.reset();
            pageSettingsSnap_.reset();
            return false;
        }

        // 3. Switch logical state to Settings and hide all child windows during animation
        settingsPageVisible_ = true;
        capturingPageSnap_ = true;
        layout();
        capturingPageSnap_ = false;
        if (editor_ && IsWindowVisible(editor_)) ShowWindow(editor_, SW_HIDE);
        if (preview_ && IsWindowVisible(preview_)) ShowWindow(preview_, SW_HIDE);
        if (settingsPage_ && IsWindowVisible(settingsPage_)) ShowWindow(settingsPage_, SW_HIDE);

        pageSnapClientW_ = client.right;
        pageSnapClientH_ = client.bottom;
        pageSnapRect_ = pageRect;
        return true;
    }

    // Returning from Settings -> Edit:
    // 1. Capture the currently displayed Settings view (preserving active sub-page & scroll offset)
    settingsHoverId_ = 0;
    settingsPressId_ = 0;
    draggingSettingsScroll_ = false;
    if (!rectEqual(nextSettings, lastSettingsRect_)) {
        lastSettingsRect_ = nextSettings;
        SetWindowPos(settingsPage_, nullptr, nextSettings.left, nextSettings.top,
            nextSettings.right - nextSettings.left, nextSettings.bottom - nextSettings.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }
    RECT sc{};
    GetClientRect(settingsPage_, &sc);
    if (!settingsLayoutValid_) {
        layoutSettings(sc);
    }
    settingsOk = captureSettingsPageSnapshot(refDc, nextSettings);

    // 2. Reset Settings state, lay out Edit panes at current size while keeping all children hidden
    settingsSubPage_ = SettingsSubPage::Root;
    settingsScrollY_ = 0;
    settingsRootScrollY_ = 0;
    settingsLayoutValid_ = false;
    settingsPageVisible_ = false;
    capturingPageSnap_ = true;
    layout();
    capturingPageSnap_ = false;
    if (settings_.viewMode != ViewMode::Editor) {
        refreshPreview();
    }
    if (editor_ && IsWindowVisible(editor_)) ShowWindow(editor_, SW_HIDE);
    if (preview_ && IsWindowVisible(preview_)) ShowWindow(preview_, SW_HIDE);
    if (settingsPage_ && IsWindowVisible(settingsPage_)) ShowWindow(settingsPage_, SW_HIDE);

    // 3. Capture newly laid-out Edit page offscreen
    editOk = captureEditPageSnapshot(refDc, client, pageRect);

    ReleaseDC(window_, refDc);

    if (!editOk || !settingsOk) {
        pageEditSnap_.reset();
        pageSettingsSnap_.reset();
        return false;
    }

    pageSnapClientW_ = client.right;
    pageSnapClientH_ = client.bottom;
    pageSnapRect_ = pageRect;
    return true;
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
        SetTimer(window_, TIMER_PAGE_ANIM, 8, nullptr);
    }
}

void Application::stopPageAnimation(bool snapToTarget, bool restoreVisibility) {
    const bool wasActive = pageAnimActive_;
    if (pageAnimActive_) {
        pageAnimActive_ = false;
        if (window_) KillTimer(window_, TIMER_PAGE_ANIM);
    }
    if (snapToTarget) {
        pageAnimPos_ = pageAnimTarget_;
    }
    pageAnimVel_ = 0.0;
    pageEditSnap_.reset();
    pageSettingsSnap_.reset();
    pageSnapClientW_ = 0;
    pageSnapClientH_ = 0;
    pageSnapRect_ = RECT{0, 0, 0, 0};
    pageSettingsSnapX_ = 0;
    pageSettingsSnapY_ = 0;
    pageSettingsSnapW_ = 0;
    pageSettingsSnapH_ = 0;

    if (wasActive && restoreVisibility && window_ && IsWindow(window_)) {
        if (settingsPageVisible_) {
            if (editor_ && IsWindowVisible(editor_)) ShowWindow(editor_, SW_HIDE);
            if (preview_ && IsWindowVisible(preview_)) ShowWindow(preview_, SW_HIDE);
            if (settingsPage_) {
                RECT sc{};
                GetClientRect(settingsPage_, &sc);
                if (!settingsLayoutValid_) layoutSettings(sc);
                if (!IsWindowVisible(settingsPage_)) ShowWindow(settingsPage_, SW_SHOW);
                InvalidateRect(settingsPage_, nullptr, FALSE);
                if (GetActiveWindow() == window_) SetFocus(settingsPage_);
            }
        } else {
            if (settingsPage_ && IsWindowVisible(settingsPage_)) ShowWindow(settingsPage_, SW_HIDE);
            const bool showEditor = settings_.viewMode != ViewMode::Preview;
            const bool showPreview = settings_.viewMode != ViewMode::Editor;
            if (editor_) {
                if (showEditor && !IsWindowVisible(editor_)) ShowWindow(editor_, SW_SHOW);
                else if (!showEditor && IsWindowVisible(editor_)) ShowWindow(editor_, SW_HIDE);
            }
            if (preview_) {
                if (showPreview && !IsWindowVisible(preview_)) ShowWindow(preview_, SW_SHOW);
                else if (!showPreview && IsWindowVisible(preview_)) ShowWindow(preview_, SW_HIDE);
            }
            if (showEditor && editor_ && GetActiveWindow() == window_) {
                SetFocus(editor_);
            }
        }
        InvalidateRect(window_, nullptr, FALSE);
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

    // Critically damped Apple/Material-You spring (~300ms silky glide, zero overshoot)
    constexpr double kStiffness = 380.0;
    constexpr double kDamping = 39.0;
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (pageAnimTarget_ - pageAnimPos_) * kStiffness - pageAnimVel_ * kDamping;
        pageAnimVel_ += force * subDt;
        pageAnimPos_ += pageAnimVel_ * subDt;
    }

    if (std::abs(pageAnimTarget_ - pageAnimPos_) < 0.002 && std::abs(pageAnimVel_) < 0.01) {
        stopPageAnimation(true, true);
        UpdateWindow(window_);
        if (settingsPageVisible_) {
            if (settingsPage_ && IsWindowVisible(settingsPage_)) UpdateWindow(settingsPage_);
        } else {
            if (editor_ && IsWindowVisible(editor_)) UpdateWindow(editor_);
            if (preview_ && IsWindowVisible(preview_)) UpdateWindow(preview_);
        }
        return;
    }

    if (pageSnapRect_.right > pageSnapRect_.left && pageSnapRect_.bottom > pageSnapRect_.top) {
        InvalidateRect(window_, &pageSnapRect_, FALSE);
    } else {
        InvalidateRect(window_, nullptr, FALSE);
    }
    UpdateWindow(window_);
}

// 绘制主页面纵向共享轴滑移与交叉淡入淡出转场帧
void Application::paintPageTransition(HDC dc, const RECT&, const RECT& dirty) {
    const int dpi = px::windowDpi(window_);
    const int pageW = static_cast<int>(pageSnapRect_.right - pageSnapRect_.left);
    const int pageH = static_cast<int>(pageSnapRect_.bottom - pageSnapRect_.top);
    if (pageW <= 0 || pageH <= 0) return;

    RECT clipRect{};
    if (!IntersectRect(&clipRect, &pageSnapRect_, &dirty)) return;

    const double t = std::clamp(pageAnimPos_, 0.0, 1.0);
    // Subtle vertical shared-axis glide matching the Edit (top) <-> Settings (bottom) rail direction
    const double slideY = std::clamp(static_cast<double>(pageH) * 0.045,
        static_cast<double>(px::dpiScale(20, dpi)),
        static_cast<double>(px::dpiScale(36, dpi)));

    const int editOffsetY = -static_cast<int>(std::lround(slideY * t));
    const int settingsOffsetY = static_cast<int>(std::lround(slideY * (1.0 - t)));

    // Symmetric, mid-flight-reversible fade-through curves: outgoing clears cleanly to minimize
    // dense-text overlap at midpoint, while incoming reaches full opacity shortly before spring
    // settle so swapping in the live child controls produces zero opacity jump.
    const double editAlphaF = std::clamp((0.68 - t) / 0.60, 0.0, 1.0);
    const double settingsAlphaF = std::clamp((t - 0.32) / 0.60, 0.0, 1.0);
    const BYTE editAlpha = static_cast<BYTE>(std::lround(editAlphaF * 255.0));
    const BYTE settingsAlpha = static_cast<BYTE>(std::lround(settingsAlphaF * 255.0));

    auto drawEdit = [&]() {
        if (editAlpha > 0) {
            pageEditSnap_.compositeSubRectOnto(
                dc, clipRect,
                pageSnapRect_.left, pageSnapRect_.top + editOffsetY,
                pageSnapRect_.left, pageSnapRect_.top,
                pageW, pageH,
                editAlpha);
        }
    };
    auto drawSettings = [&]() {
        if (settingsAlpha > 0) {
            pageSettingsSnap_.compositeSubRectOnto(
                dc, clipRect,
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

// 切换编辑页与设置页（支持动画中途平滑反向及非动画即时切换）
void Application::showPage(bool settings, bool animate) {
    if (settingsPageVisible_ == settings) return;

    RECT client{};
    const bool validClient = window_ && GetClientRect(window_, &client) &&
        client.right > 0 && client.bottom > 0;

    // Smoothly reverse mid-flight if a page transition is already active at the same window size
    if (animate && pageAnimActive_ && validClient &&
        pageSnapClientW_ == client.right && pageSnapClientH_ == client.bottom) {
        bool snapsOk = pageSettingsSnap_.hasContent();
        if (snapsOk && !pageEditSnap_.hasContent()) {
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
                stopLangAnimation();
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
                settingsLayoutValid_ = false;
            }
            settingsPageVisible_ = settings;
            startNavAnimation(settings ? 1.0 : 0.0);
            layout();
            startPageAnimation(settings ? 1.0 : 0.0);
            InvalidateRect(window_, &pageSnapRect_, FALSE);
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
        stopLangAnimation();
        stopHkFilterAnimation();
        stopFontCatAnimation();
        stopSwitchAnimations(true);
        cancelSettingsSmoothScroll();
    }
    stopSubPageAnimation(true);
    subPageAnimPos_ = 0.0;
    subPageAnimTarget_ = 0.0;

    const bool canAnimate = animate && validClient && IsWindowVisible(window_) && !IsIconic(window_) &&
        settingsPage_ && client.right > workLeft_ + 20 && client.bottom > topBarRect_.bottom + 20;

    if (canAnimate && capturePageTransitionSnapshots(client, settings)) {
        pageAnimPos_ = settings ? 0.0 : 1.0;
        pageAnimVel_ = 0.0;
        startNavAnimation(settings ? 1.0 : 0.0);
        startPageAnimation(settings ? 1.0 : 0.0);
        InvalidateRect(window_, nullptr, FALSE);
        UpdateWindow(window_);
        return;
    }

    settingsPageVisible_ = settings;
    settingsSubPage_ = SettingsSubPage::Root;
    settingsScrollY_ = 0;
    settingsRootScrollY_ = 0;
    settingsHoverId_ = 0;
    settingsPressId_ = 0;
    draggingSettingsScroll_ = false;
    settingsLayoutValid_ = false;
    pageAnimPos_ = settings ? 1.0 : 0.0;
    pageAnimTarget_ = pageAnimPos_;
    pageAnimVel_ = 0.0;
    startNavAnimation(settings ? 1.0 : 0.0);
    layout();
    if (!settings) {
        refreshPreview();
        if (settings_.viewMode != ViewMode::Preview) SetFocus(editor_);
    } else if (settingsPage_) {
        SetFocus(settingsPage_);
    }
}

// 切换设置子页（根页 / 配色 / 字体 / 快捷键），保留根页滚动位置并触发滑动转场
void Application::setSettingsSubPage(SettingsSubPage subPage) {
    if (settingsSubPage_ == subPage) return;
    cancelHotkeyRecording(false);
    cancelSettingsSmoothScroll();
    if (themeAnimActive_) {
        themeAnimPos_ = themeAnimTarget_;
        themeAnimFromIndex_ = static_cast<int>(settings_.themeMode);
        stopThemeAnimation();
    }
    if (langAnimActive_) {
        langAnimPos_ = langAnimTarget_;
        langAnimFromIndex_ = static_cast<int>(settings_.languageMode);
        stopLangAnimation();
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

// 切换源码 / 双栏 / 预览视图模式，保存配置并驱动侧栏滑块动画
void Application::setViewMode(ViewMode mode) {
    const bool wasSettings = settingsPageVisible_;
    if (mode != ViewMode::Preview) {
        lastEditViewMode_ = mode;
    }
    const bool modeChanged = (settings_.viewMode != mode);
    if (!wasSettings && !modeChanged) return;
    if (modeChanged) {
        settings_.viewMode = mode;
        saveSettings(settings_);
        startViewAnimation(viewModeToAnimPos(mode));
    }
    if (wasSettings) {
        if (pageAnimActive_ && modeChanged) {
            pageEditSnap_.reset();
        }
        showPage(false);
        return;
    }
    if (pageAnimActive_) {
        stopPageAnimation(true, true);
    }
    layout();
    if (mode != ViewMode::Editor) refreshPreview();
    if (mode != ViewMode::Preview) SetFocus(editor_);
}

// 在阅读预览模式与上一次使用的编辑模式（源码/双栏）之间快速切换
void Application::toggleReadingView() {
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

// ---------------------------------------------------------------------------
// 快捷键录制、冲突检测与全局键盘分发
// ---------------------------------------------------------------------------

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
    std::wstring err;
    if (!hotkeys_.saveToFile(hotkeysPath_, &err)) {
        showToast(std::wstring(tr(L"\u65E0\u6CD5\u5199\u5165\u5B89\u88C5\u76EE\u5F55 hotkeys.json\uFF1A", L"Failed to write hotkeys.json: ")) + err);
        return false;
    }
    return true;
}

// 录制模式下的按键拦截：实时预览修饰键、Esc 取消、Backspace/Delete 解绑、校验并写入新组合键
bool Application::handleHotkeyRecordMessage(const MSG& msg) {
    if (recordingAction_ == HotkeyAction::None) return false;
    if (!window_ || !settingsPageVisible_ || settingsSubPage_ != SettingsSubPage::Hotkeys) {
        cancelHotkeyRecording(false);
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
    if (vk == VK_PROCESSKEY) return false;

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

    // Ignore auto-repeat while holding down a key
    if ((msg.lParam & 0x40000000) != 0) return true;

    const bool eng = isEnglishUi();
    const HotkeyAction target = recordingAction_;
    const std::wstring targetLabel = HotkeyManager::actionLabel(target, eng);

    // Bare Escape cancels recording cleanly
    if (vk == VK_ESCAPE && mods == kModNone) {
        cancelHotkeyRecording(true);
        return true;
    }

    // Bare Backspace or Delete clears/unbinds the command's hotkey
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

// 全局快捷键消息拦截：处理设置页 Esc 返回，并匹配当前上下文可执行的快捷键命令
bool Application::dispatchHotkeyMessage(const MSG& msg) {
    if (msg.message != WM_KEYDOWN && msg.message != WM_SYSKEYDOWN) return false;
    if (!window_ || (msg.hwnd != window_ && !IsChild(window_, msg.hwnd))) return false;

    const uint16_t vk = static_cast<uint16_t>(msg.wParam);
    if (vk == VK_PROCESSKEY || HotkeyManager::isModifierVk(vk)) return false;

    uint8_t mods = kModNone;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= kModCtrl;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) mods |= kModAlt;
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) mods |= kModShift;

    // Escape: return from Settings sub-page to Settings root, or close Settings page
    if (vk == VK_ESCAPE && mods == kModNone && settingsPageVisible_) {
        if (settingsSubPage_ != SettingsSubPage::Root) {
            setSettingsSubPage(SettingsSubPage::Root);
        } else {
            showPage(false);
        }
        return true;
    }

    const KeyChord chord{mods, vk};
    if (!HotkeyManager::isValidChord(chord)) return false;

    const auto matches = hotkeys_.matchChord(chord);
    if (matches.empty()) return false;

    const bool isRepeat = (msg.lParam & 0x40000000) != 0;
    const bool editorBlocked = settingsPageVisible_ || settings_.viewMode == ViewMode::Preview;

    // Pick the first executable match (prefer non-editor-only action when editor isn't active)
    HotkeyAction chosen = HotkeyAction::None;
    for (HotkeyAction act : matches) {
        const HotkeySpec* sp = HotkeyManager::specFor(act);
        if (!sp) continue;
        if (sp->editorOnly && editorBlocked) continue;
        chosen = act;
        break;
    }
    if (chosen == HotkeyAction::None) {
        // An editor-only hotkey was pressed while on Settings or Preview: consume silently so it
        // doesn't beep or leak an Alt/Ctrl keystroke to a non-editor view.
        return true;
    }

    const HotkeySpec* sp = HotkeyManager::specFor(chosen);
    if (isRepeat && sp && !sp->allowRepeat) {
        return true;
    }

    executeHotkeyAction(chosen);
    return true;
}

// 将抽象 HotkeyAction 分发至具体命令、编辑操作或 Markdown 格式化动作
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
            activateTab(idx, /*exitSettings=*/true);
        }
        break;
    }
    case HotkeyAction::TabLast:
        if (!tabs_.empty()) {
            activateTab(static_cast<int>(tabs_.size()) - 1, /*exitSettings=*/true);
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
            settings_.fontSizePt = 12;
            saveSettings(settings_);
            applyEditorTheme();
            restyleEditor();
            refreshPreview();
            InvalidateRect(window_, nullptr, FALSE);
            if (settingsPageVisible_) InvalidateRect(settingsPage_, nullptr, FALSE);
        }
        showToast(tr(L"\u5B57\u53F7\u5DF2\u91CD\u7F6E\u4E3A 12 pt", L"Font size reset to 12 pt"));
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
    case HotkeyAction::Redo:
        if (ensureEditorReadyForEdit(false)) {
            SendMessageW(editor_, SCI_REDO, 0, 0);
        }
        break;
    case HotkeyAction::PastePlain:
        if (ensureEditorReadyForEdit(false)) {
            SendMessageW(editor_, SCI_PASTE, 0, 0);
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
            SendMessageW(editor_, SCI_MOVESELECTEDLINESUP, 0, 0);
            SetFocus(editor_);
        }
        break;
    case HotkeyAction::SwapLineDown:
        if (ensureEditorReadyForEdit(false)) {
            SendMessageW(editor_, SCI_MOVESELECTEDLINESDOWN, 0, 0);
            SetFocus(editor_);
        }
        break;
    case HotkeyAction::DuplicateLine:
        if (ensureEditorReadyForEdit(false)) {
            SendMessageW(editor_, SCI_LINEDUPLICATE, 0, 0);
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
        toggleWrapSelection("%%", "%%", /*unwrapHtmlComment=*/true);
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

// ---------------------------------------------------------------------------
// 统一 UI 命令分发（侧栏、顶栏、工具栏、设置页及子页按钮）
// ---------------------------------------------------------------------------

void Application::handleCommand(UINT id) {
    if (subPageAnimActive_ && id != ID_SETTINGS_OPEN_HOTKEYS && id != ID_SETTINGS_OPEN_PALETTE &&
        id != ID_SETTINGS_OPEN_FONTS && id != ID_SETTINGS_BACK && id != ID_NAV_SETTINGS) {
        stopSubPageAnimation(true);
    }
    if (pageAnimActive_ && id != ID_NAV_EDIT && id != ID_NAV_SETTINGS &&
        id != ID_VIEW_EDITOR && id != ID_VIEW_SPLIT && id != ID_VIEW_PREVIEW &&
        id != ID_WIN_MIN && id != ID_WIN_MAX && id != ID_WIN_CLOSE &&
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

    // Settings Font sub-page actions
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

    // Settings Hotkeys sub-page actions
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
        createNewTab({}, /*reusablePlaceholder=*/true, /*activate=*/true);
        if (pageAnimActive_ && settingsPageVisible_) {
            pageEditSnap_.reset();
        }
        showPage(false);
        showToast(std::wstring(tr(L"\u5DF2\u65B0\u5EFA ", L"Created ")) + displayFileName());
        break;
    case ID_TAB_CLOSE:
        closeTab(activeTab_);
        break;
    case ID_TAB_NEXT:
        if (tabs_.size() > 1) {
            activateTab((activeTab_ + 1) % static_cast<int>(tabs_.size()), /*exitSettings=*/true);
        }
        break;
    case ID_TAB_PREV:
        if (tabs_.size() > 1) {
            const int n = static_cast<int>(tabs_.size());
            activateTab((activeTab_ - 1 + n) % n, /*exitSettings=*/true);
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
            else if (pageAnimActive_ && settingsPageVisible_) pageEditSnap_.reset();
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
        PostMessageW(window_, WM_SYSCOMMAND, SC_MINIMIZE, 0);
        break;
    case ID_WIN_MAX:
        PostMessageW(window_, WM_SYSCOMMAND, IsZoomed(window_) ? SC_RESTORE : SC_MAXIMIZE, 0);
        break;
    case ID_WIN_CLOSE:
        PostMessageW(window_, WM_CLOSE, 0, 0);
        break;
    case ID_WRAP_TOGGLE:
        settings_.wordWrap = !settings_.wordWrap;
        saveSettings(settings_);
        SendMessageW(editor_, SCI_SETWRAPMODE, settings_.wordWrap ? SC_WRAP_WORD : SC_WRAP_NONE, 0);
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
        if (settings_.syncScroll) syncPreviewToEditor(true);
        if (!settingsPageVisible_) {
            InvalidateRect(window_, nullptr, FALSE);
        }
        showToast(settings_.syncScroll
            ? tr(L"\u5DF2\u5F00\u542F\u53CC\u680F\u540C\u6B65\u6EDA\u52A8", L"Sync scroll enabled")
            : tr(L"\u5DF2\u5173\u95ED\u53CC\u680F\u540C\u6B65\u6EDA\u52A8", L"Sync scroll disabled"));
        startSwitchAnimation(syncSwitchAnim_, settings_.syncScroll);
        break;
    case ID_FONT_DEC:
        if (settings_.fontSizePt > 10) {
            --settings_.fontSizePt;
            saveSettings(settings_);
            applyEditorTheme();
            restyleEditor();
            refreshPreview();
            InvalidateRect(window_, nullptr, FALSE);
            if (settingsPageVisible_) InvalidateRect(settingsPage_, nullptr, FALSE);
        }
        break;
    case ID_FONT_INC:
        if (settings_.fontSizePt < 20) {
            ++settings_.fontSizePt;
            saveSettings(settings_);
            applyEditorTheme();
            restyleEditor();
            refreshPreview();
            InvalidateRect(window_, nullptr, FALSE);
            if (settingsPageVisible_) InvalidateRect(settingsPage_, nullptr, FALSE);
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
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// 文档打开、保存、文件对话框与 PDF 导出
// ---------------------------------------------------------------------------

// 保存当前活动标签页；saveAs=true 时支持通过另存为对话框导出 PDF
bool Application::save(bool saveAs, std::wstring* exportedPdfName) {
    if (exportedPdfName) exportedPdfName->clear();
    TabState* tab = activeTabPtr();
    if (!tab) return false;
    if (saveAs) return chooseFile(true, true, exportedPdfName);
    if (tab->path.empty()) return chooseFile(true, false, nullptr);
    readEditor();
    std::wstring error;
    if (!writeDocument(tab->path, tab->document, error)) {
        PixelDialogSpec errSpec{tr(L"\u4FDD\u5B58\u5931\u8D25", L"Save Failed"), error, px::Icon::Info,
            tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
        showPixelDialog(window_, instance_, palette_, errSpec);
        return false;
    }
    tab->dirty = false;
    tab->reusablePlaceholder = false;
    SendMessageW(editor_, SCI_SETSAVEPOINT, 0, 0);
    updateTitle();
    updateMetrics();
    layoutTabBar(true);
    InvalidateRect(window_, &railFileCardRect_, FALSE);
    return true;
}

bool Application::open() {
    return chooseFile(false);
}

// 打开磁盘文件：若已在某标签页打开则直接切换，否则复用空白占位页或新建标签页加载
bool Application::openFile(const std::wstring& selectedPath, bool* switchedExisting) {
    if (switchedExisting) *switchedExisting = false;
    const int existingIdx = findTabByPath(selectedPath);
    if (existingIdx >= 0) {
        activateTab(existingIdx, /*exitSettings=*/false);
        if (switchedExisting) *switchedExisting = true;
        return true;
    }

    Document data;
    std::wstring error;
    if (!readDocument(selectedPath, data, error)) {
        PixelDialogSpec errSpec{tr(L"\u6253\u5F00\u5931\u8D25", L"Open Failed"), error, px::Icon::Info,
            tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
        showPixelDialog(window_, instance_, palette_, errSpec);
        return false;
    }

    TabState* active = activeTabPtr();
    const bool reuseActive = active && active->reusablePlaceholder && !active->dirty && active->path.empty();
    if (reuseActive) {
        active->path = selectedPath;
        active->document = std::move(data);
        active->reusablePlaceholder = false;
        active->caretPos = 0;
        active->anchorPos = 0;
        active->editorScrollPx = 0;
        active->editorXOffset = 0;
        active->previewScrollRatio = 0.0;
        active->cachedLabel.clear();
        active->cachedDpi = 0;
        initializing_ = true;
        setEditorText(active->document.utf8);
        previewView_.resetScroll();
        initializing_ = false;
        active->dirty = false;
        restyleEditor();
        refreshPreview();
        updateTitle();
        updateMetrics();
        layoutTabBar(true);
        ensureActiveTabVisible();
        InvalidateRect(window_, &railFileCardRect_, FALSE);
        return true;
    }

    const int newIdx = createNewTab(data.utf8, /*reusablePlaceholder=*/false, /*activate=*/true);
    if (newIdx >= 0 && newIdx < static_cast<int>(tabs_.size())) {
        TabState& tab = tabs_[static_cast<size_t>(newIdx)];
        tab.path = selectedPath;
        tab.document.bom = data.bom;
        tab.cachedLabel.clear();
        tab.cachedDpi = 0;
        updateTitle();
        updateMetrics();
        layoutTabBar(true);
        ensureActiveTabVisible();
    }
    return true;
}

// 弹出系统打开/保存文件对话框（另存为优先使用 IFileSaveDialog 以联动 .md/.pdf 扩展名，
// 打开支持多选，另存为选择 PDF 类型时调用排版引擎导出 PDF）
bool Application::chooseFile(bool saveAs, bool allowPdf, std::wstring* exportedPdfName) {
    if (exportedPdfName) exportedPdfName->clear();
    TabState* tab = activeTabPtr();

    if (saveAs) {
        if (!tab) return false;

        std::wstring selectedPath;
        bool exportAsPdf = false;
        bool picked = false;

        // Prefer modern Vista+ IFileSaveDialog so switching file type automatically swaps .md <-> .pdf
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

            const std::wstring& seed = tab->path.empty() ? tab->untitledName : tab->path;
            if (!seed.empty()) {
                const size_t slash = seed.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    const std::wstring folder = seed.substr(0, slash);
                    IShellItem* folderItem = nullptr;
                    if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr,
                            IID_IShellItem, reinterpret_cast<void**>(&folderItem))) && folderItem) {
                        saveDlg->SetFolder(folderItem);
                        folderItem->Release();
                    }
                    saveDlg->SetFileName(seed.substr(slash + 1).c_str());
                } else {
                    saveDlg->SetFileName(seed.c_str());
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
        } else {
            // Fallback to classic GetSaveFileNameW if COM file dialog is unavailable
            std::vector<wchar_t> buffer(32768, L'\0');
            const std::wstring& seed = tab->path.empty() ? tab->untitledName : tab->path;
            if (!seed.empty()) wcsncpy_s(buffer.data(), buffer.size(), seed.c_str(), _TRUNCATE);
            OPENFILENAMEW dialog{};
            dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = window_;
            dialog.lpstrFilter = allowPdf
                ? (isEnglishUi() ? saveAsPdfFilterEn : saveAsPdfFilterZh)
                : (isEnglishUi() ? openFilterEn : openFilterZh);
            dialog.lpstrFile = buffer.data();
            dialog.nMaxFile = static_cast<DWORD>(buffer.size());
            dialog.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT;
            dialog.lpstrDefExt = L"md";
            dialog.lpstrTitle = allowPdf
                ? tr(L"\u53E6\u5B58\u4E3A", L"Save As")
                : tr(L"\u4FDD\u5B58 Markdown \u6587\u4EF6", L"Save Markdown File");
            if (!GetSaveFileNameW(&dialog)) return false;
            selectedPath.assign(buffer.data());
            exportAsPdf = allowPdf && (dialog.nFilterIndex == 2 || hasPdfExtension(selectedPath));
        }

        readEditor();
        if (exportAsPdf) {
            selectedPath = ensurePdfExtension(std::move(selectedPath));
            PdfExportOptions pdfOpts{};
            pdfOpts.outputPath = selectedPath;
            pdfOpts.documentTitle = displayFileName();
            pdfOpts.accentSeed = palette_.seed;
            pdfOpts.baseFontPt = settings_.fontSizePt;
            pdfOpts.fonts = resolveFontConfig(settings_.fonts);
            pdfOpts.englishUi = isEnglishUi();

            HCURSOR prevCursor = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
            std::wstring error;
            const bool ok = exportMarkdownToPdf(tab->document.utf8, pdfOpts, error);
            SetCursor(prevCursor);

            if (!ok) {
                PixelDialogSpec errSpec{tr(L"\u5BFC\u51FA PDF \u5931\u8D25", L"PDF Export Failed"), error, px::Icon::Info,
                    tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
                showPixelDialog(window_, instance_, palette_, errSpec);
                return false;
            }
            if (exportedPdfName) *exportedPdfName = extractFileName(selectedPath);
            return true;
        }

        std::wstring error;
        if (!writeDocument(selectedPath, tab->document, error)) {
            PixelDialogSpec errSpec{tr(L"\u4FDD\u5B58\u5931\u8D25", L"Save Failed"), error, px::Icon::Info,
                tr(L"\u77E5\u9053\u4E86", L"OK"), {}, {}, true};
            showPixelDialog(window_, instance_, palette_, errSpec);
            return false;
        }
        tab->path = selectedPath;
        tab->dirty = false;
        tab->reusablePlaceholder = false;
        tab->cachedLabel.clear();
        tab->cachedDpi = 0;
        SendMessageW(editor_, SCI_SETSAVEPOINT, 0, 0);
        updateTitle();
        updateMetrics();
        layoutTabBar(true);
        ensureActiveTabVisible();
        InvalidateRect(window_, &railFileCardRect_, FALSE);
        return true;
    }

    std::vector<wchar_t> buffer(32768, L'\0');
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window_;
    dialog.lpstrFilter = isEnglishUi() ? openFilterEn : openFilterZh;
    dialog.lpstrFile = buffer.data();
    dialog.nMaxFile = static_cast<DWORD>(buffer.size());
    dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT;
    dialog.lpstrDefExt = L"md";
    dialog.lpstrTitle = tr(L"\u6253\u5F00 Markdown \u6587\u4EF6", L"Open Markdown File");
    if (!GetOpenFileNameW(&dialog)) return false;

    const wchar_t* p = buffer.data();
    const std::wstring first(p);
    p += first.size() + 1;
    if (*p == L'\0') {
        return openFile(first);
    }
    bool anyOpened = false;
    while (*p != L'\0') {
        const std::wstring name(p);
        p += name.size() + 1;
        std::wstring full = first;
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full.push_back(L'\\');
        full += name;
        if (openFile(full)) anyOpened = true;
    }
    return anyOpened;
}

// ---------------------------------------------------------------------------
// Markdown 快捷格式化与行级编辑辅助
// ---------------------------------------------------------------------------

// 校验编辑器是否处于可编辑状态；必要时退出设置页、结束转场动画并从纯预览切回编辑视图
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

// 删除光标所在行或选区跨越的所有整行（单步可撤销）
void Application::deleteSelectedLines() {
    if (!ensureEditorReadyForEdit(false)) return;
    const auto selStart = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == SendMessageW(editor_, SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
    if (firstLine == lastLine) {
        SendMessageW(editor_, SCI_LINEDELETE, 0, 0);
    } else {
        const auto lineCount = SendMessageW(editor_, SCI_GETLINECOUNT, 0, 0);
        const auto docLen = SendMessageW(editor_, SCI_GETTEXTLENGTH, 0, 0);
        auto delStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0);
        auto delEnd = (lastLine + 1 < lineCount)
            ? SendMessageW(editor_, SCI_POSITIONFROMLINE, lastLine + 1, 0)
            : docLen;
        if (lastLine + 1 >= lineCount && firstLine > 0) {
            delStart = SendMessageW(editor_, SCI_GETLINEENDPOSITION, firstLine - 1, 0);
        }
        SendMessageW(editor_, SCI_SETTARGETSTART, static_cast<WPARAM>(delStart), 0);
        SendMessageW(editor_, SCI_SETTARGETEND, static_cast<WPARAM>(delEnd), 0);
        SendMessageW(editor_, SCI_REPLACETARGET, 0, reinterpret_cast<LPARAM>(""));
        const auto nextPos = std::min(delStart, static_cast<LRESULT>(SendMessageW(editor_, SCI_GETTEXTLENGTH, 0, 0)));
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(nextPos), 0);
    }
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// 对选中行批量增加制表符缩进或移除行首缩进（1 个 Tab 或最多 4 个空格）
void Application::indentSelection(bool indent) {
    if (!ensureEditorReadyForEdit(false)) return;
    const auto selStart = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == SendMessageW(editor_, SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
    LRESULT firstDelta = 0;
    for (LRESULT line = firstLine; line <= lastLine; ++line) {
        const auto lineStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, line, 0);
        const auto lineEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, line, 0);
        if (indent) {
            SendMessageW(editor_, SCI_INSERTTEXT, static_cast<WPARAM>(lineStart), reinterpret_cast<LPARAM>("\t"));
            if (line == firstLine) firstDelta = 1;
        } else if (lineEnd > lineStart) {
            const char firstCh = static_cast<char>(SendMessageW(editor_, SCI_GETCHARAT, static_cast<WPARAM>(lineStart), 0));
            LRESULT removeLen = 0;
            if (firstCh == '\t') {
                removeLen = 1;
            } else if (firstCh == ' ') {
                while (removeLen < 4 && lineStart + removeLen < lineEnd &&
                       static_cast<char>(SendMessageW(editor_, SCI_GETCHARAT, static_cast<WPARAM>(lineStart + removeLen), 0)) == ' ') {
                    ++removeLen;
                }
            }
            if (removeLen > 0) {
                SendMessageW(editor_, SCI_SETTARGETSTART, static_cast<WPARAM>(lineStart), 0);
                SendMessageW(editor_, SCI_SETTARGETEND, static_cast<WPARAM>(lineStart + removeLen), 0);
                SendMessageW(editor_, SCI_REPLACETARGET, 0, reinterpret_cast<LPARAM>(""));
                if (line == firstLine) firstDelta = -removeLen;
            }
        }
    }
    if (firstLine == lastLine && selStart == selEnd) {
        const auto newStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, firstLine, 0);
        const auto caret = std::clamp(selStart + firstDelta, newStart, newEnd);
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(caret), 0);
    } else {
        const auto newStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, lastLine, 0);
        SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(newStart), static_cast<LPARAM>(newEnd));
    }
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// 切换行内成对 Markdown 标记（如 **、*、`、~~、==、%%），支持剥离已有标记及 HTML 注释
void Application::toggleWrapSelection(std::string_view prefix, std::string_view suffix, bool unwrapHtmlComment) {
    if (!ensureEditorReadyForEdit(true)) return;

    const auto docLen = SendMessageW(editor_, SCI_GETTEXTLENGTH, 0, 0);
    const auto start = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto end = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    std::string sel;
    if (end > start) {
        const auto len = static_cast<size_t>(end - start);
        sel.assign(len + 1, '\0');
        SendMessageW(editor_, SCI_GETSELTEXT, 0, reinterpret_cast<LPARAM>(sel.data()));
        sel.resize(len);
    }

    auto charAt = [&](LRESULT pos) -> char {
        return static_cast<char>(SendMessageW(editor_, SCI_GETCHARAT, static_cast<WPARAM>(pos), 0));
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

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);

    // Optional unwrap for HTML comments <!-- ... --> when toggling comments
    if (unwrapHtmlComment) {
        if (sel.size() >= 7 && sel.rfind("<!--", 0) == 0 && sel.compare(sel.size() - 3, 3, "-->") == 0) {
            std::string inner = sel.substr(4, sel.size() - 7);
            if (!inner.empty() && inner.front() == ' ' && inner.back() == ' ' && inner.size() >= 2) {
                inner = inner.substr(1, inner.size() - 2);
            }
            SendMessageW(editor_, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(inner.c_str()));
            SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(start),
                static_cast<LPARAM>(start + static_cast<LRESULT>(inner.size())));
            SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
            SetFocus(editor_);
            return;
        }
        if (matchesAt(start - 4, "<!--") && matchesAt(end, "-->")) {
            SendMessageW(editor_, SCI_SETTARGETSTART, static_cast<WPARAM>(start - 4), 0);
            SendMessageW(editor_, SCI_SETTARGETEND, static_cast<WPARAM>(end + 3), 0);
            SendMessageW(editor_, SCI_REPLACETARGET, static_cast<WPARAM>(sel.size()), reinterpret_cast<LPARAM>(sel.data()));
            SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(start - 4),
                static_cast<LPARAM>(start - 4 + static_cast<LRESULT>(sel.size())));
            SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
            SetFocus(editor_);
            return;
        }
    }

    const LRESULT preLen = static_cast<LRESULT>(prefix.size());
    const LRESULT sufLen = static_cast<LRESULT>(suffix.size());

    // Case 1: Selected text itself includes the markers (e.g. selected "**bold**")
    bool selHasMarkers = sel.size() >= prefix.size() + suffix.size() &&
        sel.compare(0, prefix.size(), prefix) == 0 &&
        sel.compare(sel.size() - suffix.size(), suffix.size(), suffix) == 0;
    if (selHasMarkers && prefix == "*" && suffix == "*" && sel.size() >= 4 &&
        sel[0] == '*' && sel[1] == '*' && sel[sel.size() - 1] == '*' && sel[sel.size() - 2] == '*' &&
        !(sel.size() >= 6 && sel[2] == '*' && sel[sel.size() - 3] == '*')) {
        selHasMarkers = false; // "**bold**" should wrap to "***bold***" when toggling italic
    }
    if (selHasMarkers) {
        const std::string inner = sel.substr(prefix.size(), sel.size() - prefix.size() - suffix.size());
        SendMessageW(editor_, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(inner.c_str()));
        SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(start),
            static_cast<LPARAM>(start + static_cast<LRESULT>(inner.size())));
        SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
        SetFocus(editor_);
        return;
    }

    // Case 2: Selection (or empty caret) is immediately surrounded by the markers
    if (matchesAt(start - preLen, prefix) && matchesAt(end, suffix) && !isBoldNotItalic(start, end)) {
        SendMessageW(editor_, SCI_SETTARGETSTART, static_cast<WPARAM>(start - preLen), 0);
        SendMessageW(editor_, SCI_SETTARGETEND, static_cast<WPARAM>(end + sufLen), 0);
        SendMessageW(editor_, SCI_REPLACETARGET, static_cast<WPARAM>(sel.size()), reinterpret_cast<LPARAM>(sel.data()));
        SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(start - preLen),
            static_cast<LPARAM>(start - preLen + static_cast<LRESULT>(sel.size())));
        SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
        SetFocus(editor_);
        return;
    }

    // Case 3: Wrap selection (or insert empty pair with cursor between markers like Obsidian)
    std::string replacement;
    replacement.reserve(prefix.size() + sel.size() + suffix.size());
    replacement.append(prefix);
    replacement.append(sel);
    replacement.append(suffix);
    SendMessageW(editor_, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(replacement.c_str()));
    const LRESULT selStart = start + preLen;
    const LRESULT selEnd = selStart + static_cast<LRESULT>(sel.size());
    SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(selStart), static_cast<LPARAM>(selEnd));
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// 插入 Markdown 链接：选区为 URL 时填入括号内，普通文本填入方括号内，并自动定位光标
void Application::insertMarkdownLink() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto start = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto end = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    std::string sel;
    if (end > start) {
        const auto len = static_cast<size_t>(end - start);
        sel.assign(len + 1, '\0');
        SendMessageW(editor_, SCI_GETSELTEXT, 0, reinterpret_cast<LPARAM>(sel.data()));
        sel.resize(len);
    }

    const bool looksLikeUrl = (sel.rfind("http://", 0) == 0 || sel.rfind("https://", 0) == 0) &&
        sel.find_first_of(" \t\r\n") == std::string::npos;

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
    if (looksLikeUrl) {
        const std::string rep = "[](" + sel + ")";
        SendMessageW(editor_, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(rep.c_str()));
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(start + 1), 0);
    } else if (!sel.empty()) {
        const std::string rep = "[" + sel + "]()";
        SendMessageW(editor_, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(rep.c_str()));
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(start + 1 + static_cast<LRESULT>(sel.size()) + 2), 0);
    } else {
        SendMessageW(editor_, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>("[]()"));
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(start + 1), 0);
    }
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

namespace {

// Scintilla 单行文本读写与缩进/有序列表/无序列表前缀解析辅助函数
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

// Matches "<digits>. " at start of sv; returns length of prefix including trailing space, or 0.
size_t orderedMarkerLen(std::string_view sv) {
    size_t i = 0;
    while (i < sv.size() && sv[i] >= '0' && sv[i] <= '9') ++i;
    if (i > 0 && i + 1 < sv.size() && sv[i] == '.' && sv[i + 1] == ' ') {
        return i + 2;
    }
    return 0;
}

// Matches "- ", "* ", or "+ " at start of sv; returns 2 or 0.
size_t bulletMarkerLen(std::string_view sv) {
    if (sv.size() >= 2 && (sv[0] == '-' || sv[0] == '*' || sv[0] == '+') && sv[1] == ' ') {
        return 2;
    }
    return 0;
}

} // namespace

// 切换选中行的 Markdown 标题级别（1~6 级）：同级则取消标题，异级则替换为目标级别
void Application::toggleHeadingLevel(int level) {
    if (level < 1 || level > 6 || !ensureEditorReadyForEdit(true)) return;
    const auto selStart = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == SendMessageW(editor_, SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    const std::string targetPrefix(static_cast<size_t>(level), '#');
    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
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
        const auto newStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, firstLine, 0);
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        SendMessageW(editor_, SCI_SETSEL,
            static_cast<WPARAM>(SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(SendMessageW(editor_, SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// 切换选中行的引用块（> ）前缀：全部已引用时移除，否则统一补全
void Application::toggleQuoteLines() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto selStart = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == SendMessageW(editor_, SCI_POSITIONFROMLINE, lastLine, 0)) {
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

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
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
        const auto newStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, firstLine, 0);
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        SendMessageW(editor_, SCI_SETSEL,
            static_cast<WPARAM>(SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(SendMessageW(editor_, SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// 切换选中行的无序列表（- ）前缀（可将有序列表直接转换为无序列表）
void Application::toggleBulletListLines() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto selStart = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == SendMessageW(editor_, SCI_POSITIONFROMLINE, lastLine, 0)) {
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

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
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
        const auto newStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, firstLine, 0);
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        SendMessageW(editor_, SCI_SETSEL,
            static_cast<WPARAM>(SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(SendMessageW(editor_, SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// 切换选中行的有序列表（1. 2. ...）前缀并自动连续编号
void Application::toggleOrderedListLines() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto selStart = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == SendMessageW(editor_, SCI_POSITIONFROMLINE, lastLine, 0)) {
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

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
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
        const auto newStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, firstLine, 0);
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        SendMessageW(editor_, SCI_SETSEL,
            static_cast<WPARAM>(SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(SendMessageW(editor_, SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// 循环切换选中行的待办任务复选框（普通行 -> - [ ] -> - [x] -> - [ ]）
void Application::toggleCheckboxLines() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto selStart = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto selEnd = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    const auto firstLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selStart, 0);
    auto lastLine = SendMessageW(editor_, SCI_LINEFROMPOSITION, selEnd, 0);
    if (selEnd > selStart && lastLine > firstLine &&
        selEnd == SendMessageW(editor_, SCI_POSITIONFROMLINE, lastLine, 0)) {
        --lastLine;
    }

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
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
        const auto newStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0);
        const auto newEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, firstLine, 0);
        SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(std::clamp(selStart + singleDelta, newStart, newEnd)), 0);
    } else {
        SendMessageW(editor_, SCI_SETSEL,
            static_cast<WPARAM>(SendMessageW(editor_, SCI_POSITIONFROMLINE, firstLine, 0)),
            static_cast<LPARAM>(SendMessageW(editor_, SCI_GETLINEENDPOSITION, lastLine, 0)));
    }
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

// 用围栏代码块（```）包裹选区并将光标置于起始围栏末尾以便直接输入语言名
void Application::insertCodeBlock() {
    if (!ensureEditorReadyForEdit(true)) return;
    const auto start = SendMessageW(editor_, SCI_GETSELECTIONSTART, 0, 0);
    const auto end = SendMessageW(editor_, SCI_GETSELECTIONEND, 0, 0);
    std::string sel;
    if (end > start) {
        const auto len = static_cast<size_t>(end - start);
        sel.assign(len + 1, '\0');
        SendMessageW(editor_, SCI_GETSELTEXT, 0, reinterpret_cast<LPARAM>(sel.data()));
        sel.resize(len);
    }

    const auto line = SendMessageW(editor_, SCI_LINEFROMPOSITION, start, 0);
    const auto lineStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, line, 0);
    const bool needLeadNl = (start > lineStart);
    const std::string lead = needLeadNl ? "\n" : "";

    SendMessageW(editor_, SCI_BEGINUNDOACTION, 0, 0);
    const std::string block = lead + "```\n" + sel + "\n```";
    SendMessageW(editor_, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(block.c_str()));
    // Place caret at end of opening ``` fence so user can optionally type language tag
    SendMessageW(editor_, SCI_GOTOPOS, static_cast<WPARAM>(start + static_cast<LRESULT>(lead.size()) + 3), 0);
    SendMessageW(editor_, SCI_ENDUNDOACTION, 0, 0);
    SetFocus(editor_);
}

void Application::insertBlock(std::string_view value) {
    if (!ensureEditorReadyForEdit(true)) return;
    const std::string text(value);
    SendMessageW(editor_, SCI_REPLACESEL, 0, reinterpret_cast<LPARAM>(text.c_str()));
    SetFocus(editor_);
}

// ---------------------------------------------------------------------------
// 双栏同步滚动与预览双击跳转源码行
// ---------------------------------------------------------------------------

// 按编辑器垂直像素滚动比例同步预览视图滚动位置
void Application::syncPreviewToEditor(bool animate) {
    if (!preview_ || !editor_) return;
    syncingScroll_ = true;
    const auto edPosPx = static_cast<double>(SendMessageW(editor_, SCI_GETVSCROLLPIXELPOS, 0, 0));
    const auto edMaxPx = static_cast<double>(SendMessageW(editor_, SCI_GETVSCROLLPIXELMAX, 0, 0));
    const double ratio = edMaxPx > 0.5 ? std::clamp(edPosPx / edMaxPx, 0.0, 1.0) : 0.0;
    previewView_.setScrollRatio(ratio, animate);
    if (!animate && IsWindowVisible(preview_)) {
        UpdateWindow(preview_);
    }
    syncingScroll_ = false;
}

// 按预览视图当前滚动比例反向同步编辑器垂直像素偏移
void Application::syncEditorToPreview() {
    if (!preview_ || !editor_) return;
    syncingScroll_ = true;
    const double ratio = previewView_.scrollRatio();
    const auto edMaxPx = static_cast<double>(SendMessageW(editor_, SCI_GETVSCROLLPIXELMAX, 0, 0));
    const auto targetPx = edMaxPx > 0.5 ? static_cast<WPARAM>(std::llround(ratio * edMaxPx)) : 0;
    SendMessageW(editor_, SCI_SETVSCROLLPIXELPOS, targetPx, 0);
    if (IsWindowVisible(editor_)) {
        UpdateWindow(editor_);
    }
    syncingScroll_ = false;
}

// 响应预览区源码定位回调：切回编辑视图、选中目标行内容并滚动至视口约上三分之一处
void Application::jumpToSourceLine(int zeroBasedLine) {
    if (!editor_ || zeroBasedLine < 0) return;
    if (settingsPageVisible_) {
        showPage(false, false);
    }
    if (settings_.viewMode == ViewMode::Preview) {
        setViewMode(ViewMode::Split);
    }

    const int totalLines = std::max(1, static_cast<int>(SendMessageW(editor_, SCI_GETLINECOUNT, 0, 0)));
    const int targetLine = std::clamp(zeroBasedLine, 0, totalLines - 1);
    const auto lineStart = SendMessageW(editor_, SCI_POSITIONFROMLINE, static_cast<WPARAM>(targetLine), 0);
    const auto lineEnd = SendMessageW(editor_, SCI_GETLINEENDPOSITION, static_cast<WPARAM>(targetLine), 0);

    // Highlight non-indentation content on the target line for clear visual feedback
    LRESULT selStart = lineStart;
    while (selStart < lineEnd) {
        const int ch = static_cast<int>(SendMessageW(editor_, SCI_GETCHARAT, static_cast<WPARAM>(selStart), 0));
        if (ch == ' ' || ch == '\t') ++selStart;
        else break;
    }

    syncingScroll_ = true;
    SendMessageW(editor_, SCI_ENSUREVISIBLEENFORCEPOLICY, static_cast<WPARAM>(targetLine), 0);
    SendMessageW(editor_, SCI_SETSEL, static_cast<WPARAM>(selStart), lineEnd);
    const int linesOnScreen = std::max(1, static_cast<int>(SendMessageW(editor_, SCI_LINESONSCREEN, 0, 0)));
    const int visLine = static_cast<int>(SendMessageW(editor_, SCI_VISIBLEFROMDOCLINE, static_cast<WPARAM>(targetLine), 0));
    const int desiredTop = std::max(0, visLine - std::max(1, linesOnScreen / 3));
    SendMessageW(editor_, SCI_SETFIRSTVISIBLELINE, static_cast<WPARAM>(desiredTop), 0);
    if (IsWindowVisible(editor_)) {
        UpdateWindow(editor_);
    }
    SetFocus(editor_);
    syncingScroll_ = false;
}

} // namespace moying

// Win32 应用程序入口：解析命令行传入的初始文件路径并启动主应用循环
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    std::vector<std::wstring> initialFiles;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            if (argv[i] && argv[i][0] != L'\0') {
                initialFiles.emplace_back(argv[i]);
            }
        }
        LocalFree(argv);
    }
    return moying::Application(instance).run(show, initialFiles);
}
