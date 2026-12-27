// ============================================================================
// @file    src/math_ast.cpp
// @module  parser.math_ast
// @layer   Parser
// @brief   Markdown math extraction preprocessor, LaTeX symbol tables, and recursive-descent parser.
// @deps    math_ast.h, STL (<algorithm>, <cctype>, <unordered_map>)
// @exports Implements math_ast.h (scanMathLinePrefix, findUnescapedDoubleDollar,
//          findTrailingClosingDoubleDollar, breaksBlockquoteMathContinuation,
//          extractMarkdownMath, parseLatexMath) plus internal tables and LatexParser.
// @index
//   [SECTION:MARKDOWN_SCAN_HELPERS] UTF-8 line predicates, currency heuristics, and inline scanner
//   [SECTION:MARKDOWN_MATH_EXTRACTOR] Blockquote/delimiter helpers and multi-line Markdown extractor
//   [SECTION:LATEX_SYMBOL_TABLES] Unicode math alphabets, symbol map, and named operator table
//   [SECTION:LATEX_LEXER_UTILITIES] LatexParser readers, length units, style propagation, and text mode
//   [SECTION:LATEX_ENVIRONMENTS] Matrix, array, cases, and alignment environment parser
//   [SECTION:LATEX_ATOM_PARSER] Command dispatch for spaces, fractions, radicals, delimiters, accents, styles
//   [SECTION:LATEX_SEQUENCE_PARSER] Row assembly, infix fractions, scripts/limits, and parseLatexMath
// @invariants
//   - Markdown extraction preserves byte-exact non-math text, tracks CommonMark
//     fences, list containers, and HTML comments, and rolls back unclosed
//     speculative cross-line code spans on paragraph breaks or EOF.
//   - mapMathAlpha handles Unicode Letterlike BMP holes and encodes SMP
//     codepoints (>= U+10000) as UTF-16 surrogate pairs.
//   - LatexParser enforces kMaxDepth = 64 and guarantees forward progress on
//     every parseSequence iteration so malformed LaTeX cannot loop or overflow.
//   - applyStyleRecursive leaves Operator/Punct/BigOp spacing classes intact
//     while propagating forceBold for bold styles.
// ============================================================================

#include "math_ast.h"
#include <algorithm>
#include <cctype>
#include <unordered_map>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:MARKDOWN_SCAN_HELPERS] UTF-8 line predicates, currency heuristics, and inline scanner
// ----------------------------------------------------------------------------

bool isSpaceChar(char c) { return c == ' ' || c == '\t'; }
bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }
bool isAsciiByte(char c) { return static_cast<unsigned char>(c) < 128; }

size_t countCharRun(std::string_view s, size_t pos, char ch) {
    size_t i = pos;
    while (i < s.size() && s[i] == ch) ++i;
    return i - pos;
}

bool isEscapedByBackslash(std::string_view s, size_t pos) {
    size_t slashes = 0;
    while (pos > 0 && s[pos - 1] == '\\') {
        ++slashes;
        --pos;
    }
    return (slashes & 1u) != 0u;
}

bool asciiIEqualsPrefix(std::string_view s, std::string_view lowerPrefix) {
    if (s.size() < lowerPrefix.size()) return false;
    for (size_t i = 0; i < lowerPrefix.size(); ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != lowerPrefix[i]) return false;
    }
    return true;
}

// Decodes the UTF-8 codepoint immediately preceding byte offset pos (used to
// detect CJK prose or opening brackets before a candidate closing '$').
uint32_t decodePrevUtf8Codepoint(std::string_view s, size_t pos) {
    if (pos == 0) return 0;
    size_t p = pos - 1;
    size_t steps = 0;
    while (p > 0 && steps < 3 && (static_cast<unsigned char>(s[p]) & 0xC0u) == 0x80u) {
        --p;
        ++steps;
    }
    const unsigned char b0 = static_cast<unsigned char>(s[p]);
    if (b0 < 0x80u) return b0;
    if ((b0 & 0xE0u) == 0xC0u && p + 1 < pos) {
        return ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[p + 1]) & 0x3Fu);
    }
    if ((b0 & 0xF0u) == 0xE0u && p + 2 < pos) {
        return ((b0 & 0x0Fu) << 12) |
               ((static_cast<unsigned char>(s[p + 1]) & 0x3Fu) << 6) |
               (static_cast<unsigned char>(s[p + 2]) & 0x3Fu);
    }
    if ((b0 & 0xF8u) == 0xF0u && p + 3 < pos) {
        return ((b0 & 0x07u) << 18) |
               ((static_cast<unsigned char>(s[p + 1]) & 0x3Fu) << 12) |
               ((static_cast<unsigned char>(s[p + 2]) & 0x3Fu) << 6) |
               (static_cast<unsigned char>(s[p + 3]) & 0x3Fu);
    }
    return b0;
}

bool isCjkOrOpenDelimiterBefore(std::string_view s, size_t pos) {
    if (pos == 0) return false;
    const uint32_t cp = decodePrevUtf8Codepoint(s, pos);
    if (cp == '(' || cp == '[' || cp == '{') return true;
    if (cp >= 0x2000u && cp <= 0x206Fu) return true;
    if (cp >= 0x2E80u && cp <= 0x9FFFu) return true;
    if (cp >= 0xF900u && cp <= 0xFAFFu) return true;
    if (cp >= 0xFF00u && cp <= 0xFFEFu) return true;
    if (cp >= 0x20000u && cp <= 0x2FA1Fu) return true;
    return false;
}

bool isCurrencyPrefixText(std::string_view seg) {
    while (!seg.empty() && isSpaceChar(seg.back())) seg.remove_suffix(1);
    if (seg.empty() || !isAsciiDigit(seg.front())) return false;
    for (char c : seg) {
        if (!isAsciiDigit(c) && c != '.' && c != ',') return false;
    }
    return true;
}

bool looksLikeCalloutHeader(std::string_view s) {
    static constexpr std::string_view kTags[] = {
        "[!NOTE]", "[!TIP]", "[!IMPORTANT]", "[!WARNING]", "[!CAUTION]"
    };
    for (auto tag : kTags) {
        if (s.size() >= tag.size()) {
            bool eq = true;
            for (size_t i = 0; i < tag.size(); ++i) {
                char a = s[i];
                if (a >= 'a' && a <= 'z') a = static_cast<char>(a - 'a' + 'A');
                if (a != tag[i]) { eq = false; break; }
            }
            if (eq) {
                size_t next = tag.size();
                if (next < s.size() && (s[next] == '+' || s[next] == '-')) ++next;
                if (next == s.size() || isSpaceChar(s[next])) return true;
            }
        }
    }
    return false;
}

bool isAtxHeadingBody(std::string_view body) {
    if (body.empty() || body[0] != '#') return false;
    const size_t hashes = countCharRun(body, 0, '#');
    return hashes >= 1 && hashes <= 6 && (hashes == body.size() || isSpaceChar(body[hashes]));
}

bool isStandaloneHrBody(std::string_view body) {
    if (body.empty()) return false;
    const char ch = body[0];
    if (ch != '-' && ch != '*' && ch != '_') return false;
    size_t count = 0;
    for (char c : body) {
        if (c == ch) ++count;
        else if (!isSpaceChar(c)) return false;
    }
    return count >= 3;
}

bool isFenceOpenerBody(std::string_view body, size_t indent) {
    if (indent > 3 || body.empty() || (body[0] != '`' && body[0] != '~')) return false;
    const size_t runLen = countCharRun(body, 0, body[0]);
    return runLen >= 3 && (body[0] == '~' || body.find('`', runLen) == std::string_view::npos);
}

bool detectMathListMarker(std::string_view body, size_t& markerWidth, size_t& markerBytes, char& markerKind) {
    if (body.empty() || isStandaloneHrBody(body)) return false;
    const char c = body[0];
    if (c == '-' || c == '*' || c == '+') {
        if (body.size() == 1) {
            markerKind = c;
            markerWidth = 2;
            markerBytes = 1;
            return true;
        }
        if (isSpaceChar(body[1])) {
            size_t spCols = 0;
            size_t p = 1;
            while (p < body.size() && isSpaceChar(body[p])) {
                spCols += (body[p] == '\t') ? 4 : 1;
                ++p;
            }
            if (p == body.size() || spCols >= 5) spCols = 1;
            markerKind = c;
            markerWidth = 1 + spCols;
            markerBytes = p;
            return true;
        }
        return false;
    }
    if (isAsciiDigit(c)) {
        size_t d = 0;
        while (d < body.size() && d < 9 && isAsciiDigit(body[d])) ++d;
        if (d > 0 && d < body.size() && (body[d] == '.' || body[d] == ')')) {
            if (d + 1 == body.size()) {
                markerKind = body[d];
                markerWidth = d + 2;
                markerBytes = d + 1;
                return true;
            }
            if (isSpaceChar(body[d + 1])) {
                size_t spCols = 0;
                size_t p = d + 1;
                while (p < body.size() && isSpaceChar(body[p])) {
                    spCols += (body[p] == '\t') ? 4 : 1;
                    ++p;
                }
                if (p == body.size() || spCols >= 5) spCols = 1;
                markerKind = body[d];
                markerWidth = d + 1 + spCols;
                markerBytes = p;
                return true;
            }
        }
    }
    return false;
}

std::string makeMathQuotePrefix(int depth, size_t indentCols) {
    std::string out;
    if (depth > 0) {
        out.reserve(static_cast<size_t>(depth) * 2 + indentCols);
        for (int i = 0; i < depth; ++i) {
            if (i > 0) out.push_back(' ');
            out.push_back('>');
        }
        out.push_back(' ');
    }
    if (indentCols > 0) out.append(indentCols, ' ');
    return out;
}

bool looksLikeTableRow(std::string_view line, size_t from) {
    bool hasPipe = false;
    bool inCode = false;
    for (size_t i = from; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size()) {
            i += isAsciiByte(line[i + 1]) ? 1 : 0;
            continue;
        }
        if (line[i] == '`') { inCode = !inCode; continue; }
        if (!inCode && line[i] == '|') { hasPipe = true; break; }
    }
    return hasPipe;
}

// Lookahead helper used to reject "$5 ... ($x$)" currency-vs-math collisions.
bool hasValidClosingSingleDollarAfter(std::string_view line, size_t bodyStart, bool tableRow) {
    const size_t n = line.size();
    if (bodyStart >= n || isSpaceChar(line[bodyStart])) return false;
    for (size_t j = bodyStart; j < n;) {
        if (line[j] == '\\' && j + 1 < n) {
            j += isAsciiByte(line[j + 1]) ? 2 : 1;
            continue;
        }
        if (line[j] == '`') return false;
        if (tableRow && line[j] == '|' && j + 1 < n && line[j + 1] == '$' &&
            isCurrencyPrefixText(line.substr(bodyStart, j - bodyStart))) {
            return false;
        }
        if (line[j] == '$') {
            const size_t closeRun = countCharRun(line, j, '$');
            if (closeRun == 1 && j > bodyStart && !isSpaceChar(line[j - 1]) &&
                !(j + 1 < n && isAsciiDigit(line[j + 1]))) {
                return true;
            }
            return false;
        }
        ++j;
    }
    return false;
}

// Per-paragraph cross-line scanning state shared between extractMarkdownMath
// and preprocessInlineMathOnLine (tracks open backtick runs, HTML comments,
// and speculative unclosed single-'$' spans).
struct InlineScanState {
    size_t openCodeTicks = 0;
    bool inHtmlComment = false;
    bool allowCrossLineCode = true;
    bool emitPrefix = true;
    bool allowCrossLineMath = false;
    bool unclosedMathStarted = false;
    size_t unclosedMathBodyStart = 0;
    size_t unclosedMathOutPos = 0;
    size_t resumedAfterCodeCloseOffset = 0;
    size_t resumedAfterCodeCloseOutLen = 0;
};

// Rewrites inline math (\(...\), $...$, same-line $$...$$) on one UTF-8 line
// into PUA sentinel placeholders while bypassing escapes, HTML comments,
// Markdown link targets, autolinks, code spans, and currency false positives.
std::string preprocessInlineMathOnLine(
    std::string_view line,
    size_t startOffset,
    std::vector<ExtractedMath>& items,
    InlineScanState& state,
    int sourceLine = 0) {
    std::string out;
    out.reserve(line.size() + 16);
    if (state.emitPrefix) {
        out.append(line.substr(0, startOffset));
    }

    state.unclosedMathStarted = false;
    state.unclosedMathBodyStart = 0;
    state.unclosedMathOutPos = 0;
    state.resumedAfterCodeCloseOffset = startOffset;
    state.resumedAfterCodeCloseOutLen = out.size();

    const bool tableRow = looksLikeTableRow(line, startOffset);
    const size_t n = line.size();
    size_t i = startOffset;

    if (state.inHtmlComment) {
        const size_t endPos = line.find("-->", i);
        if (endPos == std::string_view::npos) {
            out.append(line.substr(i));
            return out;
        }
        out.append(line.substr(i, endPos + 3 - i));
        i = endPos + 3;
        state.inHtmlComment = false;
    }

    if (state.openCodeTicks > 0) {
        size_t j = i;
        size_t closePos = std::string_view::npos;
        while (j < n) {
            if (line[j] == '`') {
                const size_t r = countCharRun(line, j, '`');
                if (r == state.openCodeTicks) {
                    closePos = j + r;
                    break;
                }
                j += r;
                continue;
            }
            ++j;
        }
        if (closePos == std::string_view::npos) {
            out.append(line.substr(i));
            return out;
        }
        out.append(line.substr(i, closePos - i));
        i = closePos;
        state.openCodeTicks = 0;
        state.resumedAfterCodeCloseOffset = i;
        state.resumedAfterCodeCloseOutLen = out.size();
    }

    while (i < n) {
        if (line[i] == '\\' && i + 1 < n && line[i + 1] == '(') {
            size_t j = i + 2;
            size_t closeAt = std::string_view::npos;
            while (j < n) {
                if (line[j] == '\\' && j + 1 < n) {
                    if (line[j + 1] == ')') {
                        closeAt = j;
                        break;
                    }
                    j += isAsciiByte(line[j + 1]) ? 2 : 1;
                    continue;
                }
                ++j;
            }
            if (closeAt != std::string_view::npos) {
                std::string_view body = line.substr(i + 2, closeAt - (i + 2));
                while (!body.empty() && isSpaceChar(body.front())) body.remove_prefix(1);
                while (!body.empty() && isSpaceChar(body.back())) body.remove_suffix(1);
                if (!body.empty()) {
                    const size_t idx = items.size();
                    items.push_back({std::string(body), false, sourceLine, sourceLine + 1});
                    out.append(kMathInlineStartUtf8);
                    out.append(std::to_string(idx));
                    out.append(kMathInlineEndUtf8);
                    i = closeAt + 2;
                    continue;
                }
            }
        }

        if (line[i] == '\\' && i + 1 < n) {
            if (isAsciiByte(line[i + 1])) {
                out.append(line.substr(i, 2));
                i += 2;
            } else {
                out.push_back(line[i]);
                ++i;
            }
            continue;
        }

        if (line.compare(i, 4, "<!--") == 0) {
            const size_t endPos = line.find("-->", i + 4);
            if (endPos != std::string_view::npos) {
                out.append(line.substr(i, endPos + 3 - i));
                i = endPos + 3;
                continue;
            }
            state.inHtmlComment = true;
            out.append(line.substr(i));
            break;
        }

        if (line[i] == ']' && i + 1 < n && line[i + 1] == '(') {
            size_t j = i + 2;
            int parenDepth = 1;
            while (j < n && parenDepth > 0) {
                if (line[j] == '\\' && j + 1 < n) {
                    j += isAsciiByte(line[j + 1]) ? 2 : 1;
                    continue;
                }
                if (line[j] == '(') ++parenDepth;
                else if (line[j] == ')') {
                    --parenDepth;
                    if (parenDepth == 0) { ++j; break; }
                    ++j;
                    continue;
                }
                ++j;
            }
            if (parenDepth == 0) {
                out.append(line.substr(i, j - i));
                i = j;
                continue;
            }
            out.push_back(']');
            ++i;
            continue;
        }

        if (line[i] == '<') {
            const std::string_view rest = line.substr(i + 1);
            const bool schemeLike = asciiIEqualsPrefix(rest, "http://") ||
                                    asciiIEqualsPrefix(rest, "https://") ||
                                    asciiIEqualsPrefix(rest, "ftp://") ||
                                    asciiIEqualsPrefix(rest, "mailto:");
            size_t j = i + 1;
            bool sawAt = false;
            bool closed = false;
            while (j < n) {
                const char ch = line[j];
                if (ch == '>') { closed = true; break; }
                if (ch == '<' || isSpaceChar(ch)) break;
                if (ch == '@') sawAt = true;
                ++j;
            }
            if (closed && (schemeLike || sawAt) && j > i + 1) {
                out.append(line.substr(i, j + 1 - i));
                i = j + 1;
                continue;
            }
        }

        if (line[i] == '`') {
            const size_t ticks = countCharRun(line, i, '`');
            size_t j = i + ticks;
            size_t closePos = std::string_view::npos;
            while (j < n) {
                if (line[j] == '`') {
                    const size_t r = countCharRun(line, j, '`');
                    if (r == ticks) {
                        closePos = j + r;
                        break;
                    }
                    j += r;
                    continue;
                }
                ++j;
            }
            if (closePos != std::string_view::npos) {
                out.append(line.substr(i, closePos - i));
                i = closePos;
                continue;
            }
            if (state.allowCrossLineCode) {
                state.openCodeTicks = ticks;
                out.append(line.substr(i));
                break;
            }
            out.append(line.substr(i, ticks));
            i += ticks;
            continue;
        }

        if (line[i] == '$') {
            const size_t dollars = countCharRun(line, i, '$');
            if (dollars == 1 || dollars == 2) {
                const bool isDisplay = (dollars == 2);
                const size_t bodyStart = i + dollars;

                if (bodyStart < n && (isDisplay || !isSpaceChar(line[bodyStart]))) {
                    const bool startsDigit = (!isDisplay && isAsciiDigit(line[bodyStart]));
                    size_t j = bodyStart;
                    size_t closeAt = std::string_view::npos;
                    bool hitBoundary = false;
                    while (j < n) {
                        if (line[j] == '\\' && j + 1 < n) {
                            j += isAsciiByte(line[j + 1]) ? 2 : 1;
                            continue;
                        }
                        if (!isDisplay && line[j] == '`') {
                            hitBoundary = true;
                            break;
                        }
                        if (tableRow && line[j] == '|') {
                            if (j + 1 < n && line[j + 1] == '$' &&
                                isCurrencyPrefixText(line.substr(bodyStart, j - bodyStart))) {
                                hitBoundary = true;
                                break;
                            }
                        }
                        if (line[j] == '$') {
                            hitBoundary = true;
                            const size_t closeRun = countCharRun(line, j, '$');
                            if (closeRun == dollars) {
                                const bool hasBody = (j > bodyStart);
                                const bool spaceBeforeClose = (!isDisplay && j > bodyStart && isSpaceChar(line[j - 1]));
                                const bool digitAfterClose = (!isDisplay && j + dollars < n && isAsciiDigit(line[j + dollars]));
                                bool currencyProseConflict = false;
                                if (startsDigit && hasBody && !spaceBeforeClose && !digitAfterClose) {
                                    if (isCjkOrOpenDelimiterBefore(line, j) &&
                                        hasValidClosingSingleDollarAfter(line, j + 1, tableRow)) {
                                        currencyProseConflict = true;
                                    }
                                }
                                if (hasBody && !spaceBeforeClose && !digitAfterClose && !currencyProseConflict) {
                                    closeAt = j;
                                }
                            }
                            break;
                        }
                        ++j;
                    }

                    if (closeAt != std::string_view::npos) {
                        std::string_view body = line.substr(bodyStart, closeAt - bodyStart);
                        while (!body.empty() && isSpaceChar(body.front())) body.remove_prefix(1);
                        while (!body.empty() && isSpaceChar(body.back())) body.remove_suffix(1);
                        if (!body.empty()) {
                            const size_t idx = items.size();
                            items.push_back({std::string(body), isDisplay, sourceLine, sourceLine + 1});
                            out.append(kMathInlineStartUtf8);
                            out.append(std::to_string(idx));
                            out.append(kMathInlineEndUtf8);
                            i = closeAt + dollars;
                            continue;
                        }
                    } else if (!isDisplay && !hitBoundary && !tableRow && state.allowCrossLineMath) {
                        state.unclosedMathStarted = true;
                        state.unclosedMathBodyStart = bodyStart;
                        state.unclosedMathOutPos = out.size();
                        out.append(line.substr(i));
                        break;
                    }
                }
            }
            out.append(line.substr(i, dollars));
            i += dollars;
            continue;
        }

        out.push_back(line[i]);
        ++i;
    }
    return out;
}

}

