// ============================================================================
// @file    src/fonts.cpp
// @module  core.fonts
// @layer   Core
// @brief   DirectWrite/GDI font enumeration, async catalog caching, preset resolution, mixed-script splitting, and fallback chains.
// @deps    fonts.h, dx_loader.h, theme.h, DirectWrite 1/2 (<dwrite_1.h>, <dwrite_2.h>), Win32 Registry/GDI, STL
// @exports Implements fonts.h; internal font capability probes, prewarm worker, and DirectWrite fallback LRU cache
// @index
//   [SECTION:INTERNAL_HELPERS] COM RAII wrapper, string matching, font capability probes, and UTF-16 helpers
//   [SECTION:CACHE_STATE_AND_ENUMERATION] Process-wide cache state, registry/GDI probes, and DirectWrite enumeration
//   [SECTION:PUBLIC_CATALOG_AND_PREWARM] Preset/category labels, cached catalog access, async prewarming, and filtering
//   [SECTION:PRESETS_AND_RESOLUTION] Preset builders, matching, default family probes, and config resolution
//   [SECTION:SCRIPT_RUNS_AND_FALLBACK] Scintilla font spec, mixed-script CJK run splitting, and DirectWrite fallback chain
// @invariants
//   - DirectWrite is loaded dynamically via dx_loader.h; every DWrite call must tolerate unavailable/older interfaces.
//   - g_catalogGen guards against a stale background prewarm publishing data after invalidateSystemFontCache().
//   - g_fallbackCache holds AddRef'd IDWriteFactory/IDWriteFontFallback pointers that must be released on shutdownSystemFontPrewarm().
//   - All UTF-16 run splitting preserves surrogate pairs and emits code-unit offsets compatible with DWRITE_TEXT_RANGE.
// ============================================================================

#include "fonts.h"
#include "com_ptr.h"
#include "dx_loader.h"
#include "theme.h"
#include <dwrite_1.h>
#include <dwrite_2.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cwctype>
#include <initializer_list>
#include <mutex>
#include <thread>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:INTERNAL_HELPERS] COM RAII wrapper, string matching, font capability probes, and UTF-16 helpers
// ----------------------------------------------------------------------------

// Minimal non-copyable COM smart pointer alias backed by ComPtr (safe swap-before-release).
template <typename T>
using LocalComPtr = ComPtr<T>;

bool iequals(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

bool iless(std::wstring_view a, std::wstring_view b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const wint_t ca = std::towlower(a[i]);
        const wint_t cb = std::towlower(b[i]);
        if (ca != cb) return ca < cb;
    }
    return a.size() < b.size();
}

bool istartsWith(std::wstring_view s, std::wstring_view prefix) {
    if (s.size() < prefix.size()) return false;
    return iequals(s.substr(0, prefix.size()), prefix);
}

