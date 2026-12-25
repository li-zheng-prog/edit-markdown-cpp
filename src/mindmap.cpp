// ============================================================================
// @file    src/mindmap.cpp
// @module  layout.mindmap
// @layer   Layout
// @brief   Mermaid/Markdown mindmap parser, fence line scanner, and tree layout.
// @deps    mindmap.h, document.h, syntax.h, STL (<algorithm>, <cmath>,
//          <limits>, <utility>)
// @exports Implements mindmap.h (isMindmapFenceLang, isMindmapFenceBlock,
//          scanFencedCodeBlocks, parseMindmap, layoutMindmap) and internal
//          Mermaid/Markdown parsers and recursive tree placer.
// @index
//   [SECTION:TEXT_AND_LABEL_CLEANUP] Line splitting, label cleanup, and ID helpers
//   [SECTION:MERMAID_MINDMAP_PARSER] Mermaid shape-delimiter and indentation parser
//   [SECTION:MARKDOWN_MINDMAP_PARSER] Markdown heading and nested list parser
//   [SECTION:TREE_MEASUREMENT_AND_PLACEMENT] Subtree measurement, placement, and bounds
//   [SECTION:FENCE_DETECTION_AND_SCANNER] Fence detection and CommonMark line scanner
//   [SECTION:PUBLIC_PARSE_AND_LAYOUT_API] Public parseMindmap and layoutMindmap
// @invariants
//   - Tab characters count as 4 indentation columns across all parsers and
//     CommonMark fence scanning.
//   - Tree materialization enforces a depth guard of 64 to avoid stack overflow.
//   - Multiple top-level roots are wrapped under a synthetic "Mind Map" root.
//   - Bidirectional layout disables root collapse and splits depth-1 children
//     into contiguous right/left groups minimizing vertical height imbalance.
// ============================================================================

#include "mindmap.h"
#include "document.h"
#include "syntax.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:TEXT_AND_LABEL_CLEANUP] Line splitting, label cleanup, and ID helpers
// ----------------------------------------------------------------------------

bool isSpace(char c) { return c == ' ' || c == '\t'; }

char toLowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string_view trimSpaces(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

bool startsWithCaseInsensitive(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (toLowerAscii(s[i]) != toLowerAscii(prefix[i])) return false;
    }
    return true;
}

bool isMermaidMindmapHeader(std::string_view line) {
    const auto t = trimSpaces(line);
    if (!startsWithCaseInsensitive(t, "mindmap")) return false;
    if (t.size() == 7) return true;
    const char next = t[7];
    return next == ' ' || next == '\t' || next == '%';
}

struct RawLine {
    std::string_view text;
    int lineIndex = 0;
    int indent = 0;
    std::string_view trimmed;
};

// Splits UTF-8 text into CRLF-normalized lines with column indentation (tab = 4).
std::vector<RawLine> splitLines(std::string_view utf8) {
    std::vector<RawLine> lines;
    int lineIdx = 0;
    size_t pos = 0;
    while (pos <= utf8.size()) {
        const size_t nl = utf8.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? utf8.size() : nl;
        std::string_view slice = utf8.substr(pos, end - pos);
        if (!slice.empty() && slice.back() == '\r') slice.remove_suffix(1);

        int indent = 0;
        size_t first = 0;
        while (first < slice.size() && (slice[first] == ' ' || slice[first] == '\t')) {
            indent += (slice[first] == '\t') ? 4 : 1;
            ++first;
        }
        RawLine rl{};
        rl.text = slice;
        rl.lineIndex = lineIdx++;
        rl.indent = indent;
        rl.trimmed = trimSpaces(slice.substr(first));
        lines.push_back(rl);

        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return lines;
}

// Converts literal "\n" escapes and HTML <br>/<br/> tags inside labels to '\n'
// while preserving content inside inline backtick code spans.
std::string replaceLineBreaksInLabel(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '`') {
            const size_t close = s.find('`', i + 1);
            if (close != std::string_view::npos && close > i + 1) {
                out.append(s.substr(i, close - i + 1));
                i = close + 1;
                continue;
            }
        }
        if (s[i] == '\\' && i + 1 < s.size()) {
            if (s[i + 1] == '\\') {
                out.push_back('\\');
                i += 2;
                continue;
            }
            if (s[i + 1] == 'n') {
                out.push_back('\n');
                i += 2;
                continue;
            }
        }
        if (s[i] == '<') {
            const size_t close = s.find('>', i + 1);
            if (close != std::string_view::npos && close - i <= 8) {
                std::string_view inner = trimSpaces(s.substr(i + 1, close - i - 1));
                if (inner.size() >= 2 && toLowerAscii(inner[0]) == 'b' && toLowerAscii(inner[1]) == 'r') {
                    std::string_view rest = trimSpaces(inner.substr(2));
                    if (rest.empty() || rest == "/") {
                        out.push_back('\n');
                        i = close + 1;
                        continue;
                    }
                }
            }
        }
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

// Strips inline Markdown formatting (links, code spans, emphasis) into plain
// label text while preserving intra-word underscores and dunder identifiers.
std::string cleanInlineMarkdownLabelImpl(std::string_view s, int depth) {
    static constexpr int kMaxInlineDepth = 32;
    if (depth >= kMaxInlineDepth) return std::string(s);

    std::string out;
    out.reserve(s.size());

    auto isAsciiPunct = [](char c) -> bool {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 0x21u && u <= 0x2Fu) || (u >= 0x3Au && u <= 0x40u) ||
               (u >= 0x5Bu && u <= 0x60u) || (u >= 0x7Bu && u <= 0x7Eu);
    };

    bool noMoreBackticks = false;
    bool noMoreDoubleStar = false;
    bool noMoreDoubleUnder = false;
    bool noMoreDoubleTilde = false;
    bool noMoreSingleStar = false;

    for (size_t i = 0; i < s.size();) {
        if (s[i] == '\\' && i + 1 < s.size() && isAsciiPunct(s[i + 1])) {
            out.push_back(s[i + 1]);
            i += 2;
            continue;
        }
        if (s[i] == '[' || (s[i] == '!' && i + 1 < s.size() && s[i + 1] == '[')) {
            const size_t lb = (s[i] == '!') ? i + 1 : i;
            size_t j = lb + 1;
            int bdepth = 1;
            while (j < s.size() && bdepth > 0) {
                if (s[j] == '\\' && j + 1 < s.size()) { j += 2; continue; }
                if (s[j] == '[') ++bdepth;
                else if (s[j] == ']') --bdepth;
                ++j;
            }
            if (bdepth == 0 && j < s.size() && s[j] == '(') {
                size_t k = j + 1;
                int pDepth = 1;
                while (k < s.size() && pDepth > 0) {
                    if (s[k] == '\\' && k + 1 < s.size()) { k += 2; continue; }
                    if (s[k] == '(') ++pDepth;
                    else if (s[k] == ')') --pDepth;
                    ++k;
                }
                if (pDepth == 0) {
                    const std::string_view inner = s.substr(lb + 1, j - lb - 2);
                    out.append(cleanInlineMarkdownLabelImpl(inner, depth + 1));
                    i = k;
                    continue;
                }
            }
        }
        if (s[i] == '`' && !noMoreBackticks) {
            const size_t close = s.find('`', i + 1);
            if (close != std::string_view::npos && close > i + 1) {
                out.append(s.substr(i + 1, close - i - 1));
                i = close + 1;
                continue;
            }
            if (close == std::string_view::npos) noMoreBackticks = true;
        }
        if ((s[i] == '*' || s[i] == '_' || s[i] == '~') && i + 1 < s.size() && s[i + 1] == s[i]) {
            const char ch = s[i];
            bool& noMore = (ch == '*') ? noMoreDoubleStar : ((ch == '_') ? noMoreDoubleUnder : noMoreDoubleTilde);
            auto isWordCh = [](char c) {
                const auto u = static_cast<unsigned char>(c);
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || u >= 0x80;
            };
            const bool intraBefore = (ch == '_' && i > 0 && isWordCh(s[i - 1]));
            if (!intraBefore && !noMore) {
                const std::string delim(2, ch);
                const size_t close = s.find(delim, i + 2);
                if (close != std::string_view::npos && close > i + 2) {
                    const bool intraAfter = (ch == '_' && close + 2 < s.size() && isWordCh(s[close + 2]));
                    bool isDunderIdent = false;
                    if (ch == '_' && !intraAfter) {
                        const std::string_view inner = s.substr(i + 2, close - i - 2);
                        isDunderIdent = !inner.empty();
                        for (char ic : inner) {
                            const bool idCh = (ic >= 'a' && ic <= 'z') || (ic >= 'A' && ic <= 'Z') ||
                                              (ic >= '0' && ic <= '9') || ic == '_';
                            if (!idCh) { isDunderIdent = false; break; }
                        }
                    }
                    if (!intraAfter && !isDunderIdent) {
                        out.append(cleanInlineMarkdownLabelImpl(s.substr(i + 2, close - i - 2), depth + 1));
                        i = close + 2;
                        continue;
                    }
                } else if (close == std::string_view::npos) {
                    noMore = true;
                }
            }
        }
        if (s[i] == '*' && i + 1 < s.size() && !isSpace(s[i + 1]) && !noMoreSingleStar) {
            const size_t close = s.find('*', i + 1);
            if (close != std::string_view::npos && close > i + 1 && !isSpace(s[close - 1])) {
                out.append(cleanInlineMarkdownLabelImpl(s.substr(i + 1, close - i - 1), depth + 1));
                i = close + 1;
                continue;
            }
            if (close == std::string_view::npos) noMoreSingleStar = true;
        }

        out.push_back(s[i]);
        ++i;
    }
    return out;
}

