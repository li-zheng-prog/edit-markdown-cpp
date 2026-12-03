// 主题与配置模块：基于 OKLCH 感知色彩空间生成 Material You 动态色板，
// 读取 Windows 系统外观/语言/默认字体，并负责应用设置的注册表持久化与旧版迁移。
#include "theme.h"
#include <algorithm>
#include <cmath>

namespace moying {
namespace {

// 当前注册表配置路径与历史旧版路径（用于在首次加载时平滑迁移旧配置）。
constexpr wchar_t kSettingsRegKey[] = L"Software\\Edit Markdown";
constexpr wchar_t kLegacySettingsRegKey[] = L"Software\\Moying";

float clamp01(float v) {
    return std::clamp(v, 0.0f, 1.0f);
}

// sRGB 与线性光空间之间的标准伽马编解码（IEC 61966-2-1 分段曲线）。
float srgbToLinear(float c) {
    return (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

float linearToSrgb(float c) {
    c = clamp01(c);
    return (c <= 0.0031308f) ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}

// OKLCH 感知均匀色彩空间坐标：L 为亮度 [0,1]，C 为彩度，H 为色相角（弧度）。
struct Oklch {
    float L;
    float C;
    float H; // radians
};

// 将 sRGB COLORREF 经线性 RGB 与 LMS 锥体响应矩阵转换到 OKLCH 空间。
Oklch rgbToOklch(COLORREF color) {
    const float r = srgbToLinear(GetRValue(color) / 255.0f);
    const float g = srgbToLinear(GetGValue(color) / 255.0f);
    const float b = srgbToLinear(GetBValue(color) / 255.0f);

    const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);

    const float L = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
    const float a = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
    const float bk = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;

    const float C = std::sqrt(a * a + bk * bk);
    const float H = std::atan2(bk, a);
    return {L, C, H};
}

// 将 OKLCH 逆变换到线性 sRGB，并以微小浮点容差判断该色点是否落在 sRGB 可显示色域内。
bool oklchInGamut(float L, float C, float H, float& outR, float& outG, float& outB) {
    const float a = C * std::cos(H);
    const float b = C * std::sin(H);

    const float l_ = L + 0.3963377774f * a + 0.2158037573f * b;
    const float m_ = L - 0.1055613458f * a - 0.0638541728f * b;
    const float s_ = L - 0.0894841775f * a - 1.2914855480f * b;

    const float l = l_ * l_ * l_;
    const float m = m_ * m_ * m_;
    const float s = s_ * s_ * s_;

    outR = +4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    outG = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    outB = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;

    constexpr float eps = -0.0005f;
    constexpr float hi = 1.0005f;
    return outR >= eps && outR <= hi && outG >= eps && outG <= hi && outB >= eps && outB <= hi;
}

// Convert Material tone (0..100) + OKLCH chroma & hue into sRGB COLORREF with smooth gamut clamping.
// 在保持亮度 L 与色相 H 不变的前提下生成 sRGB 颜色；若目标彩度越界，则通过 14 次二分查找平滑收敛到色域边界，避免硬截断偏色。
COLORREF toneColor(float tone01, float targetC, float hueRad) {
    const float L = clamp01(tone01);
    float r = 0.0f, g = 0.0f, b = 0.0f;
    if (!oklchInGamut(L, targetC, hueRad, r, g, b)) {
        float lo = 0.0f;
        float hi = targetC;
        for (int iter = 0; iter < 14; ++iter) {
            const float mid = 0.5f * (lo + hi);
            float tr = 0.0f, tg = 0.0f, tb = 0.0f;
            if (oklchInGamut(L, mid, hueRad, tr, tg, tb)) {
                lo = mid;
                r = tr;
                g = tg;
                b = tb;
            } else {
                hi = mid;
            }
        }
        oklchInGamut(L, lo, hueRad, r, g, b);
    }
    const auto toByte = [](float lin) -> BYTE {
        return static_cast<BYTE>(std::lround(linearToSrgb(lin) * 255.0f));
    };
    return RGB(toByte(r), toByte(g), toByte(b));
}

// 注册表 DWORD 与字符串安全读写辅助（读取字符串时自动剔除末尾多余的 NUL 终止符）。
DWORD readRegDword(HKEY key, const wchar_t* name, DWORD fallback) {
    DWORD value = fallback;
    DWORD size = sizeof(value);
    DWORD type = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&value), &size) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        return value;
    }
    return fallback;
}

