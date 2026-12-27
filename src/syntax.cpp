// ============================================================================
// @file    src/syntax.cpp
// @module  parser.syntax
// @layer   Parser
// @brief   Implements multi-language code tokenization, language normalization, VS Code palettes, and UTF-8-to-UTF-16 span mapping.
// @deps    syntax.h, document.h (toWide), Win32 RGB macro, STL (<algorithm>, <array>, <cctype>, <cstring>)
// @exports vscodeCodePalette, normalizeCodeLang, displayCodeLang, isMathFenceLang, tokenizeCode, tokenizeCodeForUtf16
// @index
//   [SECTION:CORE_TYPES_AND_UTF8_UTILS] Core Profile Types, WordList, and UTF-8 Helpers
//   [SECTION:LANGUAGE_PROFILES] Language Profiles and Sorted Word Tables
//   [SECTION:TOKEN_BUILDER_AND_LITERAL_SCANNERS] Token Coalescer, String Escape/Interpolation, and Number Scanners
//   [SECTION:LEXER_DIFF_AND_LATEX] Diff and LaTeX Lexers
//   [SECTION:LEXER_MARKUP_AND_CSS] HTML/XML Markup and CSS Lexers
//   [SECTION:LEXER_YAML_TOML_INI] YAML, TOML, and INI Config Lexer
//   [SECTION:LEXER_GENERAL] General C-Like, Script, JSX, and Shell Lexer
//   [SECTION:LEXER_MARKDOWN_AND_DIAGRAM] Markdown Snippet and Diagram/Mindmap Lexers
//   [SECTION:PUBLIC_API_AND_UTF16_MAPPING] VS Code Palettes, Language Registry, Dispatch, and UTF-16 Offset Mapping
// @invariants
//   - Every WordList backing array MUST be strictly lexicographically sorted (enforced via static_assert(isStrictlySorted(...))) for std::binary_search.
//   - All internal lexers operate strictly in UTF-8 byte offsets and emit non-decreasing, coalesced spans via TokenBuilder; invalid UTF-8 bytes advance by 1 byte so loops always terminate.
//   - tokenizeCodeForUtf16 assumes monotonic UTF-8 byte spans from tokenizeCode and converts them in one O(N) pass (1-3 byte UTF-8 -> 1 UTF-16 unit; 4-byte UTF-8 -> 2 surrogate units).
// ============================================================================

#include "syntax.h"
#include "document.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:CORE_TYPES_AND_UTF8_UTILS] Core Profile Types, WordList, and UTF-8 Helpers
// ----------------------------------------------------------------------------

enum class LangFamily {
    PlainText,
    CLike,
    Python,
    JsTs,
    Rust,
    Go,
    Json,
    Markup,
    Css,
    Shell,
    Sql,
    YamlTomlIni,
    CMakeMake,
    Diff,
    Latex,
    Markdown,
    Mindmap,
    Generic,
};

// Non-owning sorted view over a static keyword table; requires strictly sorted entries for binary_search.
struct WordList {
    const std::string_view* data = nullptr;
    size_t size = 0;

    constexpr WordList() = default;
    template <size_t N>
    constexpr WordList(const std::array<std::string_view, N>& arr)
        : data(arr.data()), size(N) {}
    constexpr bool empty() const { return size == 0; }
    bool contains(std::string_view word) const {
        return size > 0 && std::binary_search(data, data + size, word);
    }
};

template <typename... Args>
constexpr auto makeWordArray(Args... args) {
    return std::array<std::string_view, sizeof...(Args)>{std::string_view(args)...};
}

template <size_t N>
constexpr bool isStrictlySorted(const std::array<std::string_view, N>& a) {
    for (size_t i = 1; i < N; ++i) {
        if (!(a[i - 1] < a[i])) return false;
    }
    return true;
}

// Declarative lexical feature flags and keyword tables consumed by tokenizeGeneral and tokenizeYamlTomlIni.
struct LangProfile {
    LangFamily family = LangFamily::Generic;
    bool caseInsensitive = false;
    bool hashLineComment = false;
    bool slashLineComment = false;
    bool dashLineComment = false;
    bool semiLineComment = false;
    bool percentLineComment = false;
    bool blockCommentSlashStar = false;
    bool backtickString = false;
    bool singleQuoteString = true;
    bool tripleQuoteString = false;
    bool tripleDoubleQuoteString = false;
    bool csharpStrings = false;
    bool objcAtString = false;
    bool preprocessorHash = false;
    bool decoratorAt = false;
    bool dollarVariables = false;
    bool regexSlash = false;
    bool cppRawString = false;
    bool isPowerShell = false;
    bool isBatch = false;
    bool isJsx = false;
    bool isYaml = false;
    bool isIni = false;
    bool isToml = false;
    bool isMakefile = false;
    bool isLua = false;
    WordList keywords;
    WordList controls;
    WordList types;
    WordList constants;
};

char asciiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool isAlpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