std::string cleanInlineMarkdownLabel(std::string_view input) {
    const std::string withBreaks = replaceLineBreaksInLabel(input);
    return cleanInlineMarkdownLabelImpl(withBreaks, 0);
}

bool isValidMermaidId(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || uc >= 0x80;
        if (!ok) return false;
    }
    return true;
}

std::string unwrapMermaidQuotes(std::string_view s) {
    s = trimSpaces(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = s.substr(1, s.size() - 2);
    }
    if (s.size() >= 2 && s.front() == '`' && s.back() == '`') {
        s = s.substr(1, s.size() - 2);
    }
    return cleanInlineMarkdownLabel(trimSpaces(s));
}

// ----------------------------------------------------------------------------
// [SECTION:MERMAID_MINDMAP_PARSER] Mermaid shape-delimiter and indentation parser
// ----------------------------------------------------------------------------

struct ParsedMermaidLabel {
    std::string text;
    MindmapNodeShape shape = MindmapNodeShape::Auto;
};

// Verifies that open/close wrap the entire token without closing prematurely
// inside unquoted text (so "foo(bar)" is not misclassified as Rounded).
bool hasBalancedOuterWrapper(std::string_view text, std::string_view open, std::string_view close) {
    if (text.size() < open.size() + close.size()) return false;
    if (text.compare(0, open.size(), open) != 0 ||
        text.compare(text.size() - close.size(), close.size(), close) != 0) {
        return false;
    }
    if (open == close) return true;
    const size_t endBody = text.size() - close.size();
    bool inQ = false;

    // Inverted cloud/double-circle shapes (")text(", "))text((") may contain
    // normal balanced "(...)" inside their body.
    if ((open == ")" && close == "(") || (open == "))" && close == "((")) {
        int parenDepth = 0;
        for (size_t i = open.size(); i < endBody; ++i) {
            if (inQ) {
                if (text[i] == '\\' && i + 1 < endBody) { ++i; continue; }
                if (text[i] == '"') inQ = false;
                continue;
            }
            if (text[i] == '"') { inQ = true; continue; }
            if (text[i] == '(') ++parenDepth;
            else if (text[i] == ')') {
                if (parenDepth == 0) return false;
                --parenDepth;
            }
        }
        return parenDepth == 0;
    }

    const char openCh = open.back();
    const char closeCh = close.front();
    int depth = 1;
    for (size_t i = open.size(); i < endBody;) {
        if (inQ) {
            if (text[i] == '\\' && i + 1 < endBody) { i += 2; continue; }
            if (text[i] == '"') inQ = false;
            ++i;
            continue;
        }
        if (text[i] == '"') { inQ = true; ++i; continue; }
        if (i + open.size() <= endBody && text.compare(i, open.size(), open) == 0) {
            ++depth;
            i += open.size();
            continue;
        }
        if (i + close.size() <= endBody && text.compare(i, close.size(), close) == 0) {
            --depth;
            if (depth == 0) return false;
            i += close.size();
            continue;
        }
        if (openCh != closeCh) {
            if (text[i] == openCh) ++depth;
            else if (text[i] == closeCh) {
                --depth;
                if (depth == 0) return false;
            }
        }
        ++i;
    }
    return depth == 1;
}

// Strips trailing Mermaid "%%" comments outside double-quoted strings.
std::string_view stripUnquotedMermaidComment(std::string_view s) {
    bool inQ = false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (inQ) {
            if (s[i] == '\\' && i + 1 < s.size()) { ++i; continue; }
            if (s[i] == '"') inQ = false;
            continue;
        }
        if (s[i] == '"') { inQ = true; continue; }
        if (s[i] == '%' && i + 1 < s.size() && s[i + 1] == '%') {
            return trimSpaces(s.substr(0, i));
        }
    }
    return s;
}