// ----------------------------------------------------------------------------
// [SECTION:MARKDOWN_MATH_EXTRACTOR] Blockquote/delimiter helpers and multi-line Markdown extractor
// ----------------------------------------------------------------------------

bool isBareMathEnvironmentName(std::string_view env) {
    static constexpr std::string_view kEnvs[] = {
        "equation", "equation*",
        "align", "align*", "aligned",
        "gather", "gather*", "gathered",
        "multline", "multline*",
        "flalign", "flalign*",
        "alignat", "alignat*",
        "eqnarray", "eqnarray*",
    };
    for (auto name : kEnvs) {
        if (env == name) return true;
    }
    return false;
}

MathLinePrefix scanMathLinePrefix(std::string_view line, int maxQuoteDepth) {
    MathLinePrefix info{};
    size_t pos = 0;
    while (pos < line.size() && (maxQuoteDepth < 0 || info.quoteDepth < maxQuoteDepth)) {
        size_t sp = pos;
        while (sp < line.size() && line[sp] == ' ' && sp - pos < 3) ++sp;
        if (sp < line.size() && line[sp] == '>') {
            ++info.quoteDepth;
            pos = sp + 1;
            if (pos < line.size() && line[pos] == ' ') ++pos;
        } else {
            break;
        }
    }
    info.afterQuotes = pos;
    size_t p = pos;
    size_t indent = 0;
    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) {
        indent += (line[p] == '\t') ? 4 : 1;
        ++p;
    }
    info.firstNonSpace = p;
    info.indentAfterQuotes = indent;
    return info;
}

size_t findUnescapedDoubleDollar(std::string_view s, size_t from) {
    for (size_t i = from; i + 1 < s.size();) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            i += isAsciiByte(s[i + 1]) ? 2 : 1;
            continue;
        }
        if (s[i] == '$') {
            const size_t runLen = countCharRun(s, i, '$');
            if (runLen == 2) return i;
            i += runLen;
            continue;
        }
        ++i;
    }
    return std::string_view::npos;
}

size_t findTrailingClosingDoubleDollar(std::string_view s) {
    size_t end = s.size();
    while (end > 0 && isSpaceChar(s[end - 1])) --end;
    if (end < 2 || s[end - 2] != '$' || s[end - 1] != '$') return std::string_view::npos;
    const size_t pos = end - 2;
    if (pos > 0 && s[pos - 1] == '$') return std::string_view::npos;
    if (isEscapedByBackslash(s, pos)) return std::string_view::npos;
    return pos;
}

bool breaksBlockquoteMathContinuation(std::string_view line, int openQuoteDepth, bool prevLineWasBlank) {
    const auto fullPfx = scanMathLinePrefix(line, -1);
    const std::string_view fullBody = line.substr(fullPfx.firstNonSpace);
    if (isFenceOpenerBody(fullBody, fullPfx.indentAfterQuotes)) return true;

    const auto kp = (openQuoteDepth > 0) ? scanMathLinePrefix(line, openQuoteDepth) : fullPfx;
    const std::string_view kb = line.substr(kp.firstNonSpace);

    if (prevLineWasBlank && (openQuoteDepth == 0 || kp.quoteDepth == openQuoteDepth) && kp.indentAfterQuotes <= 3) {
        if (isAtxHeadingBody(kb) || isStandaloneHrBody(kb)) return true;
    }

    if (openQuoteDepth <= 0) return false;

    if (kp.quoteDepth > 0 && looksLikeCalloutHeader(kb)) return true;

    if (kp.quoteDepth < openQuoteDepth) {
        if (kb.empty()) return true;
        if (kp.indentAfterQuotes <= 3) {
            if (isAtxHeadingBody(kb) || isStandaloneHrBody(kb)) return true;
        }
    }
    return false;
}

