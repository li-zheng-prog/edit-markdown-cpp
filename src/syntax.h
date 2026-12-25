// ============================================================================
// @file    src/syntax.h
// @module  parser.syntax
// @layer   Parser
// @brief   Multi-language code tokenizer, language registry, and VS Code Dark+/Light+ token palettes.
// @deps    Win32 (<windows.h> for COLORREF), STL (<array>, <cstdint>, <string>, <string_view>, <vector>)
// @exports CodeToken, kCodeTokenCount, CodeTokenSpan, VsCodePalette, vscodeCodePalette, normalizeCodeLang, displayCodeLang, isMathFenceLang, tokenizeCode, tokenizeCodeForUtf16
// @invariants
//   - CodeToken ordinals 0..15 MUST stay aligned with VsCodePalette::tokens indices and Syntax::CodePlain..CodeRegex (11..26) in markdown.h.
//   - tokenizeCode emits non-overlapping, coalesced spans in UTF-8 byte offsets/lengths; tokenizeCodeForUtf16 converts those spans to UTF-16 code-unit offsets/lengths for DirectWrite/wstring consumers.
//   - VsCodePalette stores Win32 COLORREF (0x00BBGGRR) values.
// ============================================================================

#pragma once
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// Semantic token classes shared by Scintilla code blocks and DirectWrite preview rendering.
// Ordinal order MUST match Syntax::CodePlain..CodeRegex (11..26) in markdown.h.
enum class CodeToken : unsigned char {
    Plain = 0,
    Comment,
    Keyword,
    Control,
    Type,
    Function,
    Variable,
    String,
    Escape,
    Number,
    Constant,
    Preprocessor,
    Operator,
    Tag,
    Attribute,
    Regex,
};

// Total number of CodeToken variants; sizes VsCodePalette::tokens and Scintilla code slots.
inline constexpr size_t kCodeTokenCount = 16;

// Contiguous highlighted token range. Offset/length units depend on the producer:
// UTF-8 bytes when returned by tokenizeCode, or UTF-16 code units from tokenizeCodeForUtf16.
struct CodeTokenSpan {
    uint32_t start = 0;   // Start offset (UTF-8 bytes or UTF-16 code units).
    uint32_t length = 0;  // Span length in the same unit as start.
    CodeToken token = CodeToken::Plain;
};

// Code block surface chrome and per-CodeToken foreground colors in Win32 COLORREF (0x00BBGGRR).
struct VsCodePalette {
    COLORREF bg = 0;
    COLORREF headerBg = 0;
    COLORREF border = 0;
    COLORREF headerText = 0;
    std::array<COLORREF, kCodeTokenCount> tokens{};
};

// Returns VS Code Dark+ (dark=true) or Light+ (dark=false) code block palette.
VsCodePalette vscodeCodePalette(bool dark);

// Extracts the first fence info-string token, lowercases ASCII, and maps aliases to canonical
// language IDs (returns empty string if lang has no token, or the lowercased token if unknown).
std::string normalizeCodeLang(std::string_view lang);

// Returns the human-readable UTF-16 display badge label for a fence language (empty -> L"Code").
std::wstring displayCodeLang(std::string_view lang);

// Returns true iff lang normalizes to "math" (matches "math" / "katex", not "tex" / "latex").
bool isMathFenceLang(std::string_view lang);

// Tokenizes UTF-8 code into coalesced, non-overlapping spans with UTF-8 byte offsets/lengths.
std::vector<CodeTokenSpan> tokenizeCode(std::string_view code, std::string_view lang);

// Tokenizes UTF-8 code and remaps all span offsets/lengths to UTF-16 code units (surrogate-aware).
std::vector<CodeTokenSpan> tokenizeCodeForUtf16(std::string_view utf8Code, std::string_view lang);

}