// Extracts shape and cleaned label from Mermaid syntax, supporting both bare
// wrapped forms (e.g. "((root))") and prefixed ID forms ("id[label]").
ParsedMermaidLabel parseMermaidNodeText(std::string_view raw) {
    raw = trimSpaces(raw);
    if (raw.empty()) return {};

    // Drop trailing Mermaid class assignment (e.g. ":::urgent") only outside
    // quotes, backticks, and shape delimiters.
    {
        bool inQ = false;
        bool inBt = false;
        int parenD = 0;
        int bracketD = 0;
        int braceD = 0;
        int cloudD = 0;
        for (size_t i = 0; i < raw.size(); ++i) {
            const char c = raw[i];
            if (inQ) {
                if (c == '\\' && i + 1 < raw.size()) { ++i; continue; }
                if (c == '"') inQ = false;
                continue;
            }
            if (inBt) {
                if (c == '`') inBt = false;
                continue;
            }
            if (c == '"') { inQ = true; continue; }
            if (c == '`') { inBt = true; continue; }
            if (c == '[') { ++bracketD; continue; }
            if (c == ']' && bracketD > 0) { --bracketD; continue; }
            if (c == '{') { ++braceD; continue; }
            if (c == '}' && braceD > 0) { --braceD; continue; }
            if (cloudD > 0) {
                if (c == '(') --cloudD;
                continue;
            }
            if (c == '(') { ++parenD; continue; }
            if (c == ')') {
                if (parenD > 0) { --parenD; continue; }
                if (i == 0 || isValidMermaidId(raw.substr(0, i))) {
                    cloudD = 1;
                    while (i + 1 < raw.size() && raw[i + 1] == ')') { ++cloudD; ++i; }
                    continue;
                }
            }
            if (parenD == 0 && bracketD == 0 && braceD == 0 && cloudD == 0 &&
                i + 3 <= raw.size() && raw.compare(i, 3, ":::") == 0) {
                raw = trimSpaces(raw.substr(0, i));
                break;
            }
        }
    }

    struct ShapeDelim {
        std::string_view open;
        std::string_view close;
        MindmapNodeShape shape;
    };
    // Invariant: longer multi-character delimiters must be tested before single
    // character ones so "(((" and "((" do not match as "(".
    static constexpr ShapeDelim kShapes[] = {
        {"(((", ")))", MindmapNodeShape::DoubleCircle},
        {"((", "))", MindmapNodeShape::Circle},
        {"))", "((", MindmapNodeShape::DoubleCircle},
        {"{{", "}}", MindmapNodeShape::Hexagon},
        {"[", "]", MindmapNodeShape::Rect},
        {"(", ")", MindmapNodeShape::Rounded},
        {")", "(", MindmapNodeShape::Cloud},
    };

    for (const auto& sp : kShapes) {
        if (raw.size() > sp.open.size() + sp.close.size() &&
            raw.compare(raw.size() - sp.close.size(), sp.close.size(), sp.close) == 0) {
            if (hasBalancedOuterWrapper(raw, sp.open, sp.close)) {
                const std::string_view inner = raw.substr(
                    sp.open.size(), raw.size() - sp.open.size() - sp.close.size());
                return {unwrapMermaidQuotes(inner), sp.shape};
            }
            const size_t openPos = raw.find(sp.open);
            if (openPos != std::string_view::npos && openPos > 0 &&
                openPos + sp.open.size() < raw.size() - sp.close.size()) {
                const std::string_view idPart = raw.substr(0, openPos);
                const std::string_view wrapped = raw.substr(openPos);
                if (isValidMermaidId(idPart) && hasBalancedOuterWrapper(wrapped, sp.open, sp.close)) {
                    const std::string_view inner = wrapped.substr(
                        sp.open.size(),
                        wrapped.size() - sp.open.size() - sp.close.size());
                    return {unwrapMermaidQuotes(inner), sp.shape};
                }
            }
        }
    }

    return {unwrapMermaidQuotes(raw), MindmapNodeShape::Auto};
}

// Assigns deterministic collision-free IDs (FNV-1a of parent path + text +
// sibling index), tree depth, and top-level branchIndex across the finalized tree.
void finalizeTreeMetadata(
    MindmapNode& node,
    uint32_t parentHash,
    size_t siblingIdx,
    std::unordered_set<uint32_t>& usedIds,
    int depth,
    int branchIdx,
    int& totalCount) {
    uint32_t h = parentHash;
    auto mixByte = [&](uint8_t b) {
        h ^= b;
        h *= 16777619u;
    };
    mixByte(0x1Fu);
    for (size_t k = 0; k < sizeof(siblingIdx); ++k) {
        mixByte(static_cast<uint8_t>((siblingIdx >> (k * 8)) & 0xFFu));
    }
    mixByte(0x1Eu);
    for (wchar_t wc : node.text) {
        mixByte(static_cast<uint8_t>(wc & 0xFFu));
        mixByte(static_cast<uint8_t>((wc >> 8) & 0xFFu));
    }
    uint32_t id = (h == 0) ? 1u : h;
    while (id == 0 || !usedIds.insert(id).second) {
        ++id;
    }
    node.id = id;
    node.depth = depth;
    node.branchIndex = branchIdx;
    ++totalCount;
    for (size_t i = 0; i < node.children.size(); ++i) {
        const int childBranch = (depth == 0) ? static_cast<int>(i) : branchIdx;
        finalizeTreeMetadata(node.children[i], h, i + 1, usedIds, depth + 1, childBranch, totalCount);
    }
}

// Parses indentation-structured Mermaid mindmap lines using a monotonic indent
// stack; ignores ::icon(...) and :::class directives.
MindmapDoc parseMermaidMindmap(const std::vector<RawLine>& lines, int baseSourceLine) {
    MindmapDoc doc{};
    doc.isMermaid = true;

    struct BuilderNode {
        MindmapNode node;
        int indent = 0;
        std::vector<size_t> childIndices;
    };
    std::vector<BuilderNode> pool;
    std::vector<size_t> rootIndices;
    std::vector<size_t> stack;

    bool passedHeader = false;
    for (const auto& rl : lines) {
        const std::string_view cleanLine = stripUnquotedMermaidComment(rl.trimmed);
        if (cleanLine.empty()) continue;

        if (!passedHeader && isMermaidMindmapHeader(cleanLine)) {
            passedHeader = true;
            continue;
        }
        passedHeader = true;

        if (startsWithCaseInsensitive(cleanLine, "::icon(") ||
            (cleanLine.size() >= 3 && cleanLine.compare(0, 3, ":::") == 0)) {
            continue;
        }

        const auto parsed = parseMermaidNodeText(cleanLine);
        if (parsed.text.empty()) continue;

        BuilderNode bn{};
        bn.indent = rl.indent;
        bn.node.text = toWide(parsed.text);
        bn.node.shape = parsed.shape;
        bn.node.sourceLine = baseSourceLine + rl.lineIndex;

        const size_t myIdx = pool.size();
        pool.push_back(std::move(bn));

        while (!stack.empty() && pool[stack.back()].indent >= rl.indent) {
            stack.pop_back();
        }
        if (stack.empty()) {
            rootIndices.push_back(myIdx);
        } else {
            pool[stack.back()].childIndices.push_back(myIdx);
        }
        stack.push_back(myIdx);
    }

    if (rootIndices.empty()) return doc;

    auto materialize = [&](auto&& self, size_t idx, int depthGuard) -> MindmapNode {
        MindmapNode out = std::move(pool[idx].node);
        if (depthGuard < 64) {
            out.children.reserve(pool[idx].childIndices.size());
            for (size_t c : pool[idx].childIndices) {
                out.children.push_back(self(self, c, depthGuard + 1));
            }
        }
        return out;
    };

    if (rootIndices.size() == 1) {
        doc.root = materialize(materialize, rootIndices[0], 0);
    } else {
        doc.syntheticRoot = true;
        doc.root.text = L"Mind Map";
        doc.root.sourceLine = baseSourceLine;
        doc.root.children.reserve(rootIndices.size());
        for (size_t r : rootIndices) {
            doc.root.children.push_back(materialize(materialize, r, 1));
        }
    }

    std::unordered_set<uint32_t> usedIds;
    doc.totalNodes = 0;
    finalizeTreeMetadata(doc.root, 2166136261u, 0, usedIds, 0, -1, doc.totalNodes);
    doc.valid = doc.totalNodes > 0;
    return doc;
}