void writeRegDword(HKEY key, const wchar_t* name, DWORD value) {
    RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
}

std::wstring readRegString(HKEY key, const wchar_t* name) {
    DWORD type = 0;
    DWORD bytes = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(bytes / sizeof(wchar_t), L'\0');
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &bytes) != ERROR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

void writeRegString(HKEY key, const wchar_t* name, const std::wstring& value) {
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
}

} // namespace

const std::array<AccentPreset, kAccentPresetCount>& accentPresets() {
    static const std::array<AccentPreset, kAccentPresetCount> kPresets = {{
        {L"\u7CFB\u7EDF\u8272", L"System", RGB(26, 115, 232), RGB(168, 199, 250), RGB(211, 227, 253), RGB(26, 115, 232)},
        {L"\u7ECF\u5178\u84DD", L"Classic Blue", RGB(26, 115, 232), RGB(168, 199, 250), RGB(211, 227, 253), RGB(11, 87, 208)},
        {L"\u9F20\u5C3E\u8349\u7EFF", L"Sage Green", RGB(56, 106, 32), RGB(183, 211, 168), RGB(216, 231, 203), RGB(56, 106, 32)},
        {L"\u9676\u571F\u6696\u6A59", L"Terracotta", RGB(156, 67, 39), RGB(242, 184, 162), RGB(255, 219, 207), RGB(156, 67, 39)},
        {L"\u4E01\u9999\u7D2B", L"Lavender", RGB(103, 80, 164), RGB(208, 188, 255), RGB(234, 221, 255), RGB(103, 80, 164)},
        {L"\u6D77\u76D0\u9752", L"Sea Salt", RGB(0, 104, 116), RGB(151, 220, 230), RGB(194, 237, 244), RGB(0, 104, 116)},
        {L"\u8393\u679C\u7C89", L"Berry Pink", RGB(152, 64, 97), RGB(247, 177, 201), RGB(255, 217, 226), RGB(152, 64, 97)},
    }};
    return kPresets;
}

const wchar_t* accentPresetName(const AccentPreset& preset, UiLanguage lang) {
    return (lang == UiLanguage::English && preset.nameEn && preset.nameEn[0] != L'\0')
        ? preset.nameEn
        : preset.name;
}

// 读取 Windows DWM 系统主题强调色，忽略无效值以及纯黑/纯白并回退至默认经典蓝。
COLORREF readSystemAccent() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        RegQueryValueExW(key, L"AccentColor", nullptr, nullptr, reinterpret_cast<BYTE*>(&value), &size);
        RegCloseKey(key);
    }
    const COLORREF raw = value ? RGB(GetRValue(value), GetGValue(value), GetBValue(value)) : RGB(26, 115, 232);
    return (raw == RGB(0, 0, 0) || raw == RGB(255, 255, 255)) ? RGB(26, 115, 232) : raw;
}

// 从 Windows 个性化注册表 AppsUseLightTheme 读取应用深色模式状态（0 表示深色）。
bool readSystemDarkMode() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, nullptr, reinterpret_cast<BYTE*>(&value), &size);
        RegCloseKey(key);
    }
    return value == 0;
}

// 检测系统界面语言（优先查 UI 语言 ID，回退检查区域名 "zh" 前缀），用于自动切换中英文 UI。
UiLanguage readSystemLanguage() {
    const LANGID uiLang = GetUserDefaultUILanguage();
    if (uiLang != 0) {
        return (PRIMARYLANGID(uiLang) == LANG_CHINESE) ? UiLanguage::Chinese : UiLanguage::English;
    }
    const std::wstring locale = readSystemDefaultLocaleName();
    if (locale.size() >= 2 &&
        (locale[0] == L'z' || locale[0] == L'Z') &&
        (locale[1] == L'h' || locale[1] == L'H')) {
        return UiLanguage::Chinese;
    }
    return UiLanguage::English;
}

UiLanguage resolveUiLanguage(LanguageMode mode) {
    if (mode == LanguageMode::Chinese) return UiLanguage::Chinese;
    if (mode == LanguageMode::English) return UiLanguage::English;
    return readSystemLanguage();
}

