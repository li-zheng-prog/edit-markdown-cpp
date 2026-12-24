// ===========================================================================
// Markdown 源码高亮与传统 RTF 渲染模块
//
// 职责：
// 1. 编辑器源码高亮（highlight）：逐行识别块级结构（围栏代码块、块级公式、
//    缩进代码块、引用块/Callout、ATX/Setext 标题、分隔线、列表与表格），
//    并结合行内着色状态机与 syntax.cpp 词法器实现内嵌代码高亮。
// 2. 传统 RTF 渲染（renderMarkdown）：基于 md4c 回调流式生成 RTF 文档，
//    保留用于核心单元测试与兼容性路径。
// ===========================================================================

#include "markdown.h"
#include "document.h"
#include "math_ast.h"
#include "syntax.h"
#include "theme.h"
#include "md4c.h"
extern "C" {
#include "entity.h"
}
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace moying {
namespace {

// ---------------------------------------------------------------------------
// 字符分类与行级块特征检测辅助
// ---------------------------------------------------------------------------

bool space(char c) { return c == ' ' || c == '\t'; }
bool digit(char c) { return c >= '0' && c <= '9'; }
bool asciiAlphaNum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || digit(c);
}
size_t run(std::string_view s, size_t start, char c) {
    size_t end = start;
    while (end < s.size() && s[end] == c) ++end;
    return end - start;
}

// 判定是否为独立水平分隔线（至少 3 个相同的 '-'/'*'/'_'，其间仅允许空白）
bool isHrLine(std::string_view line, size_t first) {
    if (first >= line.size()) return false;
    const char ch = line[first];
    if (ch != '-' && ch != '*' && ch != '_') return false;
    size_t count = 0;
    for (size_t i = first; i < line.size(); ++i) {
        if (line[i] == ch) ++count;
        else if (!space(line[i])) return false;
    }
    return count >= 3;
}

// 判定是否为 GFM 表格对齐分隔行（仅含 '-', '|', ':' 与空白，且同时包含 '-' 和 '|'）
bool isTableSeparatorLine(std::string_view line, size_t first) {
    if (first >= line.size()) return false;
    bool hasDash = false;
    bool hasPipe = false;
    for (size_t i = first; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '-') hasDash = true;
        else if (c == '|') hasPipe = true;
        else if (c != ':' && !space(c)) return false;
    }
    return hasDash && hasPipe;
}

// 检测引用块内的 GitHub/Obsidian 风格提示标签（不区分大小写，兼容 [!tip]+ / [!tip]-）
bool looksCalloutTag(std::string_view s) {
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
                if (next == s.size() || space(s[next])) return true;
            }
        }
    }
    return false;
}

Syntax mathSyntaxFromCodeToken(CodeToken tok) {
    switch (tok) {
    case CodeToken::Comment:  return MathComment;
    case CodeToken::Keyword:  return MathCommand;
    case CodeToken::Control:  return MathKeyword;
    case CodeToken::Type:     return MathEnv;
    case CodeToken::Function: return MathBracket;
    case CodeToken::Escape:   return MathEscape;
    case CodeToken::Number:   return MathNumber;
    case CodeToken::Operator: return MathOperator;
    default:                  return Math;
    }
}

void paintLatexSpan(
    std::vector<unsigned char>& styles,
    size_t absStart,
    std::string_view latexBody) {
    if (latexBody.empty() || absStart >= styles.size()) return;
    const size_t clampedLen = std::min(latexBody.size(), styles.size() - absStart);
    std::fill(styles.begin() + absStart, styles.begin() + absStart + clampedLen, Math);
    const auto tokens = tokenizeCode(latexBody.substr(0, clampedLen), "latex");
    for (const auto& sp : tokens) {
        const size_t s0 = absStart + sp.start;
        const size_t s1 = std::min(absStart + clampedLen, s0 + sp.length);
        if (s1 > s0) {
            std::fill(styles.begin() + s0, styles.begin() + s1, mathSyntaxFromCodeToken(sp.token));
        }
    }
}

// 源码中的单行字节范围切片
struct LineSlice {
    size_t start = 0;
    size_t end = 0;      // excludes CR/LF
    size_t nextStart = 0; // includes CR/LF
};

// 行首嵌套引用（>）前缀及引用后缩进扫描结果
struct QuoteScan {
    int depth = 0;
    size_t contentStart = 0; // offset within line after all '>' prefixes and optional space
    size_t firstNonSpace = 0;
    size_t indent = 0;
};

// 剥离行首连续的引用标记 '>'（每个标记前允许最多 3 个空格，支持 maxDepth 上限），并按 Tab=4 统计正文缩进
QuoteScan scanQuotePrefix(std::string_view line, int maxDepth = -1) {
    QuoteScan q{};
    size_t pos = 0;
    while (pos < line.size() && (maxDepth < 0 || q.depth < maxDepth)) {
        size_t sp = pos;
        while (sp < line.size() && line[sp] == ' ' && sp - pos < 3) ++sp;
        if (sp < line.size() && line[sp] == '>') {
            ++q.depth;
            pos = sp + 1;
            if (pos < line.size() && line[pos] == ' ') ++pos;
        } else {
            break;
        }
    }
    q.contentStart = pos;
    size_t p = pos;
    size_t ind = 0;
    while (p < line.size() && space(line[p])) {
        ind += (line[p] == '\t') ? 4 : 1;
        ++p;
    }
    q.firstNonSpace = p;
    q.indent = ind;
    return q;
}