// ----------------------------------------------------------------------------
// [SECTION:MARKDOWN_MINDMAP_PARSER] Markdown heading and nested list parser
// ----------------------------------------------------------------------------

// Parses Markdown outline syntax (ATX headings #..###### plus nested unordered,
// ordered, and task lists) while skipping YAML frontmatter and HTML comments.
MindmapDoc parseMarkdownMindmap(const std::vector<RawLine>& lines, int baseSourceLine) {
    MindmapDoc doc{};
    doc.isMermaid = false;

    struct BuilderNode {
        MindmapNode node;
        std::vector<size_t> childIndices;
    };
    std::vector<BuilderNode> pool;
    std::vector<size_t> topLevel;

    struct HeadingEntry {
        int level = 1;
        size_t nodeIdx = 0;
    };
    struct ListEntry {
        int indent = 0;
        size_t nodeIdx = 0;
    };
    std::vector<HeadingEntry> headingStack;
    std::vector<ListEntry> listStack;

    size_t startLine = 0;
    while (startLine < lines.size() && lines[startLine].trimmed.empty()) ++startLine;
    if (startLine < lines.size() && lines[startLine].trimmed == "---") {
        for (size_t k = startLine + 1; k < lines.size(); ++k) {
            if (lines[k].trimmed == "---") {
                startLine = k + 1;
                break;
            }
        }
    }

    bool inHtmlComment = false;
    for (size_t li = startLine; li < lines.size(); ++li) {
        const auto& rl = lines[li];
        std::string_view t = rl.trimmed;
        if (inHtmlComment) {
            const size_t closeC = t.find("-->");
            if (closeC == std::string_view::npos) continue;
            inHtmlComment = false;
            t = trimSpaces(t.substr(closeC + 3));
        }
        while (t.size() >= 4 && t.compare(0, 4, "<!--") == 0) {
            const size_t closeC = t.find("-->", 4);
            if (closeC == std::string_view::npos) {
                inHtmlComment = true;
                t = {};
                break;
            }
            t = trimSpaces(t.substr(closeC + 3));
        }
        if (t.empty()) continue;
        if (t == "---" || t == "***" || t == "___") continue;

        if (t[0] == '#') {
            size_t hashes = 0;
            while (hashes < t.size() && hashes < 6 && t[hashes] == '#') ++hashes;
            if (hashes > 0 && (hashes == t.size() || isSpace(t[hashes]))) {
                std::string_view title = trimSpaces(t.substr(hashes));
                while (!title.empty() && title.back() == '#') {
                    const size_t before = title.size();
                    std::string_view cand = title;
                    while (!cand.empty() && cand.back() == '#') cand.remove_suffix(1);
                    if (cand.empty() || isSpace(cand.back())) {
                        title = trimSpaces(cand);
                    } else {
                        break;
                    }
                    if (title.size() == before) break;
                }
                const std::string cleaned = cleanInlineMarkdownLabel(title);
                if (!cleaned.empty()) {
                    BuilderNode bn{};
                    bn.node.text = toWide(cleaned);
                    bn.node.sourceLine = baseSourceLine + rl.lineIndex;
                    const size_t myIdx = pool.size();
                    pool.push_back(std::move(bn));

                    listStack.clear();
                    const int lvl = static_cast<int>(hashes);
                    while (!headingStack.empty() && headingStack.back().level >= lvl) {
                        headingStack.pop_back();
                    }
                    if (headingStack.empty()) {
                        topLevel.push_back(myIdx);
                    } else {
                        pool[headingStack.back().nodeIdx].childIndices.push_back(myIdx);
                    }
                    headingStack.push_back({lvl, myIdx});
                }
                continue;
            }
        }

        std::string_view content = t;
        std::string prefix;
        if ((t[0] == '-' || t[0] == '*' || t[0] == '+') && t.size() >= 2 && isSpace(t[1])) {
            content = trimSpaces(t.substr(2));
            if (content.size() >= 3 && content[0] == '[' &&
                (content[1] == ' ' || content[1] == 'x' || content[1] == 'X') &&
                content[2] == ']' && (content.size() == 3 || isSpace(content[3]))) {
                prefix = (content[1] == ' ') ? "\xE2\x98\x90 " : "\xE2\x98\x91 ";
                content = trimSpaces(content.substr(3));
            }
        } else if (t[0] >= '0' && t[0] <= '9') {
            size_t d = 0;
            while (d < t.size() && t[d] >= '0' && t[d] <= '9') ++d;
            if (d < t.size() && (t[d] == '.' || t[d] == ')') && d + 1 < t.size() && isSpace(t[d + 1])) {
                content = trimSpaces(t.substr(d + 2));
            }
        }

        const std::string cleaned = prefix + cleanInlineMarkdownLabel(content);
        if (cleaned.empty()) continue;

        BuilderNode bn{};
        bn.node.text = toWide(cleaned);
        bn.node.sourceLine = baseSourceLine + rl.lineIndex;
        const size_t myIdx = pool.size();
        pool.push_back(std::move(bn));

        while (!listStack.empty() && listStack.back().indent >= rl.indent) {
            listStack.pop_back();
        }
        if (!listStack.empty()) {
            pool[listStack.back().nodeIdx].childIndices.push_back(myIdx);
        } else if (!headingStack.empty()) {
            pool[headingStack.back().nodeIdx].childIndices.push_back(myIdx);
        } else {
            topLevel.push_back(myIdx);
        }
        listStack.push_back({rl.indent, myIdx});
    }

    if (topLevel.empty()) return doc;

    auto materialize = [&](auto&& self, size_t idx, int depthGuard) -> MindmapNode {
        MindmapNode out = std::move(pool[idx].node);
        if (depthGuard < 64) {
            out.children.reserve(pool[idx].childIndices.size());
            for (size_t c : pool[idx].childIndices) {
                out.children.push_back(self(self, c, depthGuard + 1));
            }
        }
        return out;
    };

    if (topLevel.size() == 1) {
        doc.root = materialize(materialize, topLevel[0], 0);
    } else {
        doc.syntheticRoot = true;
        doc.root.text = L"Mind Map";
        doc.root.sourceLine = baseSourceLine;
        doc.root.children.reserve(topLevel.size());
        for (size_t r : topLevel) {
            doc.root.children.push_back(materialize(materialize, r, 1));
        }
    }

    std::unordered_set<uint32_t> usedIds;
    doc.totalNodes = 0;
    finalizeTreeMetadata(doc.root, 2166136261u, 0, usedIds, 0, -1, doc.totalNodes);
    doc.valid = doc.totalNodes > 0;
    return doc;
}