// 获取系统默认 UI 字体族：优先取非客户区消息字体，其次回退 DEFAULT_GUI_FONT，
// 并追踪注册表 FontSubstitutes 最多两跳（剥离 ",charset" 后缀），使 DirectWrite/Scintilla 与 GDI 保持一致。
std::wstring readSystemDefaultFontFamily() {
    std::wstring face;
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0) &&
        ncm.lfMessageFont.lfFaceName[0] != L'\0') {
        face = ncm.lfMessageFont.lfFaceName;
    }
    if (face.empty()) {
        if (auto stock = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT))) {
            LOGFONTW lf{};
            if (GetObjectW(stock, sizeof(lf), &lf) > 0 && lf.lfFaceName[0] != L'\0') {
                face = lf.lfFaceName;
            }
        }
    }
    if (!face.empty()) {
        // Resolve Windows FontSubstitutes so DirectWrite/Scintilla match GDI when system fonts are substituted.
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes",
                0, KEY_READ, &key) == ERROR_SUCCESS) {
            for (int hop = 0; hop < 2; ++hop) {
                wchar_t buf[LF_FACESIZE * 2] = {};
                DWORD bytes = sizeof(buf) - sizeof(wchar_t);
                DWORD type = 0;
                if (RegQueryValueExW(key, face.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(buf), &bytes) != ERROR_SUCCESS ||
                    (type != REG_SZ && type != REG_EXPAND_SZ) || buf[0] == L'\0') {
                    break;
                }
                std::wstring mapped(buf);
                const size_t comma = mapped.find(L',');
                if (comma != std::wstring::npos) {
                    mapped.resize(comma);
                }
                while (!mapped.empty() && (mapped.back() == L' ' || mapped.back() == L'\t')) {
                    mapped.pop_back();
                }
                if (mapped.empty() || mapped == face) break;
                face = std::move(mapped);
            }
            RegCloseKey(key);
        }
    }
    return face.empty() ? std::wstring(L"Segoe UI") : face;
}

std::wstring readSystemDefaultLocaleName() {
    wchar_t locale[LOCALE_NAME_MAX_LENGTH] = {};
    if (GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH) > 0 && locale[0] != L'\0') {
        return std::wstring(locale);
    }
    return L"en-US";
}

// 在 sRGB 空间对基色与覆盖色按不透明度 alpha 做线性混合。
COLORREF blendColor(COLORREF base, COLORREF overlay, float alpha) {
    const float a = clamp01(alpha);
    const auto mix = [a](BYTE b, BYTE o) -> BYTE {
        return static_cast<BYTE>(std::lround(b * (1.0f - a) + o * a));
    };
    return RGB(mix(GetRValue(base), GetRValue(overlay)),
        mix(GetGValue(base), GetGValue(overlay)),
        mix(GetBValue(base), GetBValue(overlay)));
}

// 按 BT.601 感知亮度挑选可读前景色（亮背景返回深灰，暗背景返回纯白）。
COLORREF contrastTextOn(COLORREF bg) {
    const float luma = (0.299f * GetRValue(bg) + 0.587f * GetGValue(bg) + 0.114f * GetBValue(bg)) / 255.0f;
    return luma > 0.58f ? RGB(26, 28, 30) : RGB(255, 255, 255);
}

