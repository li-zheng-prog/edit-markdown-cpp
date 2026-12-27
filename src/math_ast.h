// ============================================================================
// @file    src/math_ast.h
// @module  parser.math_ast
// @layer   Parser
// @brief   Markdown LaTeX math preprocessor API and UTF-16 math AST definitions.
// @deps    STL only (<cstdint>, <string>, <string_view>, <vector>)
// @exports kMathInlineStartUtf8, kMathInlineEndUtf8, kMathSentinelStart,
//          kMathSentinelEnd, kMathBlockFenceLang, ExtractedMath,
//          MathPreprocessResult, extractMarkdownMath, MathLinePrefix,
//          scanMathLinePrefix, findUnescapedDoubleDollar,
//          findTrailingClosingDoubleDollar, breaksBlockquoteMathContinuation,
//          MathStyle, MathAccentKind, MathNodeKind, MathNode, parseLatexMath
// @index
//   [SECTION:MARKDOWN_EXTRACTION_API] Markdown math sentinels and extraction API
//   [SECTION:MATH_AST_TYPES] LaTeX math AST enums, node tree, and parser entry
// @invariants
//   - Markdown preprocessing operates on UTF-8 std::string_view; LaTeX AST
//     parsing operates on UTF-16 std::wstring_view.
//   - Inline math placeholders use Unicode PUA sentinels (U+E000..U+E001) so
//     md4c preserves them verbatim inside inline text runs.
//   - Display math blocks are rewritten to fenced code blocks tagged with
//     kMathBlockFenceLang whose body is the 0-based ExtractedMath index.
//   - MathNode is a value-type tree; parseLatexMath enforces a depth limit
//     (64) and never throws on malformed LaTeX input.
// ============================================================================

#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// ----------------------------------------------------------------------------
// [SECTION:MARKDOWN_EXTRACTION_API] Markdown math sentinels and extraction API
// ----------------------------------------------------------------------------

// UTF-8 placeholder delimiters emitted around inline math item indices:
// "\uE000M<index>\uE001". Paired with UTF-16 sentinels below during layout.
inline constexpr std::string_view kMathInlineStartUtf8 = "\xEE\x80\x80M";
inline constexpr std::string_view kMathInlineEndUtf8 = "\xEE\x80\x81";
inline constexpr wchar_t kMathSentinelStart = L'\uE000';
inline constexpr wchar_t kMathSentinelEnd = L'\uE001';
// Synthetic code-fence language used to tunnel display math through md4c.
inline constexpr std::string_view kMathBlockFenceLang = "__moying_math_block__";

// One LaTeX formula extracted from Markdown prior to CommonMark parsing.
struct ExtractedMath {
    std::string latex;    // Raw UTF-8 LaTeX source without outer delimiters.
    bool display = false; // True for display math ($$, \[...\], bare envs).
    int sourceStartLine = 0; // 0-based inclusive start line in original document.
    int sourceEndLine = 0;   // 0-based exclusive end line in original document.
};

// Preprocessed Markdown with math placeholders plus the indexed formula table.
struct MathPreprocessResult {
    std::string markdown;             // UTF-8 Markdown ready for md4c parsing.
    std::vector<ExtractedMath> items; // Indexed by placeholder IDs in markdown.
    std::vector<int> lineMap;         // lineMap[k] -> original 0-based line index of markdown line k.
};

// Scans UTF-8 Markdown and replaces inline/display LaTeX math with placeholders
// while skipping fenced/indented code, code spans, HTML comments, URLs, and
// currency heuristics.
MathPreprocessResult extractMarkdownMath(std::string_view utf8);

// Parsed blockquote and leading indentation geometry for a single Markdown line.
struct MathLinePrefix {
    int quoteDepth = 0;           // Count of leading '>' blockquote markers.
    size_t afterQuotes = 0;       // Byte offset immediately after last '> ' marker.
    size_t firstNonSpace = 0;     // Byte offset of first non-space/tab byte.
    size_t indentAfterQuotes = 0; // Column indent after quotes (tab = 4 cols).
};

// Strips up to maxQuoteDepth (-1 = unlimited) leading '>' blockquote prefixes
// and measures post-quote indentation on a single UTF-8 line.
MathLinePrefix scanMathLinePrefix(std::string_view line, int maxQuoteDepth = -1);

// Returns the byte offset of the first unescaped exact "$$" run at/after from,
// or std::string_view::npos if none exists (ignores "$$$" or longer runs).
size_t findUnescapedDoubleDollar(std::string_view s, size_t from = 0);

// Returns the byte offset of a trailing unescaped "$$" (ignoring trailing
// spaces/tabs), or std::string_view::npos if the line does not end with "$$".
size_t findTrailingClosingDoubleDollar(std::string_view s);

