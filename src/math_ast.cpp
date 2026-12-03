// ===========================================================================
// Markdown 数学公式预处理与 LaTeX 递归下降 AST 解析器
//
// 职责：
// 1. Markdown 公式提取（extractMarkdownMath）：在交由 md4c 解析前扫描源码，
//    跳过围栏/缩进代码块与行内代码，将块级 $$...$$ 与行内 $...$ 替换为内部占位符，
//    防止 Markdown 转义/强调规则破坏原始 LaTeX 语法。
// 2. LaTeX 数学解析（parseLatexMath）：通过递归下降解析器将宽字符 LaTeX 源码
//    构建为 MathNode AST，覆盖常用希腊字母、运算符、分式、根式、定界符、重音、
//    矩阵/对齐/分段环境及上下标修饰。
// ===========================================================================

#include "math_ast.h"
#include <algorithm>
#include <cctype>
#include <unordered_map>

namespace moying {
namespace {

// ---------------------------------------------------------------------------
// 第一部分：Markdown 数学公式预处理器辅助与主扫描器
// ---------------------------------------------------------------------------

bool isSpaceChar(char c) { return c == ' ' || c == '\t'; }
bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }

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

// Checks whether a line looks like a Markdown pipe table row.
bool looksLikeTableRow(std::string_view line, size_t from) {
    bool hasPipe = false;
    bool inCode = false;
    for (size_t i = from; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size()) { ++i; continue; }
        if (line[i] == '`') { inCode = !inCode; continue; }
        if (!inCode && line[i] == '|') { hasPipe = true; break; }
    }
    return hasPipe;
}