size_t utf8LenMd(std::string_view s, size_t i) {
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

bool isUtf8PunctBefore(std::string_view s, size_t pos, size_t floorPos) {
    if (pos <= floorPos) return true;
    const unsigned char prev = static_cast<unsigned char>(s[pos - 1]);
    if (prev < 0x80) {
        return !asciiAlphaNum(static_cast<char>(prev));
    }
    size_t start = pos - 1;
    while (start > floorPos && (static_cast<unsigned char>(s[start]) & 0xC0) == 0x80 && (pos - start) < 4) {
        --start;
    }
    const size_t len = pos - start;
    uint32_t cp = 0;
    if (len == 2) {
        cp = ((static_cast<unsigned char>(s[start]) & 0x1Fu) << 6) | (static_cast<unsigned char>(s[start + 1]) & 0x3Fu);
    } else if (len == 3) {
        cp = ((static_cast<unsigned char>(s[start]) & 0x0Fu) << 12) |
             ((static_cast<unsigned char>(s[start + 1]) & 0x3Fu) << 6) |
             (static_cast<unsigned char>(s[start + 2]) & 0x3Fu);
    } else if (len == 4) {
        cp = ((static_cast<unsigned char>(s[start]) & 0x07u) << 18) |
             ((static_cast<unsigned char>(s[start + 1]) & 0x3Fu) << 12) |
             ((static_cast<unsigned char>(s[start + 2]) & 0x3Fu) << 6) |
             (static_cast<unsigned char>(s[start + 3]) & 0x3Fu);
    } else {
        return false;
    }
    return (cp >= 0x2000u && cp <= 0x206Fu) ||
           (cp >= 0x3000u && cp <= 0x303Fu) ||
           (cp >= 0xFF01u && cp <= 0xFF0Fu) ||
           (cp >= 0xFF1Au && cp <= 0xFF20u) ||
           (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
           (cp >= 0xFF5Bu && cp <= 0xFF65u);
}

bool isUtf8PunctAt(std::string_view s, size_t pos) {
    if (pos >= s.size()) return true;
    const unsigned char b = static_cast<unsigned char>(s[pos]);
    if (b < 0x80) return !asciiAlphaNum(static_cast<char>(b));
    const size_t len = utf8LenMd(s, pos);
    uint32_t cp = 0;
    if (len == 2) {
        cp = ((b & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
    } else if (len == 3) {
        cp = ((b & 0x0Fu) << 12) |
             ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
             (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
    } else if (len == 4) {
        cp = ((b & 0x07u) << 18) |
             ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
             ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
             (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
    } else {
        return false;
    }
    return (cp >= 0x2000u && cp <= 0x206Fu) ||
           (cp >= 0x3000u && cp <= 0x303Fu) ||
           (cp >= 0xFF01u && cp <= 0xFF0Fu) ||
           (cp >= 0xFF1Au && cp <= 0xFF20u) ||
           (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
           (cp >= 0xFF5Bu && cp <= 0xFF65u);
}

bool asciiStartsWithCI(std::string_view s, size_t pos, std::string_view prefix) {
    if (pos + prefix.size() > s.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        char a = s[pos + i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool bodyLooksLikeCurrencySpan(std::string_view body) {
    if (body.empty() || !digit(body.front())) return false;
    size_t k = 0;
    while (k < body.size() && (digit(body[k]) || body[k] == '.' || body[k] == ',')) ++k;
    if (k >= body.size()) return false;
    const unsigned char next = static_cast<unsigned char>(body[k]);
    if (next >= 0x80 || body[k] == ')' || body[k] == ']' || body[k] == '}') {
        return true;
    }
    if (space(body[k])) {
        for (size_t p = k; p < body.size(); ++p) {
            const char ch = body[p];
            if (ch == '\\' || ch == '^' || ch == '_' || ch == '=' || ch == '+' ||
                ch == '-' || ch == '*' || ch == '/' || ch == '<' || ch == '>') {
                return false;
            }
            if (static_cast<unsigned char>(ch) >= 0x80) return true;
        }
    }
    return false;
}

size_t stepBackslashMd(std::string_view line, size_t slashPos) {
    if (slashPos + 1 >= line.size()) return line.size();
    return slashPos + 1 + utf8LenMd(line, slashPos + 1);
}

// ---------------------------------------------------------------------------
// 行内 Markdown 语法着色状态机
// 按优先级扫描转义符、行内代码、表格竖线、行内数学公式、HTML/注释、链接/图片、高亮及强调/删除线
// ---------------------------------------------------------------------------
void paintInlineSpans(
    std::vector<unsigned char>& styles,
    size_t lineStart,
    std::string_view line,
    size_t fromOffset,
    bool tableRow,
    Syntax baseStyle = Normal) {
    const auto paint = [&](size_t from, size_t to, Syntax st) {
        if (from < to && lineStart + to <= styles.size()) {
            std::fill(styles.begin() + lineStart + from, styles.begin() + lineStart + to, st);
        }
    };
    const auto paintEmphasis = [&](size_t from, size_t to, Syntax st) {
        const size_t n = std::min(to, styles.size() - lineStart);
        for (size_t p = from; p < n; ++p) {
            const auto cur = static_cast<Syntax>(styles[lineStart + p]);
            if (cur == baseStyle || cur == Normal || cur == Quote) {
                styles[lineStart + p] = st;
            } else if ((cur == Italic && st == Strong) || (cur == Strong && st == Italic)) {
                styles[lineStart + p] = StrongItalic;
            }
        }
    };

    // 开标记槽位：[0]=*, [1]=**, [2]=***, [3]=_, [4]=__, [5]=___, [6]=~, [7]=~~, [8]===
    size_t marks[9] = {
        line.npos, line.npos, line.npos,
        line.npos, line.npos, line.npos,
        line.npos, line.npos, line.npos
    };

    for (size_t i = fromOffset; i < line.size();) {
        const char ch = line[i];

        // Backslash escape outside code spans
        if (ch == '\\' && i + 1 < line.size() && static_cast<unsigned char>(line[i + 1]) < 128) {
            i += 2;
            continue;
        }

        // Inline code span `...` (CommonMark: match exact backtick run length on same line)
        if (ch == '`') {
            const size_t tickCount = run(line, i, '`');
            size_t closeAt = line.npos;
            for (size_t j = i + tickCount; j < line.size();) {
                if (line[j] == '`') {
                    const size_t closeRun = run(line, j, '`');
                    if (closeRun == tickCount) {
                        closeAt = j;
                        break;
                    }
                    j += closeRun;
                    continue;
                }
                j += utf8LenMd(line, j);
            }
            if (closeAt != line.npos) {
                paint(i, closeAt + tickCount, Code);
                i = closeAt + tickCount;
                continue;
            }
            i += tickCount;
            continue;
        }

        // Inline table pipe separator
        if (tableRow && ch == '|') {
            paint(i, i + 1, TablePipe);
            ++i;
            continue;
        }

        // Obsidian inline comments: %% ... %%
        if (ch == '%' && i + 1 < line.size() && line[i + 1] == '%') {
            const size_t closeComment = line.find("%%", i + 2);
            if (closeComment != line.npos) {
                paint(i, closeComment + 2, Comment);
                i = closeComment + 2;
                continue;
            }
        }

        // Inline math ($...$ or $$...$$)
        if (ch == '$') {
            const auto dollars = run(line, i, '$');
            const bool prevAlnum = (dollars == 1 && i > fromOffset && asciiAlphaNum(line[i - 1]));
            if (!prevAlnum && (dollars == 1 || dollars == 2) && i + dollars < line.size() &&
                (dollars == 2 || !space(line[i + dollars]))) {
                size_t j = i + dollars;
                size_t closeAt = line.npos;
                while (j < line.size()) {
                    if (line[j] == '\\' && j + 1 < line.size()) {
                        j = stepBackslashMd(line, j);
                        continue;
                    }
                    if (dollars == 1 && line[j] == '`') break;
                    if (tableRow && line[j] == '|' &&
                        ((j > i + dollars && space(line[j - 1])) || (j + 1 < line.size() && space(line[j + 1])))) {
                        break;
                    }
                    if (line[j] == '$') {
                        const auto closeRun = run(line, j, '$');
                        if (closeRun == dollars) {
                            const std::string_view body = line.substr(i + dollars, j - (i + dollars));
                            bool hasNonSpace = false;
                            for (char bc : body) {
                                if (!space(bc)) { hasNonSpace = true; break; }
                            }
                            const bool spBefore = (dollars == 1 && !body.empty() && space(body.back()));
                            const bool digAfter = (dollars == 1 && j + dollars < line.size() && digit(line[j + dollars]));
                            const bool currency = (dollars == 1 && bodyLooksLikeCurrencySpan(body));
                            if (hasNonSpace && !spBefore && !digAfter && !currency) {
                                closeAt = j;
                            }
                        }
                        break;
                    }
                    j += utf8LenMd(line, j);
                }
                if (closeAt != line.npos) {
                    paint(i, i + dollars, MathDelim);
                    paintLatexSpan(styles, lineStart + i + dollars, line.substr(i + dollars, closeAt - (i + dollars)));
                    paint(closeAt, closeAt + dollars, MathDelim);
                    i = closeAt + dollars;
                    continue;
                }
            }
            i += dollars;
            continue;
        }

        // HTML comments <!-- ... -->, autolinks <https://...>, and inline HTML tags <tag ...>
        if (ch == '<') {
            if (line.compare(i, 4, "<!--") == 0) {
                const size_t closeHtmlC = line.find("-->", i + 4);
                if (closeHtmlC != line.npos) {
                    paint(i, closeHtmlC + 3, Comment);
                    i = closeHtmlC + 3;
                    continue;
                }
            }
            const size_t gt = line.find('>', i + 1);
            if (gt != line.npos) {
                const std::string_view inside = line.substr(i + 1, gt - (i + 1));
                bool hasSpaceOrLt = false;
                for (char ic : inside) {
                    if (space(ic) || ic == '<') { hasSpaceOrLt = true; break; }
                }
                if (!hasSpaceOrLt &&
                    (asciiStartsWithCI(inside, 0, "http://") ||
                     asciiStartsWithCI(inside, 0, "https://") ||
                     asciiStartsWithCI(inside, 0, "mailto:") ||
                     inside.find('@') != std::string_view::npos)) {
                    paint(i, gt + 1, Link);
                    i = gt + 1;
                    continue;
                }
                if (!inside.empty() &&
                    ((inside[0] >= 'a' && inside[0] <= 'z') || (inside[0] >= 'A' && inside[0] <= 'Z') ||
                     (inside[0] == '/' && inside.size() >= 2 &&
                      ((inside[1] >= 'a' && inside[1] <= 'z') || (inside[1] >= 'A' && inside[1] <= 'Z'))))) {
                    paint(i, gt + 1, HtmlTag);
                    i = gt + 1;
                    continue;
                }
            }
        }

        // Bare URL autolinks https://... / http://...
        if ((ch == 'h' || ch == 'H') &&
            (i == fromOffset || space(line[i - 1]) || std::strchr("([{\"'*_", line[i - 1]) != nullptr) &&
            (asciiStartsWithCI(line, i, "https://") || asciiStartsWithCI(line, i, "http://"))) {
            size_t uEnd = i;
            while (uEnd < line.size() && !space(line[uEnd]) &&
                   line[uEnd] != '<' && line[uEnd] != '>' && line[uEnd] != '"' && line[uEnd] != '\'') {
                uEnd += utf8LenMd(line, uEnd);
            }
            while (uEnd > i + 8 && std::strchr(".,;:!?)", line[uEnd - 1]) != nullptr) {
                --uEnd;
            }
            if (uEnd > i + 8) {
                paint(i, uEnd, Link);
                i = uEnd;
                continue;
            }
        }

        // Links & images: [label](url) / ![alt](url) with balanced parentheses in URL
        if (ch == '[' || (ch == '!' && i + 1 < line.size() && line[i + 1] == '[')) {
            const size_t startAt = i;
            size_t lb = (ch == '!') ? i + 1 : i;
            size_t j = lb + 1;
            int bracketDepth = 1;
            while (j < line.size() && bracketDepth > 0) {
                if (line[j] == '\\' && j + 1 < line.size()) { j = stepBackslashMd(line, j); continue; }
                if (line[j] == '[') ++bracketDepth;
                else if (line[j] == ']') --bracketDepth;
                else j += utf8LenMd(line, j) - 1;
                ++j;
            }
            if (bracketDepth == 0 && j < line.size() && line[j] == '(') {
                size_t k = j + 1;
                int parenDepth = 1;
                while (k < line.size() && parenDepth > 0) {
                    if (line[k] == '\\' && k + 1 < line.size()) { k = stepBackslashMd(line, k); continue; }
                    if (line[k] == '(') ++parenDepth;
                    else if (line[k] == ')') --parenDepth;
                    else k += utf8LenMd(line, k) - 1;
                    ++k;
                }
                if (parenDepth == 0) {
                    paint(startAt, k, Link);
                    i = k;
                    continue;
                }
            }
        }

        // Highlight ==text==
        if (ch == '=') {
            const size_t n = run(line, i, '=');
            if (n == 2) {
                if (marks[8] != line.npos && i > marks[8] + 2 && !space(line[i - 1])) {
                    paintEmphasis(marks[8], i + 2, Highlight);
                    marks[8] = line.npos;
                } else if (i + 2 < line.size() && !space(line[i + 2])) {
                    marks[8] = i;
                }
            }
            i += n;
            continue;
        }

        // Emphasis / strong / strong-italic / strikethrough (*, _, ~) with UTF-8 intraword '_' protection
        if (ch == '*' || ch == '_' || ch == '~') {
            const auto n = run(line, i, ch);
            if (n <= 3 && (ch != '~' || n <= 2)) {
                const bool intrawordBefore = (ch == '_' && i > fromOffset && !isUtf8PunctBefore(line, i, fromOffset));
                const bool intrawordAfter = (ch == '_' && i + n < line.size() && !isUtf8PunctAt(line, i + n));
                size_t slot = 0;
                Syntax tok = Italic;
                if (ch == '~') {
                    slot = (n == 1) ? 6 : 7;
                    tok = Strikethrough;
                } else if (ch == '_') {
                    slot = 3 + (n - 1);
                    tok = (n == 1) ? Italic : (n == 2 ? Strong : StrongItalic);
                } else {
                    slot = (n - 1);
                    tok = (n == 1) ? Italic : (n == 2 ? Strong : StrongItalic);
                }
                if (marks[slot] != line.npos && i > marks[slot] + n && !space(line[i - 1]) && !intrawordAfter) {
                    paintEmphasis(marks[slot], i + n, tok);
                    marks[slot] = line.npos;
                } else if (i + n < line.size() && !space(line[i + n]) && !intrawordBefore) {
                    marks[slot] = i;
                }
            }
            i += n;
            continue;
        }

        i += utf8LenMd(line, i);
    }
}

bool detectListItemMarker(std::string_view body, size_t& markerWidth, size_t& markerBytes, char& markerKind);
bool isFenceOpener(std::string_view s, size_t& widthOut, char& charOut);

size_t stripContainerColumns(std::string_view line, size_t start, size_t colsToStrip, size_t& outRelIndent, size_t& outFirstNonSpace) {
    size_t p = start;
    size_t consumed = 0;
    while (p < line.size() && consumed < colsToStrip) {
        if (line[p] == ' ') { ++consumed; ++p; }
        else if (line[p] == '\t') { consumed += 4; ++p; }
        else break;
    }
    const size_t containerOffset = p;
    size_t rel = (consumed > colsToStrip) ? (consumed - colsToStrip) : 0;
    while (p < line.size() && space(line[p])) {
        rel += (line[p] == '\t') ? 4 : 1;
        ++p;
    }
    outRelIndent = rel;
    outFirstNonSpace = p;
    return containerOffset;
}

} // namespace

// 对整篇 Markdown 源码生成逐字节样式数组（原地写入 outStyles 以复用高水位容量）
void highlightInto(std::string_view source, std::vector<unsigned char>& styles) {
    styles.assign(source.size(), Normal);
    if (source.empty()) return;

    // Split into lines with exact byte ranges
    std::vector<LineSlice> lines;
    for (size_t pos = 0; pos < source.size();) {
        const size_t nl = source.find_first_of("\r\n", pos);
        const size_t end = (nl == std::string_view::npos) ? source.size() : nl;
        size_t next = end;
        if (next < source.size() && source[next] == '\r') ++next;
        if (next < source.size() && source[next] == '\n') ++next;
        lines.push_back({pos, end, next});
        pos = next;
    }

    auto paintAbs = [&](size_t from, size_t to, Syntax st) {
        if (from < to && to <= styles.size()) {
            std::fill(styles.begin() + from, styles.begin() + to, st);
        }
    };

    struct OpenList {
        int quoteDepth = 0;
        size_t indent = 0;
        size_t contentIndent = 0;
        char kind = 0;
    };
    std::vector<OpenList> listStack;

    bool prevBlankOrIndentedCode = true;
    bool prevWasBlankLine = true;
    bool inTable = false;
    size_t paraStartLine = lines.size();

    for (size_t li = 0; li < lines.size(); ++li) {
        const auto& ls = lines[li];
        const std::string_view line = source.substr(ls.start, ls.end - ls.start);
        const auto q = scanQuotePrefix(line);
        const size_t first = q.firstNonSpace;

        // Paint quote prefix '>' markers cleanly as Quote
        if (q.depth > 0) {
            paintAbs(ls.start, ls.start + q.contentStart, Quote);
        }

        while (!listStack.empty() && listStack.back().quoteDepth > q.depth) {
            listStack.pop_back();
        }

        // Blank line (or empty quote line)
        if (first >= line.size()) {
            prevBlankOrIndentedCode = (q.depth == 0);
            prevWasBlankLine = true;
            inTable = false;
            paraStartLine = lines.size();
            continue;
        }

        size_t containerCols = 0;
        for (size_t idx = listStack.size(); idx > 0; --idx) {
            if (listStack[idx - 1].quoteDepth == q.depth && listStack[idx - 1].contentIndent <= q.indent) {
                containerCols = listStack[idx - 1].contentIndent;
                break;
            }
        }
        size_t relIndent = 0;
        size_t relFirst = first;
        const size_t bodyAfterContainer = stripContainerColumns(line, q.contentStart, containerCols, relIndent, relFirst);

        // Paint fenced code block starting at `fenceCol` and advance `li`
        auto handleFencedCodeBlock = [&](size_t fenceCol) {
            const char c = line[fenceCol];
            const size_t repeated = run(line, fenceCol, c);
            paintAbs(ls.start + fenceCol, ls.end, Fence);

            std::string_view info = line.substr(fenceCol + repeated);
            while (!info.empty() && space(info.front())) info.remove_prefix(1);
            const std::string normLang = normalizeCodeLang(info);
            const bool isPlainTextFence = (normLang == "text");
            const bool useCodeBlockStyle = !normLang.empty();
            const std::string effectiveLang = isMathFenceLang(normLang) ? std::string("latex") : normLang;

            struct BodyLineMap {
                size_t srcStart = 0;
                size_t srcLen = 0;
                size_t bufStart = 0;
            };
            std::vector<BodyLineMap> mapLines;
            std::string codeBuf;
            size_t closeLine = lines.size();

            for (size_t k = li + 1; k < lines.size(); ++k) {
                const auto& ks = lines[k];
                const std::string_view kline = source.substr(ks.start, ks.end - ks.start);
                const auto kq = scanQuotePrefix(kline, q.depth);
                if (kq.depth < q.depth) {
                    closeLine = k - 1;
                    break;
                }
                if (kq.depth > 0) {
                    paintAbs(ks.start, ks.start + kq.contentStart, Quote);
                }
                const size_t kf = kq.firstNonSpace;
                size_t kRelIndent = kq.indent;
                if (containerCols > 0) {
                    size_t dummyFirst = kf;
                    stripContainerColumns(kline, kq.contentStart, containerCols, kRelIndent, dummyFirst);
                }
                if (kRelIndent <= 3 && kf < kline.size() && kline[kf] == c) {
                    const size_t krep = run(kline, kf, c);
                    if (krep >= repeated && kline.find_first_not_of(" \t", kf + krep) == std::string_view::npos) {
                        paintAbs(ks.start + kf, ks.end, Fence);
                        closeLine = k;
                        break;
                    }
                }
                const size_t bodyOff = ks.start + kq.contentStart;
                const size_t bodyLen = ks.end - bodyOff;
                mapLines.push_back({bodyOff, bodyLen, codeBuf.size()});
                codeBuf.append(source.substr(bodyOff, bodyLen));
                codeBuf.push_back('\n');
                if (useCodeBlockStyle) {
                    paintAbs(ks.end, ks.nextStart, CodePlain);
                }
            }

            if (useCodeBlockStyle) {
                for (const auto& ml : mapLines) {
                    paintAbs(ml.srcStart, ml.srcStart + ml.srcLen, CodePlain);
                }
                if (!isPlainTextFence) {
                    const auto tokens = tokenizeCode(codeBuf, effectiveLang);
                    size_t lineIdx = 0;
                    for (const auto& sp : tokens) {
                        const size_t tStart = sp.start;
                        const size_t tEnd = static_cast<size_t>(sp.start) + sp.length;
                        const Syntax syn = static_cast<Syntax>(CodePlain + static_cast<unsigned char>(sp.token));
                        while (lineIdx < mapLines.size() &&
                               mapLines[lineIdx].bufStart + mapLines[lineIdx].srcLen <= tStart) {
                            ++lineIdx;
                        }
                        for (size_t m = lineIdx; m < mapLines.size(); ++m) {
                            const size_t lBufStart = mapLines[m].bufStart;
                            const size_t lBufEnd = lBufStart + mapLines[m].srcLen;
                            if (lBufStart >= tEnd) break;
                            const size_t ov0 = std::max(tStart, lBufStart);
                            const size_t ov1 = std::min(tEnd, lBufEnd);
                            if (ov1 > ov0) {
                                paintAbs(
                                    mapLines[m].srcStart + (ov0 - lBufStart),
                                    mapLines[m].srcStart + (ov1 - lBufStart),
                                    syn);
                            }
                        }
                    }
                }
            } else {
                // Bare untagged ``` stays flat Syntax::Code
                for (const auto& ml : mapLines) {
                    paintAbs(ml.srcStart, ml.srcStart + ml.srcLen, Code);
                }
            }

            li = (closeLine < lines.size()) ? closeLine : (lines.size() - 1);
            prevBlankOrIndentedCode = false;
            prevWasBlankLine = false;
            inTable = false;
            paraStartLine = lines.size();
        };

        // Paint display math $$ ... $$ starting at `mathCol` and return true if consumed as display block
        auto handleDisplayMathBlock = [&](size_t mathCol) -> bool {
            const std::string_view afterOpen = line.substr(mathCol + 2);
            const size_t firstClose = findUnescapedDoubleDollar(afterOpen);
            if (firstClose != std::string_view::npos) {
                if (afterOpen.find_first_not_of(" \t", firstClose + 2) == std::string_view::npos) {
                    paintAbs(ls.start + mathCol, ls.start + mathCol + 2, MathDelim);
                    paintLatexSpan(styles, ls.start + mathCol + 2, afterOpen.substr(0, firstClose));
                    paintAbs(ls.start + mathCol + 2 + firstClose, ls.start + mathCol + 4 + firstClose, MathDelim);
                    prevBlankOrIndentedCode = false;
                    prevWasBlankLine = false;
                    inTable = false;
                    paraStartLine = lines.size();
                    return true;
                }
                return false;
            }
            size_t closeIdx = lines.size();
            size_t closeCol = 0;
            bool prevMathBlank = false;
            for (size_t k = li + 1; k < lines.size(); ++k) {
                const std::string_view kl = source.substr(lines[k].start, lines[k].end - lines[k].start);
                if (breaksBlockquoteMathContinuation(kl, q.depth, prevMathBlank)) break;
                const auto kp = scanMathLinePrefix(kl, q.depth);
                const std::string_view kb = kl.substr(kp.firstNonSpace);
                prevMathBlank = kb.empty();
                if (kb.size() >= 2 && kb[0] == '$' && kb[1] == '$' &&
                    kb.find_first_not_of(" \t", 2) == std::string_view::npos) {
                    closeIdx = k;
                    closeCol = kp.firstNonSpace;
                    break;
                }
                const size_t tailInBody = findTrailingClosingDoubleDollar(kb);
                if (tailInBody != std::string_view::npos) {
                    closeIdx = k;
                    closeCol = kp.firstNonSpace + tailInBody;
                    break;
                }
            }
            if (closeIdx >= lines.size()) return false;

            struct MathLineMap {
                size_t srcStart = 0;
                size_t srcLen = 0;
                size_t bufStart = 0;
            };
            std::vector<MathLineMap> mapLines;
            std::string mathBuf;

            paintAbs(ls.start + mathCol, ls.start + mathCol + 2, MathDelim);
            if (mathCol + 2 < line.size()) {
                const size_t openBodyOff = ls.start + mathCol + 2;
                const size_t openBodyLen = ls.end - openBodyOff;
                mapLines.push_back({openBodyOff, openBodyLen, mathBuf.size()});
                mathBuf.append(source.substr(openBodyOff, openBodyLen));
                mathBuf.push_back('\n');
            }

            for (size_t k = li + 1; k <= closeIdx; ++k) {
                const auto& ks = lines[k];
                const std::string_view kl = source.substr(ks.start, ks.end - ks.start);
                const auto kp = scanMathLinePrefix(kl, q.depth);
                if (kp.quoteDepth > 0) {
                    paintAbs(ks.start, ks.start + kp.afterQuotes, Quote);
                }
                if (k == closeIdx) {
                    if (closeCol > kp.afterQuotes) {
                        const size_t bodyOff = ks.start + kp.afterQuotes;
                        const size_t bodyLen = closeCol - kp.afterQuotes;
                        mapLines.push_back({bodyOff, bodyLen, mathBuf.size()});
                        mathBuf.append(source.substr(bodyOff, bodyLen));
                        mathBuf.push_back('\n');
                    }
                    paintAbs(ks.start + closeCol, ks.start + closeCol + 2, MathDelim);
                } else {
                    const size_t bodyOff = ks.start + kp.afterQuotes;
                    const size_t bodyLen = ks.end - bodyOff;
                    mapLines.push_back({bodyOff, bodyLen, mathBuf.size()});
                    mathBuf.append(source.substr(bodyOff, bodyLen));
                    mathBuf.push_back('\n');
                }
            }

            for (const auto& ml : mapLines) {
                paintAbs(ml.srcStart, ml.srcStart + ml.srcLen, Math);
            }
            const auto tokens = tokenizeCode(mathBuf, "latex");
            size_t lineIdx = 0;
            for (const auto& sp : tokens) {
                const size_t tStart = sp.start;
                const size_t tEnd = static_cast<size_t>(sp.start) + sp.length;
                const Syntax syn = mathSyntaxFromCodeToken(sp.token);
                while (lineIdx < mapLines.size() &&
                       mapLines[lineIdx].bufStart + mapLines[lineIdx].srcLen <= tStart) {
                    ++lineIdx;
                }
                for (size_t m = lineIdx; m < mapLines.size(); ++m) {
                    const size_t lBufStart = mapLines[m].bufStart;
                    const size_t lBufEnd = lBufStart + mapLines[m].srcLen;
                    if (lBufStart >= tEnd) break;
                    const size_t ov0 = std::max(tStart, lBufStart);
                    const size_t ov1 = std::min(tEnd, lBufEnd);
                    if (ov1 > ov0) {
                        paintAbs(
                            mapLines[m].srcStart + (ov0 - lBufStart),
                            mapLines[m].srcStart + (ov1 - lBufStart),
                            syn);
                    }
                }
            }

            li = closeIdx;
            prevBlankOrIndentedCode = false;
            prevWasBlankLine = false;
            inTable = false;
            paraStartLine = lines.size();
            return true;
        };

        // Check list item marker relative to active container (or top-level outer list if dedented)
        size_t markerW = 0, markerB = 0;
        char markerKind = 0;
        bool isListMarkerLine = false;
        size_t itemIndentCols = q.indent;
        if (relIndent <= 3 && detectListItemMarker(line.substr(bodyAfterContainer), markerW, markerB, markerKind)) {
            isListMarkerLine = true;
            markerB += bodyAfterContainer - first;
        } else if (q.indent < containerCols) {
            size_t outerCols = 0;
            for (size_t idx = listStack.size(); idx > 0; --idx) {
                if (listStack[idx - 1].quoteDepth == q.depth && listStack[idx - 1].contentIndent <= q.indent) {
                    outerCols = listStack[idx - 1].contentIndent;
                    break;
                }
            }
            size_t oRel = 0, oFirst = first;
            const size_t oOff = stripContainerColumns(line, q.contentStart, outerCols, oRel, oFirst);
            if (oRel <= 3 && detectListItemMarker(line.substr(oOff), markerW, markerB, markerKind)) {
                isListMarkerLine = true;
                markerB += oOff - first;
                containerCols = outerCols;
                relIndent = oRel;
            }
        }

        if (isListMarkerLine) {
            while (!listStack.empty() && listStack.back().quoteDepth == q.depth &&
                   (listStack.back().indent > itemIndentCols ||
                    (listStack.back().indent == itemIndentCols && listStack.back().kind != markerKind))) {
                listStack.pop_back();
            }
            if (listStack.empty() || listStack.back().quoteDepth != q.depth ||
                listStack.back().indent != itemIndentCols) {
                listStack.push_back({q.depth, itemIndentCols, itemIndentCols + markerW, markerKind});
            } else {
                listStack.back().contentIndent = itemIndentCols + markerW;
            }

            if (q.depth > 0) paintAbs(ls.start + first, ls.end, Quote);

            // Paint bullet/ordinal marker (`-`, `*`, `+`, or `1.` / `1)`) cleanly up to spaces before content
            size_t markerTokEnd = first;
            if (line[first] == '-' || line[first] == '*' || line[first] == '+') {
                markerTokEnd = first + 1;
            } else {
                while (markerTokEnd < line.size() && digit(line[markerTokEnd])) ++markerTokEnd;
                if (markerTokEnd < line.size() && (line[markerTokEnd] == '.' || line[markerTokEnd] == ')')) ++markerTokEnd;
            }
            paintAbs(ls.start + first, ls.start + markerTokEnd, Marker);

            size_t inlineStart = first + markerB;
            while (inlineStart < line.size() && space(line[inlineStart])) ++inlineStart;
            if (inlineStart + 2 < line.size() && line[inlineStart] == '[' &&
                (line[inlineStart + 1] == ' ' || line[inlineStart + 1] == 'x' || line[inlineStart + 1] == 'X') &&
                line[inlineStart + 2] == ']' &&
                (inlineStart + 3 == line.size() || space(line[inlineStart + 3]))) {
                paintAbs(ls.start + inlineStart, ls.start + inlineStart + 3, Marker);
                inlineStart += 3;
                while (inlineStart < line.size() && space(line[inlineStart])) ++inlineStart;
            }

            if (inlineStart < line.size()) {
                size_t fw = 0;
                char fc = 0;
                if (isFenceOpener(line.substr(inlineStart), fw, fc)) {
                    handleFencedCodeBlock(inlineStart);
                    continue;
                }
                if (line.compare(inlineStart, 2, "$$") == 0 && handleDisplayMathBlock(inlineStart)) {
                    continue;
                }
                paintInlineSpans(styles, ls.start, line, inlineStart, false, q.depth > 0 ? Quote : Normal);
            }
            prevBlankOrIndentedCode = false;
            prevWasBlankLine = false;
            inTable = false;
            paraStartLine = lines.size();
            continue;
        }

        if (prevWasBlankLine) {
            while (!listStack.empty() && listStack.back().quoteDepth == q.depth &&
                   listStack.back().contentIndent > q.indent) {
                listStack.pop_back();
            }
            containerCols = (!listStack.empty() && listStack.back().quoteDepth == q.depth)
                                ? listStack.back().contentIndent
                                : 0;
            stripContainerColumns(line, q.contentStart, containerCols, relIndent, relFirst);
        }

        const char c = line[first];
        const size_t repeated = (c == '`' || c == '~') ? run(line, first, c) : 0;

        // 1. Fenced code block (```lang or ~~~lang), including inside blockquotes & nested lists
        if (relIndent <= 3 && repeated >= 3 &&
            (c == '~' || line.find('`', first + repeated) == std::string_view::npos)) {
            handleFencedCodeBlock(first);
            continue;
        }

        // 2. Display Math Block ($$ ... $$ single-line or multi-line)
        if (relIndent <= 3 && c == '$' && first + 1 < line.size() && line[first + 1] == '$') {
            if (handleDisplayMathBlock(first)) {
                continue;
            }
        }

        // 3. Indented code block (CommonMark: ONLY if preceded by blank line or indented code)
        if (relIndent >= 4 && prevBlankOrIndentedCode) {
            paintAbs(ls.start + q.contentStart, ls.end, Code);
            prevBlankOrIndentedCode = true;
            prevWasBlankLine = false;
            inTable = false;
            paraStartLine = lines.size();
            continue;
        }

        // 4. Default quote body background style before inner block/inline detection
        if (q.depth > 0) {
            paintAbs(ls.start + first, ls.end, Quote);
        }

        // 5. GitHub/Obsidian Callout header inside blockquote (> [!NOTE], > [!TIP]+ title, ...)
        if (q.depth > 0 && looksCalloutTag(line.substr(first))) {
            const size_t closeBr = line.find(']', first);
            if (closeBr != std::string_view::npos) {
                size_t tagEnd = closeBr + 1;
                if (tagEnd < line.size() && (line[tagEnd] == '+' || line[tagEnd] == '-')) ++tagEnd;
                paintAbs(ls.start + first, ls.start + tagEnd, Heading);
                if (tagEnd < line.size()) {
                    paintInlineSpans(styles, ls.start, line, tagEnd, false, Quote);
                }
            }
            prevBlankOrIndentedCode = false;
            prevWasBlankLine = false;
            inTable = false;
            paraStartLine = lines.size();
            continue;
        }

        const size_t hashes = (c == '#') ? run(line, first, '#') : 0;
        const size_t underline = (c == '=' || c == '-') ? run(line, first, c) : 0;

        bool isTableLine = false;
        if (relIndent <= 3 && hashes > 0 && hashes <= 6 &&
            (first + hashes == line.size() || space(line[first + hashes]))) {
            // ATX Heading (# .. ######) with inline formatting preserved
            paintAbs(ls.start + first, ls.end, Heading);
            paintInlineSpans(styles, ls.start, line, first + hashes, false, Heading);
            inTable = false;
            paraStartLine = lines.size();
        } else if (q.depth == 0 && relIndent <= 3 && underline > 0 && paraStartLine < li &&
                   line.find_first_not_of(" \t", first + underline) == std::string_view::npos) {
            // Setext heading underline (=== or --- directly below paragraph lines)
            for (size_t pl = paraStartLine; pl < li; ++pl) {
                for (size_t p = lines[pl].start; p < lines[pl].end; ++p) {
                    if (styles[p] == Normal) styles[p] = Heading;
                }
            }
            paintAbs(ls.start + first, ls.end, Marker);
            inTable = false;
            paraStartLine = lines.size();
            prevBlankOrIndentedCode = false;
            prevWasBlankLine = false;
            continue;
        } else if (relIndent <= 3 && isHrLine(line, first)) {
            // Standalone Horizontal Rule (---, ***, ___)
            paintAbs(ls.start + first, ls.end, Marker);
            inTable = false;
            paraStartLine = lines.size();
            prevBlankOrIndentedCode = false;
            prevWasBlankLine = false;
            continue;
        } else if (isTableSeparatorLine(line, first)) {
            // GFM Table alignment separator row (| --- | :---: | ---: |)
            paintAbs(ls.start + first, ls.end, TablePipe);
            inTable = true;
            paraStartLine = lines.size();
            prevBlankOrIndentedCode = false;
            prevWasBlankLine = false;
            continue;
        } else {
            // Detect Markdown pipe table row (starts with '|', followed by separator row, or body row inside table)
            bool isHeaderRow = false;
            if (line.find('|', first) != std::string_view::npos) {
                const bool nextIsSep = (li + 1 < lines.size()) &&
                    isTableSeparatorLine(
                        source.substr(lines[li + 1].start, lines[li + 1].end - lines[li + 1].start),
                        scanQuotePrefix(source.substr(lines[li + 1].start, lines[li + 1].end - lines[li + 1].start)).firstNonSpace);
                if (c == '|' || nextIsSep || inTable) {
                    isTableLine = true;
                    isHeaderRow = nextIsSep;
                    if (nextIsSep) {
                        inTable = true;
                        paintAbs(ls.start + first, ls.end, Strong);
                    }
                } else {
                    inTable = false;
                }
            } else {
                inTable = false;
            }

            paintInlineSpans(
                styles,
                ls.start,
                line,
                first,
                isTableLine,
                q.depth > 0 ? Quote : (isHeaderRow ? Strong : Normal));
            if (!isTableLine && q.depth == 0) {
                if (paraStartLine >= lines.size()) paraStartLine = li;
            } else {
                paraStartLine = lines.size();
            }
        }

        prevBlankOrIndentedCode = false;
        prevWasBlankLine = false;
    }
}

std::vector<unsigned char> highlight(std::string_view source) {
    std::vector<unsigned char> styles;
    highlightInto(source, styles);
    return styles;
}

// ---------------------------------------------------------------------------
// 连续多余空行预处理：严格保持标准 Markdown 单换行与单空行分段语义，
// 并将块间超过 1 行的连续空行（k >= 2）编码为内部哨兵围栏块（携带额外空行数 k - 1）
// ---------------------------------------------------------------------------

namespace {

bool detectListItemMarker(std::string_view body, size_t& markerWidth, size_t& markerBytes, char& markerKind) {
    if (body.empty() || isHrLine(body, 0)) return false;
    const char c = body[0];
    if (c == '-' || c == '*' || c == '+') {
        if (body.size() == 1) {
            markerKind = c;
            markerWidth = 2;
            markerBytes = 1;
            return true;
        }
        if (space(body[1])) {
            size_t spCols = 0;
            size_t p = 1;
            while (p < body.size() && space(body[p])) {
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
    if (digit(c)) {
        size_t d = 0;
        while (d < body.size() && d < 9 && digit(body[d])) ++d;
        if (d > 0 && d < body.size() && (body[d] == '.' || body[d] == ')')) {
            if (d + 1 == body.size()) {
                markerKind = body[d];
                markerWidth = d + 2;
                markerBytes = d + 1;
                return true;
            }
            if (space(body[d + 1])) {
                size_t spCols = 0;
                size_t p = d + 1;
                while (p < body.size() && space(body[p])) {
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

bool isFenceOpener(std::string_view s, size_t& widthOut, char& charOut) {
    if (s.empty()) return false;
    const char fc = s[0];
    if (fc != '`' && fc != '~') return false;
    const size_t rep = run(s, 0, fc);
    if (rep < 3) return false;
    if (fc == '`' && s.find('`', rep) != std::string_view::npos) return false;
    widthOut = rep;
    charOut = fc;
    return true;
}

std::string makeQuotePrefix(int depth, bool trailingSpace) {
    std::string out;
    if (depth <= 0) return out;
    out.reserve(static_cast<size_t>(depth) * 2);
    for (int i = 0; i < depth; ++i) {
        if (i > 0) out.push_back(' ');
        out.push_back('>');
    }
    if (trailingSpace) out.push_back(' ');
    return out;
}

} // namespace

std::string preserveExtraBlankLines(std::string_view markdown) {
    if (markdown.empty()) return {};

    struct ParsedLine {
        std::string_view text;
        bool hadNewline = false;
        int quoteDepth = 0;
        size_t indent = 0;
        std::string_view body;
        bool isBlank = false;
    };

    std::vector<ParsedLine> lines;
    for (size_t pos = 0; pos < markdown.size();) {
        const size_t nl = markdown.find('\n', pos);
        std::string_view raw;
        bool hadNl = false;
        if (nl == std::string_view::npos) {
            raw = markdown.substr(pos);
            pos = markdown.size();
        } else {
            raw = markdown.substr(pos, nl - pos);
            hadNl = true;
            pos = nl + 1;
        }
        if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1);
        const auto q = scanQuotePrefix(raw);
        ParsedLine pl{};
        pl.text = raw;
        pl.hadNewline = hadNl;
        pl.quoteDepth = q.depth;
        pl.indent = q.indent;
        pl.body = raw.substr(q.firstNonSpace);
        pl.isBlank = pl.body.empty();
        lines.push_back(pl);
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

    bool seenContent = false;
    int lastContentQuoteDepth = 0;
    bool prevWasBlankOrIndented = true;
    bool inIndentedCode = false;
    int indentedCodeQuoteDepth = 0;
    size_t indentedCodeBaseIndent = 0;

    std::string out;
    out.reserve(markdown.size() + 64);

    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& li = lines[i];

        // 1. Inside an open fenced code block (including __moying_math_block__): pass through verbatim
        if (fenceWidth > 0) {
            out.append(li.text);
            if (li.hadNewline) out.push_back('\n');

            if (li.quoteDepth < fenceQuoteDepth) {
                fenceWidth = 0;
            } else if (!li.isBlank && li.quoteDepth == fenceQuoteDepth &&
                       li.indent >= fenceBaseIndent && li.indent <= fenceBaseIndent + 3 &&
                       li.body[0] == fenceChar) {
                const size_t rep = run(li.body, 0, fenceChar);
                if (rep >= fenceWidth && li.body.find_first_not_of(" \t", rep) == std::string_view::npos) {
                    fenceWidth = 0;
                }
            }
            seenContent = true;
            lastContentQuoteDepth = fenceQuoteDepth;
            prevWasBlankOrIndented = false;
            inIndentedCode = false;
            continue;
        }

        // 2. Run of consecutive blank lines at the same blockquote depth
        if (li.isBlank) {
            const int bq = li.quoteDepth;
            size_t j = i + 1;
            while (j < lines.size() && lines[j].isBlank && lines[j].quoteDepth == bq) ++j;
            const size_t runLen = j - i;

            int minInterQ = bq;
            size_t nextIdx = j;
            while (nextIdx < lines.size() && lines[nextIdx].isBlank) {
                minInterQ = std::min(minInterQ, lines[nextIdx].quoteDepth);
                ++nextIdx;
            }

            bool emitSpacer = (runLen >= 2) &&
                              seenContent && lastContentQuoteDepth >= bq &&
                              nextIdx < lines.size() && lines[nextIdx].quoteDepth >= bq && minInterQ >= bq;

            // Never split an indented code block across blank lines
            if (emitSpacer && inIndentedCode && indentedCodeQuoteDepth == bq &&
                lines[nextIdx].quoteDepth == bq && lines[nextIdx].indent >= indentedCodeBaseIndent + 4) {
                emitSpacer = false;
            }

            if (emitSpacer) {
                size_t spacerIndent = 0;
                const auto& nextLi = lines[nextIdx];
                size_t nextMarkerW = 0;
                size_t nextMarkerB = 0;
                char nextMarkerKind = 0;
                const bool nextIsList = (nextLi.quoteDepth == bq) &&
                                        detectListItemMarker(nextLi.body, nextMarkerW, nextMarkerB, nextMarkerKind);

                for (size_t s = listStack.size(); s-- > 0;) {
                    if (listStack[s].quoteDepth != bq) continue;
                    const auto& lv = listStack[s];
                    if (nextLi.quoteDepth > bq) {
                        size_t firstQuoteCol = 0;
                        for (char ch : nextLi.text) {
                            if (ch == ' ') ++firstQuoteCol;
                            else if (ch == '\t') firstQuoteCol += 4;
                            else break;
                        }
                        if (firstQuoteCol >= lv.contentCol) {
                            spacerIndent = lv.contentCol;
                            break;
                        }
                    } else {
                        if (nextLi.indent >= lv.contentCol) {
                            spacerIndent = lv.contentCol;
                            break;
                        }
                        if (nextIsList && nextLi.indent >= lv.markerIndent &&
                            nextLi.indent < lv.contentCol && nextMarkerKind == lv.markerKind) {
                            spacerIndent = lv.contentCol;
                            break;
                        }
                    }
                }

                const std::string blankSep = makeQuotePrefix(bq, false);
                const std::string qPrefix = makeQuotePrefix(bq, true);

                out.append(blankSep);
                out.push_back('\n');

                out.append(qPrefix);
                out.append(spacerIndent, ' ');
                out.append("```");
                out.append(kBlankSpacerFenceLang);
                out.push_back('\n');

                out.append(qPrefix);
                out.append(spacerIndent, ' ');
                out.append(std::to_string(runLen - 1));
                out.push_back('\n');

                out.append(qPrefix);
                out.append(spacerIndent, ' ');
                out.append("```\n");

                out.append(blankSep);
                if (lines[j - 1].hadNewline) out.push_back('\n');

                while (!listStack.empty() &&
                       (listStack.back().quoteDepth > bq ||
                        (listStack.back().quoteDepth == bq && listStack.back().contentCol > spacerIndent))) {
                    listStack.pop_back();
                }
                prevWasBlankOrIndented = true;
                inIndentedCode = false;
            } else {
                for (size_t k = i; k < j; ++k) {
                    out.append(lines[k].text);
                    if (lines[k].hadNewline) out.push_back('\n');
                }
                prevWasBlankOrIndented = true;
                if (!inIndentedCode || indentedCodeQuoteDepth != bq) {
                    inIndentedCode = false;
                }
            }

            i = j - 1;
            continue;
        }

        // 3. Non-blank line: update open list stack & detect indented/fenced code blocks
        while (!listStack.empty() && listStack.back().quoteDepth > li.quoteDepth) {
            listStack.pop_back();
        }
        size_t markerW = 0;
        size_t markerB = 0;
        char markerKind = 0;
        const bool isList = detectListItemMarker(li.body, markerW, markerB, markerKind);
        while (!listStack.empty() && listStack.back().quoteDepth == li.quoteDepth &&
               li.indent < listStack.back().contentCol) {
            if (isList && li.indent >= listStack.back().markerIndent && markerKind == listStack.back().markerKind) {
                listStack.pop_back();
                break;
            }
            if (prevWasBlankOrIndented) {
                listStack.pop_back();
            } else {
                break;
            }
        }

        size_t baseIndent = (!listStack.empty() && listStack.back().quoteDepth == li.quoteDepth)
            ? listStack.back().contentCol
            : 0;

        if (prevWasBlankOrIndented && li.indent >= baseIndent + 4) {
            inIndentedCode = true;
            indentedCodeQuoteDepth = li.quoteDepth;
            indentedCodeBaseIndent = baseIndent;
            prevWasBlankOrIndented = true;
            seenContent = true;
            lastContentQuoteDepth = li.quoteDepth;
            out.append(li.text);
            if (li.hadNewline) out.push_back('\n');
            continue;
        }

        inIndentedCode = false;

        if (isList && li.indent <= baseIndent + 3) {
            listStack.push_back({li.quoteDepth, li.indent, li.indent + markerW, markerKind});
            baseIndent = listStack.back().contentCol;
            if (markerB < li.body.size()) {
                size_t fw = 0;
                char fc = 0;
                if (isFenceOpener(li.body.substr(markerB), fw, fc)) {
                    fenceWidth = fw;
                    fenceChar = fc;
                    fenceQuoteDepth = li.quoteDepth;
                    fenceBaseIndent = baseIndent;
                }
            }
        } else if (li.indent <= baseIndent + 3) {
            size_t fw = 0;
            char fc = 0;
            if (isFenceOpener(li.body, fw, fc)) {
                fenceWidth = fw;
                fenceChar = fc;
                fenceQuoteDepth = li.quoteDepth;
                fenceBaseIndent = baseIndent;
            }
        }

        out.append(li.text);
        if (li.hadNewline) out.push_back('\n');
        seenContent = true;
        lastContentQuoteDepth = li.quoteDepth;
        prevWasBlankOrIndented = false;
    }

    return out;
}

// ---------------------------------------------------------------------------
// Legacy RTF Markdown renderer (retained for core tests & compatibility)
// 传统 RTF 渲染子系统：通过 md4c 解析回调流式输出 RTF 控制词，保留用于核心测试与兼容
// ---------------------------------------------------------------------------

namespace {
// RTF 排版上下文：维护输出缓冲、嵌套引用/列表状态以及表格列数与单元格状态
struct Layout {
    std::string rtf;
    int width;
    int baseHalfPt = 23;
    int quotes = 0, image = 0, tableColumns = 0, tableCell = 0;
    bool tableHead = false, openPara = false, inCode = false, inBlankSpacer = false;
    struct List { bool ordered; unsigned index; };
    std::vector<List> lists;
    std::string prefix;
    std::string blankSpacerBuf;

    // 将 Unicode 码点编码为 RTF \uN? 序列（BMP 之外码点拆分为 UTF-16 代理对）
    void unicode(unsigned cp) {
        if ((cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff || !cp) cp = 0xfffd;
        if (cp > 0xffff) {
            const unsigned pair = cp - 0x10000;
            unicodeUnit(0xd800 + (pair >> 10));
            unicodeUnit(0xdc00 + (pair & 0x3ff));
        } else unicodeUnit(cp);
    }
    void unicodeUnit(unsigned cp) {
        rtf += "\\u" + std::to_string(cp > 32767 ? static_cast<int>(cp) - 65536 : static_cast<int>(cp)) + '?';
    }
    void text(std::string_view t) {
        for (size_t i = 0; i < t.size();) {
            const auto c = static_cast<unsigned char>(t[i]);
            if (c < 0x80) {
                if (c == '\\' || c == '{' || c == '}') rtf += '\\';
                if (c == '\t') rtf += "\\tab ";
                else if (c == '\n' || (c == '\r' && (i + 1 == t.size() || t[i + 1] != '\n'))) rtf += "\\line ";
                else if (c >= 32) rtf += static_cast<char>(c);
                ++i;
            } else {
                size_t count = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
                const auto decoded = toWide(t.substr(i, count));
                if (decoded.empty()) { unicode(0xfffd); ++i; }
                else {
                    for (auto ch : decoded) unicodeUnit(static_cast<unsigned>(ch));
                    i += count;
                }
            }
        }
    }
    void finish() {
        if (openPara) { rtf += "\\par\n}"; openPara = false; }
    }
    void paragraph(int font = 0, int size = -1, int before = 0, int after = 175, const char* extra = "") {
        finish();
        if (size <= 0) size = baseHalfPt;
        const auto indent = std::min(8, quotes + static_cast<int>(lists.size())) * 260;
        rtf += "{\\pard\\plain\\f" + std::to_string(font) + "\\cf1\\fs" + std::to_string(size) +
            "\\li" + std::to_string(indent) + "\\sb" + std::to_string(before) + "\\sa" + std::to_string(after) +
            "\\sl310\\slmult1";
        if (quotes) rtf += "\\cf3";
        rtf += extra;
        rtf += ' ';
        if (quotes) {
            rtf += "{\\cf2\\b ";
            unicode(0x258E);
            rtf += " } ";
        }
        if (!prefix.empty()) {
            rtf += "{\\cf2\\b ";
            text(prefix);
            rtf += "}  ";
            prefix.clear();
        }
        openPara = true;
    }
    void ensure() { if (!openPara && !tableColumns && !inCode) paragraph(0, baseHalfPt, 0, lists.empty() ? 175 : 75); }
    // 将 HTML 数字实体（十进制/十六进制）或命名实体解码为 RTF Unicode 输出
    void entity(std::string_view t) {
        if (t.size() > 3 && t[1] == '#') {
            const bool hex = t[2] == 'x' || t[2] == 'X';
            unsigned cp = 0;
            const auto end = t.data() + t.size() - 1;
            const auto result = std::from_chars(t.data() + (hex ? 3 : 2), end, cp, hex ? 16 : 10);
            if (result.ec == std::errc{} && result.ptr == end) unicode(cp);
            else unicode(0xfffd);
        } else if (const auto* item = entity_lookup(t.data(), t.size())) {
            unicode(item->codepoints[0]);
            if (item->codepoints[1]) unicode(item->codepoints[1]);
        } else text(t);
    }
    void row() {
        rtf += "\\trowd\\trgaph90\\trleft0";
        for (int i = 1; i <= tableColumns; ++i) {
            rtf += "\\clbrdrb\\brdrs\\brdrw12\\brdrcf5";
            if (tableHead) rtf += "\\clcbpat4";
            rtf += "\\cellx" + std::to_string(width * i / tableColumns);
        }
        rtf += '\n';
    }
};

// 异常隔离包装器：防止 C++ 异常跨越 md4c 的 C 回调边界，出错时返回非零码中止解析
template<class F> int safe(void* data, F&& fn) noexcept {
    try { fn(*static_cast<Layout*>(data)); return 0; }
    catch (...) { return 1; }
}

// md4c 块级节点进入回调：输出引用、列表、标题阶梯字号、分隔线、单格代码块及表格结构
int enterBlock(MD_BLOCKTYPE type, void* detail, void* data) {
    return safe(data, [&](Layout& l) {
        switch (type) {
        case MD_BLOCK_QUOTE: l.finish(); ++l.quotes; break;
        case MD_BLOCK_UL: l.finish(); l.lists.push_back({false, 0}); break;
        case MD_BLOCK_OL: l.finish(); l.lists.push_back({true, static_cast<MD_BLOCK_OL_DETAIL*>(detail)->start}); break;
        case MD_BLOCK_LI: {
            l.finish();
            auto& list = l.lists.back();
            auto& info = *static_cast<MD_BLOCK_LI_DETAIL*>(detail);
            l.prefix = info.is_task ? (info.task_mark == ' ' ? u8"\u2610" : u8"\u2611") :
                list.ordered ? std::to_string(list.index) + "." : u8"\u2022";
            if (list.ordered) ++list.index;
            break;
        }
        case MD_BLOCK_H: {
            const auto level = std::clamp(static_cast<MD_BLOCK_H_DETAIL*>(detail)->level, 1u, 6u);
            const int scale = std::max(18, l.baseHalfPt);
            const int sizes[] = {
                scale * 19 / 10, scale * 15 / 10, scale * 13 / 10,
                scale * 115 / 100, scale, std::max(18, scale - 2)
            };
            const char* extra = level == 1 ? "\\b\\brdrb\\brdrs\\brdrw10\\brdrcf5\\brsp90" : "\\b";
            l.paragraph(0, sizes[level - 1], level <= 2 ? 200 : 120, level == 1 ? 160 : 115, extra);
            break;
        }
        case MD_BLOCK_P: l.paragraph(0, l.baseHalfPt, 0, l.lists.empty() ? 175 : 75); break;
        case MD_BLOCK_HR:
            l.paragraph(0, 6, 90, 170, "\\brdrb\\brdrs\\brdrw15\\brdrcf5");
            l.rtf += "\\~";
            l.finish();
            break;
        case MD_BLOCK_CODE: {
            const auto* cd = static_cast<const MD_BLOCK_CODE_DETAIL*>(detail);
            if (cd && cd->lang.text && std::string_view(cd->lang.text, cd->lang.size) == kBlankSpacerFenceLang) {
                l.finish();
                l.inBlankSpacer = true;
                l.blankSpacerBuf.clear();
                break;
            }
            l.finish();
            const int codeFs = std::max(18, l.baseHalfPt - 2);
            l.rtf += "\\trowd\\trgaph140\\trleft0\\clcbpat4\\clbrdrl\\brdrs\\brdrw42\\brdrcf2\\cellx" +
                std::to_string(l.width) + "\n{\\pard\\intbl\\plain\\f1\\cf6\\fs" +
                std::to_string(codeFs) + "\\sb110\\sa110\\sl280\\slmult1 ";
            l.inCode = true;
            break;
        }
        case MD_BLOCK_TABLE:
            l.finish();
            l.tableColumns = static_cast<int>(static_cast<MD_BLOCK_TABLE_DETAIL*>(detail)->col_count);
            break;
        case MD_BLOCK_THEAD: l.tableHead = true; break;
        case MD_BLOCK_TR:
            l.tableCell = 0;
            if (l.tableColumns <= 16) l.row();
            else l.rtf += "{\\pard\\plain\\f0\\cf1\\fs20 ";
            break;
        case MD_BLOCK_TH:
        case MD_BLOCK_TD:
            if (l.tableColumns <= 16) {
                const auto alignment = static_cast<MD_BLOCK_TD_DETAIL*>(detail)->align;
                const int cellFs = std::max(18, l.baseHalfPt - 1);
                l.rtf += "{\\pard\\intbl\\plain\\f0\\cf1\\fs" + std::to_string(cellFs) + "\\sb95\\sa95";
                if (alignment == MD_ALIGN_CENTER) l.rtf += "\\qc";
                if (alignment == MD_ALIGN_RIGHT) l.rtf += "\\qr";
                if (type == MD_BLOCK_TH) l.rtf += "\\b";
                l.rtf += ' ';
            } else if (l.tableCell > 0) l.rtf += "\\tab ";
            ++l.tableCell;
            break;
        default: break;
        }
    });
}

// md4c 块级节点离开回调：闭合段落、代码块尾部换行清理及表格行/表收尾
int leaveBlock(MD_BLOCKTYPE type, void*, void* data) {
    return safe(data, [&](Layout& l) {
        switch (type) {
        case MD_BLOCK_QUOTE: l.finish(); --l.quotes; break;
        case MD_BLOCK_UL:
        case MD_BLOCK_OL: l.finish(); l.lists.pop_back(); break;
        case MD_BLOCK_LI:
            if (!l.prefix.empty()) l.ensure();
            l.finish();
            break;
        case MD_BLOCK_P:
        case MD_BLOCK_H: l.finish(); break;
        case MD_BLOCK_CODE:
            if (l.inBlankSpacer) {
                l.inBlankSpacer = false;
                int extraLines = 0;
                const char* s = l.blankSpacerBuf.data();
                const char* e = s + l.blankSpacerBuf.size();
                while (s < e && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) ++s;
                while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) --e;
                const auto res = std::from_chars(s, e, extraLines);
                if (res.ec == std::errc{} && res.ptr == e && extraLines > 0) {
                    extraLines = std::min(extraLines, 1000);
                    for (int k = 0; k < extraLines; ++k) {
                        l.paragraph(0, l.baseHalfPt, 0, 0);
                        l.rtf += "\\~";
                        l.finish();
                    }
                }
                l.blankSpacerBuf.clear();
                break;
            }
            if (l.rtf.size() >= 6 && l.rtf.compare(l.rtf.size() - 6, 6, "\\line ") == 0)
                l.rtf.resize(l.rtf.size() - 6);
            l.rtf += "\\cell }\\row\n{\\pard\\fs10 \\par}\n";
            l.inCode = false;
            break;
        case MD_BLOCK_TH:
        case MD_BLOCK_TD: if (l.tableColumns <= 16) l.rtf += "\\cell }"; break;
        case MD_BLOCK_TR: l.rtf += l.tableColumns <= 16 ? "\\row\n" : "\\par}\n"; break;
        case MD_BLOCK_THEAD: l.tableHead = false; break;
        case MD_BLOCK_TABLE: l.tableColumns = 0; l.rtf += "{\\pard\\fs12 \\par}"; break;
        default: break;
        }
    });
}

int enterSpan(MD_SPANTYPE type, void*, void* data) {
    return safe(data, [&](Layout& l) {
        l.ensure();
        switch (type) {
        case MD_SPAN_EM: l.rtf += "{\\i "; break;
        case MD_SPAN_STRONG: l.rtf += "{\\b "; break;
        case MD_SPAN_DEL: l.rtf += "{\\strike "; break;
        case MD_SPAN_CODE: l.rtf += "{\\f1\\highlight4\\cf6 "; break;
        case MD_SPAN_A: l.rtf += "{\\cf2\\ul "; break;
        case MD_SPAN_IMG: l.rtf += "{\\i\\cf3 "; l.text(u8"[\u56FE\u7247\uFF1A"); ++l.image; break;
        case MD_SPAN_LATEXMATH:
        case MD_SPAN_LATEXMATH_DISPLAY: l.rtf += "{\\f1\\cf2 "; break;
        default: l.rtf += '{'; break;
        }
    });
}

int leaveSpan(MD_SPANTYPE type, void*, void* data) {
    return safe(data, [&](Layout& l) {
        if (type == MD_SPAN_IMG) { l.text("]"); --l.image; }
        l.rtf += '}';
    });
}

int writeText(MD_TEXTTYPE type, const char* text, MD_SIZE count, void* data) {
    return safe(data, [&](Layout& l) {
        if (l.inBlankSpacer) {
            if (text && count > 0) l.blankSpacerBuf.append(text, count);
            return;
        }
        l.ensure();
        switch (type) {
        case MD_TEXT_NULLCHAR: l.unicode(0xfffd); break;
        case MD_TEXT_BR: l.rtf += "\\line "; break;
        case MD_TEXT_SOFTBR: l.rtf += ' '; break;
        case MD_TEXT_ENTITY: l.entity({text, count}); break;
        default: l.text({text, count}); break;
        }
    });
}
// 将宽字符字体名转义为 RTF fonttbl 可接受的 ASCII/Unicode 序列
std::string rtfEscapeFontName(std::wstring_view name) {
    std::string out;
    out.reserve(name.size() + 8);
    for (wchar_t ch : name) {
        const unsigned cp = static_cast<unsigned>(ch);
        if (cp < 0x80) {
            const char c = static_cast<char>(cp);
            if (c == '\\' || c == '{' || c == '}' || c == ';') out.push_back('\\');
            if (cp >= 32) out.push_back(c);
        } else {
            const int signedUnit = cp > 32767 ? static_cast<int>(cp) - 65536 : static_cast<int>(cp);
            out += "\\u" + std::to_string(signedUnit) + '?';
        }
    }
    return out;
}
} // namespace

// 使用 md4c 将 Markdown 源码渲染为完整 RTF 文档字符串
std::string renderMarkdown(std::string_view source, const PreviewColors& colors, int widthTwips, int baseFontPt) {
    Layout layout{};
    layout.width = std::clamp(widthTwips, 900, 24000);
    layout.baseHalfPt = std::clamp(baseFontPt, 9, 20) * 2;
    const std::string sysFont = rtfEscapeFontName(readSystemDefaultFontFamily());
    layout.rtf = "{\\rtf1\\ansi\\deff0\\uc1{\\fonttbl{\\f0\\fnil\\fcharset1 " + sysFont + ";}"
        "{\\f1\\fnil\\fcharset1 " + sysFont + ";}}{\\colortbl;";
    for (const auto color : colors) {
        layout.rtf += "\\red" + std::to_string(color & 255) + "\\green" + std::to_string((color >> 8) & 255) +
            "\\blue" + std::to_string((color >> 16) & 255) + ';';
    }
    layout.rtf += "}\n";
    MD_PARSER parser{};
    parser.flags = MD_DIALECT_GITHUB | MD_FLAG_NOHTML | MD_FLAG_LATEXMATHSPANS;
    parser.enter_block = enterBlock;
    parser.leave_block = leaveBlock;
    parser.enter_span = enterSpan;
    parser.leave_span = leaveSpan;
    parser.text = writeText;
    const std::string processed = preserveExtraBlankLines(source);
    if (processed.size() > std::numeric_limits<MD_SIZE>::max() ||
        md_parse(processed.empty() ? "" : processed.data(), static_cast<MD_SIZE>(processed.size()), &parser, &layout)) return {};
    layout.finish();
    layout.rtf += '}';
    return layout.rtf;
}

} // namespace moying