// Returns true if line terminates a multi-line display math lookahead inside
// openQuoteDepth (e.g. fence opener, callout header, heading/HR, quote drop).
bool breaksBlockquoteMathContinuation(std::string_view line, int openQuoteDepth, bool prevLineWasBlank = false);

// Returns true when `env` is a bare top-level LaTeX display-math environment name (equation, align, gather, ...).
bool isBareMathEnvironmentName(std::string_view env);

// ----------------------------------------------------------------------------
// [SECTION:MATH_AST_TYPES] LaTeX math AST enums, node tree, and parser entry
// ----------------------------------------------------------------------------

// Typographic style and spacing class attached to MathNodeKind::Text leaves.
enum class MathStyle : unsigned char {
    Auto,
    Roman,
    Bold,
    BoldItalic,
    Italic,
    Sans,
    Mono,
    Blackboard,
    Calligraphic,
    Fraktur,
    Operator,
    BigOp,
    Punct,
};

// Visual accent or decoration kind for MathNodeKind::Accent nodes.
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

// Structural discriminator for MathNode.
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
    OverUnder,
    ExtArrow,
    Color,
    Phantom,
};

// Recursive value-type AST node produced by parseLatexMath and consumed by
// layoutMathAst. Unused fields keep neutral defaults depending on kind.
struct MathNode {
    MathNodeKind kind = MathNodeKind::Row;
    MathStyle style = MathStyle::Auto;
    MathAccentKind accent = MathAccentKind::Hat;

    std::wstring text;       // UTF-16 glyph/text payload (Text).
    std::wstring leftDelim;  // Left delimiter glyph; empty = invisible '.' (Delimited/Matrix).
    std::wstring rightDelim; // Right delimiter glyph; empty = invisible '.' (Delimited/Matrix).
    std::wstring colorName;  // CSS hex or named color string (Color).
    std::wstring arrowKind;  // Command name without backslash (ExtArrow, e.g. L"xrightarrow").
    float spaceEm = 0.0f;    // Horizontal spacing in em units (Space; may be negative).
    float delimScale = 0.0f; // > 0 em height multiplier for \big..\Bigg manual delimiters (Text).

    bool hasBar = true;          // Frac: true for \frac/\over, false for \binom/\choose/\atop.
    int displayOverride = -1;    // -1 inherit, 0 force textstyle, 1 force displaystyle.
    int limitsMode = -1;         // Scripts: -1 auto, 0 \nolimits, 1 \limits.
    int scriptSizeLevel = 0;     // 0 normal, 1 \scriptstyle, 2 \scriptscriptstyle.
    bool isIntegralLike = false; // BigOp integrals keep side limits unless \limits is forced.
    bool isAligned = false;      // Matrix: alternating right/left alignment for align environments.
    bool isCases = false;        // Matrix: left-aligned columns for cases/rcases environments.
    bool isSmall = false;        // Matrix: compact font/gaps for smallmatrix, subarray, \substack.
    bool isNamedOp = false;      // Text: named operator (\sin, \lim, \operatorname) needing thin space.
    bool isMiddleDelim = false;  // Text inside Delimited row: marks a scalable \middle delimiter.
    bool forceBold = false;      // Preserves bold weight on Operator/Punct/BigOp inside \mathbf/\bm.
    bool isColumnSep = false;    // Raw '&' marker used to split top-level '\\' rows into columns.
    bool explicitStyle = false;  // True when styled by \mathbf, \mathrm, etc. (protects inner scope).
    bool isTextMode = false;     // True for \text, \textbf, etc. subtrees (immune to outer math style).
    bool explicitNormalSize = false; // True for \displaystyle/\textstyle (resets script size to baseEm).
    int phantomMode = 0;         // Phantom: 0 full (\phantom), 1 width-only (\hphantom), 2 height-only (\vphantom).

    // Child slots by kind:
    //   Row: ordered items; Frac: [num, den]; Sqrt: [radicand, opt index];
    //   Scripts: [base, sub, sup]; Delimited/Accent/Color/Phantom: [body];
    //   OverUnder: [base, over, under]; ExtArrow: [over, under].
    std::vector<MathNode> children;

    // Matrix payload: 2D grid of cell ASTs and optional per-column 'l'/'c'/'r' specs.
    std::vector<std::vector<MathNode>> rows;
    std::string colAligns;

    bool isEmpty() const {
        return kind == MathNodeKind::Row && children.empty() && text.empty();
    }
};

// Parses a UTF-16 LaTeX math expression into a MathNode tree. Never throws;
// unknown commands degrade to literal "\cmd" text leaves.
MathNode parseLatexMath(std::wstring_view latex);

}