bool icontains(std::wstring_view haystack, std::wstring_view needle) {
    if (needle.empty() || haystack.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (iequals(haystack.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

// Matches well-known programming monospace families to rank dedicated code fonts above general monospace fonts.
bool isDedicatedCodeFamily(std::wstring_view name) {
    static constexpr const wchar_t* kExactOrPrefix[] = {
        L"Consolas",
        L"JetBrains Mono",
        L"JetBrainsMono",
        L"Cascadia Code",
        L"Cascadia Mono",
        L"Fira Code",
        L"Fira Mono",
        L"FiraCode",
        L"Source Code Pro",
        L"Maple Mono",
        L"Sarasa Mono",
        L"Sarasa Term",
        L"Sarasa Fixed",
        L"Hack",
        L"Iosevka",
        L"Menlo",
        L"Monaco",
        L"SF Mono",
        L"Inconsolata",
        L"Cousine",
        L"Anonymous Pro",
        L"Input Mono",
        L"Meslo",
        L"Monaspace",
        L"0xProto",
        L"JuliaMono",
        L"Lilex",
    };
    for (const wchar_t* entry : kExactOrPrefix) {
        if (iequals(name, entry) || istartsWith(name, entry)) return true;
    }
    return icontains(name, L" Mono") || icontains(name, L" Code") || icontains(name, L"Nerd Font");
}

// Reads a localized family name for locale (or index 0 when locale is null/empty).
std::wstring readLocalizedName(IDWriteLocalizedStrings* names, const wchar_t* locale) {
    if (!names) return {};
    UINT32 index = 0;
    BOOL exists = FALSE;
    if (locale && locale[0] != L'\0') {
        if (FAILED(names->FindLocaleName(locale, &index, &exists)) || !exists) {
            return {};
        }
    } else if (names->GetCount() == 0) {
        return {};
    }
    UINT32 len = 0;
    if (FAILED(names->GetStringLength(index, &len)) || len == 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    if (FAILED(names->GetString(index, out.data(), len + 1))) return {};
    return out;
}

bool hasChar(IDWriteFont* font, uint32_t cp) {
    if (!font) return false;
    BOOL exists = FALSE;
    return SUCCEEDED(font->HasCharacter(cp, &exists)) && exists;
}

// Perf: fetches sorted Unicode range table once per font so probe checks use binary search instead of COM calls.
bool readUnicodeRanges(IDWriteFont1* font1, std::vector<DWRITE_UNICODE_RANGE>& outRanges) {
    outRanges.clear();
    if (!font1) return false;
    UINT32 count = 0;
    const HRESULT hr = font1->GetUnicodeRanges(0, nullptr, &count);
    if (count == 0 || (hr != E_NOT_SUFFICIENT_BUFFER && FAILED(hr))) {
        return false;
    }
    outRanges.resize(count);
    UINT32 actual = 0;
    if (FAILED(font1->GetUnicodeRanges(count, outRanges.data(), &actual))) {
        outRanges.clear();
        return false;
    }
    outRanges.resize(actual);
    std::sort(outRanges.begin(), outRanges.end(),
        [](const DWRITE_UNICODE_RANGE& a, const DWRITE_UNICODE_RANGE& b) {
            return a.first < b.first;
        });
    return !outRanges.empty();
}

bool rangesContainChar(const std::vector<DWRITE_UNICODE_RANGE>& ranges, uint32_t cp) {
    auto it = std::upper_bound(ranges.begin(), ranges.end(), cp,
        [](uint32_t value, const DWRITE_UNICODE_RANGE& r) {
            return value < r.first;
        });
    if (it == ranges.begin()) return false;
    --it;
    return cp >= it->first && cp <= it->last;
}

// Heuristic filter restricting expensive OpenType 'MATH' table loads to likely math families.
bool isMathCandidateFamily(std::wstring_view name) {
    return icontains(name, L"Math") ||
           istartsWith(name, L"STIX") ||
           istartsWith(name, L"TeX") ||
           istartsWith(name, L"Neo Euler") ||
           istartsWith(name, L"Euler") ||
           istartsWith(name, L"Computer Modern") ||
           istartsWith(name, L"CMU ");
}

// Icon, emoji, and dingbat families excluded from text font categories even when IsSymbolFont() is false.
bool isKnownExcludedSymbolFamily(std::wstring_view name) {
    static constexpr const wchar_t* kExcluded[] = {
        L"Segoe MDL2 Assets",
        L"Segoe Fluent Icons",
        L"HoloLens MDL2 Assets",
        L"Segoe UI Emoji",
        L"Webdings",
        L"Wingdings",
        L"Wingdings 2",
        L"Wingdings 3",
        L"Marlett",
        L"Symbol",
        L"Bookshelf Symbol 7",
        L"MT Extra",
        L"MS Outlook",
        L"MS Reference Specialty",
    };
    for (const wchar_t* ex : kExcluded) {
        if (iequals(name, ex)) return true;
    }
    return false;
}

// Perf: prefers IDWriteFont1::IsMonospacedFont(); only creates IDWriteFontFace for known code fonts
// whose OS/2 fixed-pitch bit is unset, comparing design advance widths across 6 representative glyphs.
bool detectMonospaceLazy(
    IDWriteFont* font,
    IDWriteFont1* font1,
    std::wstring_view familyName,
    LocalComPtr<IDWriteFontFace>& face) {
    if (!font) return false;
    if (font1 && font1->IsMonospacedFont()) return true;
    if (!isDedicatedCodeFamily(familyName)) return false;
    if (!face) {
        font->CreateFontFace(face.put());
    }
    if (!face) return false;
    static constexpr UINT32 kSamples[6] = {'i', 'l', 'm', 'W', '0', '{'};
    UINT16 glyphs[6] = {};
    if (FAILED(face->GetGlyphIndices(kSamples, 6, glyphs))) return false;
    for (UINT16 g : glyphs) {
        if (g == 0) return false;
    }
    DWRITE_GLYPH_METRICS metrics[6] = {};
    if (FAILED(face->GetDesignGlyphMetrics(glyphs, 6, metrics, FALSE))) return false;
    const UINT32 w0 = metrics[0].advanceWidth;
    if (w0 == 0) return false;
    for (int i = 1; i < 6; ++i) {
        const int diff = std::abs(static_cast<int>(metrics[i].advanceWidth) - static_cast<int>(w0));
        if (diff > 2) return false;
    }
    return true;
}

// Win32: prefers en-us as the locale-independent canonical family key and rejects '@' GDI vertical aliases.
std::wstring extractCanonicalFamilyName(IDWriteFontFamily* family, std::wstring* outEn = nullptr, std::wstring* outZh = nullptr) {
    if (!family) return {};
    LocalComPtr<IDWriteLocalizedStrings> names;
    if (FAILED(family->GetFamilyNames(names.put())) || !names || names->GetCount() == 0) return {};

    std::wstring enName = readLocalizedName(names.get(), L"en-us");
    if (enName.empty()) enName = readLocalizedName(names.get(), L"en-US");
    std::wstring zhName;
    if (outZh) {
        zhName = readLocalizedName(names.get(), L"zh-cn");
        if (zhName.empty()) zhName = readLocalizedName(names.get(), L"zh-CN");
        if (zhName.empty()) zhName = readLocalizedName(names.get(), L"zh-hans");
        if (zhName.empty()) zhName = readLocalizedName(names.get(), L"zh-tw");
    }

    std::wstring firstName = readLocalizedName(names.get(), nullptr);
    std::wstring canonical = !enName.empty() ? enName : firstName;
    if (canonical.empty() || canonical[0] == L'@') return {};
    if (outEn) *outEn = !enName.empty() ? std::move(enName) : canonical;
    if (outZh) *outZh = !zhName.empty() ? std::move(zhName) : canonical;
    return canonical;
}

// Resolves a requested family name against collection via fast FindFamilyName, then linear localized fallback.
std::wstring resolveFamilyDirect(IDWriteFontCollection* collection, const std::wstring& requested) {
    if (!collection || requested.empty()) return {};

    UINT32 index = 0;
    BOOL exists = FALSE;
    if (SUCCEEDED(collection->FindFamilyName(requested.c_str(), &index, &exists)) && exists) {
        LocalComPtr<IDWriteFontFamily> family;
        if (SUCCEEDED(collection->GetFontFamily(index, family.put())) && family) {
            std::wstring canonical = extractCanonicalFamilyName(family.get());
            if (!canonical.empty()) return canonical;
        }
    }

    const UINT32 familyCount = collection->GetFontFamilyCount();
    for (UINT32 i = 0; i < familyCount; ++i) {
        LocalComPtr<IDWriteFontFamily> family;
        if (FAILED(collection->GetFontFamily(i, family.put())) || !family) continue;
        std::wstring enName;
        std::wstring zhName;
        std::wstring canonical = extractCanonicalFamilyName(family.get(), &enName, &zhName);
        if (canonical.empty()) continue;
        if (iequals(canonical, requested) || iequals(enName, requested) || iequals(zhName, requested)) {
            return canonical;
        }
    }
    return {};
}

// Win32: checks for an OpenType 'MATH' table and immediately releases the DirectWrite-pinned table context.
bool detectOpenTypeMath(IDWriteFontFace* face) {
    if (!face) return false;
    const void* tableData = nullptr;
    UINT32 tableSize = 0;
    void* tableContext = nullptr;
    BOOL exists = FALSE;
    const UINT32 mathTag = DWRITE_MAKE_OPENTYPE_TAG('M', 'A', 'T', 'H');
    if (SUCCEEDED(face->TryGetFontTable(mathTag, &tableData, &tableSize, &tableContext, &exists)) && exists) {
        face->ReleaseFontTable(tableContext);
        return true;
    }
    return false;
}

const InstalledFontInfo* findInstalled(const std::vector<InstalledFontInfo>& catalog, std::wstring_view name) {
    if (name.empty()) return nullptr;
    for (const auto& info : catalog) {
        if (iequals(info.familyName, name) ||
            iequals(info.displayZh, name) ||
            iequals(info.displayEn, name)) {
            return &info;
        }
    }
    return nullptr;
}

std::wstring pickFirstInstalled(
    const std::vector<InstalledFontInfo>& catalog,
    std::initializer_list<const wchar_t*> candidates) {
    for (const wchar_t* c : candidates) {
        if (const auto* info = findInstalled(catalog, c)) {
            return info->familyName;
        }
    }
    return {};
}

int rankInList(std::wstring_view name, std::initializer_list<const wchar_t*> preferred) {
    int idx = 0;
    for (const wchar_t* p : preferred) {
        if (iequals(name, p)) return idx;
        ++idx;
    }
    return 10000;
}

// Punctuation shared between CJK and Latin typography (curly quotes, em-dash, ellipsis, middle dot).
bool isAmbiguousCjkPunct(uint32_t cp) {
    return cp == 0x2018 || cp == 0x2019 ||
           cp == 0x201C || cp == 0x201D ||
           cp == 0x2014 || cp == 0x2026 ||
           cp == 0x00B7;
}

// Decodes one Unicode scalar value from UTF-16 text and sets step to 1 (BMP/unpaired) or 2 (surrogate pair).
uint32_t decodeUtf16(std::wstring_view text, size_t idx, size_t& step) {
    const uint16_t w0 = static_cast<uint16_t>(text[idx]);
    if (w0 >= 0xD800 && w0 <= 0xDBFF && idx + 1 < text.size()) {
        const uint16_t w1 = static_cast<uint16_t>(text[idx + 1]);
        if (w1 >= 0xDC00 && w1 <= 0xDFFF) {
            step = 2;
            return 0x10000u + ((static_cast<uint32_t>(w0 - 0xD800) << 10) | static_cast<uint32_t>(w1 - 0xDC00));
        }
    }
    step = 1;
    return w0;
}

// ----------------------------------------------------------------------------
// [SECTION:CACHE_STATE_AND_ENUMERATION] Process-wide cache state, registry/GDI probes, and DirectWrite enumeration
// ----------------------------------------------------------------------------

std::shared_ptr<const std::vector<InstalledFontInfo>> g_fontCache;
bool g_fontCacheReady = false;
std::mutex g_sysDefaultFontMutex;
std::wstring g_cachedSysDefaultFont;
bool g_sysDefaultFontCached = false;

// Synchronization state for background catalog prewarming; g_catalogGen rejects stale scan results.
std::mutex g_prewarmMutex;
std::condition_variable g_prewarmCv;
std::vector<InstalledFontInfo> g_prewarmedCatalog;
uint64_t g_catalogGen = 1;
uint64_t g_prewarmGen = 0;
bool g_prewarmReady = false;
std::atomic<bool> g_prewarmRunning{false};
std::atomic<bool> g_prewarmCancel{false};

// RAII owner for the background prewarm thread so process teardown never hits std::terminate()
// even if a caller forgets to invoke shutdownSystemFontPrewarm().
struct PrewarmThreadOwner {
    std::thread thread;
    ~PrewarmThreadOwner() {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(g_prewarmMutex);
            g_prewarmCancel.store(true, std::memory_order_release);
            toJoin = std::move(thread);
        }
        g_prewarmCv.notify_all();
        if (toJoin.joinable()) {
            toJoin.join();
        }
    }
};
PrewarmThreadOwner g_prewarmThreadOwner;

// Invariant: caches AddRef'd (factory, fallback) pairs keyed by (factory, cjk, math) via RAII ComPtr.
struct FallbackEntry {
    ComPtr<IDWriteFactory> factory;
    ComPtr<IDWriteFontFallback> obj;
    std::wstring cjk;
    std::wstring math;
    uint64_t lastUsed = 0;

    void reset() {
        obj.reset();
        factory.reset();
        cjk.clear();
        math.clear();
        lastUsed = 0;
    }
};

std::mutex g_fallbackMutex;
std::array<FallbackEntry, 8> g_fallbackCache{};
uint64_t g_fallbackStamp = 0;

void clearFallbackCacheLocked() {
    for (auto& e : g_fallbackCache) {
        e.reset();
    }
    g_fallbackStamp = 0;
}

// Thread-safe copy of the cached OS default font (safe against concurrent refresh/invalidate).
std::wstring systemDefaultFontFamilyCopy() {
    std::lock_guard<std::mutex> lock(g_sysDefaultFontMutex);
    if (!g_sysDefaultFontCached) {
        g_cachedSysDefaultFont = readSystemDefaultFontFamily();
        g_sysDefaultFontCached = true;
    }
    return g_cachedSysDefaultFont;
}

// Perf: probes HKLM/HKCU Windows Fonts registry first to avoid DirectWrite startup cost,
// falling back to GDI EnumFontFamiliesExW for non-standard registry value names.
bool hasInstalledFontViaRegistryOrGdi(const wchar_t* regValueName, const wchar_t* gdiFaceName) {
    auto checkRegHive = [regValueName](HKEY root) -> bool {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts",
                0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
            return false;
        }
        const bool exists = (RegQueryValueExW(hKey, regValueName, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS);
        RegCloseKey(hKey);
        return exists;
    };

    if (checkRegHive(HKEY_LOCAL_MACHINE) || checkRegHive(HKEY_CURRENT_USER)) {
        return true;
    }

    bool found = false;
    if (HDC dc = GetDC(nullptr)) {
        LOGFONTW lf{};
        lf.lfCharSet = DEFAULT_CHARSET;
        wcsncpy_s(lf.lfFaceName, LF_FACESIZE, gdiFaceName, _TRUNCATE);
        auto proc = [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) -> int {
            *reinterpret_cast<bool*>(lp) = true;
            return 0;
        };
        EnumFontFamiliesExW(dc, &lf, proc, reinterpret_cast<LPARAM>(&found), 0);
        ReleaseDC(nullptr, dc);
    }
    return found;
}

// Scans the DirectWrite system font collection and probes script, monospace, and math capabilities.
// Honors cancelFlag per family so background prewarming aborts promptly on shutdown.
std::vector<InstalledFontInfo> enumerateSystemFontsInternal(
    const std::atomic<bool>* cancelFlag,
    bool checkForUpdates = false) {
    std::vector<InstalledFontInfo> result;
    LocalComPtr<IDWriteFactory> factory;
    if (FAILED(createDWriteFactoryDynamic(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(factory.put()))) || !factory) {
        return result;
    }

    LocalComPtr<IDWriteFontCollection> collection;
    if (FAILED(factory->GetSystemFontCollection(collection.put(), checkForUpdates ? TRUE : FALSE)) || !collection) {
        factory.reset();
        return result;
    }

    const UINT32 familyCount = collection->GetFontFamilyCount();
    result.reserve(familyCount);
    std::vector<DWRITE_UNICODE_RANGE> unicodeRanges;

    for (UINT32 i = 0; i < familyCount; ++i) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            result.clear();
            collection.reset();
            factory.reset();
            return result;
        }
        LocalComPtr<IDWriteFontFamily> family;
        if (FAILED(collection->GetFontFamily(i, family.put())) || !family) continue;

        std::wstring enName;
        std::wstring zhName;
        std::wstring canonical = extractCanonicalFamilyName(family.get(), &enName, &zhName);
        if (canonical.empty()) continue;

        LocalComPtr<IDWriteFont> font;
        if (FAILED(family->GetFirstMatchingFont(
                DWRITE_FONT_WEIGHT_REGULAR,
                DWRITE_FONT_STRETCH_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                font.put())) || !font) {
            if (family->GetFontCount() == 0 || FAILED(family->GetFont(0, font.put())) || !font) {
                continue;
            }
        }

        InstalledFontInfo info{};
        info.familyName = std::move(canonical);
        info.displayEn = std::move(enName);
        info.displayZh = std::move(zhName);
        info.isSymbolOnly = (font->IsSymbolFont() != FALSE) || isKnownExcludedSymbolFamily(info.familyName);

        if (info.isSymbolOnly) {
            result.push_back(std::move(info));
            continue;
        }

        LocalComPtr<IDWriteFont1> font1;
        if (FAILED(font->QueryInterface(__uuidof(IDWriteFont1), reinterpret_cast<void**>(font1.put())))) {
            font1.reset();
        }
        // Fallback: use DirectWrite 1 Unicode range table when available; else per-codepoint HasCharacter.
        const bool hasRanges = readUnicodeRanges(font1.get(), unicodeRanges);
        auto checkChar = [&](uint32_t cp) -> bool {
            return hasRanges ? rangesContainChar(unicodeRanges, cp) : hasChar(font.get(), cp);
        };

        // Probe basic Latin (A, g, 0) and three high-frequency Han ideographs (U+4E2D, U+6587, U+6C38).
        info.supportsLatin = checkChar('A') && checkChar('g') && checkChar('0');
        info.supportsCjk = checkChar(0x4E2D) && checkChar(0x6587) && checkChar(0x6C38);

        LocalComPtr<IDWriteFontFace> face;
        if (info.supportsLatin && checkChar('{') && checkChar('_')) {
            info.isMonospace = detectMonospaceLazy(font.get(), font1.get(), info.familyName, face);
            info.isDedicatedCode = info.isMonospace && isDedicatedCodeFamily(info.familyName);
        }

        // Probe Greek alpha/pi and core mathematical operators (sum, integral, radical, infinity, <=, approx, minus).
        static constexpr uint32_t kMathProbes[] = {
            0x03B1,
            0x03C0,
            0x2211,
            0x222B,
            0x221A,
            0x221E,
            0x2264,
            0x2248,
            0x2212,
        };
        int mathHits = 0;
        for (uint32_t cp : kMathProbes) {
            if (checkChar(cp)) ++mathHits;
        }
        if (info.supportsLatin && mathHits >= 2 && isMathCandidateFamily(info.familyName)) {
            if (!face) {
                font->CreateFontFace(face.put());
            }
            info.isOpenTypeMath = detectOpenTypeMath(face.get());
        }
        info.supportsMathSymbols = info.isOpenTypeMath || (info.supportsLatin && mathHits >= 4);

        result.push_back(std::move(info));
    }

    // Win32: release DirectWrite COM interfaces before sorting to free font-collection locks promptly.
    collection.reset();
    factory.reset();

    std::sort(result.begin(), result.end(), [](const InstalledFontInfo& a, const InstalledFontInfo& b) {
        return iless(a.familyName, b.familyName);
    });
    return result;
}

std::string wideToUtf8Local(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

}

// ----------------------------------------------------------------------------
// [SECTION:PUBLIC_CATALOG_AND_PREWARM] Preset/category labels, cached catalog access, async prewarming, and filtering
// ----------------------------------------------------------------------------

const std::array<FontPresetInfo, kFontPresetCount>& fontPresetInfos() {
    static const std::array<FontPresetInfo, kFontPresetCount> kPresets = {{
        {L"\u7CFB\u7EDF\u9ED8\u8BA4", L"System Default",
         L"\u8DDF\u968F\u7CFB\u7EDF\u5B57\u4F53", L"Follows Windows default"},
        {L"\u73B0\u4EE3\u65E0\u886C\u7EBF", L"Modern Sans",
         L"\u6E05\u6670\u5E72\u7EC3\u5C4F\u663E", L"Crisp geometric sans"},
        {L"\u5B66\u672F\u886C\u7EBF", L"Academic Serif",
         L"\u8BBA\u6587\u4E0E\u957F\u6587\u9605\u8BFB", L"Classic editorial serif"},
        {L"\u4EBA\u6587\u4E66\u5377", L"Literary",
         L"\u6E29\u6DA6\u6977\u4E66\u98CE\u683C", L"Warm calligraphy tone"},
    }};
    return kPresets;
}

const wchar_t* fontCategoryLabel(FontCategory category, bool englishUi) {
    switch (category) {
    case FontCategory::Chinese: return englishUi ? L"Chinese" : L"\u4E2D\u6587";
    case FontCategory::English: return englishUi ? L"English" : L"\u82F1\u6587";
    case FontCategory::Code:    return englishUi ? L"Code" : L"\u4EE3\u7801";
    case FontCategory::Math:    return englishUi ? L"Math" : L"\u6570\u5B66\u516C\u5F0F";
    }
    return englishUi ? L"Chinese" : L"\u4E2D\u6587";
}

std::vector<InstalledFontInfo> enumerateSystemFonts() {
    uint64_t gen = 1;
    {
        std::lock_guard<std::mutex> lock(g_prewarmMutex);
        gen = g_catalogGen;
    }
    return enumerateSystemFontsInternal(nullptr, gen > 1);
}

std::shared_ptr<const std::vector<InstalledFontInfo>> cachedSystemFonts() {
    uint64_t targetGen = 1;
    {
        std::unique_lock<std::mutex> lock(g_prewarmMutex);
        if (g_fontCacheReady && g_fontCache) {
            return g_fontCache;
        }
        if (g_prewarmRunning.load(std::memory_order_acquire) &&
            !g_prewarmCancel.load(std::memory_order_acquire)) {
            g_prewarmCv.wait(lock, []() {
                return !g_prewarmRunning.load(std::memory_order_acquire) ||
                       g_prewarmCancel.load(std::memory_order_acquire);
            });
        }
        if (g_fontCacheReady && g_fontCache) {
            return g_fontCache;
        }
        if (g_prewarmReady && g_prewarmGen == g_catalogGen) {
            auto snap = std::make_shared<const std::vector<InstalledFontInfo>>(std::move(g_prewarmedCatalog));
            std::vector<InstalledFontInfo>().swap(g_prewarmedCatalog);
            g_prewarmReady = false;
            g_fontCache = std::move(snap);
            g_fontCacheReady = true;
            return g_fontCache;
        }
        targetGen = g_catalogGen;
    }
    auto scanned = enumerateSystemFontsInternal(nullptr, targetGen > 1);
    auto snap = std::make_shared<const std::vector<InstalledFontInfo>>(std::move(scanned));
    std::lock_guard<std::mutex> lock(g_prewarmMutex);
    if (g_fontCacheReady && g_fontCache) {
        return g_fontCache;
    }
    if (targetGen == g_catalogGen) {
        g_fontCache = snap;
        g_fontCacheReady = true;
        std::vector<InstalledFontInfo>().swap(g_prewarmedCatalog);
        g_prewarmReady = false;
    }
    return snap;
}

void invalidateSystemFontCache() {
    {
        std::lock_guard<std::mutex> fallbackLock(g_fallbackMutex);
        clearFallbackCacheLocked();
    }
    {
        std::lock_guard<std::mutex> sysLock(g_sysDefaultFontMutex);
        g_cachedSysDefaultFont.clear();
        g_sysDefaultFontCached = false;
    }
    std::lock_guard<std::mutex> lock(g_prewarmMutex);
    g_fontCache.reset();
    g_fontCacheReady = false;
    ++g_catalogGen;
    g_prewarmCancel.store(true, std::memory_order_release);
    g_prewarmedCatalog.clear();
    g_prewarmReady = false;
    g_prewarmCv.notify_all();
}

void trimSystemFontCache() {
    {
        std::lock_guard<std::mutex> fallbackLock(g_fallbackMutex);
        clearFallbackCacheLocked();
    }
    std::lock_guard<std::mutex> lock(g_prewarmMutex);
    if (g_prewarmRunning.load(std::memory_order_acquire)) return;
    g_fontCache.reset();
    g_fontCacheReady = false;
    std::vector<InstalledFontInfo>().swap(g_prewarmedCatalog);
    g_prewarmReady = false;
}

void prewarmSystemFontsAsync() {
    std::lock_guard<std::mutex> lock(g_prewarmMutex);
    if (g_prewarmRunning.load(std::memory_order_acquire)) return;
    if (g_fontCacheReady) return;
    if (g_prewarmReady && g_prewarmGen == g_catalogGen) return;
    const uint64_t targetGen = g_catalogGen;
    if (g_prewarmThreadOwner.thread.joinable()) {
        g_prewarmThreadOwner.thread.join();
    }
    g_prewarmCancel.store(false, std::memory_order_release);
    g_prewarmRunning.store(true, std::memory_order_release);
    try {
        g_prewarmThreadOwner.thread = std::thread([targetGen]() {
            // Win32: lower worker CPU priority without THREAD_MODE_BACKGROUND_BEGIN to avoid I/O priority inversion.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            auto scanned = enumerateSystemFontsInternal(&g_prewarmCancel, targetGen > 1);
            {
                std::lock_guard<std::mutex> innerLock(g_prewarmMutex);
                // Invariant: commit only if not canceled and catalog generation has not been invalidated.
                if (!g_prewarmCancel.load(std::memory_order_acquire) &&
                    !scanned.empty() &&
                    targetGen == g_catalogGen &&
                    !g_fontCacheReady) {
                    g_prewarmedCatalog = std::move(scanned);
                    g_prewarmGen = targetGen;
                    g_prewarmReady = true;
                }
                g_prewarmRunning.store(false, std::memory_order_release);
            }
            g_prewarmCv.notify_all();
        });
    } catch (...) {
        g_prewarmRunning.store(false, std::memory_order_release);
        g_prewarmCv.notify_all();
    }
}

void shutdownSystemFontPrewarm() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(g_prewarmMutex);
        g_prewarmCancel.store(true, std::memory_order_release);
        toJoin = std::move(g_prewarmThreadOwner.thread);
    }
    g_prewarmCv.notify_all();
    if (toJoin.joinable()) {
        toJoin.join();
    }
    {
        std::lock_guard<std::mutex> lock(g_prewarmMutex);
        g_prewarmRunning.store(false, std::memory_order_release);
        std::vector<InstalledFontInfo>().swap(g_prewarmedCatalog);
        g_prewarmReady = false;
    }
    g_prewarmCv.notify_all();
    std::lock_guard<std::mutex> fallbackLock(g_fallbackMutex);
    clearFallbackCacheLocked();
}

