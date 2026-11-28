// 字体管理与排版回退模块：基于 DirectWrite 枚举并分类系统字体，
// 提供自适应字体预设、Scintilla 复合字体规格、中英混排脚本切分及自定义字体回退链。
#include "fonts.h"
#include "theme.h"
#include <dwrite_1.h>
#include <dwrite_2.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <initializer_list>

namespace moying {
namespace {

// 轻量级局部 COM 智能指针，自动释放 DirectWrite 接口对象。
template <typename T>
class LocalComPtr {
public:
    LocalComPtr() = default;
    ~LocalComPtr() { reset(); }
    LocalComPtr(const LocalComPtr&) = delete;
    LocalComPtr& operator=(const LocalComPtr&) = delete;
    void reset(T* p = nullptr) {
        if (p_) p_->Release();
        p_ = p;
    }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T** put() {
        reset();
        return &p_;
    }

private:
    T* p_ = nullptr;
};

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

// 过滤已知的纯图标/符号字体族，避免其混入正文或代码字体候选列表。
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

// 判断字体是否为等宽字体：优先读取 DirectWrite 标记，若未标记（如部分连字编程字体）
// 则回退比对 6 个宽窄差异明显的 ASCII 采样字形的设计前进宽度（容差 ≤ 2 设计单位）。
bool detectMonospace(IDWriteFont* font, IDWriteFontFace* face) {
    if (!font) return false;
    LocalComPtr<IDWriteFont1> font1;
    if (SUCCEEDED(font->QueryInterface(__uuidof(IDWriteFont1), reinterpret_cast<void**>(font1.put()))) && font1) {
        if (font1->IsMonospacedFont()) return true;
    }
    if (!face) return false;
    // Fallback check for ligature coding fonts that omit the OpenType isFixedPitch bit.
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

// 检测字体是否内置 OpenType MATH 表，用于识别专业数学排版字体。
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

// 中英文混排中归属依赖上下文的歧义标点（弯引号、破折号、省略号、间隔号）。
bool isAmbiguousCjkPunct(uint32_t cp) {
    return cp == 0x2018 || cp == 0x2019 || // ‘ ’
           cp == 0x201C || cp == 0x201D || // “ ”
           cp == 0x2014 || cp == 0x2026 || // — …
           cp == 0x00B7;                   // ·
}

// 从 UTF-16 序列解码单个 Unicode 码点，支持代理对（如 CJK Ext B..G），step 返回消耗的 wchar_t 数量。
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

std::vector<InstalledFontInfo> g_fontCache;
bool g_fontCacheReady = false;

std::string wideToUtf8Local(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

} // namespace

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

// 通过 DirectWrite 枚举已安装系统字体：提取中英文族名、排除 '@' 竖排与纯符号字体，
// 并实时探测拉丁/CJK 字形覆盖、等宽特性、OpenType MATH 表与常用数学符号支持情况。
std::vector<InstalledFontInfo> enumerateSystemFonts() {
    std::vector<InstalledFontInfo> result;
    LocalComPtr<IDWriteFactory> factory;
    if (FAILED(DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(factory.put()))) || !factory) {
        return result;
    }

    LocalComPtr<IDWriteFontCollection> collection;
    if (FAILED(factory->GetSystemFontCollection(collection.put(), FALSE)) || !collection) {
        return result;
    }

    const UINT32 familyCount = collection->GetFontFamilyCount();
    result.reserve(familyCount);

    for (UINT32 i = 0; i < familyCount; ++i) {
        LocalComPtr<IDWriteFontFamily> family;
        if (FAILED(collection->GetFontFamily(i, family.put())) || !family) continue;

        LocalComPtr<IDWriteLocalizedStrings> names;
        if (FAILED(family->GetFamilyNames(names.put())) || !names || names->GetCount() == 0) continue;

        std::wstring enName = readLocalizedName(names.get(), L"en-us");
        if (enName.empty()) enName = readLocalizedName(names.get(), L"en-US");
        std::wstring zhName = readLocalizedName(names.get(), L"zh-cn");
        if (zhName.empty()) zhName = readLocalizedName(names.get(), L"zh-CN");
        if (zhName.empty()) zhName = readLocalizedName(names.get(), L"zh-hans");
        if (zhName.empty()) zhName = readLocalizedName(names.get(), L"zh-tw");

        std::wstring firstName = readLocalizedName(names.get(), nullptr);
        std::wstring canonical = !enName.empty() ? enName : firstName;
        if (canonical.empty() || canonical[0] == L'@') continue;
        if (enName.empty()) enName = canonical;
        if (zhName.empty()) zhName = canonical;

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

        // Check actual Unicode coverage directly via DirectWrite
        info.supportsLatin = !info.isSymbolOnly &&
            hasChar(font.get(), 'A') && hasChar(font.get(), 'g') && hasChar(font.get(), '0');
        info.supportsCjk = !info.isSymbolOnly &&
            hasChar(font.get(), 0x4E2D) && hasChar(font.get(), 0x6587) && hasChar(font.get(), 0x6C38); // 中文永

        LocalComPtr<IDWriteFontFace> face;
        font->CreateFontFace(face.put());

        info.isOpenTypeMath = detectOpenTypeMath(face.get());
        if (info.supportsLatin && hasChar(font.get(), '{') && hasChar(font.get(), '_')) {
            info.isMonospace = detectMonospace(font.get(), face.get());
        }

        // Math symbol coverage check (Greek + standard operators)
        if (!info.isSymbolOnly) {
            static constexpr uint32_t kMathProbes[] = {
                0x03B1, // α
                0x03C0, // π
                0x2211, // ∑
                0x222B, // ∫
                0x221A, // √
                0x221E, // ∞
                0x2264, // ≤
                0x2248, // ≈
                0x2212, // −
            };
            int mathHits = 0;
            for (uint32_t cp : kMathProbes) {
                if (hasChar(font.get(), cp)) ++mathHits;
            }
            info.supportsMathSymbols = info.isOpenTypeMath || (info.supportsLatin && mathHits >= 4);
        }

        result.push_back(std::move(info));
    }

    std::sort(result.begin(), result.end(), [](const InstalledFontInfo& a, const InstalledFontInfo& b) {
        return iless(a.familyName, b.familyName);
    });
    return result;
}

// 进程级系统字体目录懒加载缓存，避免反复调用 DirectWrite 全量扫描。
const std::vector<InstalledFontInfo>& cachedSystemFonts() {
    if (!g_fontCacheReady) {
        g_fontCache = enumerateSystemFonts();
        g_fontCacheReady = true;
    }
    return g_fontCache;
}

void invalidateSystemFontCache() {
    g_fontCache.clear();
    g_fontCacheReady = false;
}

// 按用途类别（中文/英文/代码/数学）过滤可用字体并按内置推荐表排序：
// 英文类别将纯拉丁字体排在 CJK 字体前，数学类别强制将 OpenType MATH 字体排在最前。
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
            // List pure Latin fonts ahead of CJK-primary fonts for fast browsing
            if (a->supportsCjk != b->supportsCjk) return !a->supportsCjk;
            return iless(a->familyName, b->familyName);
        });
        break;
    }
    case FontCategory::Code: {
        static constexpr std::initializer_list<const wchar_t*> kCodePref = {
            L"JetBrains Mono", L"Cascadia Code", L"Cascadia Mono", L"Fira Code",
            L"Consolas", L"Source Code Pro", L"Maple Mono", L"Sarasa Mono SC",
            L"Hack", L"Iosevka", L"DejaVu Sans Mono", L"Ubuntu Mono", L"Courier New", L"Lucida Console",
        };
        std::sort(out.begin(), out.end(), [](const InstalledFontInfo* a, const InstalledFontInfo* b) {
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
            // True OpenType MATH fonts ALWAYS appear first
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

// 根据预设风格按优先级挑选当前系统已安装的首个可用字体，实现跨环境自适应字体组合。
FontConfig buildFontPresetConfig(size_t presetIndex, const std::vector<InstalledFontInfo>& catalog) {
    FontConfig cfg{};
    switch (presetIndex) {
    case 0: // System Default
        return cfg;
    case 1: // Modern Sans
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
    case 2: // Academic Serif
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
    case 3: // Literary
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

// 探测系统默认数学字体：优先 Cambria Math，未安装时回退至 Segoe UI Symbol。
const wchar_t* defaultMathFontFamily() {
    static const wchar_t* kDefaultMath = []() -> const wchar_t* {
        HDC dc = GetDC(nullptr);
        bool hasCambria = false;
        if (dc) {
            LOGFONTW lf{};
            lf.lfCharSet = DEFAULT_CHARSET;
            wcsncpy_s(lf.lfFaceName, LF_FACESIZE, L"Cambria Math", _TRUNCATE);
            auto proc = [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) -> int {
                *reinterpret_cast<bool*>(lp) = true;
                return 0;
            };
            EnumFontFamiliesExW(dc, &lf, proc, reinterpret_cast<LPARAM>(&hasCambria), 0);
            ReleaseDC(nullptr, dc);
        }
        return hasCambria ? L"Cambria Math" : L"Segoe UI Symbol";
    }();
    return kDefaultMath;
}

// 将用户字体配置解析为最终生效字体族；空配置或本机缺失的字体均安全回退到系统默认字体。
ResolvedFonts resolveFontConfig(const FontConfig& config, const std::vector<InstalledFontInfo>& catalog) {
    const std::wstring sysDefault = readSystemDefaultFontFamily();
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
    out.code = resolveOne(config.code, sysDefault);
    out.math = resolveOne(config.math, defaultMathFontFamily());
    return out;
}

ResolvedFonts resolveFontConfig(const FontConfig& config) {
    return resolveFontConfig(config, cachedSystemFonts());
}

// 生成 Scintilla 复合字体规格（"primary|cjk"），当主字体与中文字体相同时去重。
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

// 判断 Unicode 码点是否属于 CJK 汉字、日韩假名/谚文或全角标点区间（含 Ext B..G 扩展区）。
bool isCjkCodePoint(uint32_t cp) {
    return (cp >= 0x2E80u && cp <= 0x2FFFu) ||   // CJK Radicals, Kangxi, Ideographic Description
           (cp >= 0x3000u && cp <= 0x303Fu) ||   // CJK Symbols & Punctuation (、。〈〉《》「」【】)
           (cp >= 0x3040u && cp <= 0x33FFu) ||   // Kana, Bopomofo, Hangul Compat, Enclosed/Compat CJK
           (cp >= 0x3400u && cp <= 0x4DBFu) ||   // CJK Unified Ideographs Ext A
           (cp >= 0x4E00u && cp <= 0x9FFFu) ||   // CJK Unified Ideographs
           (cp >= 0xF900u && cp <= 0xFAFFu) ||   // CJK Compatibility Ideographs
           (cp >= 0xFE10u && cp <= 0xFE1Fu) ||   // Vertical Forms
           (cp >= 0xFE30u && cp <= 0xFE4Fu) ||   // CJK Compatibility Forms
           (cp >= 0xFF00u && cp <= 0xFF60u) ||   // Fullwidth ASCII & Punctuation (，：；（）！？)
           (cp >= 0xFFE0u && cp <= 0xFFE6u) ||   // Fullwidth Currency/Signs
           (cp >= 0x20000u && cp <= 0x3FFFFu);   // CJK Unified Ideographs Ext B..G
}

// 将混排文本切分为连续的 CJK / 非 CJK 片段：歧义标点优先继承前一个强脚本归属，
// 若位于句首无前置上下文则前瞻下一个强脚本，避免引号/破折号字体突兀跳变。
std::vector<ScriptFontRun> splitScriptFontRuns(std::wstring_view text) {
    std::vector<ScriptFontRun> runs;
    if (text.empty()) return runs;

    const size_t n = text.size();
    bool lastStrongCjk = false;
    bool hasLastStrong = false;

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
            cjk = hasLastStrong ? lastStrongCjk : peekNextStrongCjk(i + step);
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

// 在已有 DirectWrite 文本布局上仅对 CJK 片段覆写中文字体族，实现中英文混排独立选字。
void applyMixedScriptFonts(
    IDWriteTextLayout* layout,
    std::wstring_view text,
    uint32_t rangeStart,
    std::wstring_view primaryFamily,
    std::wstring_view cjkFamily) {
    if (!layout || text.empty() || cjkFamily.empty() || iequals(primaryFamily, cjkFamily)) return;

    const std::wstring cjkNull(cjkFamily);
    const auto runs = splitScriptFontRuns(text);
    for (const auto& run : runs) {
        if (!run.isCjk || run.length == 0) continue;
        const DWRITE_TEXT_RANGE range{rangeStart + run.start, run.length};
        layout->SetFontFamilyName(cjkNull.c_str(), range);
    }
}

// 构建 DirectWrite 自定义字体回退链：按顺序挂载 CJK 区间（目标中文字体）、
// 希腊/数学符号区间（目标数学字体 + Segoe UI Symbol 兜底），末级串联系统默认回退链。
void applyFontFallback(
    IDWriteFactory* dwriteFactory,
    IDWriteTextFormat* format,
    std::wstring_view cjkFamily,
    std::wstring_view mathFallbackFamily) {
    if (!dwriteFactory || !format) return;
    if (cjkFamily.empty() && mathFallbackFamily.empty()) return;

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

    LocalComPtr<IDWriteFontFallbackBuilder> builder;
    if (FAILED(factory2->CreateFontFallbackBuilder(builder.put())) || !builder) {
        return;
    }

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

    if (!mathFallbackFamily.empty()) {
        static constexpr DWRITE_UNICODE_RANGE kMathRanges[] = {
            {0x0370, 0x03FF},   // Greek & Coptic
            {0x2000, 0x2BFF},   // Operators, Arrows, Math Symbols, Misc Technical
            {0x1D400, 0x1D7FF}, // Mathematical Alphanumeric Symbols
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
    }
}

} // namespace moying