MathPreprocessResult extractMarkdownMath(std::string_view utf8) {
    MathPreprocessResult res{};
    res.markdown.reserve(utf8.size() + 64);

    struct LineSlice {
        std::string_view text;
        bool hadNewline = false;
    };
    std::vector<LineSlice> lines;
    for (size_t pos = 0; pos < utf8.size();) {
        size_t nl = utf8.find('\n', pos);
        if (nl == std::string_view::npos) {
            std::string_view s = utf8.substr(pos);
            if (!s.empty() && s.back() == '\r') s.remove_suffix(1);
            lines.push_back({s, false});
            break;
        }
        std::string_view s = utf8.substr(pos, nl - pos);
        if (!s.empty() && s.back() == '\r') s.remove_suffix(1);
        lines.push_back({s, true});
        pos = nl + 1;
    }

    struct OpenList {
        int quoteDepth = 0;
        size_t markerIndent = 0;
        size_t contentCol = 0;
        char markerKind = 0;
    };
    std::vector<OpenList> listStack;

    size_t fenceWidth = 0;
    char fenceChar = 0;
    int fenceQuoteDepth = 0;
    size_t fenceBaseIndent = 0;
    bool prevLineBlankOrIndentedCode = true;

    InlineScanState inlineState{};
    int paraQuoteDepth = 0;
    size_t rbLineIdx = 0;
    size_t rbResumeCol = 0;
    size_t rbOutLen = 0;
    size_t rbItemsLen = 0;
    size_t rbLineMapLen = 0;
    size_t pendingLineStartIdx = std::string_view::npos;
    size_t rbPendingLineStartIdx = std::string_view::npos;
    size_t noCrossLineCodeBeforeLine = 0;
    size_t resumeCol = 0;

    auto emitBlockFence = [&](const std::string& firstLinePrefix, const std::string& contLinePrefix,
                              std::string formula, bool trailingNewline,
                              int origStartLine, int origEndLine) {
        const size_t itemIdx = res.items.size();
        res.items.push_back({std::move(formula), true, origStartLine, origEndLine});
        res.markdown.append(firstLinePrefix);
        res.markdown.append("```");
        res.markdown.append(kMathBlockFenceLang);
        res.markdown.push_back('\n');
        res.lineMap.push_back(origStartLine);
        res.markdown.append(contLinePrefix);
        res.markdown.append(std::to_string(itemIdx));
        res.markdown.push_back('\n');
        res.lineMap.push_back(origStartLine);
        res.markdown.append(contLinePrefix);
        res.markdown.append("```");
        if (trailingNewline) res.markdown.push_back('\n');
        res.lineMap.push_back(std::max(origStartLine, origEndLine - 1));
    };

    // Speculative cross-line code span rollback: if an unclosed backtick run
    // reaches a paragraph boundary or EOF, rewind output/items and re-scan with
    // cross-line code disabled up to curIdx so trailing math is not swallowed.
    auto rollbackUnclosedCodeSpanIfNeeded = [&](size_t curIdx) -> bool {
        if (inlineState.openCodeTicks == 0) return false;
        res.markdown.resize(rbOutLen);
        res.items.resize(rbItemsLen);
        res.lineMap.resize(rbLineMapLen);
        pendingLineStartIdx = rbPendingLineStartIdx;
        inlineState.openCodeTicks = 0;
        inlineState.inHtmlComment = false;
        noCrossLineCodeBeforeLine = std::max(noCrossLineCodeBeforeLine, curIdx);
        return true;
    };

    size_t idx = 0;
    while (idx < lines.size()) {
        const std::string_view line = lines[idx].text;

        if (fenceWidth > 0) {
            const auto fp = scanMathLinePrefix(line, fenceQuoteDepth);
            if (fp.quoteDepth < fenceQuoteDepth) {
                fenceWidth = 0;
            } else {
                res.markdown.append(line);
                if (lines[idx].hadNewline) res.markdown.push_back('\n');
                res.lineMap.push_back(static_cast<int>(idx));
                const std::string_view fbody = line.substr(fp.firstNonSpace);
                if (!fbody.empty() && fp.indentAfterQuotes >= fenceBaseIndent &&
                    fp.indentAfterQuotes <= fenceBaseIndent + 3 && fbody[0] == fenceChar) {
                    const size_t runLen = countCharRun(fbody, 0, fenceChar);
                    if (runLen >= fenceWidth && fbody.find_first_not_of(" \t", runLen) == std::string_view::npos) {
                        fenceWidth = 0;
                    }
                }
                prevLineBlankOrIndentedCode = false;
                resumeCol = 0;
                ++idx;
                continue;
            }
        }

        const auto pfx = scanMathLinePrefix(line, -1);
        const std::string_view body = line.substr(pfx.firstNonSpace);

        if (inlineState.openCodeTicks > 0 && resumeCol == 0) {
            const bool breaksPara = body.empty() ||
                                    pfx.quoteDepth != paraQuoteDepth ||
                                    isFenceOpenerBody(body, pfx.indentAfterQuotes) ||
                                    isAtxHeadingBody(body) ||
                                    isStandaloneHrBody(body) ||
                                    looksLikeCalloutHeader(body);
            if (breaksPara && rollbackUnclosedCodeSpanIfNeeded(idx)) {
                idx = rbLineIdx;
                resumeCol = rbResumeCol;
                listStack.clear();
                prevLineBlankOrIndentedCode = true;
                continue;
            }
        }

        if (resumeCol == 0 && (inlineState.openCodeTicks > 0 || inlineState.inHtmlComment)) {
            const size_t contOutSize = res.markdown.size();
            const size_t contItemsSize = res.items.size();
            const size_t contLineMapSize = res.lineMap.size();
            const size_t prevOpenTicks = inlineState.openCodeTicks;
            inlineState.allowCrossLineCode = (idx >= noCrossLineCodeBeforeLine);
            inlineState.emitPrefix = true;
            inlineState.allowCrossLineMath = false;
            res.markdown.append(preprocessInlineMathOnLine(
                line, pfx.afterQuotes, res.items, inlineState, static_cast<int>(idx)));
            if (prevOpenTicks > 0 && inlineState.openCodeTicks > 0 &&
                inlineState.resumedAfterCodeCloseOffset > pfx.afterQuotes) {
                rbLineIdx = idx;
                rbResumeCol = inlineState.resumedAfterCodeCloseOffset;
                rbOutLen = contOutSize + inlineState.resumedAfterCodeCloseOutLen;
                rbItemsLen = contItemsSize;
                rbLineMapLen = contLineMapSize;
                rbPendingLineStartIdx = idx;
                paraQuoteDepth = pfx.quoteDepth;
            }
            if (lines[idx].hadNewline) res.markdown.push_back('\n');
            res.lineMap.push_back(static_cast<int>(idx));
            prevLineBlankOrIndentedCode = false;
            ++idx;
            continue;
        }

        if (body.empty() && resumeCol == 0) {
            inlineState.inHtmlComment = false;
            res.markdown.append(line);
            if (lines[idx].hadNewline) res.markdown.push_back('\n');
            res.lineMap.push_back(static_cast<int>(idx));
            prevLineBlankOrIndentedCode = true;
            ++idx;
            continue;
        }

        if (resumeCol == 0) {
            while (!listStack.empty() && listStack.back().quoteDepth > pfx.quoteDepth) {
                listStack.pop_back();
            }
            size_t markerW = 0;
            size_t markerB = 0;
            char markerKind = 0;
            const bool isList = detectMathListMarker(body, markerW, markerB, markerKind);
            while (!listStack.empty() && listStack.back().quoteDepth == pfx.quoteDepth &&
                   pfx.indentAfterQuotes < listStack.back().contentCol) {
                if (isList && pfx.indentAfterQuotes >= listStack.back().markerIndent &&
                    markerKind == listStack.back().markerKind) {
                    listStack.pop_back();
                    break;
                }
                if (prevLineBlankOrIndentedCode) {
                    listStack.pop_back();
                } else {
                    break;
                }
            }

            size_t baseIndent = (!listStack.empty() && listStack.back().quoteDepth == pfx.quoteDepth)
                ? listStack.back().contentCol
                : 0;

            if (pfx.indentAfterQuotes >= baseIndent + 4 && prevLineBlankOrIndentedCode) {
                res.markdown.append(line);
                if (lines[idx].hadNewline) res.markdown.push_back('\n');
                res.lineMap.push_back(static_cast<int>(idx));
                prevLineBlankOrIndentedCode = true;
                ++idx;
                continue;
            }

            if (pfx.indentAfterQuotes <= baseIndent + 3 && isFenceOpenerBody(body, 0)) {
                fenceWidth = countCharRun(body, 0, body[0]);
                fenceChar = body[0];
                fenceQuoteDepth = pfx.quoteDepth;
                fenceBaseIndent = baseIndent;
                res.markdown.append(line);
                if (lines[idx].hadNewline) res.markdown.push_back('\n');
                res.lineMap.push_back(static_cast<int>(idx));
                prevLineBlankOrIndentedCode = false;
                ++idx;
                continue;
            }

            std::string_view afterItem = body;
            size_t blockMathOffset = pfx.firstNonSpace;
            std::string firstBlockPrefix(line.substr(0, pfx.firstNonSpace));
            std::string contBlockPrefix(line.substr(0, pfx.firstNonSpace));

            if (isList && pfx.indentAfterQuotes <= baseIndent + 3) {
                listStack.push_back({pfx.quoteDepth, pfx.indentAfterQuotes, pfx.indentAfterQuotes + markerW, markerKind});
                baseIndent = listStack.back().contentCol;
                afterItem = body.substr(markerB);
                blockMathOffset = pfx.firstNonSpace + markerB;
                firstBlockPrefix = std::string(line.substr(0, blockMathOffset));
                contBlockPrefix = makeMathQuotePrefix(pfx.quoteDepth, baseIndent);

                if (isFenceOpenerBody(afterItem, 0)) {
                    fenceWidth = countCharRun(afterItem, 0, afterItem[0]);
                    fenceChar = afterItem[0];
                    fenceQuoteDepth = pfx.quoteDepth;
                    fenceBaseIndent = baseIndent;
                    res.markdown.append(line);
                    if (lines[idx].hadNewline) res.markdown.push_back('\n');
                    res.lineMap.push_back(static_cast<int>(idx));
                    prevLineBlankOrIndentedCode = false;
                    ++idx;
                    continue;
                }
            }

            const bool atBlockIndent = (pfx.indentAfterQuotes <= baseIndent + 3);

            // Display math block form 1: $$ ... $$ (single-line or multi-line).
            if (atBlockIndent && countCharRun(afterItem, 0, '$') == 2) {
                const std::string_view afterOpen = line.substr(blockMathOffset + 2);
                const size_t firstCloseOnSameLine = findUnescapedDoubleDollar(afterOpen);
                if (firstCloseOnSameLine != std::string_view::npos) {
                    if (afterOpen.find_first_not_of(" \t", firstCloseOnSameLine + 2) == std::string_view::npos) {
                        std::string_view formula = afterOpen.substr(0, firstCloseOnSameLine);
                        while (!formula.empty() && isSpaceChar(formula.front())) formula.remove_prefix(1);
                        while (!formula.empty() && isSpaceChar(formula.back())) formula.remove_suffix(1);
                        if (!formula.empty()) {
                            emitBlockFence(firstBlockPrefix, contBlockPrefix, std::string(formula),
                                           lines[idx].hadNewline,
                                           static_cast<int>(idx), static_cast<int>(idx + 1));
                            prevLineBlankOrIndentedCode = false;
                            ++idx;
                            continue;
                        }
                    }
                } else {
                    size_t closeLineIdx = std::string_view::npos;
                    size_t closeColInBody = std::string_view::npos;
                    size_t closeTrailingCol = std::string_view::npos;
                    bool prevLookBlank = false;
                    for (size_t k = idx + 1; k < lines.size(); ++k) {
                        if (breaksBlockquoteMathContinuation(lines[k].text, pfx.quoteDepth, prevLookBlank)) break;
                        const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                        const std::string_view kb = lines[k].text.substr(kp.firstNonSpace);
                        prevLookBlank = kb.empty();
                        if (countCharRun(kb, 0, '$') == 2) {
                            closeLineIdx = k;
                            closeColInBody = 0;
                            closeTrailingCol = kp.firstNonSpace + 2;
                            break;
                        }
                        const size_t tailPos = findTrailingClosingDoubleDollar(kb);
                        if (tailPos != std::string_view::npos) {
                            closeLineIdx = k;
                            closeColInBody = tailPos;
                            closeTrailingCol = lines[k].text.size();
                            break;
                        }
                    }

                    if (closeLineIdx != std::string_view::npos) {
                        std::string formula;
                        std::string_view firstRest = afterOpen;
                        while (!firstRest.empty() && isSpaceChar(firstRest.front())) firstRest.remove_prefix(1);
                        if (!firstRest.empty()) formula.append(firstRest);

                        for (size_t k = idx + 1; k <= closeLineIdx; ++k) {
                            const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                            std::string_view seg = lines[k].text.substr(kp.afterQuotes);
                            if (k == closeLineIdx) {
                                const std::string_view kb = lines[k].text.substr(kp.firstNonSpace);
                                seg = kb.substr(0, closeColInBody);
                                while (!seg.empty() && isSpaceChar(seg.back())) seg.remove_suffix(1);
                                if (seg.empty()) continue;
                            }
                            if (!formula.empty()) formula.push_back('\n');
                            formula.append(seg);
                        }
                        while (!formula.empty() && (formula.front() == '\n' || isSpaceChar(formula.front()))) formula.erase(formula.begin());
                        while (!formula.empty() && (formula.back() == '\n' || isSpaceChar(formula.back()))) formula.pop_back();

                        std::string_view trailingText = (closeTrailingCol < lines[closeLineIdx].text.size())
                            ? lines[closeLineIdx].text.substr(closeTrailingCol)
                            : std::string_view{};
                        while (!trailingText.empty() && isSpaceChar(trailingText.front())) trailingText.remove_prefix(1);

                        if (!formula.empty()) {
                            emitBlockFence(firstBlockPrefix, contBlockPrefix, std::move(formula),
                                           lines[closeLineIdx].hadNewline || !trailingText.empty(),
                                           static_cast<int>(idx), static_cast<int>(closeLineIdx + 1));
                            if (!trailingText.empty()) {
                                const std::string trailLine = makeMathQuotePrefix(pfx.quoteDepth, 0) + std::string(trailingText);
                                InlineScanState trailState{};
                                trailState.allowCrossLineCode = false;
                                trailState.emitPrefix = true;
                                trailState.allowCrossLineMath = false;
                                res.markdown.append(preprocessInlineMathOnLine(
                                    trailLine, 0, res.items, trailState, static_cast<int>(closeLineIdx)));
                                if (lines[closeLineIdx].hadNewline) res.markdown.push_back('\n');
                                res.lineMap.push_back(static_cast<int>(closeLineIdx));
                            }
                            idx = closeLineIdx + 1;
                            prevLineBlankOrIndentedCode = false;
                            continue;
                        }
                    }
                }
            }

            // Display math block form 2: \[ ... \] (single-line or multi-line).
            if (atBlockIndent && afterItem.size() >= 2 && afterItem[0] == '\\' && afterItem[1] == '[') {
                const std::string_view afterOpen = line.substr(blockMathOffset + 2);
                size_t sameClose = std::string_view::npos;
                for (size_t j = 0; j + 1 < afterOpen.size(); ++j) {
                    if (afterOpen[j] == '\\' && afterOpen[j + 1] == ']' && !isEscapedByBackslash(afterOpen, j)) {
                        sameClose = j;
                        break;
                    }
                }
                if (sameClose != std::string_view::npos) {
                    if (afterOpen.find_first_not_of(" \t", sameClose + 2) == std::string_view::npos) {
                        std::string_view formula = afterOpen.substr(0, sameClose);
                        while (!formula.empty() && isSpaceChar(formula.front())) formula.remove_prefix(1);
                        while (!formula.empty() && isSpaceChar(formula.back())) formula.remove_suffix(1);
                        if (!formula.empty()) {
                            emitBlockFence(firstBlockPrefix, contBlockPrefix, std::string(formula),
                                           lines[idx].hadNewline,
                                           static_cast<int>(idx), static_cast<int>(idx + 1));
                            prevLineBlankOrIndentedCode = false;
                            ++idx;
                            continue;
                        }
                    }
                } else {
                    size_t closeLineIdx = std::string_view::npos;
                    size_t closeColInBody = std::string_view::npos;
                    size_t closeTrailingCol = std::string_view::npos;
                    bool prevLookBlank = false;
                    for (size_t k = idx + 1; k < lines.size(); ++k) {
                        if (breaksBlockquoteMathContinuation(lines[k].text, pfx.quoteDepth, prevLookBlank)) break;
                        const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                        const std::string_view kb = lines[k].text.substr(kp.firstNonSpace);
                        prevLookBlank = kb.empty();
                        if (kb.size() >= 2 && kb[0] == '\\' && kb[1] == ']') {
                            closeLineIdx = k;
                            closeColInBody = 0;
                            closeTrailingCol = kp.firstNonSpace + 2;
                            break;
                        }
                        size_t end = kb.size();
                        while (end > 0 && isSpaceChar(kb[end - 1])) --end;
                        if (end >= 2 && kb[end - 2] == '\\' && kb[end - 1] == ']' && !isEscapedByBackslash(kb, end - 2)) {
                            closeLineIdx = k;
                            closeColInBody = end - 2;
                            closeTrailingCol = lines[k].text.size();
                            break;
                        }
                    }
                    if (closeLineIdx != std::string_view::npos) {
                        std::string formula;
                        std::string_view firstRest = afterOpen;
                        while (!firstRest.empty() && isSpaceChar(firstRest.front())) firstRest.remove_prefix(1);
                        if (!firstRest.empty()) formula.append(firstRest);
                        for (size_t k = idx + 1; k <= closeLineIdx; ++k) {
                            const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                            std::string_view seg = lines[k].text.substr(kp.afterQuotes);
                            if (k == closeLineIdx) {
                                const std::string_view kb = lines[k].text.substr(kp.firstNonSpace);
                                seg = kb.substr(0, closeColInBody);
                                while (!seg.empty() && isSpaceChar(seg.back())) seg.remove_suffix(1);
                                if (seg.empty()) continue;
                            }
                            if (!formula.empty()) formula.push_back('\n');
                            formula.append(seg);
                        }
                        while (!formula.empty() && (formula.front() == '\n' || isSpaceChar(formula.front()))) formula.erase(formula.begin());
                        while (!formula.empty() && (formula.back() == '\n' || isSpaceChar(formula.back()))) formula.pop_back();
                        std::string_view trailingText = (closeTrailingCol < lines[closeLineIdx].text.size())
                            ? lines[closeLineIdx].text.substr(closeTrailingCol)
                            : std::string_view{};
                        while (!trailingText.empty() && isSpaceChar(trailingText.front())) trailingText.remove_prefix(1);
                        if (!formula.empty()) {
                            emitBlockFence(firstBlockPrefix, contBlockPrefix, std::move(formula),
                                           lines[closeLineIdx].hadNewline || !trailingText.empty(),
                                           static_cast<int>(idx), static_cast<int>(closeLineIdx + 1));
                            if (!trailingText.empty()) {
                                const std::string trailLine = makeMathQuotePrefix(pfx.quoteDepth, 0) + std::string(trailingText);
                                InlineScanState trailState{};
                                trailState.allowCrossLineCode = false;
                                trailState.emitPrefix = true;
                                trailState.allowCrossLineMath = false;
                                res.markdown.append(preprocessInlineMathOnLine(
                                    trailLine, 0, res.items, trailState, static_cast<int>(closeLineIdx)));
                                if (lines[closeLineIdx].hadNewline) res.markdown.push_back('\n');
                                res.lineMap.push_back(static_cast<int>(closeLineIdx));
                            }
                            idx = closeLineIdx + 1;
                            prevLineBlankOrIndentedCode = false;
                            continue;
                        }
                    }
                }
            }

            // Display math block form 3: bare top-level \begin{equation|align|...}.
            if (atBlockIndent && afterItem.compare(0, 7, "\\begin{") == 0) {
                const size_t rb = afterItem.find('}', 7);
                if (rb != std::string_view::npos) {
                    const std::string_view envName = afterItem.substr(7, rb - 7);
                    if (isBareMathEnvironmentName(envName)) {
                        const std::string beginTag = "\\begin{" + std::string(envName) + "}";
                        const std::string endTag = "\\end{" + std::string(envName) + "}";
                        auto scanEnvDepthOnSlice = [](std::string_view slice, std::string_view bTag,
                                                      std::string_view eTag, int& envDepth) -> size_t {
                            for (size_t scan = 0; scan < slice.size();) {
                                const size_t pBegin = slice.find(bTag, scan);
                                const size_t pEnd = slice.find(eTag, scan);
                                if (pBegin == std::string_view::npos && pEnd == std::string_view::npos) break;
                                if (pBegin != std::string_view::npos &&
                                    (pEnd == std::string_view::npos || pBegin < pEnd)) {
                                    if (!isEscapedByBackslash(slice, pBegin)) ++envDepth;
                                    scan = pBegin + bTag.size();
                                } else {
                                    if (!isEscapedByBackslash(slice, pEnd) && --envDepth == 0) {
                                        return pEnd;
                                    }
                                    scan = pEnd + eTag.size();
                                }
                            }
                            return std::string_view::npos;
                        };
                        int envDepth = 1;
                        const std::string_view sameRest = afterItem.substr(rb + 1);
                        const size_t sameEndPos = scanEnvDepthOnSlice(sameRest, beginTag, endTag, envDepth);
                        if (envDepth == 0 && sameEndPos != std::string_view::npos &&
                            sameRest.find_first_not_of(" \t", sameEndPos + endTag.size()) == std::string_view::npos) {
                            std::string formula(afterItem.substr(0, rb + 1 + sameEndPos + endTag.size()));
                            emitBlockFence(firstBlockPrefix, contBlockPrefix, std::move(formula),
                                           lines[idx].hadNewline,
                                           static_cast<int>(idx), static_cast<int>(idx + 1));
                            prevLineBlankOrIndentedCode = false;
                            ++idx;
                            continue;
                        }
                        if (envDepth > 0) {
                            size_t closeLineIdx = std::string_view::npos;
                            size_t closeEndCol = std::string_view::npos;
                            bool prevLookBlank = false;
                            for (size_t k = idx + 1; k < lines.size(); ++k) {
                                if (breaksBlockquoteMathContinuation(lines[k].text, pfx.quoteDepth, prevLookBlank)) break;
                                const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                                const std::string_view kb = lines[k].text.substr(kp.firstNonSpace);
                                prevLookBlank = kb.empty();
                                const size_t matchedEnd = scanEnvDepthOnSlice(kb, beginTag, endTag, envDepth);
                                if (envDepth == 0) {
                                    if (matchedEnd != std::string_view::npos &&
                                        kb.find_first_not_of(" \t", matchedEnd + endTag.size()) == std::string_view::npos) {
                                        closeLineIdx = k;
                                        closeEndCol = kp.firstNonSpace + matchedEnd + endTag.size();
                                    }
                                    break;
                                }
                            }
                            if (closeLineIdx != std::string_view::npos) {
                                std::string formula(afterItem);
                                for (size_t k = idx + 1; k <= closeLineIdx; ++k) {
                                    const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                                    std::string_view seg = (k == closeLineIdx)
                                        ? lines[k].text.substr(kp.afterQuotes, closeEndCol - kp.afterQuotes)
                                        : lines[k].text.substr(kp.afterQuotes);
                                    formula.push_back('\n');
                                    formula.append(seg);
                                }
                                emitBlockFence(firstBlockPrefix, contBlockPrefix, std::move(formula),
                                               lines[closeLineIdx].hadNewline,
                                               static_cast<int>(idx), static_cast<int>(closeLineIdx + 1));
                                idx = closeLineIdx + 1;
                                prevLineBlankOrIndentedCode = false;
                                continue;
                            }
                        }
                    }
                }
            }
        }

        if (resumeCol == 0) {
            pendingLineStartIdx = idx;
        }
        const size_t scanStart = (resumeCol > 0) ? resumeCol : pfx.afterQuotes;
        const size_t savedOutSize = res.markdown.size();
        const size_t savedItemsSize = res.items.size();
        const size_t savedLineMapSize = res.lineMap.size();

        InlineScanState scanSt{};
        scanSt.allowCrossLineCode = (idx >= noCrossLineCodeBeforeLine);
        scanSt.emitPrefix = (resumeCol == 0);
        scanSt.allowCrossLineMath = true;

        std::string processed = preprocessInlineMathOnLine(
            line, scanStart, res.items, scanSt, static_cast<int>(idx));

        // Attempt cross-line continuation for an unclosed inline "$..." within
        // the same blockquote/paragraph (stops at block boundaries or tables).
        if (scanSt.unclosedMathStarted) {
            size_t foundLine = std::string_view::npos;
            size_t foundCloseCol = std::string_view::npos;
            for (size_t k = idx + 1; k < lines.size(); ++k) {
                const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                const std::string_view kb = lines[k].text.substr(kp.firstNonSpace);
                if (kb.empty() || kp.quoteDepth != pfx.quoteDepth) break;
                if (isFenceOpenerBody(kb, kp.indentAfterQuotes) || isAtxHeadingBody(kb) ||
                    isStandaloneHrBody(kb) || looksLikeCalloutHeader(kb) || looksLikeTableRow(lines[k].text, kp.afterQuotes)) {
                    break;
                }
                if (countCharRun(kb, 0, '$') == 2 || kb.compare(0, 2, "\\[") == 0 || kb.compare(0, 7, "\\begin{") == 0) {
                    break;
                }
                bool hitDollarOrTick = false;
                for (size_t j = kp.afterQuotes; j < lines[k].text.size();) {
                    if (lines[k].text[j] == '\\' && j + 1 < lines[k].text.size()) {
                        j += isAsciiByte(lines[k].text[j + 1]) ? 2 : 1;
                        continue;
                    }
                    if (lines[k].text[j] == '`') {
                        hitDollarOrTick = true;
                        break;
                    }
                    if (lines[k].text[j] == '$') {
                        hitDollarOrTick = true;
                        const size_t closeRun = countCharRun(lines[k].text, j, '$');
                        if (closeRun == 1 && j > kp.afterQuotes && !isSpaceChar(lines[k].text[j - 1]) &&
                            !(j + 1 < lines[k].text.size() && isAsciiDigit(lines[k].text[j + 1]))) {
                            bool currencyConflict = false;
                            if (isAsciiDigit(line[scanSt.unclosedMathBodyStart]) &&
                                isCjkOrOpenDelimiterBefore(lines[k].text, j) &&
                                hasValidClosingSingleDollarAfter(lines[k].text, j + 1, false)) {
                                currencyConflict = true;
                            }
                            if (!currencyConflict) {
                                foundLine = k;
                                foundCloseCol = j;
                            }
                        }
                        break;
                    }
                    ++j;
                }
                if (hitDollarOrTick) break;
            }

            if (foundLine != std::string_view::npos) {
                std::string formula(line.substr(scanSt.unclosedMathBodyStart));
                for (size_t k = idx + 1; k <= foundLine; ++k) {
                    const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                    std::string_view seg = (k == foundLine)
                        ? lines[k].text.substr(kp.afterQuotes, foundCloseCol - kp.afterQuotes)
                        : lines[k].text.substr(kp.afterQuotes);
                    formula.push_back('\n');
                    formula.append(seg);
                }
                while (!formula.empty() && isSpaceChar(formula.front())) formula.erase(formula.begin());
                while (!formula.empty() && isSpaceChar(formula.back())) formula.pop_back();
                if (!formula.empty()) {
                    const size_t itemIdx = res.items.size();
                    res.items.push_back({std::move(formula), false, static_cast<int>(idx), static_cast<int>(foundLine + 1)});
                    res.markdown.append(processed.substr(0, scanSt.unclosedMathOutPos));
                    res.markdown.append(kMathInlineStartUtf8);
                    res.markdown.append(std::to_string(itemIdx));
                    res.markdown.append(kMathInlineEndUtf8);
                    idx = foundLine;
                    resumeCol = foundCloseCol + 1;
                    prevLineBlankOrIndentedCode = false;
                    continue;
                }
            }
        }

        if (scanSt.openCodeTicks > 0 || scanSt.inHtmlComment) {
            rbLineIdx = idx;
            rbResumeCol = resumeCol;
            rbOutLen = savedOutSize;
            rbItemsLen = savedItemsSize;
            rbLineMapLen = savedLineMapSize;
            rbPendingLineStartIdx = pendingLineStartIdx;
            paraQuoteDepth = pfx.quoteDepth;
            inlineState.openCodeTicks = scanSt.openCodeTicks;
            inlineState.inHtmlComment = scanSt.inHtmlComment;
        }

        res.markdown.append(processed);
        if (lines[idx].hadNewline) res.markdown.push_back('\n');
        const int outOrigLine = static_cast<int>(
            (pendingLineStartIdx != std::string_view::npos) ? pendingLineStartIdx : idx);
        res.lineMap.push_back(outOrigLine);
        pendingLineStartIdx = std::string_view::npos;
        prevLineBlankOrIndentedCode = false;
        resumeCol = 0;
        ++idx;

        if (idx >= lines.size() && inlineState.openCodeTicks > 0 && rollbackUnclosedCodeSpanIfNeeded(lines.size())) {
            idx = rbLineIdx;
            resumeCol = rbResumeCol;
            listStack.clear();
            prevLineBlankOrIndentedCode = true;
        }
    }

    return res;
}