std::vector<const InstalledFontInfo*> fontsForCategory(
    const std::vector<InstalledFontInfo>& catalog, FontCategory category) {
    std::vector<const InstalledFontInfo*> out;
    out.reserve(catalog.size());

    for (const auto& info : catalog) {
        if (info.isSymbolOnly) continue;
        switch (category) {
        case FontCategory::Chinese:
            if (info.supportsCjk) out.push_back(&info);
            break;
        case FontCategory::English:
            if (info.supportsLatin && !iequals(info.familyName, L"Segoe UI Symbol")) {
                out.push_back(&info);
            }
            break;
        case FontCategory::Code:
            if (info.isMonospace && info.supportsLatin) out.push_back(&info);
            break;
        case FontCategory::Math:
            if (info.isOpenTypeMath || info.supportsMathSymbols) out.push_back(&info);
            break;
        }
    }

    switch (category) {
    case FontCategory::Chinese: {
        static constexpr std::initializer_list<const wchar_t*> kZhPref = {
            L"Microsoft YaHei UI", L"Microsoft YaHei",
            L"Noto Sans SC", L"Source Han Sans SC", L"Source Han Sans CN",
            L"Noto Serif SC", L"Source Han Serif SC", L"Source Han Serif CN",
            L"LXGW WenKai", L"LXGW WenKai Screen", L"HarmonyOS Sans SC", L"MiSans", L"PingFang SC",
            L"Sarasa UI SC", L"Sarasa Gothic SC",
            L"SimSun", L"NSimSun", L"STSong", L"KaiTi", L"STKaiti", L"FangSong", L"STFangsong", L"SimHei",
        };
        std::sort(out.begin(), out.end(), [](const InstalledFontInfo* a, const InstalledFontInfo* b) {
            const int ra = rankInList(a->familyName, kZhPref);
            const int rb = rankInList(b->familyName, kZhPref);
            if (ra != rb) return ra < rb;
            return iless(a->familyName, b->familyName);
        });
        break;
    }
    case FontCategory::English: {
        static constexpr std::initializer_list<const wchar_t*> kEnPref = {
            L"Inter", L"Segoe UI Variable Text", L"Segoe UI", L"Roboto", L"SF Pro Text",
            L"Georgia", L"Times New Roman", L"Cambria", L"Palatino Linotype", L"Garamond",
            L"Calibri", L"Arial", L"Verdana", L"Trebuchet MS", L"Tahoma", L"Bahnschrift",
        };
        std::sort(out.begin(), out.end(), [](const InstalledFontInfo* a, const InstalledFontInfo* b) {
            const int ra = rankInList(a->familyName, kEnPref);
            const int rb = rankInList(b->familyName, kEnPref);
            if (ra != rb) return ra < rb;
            if (a->supportsCjk != b->supportsCjk) return !a->supportsCjk;
            return iless(a->familyName, b->familyName);
        });
        break;
    }
    case FontCategory::Code: {
        static constexpr std::initializer_list<const wchar_t*> kCodePref = {
            L"Consolas", L"JetBrains Mono", L"Cascadia Code", L"Cascadia Mono", L"Fira Code",
            L"Source Code Pro", L"Maple Mono", L"Sarasa Mono SC", L"Menlo", L"Monaco",
            L"Hack", L"Iosevka", L"DejaVu Sans Mono", L"Ubuntu Mono", L"Courier New", L"Lucida Console",
        };
        std::sort(out.begin(), out.end(), [](const InstalledFontInfo* a, const InstalledFontInfo* b) {
            if (a->isDedicatedCode != b->isDedicatedCode) return a->isDedicatedCode;
            const int ra = rankInList(a->familyName, kCodePref);
            const int rb = rankInList(b->familyName, kCodePref);
            if (ra != rb) return ra < rb;
            return iless(a->familyName, b->familyName);
        });
        break;
    }
    case FontCategory::Math: {
        static constexpr std::initializer_list<const wchar_t*> kMathPref = {
            L"Latin Modern Math", L"STIX Two Math", L"Libertinus Math", L"XITS Math",
            L"Fira Math", L"Asana Math", L"Cambria Math", L"STIXGeneral",
            L"Cambria", L"Times New Roman", L"Georgia", L"Palatino Linotype",
            L"DejaVu Serif", L"Segoe UI Symbol",
        };
        std::sort(out.begin(), out.end(), [](const InstalledFontInfo* a, const InstalledFontInfo* b) {
            if (a->isOpenTypeMath != b->isOpenTypeMath) return a->isOpenTypeMath;
            const int ra = rankInList(a->familyName, kMathPref);
            const int rb = rankInList(b->familyName, kMathPref);
            if (ra != rb) return ra < rb;
            if (a->supportsCjk != b->supportsCjk) return !a->supportsCjk;
            return iless(a->familyName, b->familyName);
        });
        break;
    }
    }

    return out;
}

