// ============================================================================
// @file    src/fonts.h
// @module  core.fonts
// @layer   Core
// @brief   System font discovery, categorization, preset matching, resolution, and DirectWrite fallback APIs.
// @deps    Win32 (<windows.h>), DirectWrite (<dwrite.h>), STL
// @exports FontCategory, FontConfig, ResolvedFonts, InstalledFontInfo, FontPresetInfo, ScriptFontRun, catalog/cache/prewarm APIs, preset/resolution helpers, mixed-script and DirectWrite fallback helpers
// @index
//   [SECTION:TYPES_AND_CONFIG] Font categories, user config, resolved set, and catalog metadata
//   [SECTION:METADATA_AND_CATALOG] UI labels, system font enumeration, cache lifecycle, and filtering
//   [SECTION:PRESETS_AND_RESOLUTION] Preset builders, matching, default family probes, and resolution
//   [SECTION:SCRIPT_RUNS_AND_FALLBACK] Scintilla font spec, CJK script splitting, and DirectWrite fallback
// @invariants
//   - All family names are UTF-16 (std::wstring/wstring_view), except formatScintillaFontSpec() which returns UTF-8.
//   - Empty strings in FontConfig slots mean "follow system/category default"; ResolvedFonts always holds non-empty family names.
//   - ScriptFontRun start/length are UTF-16 code-unit offsets matching DirectWrite DWRITE_TEXT_RANGE.
//   - cachedSystemFonts() returns an immutable shared_ptr snapshot; systemDefaultFontFamilyCached() returns by value.
// ============================================================================

#pragma once
#include <windows.h>
#include <dwrite.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// ----------------------------------------------------------------------------
// [SECTION:TYPES_AND_CONFIG] Font categories, user config, resolved set, and catalog metadata
// ----------------------------------------------------------------------------

// User-configurable typography slots, indexed 0..kFontCategoryCount-1.
enum class FontCategory : int {
    Chinese = 0,
    English = 1,
    Code = 2,
    Math = 3,
};

inline constexpr size_t kFontCategoryCount = 4;

// Per-category user font selection; an empty string means "use system/category default".
struct FontConfig {
    std::wstring zh;
    std::wstring en;
    std::wstring code;
    std::wstring math;

    // Mutable slot accessor; falls back to zh on out-of-range enum values.
    std::wstring& at(FontCategory cat) {
        switch (cat) {
        case FontCategory::Chinese: return zh;
        case FontCategory::English: return en;
        case FontCategory::Code: return code;
        case FontCategory::Math: return math;
        }
        return zh;
    }

    // Const slot accessor; falls back to zh on out-of-range enum values.
    const std::wstring& at(FontCategory cat) const {
        switch (cat) {
        case FontCategory::Chinese: return zh;
        case FontCategory::English: return en;
        case FontCategory::Code: return code;
        case FontCategory::Math: return math;
        }
        return zh;
    }

    // True when every category uses its implicit default font.
    bool isAllDefault() const {
        return zh.empty() && en.empty() && code.empty() && math.empty();
    }

    bool operator==(const FontConfig& o) const {
        return zh == o.zh && en == o.en && code == o.code && math == o.math;
    }
    bool operator!=(const FontConfig& o) const { return !(*this == o); }
};

// Concrete, non-empty DirectWrite/GDI family names resolved from a FontConfig.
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

// Capability metadata for one installed DirectWrite font family.
struct InstalledFontInfo {
    std::wstring familyName;         // Canonical English (or first-locale) family name; excludes '@' vertical aliases.
    std::wstring displayZh;          // Localized Chinese display name (falls back to familyName).
    std::wstring displayEn;          // Localized English display name (falls back to familyName).
    bool supportsCjk = false;        // Covers probe Han ideographs.
    bool supportsLatin = false;      // Covers basic Latin letters and digits.
    bool isMonospace = false;        // Fixed-pitch font per DirectWrite or glyph-advance probe.
    bool isDedicatedCode = false;    // Monospace font matching known programming-font families.
    bool isOpenTypeMath = false;     // Contains an OpenType 'MATH' table.
    bool supportsMathSymbols = false;// OpenType MATH font or covers >= 4 probe math symbols.
    bool isSymbolOnly = false;       // Symbol/icon/emoji family excluded from text pickers.
};

// Static localized name and description strings for one built-in font preset.
struct FontPresetInfo {
    const wchar_t* nameZh;
    const wchar_t* nameEn;
    const wchar_t* descZh;
    const wchar_t* descEn;
};

inline constexpr size_t kFontPresetCount = 4;

// ----------------------------------------------------------------------------
// [SECTION:METADATA_AND_CATALOG] UI labels, system font enumeration, cache lifecycle, and filtering
// ----------------------------------------------------------------------------

// Returns static metadata for all kFontPresetCount built-in presets.
const std::array<FontPresetInfo, kFontPresetCount>& fontPresetInfos();
// Returns localized UI label for a font category (English when englishUi is true, else Chinese).
const wchar_t* fontCategoryLabel(FontCategory category, bool englishUi);