namespace {

// ----------------------------------------------------------------------------
// [SECTION:LATEX_SYMBOL_TABLES] Unicode math alphabets, symbol map, and named operator table
// ----------------------------------------------------------------------------

// Maps ASCII alphanumerics into Unicode Mathematical Alphanumeric Symbols
// (Blackboard, Calligraphic, Fraktur), handling Letterlike BMP holes and
// emitting UTF-16 surrogate pairs for SMP codepoints (>= U+10000).
std::wstring mapMathAlpha(wchar_t ch, MathStyle style) {
    auto emitPair = [](uint32_t cp) -> std::wstring {
        if (cp <= 0xFFFF) return std::wstring(1, static_cast<wchar_t>(cp));
        const uint32_t pair = cp - 0x10000;
        std::wstring out;
        out.push_back(static_cast<wchar_t>(0xD800 + (pair >> 10)));
        out.push_back(static_cast<wchar_t>(0xDC00 + (pair & 0x3FF)));
        return out;
    };

    if (style == MathStyle::Blackboard) {
        if (ch >= L'A' && ch <= L'Z') {
            switch (ch) {
            case L'C': return L"\u2102";
            case L'H': return L"\u210D";
            case L'N': return L"\u2115";
            case L'P': return L"\u2119";
            case L'Q': return L"\u211A";
            case L'R': return L"\u211D";
            case L'Z': return L"\u2124";
            default: return emitPair(0x1D538u + static_cast<uint32_t>(ch - L'A'));
            }
        }
        if (ch >= L'a' && ch <= L'z') return emitPair(0x1D552u + static_cast<uint32_t>(ch - L'a'));
        if (ch >= L'0' && ch <= L'9') return emitPair(0x1D7D8u + static_cast<uint32_t>(ch - L'0'));
    } else if (style == MathStyle::Calligraphic) {
        if (ch >= L'A' && ch <= L'Z') {
            switch (ch) {
            case L'B': return L"\u212C";
            case L'E': return L"\u2130";
            case L'F': return L"\u2131";
            case L'H': return L"\u210B";
            case L'I': return L"\u2110";
            case L'L': return L"\u2112";
            case L'M': return L"\u2133";
            case L'R': return L"\u211B";
            default: return emitPair(0x1D49Cu + static_cast<uint32_t>(ch - L'A'));
            }
        }
        if (ch >= L'a' && ch <= L'z') {
            switch (ch) {
            case L'e': return L"\u212F";
            case L'g': return L"\u210A";
            case L'o': return L"\u2134";
            default: return emitPair(0x1D4B6u + static_cast<uint32_t>(ch - L'a'));
            }
        }
    } else if (style == MathStyle::Fraktur) {
        if (ch >= L'A' && ch <= L'Z') {
            switch (ch) {
            case L'C': return L"\u212D";
            case L'H': return L"\u210C";
            case L'I': return L"\u2111";
            case L'R': return L"\u211C";
            case L'Z': return L"\u2128";
            default: return emitPair(0x1D504u + static_cast<uint32_t>(ch - L'A'));
            }
        }
        if (ch >= L'a' && ch <= L'z') return emitPair(0x1D51Eu + static_cast<uint32_t>(ch - L'a'));
    }
    return std::wstring(1, ch);
}

struct SymbolEntry {
    const wchar_t* glyph;
    MathStyle style;
    bool integralLike = false;
};

// Static lookup table from LaTeX symbol command (without leading '\') to
// Unicode glyph, MathStyle spacing class, and integral-limits flag.
const std::unordered_map<std::wstring_view, SymbolEntry>& symbolTable() {
    static const std::unordered_map<std::wstring_view, SymbolEntry> kMap = {
        {L"alpha", {L"\u03B1", MathStyle::Italic}},
        {L"beta", {L"\u03B2", MathStyle::Italic}},
        {L"gamma", {L"\u03B3", MathStyle::Italic}},
        {L"delta", {L"\u03B4", MathStyle::Italic}},
        {L"epsilon", {L"\u03F5", MathStyle::Italic}},
        {L"varepsilon", {L"\u03B5", MathStyle::Italic}},
        {L"zeta", {L"\u03B6", MathStyle::Italic}},
        {L"eta", {L"\u03B7", MathStyle::Italic}},
        {L"theta", {L"\u03B8", MathStyle::Italic}},
        {L"vartheta", {L"\u03D1", MathStyle::Italic}},
        {L"iota", {L"\u03B9", MathStyle::Italic}},
        {L"kappa", {L"\u03BA", MathStyle::Italic}},
        {L"lambda", {L"\u03BB", MathStyle::Italic}},
        {L"mu", {L"\u03BC", MathStyle::Italic}},
        {L"nu", {L"\u03BD", MathStyle::Italic}},
        {L"xi", {L"\u03BE", MathStyle::Italic}},
        {L"omicron", {L"\u03BF", MathStyle::Italic}},
        {L"pi", {L"\u03C0", MathStyle::Italic}},
        {L"varpi", {L"\u03D6", MathStyle::Italic}},
        {L"rho", {L"\u03C1", MathStyle::Italic}},
        {L"varrho", {L"\u03F1", MathStyle::Italic}},
        {L"sigma", {L"\u03C3", MathStyle::Italic}},
        {L"varsigma", {L"\u03C2", MathStyle::Italic}},
        {L"tau", {L"\u03C4", MathStyle::Italic}},
        {L"upsilon", {L"\u03C5", MathStyle::Italic}},
        {L"phi", {L"\u03D5", MathStyle::Italic}},
        {L"varphi", {L"\u03C6", MathStyle::Italic}},
        {L"chi", {L"\u03C7", MathStyle::Italic}},
        {L"psi", {L"\u03C8", MathStyle::Italic}},
        {L"omega", {L"\u03C9", MathStyle::Italic}},

        {L"Gamma", {L"\u0393", MathStyle::Roman}},
        {L"Delta", {L"\u0394", MathStyle::Roman}},
        {L"Theta", {L"\u0398", MathStyle::Roman}},
        {L"Lambda", {L"\u039B", MathStyle::Roman}},
        {L"Xi", {L"\u039E", MathStyle::Roman}},
        {L"Pi", {L"\u03A0", MathStyle::Roman}},
        {L"Sigma", {L"\u03A3", MathStyle::Roman}},
        {L"Upsilon", {L"\u03A5", MathStyle::Roman}},
        {L"Phi", {L"\u03A6", MathStyle::Roman}},
        {L"Psi", {L"\u03A8", MathStyle::Roman}},
        {L"Omega", {L"\u03A9", MathStyle::Roman}},

        {L"sum", {L"\u2211", MathStyle::BigOp, false}},
        {L"prod", {L"\u220F", MathStyle::BigOp, false}},
        {L"coprod", {L"\u2210", MathStyle::BigOp, false}},
        {L"int", {L"\u222B", MathStyle::BigOp, true}},
        {L"iint", {L"\u222C", MathStyle::BigOp, true}},
        {L"iiint", {L"\u222D", MathStyle::BigOp, true}},
        {L"iiiint", {L"\u2A0C", MathStyle::BigOp, true}},
        {L"oint", {L"\u222E", MathStyle::BigOp, true}},
        {L"oiint", {L"\u222F", MathStyle::BigOp, true}},
        {L"smallint", {L"\u222B", MathStyle::Roman, true}},
        {L"bigcup", {L"\u22C3", MathStyle::BigOp, false}},
        {L"bigcap", {L"\u22C2", MathStyle::BigOp, false}},
        {L"biguplus", {L"\u2A04", MathStyle::BigOp, false}},
        {L"bigsqcup", {L"\u2A06", MathStyle::BigOp, false}},
        {L"bigvee", {L"\u22C1", MathStyle::BigOp, false}},
        {L"bigwedge", {L"\u22C0", MathStyle::BigOp, false}},
        {L"bigoplus", {L"\u2A01", MathStyle::BigOp, false}},
        {L"bigotimes", {L"\u2A02", MathStyle::BigOp, false}},
        {L"bigodot", {L"\u2A00", MathStyle::BigOp, false}},

        {L"pm", {L"\u00B1", MathStyle::Operator}},
        {L"mp", {L"\u2213", MathStyle::Operator}},
        {L"times", {L"\u00D7", MathStyle::Operator}},
        {L"div", {L"\u00F7", MathStyle::Operator}},
        {L"cdot", {L"\u22C5", MathStyle::Operator}},
        {L"ast", {L"\u2217", MathStyle::Operator}},
        {L"star", {L"\u22C6", MathStyle::Operator}},
        {L"circ", {L"\u2218", MathStyle::Operator}},
        {L"bullet", {L"\u2219", MathStyle::Operator}},
        {L"oplus", {L"\u2295", MathStyle::Operator}},
        {L"ominus", {L"\u2296", MathStyle::Operator}},
        {L"otimes", {L"\u2297", MathStyle::Operator}},
        {L"oslash", {L"\u2298", MathStyle::Operator}},
        {L"odot", {L"\u2299", MathStyle::Operator}},
        {L"cup", {L"\u222A", MathStyle::Operator}},
        {L"cap", {L"\u2229", MathStyle::Operator}},
        {L"uplus", {L"\u228E", MathStyle::Operator}},
        {L"sqcap", {L"\u2293", MathStyle::Operator}},
        {L"sqcup", {L"\u2294", MathStyle::Operator}},
        {L"wr", {L"\u2240", MathStyle::Operator}},
        {L"bigcirc", {L"\u25EF", MathStyle::Operator}},
        {L"boxplus", {L"\u229E", MathStyle::Operator}},
        {L"boxtimes", {L"\u22A0", MathStyle::Operator}},
        {L"setminus", {L"\u2216", MathStyle::Operator}},
        {L"land", {L"\u2227", MathStyle::Operator}},
        {L"wedge", {L"\u2227", MathStyle::Operator}},
        {L"lor", {L"\u2228", MathStyle::Operator}},
        {L"vee", {L"\u2228", MathStyle::Operator}},
        {L"triangleleft", {L"\u25C3", MathStyle::Operator}},
        {L"triangleright", {L"\u25B9", MathStyle::Operator}},
        {L"dagger", {L"\u2020", MathStyle::Roman}},
        {L"ddagger", {L"\u2021", MathStyle::Roman}},

        {L"le", {L"\u2264", MathStyle::Operator}},
        {L"leq", {L"\u2264", MathStyle::Operator}},
        {L"leqslant", {L"\u2A7D", MathStyle::Operator}},
        {L"nleq", {L"\u2270", MathStyle::Operator}},
        {L"ge", {L"\u2265", MathStyle::Operator}},
        {L"geq", {L"\u2265", MathStyle::Operator}},
        {L"geqslant", {L"\u2A7E", MathStyle::Operator}},
        {L"ngeq", {L"\u2271", MathStyle::Operator}},
        {L"nless", {L"\u226E", MathStyle::Operator}},
        {L"ngtr", {L"\u226F", MathStyle::Operator}},
        {L"ne", {L"\u2260", MathStyle::Operator}},
        {L"neq", {L"\u2260", MathStyle::Operator}},
        {L"equiv", {L"\u2261", MathStyle::Operator}},
        {L"approx", {L"\u2248", MathStyle::Operator}},
        {L"sim", {L"\u223C", MathStyle::Operator}},
        {L"nsim", {L"\u2241", MathStyle::Operator}},
        {L"simeq", {L"\u2243", MathStyle::Operator}},
        {L"cong", {L"\u2245", MathStyle::Operator}},
        {L"ncong", {L"\u2247", MathStyle::Operator}},
        {L"lesssim", {L"\u2272", MathStyle::Operator}},
        {L"gtrsim", {L"\u2273", MathStyle::Operator}},
        {L"triangleq", {L"\u225C", MathStyle::Operator}},
        {L"doteq", {L"\u2250", MathStyle::Operator}},
        {L"eqqcolon", {L"\u2255", MathStyle::Operator}},
        {L"asymp", {L"\u224D", MathStyle::Operator}},
        {L"bowtie", {L"\u22C8", MathStyle::Operator}},
        {L"propto", {L"\u221D", MathStyle::Operator}},
        {L"ll", {L"\u226A", MathStyle::Operator}},
        {L"gg", {L"\u226B", MathStyle::Operator}},
        {L"prec", {L"\u227A", MathStyle::Operator}},
        {L"succ", {L"\u227B", MathStyle::Operator}},
        {L"preceq", {L"\u2AAF", MathStyle::Operator}},
        {L"succeq", {L"\u2AB0", MathStyle::Operator}},
        {L"subset", {L"\u2282", MathStyle::Operator}},
        {L"supset", {L"\u2283", MathStyle::Operator}},
        {L"subseteq", {L"\u2286", MathStyle::Operator}},
        {L"supseteq", {L"\u2287", MathStyle::Operator}},
        {L"nsubseteq", {L"\u2288", MathStyle::Operator}},
        {L"nsupseteq", {L"\u2289", MathStyle::Operator}},
        {L"subsetneq", {L"\u228A", MathStyle::Operator}},
        {L"supsetneq", {L"\u228B", MathStyle::Operator}},
        {L"sqsubset", {L"\u228F", MathStyle::Operator}},
        {L"sqsupset", {L"\u2290", MathStyle::Operator}},
        {L"sqsubseteq", {L"\u2291", MathStyle::Operator}},
        {L"sqsupseteq", {L"\u2292", MathStyle::Operator}},
        {L"in", {L"\u2208", MathStyle::Operator}},
        {L"notin", {L"\u2209", MathStyle::Operator}},
        {L"ni", {L"\u220B", MathStyle::Operator}},
        {L"mid", {L"\u2223", MathStyle::Operator}},
        {L"nmid", {L"\u2224", MathStyle::Operator}},
        {L"parallel", {L"\u2225", MathStyle::Operator}},
        {L"nparallel", {L"\u2226", MathStyle::Operator}},
        {L"perp", {L"\u22A5", MathStyle::Operator}},
        {L"models", {L"\u22A8", MathStyle::Operator}},
        {L"vdash", {L"\u22A2", MathStyle::Operator}},
        {L"vDash", {L"\u22A8", MathStyle::Operator}},
        {L"nvdash", {L"\u22AC", MathStyle::Operator}},
        {L"nvDash", {L"\u22AD", MathStyle::Operator}},
        {L"dashv", {L"\u22A3", MathStyle::Operator}},
        {L"coloneqq", {L"\u2254", MathStyle::Operator}},

        {L"to", {L"\u2192", MathStyle::Operator}},
        {L"rightarrow", {L"\u2192", MathStyle::Operator}},
        {L"longrightarrow", {L"\u27F6", MathStyle::Operator}},
        {L"twoheadrightarrow", {L"\u21A0", MathStyle::Operator}},
        {L"leftarrow", {L"\u2190", MathStyle::Operator}},
        {L"longleftarrow", {L"\u27F5", MathStyle::Operator}},
        {L"gets", {L"\u2190", MathStyle::Operator}},
        {L"leftrightarrow", {L"\u2194", MathStyle::Operator}},
        {L"longleftrightarrow", {L"\u27F7", MathStyle::Operator}},
        {L"Rightarrow", {L"\u21D2", MathStyle::Operator}},
        {L"Longrightarrow", {L"\u27F9", MathStyle::Operator}},
        {L"implies", {L"\u27F9", MathStyle::Operator}},
        {L"Leftarrow", {L"\u21D0", MathStyle::Operator}},
        {L"Longleftarrow", {L"\u27F8", MathStyle::Operator}},
        {L"impliedby", {L"\u27F8", MathStyle::Operator}},
        {L"Leftrightarrow", {L"\u21D4", MathStyle::Operator}},
        {L"Longleftrightarrow", {L"\u27FA", MathStyle::Operator}},
        {L"iff", {L"\u27FA", MathStyle::Operator}},
        {L"mapsto", {L"\u21A6", MathStyle::Operator}},
        {L"longmapsto", {L"\u27FC", MathStyle::Operator}},
        {L"uparrow", {L"\u2191", MathStyle::Operator}},
        {L"downarrow", {L"\u2193", MathStyle::Operator}},
        {L"updownarrow", {L"\u2195", MathStyle::Operator}},
        {L"Uparrow", {L"\u21D1", MathStyle::Operator}},
        {L"Downarrow", {L"\u21D3", MathStyle::Operator}},
        {L"Updownarrow", {L"\u21D5", MathStyle::Operator}},
        {L"nearrow", {L"\u2197", MathStyle::Operator}},
        {L"searrow", {L"\u2198", MathStyle::Operator}},
        {L"swarrow", {L"\u2199", MathStyle::Operator}},
        {L"nwarrow", {L"\u2196", MathStyle::Operator}},
        {L"hookrightarrow", {L"\u21AA", MathStyle::Operator}},
        {L"hookleftarrow", {L"\u21A9", MathStyle::Operator}},
        {L"rightharpoonup", {L"\u21C0", MathStyle::Operator}},
        {L"rightharpoondown", {L"\u21C1", MathStyle::Operator}},
        {L"leftrightharpoons", {L"\u21CB", MathStyle::Operator}},
        {L"rightleftharpoons", {L"\u21CC", MathStyle::Operator}},
        {L"leadsto", {L"\u21DD", MathStyle::Operator}},
        {L"rightsquigarrow", {L"\u21DD", MathStyle::Operator}},
        {L"nrightarrow", {L"\u219B", MathStyle::Operator}},
        {L"nRightarrow", {L"\u21CF", MathStyle::Operator}},

        {L"infty", {L"\u221E", MathStyle::Roman}},
        {L"partial", {L"\u2202", MathStyle::Italic}},
        {L"nabla", {L"\u2207", MathStyle::Roman}},
        {L"forall", {L"\u2200", MathStyle::Roman}},
        {L"exists", {L"\u2203", MathStyle::Roman}},
        {L"nexists", {L"\u2204", MathStyle::Roman}},
        {L"emptyset", {L"\u2205", MathStyle::Roman}},
        {L"varnothing", {L"\u2205", MathStyle::Roman}},
        {L"neg", {L"\u00AC", MathStyle::Roman}},
        {L"lnot", {L"\u00AC", MathStyle::Roman}},
        {L"top", {L"\u22A4", MathStyle::Roman}},
        {L"bot", {L"\u22A5", MathStyle::Roman}},
        {L"angle", {L"\u2220", MathStyle::Roman}},
        {L"triangle", {L"\u25B3", MathStyle::Roman}},
        {L"square", {L"\u25A1", MathStyle::Roman}},
        {L"blacksquare", {L"\u25A0", MathStyle::Roman}},
        {L"Box", {L"\u25A1", MathStyle::Roman}},
        {L"Diamond", {L"\u25C7", MathStyle::Roman}},
        {L"lozenge", {L"\u25CA", MathStyle::Roman}},
        {L"diamond", {L"\u22C4", MathStyle::Operator}},
        {L"surd", {L"\u221A", MathStyle::Roman}},
        {L"degree", {L"\u00B0", MathStyle::Roman}},
        {L"prime", {L"\u2032", MathStyle::Roman}},
        {L"imath", {L"\u0131", MathStyle::Italic}},
        {L"jmath", {L"\u0237", MathStyle::Italic}},
        {L"hbar", {L"\u210F", MathStyle::Italic}},
        {L"hslash", {L"\u210F", MathStyle::Italic}},
        {L"ell", {L"\u2113", MathStyle::Italic}},
        {L"wp", {L"\u2118", MathStyle::Roman}},
        {L"Re", {L"\u211C", MathStyle::Roman}},
        {L"Im", {L"\u2111", MathStyle::Roman}},
        {L"aleph", {L"\u2135", MathStyle::Roman}},
        {L"complement", {L"\u2201", MathStyle::Roman}},
        {L"varkappa", {L"\u03F0", MathStyle::Italic}},
        {L"flat", {L"\u266D", MathStyle::Roman}},
        {L"natural", {L"\u266E", MathStyle::Roman}},
        {L"sharp", {L"\u266F", MathStyle::Roman}},
        {L"clubsuit", {L"\u2663", MathStyle::Roman}},
        {L"diamondsuit", {L"\u2662", MathStyle::Roman}},
        {L"heartsuit", {L"\u2661", MathStyle::Roman}},
        {L"spadesuit", {L"\u2660", MathStyle::Roman}},
        {L"therefore", {L"\u2234", MathStyle::Operator}},
        {L"because", {L"\u2235", MathStyle::Operator}},
        {L"dots", {L"\u2026", MathStyle::Roman}},
        {L"ldots", {L"\u2026", MathStyle::Roman}},
        {L"dotsc", {L"\u2026", MathStyle::Roman}},
        {L"dotso", {L"\u2026", MathStyle::Roman}},
        {L"cdots", {L"\u22EF", MathStyle::Roman}},
        {L"dotsb", {L"\u22EF", MathStyle::Roman}},
        {L"dotsm", {L"\u22EF", MathStyle::Roman}},
        {L"dotsi", {L"\u22EF", MathStyle::Roman}},
        {L"vdots", {L"\u22EE", MathStyle::Roman}},
        {L"ddots", {L"\u22F1", MathStyle::Roman}},
        {L"langle", {L"\u27E8", MathStyle::Roman}},
        {L"rangle", {L"\u27E9", MathStyle::Roman}},
        {L"lfloor", {L"\u230A", MathStyle::Roman}},
        {L"rfloor", {L"\u230B", MathStyle::Roman}},
        {L"lceil", {L"\u2308", MathStyle::Roman}},
        {L"rceil", {L"\u2309", MathStyle::Roman}},
        {L"lbrace", {L"{", MathStyle::Roman}},
        {L"rbrace", {L"}", MathStyle::Roman}},
        {L"lbrack", {L"[", MathStyle::Roman}},
        {L"rbrack", {L"]", MathStyle::Roman}},
        {L"vert", {L"|", MathStyle::Roman}},
        {L"lvert", {L"|", MathStyle::Roman}},
        {L"rvert", {L"|", MathStyle::Roman}},
        {L"Vert", {L"\u2016", MathStyle::Roman}},
        {L"lVert", {L"\u2016", MathStyle::Roman}},
        {L"rVert", {L"\u2016", MathStyle::Roman}},
        {L"backslash", {L"\\", MathStyle::Roman}},
        {L"checkmark", {L"\u2713", MathStyle::Roman}},
        {L"colon", {L":", MathStyle::Punct}},
    };
    return kMap;
}

// Static lookup table of standard named math operators; bool value is true
// when display-style limits stack above/below (e.g. \lim, \max, \argmin).
const std::unordered_map<std::wstring_view, bool>& operatorNameTable() {
    static const std::unordered_map<std::wstring_view, bool> kOps = {
        {L"sin", false}, {L"cos", false}, {L"tan", false}, {L"cot", false},
        {L"sec", false}, {L"csc", false}, {L"arcsin", false}, {L"arccos", false},
        {L"arctan", false}, {L"arccot", false}, {L"arcsec", false}, {L"arccsc", false},
        {L"sinh", false}, {L"cosh", false}, {L"tanh", false}, {L"coth", false},
        {L"sech", false}, {L"csch", false}, {L"sgn", false},
        {L"log", false}, {L"ln", false}, {L"lg", false},
        {L"exp", false}, {L"arg", false}, {L"deg", false}, {L"dim", false},
        {L"hom", false}, {L"ker", false},
        {L"lcm", false}, {L"rank", false}, {L"tr", false}, {L"Tr", false},
        {L"diag", false}, {L"Var", false}, {L"Cov", false},
        {L"lim", true}, {L"limsup", true}, {L"liminf", true}, {L"sup", true},
        {L"inf", true}, {L"max", true}, {L"min", true}, {L"det", true},
        {L"gcd", true}, {L"Pr", true}, {L"argmax", true}, {L"argmin", true},
    };
    return kOps;
}

bool isAsciiAlphaWide(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

// ----------------------------------------------------------------------------
// [SECTION:LATEX_LEXER_UTILITIES] LatexParser readers, length units, style propagation, and text mode
// ----------------------------------------------------------------------------

// Recursive-descent parser converting UTF-16 LaTeX math into a MathNode tree.
class LatexParser {
public:
    explicit LatexParser(std::wstring_view src, int initialDepth = 0)
        : src_(src), initialDepth_(initialDepth) {}

    MathNode parseTopLevel() {
        return parseSequence(L"", false, initialDepth_);
    }

private:
    static constexpr int kMaxDepth = 64;
    std::wstring_view src_;
    size_t pos_ = 0;
    int initialDepth_ = 0;

    bool eof() const { return pos_ >= src_.size(); }
    wchar_t peek(size_t offset = 0) const { return pos_ + offset < src_.size() ? src_[pos_ + offset] : L'\0'; }

    bool matchesCommandAt(std::wstring_view cmdWithSlash) const {
        if (pos_ + cmdWithSlash.size() > src_.size()) return false;
        if (src_.compare(pos_, cmdWithSlash.size(), cmdWithSlash) != 0) return false;
        const size_t after = pos_ + cmdWithSlash.size();
        return after >= src_.size() || !isAsciiAlphaWide(src_[after]);
    }

    void skipSpaces() {
        while (pos_ < src_.size()) {
            const wchar_t c = src_[pos_];
            if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') {
                ++pos_;
            } else if (c == L'%') {
                while (pos_ < src_.size() && src_[pos_] != L'\n') ++pos_;
            } else {
                break;
            }
        }
    }

    // Consumes an optional "*" page-break suppressor and optional row-spacing
    // argument after "\\" (e.g. "\\*[6pt]") only when the bracket payload is a
    // valid signed dimension with TeX unit.
    void skipOptionalRowSpacing() {
        if (!eof() && src_[pos_] == L'*') ++pos_;
        size_t p = pos_;
        while (p < src_.size() && (src_[p] == L' ' || src_[p] == L'\t')) ++p;
        if (p >= src_.size() || src_[p] != L'[') return;
        const size_t rb = src_.find(L']', p + 1);
        if (rb == std::wstring_view::npos || rb - p > 32) return;

        std::wstring_view spec = src_.substr(p + 1, rb - (p + 1));
        while (!spec.empty() && (spec.front() == L' ' || spec.front() == L'\t')) spec.remove_prefix(1);
        while (!spec.empty() && (spec.back() == L' ' || spec.back() == L'\t')) spec.remove_suffix(1);
        if (spec.empty()) return;

        size_t i = 0;
        if (spec[i] == L'+' || spec[i] == L'-') ++i;
        bool hasIntDigits = false;
        while (i < spec.size() && spec[i] >= L'0' && spec[i] <= L'9') {
            hasIntDigits = true;
            ++i;
        }
        bool hasFracDigits = false;
        if (i < spec.size() && spec[i] == L'.') {
            ++i;
            while (i < spec.size() && spec[i] >= L'0' && spec[i] <= L'9') {
                hasFracDigits = true;
                ++i;
            }
        }
        if (!hasIntDigits && !hasFracDigits) return;

        while (i < spec.size() && (spec[i] == L' ' || spec[i] == L'\t')) ++i;
        const std::wstring_view unit = spec.substr(i);
        static constexpr std::wstring_view kUnits[] = {
            L"pt", L"em", L"ex", L"mm", L"cm", L"in", L"px", L"mu", L"bp", L"sp", L"pc", L"dd", L"cc"
        };
        bool unitValid = false;
        for (auto u : kUnits) {
            if (unit == u) { unitValid = true; break; }
        }
        if (unitValid) {
            pos_ = rb + 1;
        }
    }

    std::wstring readOneCodePoint() {
        if (eof()) return {};
        const wchar_t hi = src_[pos_++];
        if (hi >= 0xD800 && hi <= 0xDBFF && !eof()) {
            const wchar_t lo = src_[pos_];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                ++pos_;
                return std::wstring{hi, lo};
            }
        }
        return std::wstring(1, hi);
    }

