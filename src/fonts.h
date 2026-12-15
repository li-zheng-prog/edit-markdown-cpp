#pragma once
// 系统字体枚举、分类筛选、预设匹配及中英混排 DirectWrite 回退链模块。
#include <windows.h>
#include <dwrite.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// 可独立配置的 4 类字体槽位（中文 / 英文 / 等宽代码 / 数学公式）
enum class FontCategory : int {
    Chinese = 0,
    English = 1,
    Code = 2,
    Math = 3,
};

inline constexpr size_t kFontCategoryCount = 4;

// 用户持久化的字体偏好（空字符串表示“跟随系统”）
struct FontConfig {
    std::wstring zh;   // empty = Follow System
    std::wstring en;   // empty = Follow System
    std::wstring code; // empty = Follow System (Consolas / Courier New)
    std::wstring math; // empty = Follow System (Cambria Math / Segoe UI Symbol)

    std::wstring& at(FontCategory cat) {
        switch (cat) {
        case FontCategory::Chinese: return zh;
        case FontCategory::English: return en;
        case FontCategory::Code: return code;
        case FontCategory::Math: return math;
        }
        return zh;
    }

    const std::wstring& at(FontCategory cat) const {
        switch (cat) {
        case FontCategory::Chinese: return zh;
        case FontCategory::English: return en;
        case FontCategory::Code: return code;
        case FontCategory::Math: return math;
        }
        return zh;
    }

    bool isAllDefault() const {
        return zh.empty() && en.empty() && code.empty() && math.empty();
    }

    bool operator==(const FontConfig& o) const {
        return zh == o.zh && en == o.en && code == o.code && math == o.math;
    }
    bool operator!=(const FontConfig& o) const { return !(*this == o); }
};

struct ResolvedFonts {
    std::wstring zh;
    std::wstring en;
    std::wstring code;
    std::wstring math;

    bool operator==(const ResolvedFonts& o) const {
        return zh == o.zh && en == o.en && code == o.code && math == o.math;
    }
    bool operator!=(const ResolvedFonts& o) const { return !(*this == o); }
};

struct InstalledFontInfo {
    std::wstring familyName;   // Canonical family name (en-US preferred) persisted in settings
    std::wstring displayZh;    // Localized zh-CN name (fallback to familyName)
    std::wstring displayEn;    // Localized en-US name (fallback to familyName)
    bool supportsCjk = false;
    bool supportsLatin = false;
    bool isMonospace = false;
    bool isDedicatedCode = false;
    bool isOpenTypeMath = false;
    bool supportsMathSymbols = false;
    bool isSymbolOnly = false;
};

struct FontPresetInfo {
    const wchar_t* nameZh;
    const wchar_t* nameEn;
    const wchar_t* descZh;
    const wchar_t* descEn;
};

inline constexpr size_t kFontPresetCount = 4; // 0 = System, 1 = Modern Sans, 2 = Academic Serif, 3 = Literary

const std::array<FontPresetInfo, kFontPresetCount>& fontPresetInfos();
const wchar_t* fontCategoryLabel(FontCategory category, bool englishUi);

// Enumerates installed Windows fonts via DirectWrite (typographically grouped, no @-vertical aliases).
std::vector<InstalledFontInfo> enumerateSystemFonts();

// Process-wide cached system font catalog (invalidate on WM_FONTCHANGE).
const std::vector<InstalledFontInfo>& cachedSystemFonts();
void invalidateSystemFontCache();
// Releases cached system font catalog vectors when leaving Settings (keeping lightweight system default font).
void trimSystemFontCache();
// Starts low-priority background prewarm of the system font catalog (safe to call after window is shown).
void prewarmSystemFontsAsync();
// Cancels and joins any in-flight background font prewarm thread before process exit.
void shutdownSystemFontPrewarm();

// Filtered, ranked list of installed fonts suitable for a given category.
std::vector<const InstalledFontInfo*> fontsForCategory(
    const std::vector<InstalledFontInfo>& catalog, FontCategory category);

// Looks up localized display name for a stored canonical family name.
std::wstring fontDisplayName(
    const std::vector<InstalledFontInfo>& catalog,
    std::wstring_view familyName,
    bool englishUi);

// Builds adaptive FontConfig for a preset (0..kFontPresetCount-1) using fonts installed on this machine.
FontConfig buildFontPresetConfig(size_t presetIndex, const std::vector<InstalledFontInfo>& catalog);

// Matches current FontConfig against presets; returns 0..kFontPresetCount-1 or -1 if custom.
int matchFontPreset(const FontConfig& config, const std::vector<InstalledFontInfo>& catalog);

// Resolves empty / uninstalled entries in FontConfig to guaranteed-available system font families.
ResolvedFonts resolveFontConfig(const FontConfig& config, const std::vector<InstalledFontInfo>& catalog);
ResolvedFonts resolveFontConfig(const FontConfig& config);
// Cold-start optimistic font resolution: fills empty slots with system defaults and trusts
// non-empty persisted names without touching DirectWrite or EnumFontFamiliesExW.
ResolvedFonts resolveFontConfigFast(const FontConfig& config);

// Process-wide cached system default UI font family (re-read only on refreshSystemDefaultFontCache()).
const std::wstring& systemDefaultFontFamilyCached();
void refreshSystemDefaultFontCache();

// Preferred default Windows code font ("Consolas" with fallback to "Courier New").
const wchar_t* defaultCodeFontFamily();

// Preferred default Windows math font ("Cambria Math" with fallback to "Segoe UI Symbol").
const wchar_t* defaultMathFontFamily();

// Formats Scintilla composite face specification ("Primary|Cjk" when distinct, else "Primary").
std::string formatScintillaFontSpec(std::wstring_view primaryFamily, std::wstring_view cjkFamily);

// Unicode CJK / Chinese script classification (UTF-16 aware, handles surrogate pairs).
bool isCjkCodePoint(uint32_t cp);

struct ScriptFontRun {
    uint32_t start = 0;  // UTF-16 code unit offset
    uint32_t length = 0; // UTF-16 code unit count
    bool isCjk = false;
};

// Splits UTF-16 text into contiguous CJK vs non-CJK runs (with context-aware quote/dash binding).
std::vector<ScriptFontRun> splitScriptFontRuns(std::wstring_view text);

// Applies explicit CJK/Latin family overrides onto an IDWriteTextLayout over [rangeStart, rangeStart + text.size()).
void applyMixedScriptFonts(
    IDWriteTextLayout* layout,
    std::wstring_view text,
    uint32_t rangeStart,
    std::wstring_view primaryFamily,
    std::wstring_view cjkFamily);

// Attaches a DirectWrite IDWriteFontFallback chain (CJK -> cjkFamily, optional Math -> mathFallbackFamily, then system).
void applyFontFallback(
    IDWriteFactory* dwriteFactory,
    IDWriteTextFormat* format,
    std::wstring_view cjkFamily,
    std::wstring_view mathFallbackFamily = {});

} // namespace moying