// Synchronously scans the DirectWrite system font collection and classifies all non-vertical families,
// sorted case-insensitively by familyName. Returns an empty vector if DirectWrite fails to initialize.
std::vector<InstalledFontInfo> enumerateSystemFonts();

// Returns an immutable snapshot of the process-global system font catalog, adopting a ready/in-flight
// async prewarm or enumerating synchronously on first access.
std::shared_ptr<const std::vector<InstalledFontInfo>> cachedSystemFonts();
// Clears catalog, DirectWrite fallback cache, and system default font cache; bumps generation
// so stale prewarm results are discarded. Call when system fonts change (WM_FONTCHANGE).
void invalidateSystemFontCache();
// Releases cached catalog and fallback memory when idle (leaves catalog intact if prewarm is running).
void trimSystemFontCache();
// Starts a low-priority background thread to enumerate system fonts ahead of UI demand.
void prewarmSystemFontsAsync();
// Cancels and joins any active prewarm thread and releases cached DirectWrite fallback COM objects.
void shutdownSystemFontPrewarm();

// Filters non-symbol fonts from catalog for the given category, ordered by curated preference then name.
// Returned pointers borrow directly from catalog.
std::vector<const InstalledFontInfo*> fontsForCategory(
    const std::vector<InstalledFontInfo>& catalog, FontCategory category);

// Resolves the localized UI display name for familyName (returns localized "System Default" when empty,
// or familyName verbatim if not found in catalog).
std::wstring fontDisplayName(
    const std::vector<InstalledFontInfo>& catalog,
    std::wstring_view familyName,
    bool englishUi);

// ----------------------------------------------------------------------------
// [SECTION:PRESETS_AND_RESOLUTION] Preset builders, matching, default family probes, and resolution
// ----------------------------------------------------------------------------

// Builds a FontConfig for presetIndex (0..kFontPresetCount-1) by selecting the first installed
// candidate per slot; index 0 or out-of-range returns an all-default (empty) FontConfig.
FontConfig buildFontPresetConfig(size_t presetIndex, const std::vector<InstalledFontInfo>& catalog);

// Returns matching preset index (0..kFontPresetCount-1), or -1 if config does not match any preset.
int matchFontPreset(const FontConfig& config, const std::vector<InstalledFontInfo>& catalog);

// Resolves config slots against an explicit catalog, falling back to category defaults if missing.
ResolvedFonts resolveFontConfig(const FontConfig& config, const std::vector<InstalledFontInfo>& catalog);
// Resolves config using the cached catalog if ready, or targeted GDI/DirectWrite probes without full scan.
ResolvedFonts resolveFontConfig(const FontConfig& config);
// Zero-enumeration fast path: substitutes defaults for empty slots and passes non-empty names unverified.
ResolvedFonts resolveFontConfigFast(const FontConfig& config);

// Returns a thread-safe copy of the cached Windows default UI font family.
std::wstring systemDefaultFontFamilyCached();
// Re-queries the Windows default UI font family and updates the process cache.
void refreshSystemDefaultFontCache();

// Returns the process-cached default monospace code font ("Consolas" or fallback "Courier New").
const wchar_t* defaultCodeFontFamily();

// Returns the process-cached default math font ("Cambria Math" -> "Cambria" -> "Times New Roman" -> "Segoe UI Symbol").
const wchar_t* defaultMathFontFamily();

// ----------------------------------------------------------------------------
// [SECTION:SCRIPT_RUNS_AND_FALLBACK] Scintilla font spec, CJK script splitting, and DirectWrite fallback
// ----------------------------------------------------------------------------

// Formats a UTF-8 Scintilla font specification ("Primary|CJK" when distinct, else single family).
std::string formatScintillaFontSpec(std::wstring_view primaryFamily, std::wstring_view cjkFamily);

// Returns true for CJK ideographs, radicals, kana, CJK/fullwidth punctuation, and Extension B-G planes.
bool isCjkCodePoint(uint32_t cp);

// Contiguous UTF-16 code-unit run classified as CJK or primary/Latin script.
struct ScriptFontRun {
    uint32_t start = 0;   // Starting UTF-16 code-unit offset.
    uint32_t length = 0;  // Length in UTF-16 code units.
    bool isCjk = false;
};

// Splits UTF-16 text into alternating CJK vs non-CJK runs, assigning ambiguous punctuation
// (curly quotes, em-dash, ellipsis, middle dot) to the surrounding strong script.
std::vector<ScriptFontRun> splitScriptFontRuns(std::wstring_view text);

// Applies cjkFamily to CJK runs inside layout beginning at UTF-16 offset rangeStart.
// No-op when families match or text contains only characters below U+00B7.
void applyMixedScriptFonts(
    IDWriteTextLayout* layout,
    std::wstring_view text,
    uint32_t rangeStart,
    std::wstring_view primaryFamily,
    std::wstring_view cjkFamily);

// Attaches a cached DirectWrite 2 custom font fallback chain prioritizing cjkFamily and optional
// mathFallbackFamily before the system fallback. Silently no-ops if DirectWrite 2 is unavailable.
void applyFontFallback(
    IDWriteFactory* dwriteFactory,
    IDWriteTextFormat* format,
    std::wstring_view cjkFamily,
    std::wstring_view mathFallbackFamily = {});

}