// ----------------------------------------------------------------------------
// [SECTION:TREE_MEASUREMENT_AND_PLACEMENT] Subtree measurement, placement, and bounds
// ----------------------------------------------------------------------------

int countDescendants(const MindmapNode& node) {
    int total = 0;
    for (const auto& c : node.children) {
        total += 1 + countDescendants(c);
    }
    return total;
}

struct MeasuredTree {
    const MindmapNode* node = nullptr;
    float width = 0.0f;
    float height = 0.0f;
    float subtreeHeight = 0.0f;
    float uncollapsedHeight = 0.0f;
    bool collapsed = false;
    int hiddenDescendants = 0;
    std::vector<MeasuredTree> children;
};

float measureUncollapsedHeight(
    const MindmapNode& node,
    const std::function<MindmapSizeF(const MindmapNode&)>& measureNode,
    float vGap,
    int depthGuard = 0) {
    const MindmapSizeF sz = measureNode ? measureNode(node) : MindmapSizeF{96.0f, 32.0f};
    const float selfH = std::max(20.0f, sz.height);
    if (node.children.empty() || depthGuard >= 64) return selfH;
    float sum = 0.0f;
    for (size_t i = 0; i < node.children.size(); ++i) {
        if (i > 0) sum += vGap;
        sum += measureUncollapsedHeight(node.children[i], measureNode, vGap, depthGuard + 1);
    }
    return std::max(selfH, sum);
}

// Post-order pass that measures every visible node and computes each subtree's
// required vertical span (stopping recursion at collapsed nodes).
MeasuredTree buildMeasuredTree(
    const MindmapNode& node,
    const std::unordered_set<uint32_t>& collapsedIds,
    const std::function<MindmapSizeF(const MindmapNode&)>& measureNode,
    float vGap,
    bool allowCollapseHere,
    bool trackUncollapsed = false) {
    MeasuredTree mt{};
    mt.node = &node;
    const MindmapSizeF sz = measureNode ? measureNode(node) : MindmapSizeF{96.0f, 32.0f};
    mt.width = std::max(28.0f, sz.width);
    mt.height = std::max(20.0f, sz.height);
    mt.collapsed = allowCollapseHere && !node.children.empty() && (collapsedIds.find(node.id) != collapsedIds.end());

    if (mt.collapsed) {
        mt.hiddenDescendants = countDescendants(node);
        mt.subtreeHeight = mt.height;
        if (trackUncollapsed) {
            float sum = 0.0f;
            for (size_t i = 0; i < node.children.size(); ++i) {
                if (i > 0) sum += vGap;
                sum += measureUncollapsedHeight(node.children[i], measureNode, vGap, 1);
            }
            mt.uncollapsedHeight = std::max(mt.height, sum);
        } else {
            mt.uncollapsedHeight = mt.height;
        }
        return mt;
    }

    float childrenSum = 0.0f;
    float uncollapsedChildrenSum = 0.0f;
    mt.children.reserve(node.children.size());
    for (size_t i = 0; i < node.children.size(); ++i) {
        mt.children.push_back(buildMeasuredTree(node.children[i], collapsedIds, measureNode, vGap, true, trackUncollapsed));
        childrenSum += mt.children.back().subtreeHeight;
        uncollapsedChildrenSum += mt.children.back().uncollapsedHeight;
        if (i > 0) {
            childrenSum += vGap;
            uncollapsedChildrenSum += vGap;
        }
    }
    mt.subtreeHeight = std::max(mt.height, childrenSum);
    mt.uncollapsedHeight = std::max(mt.height, uncollapsedChildrenSum);
    return mt;
}

// Pre-order pass that places a subtree on side (+1 right, -1 left), emits its
// horizontal cubic Bezier connector from parent, and centers children vertically.
void placeSubtree(
    const MeasuredTree& mt,
    uint32_t parentId,
    float parentAnchorX,
    float parentAnchorY,
    float edgeOriginX,
    int side,
    float topY,
    const MindmapLayoutMetrics& metrics,
    MindmapLayout& out) {
    const float cy = topY + mt.subtreeHeight * 0.5f;
    const float x = (side >= 0) ? edgeOriginX : (edgeOriginX - mt.width);
    const float y = cy - mt.height * 0.5f;

    LaidOutMindmapNode ln{};
    ln.id = mt.node->id;
    ln.parentId = parentId;
    ln.depth = mt.node->depth;
    ln.branchIndex = mt.node->branchIndex;
    ln.side = side;
    ln.sourceLine = mt.node->sourceLine;
    ln.shape = mt.node->shape;
    ln.text = mt.node->text;
    ln.x = x;
    ln.y = y;
    ln.width = mt.width;
    ln.height = mt.height;
    ln.hasChildren = !mt.node->children.empty();
    ln.collapsed = mt.collapsed;
    ln.hiddenDescendantCount = mt.hiddenDescendants;
    ln.hasToggle = ln.hasChildren;
    ln.toggleRadius = metrics.toggleRadius;
    ln.toggleCx = (side >= 0) ? (x + mt.width + metrics.toggleOffset) : (x - metrics.toggleOffset);
    ln.toggleCy = cy;
    out.nodes.push_back(std::move(ln));

    const float childAnchorX = (side >= 0) ? x : (x + mt.width);
    const float childAnchorY = cy;
    const float dx = childAnchorX - parentAnchorX;
    MindmapEdge edge{};
    edge.parentId = parentId;
    edge.childId = mt.node->id;
    edge.branchIndex = mt.node->branchIndex;
    edge.childDepth = mt.node->depth;
    edge.side = side;
    edge.x0 = parentAnchorX;
    edge.y0 = parentAnchorY;
    edge.cx1 = parentAnchorX + dx * 0.50f;
    edge.cy1 = parentAnchorY;
    edge.cx2 = childAnchorX - dx * 0.50f;
    edge.cy2 = childAnchorY;
    edge.x1 = childAnchorX;
    edge.y1 = childAnchorY;
    out.edges.push_back(edge);

    if (mt.children.empty()) return;

    float childrenTotalH = 0.0f;
    for (size_t i = 0; i < mt.children.size(); ++i) {
        childrenTotalH += mt.children[i].subtreeHeight;
        if (i > 0) childrenTotalH += metrics.vGap;
    }

    float curY = cy - childrenTotalH * 0.5f;
    const float myOutX = (side >= 0) ? (x + mt.width) : x;
    const float branchOriginX = (side >= 0) ? (myOutX + metrics.toggleOffset) : (myOutX - metrics.toggleOffset);
    const float nextOriginX = (side >= 0) ? (myOutX + metrics.hGap) : (myOutX - metrics.hGap);
    for (const auto& child : mt.children) {
        placeSubtree(child, mt.node->id, branchOriginX, cy, nextOriginX, side, curY, metrics, out);
        curY += child.subtreeHeight + metrics.vGap;
    }
}