// 基于 Material You TonalSpot 算法从单一主题种子色推导完整明暗调色板：
// 低彩度灰色种子自动回退默认蓝色相；由主色相派生低彩度次色、+60° 和谐三色及微染主色的中性阶梯。
MaterialPalette buildMaterialPalette(COLORREF seed, bool dark) {
    MaterialPalette p{};
    p.dark = dark;
    p.seed = seed;

    const Oklch base = rgbToOklch(seed);
    const bool nearGray = base.C < 0.025f;
    const float primaryHue = nearGray ? 4.46f : base.H; // fallback to Pixel Blue hue (~255 deg)
    const float primaryC = nearGray ? 0.14f : std::clamp(base.C, 0.11f, 0.19f);
    const float secondaryC = std::clamp(primaryC * 0.34f, 0.032f, 0.052f);
    const float tertiaryHue = primaryHue + 1.04719755f; // +60 deg harmonious TonalSpot shift
    const float tertiaryC = std::clamp(primaryC * 0.72f, 0.08f, 0.145f);
    const float neutralC = nearGray ? 0.006f : 0.011f;
    const float neutralVarC = nearGray ? 0.012f : 0.022f;

    if (!dark) {
        p.primary = toneColor(0.50f, primaryC, primaryHue);
        p.onPrimary = RGB(255, 255, 255);
        p.primaryContainer = toneColor(0.90f, primaryC * 0.42f, primaryHue);
        p.onPrimaryContainer = toneColor(0.24f, primaryC * 0.75f, primaryHue);

        p.secondary = toneColor(0.49f, secondaryC, primaryHue);
        p.onSecondary = RGB(255, 255, 255);
        p.secondaryContainer = toneColor(0.905f, secondaryC * 0.95f, primaryHue);
        p.onSecondaryContainer = toneColor(0.24f, secondaryC * 1.15f, primaryHue);

        p.tertiary = toneColor(0.48f, tertiaryC, tertiaryHue);
        p.onTertiary = RGB(255, 255, 255);
        p.tertiaryContainer = toneColor(0.91f, tertiaryC * 0.38f, tertiaryHue);
        p.onTertiaryContainer = toneColor(0.24f, tertiaryC * 0.75f, tertiaryHue);

        p.surface = toneColor(0.985f, neutralC, primaryHue);
        p.surfaceContainerLowest = RGB(255, 255, 255);
        p.surfaceContainerLow = toneColor(0.972f, neutralC * 1.1f, primaryHue);
        p.surfaceContainer = toneColor(0.946f, neutralC * 1.35f, primaryHue);
        p.surfaceContainerHigh = toneColor(0.918f, neutralC * 1.55f, primaryHue);
        p.surfaceContainerHighest = toneColor(0.888f, neutralVarC * 0.9f, primaryHue);

        p.onSurface = toneColor(0.20f, neutralC, primaryHue);
        p.onSurfaceVariant = toneColor(0.44f, neutralVarC, primaryHue);
        p.outline = toneColor(0.57f, neutralVarC, primaryHue);
        p.outlineVariant = toneColor(0.84f, neutralVarC * 0.85f, primaryHue);

        p.inverseSurface = toneColor(0.26f, neutralC, primaryHue);
        p.inverseOnSurface = toneColor(0.95f, neutralC, primaryHue);
        p.inversePrimary = toneColor(0.80f, primaryC * 0.78f, primaryHue);

        p.error = RGB(179, 38, 30);
        p.onError = RGB(255, 255, 255);
        p.errorContainer = RGB(249, 222, 220);
        p.onErrorContainer = RGB(65, 14, 11);

        // Editorial workspace surface layering (Light)
        p.canvasBg = p.surfaceContainer;
        p.cardBg = p.surfaceContainerLowest;
        p.railBg = p.surfaceContainer;
        p.toolbarBg = p.surfaceContainerLow;
        // Browser-style top tab strip: noticeably tinted darker than pure-white workspace card so active tab pops cleanly
        p.tabBarBg = toneColor(0.895f, neutralVarC * 1.15f, primaryHue);
        p.tabActiveBg = p.cardBg;
        p.tabHoverBg = blendColor(p.tabBarBg, p.cardBg, 0.42f);
        p.tabButtonBg = blendColor(p.tabBarBg, p.cardBg, 0.50f);
        p.gutterBg = p.surfaceContainerLow;
        p.gutterText = p.onSurfaceVariant;
        p.caretLine = blendColor(p.cardBg, p.primaryContainer, 0.34f);
        p.selectionBg = blendColor(p.cardBg, p.primary, 0.20f);

        p.syntaxHeading = p.primary;
        p.syntaxMarker = blendColor(p.onSurfaceVariant, p.primary, 0.42f);
        p.syntaxLink = toneColor(0.46f, primaryC, primaryHue);
        p.syntaxCode = toneColor(0.46f, tertiaryC, tertiaryHue);
        p.syntaxQuote = p.onSurfaceVariant;
        p.syntaxFence = p.secondary;
        p.codeSurface = p.surfaceContainerHigh;
    } else {
        p.primary = toneColor(0.80f, primaryC * 0.82f, primaryHue);
        p.onPrimary = toneColor(0.23f, primaryC * 0.70f, primaryHue);
        p.primaryContainer = toneColor(0.35f, primaryC * 0.75f, primaryHue);
        p.onPrimaryContainer = toneColor(0.93f, primaryC * 0.38f, primaryHue);

        p.secondary = toneColor(0.79f, secondaryC, primaryHue);
        p.onSecondary = toneColor(0.24f, secondaryC, primaryHue);
        p.secondaryContainer = toneColor(0.34f, secondaryC * 1.15f, primaryHue);
        p.onSecondaryContainer = toneColor(0.92f, secondaryC * 0.65f, primaryHue);

        p.tertiary = toneColor(0.80f, tertiaryC * 0.78f, tertiaryHue);
        p.onTertiary = toneColor(0.24f, tertiaryC * 0.65f, tertiaryHue);
        p.tertiaryContainer = toneColor(0.35f, tertiaryC * 0.72f, tertiaryHue);
        p.onTertiaryContainer = toneColor(0.93f, tertiaryC * 0.35f, tertiaryHue);

        // Dark mode: pure neutral achromatic gray surfaces (zero theme hue tint) while keeping chromatic accents
        p.surface = toneColor(0.165f, 0.0f, 0.0f);
        p.surfaceContainerLowest = toneColor(0.135f, 0.0f, 0.0f);
        p.surfaceContainerLow = toneColor(0.205f, 0.0f, 0.0f);
        p.surfaceContainer = toneColor(0.235f, 0.0f, 0.0f);
        p.surfaceContainerHigh = toneColor(0.275f, 0.0f, 0.0f);
        p.surfaceContainerHighest = toneColor(0.320f, 0.0f, 0.0f);

        p.onSurface = toneColor(0.915f, 0.0f, 0.0f);
        p.onSurfaceVariant = toneColor(0.74f, 0.0f, 0.0f);
        p.outline = toneColor(0.58f, 0.0f, 0.0f);
        p.outlineVariant = toneColor(0.34f, 0.0f, 0.0f);

        p.inverseSurface = toneColor(0.91f, 0.0f, 0.0f);
        p.inverseOnSurface = toneColor(0.22f, 0.0f, 0.0f);
        p.inversePrimary = toneColor(0.49f, primaryC, primaryHue);

        p.error = RGB(242, 184, 181);
        p.onError = RGB(96, 20, 16);
        p.errorContainer = RGB(140, 29, 24);
        p.onErrorContainer = RGB(249, 222, 220);

        // Editorial workspace surface layering (Dark)
        p.canvasBg = p.surface;
        p.cardBg = p.surfaceContainerLow;
        p.railBg = p.surface;
        p.toolbarBg = p.surfaceContainer;
        // Browser-style top tab strip: deep pure-neutral obsidian strip darker than dark workspace card
        p.tabBarBg = toneColor(0.115f, 0.0f, 0.0f);
        p.tabActiveBg = p.cardBg;
        p.tabHoverBg = blendColor(p.tabBarBg, p.onSurface, 0.085f);
        p.tabButtonBg = blendColor(p.tabBarBg, p.cardBg, 0.72f);
        p.gutterBg = p.surfaceContainer;
        p.gutterText = p.onSurfaceVariant;
        p.caretLine = blendColor(p.cardBg, p.onSurface, 0.055f);
        p.selectionBg = blendColor(p.cardBg, p.primary, 0.30f);

        p.syntaxHeading = p.primary;
        p.syntaxMarker = blendColor(p.onSurfaceVariant, p.primary, 0.45f);
        p.syntaxLink = p.primary;
        p.syntaxCode = p.tertiary;
        p.syntaxQuote = p.onSurfaceVariant;
        p.syntaxFence = p.secondary;
        p.codeSurface = p.surfaceContainerHigh;
    }

    return p;
}

