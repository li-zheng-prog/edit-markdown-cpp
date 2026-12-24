#pragma once
// LaTeX 数学公式预处理与抽象语法树（AST）解析模块：纯 C++ 实现，无平台图形依赖，便于单元测试。
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// 在 md4c 解析阶段用于保护数学公式不被 CommonMark 规则改写的哨兵标记
// Sentinel markers used to protect math expressions through md4c parsing.
inline constexpr std::string_view kMathInlineStartUtf8 = "\xEE\x80\x80M"; // U+E000 + 'M'
inline constexpr std::string_view kMathInlineEndUtf8 = "\xEE\x80\x81";    // U+E001
inline constexpr wchar_t kMathSentinelStart = L'\uE000';
inline constexpr wchar_t kMathSentinelEnd = L'\uE001';
inline constexpr std::string_view kMathBlockFenceLang = "__moying_math_block__";

// 预处理阶段提取出的单个数学公式项
struct ExtractedMath {
    std::string latex;
    bool display = false;
};

// 数学公式预处理输出：替换哨兵后的 Markdown 文本与提取出的公式表
struct MathPreprocessResult {
    std::string markdown;
    std::vector<ExtractedMath> items;
};

// 扫描 UTF-8 Markdown，提取块级（$$...$$）与行内（$...$）公式并避开代码块、货币符号等误判
// Scans UTF-8 Markdown, protecting block ($$...$$) and inline ($...$) math from
// CommonMark emphasis/escape mangling while respecting code blocks, inline code,
// blockquotes, tables, CJK adjacency, and currency ($5 / $10).
MathPreprocessResult extractMarkdownMath(std::string_view utf8);

// 共享的块级公式行首前缀与定界符扫描辅助（供预览预处理与编辑器语法高亮保持完全一致）
struct MathLinePrefix {
    int quoteDepth = 0;         // 剥离的引用层数 '>'（不超过 maxQuoteDepth）
    size_t afterQuotes = 0;     // 最后一个被剥离的 '>'（含可选单空格）后的字节偏移
    size_t firstNonSpace = 0;   // 引用前缀之后首个非空白字符的字节偏移
    size_t indentAfterQuotes = 0;
};

// 剥离行首最多 maxQuoteDepth 层 '>' 引用前缀（maxQuoteDepth < 0 表示不限制层数）
MathLinePrefix scanMathLinePrefix(std::string_view line, int maxQuoteDepth = -1);

// 查找从 from 起第一个未被奇数个反斜杠转义的 "$$"，未找到返回 npos
size_t findUnescapedDoubleDollar(std::string_view s, size_t from = 0);

// 查找位于行尾（其后仅允许空格/Tab）且未被转义的闭合 "$$"，未找到返回 npos
size_t findTrailingClosingDoubleDollar(std::string_view s);

// 判断在 openQuoteDepth 层引用块内打开的多行 $$ 公式遇到当前行时是否应中止向后扫描
// （兼容 Obsidian 风格懒续行，仅在浅层空行、围栏代码块、ATX 标题、分隔线或新 Callout 时中止）
bool breaksBlockquoteMathContinuation(std::string_view line, int openQuoteDepth, bool prevLineWasBlank = false);

// ---------------------------------------------------------------------------
// LaTeX 数学公式 AST 定义（纯 C++ 数据结构）
// LaTeX Math AST (pure C++, headless and unit-testable)
// ---------------------------------------------------------------------------

// 数学符号字体与排版样式分类
enum class MathStyle : unsigned char {
    Auto,        // Variables italic, digits/symbols upright
    Roman,       // \mathrm, \text, upright functions (\sin, \log)
    Bold,        // \mathbf, \boldsymbol
    BoldItalic,  // \boldsymbol / \bm on italic variables & Greek
    Italic,      // \mathit
    Sans,        // \mathsf
    Mono,        // \mathtt
    Blackboard,  // \mathbb
    Calligraphic,// \mathcal
    Fraktur,     // \mathfrak
    Operator,    // Binary / relation operators with surrounding spacing
    BigOp,       // \sum, \prod, \int, \lim, etc.
    Punct,       // Punctuation (, ; :) with trailing thin space
};

enum class MathAccentKind : unsigned char {
    Hat,
    WideHat,
    Tilde,
    WideTilde,
    Bar,
    Overline,
    Underline,
    Vec,
    OverRightArrow,
    OverLeftArrow,
    OverLeftRightArrow,
    UnderRightArrow,
    UnderLeftArrow,
    Dot,
    Ddot,
    Dddot,
    Ddddot,
    Check,
    Breve,
    Acute,
    Grave,
    MathRing,
    Overbrace,
    Underbrace,
    Cancel,
    BCancel,
    XCancel,
    Boxed,
};

enum class MathNodeKind : unsigned char {
    Row,
    Text,
    Space,
    Frac,
    Sqrt,
    Scripts,
    Delimited,
    Accent,
    Matrix,
    OverUnder,   // \overset / \underset / \stackrel
    ExtArrow,    // \xrightarrow / \xleftarrow / ...
    Color,
    Phantom,
};

struct MathNode {
    MathNodeKind kind = MathNodeKind::Row;
    MathStyle style = MathStyle::Auto;
    MathAccentKind accent = MathAccentKind::Hat;

    std::wstring text;
    std::wstring leftDelim;
    std::wstring rightDelim;
    std::wstring colorName;
    std::wstring arrowKind;
    float spaceEm = 0.0f;
    float delimScale = 0.0f;

    bool hasBar = true;           // Frac: true for \frac, false for \binom
    int displayOverride = -1;     // -1 inherit, 0 textstyle, 1 displaystyle
    int limitsMode = -1;          // -1 auto, 0 nolimits (side), 1 limits (above/below)
    int scriptSizeLevel = 0;      // 0 normal, 1 \scriptstyle, 2 \scriptscriptstyle
    bool isIntegralLike = false;  // \int defaults to side limits even in display mode
    bool isAligned = false;       // aligned/align: alternating right/left column alignment
    bool isCases = false;         // cases: left brace + left-aligned columns
    bool isSmall = false;         // smallmatrix
    bool isNamedOp = false;       // named upright operator (\sin, \Pr, \operatorname, ...)
    bool isMiddleDelim = false;   // \middle delimiter inside \left...\right
    bool forceBold = false;       // preserve Operator/BigOp/Punct spacing while rendering bold
    bool isColumnSep = false;     // unescaped '&' candidate for top-level aligned split
    int phantomMode = 0;          // 0 \phantom, 1 \hphantom, 2 \vphantom

    // Child slots:
    // Row: children = sequence
    // Frac: children[0] = num, children[1] = den
    // Sqrt: children[0] = radicand, optional children[1] = index
    // Scripts: children[0] = base, children[1] = sub (may be empty Row), children[2] = sup (may be empty Row)
    // Delimited / Accent / Color / Phantom: children[0] = body
    // OverUnder: children[0] = base, children[1] = over (may be empty), children[2] = under (may be empty)
    // ExtArrow: children[0] = over, children[1] = under (may be empty)
    std::vector<MathNode> children;

    // Matrix rows & cells
    std::vector<std::vector<MathNode>> rows;
    std::string colAligns; // 'l', 'c', 'r'

    bool isEmpty() const {
        return kind == MathNodeKind::Row && children.empty() && text.empty();
    }
};

// Parses a LaTeX math expression into a structured 2D MathNode AST.
MathNode parseLatexMath(std::wstring_view latex);

} // namespace moying