// Computes the tight layout bounding box covering all visible nodes and their
// collapse/expand toggle badges (+2 unit safety margin).
void computeBounds(MindmapLayout& layout) {
    if (layout.nodes.empty()) {
        layout.minX = layout.minY = layout.maxX = layout.maxY = 0.0f;
        return;
    }
    float minX = std::numeric_limits<float>::max();
    float minY = std::numeric_limits<float>::max();
    float maxX = std::numeric_limits<float>::lowest();
    float maxY = std::numeric_limits<float>::lowest();
    for (const auto& n : layout.nodes) {
        minX = std::min(minX, n.x);
        minY = std::min(minY, n.y);
        maxX = std::max(maxX, n.x + n.width);
        maxY = std::max(maxY, n.y + n.height);
        if (n.hasToggle) {
            minX = std::min(minX, n.toggleCx - n.toggleRadius - 2.0f);
            maxX = std::max(maxX, n.toggleCx + n.toggleRadius + 2.0f);
            minY = std::min(minY, n.toggleCy - n.toggleRadius - 2.0f);
            maxY = std::max(maxY, n.toggleCy + n.toggleRadius + 2.0f);
        }
    }
    layout.minX = minX;
    layout.minY = minY;
    layout.maxX = maxX;
    layout.maxY = maxY;
}

}

// ----------------------------------------------------------------------------
// [SECTION:FENCE_DETECTION_AND_SCANNER] Fence detection and CommonMark line scanner
// ----------------------------------------------------------------------------

bool isMindmapFenceLang(std::string_view lang) {
    const std::string norm = normalizeCodeLang(lang);
    return norm == "mindmap" || norm == "markmap";
}