    std::wstring readCommandName() {
        if (eof() || src_[pos_] != L'\\') return {};
        ++pos_;
        if (eof()) return L"\\";
        const wchar_t c = src_[pos_];
        if (isAsciiAlphaWide(c)) {
            size_t start = pos_;
            while (pos_ < src_.size() && isAsciiAlphaWide(src_[pos_])) {
                ++pos_;
            }
            const std::wstring_view base = src_.substr(start, pos_ - start);
            if (pos_ < src_.size() && src_[pos_] == L'*' &&
                (base == L"operatorname" || base == L"hspace" || base == L"tag")) {
                ++pos_;
            }
            return std::wstring(src_.substr(start, pos_ - start));
        }
        return readOneCodePoint();
    }

    std::wstring readBracedRawText() {
        skipSpaces();
        if (eof()) return {};
        if (src_[pos_] != L'{') {
            return readOneCodePoint();
        }
        ++pos_;
        std::wstring out;
        int depth = 1;
        while (!eof() && depth > 0) {
            const wchar_t c = src_[pos_++];
            if (c == L'\\' && !eof()) {
                const wchar_t nx = src_[pos_];
                if (nx == L'\\' || nx == L'{' || nx == L'}' || nx == L'%' || nx == L'$' || nx == L'&' || nx == L'#' || nx == L'_') {
                    out.push_back(nx);
                    ++pos_;
                    continue;
                }
            }
            if (c == L'{') {
                ++depth;
                out.push_back(c);
            } else if (c == L'}') {
                --depth;
                if (depth > 0) out.push_back(c);
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

    std::wstring readDelimiter() {
        skipSpaces();
        if (eof()) return {};
        const wchar_t c = src_[pos_];
        if (c == L'.') { ++pos_; return {}; }
        if (c == L'(' || c == L')' || c == L'[' || c == L']' || c == L'|' || c == L'/') {
            ++pos_;
            return std::wstring(1, c);
        }
        if (c == L'<') { ++pos_; return L"\u27E8"; }
        if (c == L'>') { ++pos_; return L"\u27E9"; }
        if (c == L'\\') {
            const std::wstring cmd = readCommandName();
            if (cmd == L"{" || cmd == L"lbrace") return L"{";
            if (cmd == L"}" || cmd == L"rbrace") return L"}";
            if (cmd == L"lbrack") return L"[";
            if (cmd == L"rbrack") return L"]";
            if (cmd == L"|" || cmd == L"Vert" || cmd == L"lVert" || cmd == L"rVert") return L"\u2016";
            if (cmd == L"vert" || cmd == L"lvert" || cmd == L"rvert") return L"|";
            if (cmd == L"langle") return L"\u27E8";
            if (cmd == L"rangle") return L"\u27E9";
            if (cmd == L"lfloor") return L"\u230A";
            if (cmd == L"rfloor") return L"\u230B";
            if (cmd == L"lceil") return L"\u2308";
            if (cmd == L"rceil") return L"\u2309";
            if (cmd == L"backslash") return L"\\";
            if (cmd == L"uparrow") return L"\u2191";
            if (cmd == L"downarrow") return L"\u2193";
            if (cmd == L"updownarrow") return L"\u2195";
            if (cmd == L"Uparrow") return L"\u21D1";
            if (cmd == L"Downarrow") return L"\u21D3";
            if (cmd == L"Updownarrow") return L"\u21D5";
            return cmd;
        }
        return readOneCodePoint();
    }

    std::wstring readDimensionRaw() {
        skipSpaces();
        if (eof()) return {};
        if (src_[pos_] == L'{') return readBracedRawText();
        const size_t start = pos_;
        if (src_[pos_] == L'+' || src_[pos_] == L'-') ++pos_;
        while (!eof() && ((src_[pos_] >= L'0' && src_[pos_] <= L'9') || src_[pos_] == L'.')) ++pos_;
        while (!eof() && (src_[pos_] == L' ' || src_[pos_] == L'\t')) ++pos_;
        while (!eof() && isAsciiAlphaWide(src_[pos_])) ++pos_;
        return std::wstring(src_.substr(start, pos_ - start));
    }

    // Converts TeX length units (em, ex, mu, pt, px, mm, cm, in) to em units,
    // clamped to [-4, 20] em to prevent pathological spacing offsets.
    static float parseLengthToEm(std::wstring_view raw) {
        while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) raw.remove_prefix(1);
        while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t')) raw.remove_suffix(1);
        if (raw.empty()) return 0.40f;

        size_t i = 0;
        float sign = 1.0f;
        if (raw[i] == L'+') { ++i; }
        else if (raw[i] == L'-') { sign = -1.0f; ++i; }

        double num = 0.0;
        bool hasDigits = false;
        while (i < raw.size() && raw[i] >= L'0' && raw[i] <= L'9') {
            hasDigits = true;
            num = num * 10.0 + (raw[i] - L'0');
            ++i;
        }
        if (i < raw.size() && raw[i] == L'.') {
            ++i;
            double frac = 0.1;
            while (i < raw.size() && raw[i] >= L'0' && raw[i] <= L'9') {
                hasDigits = true;
                num += (raw[i] - L'0') * frac;
                frac *= 0.1;
                ++i;
            }
        }
        if (!hasDigits) return 0.40f;

        while (i < raw.size() && (raw[i] == L' ' || raw[i] == L'\t')) ++i;
        const std::wstring_view unit = raw.substr(i);
        const float val = sign * static_cast<float>(num);
        float em = 0.40f;
        if (unit == L"em") em = val;
        else if (unit == L"ex") em = val * 0.48f;
        else if (unit == L"mu") em = val / 18.0f;
        else if (unit == L"pt" || unit == L"bp") em = val / 11.0f;
        else if (unit == L"pc") em = val * 1.1f;
        else if (unit == L"px") em = val / 16.0f;
        else if (unit == L"mm") em = val * 0.28f;
        else if (unit == L"cm") em = val * 2.8f;
        else if (unit == L"in") em = val * 7.2f;
        else if (unit.empty()) em = val;
        return std::clamp(em, -4.0f, 20.0f);
    }

    std::wstring parseOperatorNameText() {
        const std::wstring raw = readBracedRawText();
        std::wstring out;
        out.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == L'\\' && i + 1 < raw.size()) {
                const wchar_t nx = raw[i + 1];
                if (nx == L',') { out.push_back(L'\u2009'); ++i; continue; }
                if (nx == L':') { out.push_back(L'\u2005'); ++i; continue; }
                if (nx == L';') { out.push_back(L'\u2004'); ++i; continue; }
                if (nx == L' ') { out.push_back(L' '); ++i; continue; }
                if (nx == L'!') { ++i; continue; }
                if (isAsciiAlphaWide(nx)) {
                    size_t j = i + 1;
                    while (j < raw.size() && isAsciiAlphaWide(raw[j])) ++j;
                    const std::wstring_view sub = std::wstring_view(raw).substr(i + 1, j - (i + 1));
                    const auto& syms = symbolTable();
                    if (auto it = syms.find(sub); it != syms.end()) {
                        out.append(it->second.glyph);
                    } else {
                        out.append(sub);
                    }
                    i = j - 1;
                    continue;
                }
                out.push_back(nx);
                ++i;
                continue;
            }
            out.push_back(raw[i]);
        }
        return out;
    }