bool isHexDigit(char c) {
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

size_t utf8CharLenAt(std::string_view s, size_t i) {
    if (i >= s.size()) return 0;
    const unsigned char b = static_cast<unsigned char>(s[i]);
    if (b < 0x80) return 1;
    if ((b & 0xE0) == 0xC0 && i + 1 < s.size() && (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80) return 2;
    if ((b & 0xF0) == 0xE0 && i + 2 < s.size() &&
        (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80 &&
        (static_cast<unsigned char>(s[i + 2]) & 0xC0) == 0x80) return 3;
    if ((b & 0xF8) == 0xF0 && i + 3 < s.size() &&
        (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80 &&
        (static_cast<unsigned char>(s[i + 2]) & 0xC0) == 0x80 &&
        (static_cast<unsigned char>(s[i + 3]) & 0xC0) == 0x80) return 4;
    return 1;
}

// Decodes one UTF-8 code point at s[i], rejecting overlong encodings, UTF-16 surrogates,
// and values > U+10FFFF (returning U+FFFD with outLen=1 so callers always make forward progress).
uint32_t decodeUtf8At(std::string_view s, size_t i, size_t& outLen) {
    if (i >= s.size()) {
        outLen = 0;
        return 0;
    }
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) {
        outLen = 1;
        return b0;
    }
    const size_t len = utf8CharLenAt(s, i);
    if (len == 2) {
        const uint32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
        if (cp >= 0x80u) { outLen = 2; return cp; }
    } else if (len == 3) {
        const uint32_t cp = ((b0 & 0x0Fu) << 12) |
                            ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
        if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) { outLen = 3; return cp; }
    } else if (len == 4) {
        const uint32_t cp = ((b0 & 0x07u) << 18) |
                            ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                            ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
        if (cp >= 0x10000u && cp <= 0x10FFFFu) { outLen = 4; return cp; }
    }
    outLen = 1;
    return 0xFFFDu;
}

size_t stepEscapedChar(std::string_view s, size_t backslashPos, size_t limit) {
    if (backslashPos + 1 >= limit) return limit;
    const size_t clen = std::min(utf8CharLenAt(s, backslashPos + 1), limit - (backslashPos + 1));
    return backslashPos + 1 + (clen > 0 ? clen : 1);
}

bool isUnicodeIdentStart(uint32_t cp) {
    if (cp == '_' || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z')) return true;
    if (cp < 0x80u) return false;
    if ((cp >= 0x00C0u && cp <= 0x02AFu) && cp != 0x00D7u && cp != 0x00F7u) return true;
    if (cp >= 0x0370u && cp <= 0x052Fu && cp != 0x037Eu && cp != 0x0387u) return true;
    if (cp >= 0x0590u && cp <= 0x1EFFu) return true;
    if (cp >= 0x3041u && cp <= 0x3096u) return true;
    if (cp >= 0x30A1u && cp <= 0x30FAu) return true;
    if (cp >= 0x30FCu && cp <= 0x31BFu) return true;
    if (cp >= 0x31F0u && cp <= 0x31FFu) return true;
    if (cp >= 0x3400u && cp <= 0x4DBFu) return true;
    if (cp >= 0x4E00u && cp <= 0x9FFFu) return true;
    if (cp >= 0xAC00u && cp <= 0xD7AFu) return true;
    if (cp >= 0xF900u && cp <= 0xFAFFu) return true;
    if ((cp >= 0xFF21u && cp <= 0xFF3Au) || (cp >= 0xFF41u && cp <= 0xFF5Au) ||
        (cp >= 0xFF66u && cp <= 0xFF9Fu)) return true;
    if (cp >= 0x20000u && cp <= 0x2FA1Fu) return true;
    return false;
}

bool isUnicodeIdentCont(uint32_t cp) {
    if (cp >= '0' && cp <= '9') return true;
    if (cp >= 0x0300u && cp <= 0x036Fu) return true;
    return isUnicodeIdentStart(cp);
}

bool isIdentStart(char c) {
    return isAlpha(c) || c == '_';
}

bool isIdentChar(char c) {
    return isIdentStart(c) || isDigit(c);
}

size_t identStartLen(std::string_view s, size_t i) {
    if (i >= s.size()) return 0;
    const unsigned char b = static_cast<unsigned char>(s[i]);
    if (b < 0x80) return isIdentStart(static_cast<char>(b)) ? 1 : 0;
    size_t len = 0;
    const uint32_t cp = decodeUtf8At(s, i, len);
    return isUnicodeIdentStart(cp) ? len : 0;
}

size_t identContLen(std::string_view s, size_t i) {
    if (i >= s.size()) return 0;
    const unsigned char b = static_cast<unsigned char>(s[i]);
    if (b < 0x80) return isIdentChar(static_cast<char>(b)) ? 1 : 0;
    size_t len = 0;
    const uint32_t cp = decodeUtf8At(s, i, len);
    return isUnicodeIdentCont(cp) ? len : 0;
}

bool isAllCapsConstant(std::string_view s) {
    if (s.size() < 2) return false;
    bool hasUpper = false;
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') hasUpper = true;
        else if (isDigit(c) || c == '_') continue;
        else return false;
    }
    return hasUpper;
}

bool isPascalCaseType(std::string_view s) {
    if (s.size() < 2) return false;
    if (!(s[0] >= 'A' && s[0] <= 'Z')) return false;
    bool hasLower = false;
    for (size_t i = 1; i < s.size(); ++i) {
        if (s[i] >= 'a' && s[i] <= 'z') hasLower = true;
        else if (!(isDigit(s[i]) || (s[i] >= 'A' && s[i] <= 'Z') || s[i] == '_')) return false;
    }
    return hasLower;
}

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// Case-insensitive lookups lowercase into a 64-byte stack buffer (words > 64 bytes cannot match).
bool lookupWord(WordList list, std::string_view word, bool ci) {
    if (list.empty()) return false;
    if (!ci) return list.contains(word);
    if (word.size() > 64) return false;
    char buf[64];
    for (size_t i = 0; i < word.size(); ++i) buf[i] = asciiLower(word[i]);
    return list.contains(std::string_view(buf, word.size()));
}

// ----------------------------------------------------------------------------
// [SECTION:LANGUAGE_PROFILES] Language Profiles and Sorted Word Tables
// ----------------------------------------------------------------------------

// Returns the process-lifetime LangProfile for a canonical language ID from normalizeCodeLang.
// Unknown IDs fall back to kGeneric so unrecognized fences still receive baseline highlighting.
const LangProfile& getProfile(const std::string& lang) {
    static const LangProfile kPlain = [] {
        LangProfile p;
        p.family = LangFamily::PlainText;
        return p;
    }();

    static const LangProfile kCpp = [] {
        static constexpr auto kKw = makeWordArray(
            "alignas", "alignof", "asm", "auto", "bool", "char", "char16_t", "char32_t", "char8_t",
            "class", "concept", "const", "const_cast", "consteval", "constexpr", "constinit",
            "decltype", "delete", "double", "dynamic_cast", "enum", "explicit", "export", "extern",
            "final", "float", "friend", "import", "inline", "int", "long", "module", "mutable",
            "namespace", "new", "noexcept", "operator", "override", "private", "protected", "public",
            "register", "reinterpret_cast", "requires", "short", "signed", "sizeof", "static",
            "static_assert", "static_cast", "struct", "template", "this", "thread_local", "typedef",
            "typeid", "typename", "union", "unsigned", "using", "virtual", "void", "volatile", "wchar_t");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "case", "catch", "co_await", "co_return", "co_yield", "continue", "default",
            "do", "else", "for", "goto", "if", "return", "switch", "throw", "try", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "BOOL", "BYTE", "COLORREF", "DWORD", "FLOAT", "HBITMAP", "HDC", "HFONT", "HICON",
            "HINSTANCE", "HRESULT", "HWND", "INT", "LPARAM", "LRESULT", "POINT", "RECT", "UINT",
            "WORD", "WPARAM", "array", "function", "int16_t", "int32_t", "int64_t", "int8_t",
            "intptr_t", "map", "optional", "pair", "ptrdiff_t", "set", "shared_ptr", "size_t",
            "span", "std", "string", "string_view", "tuple", "uint16_t", "uint32_t", "uint64_t",
            "uint8_t", "uintptr_t", "unique_ptr", "unordered_map", "unordered_set", "variant",
            "vector", "weak_ptr", "wstring", "wstring_view");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray(
            "E_FAIL", "FALSE", "NULL", "S_OK", "TRUE", "false", "nullptr", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.preprocessorHash = true;
        p.cppRawString = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kObjc = [] {
        static constexpr auto kKw = makeWordArray(
            "__autoreleasing", "__strong", "__weak", "auto", "bool", "char", "class", "const",
            "double", "enum", "extern", "float", "id", "in", "inline", "inout", "instancetype",
            "int", "long", "nonatomic", "oneway", "out", "readonly", "readwrite", "register",
            "retain", "self", "short", "signed", "sizeof", "static", "strong", "struct", "super",
            "typedef", "union", "unsigned", "void", "volatile", "weak");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "case", "catch", "continue", "default", "do", "else", "finally", "for",
            "goto", "if", "return", "switch", "throw", "try", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "BOOL", "CGFloat", "CGPoint", "CGRect", "CGSize", "Class", "IMP", "NSArray",
            "NSData", "NSDate", "NSDictionary", "NSError", "NSInteger", "NSMutableArray",
            "NSMutableDictionary", "NSNumber", "NSObject", "NSSet", "NSString", "NSUInteger",
            "NSURL", "SEL", "size_t");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("FALSE", "NO", "NULL", "Nil", "TRUE", "YES", "false", "nil", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.preprocessorHash = true;
        p.decoratorAt = true;
        p.objcAtString = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kJavaCs = [] {
        static constexpr auto kKw = makeWordArray(
            "abstract", "as", "async", "base", "bool", "boolean", "byte", "char", "checked",
            "class", "const", "decimal", "delegate", "double", "enum", "event", "explicit",
            "extends", "extern", "final", "fixed", "float", "fun", "func", "get", "implements",
            "implicit", "in", "init", "int", "interface", "internal", "is", "lateinit", "let",
            "lock", "long", "native", "new", "object", "open", "operator", "out", "override",
            "package", "params", "partial", "private", "protected", "protocol", "public",
            "readonly", "record", "ref", "sbyte", "sealed", "set", "short", "sizeof",
            "stackalloc", "static", "string", "struct", "super", "synchronized", "this",
            "transient", "typeof", "uint", "ulong", "unchecked", "unsafe", "ushort", "using",
            "val", "var", "virtual", "void", "volatile", "where", "with");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "await", "break", "case", "catch", "continue", "default", "defer", "do", "else",
            "finally", "for", "foreach", "goto", "guard", "if", "import", "return", "switch",
            "throw", "throws", "try", "when", "while", "yield");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "ArrayList", "Boolean", "Console", "DateTime", "Dictionary", "Double", "Exception",
            "Float", "Guid", "HashMap", "IEnumerable", "Integer", "List", "Long", "Map", "Math",
            "Object", "Optional", "Set", "Stream", "String", "System", "Task");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("Infinity", "NaN", "false", "nil", "null", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.tripleDoubleQuoteString = true;
        p.csharpStrings = true;
        p.decoratorAt = true;
        p.preprocessorHash = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kDart = [] {
        static constexpr auto kKw = makeWordArray(
            "Function", "abstract", "as", "async", "base", "class", "const", "covariant",
            "enum", "export", "extends", "extension", "external", "factory", "final", "get",
            "hide", "implements", "import", "in", "interface", "is", "late", "library", "mixin",
            "new", "on", "operator", "part", "required", "sealed", "set", "show", "static",
            "super", "this", "typedef", "var", "void", "with");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "assert", "await", "break", "case", "catch", "continue", "default", "do", "else",
            "finally", "for", "if", "rethrow", "return", "switch", "sync", "throw", "try",
            "when", "while", "yield");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "BuildContext", "Duration", "Future", "Iterable", "List", "Map", "Object", "Set",
            "Stream", "String", "Widget", "bool", "double", "dynamic", "int", "num");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("false", "null", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.tripleQuoteString = true;
        p.tripleDoubleQuoteString = true;
        p.decoratorAt = true;
        p.dollarVariables = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kScala = [] {
        static constexpr auto kKw = makeWordArray(
            "abstract", "case", "class", "def", "derives", "end", "enum", "export", "extends",
            "extension", "final", "given", "implicit", "import", "infix", "inline", "lazy",
            "new", "object", "opaque", "open", "override", "package", "private", "protected",
            "sealed", "super", "then", "this", "trait", "transparent", "type", "using", "val",
            "var", "with");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "catch", "do", "else", "finally", "for", "if", "match", "return", "throw", "try",
            "while", "yield");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "Any", "AnyRef", "AnyVal", "Boolean", "Byte", "Char", "Double", "Float", "Future",
            "Int", "List", "Long", "Map", "None", "Nothing", "Null", "Option", "Seq", "Set",
            "Short", "Some", "String", "Unit", "Vector");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("false", "null", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.tripleDoubleQuoteString = true;
        p.decoratorAt = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kZig = [] {
        static constexpr auto kKw = makeWordArray(
            "align", "allowzero", "and", "anyframe", "anytype", "asm", "async", "await",
            "comptime", "const", "enum", "errdefer", "error", "export", "extern", "fn", "inline",
            "linksection", "noalias", "noinline", "nosuspend", "opaque", "or", "packed", "pub",
            "resume", "struct", "suspend", "test", "threadlocal", "union", "unreachable",
            "usingnamespace", "var", "volatile");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "catch", "continue", "defer", "else", "for", "if", "orelse", "return",
            "switch", "try", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "anyerror", "anyopaque", "bool", "c_int", "c_long", "c_short", "c_uint", "c_ulong",
            "c_ushort", "comptime_float", "comptime_int", "f128", "f16", "f32", "f64", "f80",
            "i128", "i16", "i32", "i64", "i8", "isize", "noreturn", "type", "u128", "u16", "u32",
            "u64", "u8", "usize", "void");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("false", "null", "true", "undefined");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.decoratorAt = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kPhp = [] {
        static constexpr auto kKw = makeWordArray(
            "abstract", "and", "array", "as", "callable", "class", "clone", "const", "echo",
            "enum", "extends", "final", "fn", "function", "global", "implements", "instanceof",
            "insteadof", "interface", "namespace", "new", "or", "print", "private", "protected",
            "public", "readonly", "static", "trait", "use", "var", "xor");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "case", "catch", "continue", "declare", "default", "do", "else", "elseif",
            "enddeclare", "endfor", "endforeach", "endif", "endswitch", "endwhile", "finally",
            "for", "foreach", "goto", "if", "include", "include_once", "match", "require",
            "require_once", "return", "switch", "throw", "try", "while", "yield");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "Exception", "Throwable", "bool", "float", "int", "iterable", "mixed", "never",
            "object", "parent", "self", "string", "void");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray(
            "FALSE", "NULL", "TRUE", "__CLASS__", "__DIR__", "__FILE__", "__FUNCTION__",
            "__LINE__", "false", "null", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.hashLineComment = true;
        p.blockCommentSlashStar = true;
        p.dollarVariables = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kProtobuf = [] {
        static constexpr auto kKw = makeWordArray(
            "edition", "enum", "extend", "extensions", "import", "map", "max", "message",
            "oneof", "option", "optional", "package", "public", "repeated", "required",
            "reserved", "returns", "rpc", "service", "stream", "syntax", "to", "weak");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kTyp = makeWordArray(
            "Any", "Duration", "Empty", "Timestamp", "bool", "bytes", "double", "fixed32",
            "fixed64", "float", "google", "int32", "int64", "sfixed32", "sfixed64", "sint32",
            "sint64", "string", "uint32", "uint64");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("false", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.keywords = kKw;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kPython = [] {
        static constexpr auto kKw = makeWordArray(
            "and", "async", "class", "cls", "def", "del", "global", "in", "is", "lambda",
            "nonlocal", "not", "or", "self");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "as", "assert", "await", "break", "case", "continue", "elif", "else", "except",
            "finally", "for", "from", "if", "import", "match", "pass", "raise", "return",
            "try", "while", "with", "yield");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "Any", "AttributeError", "Callable", "Dict", "Exception", "IndexError", "Iterable",
            "KeyError", "List", "Mapping", "Optional", "Protocol", "RuntimeError", "Sequence",
            "Set", "Tuple", "TypeError", "TypeVar", "Union", "ValueError", "bool", "bytearray",
            "bytes", "complex", "dict", "float", "frozenset", "int", "list", "memoryview",
            "object", "range", "set", "slice", "str", "tuple", "type");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray(
            "Ellipsis", "False", "None", "NotImplemented", "True", "__main__", "__name__");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Python;
        p.hashLineComment = true;
        p.tripleQuoteString = true;
        p.decoratorAt = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kJsTs = [] {
        static constexpr auto kKw = makeWordArray(
            "abstract", "accessor", "async", "class", "const", "constructor", "declare", "delete",
            "enum", "extends", "function", "get", "implements", "in", "infer", "instanceof",
            "interface", "is", "keyof", "let", "module", "namespace", "new", "of", "override",
            "private", "protected", "public", "readonly", "satisfies", "set", "static", "super",
            "this", "type", "typeof", "var", "void");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "as", "asserts", "await", "break", "case", "catch", "continue", "debugger", "default",
            "do", "else", "export", "finally", "for", "from", "if", "import", "return", "switch",
            "throw", "try", "while", "with", "yield");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "Array", "Date", "Document", "Error", "Function", "HTMLElement", "JSON", "Map",
            "Math", "Object", "Omit", "Partial", "Pick", "Promise", "Readonly", "Record", "RegExp",
            "Request", "Required", "Response", "Set", "Uint8Array", "WeakMap", "WeakSet", "Window",
            "any", "bigint", "boolean", "console", "never", "number", "object", "string",
            "symbol", "unknown");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray(
            "Infinity", "NaN", "false", "globalThis", "null", "true", "undefined");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::JsTs;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.backtickString = true;
        p.decoratorAt = true;
        p.regexSlash = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kJsxTsx = [] {
        LangProfile p = kJsTs;
        p.isJsx = true;
        return p;
    }();

    static const LangProfile kRust = [] {
        static constexpr auto kKw = makeWordArray(
            "Self", "as", "async", "const", "crate", "dyn", "enum", "extern", "fn", "impl",
            "let", "mod", "move", "mut", "pub", "ref", "self", "static", "struct", "super",
            "trait", "type", "unsafe", "use", "where");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "await", "break", "continue", "else", "for", "if", "in", "loop", "match", "return", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "Arc", "BTreeMap", "BTreeSet", "Box", "Cell", "Cow", "Future", "HashMap", "HashSet",
            "Option", "Path", "PathBuf", "Pin", "Rc", "RefCell", "Result", "String", "Vec",
            "bool", "char", "f32", "f64", "i128", "i16", "i32", "i64", "i8", "isize", "str",
            "u128", "u16", "u32", "u64", "u8", "usize");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("Err", "None", "Ok", "Some", "false", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Rust;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.preprocessorHash = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kGo = [] {
        static constexpr auto kKw = makeWordArray(
            "chan", "const", "func", "interface", "map", "package", "struct", "type", "var");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "case", "continue", "default", "defer", "else", "fallthrough", "for", "go",
            "goto", "if", "import", "range", "return", "select", "switch");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "any", "bool", "byte", "comparable", "complex128", "complex64", "error", "float32",
            "float64", "int", "int16", "int32", "int64", "int8", "rune", "string", "uint",
            "uint16", "uint32", "uint64", "uint8", "uintptr");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("false", "iota", "nil", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Go;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.backtickString = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kJson = [] {
        static constexpr auto kConst = makeWordArray("false", "null", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Json;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.singleQuoteString = false;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kMarkup = [] {
        LangProfile p;
        p.family = LangFamily::Markup;
        return p;
    }();

    static const LangProfile kCss = [] {
        LangProfile p;
        p.family = LangFamily::Css;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        return p;
    }();

    static const LangProfile kBash = [] {
        static constexpr auto kKw = makeWordArray(
            "alias", "declare", "export", "function", "local", "readonly", "set", "typeset", "unset");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "case", "continue", "do", "done", "elif", "else", "esac", "exit", "fi",
            "for", "if", "in", "return", "select", "source", "then", "until", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "awk", "cargo", "cat", "cd", "chmod", "chown", "cmake", "cp", "ctest", "curl",
            "docker", "echo", "eval", "exec", "find", "git", "go", "grep", "ls", "make",
            "mkdir", "mv", "ninja", "node", "npm", "npx", "pip", "printf", "pwd", "python",
            "python3", "read", "rm", "sed", "shift", "sudo", "test", "trap", "wget", "xargs");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("false", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Shell;
        p.hashLineComment = true;
        p.backtickString = true;
        p.dollarVariables = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kPowerShell = [] {
        static constexpr auto kKw = makeWordArray(
            "begin", "class", "end", "enum", "filter", "function", "param", "process", "using", "workflow");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "catch", "continue", "do", "else", "elseif", "exit", "finally", "for",
            "foreach", "if", "in", "return", "switch", "throw", "trap", "try", "until", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kConst = makeWordArray("$false", "$null", "$true", "false", "null", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Shell;
        p.caseInsensitive = true;
        p.hashLineComment = true;
        p.dollarVariables = true;
        p.isPowerShell = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kBatch = [] {
        static constexpr auto kKw = makeWordArray(
            "cd", "color", "echo", "endlocal", "popd", "pushd", "set", "setlocal", "title");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "call", "defined", "do", "else", "exist", "exit", "for", "goto", "if", "in", "not");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kConst = makeWordArray("nul", "off", "on");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Shell;
        p.caseInsensitive = true;
        p.isBatch = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kRuby = [] {
        static constexpr auto kKw = makeWordArray(
            "alias", "begin", "class", "def", "defined?", "end", "module", "self", "super", "undef");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "and", "break", "case", "do", "else", "elsif", "ensure", "extend", "for", "if", "in",
            "include", "next", "not", "or", "raise", "redo", "require", "require_relative",
            "rescue", "retry", "return", "then", "unless", "until", "when", "while", "yield");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "Array", "Class", "Float", "Hash", "Integer", "Method", "Module", "Object", "Proc",
            "String", "Struct", "Symbol");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("__FILE__", "__LINE__", "false", "nil", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Shell;
        p.hashLineComment = true;
        p.backtickString = true;
        p.dollarVariables = true;
        p.decoratorAt = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kPerl = [] {
        static constexpr auto kKw = makeWordArray(
            "BEGIN", "CHECK", "END", "INIT", "UNITCHECK", "local", "my", "no", "our", "package",
            "require", "state", "sub", "use");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "default", "die", "do", "else", "elsif", "eval", "for", "foreach", "given", "goto",
            "if", "last", "next", "redo", "return", "unless", "until", "warn", "when", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kConst = makeWordArray(
            "__DATA__", "__END__", "__FILE__", "__LINE__", "__PACKAGE__", "undef");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Shell;
        p.hashLineComment = true;
        p.backtickString = true;
        p.dollarVariables = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kSql = [] {
        static constexpr auto kKw = makeWordArray(
            "add", "all", "alter", "and", "as", "asc", "between", "by", "check", "column",
            "constraint", "create", "cross", "database", "default", "delete", "desc", "distinct",
            "drop", "exists", "explain", "foreign", "from", "full", "group", "having", "in",
            "index", "inner", "insert", "into", "is", "join", "key", "left", "like", "limit",
            "not", "offset", "on", "or", "order", "outer", "primary", "references", "replace",
            "right", "schema", "select", "set", "table", "temp", "temporary", "top", "truncate",
            "union", "unique", "update", "using", "values", "view", "where", "with");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "begin", "case", "commit", "declare", "else", "end", "exec", "execute", "fetch",
            "grant", "if", "loop", "open", "over", "partition", "procedure", "return", "revoke",
            "rollback", "savepoint", "then", "transaction", "trigger", "when", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "bigint", "binary", "bit", "blob", "bool", "boolean", "char", "clob", "date",
            "datetime", "decimal", "double", "float", "int", "integer", "json", "jsonb",
            "nchar", "numeric", "nvarchar", "real", "serial", "smallint", "text", "time",
            "timestamp", "tinyint", "uuid", "varbinary", "varchar");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray(
            "current_date", "current_time", "current_timestamp", "false", "null", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Sql;
        p.caseInsensitive = true;
        p.dashLineComment = true;
        p.blockCommentSlashStar = true;
        p.backtickString = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kYaml = [] {
        static constexpr auto kConst = makeWordArray(
            "FALSE", "False", "NULL", "Null", "TRUE", "True", "false", "no", "null", "true", "yes", "~");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::YamlTomlIni;
        p.hashLineComment = true;
        p.isYaml = true;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kToml = [] {
        static constexpr auto kConst = makeWordArray("false", "inf", "nan", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::YamlTomlIni;
        p.hashLineComment = true;
        p.isToml = true;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kIni = [] {
        static constexpr auto kConst = makeWordArray("false", "no", "off", "on", "true", "yes");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::YamlTomlIni;
        p.hashLineComment = true;
        p.semiLineComment = true;
        p.isIni = true;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kCMake = [] {
        static constexpr auto kKwSorted = makeWordArray(
            "add_compile_definitions", "add_executable", "add_library", "add_subdirectory",
            "add_test", "cmake_minimum_required", "configure_file", "enable_testing",
            "endfunction", "endmacro", "execute_process", "file", "find_package", "function",
            "get_filename_component", "include", "include_directories", "install", "list",
            "macro", "math", "message", "option", "project", "set", "set_target_properties",
            "string", "target_compile_definitions", "target_compile_options",
            "target_include_directories", "target_link_libraries", "target_link_options",
            "target_sources", "unset");
        static_assert(isStrictlySorted(kKwSorted));
        static constexpr auto kCtrl = makeWordArray(
            "break", "continue", "else", "elseif", "endforeach", "endif", "endwhile", "foreach",
            "if", "return", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kConst = makeWordArray(
            "configure_depends", "false", "fatal_error", "interface", "mingw", "module", "msvc",
            "object", "off", "on", "private", "public", "required", "shared", "static", "status",
            "true", "warning", "win32");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CMakeMake;
        p.caseInsensitive = true;
        p.hashLineComment = true;
        p.dollarVariables = true;
        p.keywords = kKwSorted;
        p.controls = kCtrl;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kMakefile = [] {
        static constexpr auto kKw = makeWordArray(
            "define", "endef", "export", "include", "override", "sinclude", "unexport", "vpath");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "else", "endif", "ifdef", "ifeq", "ifndef", "ifneq");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kConst = makeWordArray(
            "CURDIR", "MAKE", "MAKECMDGOALS", "SHELL");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CMakeMake;
        p.hashLineComment = true;
        p.dollarVariables = true;
        p.isMakefile = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kDockerfile = [] {
        static constexpr auto kKw = makeWordArray(
            "add", "arg", "as", "cmd", "copy", "entrypoint", "env", "expose", "from",
            "healthcheck", "label", "maintainer", "onbuild", "run", "shell", "stopsignal",
            "user", "volume", "workdir");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kConst = makeWordArray("interval", "none", "retries", "start-period", "timeout");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::CMakeMake;
        p.caseInsensitive = true;
        p.hashLineComment = true;
        p.dollarVariables = true;
        p.keywords = kKw;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kLua = [] {
        static constexpr auto kKw = makeWordArray(
            "and", "function", "in", "local", "not", "or");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "do", "else", "elseif", "end", "for", "goto", "if", "repeat", "return",
            "then", "until", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "coroutine", "io", "math", "os", "string", "table");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("false", "nil", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Generic;
        p.dashLineComment = true;
        p.isLua = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kR = [] {
        static constexpr auto kKw = makeWordArray(
            "attach", "detach", "function", "in", "library", "require", "source");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "break", "else", "for", "if", "next", "repeat", "return", "while");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kTyp = makeWordArray(
            "character", "complex", "double", "factor", "integer", "list", "logical",
            "matrix", "numeric", "vector");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray(
            "FALSE", "Inf", "NA", "NA_character_", "NA_complex_", "NA_integer_", "NA_real_",
            "NULL", "NaN", "TRUE");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Generic;
        p.hashLineComment = true;
        p.backtickString = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kGraphQL = [] {
        static constexpr auto kKw = makeWordArray(
            "directive", "enum", "extend", "fragment", "implements", "input", "interface",
            "mutation", "on", "query", "repeatable", "scalar", "schema", "subscription",
            "type", "union");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kTyp = makeWordArray("Boolean", "Float", "ID", "Int", "String");
        static_assert(isStrictlySorted(kTyp));
        static constexpr auto kConst = makeWordArray("false", "null", "true");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Generic;
        p.hashLineComment = true;
        p.tripleDoubleQuoteString = true;
        p.decoratorAt = true;
        p.dollarVariables = true;
        p.keywords = kKw;
        p.types = kTyp;
        p.constants = kConst;
        return p;
    }();

    static const LangProfile kDiff = [] {
        LangProfile p;
        p.family = LangFamily::Diff;
        return p;
    }();

    static const LangProfile kLatex = [] {
        LangProfile p;
        p.family = LangFamily::Latex;
        p.percentLineComment = true;
        return p;
    }();

    static const LangProfile kMarkdown = [] {
        LangProfile p;
        p.family = LangFamily::Markdown;
        return p;
    }();

    static const LangProfile kGeneric = [] {
        static constexpr auto kKw = makeWordArray(
            "async", "auto", "bool", "class", "const", "def", "double", "enum", "float", "fn",
            "func", "function", "int", "interface", "let", "namespace", "new", "private",
            "protected", "public", "static", "string", "struct", "type", "using", "var", "void");
        static_assert(isStrictlySorted(kKw));
        static constexpr auto kCtrl = makeWordArray(
            "await", "break", "case", "catch", "continue", "do", "elif", "else", "export",
            "finally", "for", "from", "if", "import", "match", "return", "switch", "throw",
            "try", "while", "yield");
        static_assert(isStrictlySorted(kCtrl));
        static constexpr auto kConst = makeWordArray(
            "False", "None", "True", "false", "nil", "null", "nullptr", "true", "undefined");
        static_assert(isStrictlySorted(kConst));
        LangProfile p;
        p.family = LangFamily::Generic;
        p.slashLineComment = true;
        p.hashLineComment = true;
        p.blockCommentSlashStar = true;
        p.keywords = kKw;
        p.controls = kCtrl;
        p.constants = kConst;
        return p;
    }();

    if (lang == "text") return kPlain;
    if (lang == "cpp" || lang == "c") return kCpp;
    if (lang == "objc") return kObjc;
    if (lang == "java" || lang == "csharp" || lang == "kotlin" || lang == "swift") return kJavaCs;
    if (lang == "dart") return kDart;
    if (lang == "scala") return kScala;
    if (lang == "zig") return kZig;
    if (lang == "php") return kPhp;
    if (lang == "protobuf") return kProtobuf;
    if (lang == "python") return kPython;
    if (lang == "javascript" || lang == "typescript") return kJsTs;
    if (lang == "jsx" || lang == "tsx") return kJsxTsx;
    if (lang == "rust") return kRust;
    if (lang == "go") return kGo;
    if (lang == "json") return kJson;
    if (lang == "html" || lang == "xml" || lang == "vue" || lang == "svelte") return kMarkup;
    if (lang == "css") return kCss;
    if (lang == "bash") return kBash;
    if (lang == "powershell") return kPowerShell;
    if (lang == "batch") return kBatch;
    if (lang == "ruby") return kRuby;
    if (lang == "perl") return kPerl;
    if (lang == "sql") return kSql;
    if (lang == "yaml") return kYaml;
    if (lang == "toml") return kToml;
    if (lang == "ini") return kIni;
    if (lang == "cmake") return kCMake;
    if (lang == "makefile") return kMakefile;
    if (lang == "dockerfile") return kDockerfile;
    if (lang == "lua") return kLua;
    if (lang == "r") return kR;
    if (lang == "graphql") return kGraphQL;
    if (lang == "diff") return kDiff;
    if (lang == "latex" || lang == "math") return kLatex;
    if (lang == "markdown") return kMarkdown;
    if (lang == "mindmap" || lang == "markmap" || lang == "mermaid" || lang == "flowchart") {
        static const LangProfile kMindmap = [] {
            LangProfile p;
            p.family = LangFamily::Mindmap;
            return p;
        }();
        return kMindmap;
    }
    return kGeneric;
}

// ----------------------------------------------------------------------------
// [SECTION:TOKEN_BUILDER_AND_LITERAL_SCANNERS] Token Coalescer, String Escape/Interpolation, and Number Scanners
// ----------------------------------------------------------------------------

// Accumulates UTF-8 byte spans, coalescing adjacent identical CodeTokens and shifting all
// emitted spans by baseOffset_ so embedded sub-lexers (HTML script/style, JSX) relocate cleanly.
class TokenBuilder {
public:
    explicit TokenBuilder(size_t baseOffset = 0) : baseOffset_(baseOffset) {}

    void push(size_t start, size_t len, CodeToken tok) {
        if (len == 0) return;
        const uint32_t s = static_cast<uint32_t>(baseOffset_ + start);
        const uint32_t l = static_cast<uint32_t>(len);
        if (!spans_.empty()) {
            auto& back = spans_.back();
            if (back.token == tok && back.start + back.length == s) {
                back.length += l;
                return;
            }
        }
        spans_.push_back({s, l, tok});
    }

    void appendFrom(const std::vector<CodeTokenSpan>& child) {
        for (const auto& sp : child) {
            push(sp.start, sp.length, sp.token);
        }
    }

    std::vector<CodeTokenSpan> take() { return std::move(spans_); }

private:
    size_t baseOffset_ = 0;
    std::vector<CodeTokenSpan> spans_;
};

// Finds the matching '}' for a template/format interpolation starting at openBracePos,
// skipping quoted strings, optional comments, and nested backtick templates (capped at depthGuard < 16).
// Fails fast when a nested interpolation is unclosed so adversarial inputs stay O(N) instead of exponential.
size_t findMatchingInterpBrace(
    std::string_view code,
    size_t openBracePos,
    size_t end,
    bool allowNestedBacktick,
    bool allowComments,
    int depthGuard = 0,
    bool* outSawCloseBrace = nullptr) {
    int depth = 1;
    size_t j = openBracePos + 1;
    while (j < end && depth > 0) {
        const char ch = code[j];
        if (ch == '\'' || ch == '"') {
            const char q = ch;
            ++j;
            while (j < end && code[j] != q) {
                if (code[j] == '\\' && j + 1 < end) j = stepEscapedChar(code, j, end);
                else j += utf8CharLenAt(code, j);
            }
            if (j < end) ++j;
            continue;
        }
        if (allowNestedBacktick && ch == '`' && depthGuard < 16) {
            ++j;
            while (j < end && code[j] != '`') {
                if (code[j] == '\\' && j + 1 < end) {
                    j = stepEscapedChar(code, j, end);
                    continue;
                }
                if (code[j] == '$' && j + 1 < end && code[j + 1] == '{') {
                    const size_t nestedClose = findMatchingInterpBrace(
                        code, j + 1, end, true, allowComments, depthGuard + 1, outSawCloseBrace);
                    if (nestedClose != std::string_view::npos) {
                        j = nestedClose + 1;
                        continue;
                    }
                    // Fail fast: an unclosed nested ${ consumes to `end`, avoiding exponential re-descent.
                    return std::string_view::npos;
                }
                j += utf8CharLenAt(code, j);
            }
            if (j < end) ++j;
            continue;
        }
        if (allowComments && ch == '/' && j + 1 < end) {
            if (code[j + 1] == '/') {
                const size_t eol = code.find('\n', j + 2);
                j = (eol == std::string_view::npos || eol >= end) ? end : eol + 1;
                continue;
            }
            if (code[j + 1] == '*') {
                const size_t closeC = code.find("*/", j + 2);
                j = (closeC == std::string_view::npos || closeC + 2 > end) ? end : closeC + 2;
                continue;
            }
        }
        if (ch == '{') ++depth;
        else if (ch == '}') {
            if (outSawCloseBrace) *outSawCloseBrace = true;
            --depth;
            if (depth == 0) return j;
        }
        j += utf8CharLenAt(code, j);
    }
    return std::string_view::npos;
}

// Splits a pre-delimited string literal [start, end) into String, Escape, and interpolation
// spans (handling backslash escapes, ${...}, {...}, PowerShell backticks, and SQL/PS doubled quotes).
void emitStringWithEscapes(
    TokenBuilder& out,
    std::string_view code,
    size_t start,
    size_t end,
    bool allowBackslashEscape,
    bool allowTemplateInterp,
    bool allowFormatBraces,
    bool allowBacktickEscape = false,
    bool allowDoubledQuoteEscape = false,
    size_t quoteLen = 1) {
    const char openQuote = (start < end) ? code[start] : '"';
    size_t innerEnd = end;
    if (allowDoubledQuoteEscape && end >= start + 2 * quoteLen &&
        code.compare(end - quoteLen, quoteLen, code.substr(start, quoteLen)) == 0) {
        innerEnd = end - quoteLen;
    }
    size_t seg = start;
    bool templateInterpExhausted = false;
    bool formatBraceExhausted = false;
    for (size_t i = start; i < end;) {
        if (allowDoubledQuoteEscape && i >= start + quoteLen && i + 1 < innerEnd &&
            code[i] == openQuote && code[i + 1] == openQuote) {
            out.push(seg, i - seg, CodeToken::String);
            out.push(i, 2, CodeToken::Escape);
            i += 2;
            seg = i;
            continue;
        }
        if (allowBacktickEscape && code[i] == '`' && i + 1 < end) {
            out.push(seg, i - seg, CodeToken::String);
            size_t escEnd = stepEscapedChar(code, i, end);
            if (code[i + 1] == 'u' && i + 2 < end && code[i + 2] == '{') {
                size_t close = code.find('}', i + 3);
                if (close != std::string_view::npos && close < end) escEnd = close + 1;
            }
            out.push(i, escEnd - i, CodeToken::Escape);
            i = escEnd;
            seg = i;
            continue;
        }
        if (allowBackslashEscape && code[i] == '\\' && i + 1 < end) {
            out.push(seg, i - seg, CodeToken::String);
            size_t escEnd = stepEscapedChar(code, i, end);
            const char next = code[i + 1];
            if (next == 'x' && i + 4 <= end && isHexDigit(code[i + 2]) && isHexDigit(code[i + 3])) {
                escEnd = i + 4;
            } else if (next == 'u') {
                if (i + 2 < end && code[i + 2] == '{') {
                    size_t close = code.find('}', i + 3);
                    if (close != std::string_view::npos && close < end) escEnd = close + 1;
                } else if (i + 6 <= end) {
                    bool ok = true;
                    for (size_t k = 2; k < 6; ++k) ok = ok && isHexDigit(code[i + k]);
                    if (ok) escEnd = i + 6;
                }
            } else if (next == 'U' && i + 10 <= end) {
                bool ok = true;
                for (size_t k = 2; k < 10; ++k) ok = ok && isHexDigit(code[i + k]);
                if (ok) escEnd = i + 10;
            }
            out.push(i, escEnd - i, CodeToken::Escape);
            i = escEnd;
            seg = i;
            continue;
        }
        if (allowTemplateInterp && !templateInterpExhausted && code[i] == '$' && i + 1 < end && code[i + 1] == '{') {
            bool sawClose = false;
            const size_t closePos = findMatchingInterpBrace(code, i + 1, end, true, true, 0, &sawClose);
            if (closePos != std::string_view::npos) {
                out.push(seg, i - seg, CodeToken::String);
                out.push(i, 2, CodeToken::Keyword);
                out.push(i + 2, closePos - (i + 2), CodeToken::Variable);
                out.push(closePos, 1, CodeToken::Keyword);
                i = closePos + 1;
                seg = i;
                continue;
            }
            if (!sawClose) templateInterpExhausted = true;
        }
        if (allowFormatBraces && code[i] == '}') {
            if (i + 1 < end && code[i + 1] == '}') {
                out.push(seg, i - seg, CodeToken::String);
                out.push(i, 2, CodeToken::Escape);
                i += 2;
                seg = i;
                continue;
            }
        }
        if (allowFormatBraces && code[i] == '{') {
            if (i + 1 < end && code[i + 1] == '{') {
                out.push(seg, i - seg, CodeToken::String);
                out.push(i, 2, CodeToken::Escape);
                i += 2;
                seg = i;
                continue;
            }
            if (!formatBraceExhausted) {
                bool sawClose = false;
                const size_t closePos = findMatchingInterpBrace(code, i, end, false, false, 0, &sawClose);
                if (closePos != std::string_view::npos) {
                    out.push(seg, i - seg, CodeToken::String);
                    out.push(i, 1, CodeToken::Escape);
                    if (closePos > i + 1) out.push(i + 1, closePos - (i + 1), CodeToken::Variable);
                    out.push(closePos, 1, CodeToken::Escape);
                    i = closePos + 1;
                    seg = i;
                    continue;
                }
                if (!sawClose) formatBraceExhausted = true;
            }
        }
        i += utf8CharLenAt(code, i);
    }
    if (seg < end) out.push(seg, end - seg, CodeToken::String);
}

// Scans hex/binary/octal/decimal/scientific numeric literals with optional type or CSS unit suffix.
size_t scanNumber(std::string_view code, size_t pos, bool allowCssUnits) {
    const size_t n = code.size();
    size_t i = pos;
    if (code[i] == '0' && i + 1 < n && (code[i + 1] == 'x' || code[i + 1] == 'X')) {
        i += 2;
        while (i < n && (isHexDigit(code[i]) || code[i] == '_' || code[i] == '\'')) ++i;
    } else if (code[i] == '0' && i + 1 < n && (code[i + 1] == 'b' || code[i + 1] == 'B')) {
        i += 2;
        while (i < n && (code[i] == '0' || code[i] == '1' || code[i] == '_' || code[i] == '\'')) ++i;
    } else if (code[i] == '0' && i + 1 < n && (code[i + 1] == 'o' || code[i + 1] == 'O')) {
        i += 2;
        while (i < n && ((code[i] >= '0' && code[i] <= '7') || code[i] == '_' || code[i] == '\'')) ++i;
    } else {
        while (i < n && (isDigit(code[i]) || code[i] == '_' || code[i] == '\'')) ++i;
        if (i < n && code[i] == '.' && (i + 1 >= n || code[i + 1] != '.')) {
            ++i;
            while (i < n && (isDigit(code[i]) || code[i] == '_' || code[i] == '\'')) ++i;
        }
        if (i < n && (code[i] == 'e' || code[i] == 'E')) {
            size_t j = i + 1;
            if (j < n && (code[j] == '+' || code[j] == '-')) ++j;
            if (j < n && isDigit(code[j])) {
                i = j;
                while (i < n && (isDigit(code[i]) || code[i] == '_' || code[i] == '\'')) ++i;
            }
        }
    }
    if (allowCssUnits) {
        if (i < n && code[i] == '%') {
            ++i;
        } else {
            size_t u = i;
            while (u < n && isAlpha(code[u])) ++u;
            if (u > i && u - i <= 4) i = u;
        }
    } else {
        size_t u = i;
        while (u < n && (isAlpha(code[u]) || isDigit(code[u]))) ++u;
        if (u > i && u - i <= 5) i = u;
    }
    return i;
}

// ----------------------------------------------------------------------------
// [SECTION:LEXER_DIFF_AND_LATEX] Diff and LaTeX Lexers
// ----------------------------------------------------------------------------

// Line-oriented unified diff lexer mapping @@ hunks, file headers, and +/- lines to CodeTokens.
void tokenizeDiff(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    for (size_t i = 0; i < n;) {
        size_t eol = code.find('\n', i);
        if (eol == std::string_view::npos) eol = n;
        else ++eol;
        const std::string_view line = code.substr(i, eol - i);
        CodeToken tok = CodeToken::Plain;
        if (line.rfind("@@", 0) == 0) tok = CodeToken::Control;
        else if (line.rfind("+++", 0) == 0 || line.rfind("---", 0) == 0 || line.rfind("diff ", 0) == 0 ||
                 line.rfind("index ", 0) == 0) tok = CodeToken::Keyword;
        else if (!line.empty() && line[0] == '+') tok = CodeToken::Comment;
        else if (!line.empty() && line[0] == '-') tok = CodeToken::String;
        out.push(i, eol - i, tok);
        i = eol;
    }
}

// LaTeX lexer shared by latex/math fences and markdown.cpp math spans: distinguishes control vs
// general commands, types {arg} after \begin/\end/\color/\textcolor, and keeps \text/\mbox bodies Plain.
void tokenizeLatex(std::string_view code, TokenBuilder& out) {
    static constexpr auto kCtrlCmdSorted = makeWordArray(
        "Big", "Bigg", "Biggl", "Biggm", "Biggr", "Bigl", "Bigm", "Bigr",
        "DeclareMathOperator", "atop", "begin", "bf", "big", "bigg", "biggl", "biggm",
        "biggr", "bigl", "bigm", "bigr", "bm", "bmod", "boldsymbol", "choose", "color",
        "displaystyle", "end", "hdashline", "hline", "hphantom", "label", "left", "limits",
        "mathbb", "mathbf", "mathcal", "mathfrak", "mathit", "mathrm", "mathscr", "mathsf",
        "mathtt", "mbox", "middle", "newcommand", "nolimits", "nonumber", "notag",
        "operatorname", "operatorname*", "over", "overset", "phantom", "renewcommand",
        "right", "rm", "scriptscriptstyle", "scriptstyle", "section", "smash", "stackrel",
        "subsection", "substack", "subsubsection", "tag", "tag*", "text", "textbf",
        "textcolor", "textit", "textrm", "textstyle", "texttt", "underset", "usepackage",
        "vphantom", "xleftarrow", "xleftrightarrow", "xrightarrow");
    static_assert(isStrictlySorted(kCtrlCmdSorted));
    static constexpr auto kStarredCmdArr = makeWordArray(
        "DeclareMathOperator", "hspace", "newcommand", "operatorname", "renewcommand",
        "section", "subsection", "subsubsection", "tag", "vspace");
    static_assert(isStrictlySorted(kStarredCmdArr));
    static constexpr auto kRawTextCmdArr = makeWordArray(
        "mbox", "text", "textbf", "textit", "textrm", "texttt");
    static_assert(isStrictlySorted(kRawTextCmdArr));
    const WordList kControlCmds(kCtrlCmdSorted);
    const WordList kStarredCmds(kStarredCmdArr);
    const WordList kRawTextCmds(kRawTextCmdArr);

    const size_t n = code.size();
    for (size_t i = 0; i < n;) {
        const char c = code[i];
        if (c == '%') {
            size_t eol = code.find('\n', i);
            if (eol == std::string_view::npos) eol = n;
            out.push(i, eol - i, CodeToken::Comment);
            i = eol;
            continue;
        }
        if (c == '\\') {
            if (i + 1 < n && isAlpha(code[i + 1])) {
                size_t j = i + 2;
                while (j < n && isAlpha(code[j])) ++j;
                const std::string_view baseCmd = code.substr(i + 1, j - i - 1);
                if (j < n && code[j] == '*' && kStarredCmds.contains(baseCmd)) {
                    ++j;
                }
                const std::string_view cmd = code.substr(i + 1, j - i - 1);
                const bool isCtrl = kControlCmds.contains(cmd);
                out.push(i, j - i, isCtrl ? CodeToken::Control : CodeToken::Keyword);
                i = j;

                if (cmd == "begin" || cmd == "end" || cmd == "color" || cmd == "textcolor") {
                    size_t ws = i;
                    while (ws < n && (code[ws] == ' ' || code[ws] == '\t')) ++ws;
                    if (ws < n && code[ws] == '{') {
                        if (ws > i) out.push(i, ws - i, CodeToken::Plain);
                        out.push(ws, 1, CodeToken::Function);
                        size_t nameStart = ws + 1;
                        size_t nameEnd = nameStart;
                        while (nameEnd < n && code[nameEnd] != '}' && code[nameEnd] != '\n' && code[nameEnd] != '{') {
                            ++nameEnd;
                        }
                        if (nameEnd > nameStart) {
                            out.push(nameStart, nameEnd - nameStart, CodeToken::Type);
                        }
                        if (nameEnd < n && code[nameEnd] == '}') {
                            out.push(nameEnd, 1, CodeToken::Function);
                            i = nameEnd + 1;
                        } else {
                            i = nameEnd;
                        }
                    }
                    continue;
                }

                if (kRawTextCmds.contains(cmd)) {
                    size_t ws = i;
                    while (ws < n && (code[ws] == ' ' || code[ws] == '\t')) ++ws;
                    if (ws < n && code[ws] == '{') {
                        if (ws > i) out.push(i, ws - i, CodeToken::Plain);
                        out.push(ws, 1, CodeToken::Function);
                        size_t k = ws + 1;
                        int braceDepth = 1;
                        size_t segStart = k;
                        while (k < n && braceDepth > 0) {
                            if (code[k] == '\\' && k + 1 < n) {
                                if (k > segStart) out.push(segStart, k - segStart, CodeToken::Plain);
                                const size_t escEnd = stepEscapedChar(code, k, n);
                                out.push(k, escEnd - k, CodeToken::Escape);
                                k = escEnd;
                                segStart = k;
                                continue;
                            }
                            if (code[k] == '{') {
                                ++braceDepth;
                                ++k;
                            } else if (code[k] == '}') {
                                --braceDepth;
                                if (braceDepth == 0) {
                                    if (k > segStart) out.push(segStart, k - segStart, CodeToken::Plain);
                                    out.push(k, 1, CodeToken::Function);
                                    ++k;
                                    break;
                                }
                                ++k;
                            } else {
                                k += utf8CharLenAt(code, k);
                            }
                        }
                        if (braceDepth > 0 && k > segStart) {
                            out.push(segStart, k - segStart, CodeToken::Plain);
                        }
                        i = k;
                    }
                    continue;
                }
                continue;
            }
            if (i + 1 < n) {
                const size_t escEnd = stepEscapedChar(code, i, n);
                out.push(i, escEnd - i, CodeToken::Escape);
                i = escEnd;
                continue;
            }
            out.push(i, 1, CodeToken::Escape);
            ++i;
            continue;
        }
        if (c == '$' || c == '&' || c == '^' || c == '_' ||
            c == '=' || c == '+' || c == '-' || c == '*' || c == '/' ||
            c == '<' || c == '>' || c == '|' || c == '!' || c == '\'') {
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        if (c == '{' || c == '}' || c == '[' || c == ']' || c == '(' || c == ')') {
            out.push(i, 1, CodeToken::Function);
            ++i;
            continue;
        }
        if (isDigit(c)) {
            size_t j = i + 1;
            while (j < n && isDigit(code[j])) ++j;
            if (j + 1 < n && code[j] == '.' && isDigit(code[j + 1])) {
                ++j;
                while (j < n && isDigit(code[j])) ++j;
            }
            out.push(i, j - i, CodeToken::Number);
            i = j;
            continue;
        }
        const size_t step = utf8CharLenAt(code, i);
        out.push(i, step, CodeToken::Plain);
        i += step;
    }
}

// ----------------------------------------------------------------------------
// [SECTION:LEXER_MARKUP_AND_CSS] HTML/XML Markup and CSS Lexers
// ----------------------------------------------------------------------------

void tokenizeCss(std::string_view code, TokenBuilder& out);
void tokenizeGeneral(std::string_view code, const LangProfile& profile, TokenBuilder& out, int recursionDepth = 0);

bool asciiEqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (asciiLower(a[i]) != asciiLower(b[i])) return false;
    }
    return true;
}

size_t findClosingRawHtmlTag(std::string_view code, size_t from, std::string_view tagName) {
    const size_t n = code.size();
    for (size_t pos = from; pos < n; ++pos) {
        if (code[pos] != '<' || pos + 1 >= n || code[pos + 1] != '/') continue;
        const size_t nameStart = pos + 2;
        if (nameStart + tagName.size() > n) break;
        if (!asciiEqualsIgnoreCase(code.substr(nameStart, tagName.size()), tagName)) continue;
        size_t k = nameStart + tagName.size();
        while (k < n && (code[k] == ' ' || code[k] == '\t' || code[k] == '\r' || code[k] == '\n')) ++k;
        if (k < n && code[k] == '>') return pos;
    }
    return std::string_view::npos;
}

// Scans HTML/XML/Vue/Svelte tags, attributes, comments, CDATA, and entities; delegates non-empty
// <script> and <style> raw bodies to tokenizeGeneral("javascript") and tokenizeCss with base offsets.
void tokenizeMarkup(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    for (size_t i = 0; i < n;) {
        if (code.compare(i, 4, "<!--") == 0) {
            size_t end = code.find("-->", i + 4);
            end = (end == std::string_view::npos) ? n : end + 3;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            continue;
        }
        if (code.compare(i, 9, "<![CDATA[") == 0) {
            size_t end = code.find("]]>", i + 9);
            end = (end == std::string_view::npos) ? n : end + 3;
            out.push(i, end - i, CodeToken::String);
            i = end;
            continue;
        }
        if (code[i] == '<' && i + 1 < n &&
            (isAlpha(code[i + 1]) || code[i + 1] == '/' || code[i + 1] == '!' || code[i + 1] == '?')) {
            size_t j = i + 1;
            const bool isClosing = (code[j] == '/');
            const bool isSpecial = (code[j] == '!' || code[j] == '?');
            if (isClosing || isSpecial) ++j;
            out.push(i, j - i, CodeToken::Operator);
            const size_t tagStart = j;
            while (j < n) {
                if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                else if (code[j] == '-' || code[j] == ':') ++j;
                else break;
            }
            const std::string_view tagName = code.substr(tagStart, j - tagStart);
            if (!tagName.empty()) out.push(tagStart, tagName.size(), CodeToken::Tag);

            bool selfClosing = false;
            bool closedTag = false;
            while (j < n) {
                if (code[j] == '>') {
                    out.push(j, 1, CodeToken::Operator);
                    ++j;
                    closedTag = true;
                    break;
                }
                if ((code[j] == '/' || code[j] == '?') && j + 1 < n && code[j + 1] == '>') {
                    out.push(j, 2, CodeToken::Operator);
                    j += 2;
                    selfClosing = true;
                    closedTag = true;
                    break;
                }
                if (code[j] == '"' || code[j] == '\'') {
                    const char q = code[j];
                    size_t k = j + 1;
                    while (k < n && code[k] != q) k += utf8CharLenAt(code, k);
                    if (k < n) ++k;
                    out.push(j, k - j, CodeToken::String);
                    j = k;
                    continue;
                }
                if (const size_t slen = identStartLen(code, j); slen > 0) {
                    size_t k = j + slen;
                    while (k < n) {
                        if (const size_t clen = identContLen(code, k); clen > 0) k += clen;
                        else if (code[k] == '-' || code[k] == ':') ++k;
                        else break;
                    }
                    out.push(j, k - j, CodeToken::Attribute);
                    j = k;
                    continue;
                }
                if (code[j] == '=') {
                    out.push(j, 1, CodeToken::Operator);
                    ++j;
                    continue;
                }
                const size_t step = utf8CharLenAt(code, j);
                out.push(j, step, CodeToken::Plain);
                j += step;
            }
            if (closedTag && !isClosing && !isSpecial && !selfClosing &&
                (asciiEqualsIgnoreCase(tagName, "script") || asciiEqualsIgnoreCase(tagName, "style"))) {
                const bool isScript = asciiEqualsIgnoreCase(tagName, "script");
                const size_t rawEnd = findClosingRawHtmlTag(code, j, isScript ? "script" : "style");
                const size_t contentEnd = (rawEnd == std::string_view::npos) ? n : rawEnd;
                if (contentEnd > j) {
                    TokenBuilder sub(j);
                    const std::string_view slice = code.substr(j, contentEnd - j);
                    if (isScript) tokenizeGeneral(slice, getProfile("javascript"), sub);
                    else tokenizeCss(slice, sub);
                    for (const auto& sp : sub.take()) out.push(sp.start, sp.length, sp.token);
                }
                i = contentEnd;
                continue;
            }
            i = j;
            continue;
        }
        if (code[i] == '&') {
            size_t semi = i + 1;
            while (semi < n && semi - i < 16 && (isAlpha(code[semi]) || isDigit(code[semi]) || code[semi] == '#')) ++semi;
            if (semi < n && code[semi] == ';') {
                out.push(i, semi - i + 1, CodeToken::Constant);
                i = semi + 1;
                continue;
            }
        }
        const size_t step = utf8CharLenAt(code, i);
        out.push(i, step, CodeToken::Plain);
        i += step;
    }
}

// Lookahead distinguishing nested CSS/SCSS selectors ("foo {") from property declarations ("k: v;")
// inside a block by scanning until '{' while rejecting ';' / '}' or ':' followed by whitespace.
// Also outputs the statement boundary offset so tokenizeCss can cache the decision until ';', '{', or '}'.
bool cssSelectorPrecedesBrace(std::string_view code, size_t start, size_t& outBoundary) {
    const size_t n = code.size();
    bool sawColonSpace = false;
    for (size_t k = start; k < n; ++k) {
        const char ch = code[k];
        if (ch == '"' || ch == '\'') {
            const char q = ch;
            ++k;
            while (k < n && code[k] != q) {
                if (code[k] == '\\' && k + 1 < n) k = stepEscapedChar(code, k, n);
                else k += utf8CharLenAt(code, k);
            }
            continue;
        }
        if (ch == '/' && k + 1 < n && code[k + 1] == '*') {
            size_t end = code.find("*/", k + 2);
            if (end == std::string_view::npos) {
                outBoundary = n;
                return false;
            }
            k = end + 1;
            continue;
        }
        if (ch == '/' && k + 1 < n && code[k + 1] == '/') {
            size_t eol = code.find('\n', k + 2);
            if (eol == std::string_view::npos) {
                outBoundary = n;
                return false;
            }
            k = eol;
            continue;
        }
        if (ch == ';' || ch == '}') {
            outBoundary = k;
            return false;
        }
        if (ch == '{') {
            outBoundary = k;
            return !sawColonSpace;
        }
        if (ch == ':' && k + 1 < n && (code[k + 1] == ' ' || code[k + 1] == '\t')) {
            sawColonSpace = true;
        }
    }
    outBoundary = n;
    return false;
}

// CSS/SCSS/LESS lexer tracking block braces, parens, and url(...) nesting (urlParenDepth prevents
// "http://" inside url(...) from being treated as a // line comment).
void tokenizeCss(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    int braceDepth = 0;
    int parenDepth = 0;
    int urlParenDepth = 0;
    bool hasCachedSelector = false;
    bool cachedSelectorVal = false;
    size_t cachedSelectorEnd = 0;
    for (size_t i = 0; i < n;) {
        const char c = code[i];
        if (c == '/' && i + 1 < n && code[i + 1] == '*') {
            size_t end = code.find("*/", i + 2);
            end = (end == std::string_view::npos) ? n : end + 2;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            continue;
        }
        if (c == '/' && i + 1 < n && code[i + 1] == '/' &&
            urlParenDepth == 0 && !(i > 0 && code[i - 1] == ':')) {
            size_t end = code.find('\n', i + 2);
            if (end == std::string_view::npos) end = n;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            continue;
        }
        if (c == '"' || c == '\'') {
            const char q = c;
            size_t j = i + 1;
            while (j < n && code[j] != q) {
                if (code[j] == '\\' && j + 1 < n) j = stepEscapedChar(code, j, n);
                else j += utf8CharLenAt(code, j);
            }
            if (j < n) ++j;
            emitStringWithEscapes(out, code, i, j, true, false, false);
            i = j;
            continue;
        }
        if (c == '(') {
            ++parenDepth;
            if (urlParenDepth > 0) ++urlParenDepth;
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        if (c == ')') {
            if (parenDepth > 0) --parenDepth;
            if (urlParenDepth > 0) --urlParenDepth;
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        if (c == '{') {
            ++braceDepth;
            hasCachedSelector = false;
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        if (c == '}') {
            if (braceDepth > 0) --braceDepth;
            hasCachedSelector = false;
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        if (c == '@') {
            size_t j = i + 1;
            while (j < n) {
                if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                else if (code[j] == '-') ++j;
                else break;
            }
            out.push(i, j - i, CodeToken::Control);
            i = j;
            continue;
        }
        if (c == '!') {
            size_t j = i + 1;
            while (j < n && isAlpha(code[j])) ++j;
            out.push(i, j - i, CodeToken::Keyword);
            i = j;
            continue;
        }
        bool isSelectorHere = false;
        if (parenDepth == 0) {
            if (braceDepth == 0) {
                isSelectorHere = true;
            } else {
                if (!hasCachedSelector || i >= cachedSelectorEnd) {
                    cachedSelectorVal = cssSelectorPrecedesBrace(code, i, cachedSelectorEnd);
                    hasCachedSelector = true;
                }
                isSelectorHere = cachedSelectorVal;
            }
        }
        if (c == '#' && i + 1 < n && isHexDigit(code[i + 1]) && braceDepth > 0 && !isSelectorHere) {
            size_t j = i + 1;
            while (j < n && isHexDigit(code[j])) ++j;
            out.push(i, j - i, CodeToken::Constant);
            i = j;
            continue;
        }
        if (isDigit(c) || (c == '.' && i + 1 < n && isDigit(code[i + 1]))) {
            size_t j = scanNumber(code, i, true);
            out.push(i, j - i, CodeToken::Number);
            i = j;
            continue;
        }
        if ((c == '.' || c == '#' || c == ':') && isSelectorHere && i + 1 < n) {
            const size_t nextLen = identStartLen(code, i + 1);
            if (nextLen > 0 || code[i + 1] == '-' || code[i + 1] == ':') {
                size_t j = i + 1;
                while (j < n) {
                    if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                    else if (code[j] == '-' || code[j] == ':') ++j;
                    else break;
                }
                out.push(i, j - i, c == ':' ? CodeToken::Function : CodeToken::Tag);
                i = j;
                continue;
            }
        }
        if (c == '-' && i + 1 < n && code[i + 1] == '-') {
            size_t j = i + 2;
            while (j < n) {
                if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                else if (code[j] == '-') ++j;
                else break;
            }
            out.push(i, j - i, CodeToken::Variable);
            i = j;
            continue;
        }
        const size_t idLen = identStartLen(code, i);
        if (idLen > 0 || (c == '-' && i + 1 < n && isAlpha(code[i + 1]))) {
            size_t j = i + (idLen > 0 ? idLen : 2);
            while (j < n) {
                if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                else if (code[j] == '-') ++j;
                else break;
            }
            size_t k = j;
            while (k < n && (code[k] == ' ' || code[k] == '\t')) ++k;
            const std::string_view word = code.substr(i, j - i);
            if (k < n && code[k] == '(') {
                out.push(i, j - i, CodeToken::Function);
                if (asciiEqualsIgnoreCase(word, "url")) {
                    out.push(j, k - j, CodeToken::Plain);
                    out.push(k, 1, CodeToken::Operator);
                    ++parenDepth;
                    urlParenDepth = 1;
                    i = k + 1;
                    continue;
                }
            } else if (isSelectorHere && parenDepth == 0) {
                out.push(i, j - i, CodeToken::Tag);
            } else if (braceDepth > 0 && k < n && code[k] == ':') {
                out.push(i, j - i, CodeToken::Attribute);
            } else {
                out.push(i, j - i, CodeToken::String);
            }
            i = j;
            continue;
        }
        if (std::strchr(":;,>+~*=", c)) {
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        const size_t step = utf8CharLenAt(code, i);
        out.push(i, step, CodeToken::Plain);
        i += step;
    }
}

// ----------------------------------------------------------------------------
// [SECTION:LEXER_YAML_TOML_INI] YAML, TOML, and INI Config Lexer
// ----------------------------------------------------------------------------

// Returns true if the rest of a YAML line starts a literal/folded block scalar ('|' or '>').
bool yamlRemainderIsBlockScalar(std::string_view code, size_t from, size_t lineEnd) {
    size_t p = from;
    while (p < lineEnd && (code[p] == ' ' || code[p] == '\t')) ++p;
    if (p >= lineEnd || (code[p] != '|' && code[p] != '>')) return false;
    ++p;
    while (p < lineEnd && (code[p] == '-' || code[p] == '+' || isDigit(code[p]))) ++p;
    while (p < lineEnd && (code[p] == ' ' || code[p] == '\t' || code[p] == '\r')) ++p;
    return p == lineEnd || code[p] == '#';
}

// Line-aware config lexer for YAML (block scalars, flow-mapping keys, ---/... markers),
// TOML (table headers and multi-line triple-quoted strings), and INI ([section] and ';' comments).
void tokenizeYamlTomlIni(std::string_view code, const LangProfile& profile, TokenBuilder& out) {
    const size_t n = code.size();
    bool inYamlBlockScalar = false;
    size_t yamlBlockParentIndent = 0;
    bool yamlBlockFromRoot = false;
    int yamlFlowBraceDepth = 0;
    char tomlMultilineQ = 0;

    for (size_t lineStart = 0; lineStart < n;) {
        size_t lineEnd = code.find('\n', lineStart);
        const bool hasNl = (lineEnd != std::string_view::npos);
        if (!hasNl) lineEnd = n;

        size_t i = lineStart;
        size_t lineIndent = 0;

        if (tomlMultilineQ != 0) {
            const char q = tomlMultilineQ;
            const char q3[3] = {q, q, q};
            size_t j = lineStart;
            bool closed = false;
            while (j < lineEnd) {
                if (q == '"' && code[j] == '\\' && j + 1 < lineEnd) {
                    j = stepEscapedChar(code, j, lineEnd);
                    continue;
                }
                if (j + 3 <= lineEnd && code.compare(j, 3, std::string_view(q3, 3)) == 0) {
                    j += 3;
                    closed = true;
                    break;
                }
                j += utf8CharLenAt(code, j);
            }
            emitStringWithEscapes(out, code, lineStart, j, q == '"', false, false);
            i = j;
            if (closed) tomlMultilineQ = 0;
            if (!closed) {
                if (hasNl) {
                    out.push(lineEnd, 1, CodeToken::Plain);
                    lineStart = lineEnd + 1;
                    continue;
                }
                break;
            }
        } else {
            while (i < lineEnd && (code[i] == ' ' || code[i] == '\t')) {
                out.push(i, 1, CodeToken::Plain);
                lineIndent += (code[i] == '\t') ? 2 : 1;
                ++i;
            }
        }

        if (tomlMultilineQ == 0 && profile.isYaml && inYamlBlockScalar) {
            size_t trimmedEnd = lineEnd;
            while (trimmedEnd > i && code[trimmedEnd - 1] == '\r') --trimmedEnd;
            const bool isBlank = (i == trimmedEnd);
            const bool deeper = yamlBlockFromRoot ? (lineIndent > 0) : (lineIndent > yamlBlockParentIndent);
            if (isBlank || deeper) {
                if (lineEnd > i) out.push(i, lineEnd - i, CodeToken::String);
                if (hasNl) {
                    out.push(lineEnd, 1, CodeToken::Plain);
                    lineStart = lineEnd + 1;
                    continue;
                }
                break;
            }
            inYamlBlockScalar = false;
        }

        if (i < lineEnd && tomlMultilineQ == 0) {
            if ((profile.hashLineComment && code[i] == '#') || (profile.semiLineComment && code[i] == ';')) {
                out.push(i, lineEnd - i, CodeToken::Comment);
                i = lineEnd;
            } else if ((profile.isIni || profile.isToml) && code[i] == '[') {
                size_t close = code.find(']', i + 1);
                if (close != std::string_view::npos && close < lineEnd) {
                    if (close + 1 < lineEnd && code[close + 1] == ']') ++close;
                    out.push(i, close - i + 1, CodeToken::Tag);
                    i = close + 1;
                }
            } else if (profile.isYaml &&
                       (code.compare(i, 3, "---") == 0 || code.compare(i, 3, "...") == 0) &&
                       (i + 3 == lineEnd || code[i + 3] == ' ' || code[i + 3] == '\r')) {
                out.push(i, 3, CodeToken::Control);
                i += 3;
            } else if (yamlFlowBraceDepth == 0) {
                const size_t keyAnchorIndent = lineIndent;
                bool hadDash = false;
                if (profile.isYaml && code[i] == '-' && (i + 1 == lineEnd || code[i + 1] == ' ')) {
                    hadDash = true;
                    out.push(i, 1, CodeToken::Operator);
                    ++i;
                    while (i < lineEnd && code[i] == ' ') {
                        out.push(i, 1, CodeToken::Plain);
                        ++i;
                    }
                    if (yamlRemainderIsBlockScalar(code, i, lineEnd)) {
                        inYamlBlockScalar = true;
                        yamlBlockParentIndent = keyAnchorIndent;
                        yamlBlockFromRoot = (keyAnchorIndent == 0 && !hadDash);
                    }
                }
                const char sep = profile.isYaml ? ':' : '=';
                size_t sepPos = std::string_view::npos;
                bool inQ = false;
                char qCh = 0;
                for (size_t k = i; k < lineEnd; ++k) {
                    if (inQ) {
                        if (code[k] == '\\' && qCh == '"' && k + 1 < lineEnd) {
                            k = stepEscapedChar(code, k, lineEnd) - 1;
                            continue;
                        }
                        if (code[k] == qCh) inQ = false;
                        continue;
                    }
                    if (code[k] == '"' || code[k] == '\'') { inQ = true; qCh = code[k]; continue; }
                    if (profile.isYaml && (code[k] == '{' || code[k] == '[')) break;
                    if (code[k] == '#' && (k == i || code[k - 1] == ' ')) break;
                    if (code[k] == sep && (!profile.isYaml || k + 1 == lineEnd || code[k + 1] == ' ' || code[k + 1] == '\r')) {
                        sepPos = k;
                        break;
                    }
                }
                if (sepPos != std::string_view::npos && sepPos > i) {
                    out.push(i, sepPos - i, CodeToken::Attribute);
                    out.push(sepPos, 1, CodeToken::Operator);
                    i = sepPos + 1;
                    if (profile.isYaml && yamlRemainderIsBlockScalar(code, i, lineEnd)) {
                        inYamlBlockScalar = true;
                        yamlBlockParentIndent = keyAnchorIndent;
                        yamlBlockFromRoot = (keyAnchorIndent == 0 && !hadDash);
                    }
                }
            }
        }

        while (i < lineEnd) {
            const char c = code[i];
            if ((profile.hashLineComment && c == '#' && (i == lineStart || code[i - 1] == ' ' || code[i - 1] == '\t')) ||
                (profile.semiLineComment && c == ';')) {
                out.push(i, lineEnd - i, CodeToken::Comment);
                i = lineEnd;
                break;
            }
            if (profile.isToml && (c == '"' || c == '\'') && i + 2 < lineEnd &&
                code[i + 1] == c && code[i + 2] == c) {
                const char q = c;
                const char q3[3] = {q, q, q};
                size_t j = i + 3;
                bool closed = false;
                while (j < lineEnd) {
                    if (q == '"' && code[j] == '\\' && j + 1 < lineEnd) {
                        j = stepEscapedChar(code, j, lineEnd);
                        continue;
                    }
                    if (j + 3 <= lineEnd && code.compare(j, 3, std::string_view(q3, 3)) == 0) {
                        j += 3;
                        closed = true;
                        break;
                    }
                    j += utf8CharLenAt(code, j);
                }
                emitStringWithEscapes(out, code, i, j, q == '"', false, false);
                i = j;
                if (!closed) {
                    tomlMultilineQ = q;
                    break;
                }
                continue;
            }
            if (c == '"' || c == '\'') {
                const char q = c;
                size_t j = i + 1;
                while (j < lineEnd && code[j] != q) {
                    if (code[j] == '\\' && q == '"' && j + 1 < lineEnd) j = stepEscapedChar(code, j, lineEnd);
                    else j += utf8CharLenAt(code, j);
                }
                if (j < lineEnd) ++j;
                bool isFlowKey = false;
                if (profile.isYaml && yamlFlowBraceDepth > 0) {
                    size_t k = j;
                    while (k < lineEnd && (code[k] == ' ' || code[k] == '\t')) ++k;
                    if (k < lineEnd && code[k] == ':') isFlowKey = true;
                }
                if (isFlowKey) out.push(i, j - i, CodeToken::Attribute);
                else emitStringWithEscapes(out, code, i, j, q == '"', false, false);
                i = j;
                continue;
            }
            if (isDigit(c) || ((c == '-' || c == '+') && i + 1 < lineEnd && isDigit(code[i + 1]))) {
                size_t j = (c == '-' || c == '+') ? scanNumber(code, i + 1, false) : scanNumber(code, i, false);
                if (j > lineEnd) j = lineEnd;
                out.push(i, j - i, CodeToken::Number);
                i = j;
                continue;
            }
            if (const size_t slen = identStartLen(code, i); slen > 0) {
                size_t j = i + slen;
                while (j < lineEnd) {
                    if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                    else if (code[j] == '-' || code[j] == '.') ++j;
                    else break;
                }
                bool isFlowKey = false;
                if (profile.isYaml && yamlFlowBraceDepth > 0) {
                    size_t k = j;
                    while (k < lineEnd && (code[k] == ' ' || code[k] == '\t')) ++k;
                    if (k < lineEnd && code[k] == ':') isFlowKey = true;
                }
                const std::string_view w = code.substr(i, j - i);
                if (isFlowKey) {
                    out.push(i, j - i, CodeToken::Attribute);
                } else if (lookupWord(profile.constants, w, false)) {
                    out.push(i, j - i, CodeToken::Constant);
                } else {
                    out.push(i, j - i, CodeToken::String);
                }
                i = j;
                continue;
            }
            if (profile.isYaml && c == '{') {
                ++yamlFlowBraceDepth;
                out.push(i, 1, CodeToken::Operator);
                ++i;
                continue;
            }
            if (profile.isYaml && c == '}') {
                if (yamlFlowBraceDepth > 0) --yamlFlowBraceDepth;
                out.push(i, 1, CodeToken::Operator);
                ++i;
                continue;
            }
            if (std::strchr("[]{},:=", c)) {
                out.push(i, 1, CodeToken::Operator);
                ++i;
                continue;
            }
            const size_t step = utf8CharLenAt(code, i);
            out.push(i, step, CodeToken::Plain);
            i += step;
        }

        if (hasNl) {
            out.push(lineEnd, 1, CodeToken::Plain);
            lineStart = lineEnd + 1;
        } else {
            break;
        }
    }
}

// ----------------------------------------------------------------------------
// [SECTION:LEXER_GENERAL] General C-Like, Script, JSX, and Shell Lexer
// ----------------------------------------------------------------------------

bool isValidCppRawDelimChar(char ch) {
    return ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '\v' && ch != '\f' &&
           ch != '(' && ch != ')' && ch != '\\' && ch != '"';
}

size_t scanPythonFStringBody(std::string_view code, size_t bodyStart, char q, bool isTriple, bool isFmt) {
    const size_t n = code.size();
    size_t j = bodyStart;
    bool braceExhausted = false;
    while (j < n) {
        if (!isTriple && code[j] == '\n') break;
        if (code[j] == '\\' && j + 1 < n) {
            if (!isTriple && code[j + 1] == '\n') break;
            j = stepEscapedChar(code, j, n);
            continue;
        }
        if (isFmt && !braceExhausted && code[j] == '{') {
            if (j + 1 < n && code[j + 1] == '{') {
                j += 2;
                continue;
            }
            bool sawClose = false;
            const size_t closePos = findMatchingInterpBrace(code, j, n, false, false, 0, &sawClose);
            if (closePos != std::string_view::npos) {
                j = closePos + 1;
                continue;
            }
            if (!sawClose) braceExhausted = true;
        }
        if (isTriple) {
            if (j + 2 < n && code[j] == q && code[j + 1] == q && code[j + 2] == q) {
                return j + 3;
            }
        } else {
            if (code[j] == q) {
                return j + 1;
            }
        }
        j += utf8CharLenAt(code, j);
    }
    return j;
}

size_t scanJsTemplateLiteral(std::string_view code, size_t openPos, size_t limit) {
    size_t j = openPos + 1;
    bool interpExhausted = false;
    while (j < limit) {
        if (code[j] == '\\' && j + 1 < limit) {
            j = stepEscapedChar(code, j, limit);
            continue;
        }
        if (!interpExhausted && code[j] == '$' && j + 1 < limit && code[j + 1] == '{') {
            bool sawClose = false;
            const size_t closePos = findMatchingInterpBrace(code, j + 1, limit, true, true, 0, &sawClose);
            if (closePos != std::string_view::npos) {
                j = closePos + 1;
                continue;
            }
            if (!sawClose) interpExhausted = true;
        }
        if (code[j] == '`') return j + 1;
        j += utf8CharLenAt(code, j);
    }
    return limit;
}

// Speculatively validates a complete JSX/TSX opening tag (<Tag<T> attr="v" {expr} />) before
// emitting tag tokens, preventing comparison operators like "a < b" from being misparsed as JSX.
bool matchJsxOpenTag(std::string_view code, size_t ltPos, size_t& outTagStart, size_t& outTagEnd,
                     size_t& outGenericEnd, size_t& outCloseGtPos, bool& outSelfClose) {
    const size_t n = code.size();
    if (ltPos + 1 >= n || !isAlpha(code[ltPos + 1])) return false;
    size_t p = ltPos + 1;
    outTagStart = p;
    while (p < n) {
        if (const size_t clen = identContLen(code, p); clen > 0) p += clen;
        else if (code[p] == '-' || code[p] == '.') ++p;
        else break;
    }
    outTagEnd = p;
    outGenericEnd = p;
    if (p < n && code[p] == '<') {
        int depth = 1;
        size_t g = p + 1;
        while (g < n && depth > 0) {
            const char ch = code[g];
            if (ch == '\n' && g - p > 120) return false;
            if (ch == ';') return false;
            if (ch == '<') ++depth;
            else if (ch == '>') {
                --depth;
                if (depth == 0) {
                    outGenericEnd = g + 1;
                    p = outGenericEnd;
                    break;
                }
            }
            ++g;
        }
        if (depth != 0) return false;
    }
    if (p >= n) return false;
    const char after = code[p];
    if (after == '>') {
        outCloseGtPos = p;
        outSelfClose = false;
        return true;
    }
    if (after == '/' && p + 1 < n && code[p + 1] == '>') {
        outCloseGtPos = p;
        outSelfClose = true;
        return true;
    }
    if (after != ' ' && after != '\t' && after != '\r' && after != '\n') return false;

    size_t scan = p;
    while (scan < n) {
        const char ch = code[scan];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            ++scan;
            continue;
        }
        if (ch == '/' && scan + 1 < n && code[scan + 1] == '>') {
            outCloseGtPos = scan;
            outSelfClose = true;
            return true;
        }
        if (ch == '>') {
            outCloseGtPos = scan;
            outSelfClose = false;
            return true;
        }
        if (ch == '{') {
            const size_t closeBrace = findMatchingInterpBrace(code, scan, n, true, true);
            if (closeBrace == std::string_view::npos) return false;
            scan = closeBrace + 1;
            continue;
        }
        if (const size_t slen = identStartLen(code, scan); slen > 0) {
            scan += slen;
            while (scan < n) {
                if (const size_t clen = identContLen(code, scan); clen > 0) scan += clen;
                else if (code[scan] == '-' || code[scan] == ':') ++scan;
                else break;
            }
            while (scan < n && (code[scan] == ' ' || code[scan] == '\t' || code[scan] == '\r' || code[scan] == '\n')) ++scan;
            if (scan < n && code[scan] == '=') {
                ++scan;
                while (scan < n && (code[scan] == ' ' || code[scan] == '\t' || code[scan] == '\r' || code[scan] == '\n')) ++scan;
                if (scan >= n) return false;
                if (code[scan] == '"' || code[scan] == '\'') {
                    const char q = code[scan++];
                    while (scan < n && code[scan] != q) {
                        if (code[scan] == '\\' && scan + 1 < n) scan = stepEscapedChar(code, scan, n);
                        else scan += utf8CharLenAt(code, scan);
                    }
                    if (scan < n) ++scan;
                } else if (code[scan] == '{') {
                    const size_t closeBrace = findMatchingInterpBrace(code, scan, n, true, true);
                    if (closeBrace == std::string_view::npos) return false;
                    scan = closeBrace + 1;
                } else {
                    return false;
                }
            }
            continue;
        }
        return false;
    }
    return false;
}

bool matchLuaLongBracket(std::string_view code, size_t pos, size_t& outEnd) {
    const size_t n = code.size();
    if (pos >= n || code[pos] != '[') return false;
    size_t eqCount = 0;
    size_t p = pos + 1;
    while (p < n && code[p] == '=') { ++eqCount; ++p; }
    if (p >= n || code[p] != '[') return false;
    std::string closeSeq = "]";
    closeSeq.append(eqCount, '=');
    closeSeq.push_back(']');
    const size_t closePos = code.find(closeSeq, p + 1);
    outEnd = (closePos == std::string_view::npos) ? n : closePos + closeSeq.size();
    return true;
}

// Profile-driven lexer serving C-like, Python, JS/TS/JSX, Rust, Go, JSON, Shell, SQL, CMake/Make,
// Lua/R/GraphQL, and Generic families. Tracks expression state (regexCanFollow) and declaration
// context (prevWasTypeDecl/prevWasFuncDecl/prevWasStmtBoundary) for accurate disambiguation.
void tokenizeGeneral(std::string_view code, const LangProfile& profile, TokenBuilder& out, int recursionDepth) {
    constexpr int kMaxJsxRecursionDepth = 32;
    const size_t n = code.size();
    bool atLineStart = true;
    bool lineIndentedTab = false;
    bool prevWasStmtBoundary = true;
    bool prevWasExportOrDeclare = false;
    bool prevWasDotOrArrow = false;
    bool prevWasTypeDecl = false;
    bool prevWasFuncDecl = false;
    bool regexCanFollow = true;

    for (size_t i = 0; i < n;) {
        const char c = code[i];

        if (c == '\n') {
            out.push(i, 1, CodeToken::Plain);
            ++i;
            atLineStart = true;
            lineIndentedTab = false;
            prevWasStmtBoundary = true;
            prevWasTypeDecl = false;
            prevWasFuncDecl = false;
            if (profile.family != LangFamily::JsTs) regexCanFollow = true;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            if (atLineStart && c == '\t') lineIndentedTab = true;
            out.push(i, 1, CodeToken::Plain);
            ++i;
            continue;
        }

        if (profile.isBatch && atLineStart) {
            if (c == ':' && i + 1 < n && code[i + 1] == ':') {
                size_t eol = code.find('\n', i);
                if (eol == std::string_view::npos) eol = n;
                out.push(i, eol - i, CodeToken::Comment);
                i = eol;
                continue;
            }
            if (i + 3 <= n && asciiLower(code[i]) == 'r' && asciiLower(code[i + 1]) == 'e' &&
                asciiLower(code[i + 2]) == 'm' && (i + 3 == n || code[i + 3] == ' ' || code[i + 3] == '\t' || code[i + 3] == '\r' || code[i + 3] == '\n')) {
                size_t eol = code.find('\n', i);
                if (eol == std::string_view::npos) eol = n;
                out.push(i, eol - i, CodeToken::Comment);
                i = eol;
                continue;
            }
        }

        if (profile.blockCommentSlashStar && c == '/' && i + 1 < n && code[i + 1] == '*') {
            size_t end = code.find("*/", i + 2);
            end = (end == std::string_view::npos) ? n : end + 2;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            atLineStart = false;
            continue;
        }
        if (profile.isPowerShell && c == '<' && i + 1 < n && code[i + 1] == '#') {
            size_t end = code.find("#>", i + 2);
            end = (end == std::string_view::npos) ? n : end + 2;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            atLineStart = false;
            continue;
        }
        if (profile.isLua && c == '-' && i + 2 < n && code[i + 1] == '-' && code[i + 2] == '[') {
            size_t end = 0;
            if (matchLuaLongBracket(code, i + 2, end)) {
                out.push(i, end - i, CodeToken::Comment);
                i = end;
                atLineStart = false;
                continue;
            }
        }

        if ((profile.slashLineComment && c == '/' && i + 1 < n && code[i + 1] == '/') ||
            (profile.hashLineComment && c == '#') ||
            (profile.dashLineComment && c == '-' && i + 1 < n && code[i + 1] == '-') ||
            (profile.semiLineComment && c == ';') ||
            (profile.percentLineComment && c == '%')) {
            size_t eol = code.find('\n', i);
            if (eol == std::string_view::npos) eol = n;
            out.push(i, eol - i, CodeToken::Comment);
            i = eol;
            continue;
        }

        if (profile.isLua && c == '[') {
            size_t end = 0;
            if (matchLuaLongBracket(code, i, end)) {
                out.push(i, end - i, CodeToken::String);
                i = end;
                atLineStart = false;
                prevWasStmtBoundary = false;
                continue;
            }
        }

        if (profile.isMakefile && atLineStart && !lineIndentedTab && c != '.') {
            size_t tEnd = i;
            while (tEnd < n && (isIdentChar(code[tEnd]) || std::strchr("./-%", code[tEnd]) != nullptr)) ++tEnd;
            if (tEnd > i) {
                const std::string_view firstTok = code.substr(i, tEnd - i);
                if (!lookupWord(profile.controls, firstTok, false) &&
                    !lookupWord(profile.keywords, firstTok, false)) {
                    size_t ws = tEnd;
                    while (ws < n && (code[ws] == ' ' || code[ws] == '\t')) ++ws;
                    if (ws < n && code[ws] == ':' && (ws + 1 >= n || code[ws + 1] != '=')) {
                        out.push(i, tEnd - i, CodeToken::Function);
                        if (ws > tEnd) out.push(tEnd, ws - tEnd, CodeToken::Plain);
                        out.push(ws, 1, CodeToken::Operator);
                        i = ws + 1;
                        atLineStart = false;
                        prevWasStmtBoundary = false;
                        continue;
                    }
                }
            }
        } else if (profile.isMakefile && atLineStart && !lineIndentedTab && c == '.') {
            size_t tEnd = i + 1;
            while (tEnd < n && (isIdentChar(code[tEnd]) || std::strchr("._-", code[tEnd]) != nullptr)) ++tEnd;
            size_t ws = tEnd;
            while (ws < n && (code[ws] == ' ' || code[ws] == '\t')) ++ws;
            if (ws < n && code[ws] == ':' && (ws + 1 >= n || code[ws + 1] != '=')) {
                out.push(i, tEnd - i, CodeToken::Preprocessor);
                if (ws > tEnd) out.push(tEnd, ws - tEnd, CodeToken::Plain);
                out.push(ws, 1, CodeToken::Operator);
                i = ws + 1;
                atLineStart = false;
                prevWasStmtBoundary = false;
                continue;
            }
        }

        if (profile.family == LangFamily::Rust && c == '#' && i + 1 < n &&
            (code[i + 1] == '[' || (code[i + 1] == '!' && i + 2 < n && code[i + 2] == '['))) {
            size_t j = i + (code[i + 1] == '!' ? 3 : 2);
            int depth = 1;
            while (j < n && depth > 0) {
                if (code[j] == '[') ++depth;
                else if (code[j] == ']') --depth;
                j += utf8CharLenAt(code, j);
            }
            out.push(i, j - i, CodeToken::Preprocessor);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            continue;
        }

        if (profile.preprocessorHash && c == '#' && atLineStart) {
            size_t j = i + 1;
            while (j < n && (code[j] == ' ' || code[j] == '\t')) ++j;
            const size_t dirStart = j;
            while (j < n && isIdentChar(code[j])) ++j;
            const std::string_view dir = code.substr(dirStart, j - dirStart);
            out.push(i, j - i, CodeToken::Preprocessor);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            if (dir == "include" || dir == "import") {
                while (i < n && (code[i] == ' ' || code[i] == '\t')) {
                    out.push(i, 1, CodeToken::Plain);
                    ++i;
                }
                if (i < n && code[i] == '<') {
                    size_t gt = code.find('>', i + 1);
                    size_t eol = code.find('\n', i + 1);
                    if (gt != std::string_view::npos && (eol == std::string_view::npos || gt < eol)) {
                        out.push(i, gt - i + 1, CodeToken::String);
                        i = gt + 1;
                    }
                }
            }
            continue;
        }

        if (profile.csharpStrings) {
            size_t pfxEnd = i;
            bool isDollar = false;
            bool isVerbatim = false;
            if (c == '@' && i + 1 < n && code[i + 1] == '"') {
                isVerbatim = true;
                pfxEnd = i + 1;
            } else if (c == '$' && i + 1 < n && code[i + 1] == '"') {
                isDollar = true;
                pfxEnd = i + 1;
            } else if (code.compare(i, 2, "$@") == 0 && i + 2 < n && code[i + 2] == '"') {
                isDollar = true;
                isVerbatim = true;
                pfxEnd = i + 2;
            } else if (code.compare(i, 2, "@$") == 0 && i + 2 < n && code[i + 2] == '"') {
                isDollar = true;
                isVerbatim = true;
                pfxEnd = i + 2;
            }
            if (pfxEnd > i) {
                if (pfxEnd + 2 < n && code[pfxEnd + 1] == '"' && code[pfxEnd + 2] == '"') {
                    size_t qCount = 3;
                    while (pfxEnd + qCount < n && code[pfxEnd + qCount] == '"') ++qCount;
                    size_t j = pfxEnd + qCount;
                    while (j < n) {
                        if (code[j] == '"') {
                            size_t run = 0;
                            while (j + run < n && code[j + run] == '"') ++run;
                            j += run;
                            if (run >= qCount) break;
                            continue;
                        }
                        j += utf8CharLenAt(code, j);
                    }
                    out.push(i, pfxEnd - i, CodeToken::String);
                    emitStringWithEscapes(out, code, pfxEnd, j, false, false, isDollar);
                    i = j;
                    atLineStart = false;
                    prevWasStmtBoundary = false;
                    prevWasExportOrDeclare = false;
                    regexCanFollow = false;
                    continue;
                }
                size_t j = pfxEnd + 1;
                bool csInterpExhausted = false;
                while (j < n && (isVerbatim || code[j] != '\n')) {
                    if (!isVerbatim && code[j] == '\\' && j + 1 < n) {
                        j = stepEscapedChar(code, j, n);
                        continue;
                    }
                    if (isDollar && !csInterpExhausted && code[j] == '{') {
                        if (j + 1 < n && code[j + 1] == '{') {
                            j += 2;
                            continue;
                        }
                        const size_t limit = isVerbatim ? n : [&]() {
                            const size_t nl = code.find('\n', j + 1);
                            return (nl == std::string_view::npos) ? n : nl;
                        }();
                        bool sawClose = false;
                        const size_t closePos = findMatchingInterpBrace(code, j, limit, false, false, 0, &sawClose);
                        if (closePos != std::string_view::npos) {
                            j = closePos + 1;
                            continue;
                        }
                        if (!sawClose) csInterpExhausted = true;
                    }
                    if (code[j] == '"') {
                        if (isVerbatim && j + 1 < n && code[j + 1] == '"') {
                            j += 2;
                            continue;
                        }
                        ++j;
                        break;
                    }
                    j += utf8CharLenAt(code, j);
                }
                out.push(i, pfxEnd - i, CodeToken::String);
                emitStringWithEscapes(out, code, pfxEnd, j, !isVerbatim, false, isDollar, false, isVerbatim);
                i = j;
                atLineStart = false;
                prevWasStmtBoundary = false;
                prevWasExportOrDeclare = false;
                regexCanFollow = false;
                continue;
            }
        }

        if (profile.tripleDoubleQuoteString && c == '"' && i + 2 < n && code[i + 1] == '"' && code[i + 2] == '"') {
            size_t qCount = 3;
            while (i + qCount < n && code[i + qCount] == '"') ++qCount;
            size_t j = i + qCount;
            while (j < n) {
                if (code[j] == '\\' && qCount == 3 && j + 1 < n) {
                    j = stepEscapedChar(code, j, n);
                    continue;
                }
                if (code[j] == '"') {
                    size_t run = 0;
                    while (j + run < n && code[j + run] == '"') ++run;
                    j += run;
                    if (run >= qCount) break;
                    continue;
                }
                j += utf8CharLenAt(code, j);
            }
            emitStringWithEscapes(out, code, i, j, qCount == 3, false, false);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            prevWasExportOrDeclare = false;
            regexCanFollow = false;
            continue;
        }

        if (profile.objcAtString && c == '@' && i + 1 < n && code[i + 1] == '"') {
            size_t j = i + 2;
            while (j < n && code[j] != '\n') {
                if (code[j] == '\\' && j + 1 < n) { j = stepEscapedChar(code, j, n); continue; }
                if (code[j] == '"') { ++j; break; }
                j += utf8CharLenAt(code, j);
            }
            out.push(i, 1, CodeToken::Keyword);
            emitStringWithEscapes(out, code, i + 1, j, true, false, false);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            prevWasExportOrDeclare = false;
            regexCanFollow = false;
            continue;
        }

        if (profile.decoratorAt && c == '@') {
            if (const size_t slen = identStartLen(code, i + 1); slen > 0) {
                size_t j = i + 1 + slen;
                while (j < n) {
                    if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                    else if (code[j] == '.') ++j;
                    else break;
                }
                out.push(i, j - i, CodeToken::Preprocessor);
                i = j;
                atLineStart = false;
                prevWasStmtBoundary = false;
                continue;
            }
        }

        if (profile.cppRawString) {
            size_t rPos = std::string_view::npos;
            if (c == 'R' && i + 1 < n && code[i + 1] == '"') rPos = i;
            else if (code.compare(i, 4, "u8R\"") == 0) rPos = i + 2;
            else if ((c == 'u' || c == 'U' || c == 'L') && i + 2 < n && code[i + 1] == 'R' && code[i + 2] == '"') rPos = i + 1;
            if (rPos != std::string_view::npos) {
                const size_t delimStart = rPos + 2;
                size_t lparen = delimStart;
                bool validDelim = true;
                while (lparen < n && lparen - delimStart <= 16 && code[lparen] != '(') {
                    if (!isValidCppRawDelimChar(code[lparen])) {
                        validDelim = false;
                        break;
                    }
                    ++lparen;
                }
                if (validDelim && lparen < n && code[lparen] == '(' && lparen - delimStart <= 16) {
                    std::string closeSeq = ")";
                    closeSeq.append(code.substr(delimStart, lparen - delimStart));
                    closeSeq.push_back('"');
                    size_t closePos = code.find(closeSeq, lparen + 1);
                    size_t end = (closePos == std::string_view::npos) ? n : closePos + closeSeq.size();
                    out.push(i, end - i, CodeToken::String);
                    i = end;
                    atLineStart = false;
                    prevWasStmtBoundary = false;
                    prevWasExportOrDeclare = false;
                    regexCanFollow = false;
                    continue;
                }
            }

            size_t quotePos = std::string_view::npos;
            if (code.compare(i, 2, "u8") == 0 && i + 2 < n && (code[i + 2] == '"' || code[i + 2] == '\'')) {
                quotePos = i + 2;
            } else if ((c == 'u' || c == 'U' || c == 'L') && i + 1 < n && (code[i + 1] == '"' || code[i + 1] == '\'')) {
                quotePos = i + 1;
            }
            if (quotePos != std::string_view::npos) {
                const char q = code[quotePos];
                size_t j = quotePos + 1;
                while (j < n && code[j] != '\n') {
                    if (code[j] == '\\' && j + 1 < n) { j = stepEscapedChar(code, j, n); continue; }
                    if (code[j] == q) { ++j; break; }
                    j += utf8CharLenAt(code, j);
                }
                out.push(i, quotePos - i, CodeToken::String);
                emitStringWithEscapes(out, code, quotePos, j, true, false, false);
                i = j;
                atLineStart = false;
                prevWasStmtBoundary = false;
                prevWasExportOrDeclare = false;
                regexCanFollow = false;
                continue;
            }
        }

        if (profile.family == LangFamily::Rust) {
            size_t pfxEnd = std::string_view::npos;
            if (c == 'r') pfxEnd = i + 1;
            else if ((c == 'b' || c == 'c') && i + 1 < n && code[i + 1] == 'r') pfxEnd = i + 2;
            if (pfxEnd != std::string_view::npos) {
                size_t hashes = 0;
                while (pfxEnd + hashes < n && code[pfxEnd + hashes] == '#') ++hashes;
                if (pfxEnd + hashes < n && code[pfxEnd + hashes] == '"') {
                    std::string closeSeq = "\"";
                    closeSeq.append(hashes, '#');
                    size_t closePos = code.find(closeSeq, pfxEnd + hashes + 1);
                    size_t end = (closePos == std::string_view::npos) ? n : closePos + closeSeq.size();
                    out.push(i, end - i, CodeToken::String);
                    i = end;
                    atLineStart = false;
                    prevWasStmtBoundary = false;
                    prevWasExportOrDeclare = false;
                    regexCanFollow = false;
                    continue;
                }
            }
            if ((c == 'b' || c == 'c') && i + 1 < n &&
                (code[i + 1] == '"' || (c == 'b' && code[i + 1] == '\''))) {
                const char q = code[i + 1];
                size_t j = i + 2;
                while (j < n && (q == '"' || code[j] != '\n')) {
                    if (code[j] == '\\' && j + 1 < n) { j = stepEscapedChar(code, j, n); continue; }
                    if (code[j] == q) { ++j; break; }
                    j += utf8CharLenAt(code, j);
                }
                emitStringWithEscapes(out, code, i, j, true, false, false);
                i = j;
                atLineStart = false;
                prevWasStmtBoundary = false;
                prevWasExportOrDeclare = false;
                regexCanFollow = false;
                continue;
            }
        }

        if (profile.family == LangFamily::Python &&
            (c == 'r' || c == 'R' || c == 'f' || c == 'F' || c == 'b' || c == 'B' || c == 'u' || c == 'U')) {
            size_t pfxEnd = i + 1;
            if (pfxEnd < n && (code[pfxEnd] == 'r' || code[pfxEnd] == 'R' || code[pfxEnd] == 'f' || code[pfxEnd] == 'F' || code[pfxEnd] == 'b' || code[pfxEnd] == 'B')) {
                ++pfxEnd;
            }
            if (pfxEnd < n && (code[pfxEnd] == '"' || code[pfxEnd] == '\'')) {
                const bool isRaw = code.substr(i, pfxEnd - i).find_first_of("rR") != std::string_view::npos;
                const bool isFmt = code.substr(i, pfxEnd - i).find_first_of("fF") != std::string_view::npos;
                const char q = code[pfxEnd];
                const bool isTriple = (pfxEnd + 2 < n && code[pfxEnd + 1] == q && code[pfxEnd + 2] == q);
                out.push(i, pfxEnd - i, CodeToken::Keyword);
                const size_t bodyStart = pfxEnd + (isTriple ? 3 : 1);
                const size_t j = scanPythonFStringBody(code, bodyStart, q, isTriple, isFmt);
                emitStringWithEscapes(out, code, pfxEnd, j, !isRaw, false, isFmt);
                i = j;
                atLineStart = false;
                prevWasStmtBoundary = false;
                prevWasExportOrDeclare = false;
                regexCanFollow = false;
                continue;
            }
        }

        if (profile.tripleQuoteString && (c == '"' || c == '\'') &&
            i + 2 < n && code[i + 1] == c && code[i + 2] == c) {
            size_t j = i + 3;
            while (j < n) {
                if (code[j] == '\\' && j + 1 < n) { j = stepEscapedChar(code, j, n); continue; }
                if (j + 2 < n && code[j] == c && code[j + 1] == c && code[j + 2] == c) {
                    j += 3;
                    break;
                }
                j += utf8CharLenAt(code, j);
            }
            emitStringWithEscapes(out, code, i, j, true, false, false);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            prevWasExportOrDeclare = false;
            regexCanFollow = false;
            continue;
        }

        if (profile.backtickString && c == '`') {
            size_t j = i + 1;
            if (profile.family == LangFamily::JsTs) {
                j = scanJsTemplateLiteral(code, i, n);
            } else {
                while (j < n && code[j] != '`') {
                    if (code[j] == '\\' && profile.family != LangFamily::Go && j + 1 < n) {
                        j = stepEscapedChar(code, j, n);
                    } else {
                        j += utf8CharLenAt(code, j);
                    }
                }
                if (j < n) ++j;
            }
            const bool interp = (profile.family == LangFamily::JsTs);
            emitStringWithEscapes(out, code, i, j, profile.family != LangFamily::Go, interp, false);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            prevWasExportOrDeclare = false;
            regexCanFollow = false;
            continue;
        }

        // Rust single-quote disambiguation: escaped char literal, single-codepoint char literal,
        // or fallback to 'lifetime annotation (highlighted as Type).
        if (c == '"' || (c == '\'' && profile.singleQuoteString)) {
            if (c == '\'' && profile.family == LangFamily::Rust) {
                if (i + 1 < n && code[i + 1] == '\\') {
                    size_t j = stepEscapedChar(code, i + 1, n);
                    size_t steps = 0;
                    bool closed = false;
                    while (j < n && code[j] != '\n' && steps < 24) {
                        if (code[j] == '\'') { ++j; closed = true; break; }
                        j += utf8CharLenAt(code, j);
                        ++steps;
                    }
                    if (closed) {
                        emitStringWithEscapes(out, code, i, j, true, false, false);
                        i = j;
                        atLineStart = false;
                        prevWasStmtBoundary = false;
                        prevWasExportOrDeclare = false;
                        regexCanFollow = false;
                        continue;
                    }
                } else if (i + 1 < n && code[i + 1] != '\'' && code[i + 1] != '\n' && code[i + 1] != '\r') {
                    const size_t cpLen = utf8CharLenAt(code, i + 1);
                    if (i + 1 + cpLen < n && code[i + 1 + cpLen] == '\'') {
                        const size_t j = i + 1 + cpLen + 1;
                        out.push(i, j - i, CodeToken::String);
                        i = j;
                        atLineStart = false;
                        prevWasStmtBoundary = false;
                        prevWasExportOrDeclare = false;
                        regexCanFollow = false;
                        continue;
                    }
                    if (isAlpha(code[i + 1]) || code[i + 1] == '_') {
                        size_t j = i + 2;
                        while (j < n && isIdentChar(code[j])) ++j;
                        out.push(i, j - i, CodeToken::Type);
                        i = j;
                        atLineStart = false;
                        prevWasStmtBoundary = false;
                        prevWasExportOrDeclare = false;
                        regexCanFollow = false;
                        continue;
                    }
                }
            }
            const char q = c;
            size_t j = i + 1;
            const bool allowMultiline = (profile.family == LangFamily::Shell || profile.family == LangFamily::Sql);
            const bool psDouble = (profile.isPowerShell && q == '"');
            const bool psSingle = (profile.isPowerShell && q == '\'');
            const bool bashSingle = (profile.family == LangFamily::Shell && !profile.isPowerShell && !profile.isBatch && q == '\'');
            const bool allowBackslash = !(profile.family == LangFamily::Sql || profile.isBatch || profile.isPowerShell || bashSingle);
            const bool allowDoubledQuote = (profile.family == LangFamily::Sql || psDouble || psSingle);

            while (j < n && (allowMultiline || code[j] != '\n')) {
                if (psDouble && code[j] == '`' && j + 1 < n) {
                    j = stepEscapedChar(code, j, n);
                    continue;
                }
                if (allowBackslash && code[j] == '\\' && j + 1 < n) {
                    if (!allowMultiline && code[j + 1] == '\n') break;
                    j = stepEscapedChar(code, j, n);
                    continue;
                }
                if (code[j] == q) {
                    if (allowDoubledQuote && j + 1 < n && code[j + 1] == q) {
                        j += 2;
                        continue;
                    }
                    ++j;
                    break;
                }
                j += utf8CharLenAt(code, j);
            }

            if (profile.family == LangFamily::Json && q == '"') {
                size_t k = j;
                while (k < n && (code[k] == ' ' || code[k] == '\t' || code[k] == '\r' || code[k] == '\n')) ++k;
                if (k < n && code[k] == ':') {
                    out.push(i, j - i, CodeToken::Attribute);
                    i = j;
                    atLineStart = false;
                    prevWasStmtBoundary = false;
                    regexCanFollow = false;
                    continue;
                }
            }

            emitStringWithEscapes(
                out,
                code,
                i,
                j,
                allowBackslash,
                (profile.family == LangFamily::Shell && !profile.isBatch && q == '"'),
                false,
                psDouble,
                allowDoubledQuote);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            prevWasExportOrDeclare = false;
            regexCanFollow = false;
            continue;
        }

        if (profile.regexSlash && regexCanFollow && c == '/' && i + 1 < n && code[i + 1] != '/' && code[i + 1] != '*') {
            size_t j = i + 1;
            bool inBracket = false;
            bool closed = false;
            while (j < n && code[j] != '\n') {
                if (code[j] == '\\' && j + 1 < n && code[j + 1] != '\n') {
                    j = stepEscapedChar(code, j, n);
                    continue;
                }
                if (code[j] == '[') inBracket = true;
                else if (code[j] == ']') inBracket = false;
                else if (code[j] == '/' && !inBracket) { closed = true; ++j; break; }
                j += utf8CharLenAt(code, j);
            }
            if (closed) {
                while (j < n && isAlpha(code[j])) ++j;
                out.push(i, j - i, CodeToken::Regex);
                i = j;
                atLineStart = false;
                prevWasStmtBoundary = false;
                prevWasExportOrDeclare = false;
                regexCanFollow = false;
                continue;
            }
        }

        if (profile.dollarVariables && c == '$') {
            if (profile.isMakefile && i + 1 < n && (code[i + 1] == '(' || code[i + 1] == '{')) {
                const char openBr = code[i + 1];
                const char closeBr = (openBr == '(') ? ')' : '}';
                int depth = 1;
                size_t p = i + 2;
                while (p < n && code[p] != '\n' && depth > 0) {
                    if (code[p] == openBr) ++depth;
                    else if (code[p] == closeBr) --depth;
                    ++p;
                }
                if (depth == 0) {
                    out.push(i, p - i, CodeToken::Variable);
                    i = p;
                    atLineStart = false;
                    prevWasStmtBoundary = false;
                    continue;
                }
            }
            if (i + 1 < n && code[i + 1] == '{') {
                size_t close = code.find('}', i + 2);
                if (close != std::string_view::npos && close - i <= 64) {
                    out.push(i, close - i + 1, CodeToken::Variable);
                    i = close + 1;
                    atLineStart = false;
                    prevWasStmtBoundary = false;
                    continue;
                }
            } else if (i + 1 < n && (identStartLen(code, i + 1) > 0 || isDigit(code[i + 1]) ||
                       std::strchr("?*@#$-!<^+%@", code[i + 1]))) {
                const size_t firstLen = std::max<size_t>(1, identStartLen(code, i + 1));
                size_t j = i + 1 + firstLen;
                if (identStartLen(code, i + 1) > 0) {
                    while (j < n) {
                        if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                        else if (profile.isPowerShell && code[j] == ':') ++j;
                        else break;
                    }
                }
                const std::string_view var = code.substr(i, j - i);
                out.push(i, j - i, lookupWord(profile.constants, var, profile.caseInsensitive)
                    ? CodeToken::Constant : CodeToken::Variable);
                i = j;
                atLineStart = false;
                prevWasStmtBoundary = false;
                continue;
            }
        }
        if (profile.isBatch && c == '%') {
            size_t close = code.find('%', i + 1);
            size_t eol = code.find('\n', i + 1);
            if (close != std::string_view::npos && (eol == std::string_view::npos || close < eol) && close > i + 1) {
                out.push(i, close - i + 1, CodeToken::Variable);
                i = close + 1;
                atLineStart = false;
                prevWasStmtBoundary = false;
                continue;
            }
        }

        if (profile.family == LangFamily::Shell && c == '-' && i + 1 < n &&
            (isAlpha(code[i + 1]) || code[i + 1] == '-') &&
            (i == 0 || code[i - 1] == ' ' || code[i - 1] == '\t')) {
            size_t j = i + 1;
            while (j < n) {
                if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                else if (code[j] == '-') ++j;
                else break;
            }
            out.push(i, j - i, CodeToken::Attribute);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            continue;
        }

        if (profile.isJsx && recursionDepth < kMaxJsxRecursionDepth && c == '<' && i + 1 < n) {
            if (code[i + 1] == '/' && i + 2 < n && isAlpha(code[i + 2])) {
                size_t tagEnd = i + 3;
                while (tagEnd < n) {
                    if (const size_t clen = identContLen(code, tagEnd); clen > 0) tagEnd += clen;
                    else if (code[tagEnd] == '-' || code[tagEnd] == '.') ++tagEnd;
                    else break;
                }
                if (tagEnd < n && (code[tagEnd] == '>' || code[tagEnd] == ' ' || code[tagEnd] == '\t')) {
                    out.push(i, 2, CodeToken::Operator);
                    const std::string_view tag = code.substr(i + 2, tagEnd - (i + 2));
                    out.push(i + 2, tag.size(), isPascalCaseType(tag) ? CodeToken::Type : CodeToken::Tag);
                    i = tagEnd;
                    atLineStart = false;
                    prevWasStmtBoundary = false;
                    prevWasExportOrDeclare = false;
                    regexCanFollow = false;
                    continue;
                }
            }
            size_t tagStart = 0, tagEnd = 0, genEnd = 0, closeGt = 0;
            bool selfClose = false;
            if (matchJsxOpenTag(code, i, tagStart, tagEnd, genEnd, closeGt, selfClose)) {
                out.push(i, 1, CodeToken::Operator);
                const std::string_view tag = code.substr(tagStart, tagEnd - tagStart);
                out.push(tagStart, tag.size(), isPascalCaseType(tag) ? CodeToken::Type : CodeToken::Tag);
                if (genEnd > tagEnd) {
                    out.push(tagEnd, 1, CodeToken::Operator);
                    if (genEnd - 1 > tagEnd + 1) {
                        TokenBuilder sub(tagEnd + 1);
                        tokenizeGeneral(code.substr(tagEnd + 1, (genEnd - 1) - (tagEnd + 1)), profile, sub, recursionDepth + 1);
                        out.appendFrom(sub.take());
                    }
                    out.push(genEnd - 1, 1, CodeToken::Operator);
                }
                size_t p = genEnd;
                while (p < closeGt) {
                    const char ch = code[p];
                    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                        out.push(p, 1, CodeToken::Plain);
                        ++p;
                        continue;
                    }
                    if (ch == '{') {
                        const size_t closeBrace = findMatchingInterpBrace(code, p, closeGt, true, true);
                        out.push(p, 1, CodeToken::Operator);
                        if (closeBrace != std::string_view::npos) {
                            if (closeBrace > p + 1) {
                                TokenBuilder sub(p + 1);
                                tokenizeGeneral(code.substr(p + 1, closeBrace - (p + 1)), profile, sub, recursionDepth + 1);
                                out.appendFrom(sub.take());
                            }
                            out.push(closeBrace, 1, CodeToken::Operator);
                            p = closeBrace + 1;
                            continue;
                        }
                        ++p;
                        continue;
                    }
                    if (const size_t alen = identStartLen(code, p); alen > 0) {
                        size_t attrEnd = p + alen;
                        while (attrEnd < closeGt) {
                            if (const size_t clen = identContLen(code, attrEnd); clen > 0) attrEnd += clen;
                            else if (code[attrEnd] == '-' || code[attrEnd] == ':') ++attrEnd;
                            else break;
                        }
                        out.push(p, attrEnd - p, CodeToken::Attribute);
                        p = attrEnd;
                        while (p < closeGt && (code[p] == ' ' || code[p] == '\t' || code[p] == '\r' || code[p] == '\n')) {
                            out.push(p, 1, CodeToken::Plain);
                            ++p;
                        }
                        if (p < closeGt && code[p] == '=') {
                            out.push(p, 1, CodeToken::Operator);
                            ++p;
                            while (p < closeGt && (code[p] == ' ' || code[p] == '\t' || code[p] == '\r' || code[p] == '\n')) {
                                out.push(p, 1, CodeToken::Plain);
                                ++p;
                            }
                            if (p < closeGt && (code[p] == '"' || code[p] == '\'')) {
                                const char q = code[p];
                                size_t sEnd = p + 1;
                                while (sEnd < closeGt && code[sEnd] != q) {
                                    if (code[sEnd] == '\\' && sEnd + 1 < closeGt) sEnd = stepEscapedChar(code, sEnd, closeGt);
                                    else sEnd += utf8CharLenAt(code, sEnd);
                                }
                                if (sEnd < closeGt) ++sEnd;
                                emitStringWithEscapes(out, code, p, sEnd, true, false, false);
                                p = sEnd;
                            }
                        }
                        continue;
                    }
                    const size_t step = utf8CharLenAt(code, p);
                    out.push(p, step, CodeToken::Plain);
                    p += step;
                }
                const size_t closeLen = selfClose ? 2 : 1;
                out.push(closeGt, closeLen, CodeToken::Operator);
                i = closeGt + closeLen;
                atLineStart = false;
                prevWasStmtBoundary = false;
                prevWasExportOrDeclare = false;
                regexCanFollow = false;
                continue;
            }
        }

        if (isDigit(c) || (c == '.' && i + 1 < n && isDigit(code[i + 1]))) {
            size_t j = scanNumber(code, i, false);
            out.push(i, j - i, CodeToken::Number);
            i = j;
            atLineStart = false;
            prevWasStmtBoundary = false;
            prevWasExportOrDeclare = false;
            prevWasDotOrArrow = false;
            prevWasTypeDecl = false;
            prevWasFuncDecl = false;
            regexCanFollow = false;
            continue;
        }

        if (const size_t idStartLen = identStartLen(code, i); idStartLen > 0) {
            size_t j = i + idStartLen;
            while (j < n) {
                if (const size_t clen = identContLen(code, j); clen > 0) j += clen;
                else if (profile.isPowerShell && code[j] == '-') ++j;
                else break;
            }
            const std::string_view word = code.substr(i, j - i);

            size_t k = j;
            while (k < n && (code[k] == ' ' || code[k] == '\t')) ++k;
            const bool followedByParen = (k < n && code[k] == '(');
            const bool followedByScope = (j + 1 < n && code[j] == ':' && code[j + 1] == ':');
            const bool isRustMacro = (profile.family == LangFamily::Rust && j < n && code[j] == '!');

            CodeToken tok = CodeToken::Plain;
            if (isRustMacro) {
                tok = CodeToken::Function;
                ++j;
            } else if (lookupWord(profile.controls, word, profile.caseInsensitive)) {
                tok = CodeToken::Control;
            } else if (lookupWord(profile.keywords, word, profile.caseInsensitive)) {
                tok = CodeToken::Keyword;
            } else if (lookupWord(profile.constants, word, profile.caseInsensitive)) {
                tok = CodeToken::Constant;
            } else if (lookupWord(profile.types, word, profile.caseInsensitive)) {
                tok = CodeToken::Type;
            } else if (prevWasTypeDecl) {
                tok = CodeToken::Type;
            } else if (prevWasFuncDecl || followedByParen) {
                tok = CodeToken::Function;
            } else if (followedByScope || isPascalCaseType(word) || endsWith(word, "_t")) {
                tok = CodeToken::Type;
            } else if (isAllCapsConstant(word)) {
                tok = CodeToken::Constant;
            } else if (prevWasDotOrArrow) {
                tok = CodeToken::Variable;
            } else if (profile.isPowerShell && word.find('-') != std::string_view::npos) {
                tok = CodeToken::Function;
            } else {
                tok = CodeToken::Variable;
            }

            out.push(i, j - i, tok);
            // Scope TypeScript's contextual "type" keyword to statement/export boundaries so
            // property or variable identifiers named "type" do not trigger Type styling on the next word.
            const bool allowJsTsTypeKeyword =
                (profile.family != LangFamily::JsTs) || prevWasStmtBoundary || prevWasExportOrDeclare;
            prevWasDotOrArrow = false;
            prevWasTypeDecl = (word == "class" || word == "struct" || word == "enum" || word == "interface" ||
                               word == "trait" || word == "namespace" || word == "typename" ||
                               (word == "type" && allowJsTsTypeKeyword));
            prevWasFuncDecl = (word == "def" || word == "fn" || word == "func" || word == "function");
            prevWasExportOrDeclare = (word == "export" || word == "declare");
            prevWasStmtBoundary = false;
            regexCanFollow = (tok == CodeToken::Control || tok == CodeToken::Keyword) &&
                             word != "this" && word != "super" && word != "void";
            i = j;
            atLineStart = false;
            continue;
        }

        atLineStart = false;
        prevWasExportOrDeclare = false;
        if (c == '.' || (c == '-' && i + 1 < n && code[i + 1] == '>')) {
            const size_t len = (c == '-') ? 2 : 1;
            out.push(i, len, CodeToken::Operator);
            i += len;
            prevWasDotOrArrow = true;
            prevWasTypeDecl = false;
            prevWasFuncDecl = false;
            prevWasStmtBoundary = false;
            regexCanFollow = false;
            continue;
        }
        if ((c == '+' || c == '-') && i + 1 < n && code[i + 1] == c) {
            out.push(i, 2, CodeToken::Operator);
            i += 2;
            prevWasDotOrArrow = false;
            prevWasTypeDecl = false;
            prevWasFuncDecl = false;
            prevWasStmtBoundary = false;
            regexCanFollow = false;
            continue;
        }
        if (c == ':' && i + 1 < n && code[i + 1] == ':') {
            out.push(i, 2, CodeToken::Operator);
            i += 2;
            prevWasDotOrArrow = false;
            prevWasStmtBoundary = false;
            regexCanFollow = false;
            continue;
        }
        if (std::strchr("+-*/%=<>!&|^~?:;,()[]{}", c)) {
            out.push(i, 1, CodeToken::Operator);
            regexCanFollow = (std::strchr("([{=,:;!&|?+-*~^<>%", c) != nullptr);
            prevWasDotOrArrow = false;
            prevWasStmtBoundary = (c == ';' || c == '{' || c == '}');
            if (c != '<' && c != ',') {
                prevWasTypeDecl = false;
                prevWasFuncDecl = false;
            }
            ++i;
            continue;
        }

        const size_t step = utf8CharLenAt(code, i);
        out.push(i, step, CodeToken::Plain);
        prevWasDotOrArrow = false;
        prevWasStmtBoundary = false;
        regexCanFollow = false;
        i += step;
    }
}

// ----------------------------------------------------------------------------
// [SECTION:LEXER_MARKDOWN_AND_DIAGRAM] Markdown Snippet and Diagram/Mindmap Lexers
// ----------------------------------------------------------------------------

// Lightweight highlighter for nested ```markdown fenced snippets (avoids recursing into markdown.cpp).
void tokenizeMarkdownSnippet(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    for (size_t pos = 0; pos < n;) {
        size_t nl = code.find('\n', pos);
        const size_t lineEnd = (nl == std::string_view::npos) ? n : nl;
        const size_t nextPos = (nl == std::string_view::npos) ? n : (nl + 1);

        size_t i = pos;
        while (i < lineEnd && (code[i] == ' ' || code[i] == '\t')) {
            out.push(i, 1, CodeToken::Plain);
            ++i;
        }
        if (i < lineEnd) {
            if (code[i] == '#') {
                out.push(i, lineEnd - i, CodeToken::Keyword);
                i = lineEnd;
            } else if (code.compare(i, 3, "```") == 0 || code.compare(i, 3, "~~~") == 0) {
                out.push(i, lineEnd - i, CodeToken::Control);
                i = lineEnd;
            } else {
                while (i < lineEnd && code[i] == '>') {
                    out.push(i, 1, CodeToken::Operator);
                    ++i;
                    if (i < lineEnd && code[i] == ' ') {
                        out.push(i, 1, CodeToken::Plain);
                        ++i;
                    }
                }
                if (i + 1 < lineEnd && (code[i] == '-' || code[i] == '*' || code[i] == '+') &&
                    (code[i + 1] == ' ' || code[i + 1] == '\t')) {
                    out.push(i, 1, CodeToken::Operator);
                    ++i;
                }
                while (i < lineEnd) {
                    if (code[i] == '`') {
                        size_t j = code.find('`', i + 1);
                        if (j != std::string_view::npos && j < lineEnd) {
                            out.push(i, j - i + 1, CodeToken::String);
                            i = j + 1;
                            continue;
                        }
                    }
                    if (code[i] == '[' && i + 1 < lineEnd) {
                        size_t closeBr = code.find(']', i + 1);
                        if (closeBr != std::string_view::npos && closeBr + 1 < lineEnd && code[closeBr + 1] == '(') {
                            size_t closePar = code.find(')', closeBr + 2);
                            if (closePar != std::string_view::npos && closePar < lineEnd) {
                                out.push(i, 1, CodeToken::Operator);
                                out.push(i + 1, closeBr - (i + 1), CodeToken::Variable);
                                out.push(closeBr, 2, CodeToken::Operator);
                                out.push(closeBr + 2, closePar - (closeBr + 2), CodeToken::String);
                                out.push(closePar, 1, CodeToken::Operator);
                                i = closePar + 1;
                                continue;
                            }
                        }
                    }
                    if ((code[i] == '*' || code[i] == '_') && i + 1 < lineEnd && code[i + 1] == code[i]) {
                        const char m = code[i];
                        const char mm[2] = {m, m};
                        size_t closeEm = code.find(std::string_view(mm, 2), i + 2);
                        if (closeEm != std::string_view::npos && closeEm < lineEnd) {
                            out.push(i, closeEm + 2 - i, CodeToken::Constant);
                            i = closeEm + 2;
                            continue;
                        }
                    }
                    const size_t step = utf8CharLenAt(code, i);
                    out.push(i, step, CodeToken::Plain);
                    i += step;
                }
            }
        }
        if (nl != std::string_view::npos) out.push(lineEnd, 1, CodeToken::Plain);
        pos = nextPos;
    }
}

bool isMindmapKeyword(std::string_view word) {
    static constexpr auto kWords = makeWordArray(
        "BT", "LR", "RL", "TB", "TD",
        "actor", "alt", "class", "classDef", "classDiagram", "click", "direction",
        "else", "end", "erDiagram", "flowchart", "gantt", "gitGraph", "graph",
        "journey", "linkStyle", "loop", "mindmap", "note", "opt", "participant",
        "pie", "rect", "section", "sequenceDiagram", "stateDiagram", "style", "subgraph", "title");
    static_assert(isStrictlySorted(kWords));
    return WordList(kWords).contains(word);
}

// Highlights Mermaid, flowchart, mindmap, and markmap fences (comments, list bullets, tasks,
// directed arrows, edge |labels|, diagram keywords, and node shape delimiters).
void tokenizeMindmap(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    for (size_t pos = 0; pos < n;) {
        size_t nl = code.find('\n', pos);
        const size_t lineEnd = (nl == std::string_view::npos) ? n : nl;
        const size_t nextPos = (nl == std::string_view::npos) ? n : (nl + 1);

        size_t i = pos;
        while (i < lineEnd && (code[i] == ' ' || code[i] == '\t')) {
            out.push(i, 1, CodeToken::Plain);
            ++i;
        }
        if (i < lineEnd) {
            if (i + 1 < lineEnd && code[i] == '%' && code[i + 1] == '%') {
                out.push(i, lineEnd - i, CodeToken::Comment);
            } else if (code[i] == '#') {
                out.push(i, lineEnd - i, CodeToken::Keyword);
            } else if (i + 1 < lineEnd && code[i] == ':' && code[i + 1] == ':') {
                out.push(i, lineEnd - i, CodeToken::Attribute);
            } else {
                size_t cur = i;
                if ((code[cur] == '-' || code[cur] == '*' || code[cur] == '+') &&
                    cur + 1 < lineEnd && (code[cur + 1] == ' ' || code[cur + 1] == '\t')) {
                    out.push(cur, 1, CodeToken::Control);
                    cur += 2;
                    if (cur + 2 < lineEnd && code[cur] == '[' &&
                        (code[cur + 1] == ' ' || code[cur + 1] == 'x' || code[cur + 1] == 'X') &&
                        code[cur + 2] == ']') {
                        out.push(cur, 3, CodeToken::Preprocessor);
                        cur += 3;
                    }
                } else if (isDigit(code[cur])) {
                    size_t d = cur;
                    while (d < lineEnd && isDigit(code[d])) ++d;
                    if (d + 1 < lineEnd && (code[d] == '.' || code[d] == ')') &&
                        (code[d + 1] == ' ' || code[d + 1] == '\t')) {
                        out.push(cur, d - cur + 1, CodeToken::Control);
                        cur = d + 2;
                    }
                }

                while (cur < lineEnd) {
                    const char ch = code[cur];
                    if (ch == '%' && cur + 1 < lineEnd && code[cur + 1] == '%') {
                        out.push(cur, lineEnd - cur, CodeToken::Comment);
                        cur = lineEnd;
                        break;
                    }
                    if (ch == '"') {
                        size_t q = cur + 1;
                        while (q < lineEnd && code[q] != '"') {
                            if (code[q] == '\\' && q + 1 < lineEnd) q = stepEscapedChar(code, q, lineEnd);
                            else q += utf8CharLenAt(code, q);
                        }
                        if (q < lineEnd) ++q;
                        out.push(cur, q - cur, CodeToken::String);
                        cur = q;
                        continue;
                    }
                    if (ch == '|' && cur + 1 < lineEnd) {
                        const size_t closeP = code.find('|', cur + 1);
                        if (closeP != std::string_view::npos && closeP < lineEnd) {
                            out.push(cur, 1, CodeToken::Operator);
                            if (closeP > cur + 1) out.push(cur + 1, closeP - cur - 1, CodeToken::String);
                            out.push(closeP, 1, CodeToken::Operator);
                            cur = closeP + 1;
                            continue;
                        }
                        out.push(cur, 1, CodeToken::Operator);
                        ++cur;
                        continue;
                    }
                    if ((ch == '<' || ch == '-' || ch == '=' || ch == '.') && cur + 1 < lineEnd) {
                        size_t a = cur;
                        bool hasArrowBody = false;
                        while (a < lineEnd && (code[a] == '-' || code[a] == '=' || code[a] == '.' ||
                                               code[a] == '>' || code[a] == '<')) {
                            if (a > cur && (code[a] == '-' || code[a] == '=' || code[a] == '>')) hasArrowBody = true;
                            ++a;
                        }
                        const std::string_view tok = code.substr(cur, a - cur);
                        const bool isArrow = (a - cur >= 2) && hasArrowBody &&
                                             (tok.find("--") != std::string_view::npos ||
                                              tok.find("==") != std::string_view::npos ||
                                              tok.find("->") != std::string_view::npos ||
                                              tok.find("<-") != std::string_view::npos ||
                                              tok.find(".-") != std::string_view::npos ||
                                              tok.find("-.") != std::string_view::npos);
                        if (isArrow) {
                            out.push(cur, a - cur, CodeToken::Control);
                            cur = a;
                            continue;
                        }
                    }
                    if (isAlpha(ch) && (cur == i || code[cur - 1] == ' ' || code[cur - 1] == '\t' || code[cur - 1] == ';')) {
                        size_t wEnd = cur;
                        while (wEnd < lineEnd && isAlpha(code[wEnd])) ++wEnd;
                        const std::string_view word = code.substr(cur, wEnd - cur);
                        if (word == "stateDiagram" && wEnd + 3 <= lineEnd && code.compare(wEnd, 3, "-v2") == 0) {
                            wEnd += 3;
                            out.push(cur, wEnd - cur, CodeToken::Keyword);
                            cur = wEnd;
                            continue;
                        }
                        if ((wEnd == lineEnd || code[wEnd] == ' ' || code[wEnd] == '\t' || code[wEnd] == ';') &&
                            isMindmapKeyword(word)) {
                            out.push(cur, wEnd - cur, CodeToken::Keyword);
                            cur = wEnd;
                            continue;
                        }
                    }
                    if (ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == '{' || ch == '}') {
                        out.push(cur, 1, CodeToken::Preprocessor);
                        ++cur;
                        continue;
                    }
                    if (cur + 2 < lineEnd && code[cur] == ':' && code[cur + 1] == ':' && code[cur + 2] == ':') {
                        out.push(cur, lineEnd - cur, CodeToken::Attribute);
                        cur = lineEnd;
                        break;
                    }
                    const size_t step = utf8CharLenAt(code, cur);
                    out.push(cur, step, CodeToken::Plain);
                    cur += step;
                }
            }
        }
        if (nl != std::string_view::npos) out.push(lineEnd, 1, CodeToken::Plain);
        pos = nextPos;
    }
}

}

// ----------------------------------------------------------------------------
// [SECTION:PUBLIC_API_AND_UTF16_MAPPING] VS Code Palettes, Language Registry, Dispatch, and UTF-16 Offset Mapping
// ----------------------------------------------------------------------------

VsCodePalette vscodeCodePalette(bool dark) {
    VsCodePalette p{};
    if (dark) {
        p.bg = RGB(0x1E, 0x1E, 0x1E);
        p.headerBg = RGB(0x25, 0x25, 0x26);
        p.border = RGB(0x38, 0x38, 0x3C);
        p.headerText = RGB(0xA6, 0xAC, 0xB8);
        p.tokens[static_cast<size_t>(CodeToken::Plain)] = RGB(0xD4, 0xD4, 0xD4);
        p.tokens[static_cast<size_t>(CodeToken::Comment)] = RGB(0x6A, 0x99, 0x55);
        p.tokens[static_cast<size_t>(CodeToken::Keyword)] = RGB(0x56, 0x9C, 0xD6);
        p.tokens[static_cast<size_t>(CodeToken::Control)] = RGB(0xC5, 0x86, 0xC0);
        p.tokens[static_cast<size_t>(CodeToken::Type)] = RGB(0x4E, 0xC9, 0xB0);
        p.tokens[static_cast<size_t>(CodeToken::Function)] = RGB(0xDC, 0xDC, 0xAA);
        p.tokens[static_cast<size_t>(CodeToken::Variable)] = RGB(0x9C, 0xDC, 0xFE);
        p.tokens[static_cast<size_t>(CodeToken::String)] = RGB(0xCE, 0x91, 0x78);
        p.tokens[static_cast<size_t>(CodeToken::Escape)] = RGB(0xD7, 0xBA, 0x7D);
        p.tokens[static_cast<size_t>(CodeToken::Number)] = RGB(0xB5, 0xCE, 0xA8);
        p.tokens[static_cast<size_t>(CodeToken::Constant)] = RGB(0x4F, 0xC1, 0xFF);
        p.tokens[static_cast<size_t>(CodeToken::Preprocessor)] = RGB(0xC5, 0x86, 0xC0);
        p.tokens[static_cast<size_t>(CodeToken::Operator)] = RGB(0xD4, 0xD4, 0xD4);
        p.tokens[static_cast<size_t>(CodeToken::Tag)] = RGB(0x56, 0x9C, 0xD6);
        p.tokens[static_cast<size_t>(CodeToken::Attribute)] = RGB(0x9C, 0xDC, 0xFE);
        p.tokens[static_cast<size_t>(CodeToken::Regex)] = RGB(0xD1, 0x69, 0x69);
    } else {
        p.bg = RGB(0xF6, 0xF8, 0xFA);
        p.headerBg = RGB(0xED, 0xF1, 0xF5);
        p.border = RGB(0xD8, 0xDE, 0xE4);
        p.headerText = RGB(0x57, 0x60, 0x6A);
        p.tokens[static_cast<size_t>(CodeToken::Plain)] = RGB(0x1F, 0x1F, 0x1F);
        p.tokens[static_cast<size_t>(CodeToken::Comment)] = RGB(0x00, 0x80, 0x00);
        p.tokens[static_cast<size_t>(CodeToken::Keyword)] = RGB(0x00, 0x00, 0xFF);
        p.tokens[static_cast<size_t>(CodeToken::Control)] = RGB(0xAF, 0x00, 0xDB);
        p.tokens[static_cast<size_t>(CodeToken::Type)] = RGB(0x26, 0x7F, 0x99);
        p.tokens[static_cast<size_t>(CodeToken::Function)] = RGB(0x79, 0x5E, 0x26);
        p.tokens[static_cast<size_t>(CodeToken::Variable)] = RGB(0x00, 0x10, 0x80);
        p.tokens[static_cast<size_t>(CodeToken::String)] = RGB(0xA3, 0x15, 0x15);
        p.tokens[static_cast<size_t>(CodeToken::Escape)] = RGB(0xEE, 0x00, 0x00);
        p.tokens[static_cast<size_t>(CodeToken::Number)] = RGB(0x09, 0x86, 0x58);
        p.tokens[static_cast<size_t>(CodeToken::Constant)] = RGB(0x00, 0x70, 0xC1);
        p.tokens[static_cast<size_t>(CodeToken::Preprocessor)] = RGB(0xAF, 0x00, 0xDB);
        p.tokens[static_cast<size_t>(CodeToken::Operator)] = RGB(0x3B, 0x3B, 0x3B);
        p.tokens[static_cast<size_t>(CodeToken::Tag)] = RGB(0x80, 0x00, 0x00);
        p.tokens[static_cast<size_t>(CodeToken::Attribute)] = RGB(0xE5, 0x00, 0x00);
        p.tokens[static_cast<size_t>(CodeToken::Regex)] = RGB(0x81, 0x1F, 0x3F);
    }
    return p;
}

std::string normalizeCodeLang(std::string_view lang) {
    size_t start = 0;
    while (start < lang.size() && (lang[start] == ' ' || lang[start] == '\t')) ++start;
    size_t end = start;
    while (end < lang.size() && lang[end] != ' ' && lang[end] != '\t' && lang[end] != '\r' && lang[end] != '\n' && lang[end] != '{') {
        ++end;
    }
    std::string l;
    l.reserve(end - start);
    for (size_t i = start; i < end; ++i) l.push_back(asciiLower(lang[i]));

    if (l.empty()) return {};
    if (l == "txt" || l == "text" || l == "plaintext" || l == "plain" || l == "raw" || l == "log") return "text";
    if (l == "c++" || l == "cpp" || l == "cc" || l == "cxx" || l == "hpp" || l == "hxx" || l == "hh" || l == "h++") return "cpp";
    if (l == "c" || l == "h") return "c";
    if (l == "objc" || l == "obj-c" || l == "objective-c" || l == "objectivec") return "objc";
    if (l == "py" || l == "python" || l == "python3" || l == "py3") return "python";
    if (l == "js" || l == "javascript" || l == "mjs" || l == "cjs") return "javascript";
    if (l == "ts" || l == "typescript" || l == "mts" || l == "cts") return "typescript";
    if (l == "jsx") return "jsx";
    if (l == "tsx") return "tsx";
    if (l == "rs" || l == "rust") return "rust";
    if (l == "go" || l == "golang") return "go";
    if (l == "java") return "java";
    if (l == "cs" || l == "c#" || l == "csharp" || l == "dotnet") return "csharp";
    if (l == "kt" || l == "kts" || l == "kotlin") return "kotlin";
    if (l == "swift") return "swift";
    if (l == "dart") return "dart";
    if (l == "scala" || l == "sc") return "scala";
    if (l == "zig") return "zig";
    if (l == "php" || l == "phtml") return "php";
    if (l == "rb" || l == "ruby") return "ruby";
    if (l == "lua") return "lua";
    if (l == "r") return "r";
    if (l == "pl" || l == "perl" || l == "pm") return "perl";
    if (l == "gql" || l == "graphql") return "graphql";
    if (l == "proto" || l == "protobuf") return "protobuf";
    if (l == "json" || l == "jsonc" || l == "json5") return "json";
    if (l == "html" || l == "htm" || l == "xhtml") return "html";
    if (l == "xml" || l == "svg" || l == "xaml" || l == "plist" || l == "csproj") return "xml";
    if (l == "vue") return "vue";
    if (l == "svelte") return "svelte";
    if (l == "css" || l == "scss" || l == "sass" || l == "less") return "css";
    if (l == "sh" || l == "bash" || l == "zsh" || l == "shell" || l == "shellscript" || l == "console") return "bash";
    if (l == "ps" || l == "ps1" || l == "pwsh" || l == "powershell") return "powershell";
    if (l == "bat" || l == "cmd" || l == "batch" || l == "dos") return "batch";
    if (l == "sql" || l == "mysql" || l == "pgsql" || l == "postgresql" || l == "sqlite" || l == "tsql") return "sql";
    if (l == "yml" || l == "yaml") return "yaml";
    if (l == "toml") return "toml";
    if (l == "ini" || l == "cfg" || l == "conf" || l == "properties" || l == "env") return "ini";
    if (l == "cmake") return "cmake";
    if (l == "make" || l == "makefile" || l == "mk") return "makefile";
    if (l == "docker" || l == "dockerfile") return "dockerfile";
    if (l == "diff" || l == "patch") return "diff";
    if (l == "tex" || l == "latex") return "latex";
    if (l == "md" || l == "markdown" || l == "mdx") return "markdown";
    if (l == "math" || l == "katex") return "math";
    if (l == "mindmap") return "mindmap";
    if (l == "markmap") return "markmap";
    if (l == "flowchart") return "flowchart";
    if (l == "mermaid" || l == "mmd") return "mermaid";
    return l;
}

std::wstring displayCodeLang(std::string_view lang) {
    const std::string norm = normalizeCodeLang(lang);
    if (norm.empty()) return L"Code";
    if (norm == "text") return L"Plain Text";
    if (norm == "cpp") return L"C++";
    if (norm == "c") return L"C";
    if (norm == "objc") return L"Objective-C";
    if (norm == "python") return L"Python";
    if (norm == "javascript") return L"JavaScript";
    if (norm == "typescript") return L"TypeScript";
    if (norm == "jsx") return L"JSX";
    if (norm == "tsx") return L"TSX";
    if (norm == "rust") return L"Rust";
    if (norm == "go") return L"Go";
    if (norm == "java") return L"Java";
    if (norm == "csharp") return L"C#";
    if (norm == "kotlin") return L"Kotlin";
    if (norm == "swift") return L"Swift";
    if (norm == "dart") return L"Dart";
    if (norm == "scala") return L"Scala";
    if (norm == "zig") return L"Zig";
    if (norm == "php") return L"PHP";
    if (norm == "ruby") return L"Ruby";
    if (norm == "lua") return L"Lua";
    if (norm == "r") return L"R";
    if (norm == "perl") return L"Perl";
    if (norm == "graphql") return L"GraphQL";
    if (norm == "protobuf") return L"Protobuf";
    if (norm == "json") return L"JSON";
    if (norm == "html") return L"HTML";
    if (norm == "xml") return L"XML";
    if (norm == "vue") return L"Vue";
    if (norm == "svelte") return L"Svelte";
    if (norm == "css") return L"CSS";
    if (norm == "bash") return L"Shell";
    if (norm == "powershell") return L"PowerShell";
    if (norm == "batch") return L"Batch";
    if (norm == "sql") return L"SQL";
    if (norm == "yaml") return L"YAML";
    if (norm == "toml") return L"TOML";
    if (norm == "ini") return L"INI";
    if (norm == "cmake") return L"CMake";
    if (norm == "makefile") return L"Makefile";
    if (norm == "dockerfile") return L"Dockerfile";
    if (norm == "diff") return L"Diff";
    if (norm == "latex") return L"LaTeX";
    if (norm == "markdown") return L"Markdown";
    if (norm == "math") return L"Math";
    if (norm == "mindmap") return L"Mind Map";
    if (norm == "markmap") return L"Markmap";
    if (norm == "flowchart") return L"Flowchart";
    if (norm == "mermaid") return L"Mermaid";
    return toWide(norm);
}

bool isMathFenceLang(std::string_view lang) {
    return normalizeCodeLang(lang) == "math";
}

std::vector<CodeTokenSpan> tokenizeCode(std::string_view code, std::string_view lang) {
    if (code.empty()) return {};
    const std::string norm = normalizeCodeLang(lang);
    const LangProfile& profile = getProfile(norm);
    TokenBuilder out;

    switch (profile.family) {
    case LangFamily::PlainText:
        out.push(0, code.size(), CodeToken::Plain);
        break;
    case LangFamily::Diff:
        tokenizeDiff(code, out);
        break;
    case LangFamily::Latex:
        tokenizeLatex(code, out);
        break;
    case LangFamily::Markdown:
        tokenizeMarkdownSnippet(code, out);
        break;
    case LangFamily::Markup:
        tokenizeMarkup(code, out);
        break;
    case LangFamily::Css:
        tokenizeCss(code, out);
        break;
    case LangFamily::YamlTomlIni:
        tokenizeYamlTomlIni(code, profile, out);
        break;
    case LangFamily::Mindmap:
        tokenizeMindmap(code, out);
        break;
    default:
        tokenizeGeneral(code, profile, out);
        break;
    }
    return out.take();
}

// Perf: single-pass O(N) monotonic byte-to-UTF-16 cursor over utf8Code, relying on tokenizeCode
// emitting spans in non-decreasing UTF-8 byte order (4-byte UTF-8 -> 2 UTF-16 surrogate units).
std::vector<CodeTokenSpan> tokenizeCodeForUtf16(std::string_view utf8Code, std::string_view lang) {
    auto byteSpans = tokenizeCode(utf8Code, lang);
    if (byteSpans.empty()) return {};

    size_t bytePos = 0;
    uint32_t u16Pos = 0;
    auto advanceTo = [&](size_t targetByte) {
        if (targetByte > utf8Code.size()) targetByte = utf8Code.size();
        while (bytePos < targetByte) {
            size_t len = 0;
            const uint32_t cp = decodeUtf8At(utf8Code, bytePos, len);
            if (len == 0 || bytePos + len > targetByte) break;
            bytePos += len;
            u16Pos += (cp >= 0x10000u) ? 2u : 1u;
        }
        return u16Pos;
    };

    std::vector<CodeTokenSpan> out;
    out.reserve(byteSpans.size());
    for (const auto& sp : byteSpans) {
        const size_t b0 = std::min<size_t>(sp.start, utf8Code.size());
        const size_t b1 = std::min<size_t>(static_cast<size_t>(sp.start) + sp.length, utf8Code.size());
        const uint32_t u0 = advanceTo(b0);
        const uint32_t u1 = advanceTo(b1);
        if (u1 > u0) {
            out.push_back({u0, u1 - u0, sp.token});
        }
    }
    return out;
}

}
