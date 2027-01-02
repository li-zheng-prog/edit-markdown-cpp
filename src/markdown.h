// ============================================================================
// @file    src/markdown.h
// @module  parser.markdown
// @layer   Parser
// @brief   Scintilla Markdown syntax highlighter, extra-blank-line preprocessor, and legacy md4c-to-RTF renderer.
// @deps    STL only (<array>, <string>, <string_view>, <vector>)
// @exports Syntax, kSyntaxStyleCount, kFirstMathTokenStyle, kLastMathTokenStyle, kBlankSpacerFenceLang, isMathSyntax, CalloutKind, CalloutFold, ParsedCalloutHeader, resolveObsidianCalloutKind, parseObsidianCalloutHeader, formatObsidianCalloutDefaultTitle, preserveExtraBlankLines, highlightInto, highlight, PreviewColors, renderMarkdown
// @invariants
//   - Syntax slots 0..31 map 1-to-1 to Scintilla styles; slots 32..39 are skipped because Scintilla reserves them (STYLE_DEFAULT..STYLE_FOLDDISPLAYTEXT), and math sub-token styles resume at 40..48.
//   - CodePlain..CodeRegex (11..26) MUST remain contiguous and in exact enum order with CodeToken (0..15 in syntax.h) because callers index via CodePlain + static_cast<unsigned char>(token).
//   - highlightInto and highlight operate strictly in UTF-8 byte offsets and produce exactly one Syntax byte per input byte (outStyles.size() == source.size()).
// ============================================================================

#pragma once
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// Scintilla style IDs emitted per UTF-8 byte by highlightInto/highlight.
// Slots 0..31 are base Markdown and embedded code styles; 32..39 are reserved
// by Scintilla; 40..48 are fine-grained LaTeX math token styles.
enum Syntax : unsigned char {
    Normal = 0,
    Heading = 1,
    Marker = 2,
    Link = 3,
    Code = 4,
    Quote = 5,
    Strong = 6,
    Italic = 7,
    Fence = 8,
    Math = 9,
    TablePipe = 10,
    // Embedded fenced-code token styles (11..26), aligned 1-to-1 with CodeToken (0..15).
    CodePlain = 11,
    CodeComment = 12,
    CodeKeyword = 13,
    CodeControl = 14,
    CodeType = 15,
    CodeFunction = 16,
    CodeVariable = 17,
    CodeString = 18,
    CodeEscape = 19,
    CodeNumber = 20,
    CodeConstant = 21,
    CodePreprocessor = 22,
    CodeOperator = 23,
    CodeTag = 24,
    CodeAttribute = 25,
    CodeRegex = 26,
    // Extended Markdown inline styles (27..31).
    StrongItalic = 27,
    Strikethrough = 28,
    Highlight = 29,
    Comment = 30,
    HtmlTag = 31,
    // LaTeX math sub-token styles (40..48), skipping Scintilla reserved slots 32..39.
    MathDelim = 40,
    MathCommand = 41,
    MathKeyword = 42,
    MathEnv = 43,
    MathBracket = 44,
    MathOperator = 45,
    MathEscape = 46,
    MathNumber = 47,
    MathComment = 48,
};

// Style table bounds for Scintilla registration (0..31 low band, 40..48 math band).
inline constexpr int kSyntaxStyleCount = 32;
inline constexpr int kFirstMathTokenStyle = MathDelim;
inline constexpr int kLastMathTokenStyle = MathComment;

// Synthetic fenced-code info string injected by preserveExtraBlankLines so
// downstream md4c parsers (preview_view and renderMarkdown) preserve extra blank lines.
inline constexpr std::string_view kBlankSpacerFenceLang = "__moying_blank_spacer__";

// Returns true if style ID represents base Math (9) or any Math* sub-token (40..48).
inline constexpr bool isMathSyntax(unsigned char st) {
    return st == Math || (st >= MathDelim && st <= MathComment);
}

// Canonical Obsidian callout visual families (13 built-in types + None).
// Any unrecognized/custom callout identifier (e.g. [!Notice], [!Theorem]) falls back to CalloutKind::Note
// per Obsidian's default rule while preserving the raw type identifier for default title formatting.
enum class CalloutKind : unsigned char {
    None = 0,
    Note,      // note (and fallback for arbitrary custom types such as notice)
    Abstract,  // abstract, summary, tldr
    Info,      // info
    Todo,      // todo
    Tip,       // tip, hint, important
    Success,   // success, check, done
    Question,  // question, help, faq
    Warning,   // warning, caution, attention
    Failure,   // failure, fail, missing
    Danger,    // danger, error
    Bug,       // bug
    Example,   // example
    Quote,     // quote, cite
};

// Optional Obsidian callout folding modifier immediately following `[!type]`.
enum class CalloutFold : unsigned char {
    None = 0,      // Non-foldable: [!type]
    Expanded = 1,  // Foldable, expanded by default: [!type]+
    Collapsed = 2, // Foldable, collapsed by default: [!type]-
};

// Result of parsing an Obsidian callout header prefix at byte 0 of a UTF-8 line/span.
struct ParsedCalloutHeader {
    bool valid = false;
    CalloutKind kind = CalloutKind::None;
    CalloutFold fold = CalloutFold::None;
    std::string_view rawType;  // Raw identifier inside [!type] (before optional |metadata).
    size_t tagEnd = 0;         // UTF-8 byte offset right after [!type(|meta)?][+-]?.
    size_t titleStart = 0;     // UTF-8 byte offset of same-line custom title after horizontal spaces.
};

// Resolves a callout identifier (case-insensitive) to its canonical Obsidian CalloutKind.
// Empty input yields CalloutKind::None; unknown non-empty types fall back to CalloutKind::Note.
CalloutKind resolveObsidianCalloutKind(std::string_view rawType);

// Parses `[!<type>(|<meta>)?][+-]?(?:[ \t]+<title>)?` at byte 0 of UTF-8 text `s`.
ParsedCalloutHeader parseObsidianCalloutHeader(std::string_view s);

// Formats the Obsidian default title when no custom title is supplied (first ASCII letter upper,
// remaining ASCII letters lower, non-ASCII UTF-8 preserved verbatim).
std::string formatObsidianCalloutDefaultTitle(std::string_view rawType);

// Rewrites runs of N >= 2 consecutive blank lines (outside code blocks) into
// synthetic kBlankSpacerFenceLang fenced blocks carrying (N - 1) for md4c.
// When outLineMap != nullptr, records the 0-based input line index for each output line.
std::string preserveExtraBlankLines(std::string_view markdown, std::vector<int>* outLineMap = nullptr);

// Computes per-UTF-8-byte Scintilla Syntax styles into outStyles (resized to source.size()).
void highlightInto(std::string_view source, std::vector<unsigned char>& outStyles);
// Convenience wrapper returning a newly allocated per-UTF-8-byte Syntax style buffer.
std::vector<unsigned char> highlight(std::string_view source);

// Six COLORREF (0x00BBGGRR) slots mapped to RTF colortbl entries \cf1..\cf6:
// [0] text, [1] accent/link/marker, [2] muted/quote, [3] code/header bg, [4] border, [5] code fg.
using PreviewColors = std::array<unsigned long, 6>;
// Legacy md4c-to-RTF renderer. Clamps widthTwips to [900, 24000] and baseFontPt to [9, 20];
// returns an empty string on md4c parse failure or size overflow.
std::string renderMarkdown(std::string_view source, const PreviewColors& colors, int widthTwips, int baseFontPt = 11);

}