    // Propagates style commands (\mathbf, \mathbb, etc.) recursively while
    // preserving Operator/Punct/BigOp spacing classes (setting forceBold only),
    // and respecting explicit inner style/text scopes and recursion depth.
    void applyStyleRecursive(MathNode& node, MathStyle style, int depth = 0) {
        if (depth >= kMaxDepth || node.isTextMode || node.explicitStyle) return;
        if (node.kind == MathNodeKind::Text) {
            if (node.style == MathStyle::Operator || node.style == MathStyle::Punct || node.style == MathStyle::BigOp) {
                if (style == MathStyle::Bold || style == MathStyle::BoldItalic) {
                    node.forceBold = true;
                }
                return;
            }
            if (style == MathStyle::Blackboard || style == MathStyle::Calligraphic || style == MathStyle::Fraktur) {
                std::wstring mapped;
                for (wchar_t ch : node.text) mapped += mapMathAlpha(ch, style);
                node.text = std::move(mapped);
                node.style = MathStyle::Roman;
            } else if (style == MathStyle::BoldItalic) {
                node.style = (node.style == MathStyle::Roman) ? MathStyle::Bold : MathStyle::BoldItalic;
            } else {
                node.style = style;
            }
            return;
        }
        for (auto& ch : node.children) applyStyleRecursive(ch, style, depth + 1);
        for (auto& row : node.rows) {
            for (auto& cell : row) applyStyleRecursive(cell, style, depth + 1);
        }
    }

    MathNode makeText(std::wstring text, MathStyle style, bool integralLike = false) {
        MathNode n{};
        n.kind = MathNodeKind::Text;
        n.text = std::move(text);
        n.style = style;
        n.isIntegralLike = integralLike;
        return n;
    }

    MathNode makeSpace(float em) {
        MathNode n{};
        n.kind = MathNodeKind::Space;
        n.spaceEm = em;
        return n;
    }

    MathNode parseRequiredArg(int depth, bool inMatrixCell = false) {
        skipSpaces();
        if (eof() || depth >= kMaxDepth) return MathNode{};
        if (src_[pos_] == L'{') {
            ++pos_;
            MathNode inner = parseSequence(L"}", false, depth);
            if (!eof() && src_[pos_] == L'}') ++pos_;
            return inner;
        }
        return parseAtom(depth, true, inMatrixCell);
    }

    MathNode parseOptionalBracketArg(int depth) {
        skipSpaces();
        if (eof() || src_[pos_] != L'[' || depth >= kMaxDepth) return MathNode{};
        ++pos_;
        MathNode inner = parseSequence(L"]", false, depth);
        if (!eof() && src_[pos_] == L']') ++pos_;
        return inner;
    }

    // Parses text-mode arguments (\text, \textbf, \textit, \texttt, \mbox),
    // preserving spaces and supporting nested inline $...$ math escapes.
    MathNode parseTextModeArg(MathStyle baseStyle, int depth) {
        skipSpaces();
        if (eof() || depth >= kMaxDepth) return MathNode{};
        if (src_[pos_] != L'{') {
            MathNode leaf = (src_[pos_] == L'\\')
                ? makeText(readCommandName(), baseStyle)
                : makeText(readOneCodePoint(), baseStyle);
            leaf.isTextMode = true;
            return leaf;
        }
        ++pos_;
        MathNode row{};
        row.kind = MathNodeKind::Row;
        row.isTextMode = true;
        std::wstring buf;
        auto flushBuf = [&]() {
            if (!buf.empty()) {
                MathNode leaf = makeText(std::move(buf), baseStyle);
                leaf.isTextMode = true;
                row.children.push_back(std::move(leaf));
                buf.clear();
            }
        };

        while (!eof()) {
            const wchar_t c = src_[pos_];
            if (c == L'}') {
                ++pos_;
                break;
            }
            if (c == L'{') {
                flushBuf();
                if (depth + 1 >= kMaxDepth) {
                    ++pos_;
                    continue;
                }
                const size_t beforePos = pos_;
                MathNode inner = parseTextModeArg(baseStyle, depth + 1);
                if (!inner.isEmpty()) row.children.push_back(std::move(inner));
                if (pos_ == beforePos) ++pos_;
                continue;
            }
            if (c == L'$') {
                size_t j = pos_ + 1;
                int bdepth = 0;
                size_t closeAt = std::wstring_view::npos;
                while (j < src_.size()) {
                    if (src_[j] == L'\\' && j + 1 < src_.size()) {
                        j += 2;
                        continue;
                    }
                    if (src_[j] == L'{') ++bdepth;
                    else if (src_[j] == L'}') {
                        if (bdepth == 0) break;
                        --bdepth;
                    } else if (src_[j] == L'$' && bdepth == 0) {
                        closeAt = j;
                        break;
                    }
                    ++j;
                }
                if (closeAt != std::wstring_view::npos) {
                    flushBuf();
                    const std::wstring_view mathSlice = src_.substr(pos_ + 1, closeAt - (pos_ + 1));
                    LatexParser subParser(mathSlice, depth + 1);
                    MathNode m = subParser.parseTopLevel();
                    if (!m.isEmpty()) row.children.push_back(std::move(m));
                    pos_ = closeAt + 1;
                    continue;
                }
                buf.push_back(c);
                ++pos_;
                continue;
            }
            if (c == L'~') {
                flushBuf();
                row.children.push_back(makeSpace(0.33f));
                ++pos_;
                continue;
            }
            if (c == L'\\') {
                const std::wstring cmd = readCommandName();
                if (cmd == L",") { flushBuf(); row.children.push_back(makeSpace(0.17f)); continue; }
                if (cmd == L":") { flushBuf(); row.children.push_back(makeSpace(0.22f)); continue; }
                if (cmd == L";") { flushBuf(); row.children.push_back(makeSpace(0.28f)); continue; }
                if (cmd == L"!") { flushBuf(); row.children.push_back(makeSpace(-0.14f)); continue; }
                if (cmd == L" ") { buf.push_back(L' '); continue; }
                if (cmd == L"quad") { flushBuf(); row.children.push_back(makeSpace(0.90f)); continue; }
                if (cmd == L"qquad") { flushBuf(); row.children.push_back(makeSpace(1.80f)); continue; }
                if (cmd == L"{" || cmd == L"}" || cmd == L"%" || cmd == L"$" || cmd == L"&" || cmd == L"#" || cmd == L"_" || cmd == L"-") {
                    buf.append(cmd);
                    continue;
                }
                if (cmd == L"textbf") {
                    flushBuf();
                    MathNode inner = parseTextModeArg(MathStyle::Bold, depth + 1);
                    if (!inner.isEmpty()) row.children.push_back(std::move(inner));
                    continue;
                }
                if (cmd == L"textit") {
                    flushBuf();
                    MathNode inner = parseTextModeArg(MathStyle::Italic, depth + 1);
                    if (!inner.isEmpty()) row.children.push_back(std::move(inner));
                    continue;
                }
                if (cmd == L"texttt") {
                    flushBuf();
                    MathNode inner = parseTextModeArg(MathStyle::Mono, depth + 1);
                    if (!inner.isEmpty()) row.children.push_back(std::move(inner));
                    continue;
                }
                if (cmd == L"textrm" || cmd == L"text" || cmd == L"mbox") {
                    flushBuf();
                    MathNode inner = parseTextModeArg(MathStyle::Roman, depth + 1);
                    if (!inner.isEmpty()) row.children.push_back(std::move(inner));
                    continue;
                }
                if (cmd == L"emph") {
                    flushBuf();
                    const MathStyle emp = (baseStyle == MathStyle::Italic) ? MathStyle::Roman : MathStyle::Italic;
                    MathNode inner = parseTextModeArg(emp, depth + 1);
                    if (!inner.isEmpty()) row.children.push_back(std::move(inner));
                    continue;
                }
                if (cmd == L"textbackslash") { buf.push_back(L'\\'); continue; }
                if (cmd == L"dots" || cmd == L"ldots") { buf.push_back(L'\u2026'); continue; }
                buf.append(cmd);
                continue;
            }
            if (c == L'\r' || c == L'\n' || c == L'\t') {
                if (c == L'\r' && peek(1) == L'\n') ++pos_;
                if (buf.empty() || buf.back() != L' ') buf.push_back(L' ');
                ++pos_;
                continue;
            }
            buf.append(readOneCodePoint());
        }
        flushBuf();
        if (row.children.empty()) {
            MathNode emptyLeaf = makeText(L"", baseStyle);
            emptyLeaf.isTextMode = true;
            return emptyLeaf;
        }
        if (row.children.size() == 1) {
            row.children[0].isTextMode = true;
            return std::move(row.children[0]);
        }
        return row;
    }

    // ------------------------------------------------------------------------
    // [SECTION:LATEX_ENVIRONMENTS] Matrix, array, cases, and alignment environment parser
    // ------------------------------------------------------------------------

    void skipOptionalPlacementSpec() {
        skipSpaces();
        if (pos_ + 2 < src_.size() && src_[pos_] == L'[' && src_[pos_ + 2] == L']') {
            const wchar_t ch = src_[pos_ + 1];
            if (ch == L't' || ch == L'b' || ch == L'c') pos_ += 3;
        }
    }

    static bool isStarredMatrixEnv(std::wstring_view envName) {
        return envName == L"pmatrix*" || envName == L"bmatrix*" || envName == L"Bmatrix*" ||
               envName == L"vmatrix*" || envName == L"Vmatrix*" || envName == L"matrix*";
    }

    MathNode parseEnvironment(const std::wstring& envName, int depth) {
        std::string colAligns;
        char starAlign = '\0';
        if (envName == L"array") {
            skipOptionalPlacementSpec();
            const std::wstring spec = readBracedRawText();
            for (wchar_t ch : spec) {
                if (ch == L'l' || ch == L'c' || ch == L'r') colAligns.push_back(static_cast<char>(ch));
            }
        } else if (envName == L"subarray") {
            const std::wstring spec = readBracedRawText();
            for (wchar_t ch : spec) {
                if (ch == L'l' || ch == L'c' || ch == L'r') { starAlign = static_cast<char>(ch); break; }
            }
        } else if (envName == L"aligned" || envName == L"gathered") {
            skipOptionalPlacementSpec();
        } else if (envName == L"alignat" || envName == L"alignat*" || envName == L"alignedat") {
            skipOptionalPlacementSpec();
            (void)readBracedRawText();
            skipOptionalPlacementSpec();
        } else if (isStarredMatrixEnv(envName)) {
            skipSpaces();
            if (pos_ + 2 < src_.size() && src_[pos_] == L'[' && src_[pos_ + 2] == L']') {
                const wchar_t ch = src_[pos_ + 1];
                if (ch == L'l' || ch == L'c' || ch == L'r') {
                    starAlign = static_cast<char>(ch);
                    pos_ += 3;
                }
            }
        }

        MathNode mat{};
        mat.kind = MathNodeKind::Matrix;
        mat.colAligns = std::move(colAligns);
        mat.isSmall = (envName == L"smallmatrix" || envName == L"subarray");
        mat.isCases = (envName == L"cases" || envName == L"dcases" || envName == L"rcases" || envName == L"drcases");
        mat.isAligned = (envName == L"aligned" || envName == L"align" || envName == L"align*" ||
                         envName == L"flalign" || envName == L"flalign*" ||
                         envName == L"alignat" || envName == L"alignat*" || envName == L"alignedat" ||
                         envName == L"split");
        if (envName == L"eqnarray" || envName == L"eqnarray*") {
            mat.colAligns = "rcl";
        }

        if (envName == L"dcases" || envName == L"drcases") {
            mat.displayOverride = 1;
        } else if (!mat.isAligned && envName != L"gather" && envName != L"gather*" &&
                   envName != L"gathered" && envName != L"multline" && envName != L"multline*" &&
                   envName != L"equation" && envName != L"equation*" &&
                   envName != L"eqnarray" && envName != L"eqnarray*") {
            mat.displayOverride = 0;
        }

        if (envName == L"pmatrix" || envName == L"pmatrix*") { mat.leftDelim = L"("; mat.rightDelim = L")"; }
        else if (envName == L"bmatrix" || envName == L"bmatrix*") { mat.leftDelim = L"["; mat.rightDelim = L"]"; }
        else if (envName == L"Bmatrix" || envName == L"Bmatrix*") { mat.leftDelim = L"{"; mat.rightDelim = L"}"; }
        else if (envName == L"vmatrix" || envName == L"vmatrix*") { mat.leftDelim = L"|"; mat.rightDelim = L"|"; }
        else if (envName == L"Vmatrix" || envName == L"Vmatrix*") { mat.leftDelim = L"\u2016"; mat.rightDelim = L"\u2016"; }
        else if (envName == L"cases" || envName == L"dcases") { mat.leftDelim = L"{"; mat.rightDelim = L""; }
        else if (envName == L"rcases" || envName == L"drcases") { mat.leftDelim = L""; mat.rightDelim = L"}"; }

        std::vector<MathNode> currentRow;
        while (!eof() && depth < kMaxDepth) {
            MathNode cell = parseSequence(L"", true, depth);
            currentRow.push_back(std::move(cell));

            if (eof()) break;
            if (src_[pos_] == L'&') {
                ++pos_;
                continue;
            }
            if (src_[pos_] == L'\\' && pos_ + 1 < src_.size() && src_[pos_ + 1] == L'\\') {
                pos_ += 2;
                skipOptionalRowSpacing();
                mat.rows.push_back(std::move(currentRow));
                currentRow.clear();
                continue;
            }
            if (matchesCommandAt(L"\\end")) {
                pos_ += 4;
                (void)readBracedRawText();
                break;
            }
            ++pos_;
        }

        if (!currentRow.empty()) {
            bool allEmpty = true;
            for (const auto& c : currentRow) {
                if (!c.isEmpty()) { allEmpty = false; break; }
            }
            if (!allEmpty || mat.rows.empty()) {
                mat.rows.push_back(std::move(currentRow));
            }
        }
        if (starAlign != '\0') {
            size_t maxCols = 0;
            for (const auto& r : mat.rows) maxCols = std::max(maxCols, r.size());
            if (maxCols > 0) mat.colAligns.assign(maxCols, starAlign);
        }
        return mat;
    }

    // ------------------------------------------------------------------------
    // [SECTION:LATEX_ATOM_PARSER] Command dispatch for spaces, fractions, radicals, delimiters, accents, styles
    // ------------------------------------------------------------------------