std::wstring fontDisplayName(
    const std::vector<InstalledFontInfo>& catalog,
    std::wstring_view familyName,
    bool englishUi) {
    if (familyName.empty()) {
        return englishUi ? L"System Default" : L"\u8DDF\u968F\u7CFB\u7EDF";
    }
    if (const auto* info = findInstalled(catalog, familyName)) {
        return englishUi ? info->displayEn : info->displayZh;
    }
    return std::wstring(familyName);
}

// ----------------------------------------------------------------------------
// [SECTION:PRESETS_AND_RESOLUTION] Preset builders, matching, default family probes, and config resolution
// ----------------------------------------------------------------------------

FontConfig buildFontPresetConfig(size_t presetIndex, const std::vector<InstalledFontInfo>& catalog) {
    FontConfig cfg{};
    switch (presetIndex) {
    case 0:
        return cfg;
    case 1:
        cfg.zh = pickFirstInstalled(catalog, {
            L"Noto Sans SC", L"Source Han Sans SC", L"HarmonyOS Sans SC", L"MiSans",
            L"PingFang SC", L"Microsoft YaHei UI", L"Microsoft YaHei", L"SimHei"});
        cfg.en = pickFirstInstalled(catalog, {
            L"Inter", L"Segoe UI Variable Text", L"Segoe UI", L"Roboto", L"Calibri", L"Arial"});
        cfg.code = pickFirstInstalled(catalog, {
            L"JetBrains Mono", L"Cascadia Code", L"Cascadia Mono", L"Fira Code",
            L"Consolas", L"Courier New"});
        cfg.math = pickFirstInstalled(catalog, {
            L"Cambria Math", L"Fira Math", L"STIX Two Math", L"Latin Modern Math", L"Segoe UI Symbol"});
        return cfg;
    case 2:
        cfg.zh = pickFirstInstalled(catalog, {
            L"Noto Serif SC", L"Source Han Serif SC", L"STSong", L"SimSun", L"FangSong"});
        cfg.en = pickFirstInstalled(catalog, {
            L"Georgia", L"Times New Roman", L"Cambria", L"Palatino Linotype"});
        cfg.code = pickFirstInstalled(catalog, {
            L"Cascadia Mono", L"JetBrains Mono", L"Consolas", L"Courier New"});
        cfg.math = pickFirstInstalled(catalog, {
            L"Latin Modern Math", L"STIX Two Math", L"Libertinus Math", L"XITS Math",
            L"Cambria Math", L"Segoe UI Symbol"});
        return cfg;
    case 3:
        cfg.zh = pickFirstInstalled(catalog, {
            L"LXGW WenKai", L"LXGW WenKai Screen", L"STKaiti", L"KaiTi",
            L"FangSong", L"STFangsong", L"Noto Serif SC", L"Microsoft YaHei"});
        cfg.en = pickFirstInstalled(catalog, {
            L"Palatino Linotype", L"Georgia", L"Cambria", L"Segoe UI"});
        cfg.code = pickFirstInstalled(catalog, {
            L"Cascadia Code", L"JetBrains Mono", L"Fira Code", L"Consolas", L"Courier New"});
        cfg.math = pickFirstInstalled(catalog, {
            L"STIX Two Math", L"Latin Modern Math", L"Cambria Math", L"Segoe UI Symbol"});
        return cfg;
    default:
        return cfg;
    }
}