bool isMindmapFenceBlock(std::string_view lang, std::string_view codeUtf8) {
    if (isMindmapFenceLang(lang)) return true;
    if (normalizeCodeLang(lang) != "mermaid") return false;

    size_t pos = 0;
    while (pos <= codeUtf8.size()) {
        const size_t nl = codeUtf8.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? codeUtf8.size() : nl;
        const std::string_view t = trimSpaces(codeUtf8.substr(pos, end - pos));
        if (!t.empty() && !(t.size() >= 2 && t[0] == '%' && t[1] == '%')) {
            return isMermaidMindmapHeader(t);
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return false;
}

// Mirrors CommonMark blockquote and list-container indentation rules so
// fenced code blocks inside nested containers get exact 0-based line indices.
std::vector<ScannedFenceBlock> scanFencedCodeBlocks(std::string_view markdownUtf8) {
    std::vector<ScannedFenceBlock> out;
    const auto lines = splitLines(markdownUtf8);

    char fenceChar = 0;
    size_t fenceLen = 0;
    int fenceQuoteDepth = 0;
    int fenceContainerCols = 0;

    struct OpenList {
        int quoteDepth = 0;
        int indent = 0;
        int contentIndent = 0;
        char kind = 0;
    };
    std::vector<OpenList> listStack;
    bool prevWasBlank = true;

    auto stripQuotes = [](std::string_view line, int& outDepth, size_t& outAfterQuotes,
                          int& outAfterQuotesCol, int& outPendingSpaces,
                          size_t& outFirstNonSpace, int& outIndent, int maxDepth = -1) {
        outDepth = 0;
        size_t pos = 0;
        int col = 0;
        int pending = 0;
        while (pos < line.size() && (maxDepth < 0 || outDepth < maxDepth)) {
            size_t sp = pos;
            int spCols = pending;
            while (sp < line.size() && line[sp] == ' ' && spCols < 3) {
                ++spCols;
                ++sp;
            }
            if (sp < line.size() && line[sp] == '>' && spCols <= 3) {
                ++outDepth;
                pos = sp + 1;
                col += (spCols - pending) + 1;
                pending = 0;
                if (pos < line.size() && line[pos] == ' ') {
                    ++pos;
                    ++col;
                } else if (pos < line.size() && line[pos] == '\t') {
                    const int tabW = 4 - (col % 4);
                    col += tabW;
                    pending = tabW - 1;
                    ++pos;
                }
            } else {
                break;
            }
        }
        outAfterQuotes = pos;
        outAfterQuotesCol = col;
        outPendingSpaces = pending;

        int ind = pending;
        int curCol = col;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            if (line[pos] == '\t') {
                const int tabW = 4 - (curCol % 4);
                ind += tabW;
                curCol += tabW;
            } else {
                ++ind;
                ++curCol;
            }
            ++pos;
        }
        outFirstNonSpace = pos;
        outIndent = ind;
    };

    auto detectListMarker = [](std::string_view body, int startCol, int& markerW, size_t& markerB,
                               char& kind, int& postMarkerIndent) {
        size_t p = 0;
        int ind = 0;
        while (p < body.size() && body[p] == ' ' && ind < 3) { ++ind; ++p; }
        if (p >= body.size()) return false;
        const char ch = body[p];
        if (ch == '-' || ch == '*' || ch == '+') {
            if (p + 1 < body.size() && (body[p + 1] == ' ' || body[p + 1] == '\t')) {
                size_t ws = p + 1;
                int wsCols = 0;
                int curCol = startCol + ind + 1;
                while (ws < body.size() && (body[ws] == ' ' || body[ws] == '\t')) {
                    const int adv = (body[ws] == '\t') ? (4 - (curCol % 4)) : 1;
                    wsCols += adv;
                    curCol += adv;
                    ++ws;
                }
                postMarkerIndent = 0;
                if (ws >= body.size()) {
                    wsCols = 1;
                } else if (wsCols >= 5) {
                    postMarkerIndent = wsCols - 1;
                    wsCols = 1;
                }
                markerW = ind + 1 + wsCols;
                markerB = ws;
                kind = ch;
                return true;
            }
            return false;
        }
        if (ch >= '0' && ch <= '9') {
            size_t d = p;
            while (d < body.size() && body[d] >= '0' && body[d] <= '9' && d - p < 9) ++d;
            if (d < body.size() && (body[d] == '.' || body[d] == ')')) {
                if (d + 1 < body.size() && (body[d + 1] == ' ' || body[d + 1] == '\t')) {
                    size_t ws = d + 1;
                    int wsCols = 0;
                    int curCol = startCol + ind + static_cast<int>(d - p + 1);
                    while (ws < body.size() && (body[ws] == ' ' || body[ws] == '\t')) {
                        const int adv = (body[ws] == '\t') ? (4 - (curCol % 4)) : 1;
                        wsCols += adv;
                        curCol += adv;
                        ++ws;
                    }
                    postMarkerIndent = 0;
                    if (ws >= body.size()) {
                        wsCols = 1;
                    } else if (wsCols >= 5) {
                        postMarkerIndent = wsCols - 1;
                        wsCols = 1;
                    }
                    markerW = ind + static_cast<int>(d - p + 1) + wsCols;
                    markerB = ws;
                    kind = body[d];
                    return true;
                }
            }
        }
        return false;
    };

    for (const auto& rl : lines) {
        int qDepth = 0;
        size_t afterQuotes = 0;
        int afterQuotesCol = 0;
        int pendingSpaces = 0;
        size_t first = 0;
        int indent = 0;

        auto makeStripContainer = [&](int baseCols, int basePending, size_t baseOff, int baseCol) {
            return [&, basePending, baseOff, baseCol](int cols, int& outRel, size_t& outRelFirst, int& outBodyCol) {
                size_t p = baseOff;
                int c = basePending;
                int curCol = baseCol;
                while (p < rl.text.size() && c < cols) {
                    if (rl.text[p] == ' ') { ++c; ++curCol; ++p; }
                    else if (rl.text[p] == '\t') {
                        const int tabW = 4 - (curCol % 4);
                        c += tabW;
                        curCol += tabW;
                        ++p;
                    } else {
                        break;
                    }
                }
                const size_t strippedOff = p;
                outBodyCol = curCol;
                int rel = (c > cols) ? (c - cols) : 0;
                while (p < rl.text.size() && (rl.text[p] == ' ' || rl.text[p] == '\t')) {
                    if (rl.text[p] == '\t') {
                        const int tabW = 4 - (curCol % 4);
                        rel += tabW;
                        curCol += tabW;
                    } else {
                        ++rel;
                        ++curCol;
                    }
                    ++p;
                }
                outRel = rel;
                outRelFirst = p;
                (void)baseCols;
                return strippedOff;
            };
        };

        if (fenceLen > 0) {
            stripQuotes(rl.text, qDepth, afterQuotes, afterQuotesCol, pendingSpaces, first, indent, fenceQuoteDepth);
            const std::string_view body = (first < rl.text.size()) ? rl.text.substr(first) : std::string_view{};
            if (qDepth < fenceQuoteDepth) {
                fenceLen = 0;
                fenceContainerCols = 0;
            } else if (fenceContainerCols > 0 && first < rl.text.size() && indent < fenceContainerCols) {
                fenceLen = 0;
                fenceContainerCols = 0;
            } else if (!body.empty() && body[0] == fenceChar) {
                int kRelIndent = indent;
                if (fenceContainerCols > 0) {
                    auto stripF = makeStripContainer(fenceContainerCols, pendingSpaces, afterQuotes, afterQuotesCol);
                    size_t dummyFirst = first;
                    int dummyCol = 0;
                    stripF(fenceContainerCols, kRelIndent, dummyFirst, dummyCol);
                }
                size_t run = 0;
                while (run < body.size() && body[run] == fenceChar) ++run;
                if (kRelIndent <= 3 && run >= fenceLen && trimSpaces(body.substr(run)).empty()) {
                    fenceLen = 0;
                    fenceContainerCols = 0;
                    prevWasBlank = false;
                    continue;
                }
            }
            if (fenceLen > 0) {
                prevWasBlank = false;
                continue;
            }
        }

        stripQuotes(rl.text, qDepth, afterQuotes, afterQuotesCol, pendingSpaces, first, indent);
        while (!listStack.empty() && listStack.back().quoteDepth > qDepth) listStack.pop_back();
        if (first >= rl.text.size()) {
            prevWasBlank = true;
            continue;
        }

        int containerCols = 0;
        for (size_t idx = listStack.size(); idx > 0; --idx) {
            if (listStack[idx - 1].quoteDepth == qDepth && listStack[idx - 1].contentIndent <= indent) {
                containerCols = listStack[idx - 1].contentIndent;
                break;
            }
        }
        auto stripContainer = makeStripContainer(containerCols, pendingSpaces, afterQuotes, afterQuotesCol);

        int relIndent = indent;
        size_t relFirst = first;
        int bodyCol = afterQuotesCol;
        size_t bodyOff = stripContainer(containerCols, relIndent, relFirst, bodyCol);

        int mW = 0;
        size_t mB = 0;
        char mKind = 0;
        int postMarkerIndent = 0;
        if (relIndent <= 3 && detectListMarker(rl.text.substr(bodyOff), bodyCol, mW, mB, mKind, postMarkerIndent)) {
            while (!listStack.empty() && listStack.back().quoteDepth == qDepth &&
                   (listStack.back().indent > indent ||
                    (listStack.back().indent == indent && listStack.back().kind != mKind))) {
                listStack.pop_back();
            }
            if (listStack.empty() || listStack.back().quoteDepth != qDepth || listStack.back().indent != indent) {
                listStack.push_back({qDepth, indent, indent + mW, mKind});
            } else {
                listStack.back().contentIndent = indent + mW;
            }
            const std::string_view rem = trimSpaces(rl.text.substr(bodyOff + mB));
            if (postMarkerIndent <= 3 && !rem.empty() && (rem[0] == '`' || rem[0] == '~')) {
                size_t run = 0;
                while (run < rem.size() && rem[run] == rem[0]) ++run;
                if (run >= 3 && (rem[0] == '~' || rem.find('`', run) == std::string_view::npos)) {
                    const std::string_view info = trimSpaces(rem.substr(run));
                    fenceChar = rem[0];
                    fenceLen = run;
                    fenceQuoteDepth = qDepth;
                    fenceContainerCols = indent + mW;
                    out.push_back({normalizeCodeLang(info), rl.lineIndex, rl.lineIndex + 1});
                }
            }
            prevWasBlank = false;
            continue;
        }

        if (prevWasBlank) {
            while (!listStack.empty() && listStack.back().quoteDepth == qDepth &&
                   listStack.back().contentIndent > indent) {
                listStack.pop_back();
            }
            containerCols = (!listStack.empty() && listStack.back().quoteDepth == qDepth)
                                ? listStack.back().contentIndent
                                : 0;
            stripContainer(containerCols, relIndent, relFirst, bodyCol);
        }

        const std::string_view body = (first < rl.text.size()) ? rl.text.substr(first) : std::string_view{};
        if (relIndent <= 3 && !body.empty() && (body[0] == '`' || body[0] == '~')) {
            size_t run = 0;
            while (run < body.size() && body[run] == body[0]) ++run;
            if (run >= 3 && (body[0] == '~' || body.find('`', run) == std::string_view::npos)) {
                const std::string_view info = trimSpaces(body.substr(run));
                fenceChar = body[0];
                fenceLen = run;
                fenceQuoteDepth = qDepth;
                fenceContainerCols = containerCols;
                out.push_back({normalizeCodeLang(info), rl.lineIndex, rl.lineIndex + 1});
            }
        }
        prevWasBlank = false;
    }

    return out;
}

// ----------------------------------------------------------------------------
// [SECTION:PUBLIC_PARSE_AND_LAYOUT_API] Public parseMindmap and layoutMindmap
// ----------------------------------------------------------------------------

MindmapDoc parseMindmap(std::string_view codeUtf8, std::string_view lang, int baseSourceLine) {
    const auto lines = splitLines(codeUtf8);
    const std::string normLang = normalizeCodeLang(lang);

    bool useMermaid = (normLang == "mermaid");
    if (!useMermaid) {
        for (const auto& rl : lines) {
            if (rl.trimmed.empty()) continue;
            if (rl.trimmed.size() >= 2 && rl.trimmed[0] == '%' && rl.trimmed[1] == '%') continue;
            if (isMermaidMindmapHeader(rl.trimmed)) {
                useMermaid = true;
            }
            break;
        }
    }

    return useMermaid
        ? parseMermaidMindmap(lines, baseSourceLine)
        : parseMarkdownMindmap(lines, baseSourceLine);
}

MindmapLayout layoutMindmap(
    const MindmapDoc& doc,
    MindmapLayoutMode mode,
    const std::unordered_set<uint32_t>& collapsedIds,
    const std::function<MindmapSizeF(const MindmapNode&)>& measureNode,
    const MindmapLayoutMetrics& metrics) {
    MindmapLayout out{};
    if (!doc.valid) return out;

    const bool allowRootCollapse = (mode == MindmapLayoutMode::RightTree);
    const bool isBidirectional = (mode == MindmapLayoutMode::Bidirectional);
    const MeasuredTree rootMt = buildMeasuredTree(
        doc.root, collapsedIds, measureNode, metrics.vGap, allowRootCollapse, isBidirectional);

    out.nodes.reserve(static_cast<size_t>(std::max(1, doc.totalNodes)));
    out.edges.reserve(static_cast<size_t>(std::max(1, doc.totalNodes)));

    if (mode == MindmapLayoutMode::RightTree || rootMt.children.size() <= 1) {
        const float rootX = 0.0f;
        const float rootCy = 0.0f;
        const float rootY = rootCy - rootMt.height * 0.5f;

        LaidOutMindmapNode rn{};
        rn.id = rootMt.node->id;
        rn.parentId = 0;
        rn.depth = 0;
        rn.branchIndex = -1;
        rn.side = 0;
        rn.sourceLine = rootMt.node->sourceLine;
        rn.shape = rootMt.node->shape;
        rn.text = rootMt.node->text;
        rn.x = rootX;
        rn.y = rootY;
        rn.width = rootMt.width;
        rn.height = rootMt.height;
        rn.hasChildren = !rootMt.node->children.empty();
        rn.collapsed = rootMt.collapsed;
        rn.hiddenDescendantCount = rootMt.hiddenDescendants;
        rn.hasToggle = allowRootCollapse && rn.hasChildren;
        rn.toggleRadius = metrics.toggleRadius;
        rn.toggleCx = rootX + rootMt.width + metrics.toggleOffset;
        rn.toggleCy = rootCy;
        out.nodes.push_back(std::move(rn));

        if (!rootMt.children.empty()) {
            float totalH = 0.0f;
            for (size_t i = 0; i < rootMt.children.size(); ++i) {
                totalH += rootMt.children[i].subtreeHeight;
                if (i > 0) totalH += metrics.vGap;
            }
            float curY = rootCy - totalH * 0.5f;
            const float parentOutX = rootX + rootMt.width;
            const float branchOriginX = allowRootCollapse ? (parentOutX + metrics.toggleOffset) : parentOutX;
            const float childStartX = parentOutX + metrics.rootHGap;
            for (const auto& child : rootMt.children) {
                placeSubtree(child, rootMt.node->id, branchOriginX, rootCy, childStartX, +1, curY, metrics, out);
                curY += child.subtreeHeight + metrics.vGap;
            }
        }

        computeBounds(out);
        return out;
    }

    // Bidirectional mode: partition top-level branches into contiguous right
    // [0, bestSplit) and left [bestSplit, n) sets minimizing uncollapsed height difference.
    const size_t n = rootMt.children.size();
    std::vector<float> prefixH(n + 1, 0.0f);
    for (size_t i = 0; i < n; ++i) {
        prefixH[i + 1] = prefixH[i] + rootMt.children[i].uncollapsedHeight;
    }
    const float allSum = prefixH[n];

    size_t bestSplit = (n + 1) / 2;
    float bestDiff = std::numeric_limits<float>::max();
    for (size_t k = 1; k < n; ++k) {
        const float rH = prefixH[k] + metrics.vGap * static_cast<float>(k - 1);
        const float lH = (allSum - prefixH[k]) + metrics.vGap * static_cast<float>(n - k - 1);
        const float diff = std::abs(rH - lH);
        if (diff < bestDiff - 1e-3f) {
            bestDiff = diff;
            bestSplit = k;
        }
    }

    const float rootX = -rootMt.width * 0.5f;
    const float rootCy = 0.0f;
    const float rootY = rootCy - rootMt.height * 0.5f;

    LaidOutMindmapNode rn{};
    rn.id = rootMt.node->id;
    rn.parentId = 0;
    rn.depth = 0;
    rn.branchIndex = -1;
    rn.side = 0;
    rn.sourceLine = rootMt.node->sourceLine;
    rn.shape = rootMt.node->shape;
    rn.text = rootMt.node->text;
    rn.x = rootX;
    rn.y = rootY;
    rn.width = rootMt.width;
    rn.height = rootMt.height;
    rn.hasChildren = !rootMt.node->children.empty();
    rn.collapsed = false;
    rn.hasToggle = false;
    out.nodes.push_back(std::move(rn));

    float rightTotalH = 0.0f;
    for (size_t i = 0; i < bestSplit; ++i) {
        rightTotalH += rootMt.children[i].subtreeHeight;
        if (i > 0) rightTotalH += metrics.vGap;
    }
    float curRightY = rootCy - rightTotalH * 0.5f;
    const float rootRightX = rootX + rootMt.width;
    for (size_t i = 0; i < bestSplit; ++i) {
        placeSubtree(rootMt.children[i], rootMt.node->id, rootRightX, rootCy,
            rootRightX + metrics.rootHGap, +1, curRightY, metrics, out);
        curRightY += rootMt.children[i].subtreeHeight + metrics.vGap;
    }

    float leftTotalH = 0.0f;
    for (size_t i = bestSplit; i < n; ++i) {
        leftTotalH += rootMt.children[i].subtreeHeight;
        if (i > bestSplit) leftTotalH += metrics.vGap;
    }
    float curLeftY = rootCy - leftTotalH * 0.5f;
    const float rootLeftX = rootX;
    for (size_t i = bestSplit; i < n; ++i) {
        placeSubtree(rootMt.children[i], rootMt.node->id, rootLeftX, rootCy,
            rootLeftX - metrics.rootHGap, -1, curLeftY, metrics, out);
        curLeftY += rootMt.children[i].subtreeHeight + metrics.vGap;
    }

    computeBounds(out);
    return out;
}

}