    // Parses one braced group, backslash command, number, operator, variable,
    // or literal token. singleToken=true restricts numbers/primes to one char
    // (required for unbraced script/fraction arguments like \frac12 or x^12).
    MathNode parseAtom(int depth, bool singleToken = false, bool inMatrixCell = false) {
        skipSpaces();
        if (eof() || depth >= kMaxDepth) return MathNode{};

        const wchar_t c = src_[pos_];
        if (singleToken) {
            if (c == L'}' || matchesCommandAt(L"\\right")) return MathNode{};
            if (inMatrixCell && (c == L'&' ||
                                 (c == L'\\' && pos_ + 1 < src_.size() && src_[pos_ + 1] == L'\\') ||
                                 matchesCommandAt(L"\\end"))) {
                return MathNode{};
            }
        }

        if (c == L'{') {
            ++pos_;
            MathNode inner = parseSequence(L"}", false, depth + 1);
            if (!eof() && src_[pos_] == L'}') ++pos_;
            return inner;
        }

        if (c == L'\\') {
            const std::wstring cmd = readCommandName();

            if (cmd == L",") return makeSpace(0.17f);
            if (cmd == L":") return makeSpace(0.22f);
            if (cmd == L";") return makeSpace(0.28f);
            if (cmd == L"!") return makeSpace(-0.14f);
            if (cmd == L" " || cmd == L"enspace") return makeSpace(0.35f);
            if (cmd == L"thinspace") return makeSpace(0.17f);
            if (cmd == L"quad") return makeSpace(0.90f);
            if (cmd == L"qquad") return makeSpace(1.80f);
            if (cmd == L"hspace" || cmd == L"hspace*" || cmd == L"kern" || cmd == L"mkern") {
                return makeSpace(parseLengthToEm(readDimensionRaw()));
            }

            if (cmd == L"{" || cmd == L"}" || cmd == L"%" || cmd == L"$" || cmd == L"&" || cmd == L"#" || cmd == L"_") {
                return makeText(cmd, MathStyle::Roman);
            }
            if (cmd == L"|") return makeText(L"\u2016", MathStyle::Roman);

            if (cmd == L"frac" || cmd == L"dfrac" || cmd == L"tfrac" || cmd == L"cfrac") {
                if (cmd == L"cfrac") {
                    skipSpaces();
                    if (pos_ + 2 < src_.size() && src_[pos_] == L'[' && src_[pos_ + 2] == L']' &&
                        (src_[pos_ + 1] == L'l' || src_[pos_ + 1] == L'r' || src_[pos_ + 1] == L'c')) {
                        pos_ += 3;
                    }
                }
                MathNode n{};
                n.kind = MathNodeKind::Frac;
                n.hasBar = true;
                n.displayOverride = (cmd == L"dfrac" || cmd == L"cfrac") ? 1 : (cmd == L"tfrac" ? 0 : -1);
                n.children.push_back(parseRequiredArg(depth + 1, inMatrixCell));
                n.children.push_back(parseRequiredArg(depth + 1, inMatrixCell));
                return n;
            }
            if (cmd == L"binom" || cmd == L"dbinom" || cmd == L"tbinom") {
                MathNode frac{};
                frac.kind = MathNodeKind::Frac;
                frac.hasBar = false;
                frac.displayOverride = (cmd == L"dbinom") ? 1 : (cmd == L"tbinom" ? 0 : -1);
                frac.children.push_back(parseRequiredArg(depth + 1, inMatrixCell));
                frac.children.push_back(parseRequiredArg(depth + 1, inMatrixCell));
                MathNode del{};
                del.kind = MathNodeKind::Delimited;
                del.leftDelim = L"(";
                del.rightDelim = L")";
                del.children.push_back(std::move(frac));
                return del;
            }

            if (cmd == L"sqrt") {
                MathNode n{};
                n.kind = MathNodeKind::Sqrt;
                MathNode idx = parseOptionalBracketArg(depth + 1);
                MathNode rad = parseRequiredArg(depth + 1, inMatrixCell);
                n.children.push_back(std::move(rad));
                if (!idx.isEmpty()) n.children.push_back(std::move(idx));
                return n;
            }

            if (cmd == L"left") {
                MathNode n{};
                n.kind = MathNodeKind::Delimited;
                n.leftDelim = readDelimiter();
                n.children.push_back(parseSequence(L"\\right", inMatrixCell, depth + 1));
                if (matchesCommandAt(L"\\right")) {
                    pos_ += 6;
                    n.rightDelim = readDelimiter();
                }
                return n;
            }
            if (cmd == L"right") {
                const std::wstring d = readDelimiter();
                return d.empty() ? MathNode{} : makeText(d, MathStyle::Roman);
            }
            if (cmd == L"middle") {
                const std::wstring d = readDelimiter();
                if (d.empty()) return MathNode{};
                MathNode n = makeText(d, MathStyle::Operator);
                n.isMiddleDelim = true;
                return n;
            }
            {
                float bigScale = 0.0f;
                bool isMid = false;
                if (cmd == L"big" || cmd == L"bigl" || cmd == L"bigr" || cmd == L"bigm") {
                    bigScale = 1.25f;
                    isMid = (cmd == L"bigm");
                } else if (cmd == L"Big" || cmd == L"Bigl" || cmd == L"Bigr" || cmd == L"Bigm") {
                    bigScale = 1.75f;
                    isMid = (cmd == L"Bigm");
                } else if (cmd == L"bigg" || cmd == L"biggl" || cmd == L"biggr" || cmd == L"biggm") {
                    bigScale = 2.25f;
                    isMid = (cmd == L"biggm");
                } else if (cmd == L"Bigg" || cmd == L"Biggl" || cmd == L"Biggr" || cmd == L"Biggm") {
                    bigScale = 2.75f;
                    isMid = (cmd == L"Biggm");
                }
                if (bigScale > 0.0f) {
                    const std::wstring d = readDelimiter();
                    if (d.empty()) return MathNode{};
                    MathNode n = makeText(d, isMid ? MathStyle::Operator : MathStyle::Roman);
                    n.delimScale = bigScale;
                    return n;
                }
            }

            if (cmd == L"begin") {
                const std::wstring envName = readBracedRawText();
                return parseEnvironment(envName, depth + 1);
            }

            if (cmd == L"substack") {
                MathNode inner = parseRequiredArg(depth + 1, inMatrixCell);
                if (inner.kind == MathNodeKind::Matrix) {
                    inner.isSmall = true;
                }
                return inner;
            }

            if (cmd == L"overset" || cmd == L"stackrel") {
                MathNode over = parseRequiredArg(depth + 1, inMatrixCell);
                MathNode base = parseRequiredArg(depth + 1, inMatrixCell);
                MathNode n{};
                n.kind = MathNodeKind::OverUnder;
                n.children.push_back(std::move(base));
                n.children.push_back(std::move(over));
                n.children.push_back(MathNode{});
                return n;
            }
            if (cmd == L"underset") {
                MathNode under = parseRequiredArg(depth + 1, inMatrixCell);
                MathNode base = parseRequiredArg(depth + 1, inMatrixCell);
                MathNode n{};
                n.kind = MathNodeKind::OverUnder;
                n.children.push_back(std::move(base));
                n.children.push_back(MathNode{});
                n.children.push_back(std::move(under));
                return n;
            }

            if (cmd == L"xrightarrow" || cmd == L"xleftarrow" || cmd == L"xleftrightarrow" ||
                cmd == L"xRightarrow" || cmd == L"xLeftarrow" || cmd == L"xLeftrightarrow") {
                MathNode under = parseOptionalBracketArg(depth + 1);
                MathNode over = parseRequiredArg(depth + 1, inMatrixCell);
                MathNode n{};
                n.kind = MathNodeKind::ExtArrow;
                n.arrowKind = cmd;
                n.children.push_back(std::move(over));
                n.children.push_back(std::move(under));
                return n;
            }

            auto makeAccent = [&](MathAccentKind ak) {
                MathNode n{};
                n.kind = MathNodeKind::Accent;
                n.accent = ak;
                n.children.push_back(parseRequiredArg(depth + 1, inMatrixCell));
                return n;
            };
            if (cmd == L"hat") return makeAccent(MathAccentKind::Hat);
            if (cmd == L"widehat") return makeAccent(MathAccentKind::WideHat);
            if (cmd == L"tilde") return makeAccent(MathAccentKind::Tilde);
            if (cmd == L"widetilde") return makeAccent(MathAccentKind::WideTilde);
            if (cmd == L"bar") return makeAccent(MathAccentKind::Bar);
            if (cmd == L"overline") return makeAccent(MathAccentKind::Overline);
            if (cmd == L"underline") return makeAccent(MathAccentKind::Underline);
            if (cmd == L"vec") return makeAccent(MathAccentKind::Vec);
            if (cmd == L"overrightarrow") return makeAccent(MathAccentKind::OverRightArrow);
            if (cmd == L"overleftarrow") return makeAccent(MathAccentKind::OverLeftArrow);
            if (cmd == L"overleftrightarrow") return makeAccent(MathAccentKind::OverLeftRightArrow);
            if (cmd == L"underrightarrow") return makeAccent(MathAccentKind::UnderRightArrow);
            if (cmd == L"underleftarrow") return makeAccent(MathAccentKind::UnderLeftArrow);
            if (cmd == L"dot") return makeAccent(MathAccentKind::Dot);
            if (cmd == L"ddot") return makeAccent(MathAccentKind::Ddot);
            if (cmd == L"dddot") return makeAccent(MathAccentKind::Dddot);
            if (cmd == L"ddddot") return makeAccent(MathAccentKind::Ddddot);
            if (cmd == L"check") return makeAccent(MathAccentKind::Check);
            if (cmd == L"breve") return makeAccent(MathAccentKind::Breve);
            if (cmd == L"acute") return makeAccent(MathAccentKind::Acute);
            if (cmd == L"grave") return makeAccent(MathAccentKind::Grave);
            if (cmd == L"mathring") return makeAccent(MathAccentKind::MathRing);
            if (cmd == L"overbrace") return makeAccent(MathAccentKind::Overbrace);
            if (cmd == L"underbrace") return makeAccent(MathAccentKind::Underbrace);
            if (cmd == L"cancel") return makeAccent(MathAccentKind::Cancel);
            if (cmd == L"bcancel") return makeAccent(MathAccentKind::BCancel);
            if (cmd == L"xcancel") return makeAccent(MathAccentKind::XCancel);
            if (cmd == L"boxed") return makeAccent(MathAccentKind::Boxed);

            if (cmd == L"operatorname" || cmd == L"operatorname*") {
                MathNode n = makeText(parseOperatorNameText(), (cmd == L"operatorname*") ? MathStyle::BigOp : MathStyle::Roman);
                n.isNamedOp = true;
                return n;
            }
            if (cmd == L"text" || cmd == L"textrm" || cmd == L"mbox") {
                return parseTextModeArg(MathStyle::Roman, depth + 1);
            }
            if (cmd == L"textbf") return parseTextModeArg(MathStyle::Bold, depth + 1);
            if (cmd == L"textit") return parseTextModeArg(MathStyle::Italic, depth + 1);
            if (cmd == L"texttt") return parseTextModeArg(MathStyle::Mono, depth + 1);
            if (cmd == L"mathtt" || cmd == L"tt") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::Mono);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"mathrm" || cmd == L"rm") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::Roman);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"mathbf" || cmd == L"bf") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::Bold);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"boldsymbol" || cmd == L"bm") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::BoldItalic);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"mathit" || cmd == L"it") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::Italic);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"mathsf" || cmd == L"sf") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::Sans);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"mathbb") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::Blackboard);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"mathcal" || cmd == L"mathscr" || cmd == L"cal") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::Calligraphic);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"mathfrak") {
                MathNode arg = parseRequiredArg(depth + 1, inMatrixCell);
                applyStyleRecursive(arg, MathStyle::Fraktur);
                arg.explicitStyle = true;
                return arg;
            }
            if (cmd == L"textcolor" || cmd == L"color") {
                MathNode n{};
                n.kind = MathNodeKind::Color;
                n.colorName = readBracedRawText();
                n.children.push_back(parseRequiredArg(depth + 1, inMatrixCell));
                return n;
            }
            if (cmd == L"phantom" || cmd == L"hphantom" || cmd == L"vphantom") {
                MathNode n{};
                n.kind = MathNodeKind::Phantom;
                n.phantomMode = (cmd == L"hphantom") ? 1 : (cmd == L"vphantom" ? 2 : 0);
                n.children.push_back(parseRequiredArg(depth + 1, inMatrixCell));
                return n;
            }
            if (cmd == L"smash") {
                skipSpaces();
                if (pos_ + 2 < src_.size() && src_[pos_] == L'[' && src_[pos_ + 2] == L']' &&
                    (src_[pos_ + 1] == L't' || src_[pos_ + 1] == L'b')) {
                    pos_ += 3;
                }
                return parseRequiredArg(depth + 1, inMatrixCell);
            }
            if (cmd == L"not") {
                skipSpaces();
                if (!eof() && src_[pos_] == L'=') { ++pos_; return makeText(L"\u2260", MathStyle::Operator); }
                if (!eof() && src_[pos_] == L'<') { ++pos_; return makeText(L"\u226E", MathStyle::Operator); }
                if (!eof() && src_[pos_] == L'>') { ++pos_; return makeText(L"\u226F", MathStyle::Operator); }
                if (!eof() && src_[pos_] == L'\\') {
                    const size_t saved = pos_;
                    const std::wstring nextCmd = readCommandName();
                    if (nextCmd == L"in") return makeText(L"\u2209", MathStyle::Operator);
                    if (nextCmd == L"ni" || nextCmd == L"owns") return makeText(L"\u220C", MathStyle::Operator);
                    if (nextCmd == L"subset") return makeText(L"\u2284", MathStyle::Operator);
                    if (nextCmd == L"supset") return makeText(L"\u2285", MathStyle::Operator);
                    if (nextCmd == L"subseteq") return makeText(L"\u2288", MathStyle::Operator);
                    if (nextCmd == L"supseteq") return makeText(L"\u2289", MathStyle::Operator);
                    if (nextCmd == L"subsetneq") return makeText(L"\u228A", MathStyle::Operator);
                    if (nextCmd == L"supsetneq") return makeText(L"\u228B", MathStyle::Operator);
                    if (nextCmd == L"equiv") return makeText(L"\u2262", MathStyle::Operator);
                    if (nextCmd == L"leq" || nextCmd == L"le") return makeText(L"\u2270", MathStyle::Operator);
                    if (nextCmd == L"geq" || nextCmd == L"ge") return makeText(L"\u2271", MathStyle::Operator);
                    if (nextCmd == L"leqslant") return makeText(L"\u2A7D\u0338", MathStyle::Operator);
                    if (nextCmd == L"geqslant") return makeText(L"\u2A7E\u0338", MathStyle::Operator);
                    if (nextCmd == L"prec") return makeText(L"\u2280", MathStyle::Operator);
                    if (nextCmd == L"succ") return makeText(L"\u2281", MathStyle::Operator);
                    if (nextCmd == L"preceq") return makeText(L"\u22E0", MathStyle::Operator);
                    if (nextCmd == L"succeq") return makeText(L"\u22E1", MathStyle::Operator);
                    if (nextCmd == L"sim") return makeText(L"\u2241", MathStyle::Operator);
                    if (nextCmd == L"simeq") return makeText(L"\u2244", MathStyle::Operator);
                    if (nextCmd == L"approx") return makeText(L"\u2249", MathStyle::Operator);
                    if (nextCmd == L"cong") return makeText(L"\u2247", MathStyle::Operator);
                    if (nextCmd == L"asymp") return makeText(L"\u226D", MathStyle::Operator);
                    if (nextCmd == L"mid") return makeText(L"\u2224", MathStyle::Operator);
                    if (nextCmd == L"parallel") return makeText(L"\u2226", MathStyle::Operator);
                    if (nextCmd == L"sqsubseteq") return makeText(L"\u22E2", MathStyle::Operator);
                    if (nextCmd == L"sqsupseteq") return makeText(L"\u22E3", MathStyle::Operator);
                    if (nextCmd == L"vdash") return makeText(L"\u22AC", MathStyle::Operator);
                    if (nextCmd == L"models") return makeText(L"\u22AD", MathStyle::Operator);
                    if (nextCmd == L"Vdash") return makeText(L"\u22AE", MathStyle::Operator);
                    if (nextCmd == L"VDash") return makeText(L"\u22AF", MathStyle::Operator);
                    if (nextCmd == L"triangleleft") return makeText(L"\u22EA", MathStyle::Operator);
                    if (nextCmd == L"triangleright") return makeText(L"\u22EB", MathStyle::Operator);
                    if (nextCmd == L"trianglelefteq") return makeText(L"\u22EC", MathStyle::Operator);
                    if (nextCmd == L"trianglerighteq") return makeText(L"\u22ED", MathStyle::Operator);
                    if (nextCmd == L"exists") return makeText(L"\u2204", MathStyle::Operator);
                    if (nextCmd == L"ll") return makeText(L"\u226A\u0338", MathStyle::Operator);
                    if (nextCmd == L"gg") return makeText(L"\u226B\u0338", MathStyle::Operator);
                    if (nextCmd == L"propto") return makeText(L"\u221D\u0338", MathStyle::Operator);
                    if (nextCmd == L"perp") return makeText(L"\u27C2\u0338", MathStyle::Operator);
                    pos_ = saved;
                }
                if (!eof() && depth + 1 < kMaxDepth) {
                    MathNode target = parseAtom(depth + 1, true, inMatrixCell);
                    if (!target.isEmpty()) {
                        if (target.kind == MathNodeKind::Text && !target.text.empty()) {
                            target.text.push_back(L'\u0338');
                            return target;
                        }
                        MathNode cancel{};
                        cancel.kind = MathNodeKind::Accent;
                        cancel.accent = MathAccentKind::Cancel;
                        cancel.children.push_back(std::move(target));
                        return cancel;
                    }
                }
                return makeText(L"\u0338", MathStyle::Roman);
            }
            if (cmd == L"bmod") {
                return makeText(L"mod", MathStyle::Operator);
            }
            if (cmd == L"mod") {
                MathNode row{};
                row.kind = MathNodeKind::Row;
                row.children.push_back(makeSpace(0.90f));
                row.children.push_back(makeText(L"mod", MathStyle::Roman));
                row.children.push_back(makeSpace(0.35f));
                row.children.push_back(parseRequiredArg(depth + 1));
                return row;
            }
            if (cmd == L"pod") {
                MathNode row{};
                row.kind = MathNodeKind::Row;
                row.children.push_back(makeSpace(0.90f));
                row.children.push_back(makeText(L"(", MathStyle::Roman));
                row.children.push_back(parseRequiredArg(depth + 1));
                row.children.push_back(makeText(L")", MathStyle::Roman));
                return row;
            }
            if (cmd == L"pmod") {
                MathNode row{};
                row.kind = MathNodeKind::Row;
                row.children.push_back(makeSpace(0.55f));
                row.children.push_back(makeText(L"(mod ", MathStyle::Roman));
                row.children.push_back(parseRequiredArg(depth + 1));
                row.children.push_back(makeText(L")", MathStyle::Roman));
                return row;
            }
            if (cmd == L"displaystyle" || cmd == L"textstyle" || cmd == L"scriptstyle" || cmd == L"scriptscriptstyle" ||
                cmd == L"nonumber" || cmd == L"notag" || cmd == L"tag" || cmd == L"tag*" || cmd == L"label" ||
                cmd == L"hline" || cmd == L"hdashline") {
                if (cmd == L"tag" || cmd == L"tag*" || cmd == L"label") (void)readBracedRawText();
                return MathNode{};
            }

            const auto& ops = operatorNameTable();
            if (auto it = ops.find(cmd); it != ops.end()) {
                std::wstring disp = cmd;
                if (cmd == L"limsup") disp = L"lim\u2009sup";
                else if (cmd == L"liminf") disp = L"lim\u2009inf";
                MathNode n = makeText(std::move(disp), it->second ? MathStyle::BigOp : MathStyle::Roman, false);
                n.isNamedOp = true;
                return n;
            }

            const auto& syms = symbolTable();
            if (auto it = syms.find(cmd); it != syms.end()) {
                return makeText(it->second.glyph, it->second.style, it->second.integralLike);
            }

            return makeText(L"\\" + cmd, MathStyle::Roman);
        }

        if (c >= L'0' && c <= L'9') {
            if (singleToken) {
                ++pos_;
                return makeText(std::wstring(1, c), MathStyle::Roman);
            }
            size_t start = pos_;
            while (pos_ < src_.size() && ((src_[pos_] >= L'0' && src_[pos_] <= L'9') || src_[pos_] == L'.')) {
                if (src_[pos_] == L'.' && (pos_ + 1 >= src_.size() || src_[pos_ + 1] < L'0' || src_[pos_ + 1] > L'9')) {
                    break;
                }
                ++pos_;
            }
            return makeText(std::wstring(src_.substr(start, pos_ - start)), MathStyle::Roman);
        }

        if (c == L'+' || c == L'-' || c == L'=' || c == L'<' || c == L'>' || c == L'*') {
            ++pos_;
            const std::wstring glyph = (c == L'-') ? L"\u2212" : (c == L'*' ? L"\u2217" : std::wstring(1, c));
            return makeText(glyph, MathStyle::Operator);
        }

        if (c == L',' || c == L';' || c == L':') {
            ++pos_;
            return makeText(std::wstring(1, c), MathStyle::Punct);
        }

        if (c == L'\'') {
            if (singleToken) {
                ++pos_;
                return makeText(L"\u2032", MathStyle::Roman);
            }
            std::wstring primes;
            while (!eof() && src_[pos_] == L'\'') {
                primes.push_back(L'\u2032');
                ++pos_;
            }
            return makeText(std::move(primes), MathStyle::Roman);
        }

        if (isAsciiAlphaWide(c)) {
            ++pos_;
            return makeText(std::wstring(1, c), MathStyle::Italic);
        }

        if (c == L'~') {
            ++pos_;
            return makeSpace(0.33f);
        }

        MathNode n = makeText(readOneCodePoint(), MathStyle::Roman);
        if (c == L'&') n.isColumnSep = true;
        return n;
    }

    // ------------------------------------------------------------------------
    // [SECTION:LATEX_SEQUENCE_PARSER] Row assembly, infix fractions, scripts/limits, and parseLatexMath
    // ------------------------------------------------------------------------

    static MathNode packRowNodes(std::vector<MathNode>& nodes, int disp, int scriptLvl) {
        if (nodes.empty()) return MathNode{};
        if (nodes.size() == 1 && disp < 0 && scriptLvl == 0) {
            return std::move(nodes[0]);
        }
        MathNode r{};
        r.kind = MathNodeKind::Row;
        r.displayOverride = disp;
        r.scriptSizeLevel = scriptLvl;
        r.children = std::move(nodes);
        return r;
    }

    MathNode parseSequence(std::wstring_view stopToken, bool stopAtMatrixSep, int depth, bool stopAtInfix = false) {
        MathNode row{};
        row.kind = MathNodeKind::Row;
        if (depth >= kMaxDepth) return row;

        while (!eof()) {
            const size_t beforePos = pos_;
            skipSpaces();
            if (eof()) break;

            if (!stopToken.empty()) {
                if (stopToken.size() == 1 && src_[pos_] == stopToken[0]) break;
                if (stopToken.size() > 1) {
                    if (stopToken[0] == L'\\' ? matchesCommandAt(stopToken)
                                              : (pos_ + stopToken.size() <= src_.size() &&
                                                 src_.compare(pos_, stopToken.size(), stopToken) == 0)) {
                        break;
                    }
                }
            }
            if (stopAtMatrixSep) {
                if (src_[pos_] == L'&') break;
                if (src_[pos_] == L'\\' && pos_ + 1 < src_.size() && src_[pos_ + 1] == L'\\') break;
                if (matchesCommandAt(L"\\end")) break;
            }
            if (stopToken == L"\\right" && (matchesCommandAt(L"\\end") || src_[pos_] == L'}')) break;
            if (stopAtInfix &&
                (matchesCommandAt(L"\\over") || matchesCommandAt(L"\\choose") || matchesCommandAt(L"\\atop"))) {
                break;
            }
            if (stopToken.empty() && src_[pos_] == L'}') {
                ++pos_;
                continue;
            }

            if (matchesCommandAt(L"\\displaystyle") || matchesCommandAt(L"\\textstyle")) {
                const bool isDisp = matchesCommandAt(L"\\displaystyle");
                pos_ += isDisp ? 13 : 10;
                if (row.children.empty()) {
                    row.displayOverride = isDisp ? 1 : 0;
                    row.scriptSizeLevel = 0;
                    row.explicitNormalSize = true;
                    continue;
                }
                MathNode tail = parseSequence(stopToken, stopAtMatrixSep, depth + 1, stopAtInfix);
                if (!tail.isEmpty()) {
                    if (tail.kind == MathNodeKind::Row) {
                        tail.displayOverride = isDisp ? 1 : 0;
                        tail.explicitNormalSize = true;
                        row.children.push_back(std::move(tail));
                    } else {
                        MathNode wrapped{};
                        wrapped.kind = MathNodeKind::Row;
                        wrapped.displayOverride = isDisp ? 1 : 0;
                        wrapped.explicitNormalSize = true;
                        wrapped.children.push_back(std::move(tail));
                        row.children.push_back(std::move(wrapped));
                    }
                }
                break;
            }

            if (matchesCommandAt(L"\\scriptstyle") || matchesCommandAt(L"\\scriptscriptstyle")) {
                const bool isSS = matchesCommandAt(L"\\scriptscriptstyle");
                pos_ += isSS ? 18 : 12;
                const int lvl = isSS ? 2 : 1;
                if (row.children.empty()) {
                    row.scriptSizeLevel = lvl;
                    row.displayOverride = 0;
                    row.explicitNormalSize = false;
                    continue;
                }
                MathNode tail = parseSequence(stopToken, stopAtMatrixSep, depth + 1, stopAtInfix);
                if (!tail.isEmpty()) {
                    if (tail.kind == MathNodeKind::Row) {
                        tail.scriptSizeLevel = lvl;
                        row.children.push_back(std::move(tail));
                    } else {
                        MathNode wrapped{};
                        wrapped.kind = MathNodeKind::Row;
                        wrapped.scriptSizeLevel = lvl;
                        wrapped.displayOverride = 0;
                        wrapped.children.push_back(std::move(tail));
                        row.children.push_back(std::move(wrapped));
                    }
                }
                break;
            }

            if (matchesCommandAt(L"\\color")) {
                pos_ += 6;
                const std::wstring cName = readBracedRawText();
                MathNode tail = parseSequence(stopToken, stopAtMatrixSep, depth + 1, true);
                if (!tail.isEmpty()) {
                    MathNode col{};
                    col.kind = MathNodeKind::Color;
                    col.colorName = cName;
                    col.children.push_back(std::move(tail));
                    row.children.push_back(std::move(col));
                }
                continue;
            }

            {
                MathStyle declStyle = MathStyle::Auto;
                size_t cmdLen = 0;
                if (matchesCommandAt(L"\\rm")) { declStyle = MathStyle::Roman; cmdLen = 3; }
                else if (matchesCommandAt(L"\\bf")) { declStyle = MathStyle::Bold; cmdLen = 3; }
                else if (matchesCommandAt(L"\\it")) { declStyle = MathStyle::Italic; cmdLen = 3; }
                else if (matchesCommandAt(L"\\sf")) { declStyle = MathStyle::Sans; cmdLen = 3; }
                else if (matchesCommandAt(L"\\tt")) { declStyle = MathStyle::Mono; cmdLen = 3; }
                else if (matchesCommandAt(L"\\cal")) { declStyle = MathStyle::Calligraphic; cmdLen = 4; }
                if (cmdLen > 0) {
                    pos_ += cmdLen;
                    MathNode tail = parseSequence(stopToken, stopAtMatrixSep, depth + 1);
                    if (!tail.isEmpty()) {
                        applyStyleRecursive(tail, declStyle);
                        tail.explicitStyle = true;
                        row.children.push_back(std::move(tail));
                    }
                    break;
                }
            }

            if (matchesCommandAt(L"\\over") || matchesCommandAt(L"\\choose") || matchesCommandAt(L"\\atop")) {
                const bool isOver = matchesCommandAt(L"\\over");
                const bool isChoose = matchesCommandAt(L"\\choose");
                pos_ += isChoose ? 7 : 5;

                MathNode num = packRowNodes(row.children, -1, 0);
                MathNode den = parseSequence(stopToken, stopAtMatrixSep, depth + 1);
                MathNode frac{};
                frac.kind = MathNodeKind::Frac;
                frac.hasBar = isOver;
                frac.displayOverride = row.displayOverride;
                frac.scriptSizeLevel = row.scriptSizeLevel;
                frac.explicitNormalSize = row.explicitNormalSize;
                frac.children.push_back(std::move(num));
                frac.children.push_back(std::move(den));
                if (isChoose) {
                    MathNode del{};
                    del.kind = MathNodeKind::Delimited;
                    del.leftDelim = L"(";
                    del.rightDelim = L")";
                    del.children.push_back(std::move(frac));
                    return del;
                }
                return frac;
            }

            // Retroactively promote a top-level "\\" sequence into an implicit
            // Matrix, splitting row 0 on raw '&' (isColumnSep) markers if seen.
            if (!stopAtMatrixSep && src_[pos_] == L'\\' && pos_ + 1 < src_.size() && src_[pos_ + 1] == L'\\') {
                pos_ += 2;
                skipOptionalRowSpacing();
                MathNode mat{};
                mat.kind = MathNodeKind::Matrix;
                mat.displayOverride = row.displayOverride;
                mat.scriptSizeLevel = row.scriptSizeLevel;
                mat.explicitNormalSize = row.explicitNormalSize;

                bool row0HasAmp = false;
                for (const auto& ch : row.children) {
                    if (ch.isColumnSep) { row0HasAmp = true; break; }
                }

                std::vector<MathNode> nextRow;
                std::vector<std::vector<MathNode>> tailRows;
                while (!eof()) {
                    MathNode cell = parseSequence(stopToken, true, depth + 1);
                    nextRow.push_back(std::move(cell));
                    if (!eof() && src_[pos_] == L'&') {
                        mat.isAligned = true;
                        ++pos_;
                        continue;
                    }
                    if (!eof() && src_[pos_] == L'\\' && pos_ + 1 < src_.size() && src_[pos_ + 1] == L'\\') {
                        pos_ += 2;
                        skipOptionalRowSpacing();
                        tailRows.push_back(std::move(nextRow));
                        nextRow.clear();
                        continue;
                    }
                    break;
                }
                if (!nextRow.empty()) {
                    bool allEmpty = true;
                    for (const auto& cell : nextRow) {
                        if (!cell.isEmpty()) { allEmpty = false; break; }
                    }
                    if (!allEmpty) {
                        tailRows.push_back(std::move(nextRow));
                    }
                }

                if (row0HasAmp) {
                    mat.isAligned = true;
                    std::vector<MathNode> row0Cells;
                    std::vector<MathNode> cur;
                    for (auto& ch : row.children) {
                        if (ch.isColumnSep) {
                            row0Cells.push_back(packRowNodes(cur, -1, 0));
                            cur.clear();
                        } else {
                            cur.push_back(std::move(ch));
                        }
                    }
                    row0Cells.push_back(packRowNodes(cur, -1, 0));
                    mat.rows.push_back(std::move(row0Cells));
                } else {
                    row.displayOverride = -1;
                    row.scriptSizeLevel = 0;
                    row.explicitNormalSize = false;
                    mat.rows.push_back({std::move(row)});
                }
                for (auto& tr : tailRows) {
                    mat.rows.push_back(std::move(tr));
                }
                return mat;
            }

            MathNode atom{};
            if (src_[pos_] != L'^' && src_[pos_] != L'_') {
                atom = parseAtom(depth, false, stopAtMatrixSep);
            }

            int limitsMode = -1;
            MathNode sub{};
            MathNode sup{};
            bool hasSub = false;
            bool hasSup = false;

            while (!eof()) {
                skipSpaces();
                if (eof()) break;
                if (matchesCommandAt(L"\\limits")) {
                    pos_ += 7;
                    limitsMode = 1;
                    continue;
                }
                if (matchesCommandAt(L"\\nolimits")) {
                    pos_ += 9;
                    limitsMode = 0;
                    continue;
                }
                if (src_[pos_] == L'\'') {
                    std::wstring primes;
                    while (!eof() && src_[pos_] == L'\'') {
                        primes.push_back(L'\u2032');
                        ++pos_;
                    }
                    if (!hasSup) {
                        sup = makeText(std::move(primes), MathStyle::Roman);
                        hasSup = true;
                    } else if (sup.kind == MathNodeKind::Row && sup.displayOverride < 0 &&
                               sup.scriptSizeLevel == 0 && !sup.explicitNormalSize &&
                               !sup.explicitStyle && !sup.isTextMode) {
                        sup.children.push_back(makeText(std::move(primes), MathStyle::Roman));
                    } else {
                        MathNode combined{};
                        combined.kind = MathNodeKind::Row;
                        combined.children.push_back(std::move(sup));
                        combined.children.push_back(makeText(std::move(primes), MathStyle::Roman));
                        sup = std::move(combined);
                    }
                    continue;
                }
                if (src_[pos_] == L'_') {
                    ++pos_;
                    MathNode nextSub = parseRequiredArg(depth + 1, stopAtMatrixSep);
                    if (!hasSub) {
                        sub = std::move(nextSub);
                        hasSub = true;
                    } else if (sub.kind == MathNodeKind::Row && sub.displayOverride < 0 &&
                               sub.scriptSizeLevel == 0 && !sub.explicitNormalSize &&
                               !sub.explicitStyle && !sub.isTextMode) {
                        sub.children.push_back(std::move(nextSub));
                    } else {
                        MathNode combined{};
                        combined.kind = MathNodeKind::Row;
                        combined.children.push_back(std::move(sub));
                        combined.children.push_back(std::move(nextSub));
                        sub = std::move(combined);
                    }
                    continue;
                }
                if (src_[pos_] == L'^') {
                    ++pos_;
                    MathNode nextSup = parseRequiredArg(depth + 1, stopAtMatrixSep);
                    if (!hasSup) {
                        sup = std::move(nextSup);
                        hasSup = true;
                    } else if (sup.kind == MathNodeKind::Row && sup.displayOverride < 0 &&
                               sup.scriptSizeLevel == 0 && !sup.explicitNormalSize &&
                               !sup.explicitStyle && !sup.isTextMode) {
                        sup.children.push_back(std::move(nextSup));
                    } else {
                        MathNode combined{};
                        combined.kind = MathNodeKind::Row;
                        combined.children.push_back(std::move(sup));
                        combined.children.push_back(std::move(nextSup));
                        sup = std::move(combined);
                    }
                    continue;
                }
                break;
            }

            if (hasSub || hasSup) {
                MathNode sc{};
                sc.kind = MathNodeKind::Scripts;
                sc.limitsMode = limitsMode;
                sc.children.push_back(std::move(atom));
                sc.children.push_back(hasSub ? std::move(sub) : MathNode{});
                sc.children.push_back(hasSup ? std::move(sup) : MathNode{});
                row.children.push_back(std::move(sc));
            } else if (!atom.isEmpty()) {
                row.children.push_back(std::move(atom));
            }

            // Invariant: guarantee forward progress on unrecognized tokens so
            // malformed LaTeX can never hang parseSequence.
            if (pos_ == beforePos) {
                ++pos_;
            }
        }

        if (row.children.size() == 1 && row.displayOverride < 0 && row.scriptSizeLevel == 0) {
            return std::move(row.children[0]);
        }
        return row;
    }
};

}

MathNode parseLatexMath(std::wstring_view latex) {
    LatexParser parser(latex);
    return parser.parseTopLevel();
}

}