MaterialPalette buildPaletteForSettings(const AppSettings& settings) {
    const bool dark = settings.themeMode == ThemeMode::Dark
        ? true
        : (settings.themeMode == ThemeMode::Light ? false : readSystemDarkMode());

    const auto& presets = accentPresets();
    COLORREF seed = readSystemAccent();
    if (settings.accentIndex > 0 && static_cast<size_t>(settings.accentIndex) < presets.size()) {
        seed = presets[static_cast<size_t>(settings.accentIndex)].seed;
    }
    return buildMaterialPalette(seed, dark);
}

// 从注册表加载应用设置：优先读取新键 Software\Edit Markdown；若尚不存在则回退读取
// 旧版遗留键 Software\Moying 并在加载后立即写回新键完成自动迁移，同时钳制各字段合法范围。
AppSettings loadSettings() {
    AppSettings s{};
    HKEY key = nullptr;
    bool migratedFromLegacy = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsRegKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kLegacySettingsRegKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
            return s;
        }
        migratedFromLegacy = true;
    }
    s.wordWrap = readRegDword(key, L"WordWrap", 1) != 0;
    s.syncScroll = readRegDword(key, L"SyncScroll", 1) != 0;
    s.limitLineWidth = readRegDword(key, L"LimitLineWidth", 1) != 0;
    s.syntaxBarExpanded = readRegDword(key, L"SyntaxBarExpanded", 1) != 0;
    s.railExpanded = readRegDword(key, L"RailExpanded", 1) != 0;
    const int themeRaw = static_cast<int>(readRegDword(key, L"ThemeMode", 0));
    s.themeMode = (themeRaw >= 0 && themeRaw <= 2) ? static_cast<ThemeMode>(themeRaw) : ThemeMode::System;
    const int langRaw = static_cast<int>(readRegDword(key, L"LanguageMode", 0));
    s.languageMode = (langRaw >= 0 && langRaw <= 2) ? static_cast<LanguageMode>(langRaw) : LanguageMode::System;
    const int accentRaw = static_cast<int>(readRegDword(key, L"AccentIndex", 0));
    s.accentIndex = (accentRaw >= 0 && static_cast<size_t>(accentRaw) < kAccentPresetCount) ? accentRaw : 0;
    const int viewRaw = static_cast<int>(readRegDword(key, L"ViewMode", 0));
    s.viewMode = (viewRaw >= 0 && viewRaw <= 2) ? static_cast<ViewMode>(viewRaw) : ViewMode::Split;
    const int previewPosRaw = static_cast<int>(readRegDword(key, L"PreviewPosition", 0));
    s.previewPosition = (previewPosRaw >= 0 && previewPosRaw <= 1)
        ? static_cast<PreviewPosition>(previewPosRaw)
        : PreviewPosition::Left;
    const int railPosRaw = static_cast<int>(readRegDword(key, L"RailPosition", static_cast<DWORD>(RailPosition::Bottom)));
    s.railPosition = (railPosRaw >= 0 && railPosRaw <= 2)
        ? static_cast<RailPosition>(railPosRaw)
        : RailPosition::Bottom;
    s.fontSizePt = std::clamp(static_cast<int>(readRegDword(key, L"FontSizePt", 12)), 10, 20);
    s.splitPercent = std::clamp(static_cast<int>(readRegDword(key, L"SplitPercent", 50)), 20, 80);
    s.fonts.zh = readRegString(key, L"FontZh");
    s.fonts.en = readRegString(key, L"FontEn");
    s.fonts.code = readRegString(key, L"FontCode");
    s.fonts.math = readRegString(key, L"FontMath");
    RegCloseKey(key);
    if (migratedFromLegacy) {
        saveSettings(s);
    }
    return s;
}

