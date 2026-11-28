#pragma once
// 多语言代码语法词法分析与 VS Code Dark+/Light+ 配色映射模块。
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// 对齐 VS Code TextMate 的 16 类语义词法记号
// VS Code TextMate-aligned semantic token categories (16 slots).
enum class CodeToken : unsigned char {
    Plain = 0,
    Comment,
    Keyword,       // Declaration / storage / modifier (VS Code Dark+ #569CD6 / Light+ #0000FF)
    Control,       // Control flow / import / return (VS Code Dark+ #C586C0 / Light+ #AF00DB)
    Type,          // Types / classes / namespaces (VS Code Dark+ #4EC9B0 / Light+ #267F99)
    Function,      // Functions / methods (VS Code Dark+ #DCDCAA / Light+ #795E26)
    Variable,      // Variables / properties / parameters (VS Code Dark+ #9CDCFE / Light+ #001080)
    String,        // String / char / template literals (VS Code Dark+ #CE9178 / Light+ #A31515)
    Escape,        // Escape sequences / format placeholders (VS Code Dark+ #D7BA7D / Light+ #EE0000)
    Number,        // Numeric literals & CSS units (VS Code Dark+ #B5CEA8 / Light+ #098658)
    Constant,      // Booleans / null / ALL_CAPS constants (VS Code Dark+ #4FC1FF / Light+ #0070C1)
    Preprocessor,  // Preprocessor / decorators / attributes / LaTeX commands (Dark+ #C586C0 / Light+ #AF00DB)
    Operator,      // Operators & punctuation
    Tag,           // HTML / XML / JSX tags & CSS selectors (Dark+ #569CD6 / Light+ #800000)
    Attribute,     // HTML attributes / JSON & YAML keys / CSS properties (Dark+ #9CDCFE / Light+ #E50000)
    Regex,         // Regular expression literals (Dark+ #D16969 / Light+ #811F3F)
};

inline constexpr size_t kCodeTokenCount = 16;

// 单个词法记号的范围与类型（偏移单位依接口分别为 UTF-8 字节或 UTF-16 码元）
struct CodeTokenSpan {
    uint32_t start = 0;
    uint32_t length = 0;
    CodeToken token = CodeToken::Plain;
};

// 代码块背景、标题栏与 16 种语法记号的配色表
struct VsCodePalette {
    COLORREF bg = 0;
    COLORREF headerBg = 0;
    COLORREF border = 0;
    COLORREF headerText = 0;
    std::array<COLORREF, kCodeTokenCount> tokens{};
};

// 返回 VS Code Dark+ / Light+ 风格代码块配色
// Returns authentic VS Code Dark+ / Light+ Modern token colors and surfaces.
VsCodePalette vscodeCodePalette(bool dark);

// 将围栏代码语言标识归一化为标准语言 ID（如 "C++" -> "cpp"）
// Normalizes a fenced code info string (e.g. "c++", "TSX", "py") to canonical language id.
std::string normalizeCodeLang(std::string_view lang);

// 返回预览代码块标题栏显示的友好语言名称（如 "C++", "TypeScript"）
// Returns a clean display label for the preview code block header (e.g. "C++", "TypeScript").
std::wstring displayCodeLang(std::string_view lang);

// 判断围栏语言标识是否为数学公式块（"math" / "katex"）
// Returns true if the fenced code language denotes a math block ("math", "katex").
bool isMathFenceLang(std::string_view lang);

// 对 UTF-8 源码执行词法切分，返回按 UTF-8 字节偏移排列的记号区间
// Tokenizes UTF-8 source code into contiguous/non-overlapping token spans (UTF-8 byte offsets).
std::vector<CodeTokenSpan> tokenizeCode(std::string_view code, std::string_view lang);

// 对 UTF-8 源码分词并将偏移转换为 UTF-16 码元区间，供 DirectWrite 富文本着色使用
// Tokenizes UTF-8 code and converts resulting byte spans into UTF-16 code unit spans for DirectWrite.
std::vector<CodeTokenSpan> tokenizeCodeForUtf16(std::string_view utf8Code, std::string_view lang);

} // namespace moying