// 扫描单行正文中的行内数学公式（$...$ / $$...$$）并替换为内部占位标记：
// 保护反斜杠转义与行内代码跨度，同时对单 '$' 施加起止空白、后续数字及表格跨列防误判约束。
std::string preprocessInlineMathOnLine(
    std::string_view line,
    size_t startOffset,
    std::vector<ExtractedMath>& items) {
    std::string out;
    out.reserve(line.size() + 16);
    out.append(line.substr(0, startOffset));

    const bool tableRow = looksLikeTableRow(line, startOffset);
    const size_t n = line.size();

    for (size_t i = startOffset; i < n;) {
        // Backslash escape: keep intact so \$ isn't treated as math
        if (line[i] == '\\' && i + 1 < n) {
            out.append(line.substr(i, 2));
            i += 2;
            continue;
        }

        // Inline code span: skip untouched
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
            out.append(line.substr(i, ticks));
            i += ticks;
            continue;
        }

        // Potential inline math ($...$ or $$...$$)
        if (line[i] == '$') {
            const size_t dollars = countCharRun(line, i, '$');
            if (dollars == 1 || dollars == 2) {
                const bool isDisplay = (dollars == 2);
                const size_t bodyStart = i + dollars;

                // Single-$ opener rule: cannot immediately be followed by space/tab or end of line
                if (bodyStart < n && (isDisplay || !isSpaceChar(line[bodyStart]))) {
                    size_t j = bodyStart;
                    size_t closeAt = std::string_view::npos;
                    while (j < n) {
                        if (line[j] == '\\' && j + 1 < n) {
                            j += 2;
                            continue;
                        }
                        if (!isDisplay && line[j] == '`') {
                            // Never let an unclosed currency '$' swallow an inline code span
                            break;
                        }
                        if (tableRow && line[j] == '|') {
                            if ((j > bodyStart && isSpaceChar(line[j - 1])) ||
                                (j + 1 < n && isSpaceChar(line[j + 1]))) {
                                break;
                            }
                        }
                        if (line[j] == '$') {
                            const size_t closeRun = countCharRun(line, j, '$');
                            if (closeRun == dollars) {
                                const bool hasBody = (j > bodyStart);
                                const bool spaceBeforeClose = (!isDisplay && j > bodyStart && isSpaceChar(line[j - 1]));
                                const bool digitAfterClose = (!isDisplay && j + dollars < n && isAsciiDigit(line[j + dollars]));
                                if (hasBody && !spaceBeforeClose && !digitAfterClose) {
                                    closeAt = j;
                                }
                            }
                            // Unescaped '$' cannot appear inside a math span: first unescaped '$' must close it or abort!
                            break;
                        }
                        ++j;
                    }

                    if (closeAt != std::string_view::npos) {
                        std::string_view body = line.substr(bodyStart, closeAt - bodyStart);
                        // Trim whitespace around inline $$...$$
                        while (!body.empty() && isSpaceChar(body.front())) body.remove_prefix(1);
                        while (!body.empty() && isSpaceChar(body.back())) body.remove_suffix(1);
                        if (!body.empty()) {
                            const size_t idx = items.size();
                            items.push_back({std::string(body), isDisplay});
                            out.append(kMathInlineStartUtf8);
                            out.append(std::to_string(idx));
                            out.append(kMathInlineEndUtf8);
                            i = closeAt + dollars;
                            continue;
                        }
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

} // namespace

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
            i += 2;
            continue;
        }
        if (s[i] == '$' && s[i + 1] == '$') {
            return i;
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
    if (isEscapedByBackslash(s, pos)) return std::string_view::npos;
    return pos;
}

bool breaksBlockquoteMathContinuation(std::string_view line, int openQuoteDepth) {
    // A fenced code block opener at any quote depth breaks an unclosed $$ lookahead
    const auto fullPfx = scanMathLinePrefix(line, -1);
    const std::string_view fullBody = line.substr(fullPfx.firstNonSpace);
    if (isFenceOpenerBody(fullBody, fullPfx.indentAfterQuotes)) return true;

    if (openQuoteDepth <= 0) return false;

    const auto kp = scanMathLinePrefix(line, openQuoteDepth);
    const std::string_view kb = line.substr(kp.firstNonSpace);

    // Another Callout header inside quote breaks an unclosed $$ lookahead
    if (kp.quoteDepth > 0 && looksLikeCalloutHeader(kb)) return true;

    if (kp.quoteDepth < openQuoteDepth) {
        // Truly blank line at shallower quote depth ends the blockquote / Callout
        if (kb.empty()) return true;
        // Block-level Markdown breakers outside the quote cannot be lazy LaTeX math lines
        if (kp.indentAfterQuotes <= 3) {
            if (kb[0] == '#') {
                const size_t hashes = countCharRun(kb, 0, '#');
                if (hashes >= 1 && hashes <= 6 && (hashes == kb.size() || isSpaceChar(kb[hashes]))) {
                    return true;
                }
            }
            if (isStandaloneHrBody(kb)) return true;
        }
    }
    return false;
}

// 预扫描整篇 Markdown 文档：跳过围栏与缩进代码块，提取块级与行内公式并输出改写后的 Markdown
MathPreprocessResult extractMarkdownMath(std::string_view utf8) {
    MathPreprocessResult res{};
    res.markdown.reserve(utf8.size() + 64);

    // Split into lines preserving exact slices (without CR/LF)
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

    size_t fenceWidth = 0;
    char fenceChar = 0;
    int fenceQuoteDepth = 0;
    bool prevLineBlankOrIndentedCode = true;

    for (size_t idx = 0; idx < lines.size(); ++idx) {
        const std::string_view line = lines[idx].text;
        const auto pfx = scanMathLinePrefix(line, -1);
        const std::string_view body = line.substr(pfx.firstNonSpace);

        // 1. Inside an open fenced code block: pass through verbatim
        if (fenceWidth > 0) {
            res.markdown.append(line);
            if (lines[idx].hadNewline) res.markdown.push_back('\n');

            if (pfx.quoteDepth < fenceQuoteDepth) {
                fenceWidth = 0;
            } else if (pfx.indentAfterQuotes <= 3 && !body.empty() && body[0] == fenceChar) {
                const size_t runLen = countCharRun(body, 0, fenceChar);
                if (runLen >= fenceWidth && body.find_first_not_of(" \t", runLen) == std::string_view::npos) {
                    fenceWidth = 0;
                }
            }
            prevLineBlankOrIndentedCode = false;
            continue;
        }

        // 2. Check for opening fenced code block (``` or ~~~)
        if (isFenceOpenerBody(body, pfx.indentAfterQuotes)) {
            const size_t runLen = countCharRun(body, 0, body[0]);
            fenceWidth = runLen;
            fenceChar = body[0];
            fenceQuoteDepth = pfx.quoteDepth;
            res.markdown.append(line);
            if (lines[idx].hadNewline) res.markdown.push_back('\n');
            prevLineBlankOrIndentedCode = false;
            continue;
        }

        // 3. Indented code block line (4+ spaces after blank or prior indented code)
        if (body.empty()) {
            res.markdown.append(line);
            if (lines[idx].hadNewline) res.markdown.push_back('\n');
            prevLineBlankOrIndentedCode = true;
            continue;
        }
        if (pfx.indentAfterQuotes >= 4 && prevLineBlankOrIndentedCode) {
            res.markdown.append(line);
            if (lines[idx].hadNewline) res.markdown.push_back('\n');
            prevLineBlankOrIndentedCode = true;
            continue;
        }

        // 4. Display Math Block: starts with "$$" (at quote/indent prefix)
        size_t mathStartInLine = pfx.firstNonSpace;
        std::string_view blockPrefix = line.substr(0, pfx.firstNonSpace);
        bool startsDisplayMath = (pfx.indentAfterQuotes <= 3 && body.size() >= 2 && body[0] == '$' && body[1] == '$');

        if (startsDisplayMath) {
            const std::string_view afterOpen = line.substr(mathStartInLine + 2);
            // Case A: Check whether closing `$$` already appears on the opener line
            const size_t firstCloseOnSameLine = findUnescapedDoubleDollar(afterOpen);
            if (firstCloseOnSameLine != std::string_view::npos) {
                if (afterOpen.find_first_not_of(" \t", firstCloseOnSameLine + 2) == std::string_view::npos) {
                    std::string_view formula = afterOpen.substr(0, firstCloseOnSameLine);
                    while (!formula.empty() && isSpaceChar(formula.front())) formula.remove_prefix(1);
                    while (!formula.empty() && isSpaceChar(formula.back())) formula.remove_suffix(1);
                    if (!formula.empty()) {
                        const size_t itemIdx = res.items.size();
                        res.items.push_back({std::string(formula), true});
                        res.markdown.append(blockPrefix);
                        res.markdown.append("```");
                        res.markdown.append(kMathBlockFenceLang);
                        res.markdown.push_back('\n');
                        res.markdown.append(blockPrefix);
                        res.markdown.append(std::to_string(itemIdx));
                        res.markdown.push_back('\n');
                        res.markdown.append(blockPrefix);
                        res.markdown.append("```");
                        if (lines[idx].hadNewline) res.markdown.push_back('\n');
                        prevLineBlankOrIndentedCode = false;
                        continue;
                    }
                }
                // Otherwise (e.g. `$$a$$ and $$b$$` or `$$a$$ trailing`), fall through to inline math!
            } else {
                // Case B: Multi-line block `$$\n ... \n$$` — verify a closing `$$` exists before consuming.
                // Supports Obsidian-style lazy continuation lines inside blockquotes / Callouts.
                size_t closeLineIdx = std::string_view::npos;
                size_t closeColInBody = std::string_view::npos;
                for (size_t k = idx + 1; k < lines.size(); ++k) {
                    if (breaksBlockquoteMathContinuation(lines[k].text, pfx.quoteDepth)) break;
                    const auto kp = scanMathLinePrefix(lines[k].text, pfx.quoteDepth);
                    const std::string_view kb = lines[k].text.substr(kp.firstNonSpace);
                    // Closing $$ can be at start of line (`$$`) or end of last math line (`... $$`)
                    if (kb.size() >= 2 && kb[0] == '$' && kb[1] == '$' &&
                        kb.find_first_not_of(" \t", 2) == std::string_view::npos) {
                        closeLineIdx = k;
                        closeColInBody = 0;
                        break;
                    }
                    const size_t tailPos = findTrailingClosingDoubleDollar(kb);
                    if (tailPos != std::string_view::npos) {
                        closeLineIdx = k;
                        closeColInBody = tailPos;
                        break;
                    }
                }

                if (closeLineIdx != std::string_view::npos) {
                    std::string formula;
                    // Text remaining on opener line after $$
                    std::string_view firstRest = afterOpen;
                    while (!firstRest.empty() && isSpaceChar(firstRest.front())) firstRest.remove_prefix(1);
                    if (!firstRest.empty()) {
                        formula.append(firstRest);
                    }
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

                    const size_t itemIdx = res.items.size();
                    res.items.push_back({std::move(formula), true});
                    res.markdown.append(blockPrefix);
                    res.markdown.append("```");
                    res.markdown.append(kMathBlockFenceLang);
                    res.markdown.push_back('\n');
                    res.markdown.append(blockPrefix);
                    res.markdown.append(std::to_string(itemIdx));
                    res.markdown.push_back('\n');
                    res.markdown.append(blockPrefix);
                    res.markdown.append("```");
                    if (lines[closeLineIdx].hadNewline) res.markdown.push_back('\n');
                    idx = closeLineIdx;
                    prevLineBlankOrIndentedCode = false;
                    continue;
                }
            }
        }

        // 5. Ordinary line: extract inline $...$ and $$...$$ spans
        if (line.find('$', pfx.afterQuotes) != std::string_view::npos) {
            res.markdown.append(preprocessInlineMathOnLine(line, pfx.afterQuotes, res.items));
        } else {
            res.markdown.append(line);
        }
        if (lines[idx].hadNewline) res.markdown.push_back('\n');
        prevLineBlankOrIndentedCode = false;
    }

    return res;
}

// ===========================================================================
// LaTeX Math Recursive-Descent Parser
// 第二部分：LaTeX 数学符号映射表与递归下降 AST 解析器
// ===========================================================================

namespace {

// 将 ASCII 字母/数字映射为 Unicode 数学字母数字符号（黑板粗体/花体/哥特体），
// 兼容 BMP 例外码位（如 ℝ、ℂ、ℋ）并为非 BMP 码点生成 UTF-16 代理对。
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

// 符号查表项：目标 Unicode 字形、排版风格及是否属于积分型大算子（积分号默认侧排上下限）
struct SymbolEntry {
    const wchar_t* glyph;
    MathStyle style;
    bool integralLike = false;
};

// LaTeX 命令到 Unicode 数学符号的静态查找表（希腊字母、大型算子、二元运算、关系符与箭头等）
const std::unordered_map<std::wstring_view, SymbolEntry>& symbolTable() {
    static const std::unordered_map<std::wstring_view, SymbolEntry> kMap = {
        // Lowercase Greek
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

        // Uppercase Greek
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

        // Big operators
        {L"sum", {L"\u2211", MathStyle::BigOp, false}},
        {L"prod", {L"\u220F", MathStyle::BigOp, false}},
        {L"coprod", {L"\u2210", MathStyle::BigOp, false}},
        {L"int", {L"\u222B", MathStyle::BigOp, true}},
        {L"iint", {L"\u222C", MathStyle::BigOp, true}},
        {L"iiint", {L"\u222D", MathStyle::BigOp, true}},
        {L"oint", {L"\u222E", MathStyle::BigOp, true}},
        {L"bigcup", {L"\u22C3", MathStyle::BigOp, false}},
        {L"bigcap", {L"\u22C2", MathStyle::BigOp, false}},
        {L"bigsqcup", {L"\u2A06", MathStyle::BigOp, false}},
        {L"bigvee", {L"\u22C1", MathStyle::BigOp, false}},
        {L"bigwedge", {L"\u22C0", MathStyle::BigOp, false}},
        {L"bigoplus", {L"\u2A01", MathStyle::BigOp, false}},
        {L"bigotimes", {L"\u2A02", MathStyle::BigOp, false}},
        {L"bigodot", {L"\u2A00", MathStyle::BigOp, false}},

        // Binary operators & arithmetic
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
        {L"setminus", {L"\u2216", MathStyle::Operator}},
        {L"land", {L"\u2227", MathStyle::Operator}},
        {L"wedge", {L"\u2227", MathStyle::Operator}},
        {L"lor", {L"\u2228", MathStyle::Operator}},
        {L"vee", {L"\u2228", MathStyle::Operator}},
        {L"dagger", {L"\u2020", MathStyle::Roman}},
        {L"ddagger", {L"\u2021", MathStyle::Roman}},

        // Relations
        {L"le", {L"\u2264", MathStyle::Operator}},
        {L"leq", {L"\u2264", MathStyle::Operator}},
        {L"leqslant", {L"\u2A7D", MathStyle::Operator}},
        {L"ge", {L"\u2265", MathStyle::Operator}},
        {L"geq", {L"\u2265", MathStyle::Operator}},
        {L"geqslant", {L"\u2A7E", MathStyle::Operator}},
        {L"ne", {L"\u2260", MathStyle::Operator}},
        {L"neq", {L"\u2260", MathStyle::Operator}},
        {L"equiv", {L"\u2261", MathStyle::Operator}},
        {L"approx", {L"\u2248", MathStyle::Operator}},
        {L"sim", {L"\u223C", MathStyle::Operator}},
        {L"simeq", {L"\u2243", MathStyle::Operator}},
        {L"cong", {L"\u2245", MathStyle::Operator}},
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
        {L"in", {L"\u2208", MathStyle::Operator}},
        {L"notin", {L"\u2209", MathStyle::Operator}},
        {L"ni", {L"\u220B", MathStyle::Operator}},
        {L"mid", {L"\u2223", MathStyle::Operator}},
        {L"parallel", {L"\u2225", MathStyle::Operator}},
        {L"perp", {L"\u22A5", MathStyle::Operator}},
        {L"models", {L"\u22A8", MathStyle::Operator}},
        {L"vdash", {L"\u22A2", MathStyle::Operator}},
        {L"dashv", {L"\u22A3", MathStyle::Operator}},
        {L"coloneqq", {L"\u2254", MathStyle::Operator}},

        // Arrows
        {L"to", {L"\u2192", MathStyle::Operator}},
        {L"rightarrow", {L"\u2192", MathStyle::Operator}},
        {L"longrightarrow", {L"\u27F6", MathStyle::Operator}},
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
        {L"nearrow", {L"\u2197", MathStyle::Operator}},
        {L"searrow", {L"\u2198", MathStyle::Operator}},
        {L"swarrow", {L"\u2199", MathStyle::Operator}},
        {L"nwarrow", {L"\u2196", MathStyle::Operator}},
        {L"hookrightarrow", {L"\u21AA", MathStyle::Operator}},
        {L"rightleftharpoons", {L"\u21CC", MathStyle::Operator}},

        // Misc math symbols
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
        {L"diamond", {L"\u22C4", MathStyle::Operator}},
        {L"degree", {L"\u00B0", MathStyle::Roman}},
        {L"prime", {L"\u2032", MathStyle::Roman}},
        {L"hbar", {L"\u210F", MathStyle::Italic}},
        {L"ell", {L"\u2113", MathStyle::Italic}},
        {L"wp", {L"\u2118", MathStyle::Roman}},
        {L"Re", {L"\u211C", MathStyle::Roman}},
        {L"Im", {L"\u2111", MathStyle::Roman}},
        {L"aleph", {L"\u2135", MathStyle::Roman}},
        {L"therefore", {L"\u2234", MathStyle::Operator}},
        {L"because", {L"\u2235", MathStyle::Operator}},
        {L"dots", {L"\u2026", MathStyle::Roman}},
        {L"ldots", {L"\u2026", MathStyle::Roman}},
        {L"cdots", {L"\u22EF", MathStyle::Roman}},
        {L"vdots", {L"\u22EE", MathStyle::Roman}},
        {L"ddots", {L"\u22F1", MathStyle::Roman}},
        {L"langle", {L"\u27E8", MathStyle::Roman}},
        {L"rangle", {L"\u27E9", MathStyle::Roman}},
        {L"lfloor", {L"\u230A", MathStyle::Roman}},
        {L"rfloor", {L"\u230B", MathStyle::Roman}},
        {L"lceil", {L"\u2308", MathStyle::Roman}},
        {L"rceil", {L"\u2309", MathStyle::Roman}},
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

// 命名正体数学函数/算子表（值为 true 表示在 display 模式下默认垂直堆叠上下限）
const std::unordered_map<std::wstring_view, bool>& operatorNameTable() {
    // bool = true means supports limits above/below in display mode (\lim, \max, \min, \sup, \inf, \det, \gcd)
    static const std::unordered_map<std::wstring_view, bool> kOps = {
        {L"sin", false}, {L"cos", false}, {L"tan", false}, {L"cot", false},
        {L"sec", false}, {L"csc", false}, {L"arcsin", false}, {L"arccos", false},
        {L"arctan", false}, {L"arccot", false}, {L"arcsec", false}, {L"arccsc", false},
        {L"sinh", false}, {L"cosh", false}, {L"tanh", false}, {L"coth", false},
        {L"sech", false}, {L"csch", false}, {L"sgn", false},
        {L"log", false}, {L"ln", false}, {L"lg", false},
        {L"exp", false}, {L"arg", false}, {L"deg", false}, {L"dim", false},
        {L"hom", false}, {L"ker", false}, {L"mod", false}, {L"bmod", false},
        {L"lim", true}, {L"limsup", true}, {L"liminf", true}, {L"sup", true},
        {L"inf", true}, {L"max", true}, {L"min", true}, {L"det", true},
        {L"gcd", true}, {L"Pr", true}, {L"argmax", true}, {L"argmin", true},
    };
    return kOps;
}

bool isAsciiAlphaWide(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

// LaTeX 数学表达式递归下降解析器（设最大递归深度 32 防止深层嵌套栈溢出）
class LatexParser {
public:
    explicit LatexParser(std::wstring_view src) : src_(src) {}

    MathNode parseTopLevel() {
        return parseSequence(L"", false, 0);
    }

private:
    static constexpr int kMaxDepth = 32;
    std::wstring_view src_;
    size_t pos_ = 0;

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
                // Skip LaTeX line comment to newline
                while (pos_ < src_.size() && src_[pos_] != L'\n') ++pos_;
            } else {
                break;
            }
        }
    }

    void skipOptionalRowSpacing() {
        skipSpaces();
        if (!eof() && src_[pos_] == L'[') {
            size_t rb = src_.find(L']', pos_ + 1);
            if (rb != std::wstring_view::npos && rb - pos_ <= 24) pos_ = rb + 1;
        }
    }

    // 读取反斜杠后的命令名：字母序列（仅特定星号命令吸收 '*'）或单个非字母符号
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
        ++pos_;
        return std::wstring(1, c);
    }

    // 读取花括号内的原始文本参数（用于 \text、\begin{env}、\textcolor 等），支持嵌套括号与常见转义
    std::wstring readBracedRawText() {
        skipSpaces();
        if (eof()) return {};
        if (src_[pos_] != L'{') {
            std::wstring s(1, src_[pos_++]);
            return s;
        }
        ++pos_;
        std::wstring out;
        int depth = 1;
        while (!eof() && depth > 0) {
            const wchar_t c = src_[pos_++];
            if (c == L'\\' && !eof()) {
                const wchar_t nx = src_[pos_];
                if (nx == L'{' || nx == L'}' || nx == L'%' || nx == L'$' || nx == L'&' || nx == L'#' || nx == L'_') {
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

    // 读取 \left / \right / \big 等后的定界符，'.' 返回空串表示隐形定界符
    std::wstring readDelimiter() {
        skipSpaces();
        if (eof()) return {};
        const wchar_t c = src_[pos_];
        if (c == L'.') { ++pos_; return {}; } // Invisible delimiter (\left. or \right.)
        if (c == L'(' || c == L')' || c == L'[' || c == L']' || c == L'|' || c == L'/') {
            ++pos_;
            return std::wstring(1, c);
        }
        if (c == L'\\') {
            const std::wstring cmd = readCommandName();
            if (cmd == L"{") return L"{";
            if (cmd == L"}") return L"}";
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
            return cmd;
        }
        ++pos_;
        return std::wstring(1, c);
    }

    // 递归覆写子树样式；对黑板粗体/花体/哥特体直接转换其 Unicode 数学字母码点
    void applyStyleRecursive(MathNode& node, MathStyle style) {
        if (node.kind == MathNodeKind::Text) {
            if (style == MathStyle::Blackboard || style == MathStyle::Calligraphic || style == MathStyle::Fraktur) {
                std::wstring mapped;
                for (wchar_t ch : node.text) mapped += mapMathAlpha(ch, style);
                node.text = std::move(mapped);
                node.style = MathStyle::Roman;
            } else {
                node.style = style;
            }
            return;
        }
        for (auto& ch : node.children) applyStyleRecursive(ch, style);
        for (auto& row : node.rows) {
            for (auto& cell : row) applyStyleRecursive(cell, style);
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

    // 读取必选参数：花括号分组 {...} 或紧随的单个 TeX token（单数字/单字母/单个 \命令）
    MathNode parseRequiredArg(int depth) {
        skipSpaces();
        if (eof() || depth >= kMaxDepth) return MathNode{};
        if (src_[pos_] == L'{') {
            ++pos_;
            MathNode inner = parseSequence(L"}", false, depth + 1);
            if (!eof() && src_[pos_] == L'}') ++pos_;
            return inner;
        }
        return parseAtom(depth + 1, /*singleToken=*/true);
    }

    MathNode parseOptionalBracketArg(int depth) {
        skipSpaces();
        if (eof() || src_[pos_] != L'[' || depth >= kMaxDepth) return MathNode{};
        ++pos_;
        MathNode inner = parseSequence(L"]", false, depth + 1);
        if (!eof() && src_[pos_] == L']') ++pos_;
        return inner;
    }

    // 解析 \begin{env}...\end{env} 二维网格环境（各类矩阵、cases 分段、align 对齐与 array 列规格），
    // 以 '&' 分列、'\\'（含可选 [行距]）分行构建 Matrix 节点。
    MathNode parseEnvironment(const std::wstring& envName, int depth) {
        // Skip optional alignment spec for array (`\begin{array}{ccc}`) or column count for alignat (`\begin{alignat}{2}`)
        std::string colAligns;
        if (envName == L"array") {
            const std::wstring spec = readBracedRawText();
            for (wchar_t ch : spec) {
                if (ch == L'l' || ch == L'c' || ch == L'r') colAligns.push_back(static_cast<char>(ch));
            }
        } else if (envName == L"alignat" || envName == L"alignat*" || envName == L"alignedat") {
            (void)readBracedRawText();
        }

        MathNode mat{};
        mat.kind = MathNodeKind::Matrix;
        mat.colAligns = std::move(colAligns);
        mat.isSmall = (envName == L"smallmatrix");
        mat.isCases = (envName == L"cases" || envName == L"dcases" || envName == L"rcases" || envName == L"drcases");
        mat.isAligned = (envName == L"aligned" || envName == L"align" || envName == L"align*" ||
                         envName == L"alignat" || envName == L"alignat*" || envName == L"alignedat" ||
                         envName == L"split" || envName == L"eqnarray" || envName == L"eqnarray*");

        if (envName == L"pmatrix") { mat.leftDelim = L"("; mat.rightDelim = L")"; }
        else if (envName == L"bmatrix") { mat.leftDelim = L"["; mat.rightDelim = L"]"; }
        else if (envName == L"Bmatrix") { mat.leftDelim = L"{"; mat.rightDelim = L"}"; }
        else if (envName == L"vmatrix") { mat.leftDelim = L"|"; mat.rightDelim = L"|"; }
        else if (envName == L"Vmatrix") { mat.leftDelim = L"\u2016"; mat.rightDelim = L"\u2016"; }
        else if (envName == L"cases" || envName == L"dcases") { mat.leftDelim = L"{"; mat.rightDelim = L""; }
        else if (envName == L"rcases" || envName == L"drcases") { mat.leftDelim = L""; mat.rightDelim = L"}"; }

        std::vector<MathNode> currentRow;
        while (!eof() && depth < kMaxDepth) {
            MathNode cell = parseSequence(L"", true, depth + 1);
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
            // Safety progress guard
            ++pos_;
        }

        // Push last row unless it is a lone trailing empty row after final `\\`
        if (!currentRow.empty()) {
            bool allEmpty = true;
            for (const auto& c : currentRow) {
                if (!c.isEmpty()) { allEmpty = false; break; }
            }
            if (!allEmpty || mat.rows.empty()) {
                mat.rows.push_back(std::move(currentRow));
            }
        }
        return mat;
    }

    // 解析单个语法原子：花括号子表达式、LaTeX 控制命令、数字小数、运算符、标点、撇号与斜体变量。
    // singleToken=true 用于无花括号的命令参数（如 \frac13、x^12、\sqrt2），严格按 TeX 规则只取单个数字/字符。
    MathNode parseAtom(int depth, bool singleToken = false) {
        skipSpaces();
        if (eof() || depth >= kMaxDepth) return MathNode{};

        const wchar_t c = src_[pos_];

        // Grouped sub-expression `{ ... }`
        if (c == L'{') {
            ++pos_;
            MathNode inner = parseSequence(L"}", false, depth + 1);
            if (!eof() && src_[pos_] == L'}') ++pos_;
            return inner;
        }

        // LaTeX command `\...`
        if (c == L'\\') {
            const std::wstring cmd = readCommandName();

            // Spacing commands
            if (cmd == L",") return makeSpace(0.17f);
            if (cmd == L":") return makeSpace(0.22f);
            if (cmd == L";") return makeSpace(0.28f);
            if (cmd == L"!") return makeSpace(-0.14f);
            if (cmd == L" " || cmd == L"enspace") return makeSpace(0.35f);
            if (cmd == L"thinspace") return makeSpace(0.17f);
            if (cmd == L"quad") return makeSpace(0.90f);
            if (cmd == L"qquad") return makeSpace(1.80f);
            if (cmd == L"hspace" || cmd == L"hspace*" || cmd == L"kern") {
                (void)readBracedRawText();
                return makeSpace(0.40f);
            }

            // Escaped literal punctuation
            if (cmd == L"{" || cmd == L"}" || cmd == L"%" || cmd == L"$" || cmd == L"&" || cmd == L"#" || cmd == L"_") {
                return makeText(cmd, MathStyle::Roman);
            }
            if (cmd == L"|") return makeText(L"\u2016", MathStyle::Roman);

            // Fractions & binomials
            if (cmd == L"frac" || cmd == L"dfrac" || cmd == L"tfrac" || cmd == L"cfrac") {
                MathNode n{};
                n.kind = MathNodeKind::Frac;
                n.hasBar = true;
                n.displayOverride = (cmd == L"dfrac" || cmd == L"cfrac") ? 1 : (cmd == L"tfrac" ? 0 : -1);
                n.children.push_back(parseRequiredArg(depth + 1));
                n.children.push_back(parseRequiredArg(depth + 1));
                return n;
            }
            if (cmd == L"binom" || cmd == L"dbinom" || cmd == L"tbinom") {
                MathNode frac{};
                frac.kind = MathNodeKind::Frac;
                frac.hasBar = false;
                frac.displayOverride = (cmd == L"dbinom") ? 1 : (cmd == L"tbinom" ? 0 : -1);
                frac.children.push_back(parseRequiredArg(depth + 1));
                frac.children.push_back(parseRequiredArg(depth + 1));
                MathNode del{};
                del.kind = MathNodeKind::Delimited;
                del.leftDelim = L"(";
                del.rightDelim = L")";
                del.children.push_back(std::move(frac));
                return del;
            }

            // Roots
            if (cmd == L"sqrt") {
                MathNode n{};
                n.kind = MathNodeKind::Sqrt;
                MathNode idx = parseOptionalBracketArg(depth + 1);
                MathNode rad = parseRequiredArg(depth + 1);
                n.children.push_back(std::move(rad));
                if (!idx.isEmpty()) n.children.push_back(std::move(idx));
                return n;
            }

            // Auto-sized delimiters \left ... \right
            if (cmd == L"left") {
                MathNode n{};
                n.kind = MathNodeKind::Delimited;
                n.leftDelim = readDelimiter();
                n.children.push_back(parseSequence(L"\\right", false, depth + 1));
                if (matchesCommandAt(L"\\right")) {
                    pos_ += 6;
                    n.rightDelim = readDelimiter();
                }
                return n;
            }
            if (cmd == L"big" || cmd == L"Big" || cmd == L"bigg" || cmd == L"Bigg" ||
                cmd == L"bigl" || cmd == L"bigr" || cmd == L"Bigl" || cmd == L"Bigr" ||
                cmd == L"biggl" || cmd == L"biggr" || cmd == L"Biggl" || cmd == L"Biggr" ||
                cmd == L"middle") {
                const std::wstring d = readDelimiter();
                return makeText(d.empty() ? L"" : d, MathStyle::Roman);
            }

            // Environments \begin{...} ... \end{...}
            if (cmd == L"begin") {
                const std::wstring envName = readBracedRawText();
                return parseEnvironment(envName, depth + 1);
            }

            // Multi-line subscript/superscript stack: \substack{i=1 \\ j=2}
            if (cmd == L"substack") {
                MathNode inner = parseRequiredArg(depth + 1);
                if (inner.kind == MathNodeKind::Matrix) {
                    inner.isSmall = true;
                }
                return inner;
            }

            // Over/under stacking (\overset, \underset, \stackrel)
            if (cmd == L"overset" || cmd == L"stackrel") {
                MathNode over = parseRequiredArg(depth + 1);
                MathNode base = parseRequiredArg(depth + 1);
                MathNode n{};
                n.kind = MathNodeKind::OverUnder;
                n.children.push_back(std::move(base));
                n.children.push_back(std::move(over));
                n.children.push_back(MathNode{});
                return n;
            }
            if (cmd == L"underset") {
                MathNode under = parseRequiredArg(depth + 1);
                MathNode base = parseRequiredArg(depth + 1);
                MathNode n{};
                n.kind = MathNodeKind::OverUnder;
                n.children.push_back(std::move(base));
                n.children.push_back(MathNode{});
                n.children.push_back(std::move(under));
                return n;
            }

            // Accents & decorations
            auto makeAccent = [&](MathAccentKind ak) {
                MathNode n{};
                n.kind = MathNodeKind::Accent;
                n.accent = ak;
                n.children.push_back(parseRequiredArg(depth + 1));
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
            if (cmd == L"dot") return makeAccent(MathAccentKind::Dot);
            if (cmd == L"ddot") return makeAccent(MathAccentKind::Ddot);
            if (cmd == L"overbrace") return makeAccent(MathAccentKind::Overbrace);
            if (cmd == L"underbrace") return makeAccent(MathAccentKind::Underbrace);
            if (cmd == L"cancel") return makeAccent(MathAccentKind::Cancel);
            if (cmd == L"boxed") return makeAccent(MathAccentKind::Boxed);

            // Text & font style commands
            if (cmd == L"text" || cmd == L"textrm" || cmd == L"mbox" || cmd == L"operatorname" || cmd == L"operatorname*") {
                const std::wstring raw = readBracedRawText();
                return makeText(raw, MathStyle::Roman);
            }
            if (cmd == L"textbf") return makeText(readBracedRawText(), MathStyle::Bold);
            if (cmd == L"textit") return makeText(readBracedRawText(), MathStyle::Italic);
            if (cmd == L"texttt" || cmd == L"mathtt") return makeText(readBracedRawText(), MathStyle::Mono);
            if (cmd == L"mathrm" || cmd == L"rm") {
                MathNode arg = parseRequiredArg(depth + 1);
                applyStyleRecursive(arg, MathStyle::Roman);
                return arg;
            }
            if (cmd == L"mathbf" || cmd == L"boldsymbol" || cmd == L"bm" || cmd == L"bf") {
                MathNode arg = parseRequiredArg(depth + 1);
                applyStyleRecursive(arg, MathStyle::Bold);
                return arg;
            }
            if (cmd == L"mathit") {
                MathNode arg = parseRequiredArg(depth + 1);
                applyStyleRecursive(arg, MathStyle::Italic);
                return arg;
            }
            if (cmd == L"mathsf") {
                MathNode arg = parseRequiredArg(depth + 1);
                applyStyleRecursive(arg, MathStyle::Sans);
                return arg;
            }
            if (cmd == L"mathbb") {
                MathNode arg = parseRequiredArg(depth + 1);
                applyStyleRecursive(arg, MathStyle::Blackboard);
                return arg;
            }
            if (cmd == L"mathcal" || cmd == L"mathscr") {
                MathNode arg = parseRequiredArg(depth + 1);
                applyStyleRecursive(arg, MathStyle::Calligraphic);
                return arg;
            }
            if (cmd == L"mathfrak") {
                MathNode arg = parseRequiredArg(depth + 1);
                applyStyleRecursive(arg, MathStyle::Fraktur);
                return arg;
            }
            if (cmd == L"textcolor") {
                MathNode n{};
                n.kind = MathNodeKind::Color;
                n.colorName = readBracedRawText();
                n.children.push_back(parseRequiredArg(depth + 1));
                return n;
            }
            if (cmd == L"color") {
                (void)readBracedRawText();
                return MathNode{};
            }
            if (cmd == L"phantom") {
                MathNode n{};
                n.kind = MathNodeKind::Phantom;
                n.children.push_back(parseRequiredArg(depth + 1));
                return n;
            }
            if (cmd == L"not") {
                // Handle \not\in -> ∉, \not= -> ≠, \not\subset -> ⊄
                skipSpaces();
                if (!eof() && src_[pos_] == L'=') { ++pos_; return makeText(L"\u2260", MathStyle::Operator); }
                if (!eof() && src_[pos_] == L'\\') {
                    const size_t saved = pos_;
                    const std::wstring nextCmd = readCommandName();
                    if (nextCmd == L"in") return makeText(L"\u2209", MathStyle::Operator);
                    if (nextCmd == L"subset") return makeText(L"\u2284", MathStyle::Operator);
                    if (nextCmd == L"equiv") return makeText(L"\u2262", MathStyle::Operator);
                    pos_ = saved;
                }
                return makeText(L"\u0338", MathStyle::Roman);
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

            // Named upright math operators (\sin, \lim, \max, ...)
            const auto& ops = operatorNameTable();
            if (auto it = ops.find(cmd); it != ops.end()) {
                return makeText(cmd, it->second ? MathStyle::BigOp : MathStyle::Roman, false);
            }

            // Symbol table lookup
            const auto& syms = symbolTable();
            if (auto it = syms.find(cmd); it != syms.end()) {
                return makeText(it->second.glyph, it->second.style, it->second.integralLike);
            }

            // Unknown command fallback: show cleanly without crashing
            return makeText(L"\\" + cmd, MathStyle::Roman);
        }

        // Digits & decimals (single digit when parsing an unbraced TeX argument like \frac13 or x^12)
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

        // Binary / relation operators
        if (c == L'+' || c == L'-' || c == L'=' || c == L'<' || c == L'>' || c == L'*') {
            ++pos_;
            const std::wstring glyph = (c == L'-') ? L"\u2212" : (c == L'*' ? L"\u2217" : std::wstring(1, c));
            return makeText(glyph, MathStyle::Operator);
        }

        // Punctuation
        if (c == L',' || c == L';' || c == L':') {
            ++pos_;
            return makeText(std::wstring(1, c), MathStyle::Punct);
        }

        // Primes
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

        // Latin letters (single italic variable)
        if (isAsciiAlphaWide(c)) {
            ++pos_;
            return makeText(std::wstring(1, c), MathStyle::Italic);
        }

        // Any other character (brackets, CJK text, Unicode symbols)
        ++pos_;
        return makeText(std::wstring(1, c), MathStyle::Roman);
    }

    // 解析连续原子序列直至遇到 stopToken 或矩阵分隔符（& / \\ / \end）：
    // 每个原子后贪心挂载 \limits/\nolimits、连续导数撇号 '、下标 _ 与上标 ^，
    // 透传 \displaystyle / \textstyle 作用域，并在顶层遇到独立换行符 \\ 时安全升格为多行 Matrix。
    MathNode parseSequence(std::wstring_view stopToken, bool stopAtMatrixSep, int depth) {
        MathNode row{};
        row.kind = MathNodeKind::Row;
        if (depth >= kMaxDepth) return row;

        while (!eof()) {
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
            // Prevent unclosed \left( inside a matrix/aligned from swallowing \end{...}
            if (stopToken == L"\\right" && matchesCommandAt(L"\\end")) break;
            // Stray closing brace/bracket safeguard
            if (stopToken.empty() && src_[pos_] == L'}') {
                ++pos_;
                break;
            }

            // Style declarations \displaystyle / \textstyle apply to the remainder of the current group
            if (matchesCommandAt(L"\\displaystyle") || matchesCommandAt(L"\\textstyle")) {
                const bool isDisp = matchesCommandAt(L"\\displaystyle");
                pos_ += isDisp ? 13 : 10;
                if (row.children.empty()) {
                    row.displayOverride = isDisp ? 1 : 0;
                    continue;
                }
                MathNode tail = parseSequence(stopToken, stopAtMatrixSep, depth + 1);
                if (!tail.isEmpty()) {
                    if (tail.kind == MathNodeKind::Row) {
                        tail.displayOverride = isDisp ? 1 : 0;
                        row.children.push_back(std::move(tail));
                    } else {
                        MathNode wrapped{};
                        wrapped.kind = MathNodeKind::Row;
                        wrapped.displayOverride = isDisp ? 1 : 0;
                        wrapped.children.push_back(std::move(tail));
                        row.children.push_back(std::move(wrapped));
                    }
                }
                break;
            }

            // Standalone \\ outside matrix acts as line break in top-level / braced math (e.g. \substack)
            if (!stopAtMatrixSep && src_[pos_] == L'\\' && pos_ + 1 < src_.size() && src_[pos_ + 1] == L'\\') {
                pos_ += 2;
                skipOptionalRowSpacing();
                MathNode mat{};
                mat.kind = MathNodeKind::Matrix;
                mat.displayOverride = row.displayOverride;
                mat.rows.push_back({std::move(row)});
                std::vector<MathNode> nextRow;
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
                        mat.rows.push_back(std::move(nextRow));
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
                        mat.rows.push_back(std::move(nextRow));
                    }
                }
                return mat;
            }

            MathNode atom = parseAtom(depth + 1, /*singleToken=*/false);

            // Parse any trailing \limits / \nolimits, primes `'`, subscripts `_`, superscripts `^`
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
                    sub = parseRequiredArg(depth + 1);
                    hasSub = true;
                    continue;
                }
                if (src_[pos_] == L'^') {
                    ++pos_;
                    sup = parseRequiredArg(depth + 1);
                    hasSup = true;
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
        }

        if (row.children.size() == 1 && row.displayOverride < 0) {
            return std::move(row.children[0]);
        }
        return row;
    }
};

} // namespace

// 对外入口：将 LaTeX 数学公式字符串解析为 MathNode 抽象语法树
MathNode parseLatexMath(std::wstring_view latex) {
    LatexParser parser(latex);
    return parser.parseTopLevel();
}

} // namespace moying