// 将当前应用设置（视图、主题、字号、分栏比例及四类字体配置）持久化到当前用户注册表。
void saveSettings(const AppSettings& settings) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS) {
        return;
    }
    writeRegDword(key, L"WordWrap", settings.wordWrap ? 1u : 0u);
    writeRegDword(key, L"SyncScroll", settings.syncScroll ? 1u : 0u);
    writeRegDword(key, L"LimitLineWidth", settings.limitLineWidth ? 1u : 0u);
    writeRegDword(key, L"SyntaxBarExpanded", settings.syntaxBarExpanded ? 1u : 0u);
    writeRegDword(key, L"RailExpanded", settings.railExpanded ? 1u : 0u);
    writeRegDword(key, L"ThemeMode", static_cast<DWORD>(settings.themeMode));
    writeRegDword(key, L"LanguageMode", static_cast<DWORD>(settings.languageMode));
    writeRegDword(key, L"AccentIndex", static_cast<DWORD>(settings.accentIndex));
    writeRegDword(key, L"ViewMode", static_cast<DWORD>(settings.viewMode));
    writeRegDword(key, L"PreviewPosition", static_cast<DWORD>(settings.previewPosition));
    writeRegDword(key, L"RailPosition", static_cast<DWORD>(settings.railPosition));
    writeRegDword(key, L"FontSizePt", static_cast<DWORD>(settings.fontSizePt));
    writeRegDword(key, L"SplitPercent", static_cast<DWORD>(settings.splitPercent));
    writeRegString(key, L"FontZh", settings.fonts.zh);
    writeRegString(key, L"FontEn", settings.fonts.en);
    writeRegString(key, L"FontCode", settings.fonts.code);
    writeRegString(key, L"FontMath", settings.fonts.math);
    RegCloseKey(key);
}

} // namespace moying