int matchFontPreset(const FontConfig& config, const std::vector<InstalledFontInfo>& catalog) {
    if (config.isAllDefault()) return 0;
    auto eqSlot = [](const std::wstring& a, const std::wstring& b) {
        return iequals(a, b);
    };
    for (size_t i = 1; i < kFontPresetCount; ++i) {
        const FontConfig p = buildFontPresetConfig(i, catalog);
        if (eqSlot(config.zh, p.zh) &&
            eqSlot(config.en, p.en) &&
            eqSlot(config.code, p.code) &&
            eqSlot(config.math, p.math)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::wstring systemDefaultFontFamilyCached() {
    return systemDefaultFontFamilyCopy();
}

void refreshSystemDefaultFontCache() {
    std::lock_guard<std::mutex> lock(g_sysDefaultFontMutex);
    g_cachedSysDefaultFont = readSystemDefaultFontFamily();
    g_sysDefaultFontCached = true;
}

const wchar_t* defaultCodeFontFamily() {
    static const wchar_t* kDefaultCode = []() -> const wchar_t* {
        return hasInstalledFontViaRegistryOrGdi(L"Consolas (TrueType)", L"Consolas")
            ? L"Consolas"
            : L"Courier New";
    }();
    return kDefaultCode;
}

const wchar_t* defaultMathFontFamily() {
    static const wchar_t* kDefaultMath = []() -> const wchar_t* {
        if (hasInstalledFontViaRegistryOrGdi(L"Cambria & Cambria Math (TrueType)", L"Cambria Math")) {
            return L"Cambria Math";
        }
        if (hasInstalledFontViaRegistryOrGdi(L"Cambria (TrueType)", L"Cambria")) {
            return L"Cambria";
        }
        if (hasInstalledFontViaRegistryOrGdi(L"Times New Roman (TrueType)", L"Times New Roman")) {
            return L"Times New Roman";
        }
        return L"Segoe UI Symbol";
    }();
    return kDefaultMath;
}

ResolvedFonts resolveFontConfig(const FontConfig& config, const std::vector<InstalledFontInfo>& catalog) {
    const std::wstring sysDefault = systemDefaultFontFamilyCopy();
    auto resolveOne = [&](const std::wstring& requested, const std::wstring& fallback) -> std::wstring {
        if (requested.empty()) return fallback;
        if (const auto* info = findInstalled(catalog, requested)) {
            return info->familyName;
        }
        return fallback;
    };

    ResolvedFonts out{};
    out.zh = resolveOne(config.zh, sysDefault);
    out.en = resolveOne(config.en, sysDefault);
    out.code = resolveOne(config.code, defaultCodeFontFamily());
    out.math = resolveOne(config.math, defaultMathFontFamily());
    return out;
}

ResolvedFonts resolveFontConfig(const FontConfig& config) {
    const std::wstring sysDefault = systemDefaultFontFamilyCopy();
    const wchar_t* defCode = defaultCodeFontFamily();
    const wchar_t* defMath = defaultMathFontFamily();

    if (config.isAllDefault()) {
        return ResolvedFonts{sysDefault, sysDefault, defCode, defMath};
    }
    std::shared_ptr<const std::vector<InstalledFontInfo>> cacheSnapshot;
    bool checkForUpdates = false;
    {
        std::lock_guard<std::mutex> lock(g_prewarmMutex);
        if (g_fontCacheReady && g_fontCache) {
            cacheSnapshot = g_fontCache;
        }
        checkForUpdates = (g_catalogGen > 1);
    }
    if (cacheSnapshot) {
        return resolveFontConfig(config, *cacheSnapshot);
    }

    // Perf: when the full catalog is not yet cached, validate requested names via lightweight GDI
    // lookup first and initialize DirectWrite lazily only when GDI does not match (e.g. localized names).
    auto resolveViaGdi = [](const std::wstring& requested) -> std::wstring {
        if (requested.empty()) return {};
        std::wstring matched;
        if (HDC dc = GetDC(nullptr)) {
            LOGFONTW lf{};
            lf.lfCharSet = DEFAULT_CHARSET;
            wcsncpy_s(lf.lfFaceName, LF_FACESIZE, requested.c_str(), _TRUNCATE);
            auto proc = [](const LOGFONTW* elf, const TEXTMETRICW*, DWORD, LPARAM lp) -> int {
                auto* out = reinterpret_cast<std::wstring*>(lp);
                if (elf && elf->lfFaceName[0] != L'\0') {
                    *out = elf->lfFaceName;
                    return 0;
                }
                return 1;
            };
            EnumFontFamiliesExW(dc, &lf, proc, reinterpret_cast<LPARAM>(&matched), 0);
            ReleaseDC(nullptr, dc);
        }
        if (!matched.empty() && iequals(matched, requested)) {
            return matched;
        }
        return {};
    };

    LocalComPtr<IDWriteFactory> factory;
    LocalComPtr<IDWriteFontCollection> collection;
    bool dwriteTried = false;

    auto resolveDirect = [&](const std::wstring& requested, const std::wstring& fallback) -> std::wstring {
        if (requested.empty()) return fallback;
        std::wstring gdiMatch = resolveViaGdi(requested);
        if (!gdiMatch.empty()) return gdiMatch;

        if (!dwriteTried) {
            dwriteTried = true;
            if (SUCCEEDED(createDWriteFactoryDynamic(
                    DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(factory.put()))) && factory) {
                factory->GetSystemFontCollection(collection.put(), checkForUpdates ? TRUE : FALSE);
            }
        }
        if (!collection) return fallback;
        std::wstring matched = resolveFamilyDirect(collection.get(), requested);
        return matched.empty() ? fallback : matched;
    };

    ResolvedFonts out{};
    out.zh = resolveDirect(config.zh, sysDefault);
    out.en = resolveDirect(config.en, sysDefault);
    out.code = resolveDirect(config.code, defCode);
    out.math = resolveDirect(config.math, defMath);
    return out;
}

ResolvedFonts resolveFontConfigFast(const FontConfig& config) {
    const std::wstring sysDefault = systemDefaultFontFamilyCached();
    const wchar_t* defCode = defaultCodeFontFamily();
    const wchar_t* defMath = defaultMathFontFamily();

    ResolvedFonts out{};
    out.zh = config.zh.empty() ? sysDefault : config.zh;
    out.en = config.en.empty() ? sysDefault : config.en;
    out.code = config.code.empty() ? std::wstring(defCode) : config.code;
    out.math = config.math.empty() ? std::wstring(defMath) : config.math;
    return out;
}

// ----------------------------------------------------------------------------
// [SECTION:SCRIPT_RUNS_AND_FALLBACK] Scintilla font spec, mixed-script CJK run splitting, and DirectWrite fallback chain
// ----------------------------------------------------------------------------

std::string formatScintillaFontSpec(std::wstring_view primaryFamily, std::wstring_view cjkFamily) {
    if (primaryFamily.empty()) return wideToUtf8Local(cjkFamily);
    if (cjkFamily.empty() || iequals(primaryFamily, cjkFamily)) {
        return wideToUtf8Local(primaryFamily);
    }
    std::wstring combined;
    combined.reserve(primaryFamily.size() + 1 + cjkFamily.size());
    combined.append(primaryFamily);
    combined.push_back(L'|');
    combined.append(cjkFamily);
    return wideToUtf8Local(combined);
}

bool isCjkCodePoint(uint32_t cp) {
    return (cp >= 0x2E80u && cp <= 0x2FFFu) ||
           (cp >= 0x3000u && cp <= 0x303Fu) ||
           (cp >= 0x3040u && cp <= 0x33FFu) ||
           (cp >= 0x3400u && cp <= 0x4DBFu) ||
           (cp >= 0x4E00u && cp <= 0x9FFFu) ||
           (cp >= 0xF900u && cp <= 0xFAFFu) ||
           (cp >= 0xFE10u && cp <= 0xFE1Fu) ||
           (cp >= 0xFE30u && cp <= 0xFE4Fu) ||
           (cp >= 0xFF00u && cp <= 0xFF60u) ||
           (cp >= 0xFFE0u && cp <= 0xFFE6u) ||
           (cp >= 0x20000u && cp <= 0x3FFFFu);
}

std::vector<ScriptFontRun> splitScriptFontRuns(std::wstring_view text) {
    std::vector<ScriptFontRun> runs;
    if (text.empty()) return runs;

    const size_t n = text.size();
    bool lastStrongCjk = false;
    bool hasLastStrong = false;
    bool hasLeadingStrongCjk = false;
    bool leadingStrongCjk = false;

    auto peekNextStrongCjk = [&](size_t fromIdx) -> bool {
        size_t j = fromIdx;
        while (j < n) {
            size_t step = 1;
            const uint32_t cp = decodeUtf16(text, j, step);
            j += step;
            if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || isAmbiguousCjkPunct(cp)) {
                continue;
            }
            return isCjkCodePoint(cp);
        }
        return false;
    };

    // Invariant: ambiguous punctuation inherits the last strong script (or peeks ahead once to the next
    // strong script at text start); ASCII whitespace remains non-CJK without clobbering lastStrongCjk.
    size_t i = 0;
    while (i < n) {
        size_t step = 1;
        const uint32_t cp = decodeUtf16(text, i, step);
        bool cjk = false;
        if (isCjkCodePoint(cp)) {
            cjk = true;
            lastStrongCjk = true;
            hasLastStrong = true;
        } else if (isAmbiguousCjkPunct(cp)) {
            if (hasLastStrong) {
                cjk = lastStrongCjk;
            } else {
                if (!hasLeadingStrongCjk) {
                    leadingStrongCjk = peekNextStrongCjk(i + step);
                    hasLeadingStrongCjk = true;
                }
                cjk = leadingStrongCjk;
            }
        } else {
            cjk = false;
            if (cp != ' ' && cp != '\t' && cp != '\r' && cp != '\n') {
                lastStrongCjk = false;
                hasLastStrong = true;
            }
        }

        if (!runs.empty() && runs.back().isCjk == cjk) {
            runs.back().length += static_cast<uint32_t>(step);
        } else {
            runs.push_back({static_cast<uint32_t>(i), static_cast<uint32_t>(step), cjk});
        }
        i += step;
    }

    return runs;
}

void applyMixedScriptFonts(
    IDWriteTextLayout* layout,
    std::wstring_view text,
    uint32_t rangeStart,
    std::wstring_view primaryFamily,
    std::wstring_view cjkFamily) {
    if (!layout || text.empty() || cjkFamily.empty() || iequals(primaryFamily, cjkFamily)) return;

    // Perf: skip run splitting and layout mutation for pure ASCII/Latin-1 text (below U+00B7 middle dot).
    bool allSimple = true;
    for (wchar_t ch : text) {
        if (ch >= 0x00B7) {
            allSimple = false;
            break;
        }
    }
    if (allSimple) return;

    const std::wstring cjkNull(cjkFamily);
    const auto runs = splitScriptFontRuns(text);
    for (const auto& run : runs) {
        if (!run.isCjk || run.length == 0) continue;
        const DWRITE_TEXT_RANGE range{rangeStart + run.start, run.length};
        layout->SetFontFamilyName(cjkNull.c_str(), range);
    }
}

void applyFontFallback(
    IDWriteFactory* dwriteFactory,
    IDWriteTextFormat* format,
    std::wstring_view cjkFamily,
    std::wstring_view mathFallbackFamily) {
    if (!dwriteFactory || !format) return;
    if (cjkFamily.empty() && mathFallbackFamily.empty()) return;

    // Fallback: custom font fallback requires DirectWrite 2 (Windows 8.1+); no-op on older systems.
    LocalComPtr<IDWriteFactory2> factory2;
    if (FAILED(dwriteFactory->QueryInterface(__uuidof(IDWriteFactory2), reinterpret_cast<void**>(factory2.put()))) ||
        !factory2) {
        return;
    }
    LocalComPtr<IDWriteTextFormat1> format1;
    if (FAILED(format->QueryInterface(__uuidof(IDWriteTextFormat1), reinterpret_cast<void**>(format1.put()))) ||
        !format1) {
        return;
    }

    // Perf: reuse cached IDWriteFontFallback from 8-slot LRU table before allocating a new builder.
    {
        LocalComPtr<IDWriteFontFallback> cachedHit;
        {
            std::lock_guard<std::mutex> lock(g_fallbackMutex);
            for (auto& e : g_fallbackCache) {
                if (e.obj && e.factory.get() == dwriteFactory &&
                    std::wstring_view(e.cjk) == cjkFamily &&
                    std::wstring_view(e.math) == mathFallbackFamily) {
                    e.lastUsed = ++g_fallbackStamp;
                    cachedHit = e.obj;
                    break;
                }
            }
        }
        if (cachedHit) {
            format1->SetFontFallback(cachedHit.get());
            return;
        }
    }

    LocalComPtr<IDWriteFontFallbackBuilder> builder;
    if (FAILED(factory2->CreateFontFallbackBuilder(builder.put())) || !builder) {
        return;
    }

    // Invariant: register custom CJK/math mappings BEFORE appending the system fallback chain so user choices win.
    if (!cjkFamily.empty()) {
        static constexpr DWRITE_UNICODE_RANGE kCjkRanges[] = {
            {0x2E80, 0x33FF},
            {0x3400, 0x4DBF},
            {0x4E00, 0x9FFF},
            {0xF900, 0xFAFF},
            {0xFE10, 0xFE4F},
            {0xFF00, 0xFFEF},
            {0x20000, 0x3FFFF},
        };
        const std::wstring cjkNull(cjkFamily);
        const WCHAR* families[1] = {cjkNull.c_str()};
        builder->AddMapping(
            kCjkRanges,
            static_cast<UINT32>(std::size(kCjkRanges)),
            families,
            1,
            nullptr,
            L"zh-CN",
            nullptr,
            1.0f);
    }

    // Map Greek, mathematical/symbol BMP ranges, and Mathematical Alphanumeric Symbols (U+1D400..1D7FF).
    if (!mathFallbackFamily.empty()) {
        static constexpr DWRITE_UNICODE_RANGE kMathRanges[] = {
            {0x0370, 0x03FF},
            {0x2000, 0x2BFF},
            {0x1D400, 0x1D7FF},
        };
        const std::wstring mathNull(mathFallbackFamily);
        const WCHAR* families[2] = {mathNull.c_str(), L"Segoe UI Symbol"};
        const UINT32 count = iequals(mathFallbackFamily, L"Segoe UI Symbol") ? 1u : 2u;
        builder->AddMapping(
            kMathRanges,
            static_cast<UINT32>(std::size(kMathRanges)),
            families,
            count,
            nullptr,
            L"en-US",
            nullptr,
            1.0f);
    }

    LocalComPtr<IDWriteFontFallback> sysFallback;
    if (SUCCEEDED(factory2->GetSystemFontFallback(sysFallback.put())) && sysFallback) {
        builder->AddMappings(sysFallback.get());
    }

    LocalComPtr<IDWriteFontFallback> customFallback;
    if (SUCCEEDED(builder->CreateFontFallback(customFallback.put())) && customFallback) {
        format1->SetFontFallback(customFallback.get());
        std::lock_guard<std::mutex> lock(g_fallbackMutex);
        bool exists = false;
        size_t victimIdx = 0;
        uint64_t minStamp = UINT64_MAX;
        for (size_t i = 0; i < g_fallbackCache.size(); ++i) {
            auto& e = g_fallbackCache[i];
            if (e.obj && e.factory.get() == dwriteFactory &&
                std::wstring_view(e.cjk) == cjkFamily &&
                std::wstring_view(e.math) == mathFallbackFamily) {
                e.lastUsed = ++g_fallbackStamp;
                exists = true;
                break;
            }
            if (!e.obj) {
                victimIdx = i;
                minStamp = 0;
                break;
            }
            if (e.lastUsed < minStamp) {
                minStamp = e.lastUsed;
                victimIdx = i;
            }
        }
        if (!exists) {
            auto& slot = g_fallbackCache[victimIdx];
            slot.reset();
            dwriteFactory->AddRef();
            slot.factory.reset(dwriteFactory);
            slot.obj = customFallback;
            slot.cjk.assign(cjkFamily.data(), cjkFamily.size());
            slot.math.assign(mathFallbackFamily.data(), mathFallbackFamily.size());
            slot.lastUsed = ++g_fallbackStamp;
        }
    }
}

}
