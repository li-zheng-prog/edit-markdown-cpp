// ============================================================================
// @file    src/flowchart.cpp
// @module  layout.flowchart
// @layer   Layout
// @brief   Mermaid flowchart/graph parser and Sugiyama layered layout engine.
// @deps    flowchart.h, document.h, syntax.h, STL (<algorithm>, <cmath>,
//          <limits>, <numeric>, <queue>, <unordered_map>, <utility>)
// @exports Implements flowchart.h (isFlowchartFenceBlock, parseFlowchart,
//          layoutFlowchart) plus internal lexer, DAG layering, and edge router.
// @index
//   [SECTION:LEXER_AND_TOKEN_PARSERS] Header, label, 13-shape node, arrow, and Bezier helpers
//   [SECTION:FLOWCHART_PARSER] Fence detection and Mermaid statement parser
//   [SECTION:SUGIYAMA_LAYERING_AND_ORDERING] Measurement, cycle removal, layering, and ordering
//   [SECTION:COORDINATE_PROJECTION_AND_SUBGRAPHS] Coordinate assignment, mirroring, and subgraphs
//   [SECTION:EDGE_ROUTING_AND_BOUNDS] Port assignment, loop/detour/forward routing, and bounds
// @invariants
//   - Node IDs allow embedded hyphens/dots only when followed by an ID char
//     so arrow prefixes ("-->", "-.->") are never consumed as part of an ID.
//   - First explicit node shape/label definition wins; later bare references
//     preserve the original shape, label, and sourceLine.
//   - Cycle-breaking DFS runs from zero-in-degree sources first, then remaining
//     unvisited nodes so every strongly connected component becomes a DAG.
//   - BT and RL layouts are computed in canonical TB/LR coordinates and then
//     mirrored by negating the primary axis.
//   - Subgraphs are sized bottom-up (innermost first) and reversed before
//     output so callers can paint them outermost-first.
// ============================================================================

#include "flowchart.h"
#include "document.h"
#include "syntax.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <queue>
#include <unordered_map>
#include <utility>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:LEXER_AND_TOKEN_PARSERS] Header, label, 13-shape node, arrow, and Bezier helpers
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

bool startsWithCI(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (toLowerAscii(s[i]) != toLowerAscii(prefix[i])) return false;
    }
    return true;
}

bool equalsCI(std::string_view a, std::string_view b) {
    return a.size() == b.size() && startsWithCI(a, b);
}

bool parseFlowDirectionToken(std::string_view tok, FlowDirection& out) {
    if (equalsCI(tok, "TD") || equalsCI(tok, "TB")) { out = FlowDirection::TB; return true; }
    if (equalsCI(tok, "BT")) { out = FlowDirection::BT; return true; }
    if (equalsCI(tok, "LR")) { out = FlowDirection::LR; return true; }
    if (equalsCI(tok, "RL")) { out = FlowDirection::RL; return true; }
    return false;
}

bool parseFlowchartHeaderLine(std::string_view line, FlowDirection& outDir) {
    const auto t = trimSpaces(line);
    size_t kwLen = 0;
    if (startsWithCI(t, "flowchart")) kwLen = 9;
    else if (startsWithCI(t, "graph")) kwLen = 5;
    else return false;

    if (t.size() > kwLen && !isSpace(t[kwLen]) && t[kwLen] != ';') return false;
    std::string_view rest = trimSpaces(t.substr(kwLen));
    if (!rest.empty() && rest.back() == ';') rest = trimSpaces(rest.substr(0, rest.size() - 1));
    outDir = FlowDirection::TB;
    if (!rest.empty()) {
        size_t end = 0;
        while (end < rest.size() && !isSpace(rest[end]) && rest[end] != ';') ++end;
        parseFlowDirectionToken(rest.substr(0, end), outDir);
    }
    return true;
}

// Strips outer quotes/backticks when the entire label is wrapped by a single
// matching pair, and unescapes \n, \", \\, and <br>/<br/>.
std::string cleanFlowLabel(std::string_view raw) {
    raw = trimSpaces(raw);
    auto isWrappedBySingleQuotePair = [](std::string_view s, char q) -> bool {
        if (s.size() < 2 || s.front() != q || s.back() != q) return false;
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (q == '"' && s[i] == '\\') {
                if (i + 1 == s.size() - 1) return false;
                ++i;
                continue;
            }
            if (s[i] == q) return false;
        }
        return true;
    };
    if (isWrappedBySingleQuotePair(raw, '"')) {
        raw = raw.substr(1, raw.size() - 2);
    } else if (isWrappedBySingleQuotePair(raw, '`')) {
        raw = raw.substr(1, raw.size() - 2);
    }
    raw = trimSpaces(raw);

    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            if (raw[i + 1] == 'n') {
                out.push_back('\n');
                i += 2;
                continue;
            }
            if (raw[i + 1] == '"' || raw[i + 1] == '\\') {
                out.push_back(raw[i + 1]);
                i += 2;
                continue;
            }
        }
        if (raw[i] == '<') {
            const size_t close = raw.find('>', i + 1);
            if (close != std::string_view::npos && close - i <= 8) {
                std::string_view inner = trimSpaces(raw.substr(i + 1, close - i - 1));
                if (inner.size() >= 2 && toLowerAscii(inner[0]) == 'b' && toLowerAscii(inner[1]) == 'r') {
                    std::string_view rem = trimSpaces(inner.substr(2));
                    if (rem.empty() || rem == "/") {
                        out.push_back('\n');
                        i = close + 1;
                        continue;
                    }
                }
            }
        }
        out.push_back(raw[i]);
        ++i;
    }
    return out;
}

bool isFlowIdChar(char c) {
    const auto uc = static_cast<unsigned char>(c);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.' || uc >= 0x80;
}

struct ParsedNodeToken {
    std::string id;
    std::string labelUtf8;
    FlowNodeShape shape = FlowNodeShape::Rect;
    bool hasShape = false;
};

// Consumes a node identifier, optional shape/label delimiter (13 Mermaid
// shapes), and optional trailing ":::className" suffix starting at pos.
bool consumeNodeToken(std::string_view stmt, size_t& pos, ParsedNodeToken& out) {
    const size_t n = stmt.size();
    while (pos < n && isSpace(stmt[pos])) ++pos;
    if (pos >= n) return false;

    const size_t idStart = pos;
    while (pos < n) {
        const char c = stmt[pos];
        // Stop before ".-" or ".." so dotted arrows are not eaten into the ID.
        if (c == '.') {
            if (pos > idStart && pos + 1 < n && (stmt[pos + 1] == '-' || stmt[pos + 1] == '.')) {
                break;
            }
            ++pos;
            continue;
        }
        if (isFlowIdChar(c)) {
            ++pos;
            continue;
        }
        // Allow hyphenated IDs (e.g. "auth-svc") without swallowing "-->"/"-.".
        if (c == '-' && pos > idStart && pos + 1 < n &&
            stmt[pos + 1] != '.' && isFlowIdChar(stmt[pos + 1])) {
            ++pos;
            continue;
        }
        break;
    }
    if (pos == idStart) return false;

    out = {};
    out.id.assign(stmt.substr(idStart, pos - idStart));
    out.labelUtf8 = out.id;

    struct ShapeSpec {
        std::string_view open;
        std::string_view close;
        FlowNodeShape shape;
    };
    // Invariant: multi-character delimiters precede single-character ones.
    static constexpr ShapeSpec kShapes[] = {
        {"(((", ")))", FlowNodeShape::DoubleCircle},
        {"((", "))", FlowNodeShape::Circle},
        {"([", "])", FlowNodeShape::Stadium},
        {"[[", "]]", FlowNodeShape::Subroutine},
        {"[(", ")]", FlowNodeShape::Cylinder},
        {"{{", "}}", FlowNodeShape::Hexagon},
        {"[", "]", FlowNodeShape::Rect},
        {"(", ")", FlowNodeShape::Rounded},
        {"{", "}", FlowNodeShape::Diamond},
    };

    auto scanQuotedClose = [&](size_t scanStart, std::string_view openSeq, std::string_view closeSeq) -> size_t {
        bool inQuotes = false;
        const bool trackNest = (openSeq.size() == 1 && closeSeq.size() == 1 && openSeq[0] != closeSeq[0]);
        const bool trackMultiBracket = (openSeq.size() >= 2 && openSeq.find('[') != std::string_view::npos);
        const bool trackMultiParen = (openSeq == "((" || openSeq == "(((");
        const bool trackMultiBrace = (openSeq == "{{");
        int depth = 1;
        int multiDepth = 0;
        size_t scan = scanStart;
        while (scan + closeSeq.size() <= n) {
            if (inQuotes) {
                if (stmt[scan] == '\\' && scan + 1 < n) { scan += 2; continue; }
                if (stmt[scan] == '"') inQuotes = false;
                ++scan;
                continue;
            }
            if (stmt[scan] == '"') {
                inQuotes = true;
                ++scan;
                continue;
            }
            if (trackNest && stmt[scan] == openSeq[0]) {
                ++depth;
                ++scan;
                continue;
            }
            if (trackMultiBracket && stmt[scan] == '[') {
                ++multiDepth;
                ++scan;
                continue;
            }
            if (trackMultiParen && stmt[scan] == '(') {
                ++multiDepth;
                ++scan;
                continue;
            }
            if (trackMultiBrace && stmt[scan] == '{') {
                ++multiDepth;
                ++scan;
                continue;
            }
            if (stmt.compare(scan, closeSeq.size(), closeSeq) == 0) {
                if (trackNest) {
                    if (depth == 1) return scan;
                    --depth;
                    scan += closeSeq.size();
                    continue;
                }
                if ((trackMultiBracket || trackMultiParen || trackMultiBrace) && multiDepth > 0) {
                    --multiDepth;
                    ++scan;
                    continue;
                }
                return scan;
            }
            if (trackMultiBracket && stmt[scan] == ']') {
                if (multiDepth > 0) --multiDepth;
                else return std::string_view::npos;
            } else if (trackMultiParen && stmt[scan] == ')') {
                if (multiDepth > 0) --multiDepth;
                else return std::string_view::npos;
            } else if (trackMultiBrace && stmt[scan] == '}') {
                if (multiDepth > 0) --multiDepth;
                else return std::string_view::npos;
            }
            ++scan;
        }
        return std::string_view::npos;
    };

    // Check slash/backslash polygon delimiters ([/label/], [\label\], [/label\],
    // [\label/]) before generic '[' so they are not misparsed as Rect.
    if (pos + 2 <= n && (stmt.compare(pos, 2, "[/") == 0 || stmt.compare(pos, 2, "[\\") == 0)) {
        const bool slashOpen = (stmt[pos + 1] == '/');
        const std::string_view polyOpen = stmt.substr(pos, 2);
        const size_t slashClose = scanQuotedClose(pos + 2, polyOpen, "/]");
        const size_t backClose = scanQuotedClose(pos + 2, polyOpen, "\\]");
        size_t foundClose = std::string_view::npos;
        FlowNodeShape chosenShape = FlowNodeShape::Rect;
        if (slashClose != std::string_view::npos &&
            (backClose == std::string_view::npos || slashClose <= backClose)) {
            foundClose = slashClose;
            chosenShape = slashOpen ? FlowNodeShape::Parallelogram : FlowNodeShape::TrapezoidAlt;
        } else if (backClose != std::string_view::npos) {
            foundClose = backClose;
            chosenShape = slashOpen ? FlowNodeShape::Trapezoid : FlowNodeShape::ParallelogramAlt;
        }
        if (foundClose != std::string_view::npos) {
            out.shape = chosenShape;
            out.hasShape = true;
            out.labelUtf8 = cleanFlowLabel(stmt.substr(pos + 2, foundClose - (pos + 2)));
            if (out.labelUtf8.empty()) out.labelUtf8 = out.id;
            pos = foundClose + 2;
        }
    }
    if (!out.hasShape) {
        for (const auto& sp : kShapes) {
            if (pos + sp.open.size() <= n && stmt.compare(pos, sp.open.size(), sp.open) == 0) {
                const size_t foundClose = scanQuotedClose(pos + sp.open.size(), sp.open, sp.close);
                if (foundClose != std::string_view::npos) {
                    out.shape = sp.shape;
                    out.hasShape = true;
                    out.labelUtf8 = cleanFlowLabel(stmt.substr(pos + sp.open.size(), foundClose - (pos + sp.open.size())));
                    if (out.labelUtf8.empty()) out.labelUtf8 = out.id;
                    pos = foundClose + sp.close.size();
                    break;
                }
            }
        }
    }

    if (pos + 3 <= n && stmt.compare(pos, 3, ":::") == 0) {
        pos += 3;
        while (pos < n && (isFlowIdChar(stmt[pos]) || stmt[pos] == '-')) ++pos;
    }
    return true;
}

struct ParsedArrowToken {
    FlowEdgeStyle style = FlowEdgeStyle::Solid;
    bool arrowEnd = true;
    bool arrowStart = false;
    std::string labelUtf8;
};

// Consumes solid (-->, ---), dashed (-.->, -.-), or thick (==>, ===) arrows,
// optional bidirectional '<' prefix, inline labels ("-- text -->"), and
// trailing pipe labels ("|text|").
bool consumeArrowToken(std::string_view stmt, size_t& pos, ParsedArrowToken& out) {
    const size_t n = stmt.size();
    size_t p = pos;
    while (p < n && isSpace(stmt[p])) ++p;
    if (p >= n) return false;

    out = {};
    bool startArr = false;
    if (stmt[p] == '<' && p + 1 < n && (stmt[p + 1] == '-' || stmt[p + 1] == '=')) {
        startArr = true;
        ++p;
    }

    const char c0 = stmt[p];
    if (c0 != '-' && c0 != '=') return false;

    auto isArrowEndMarker = [&](size_t q) -> bool {
        if (q >= n) return false;
        if (stmt[q] == '>') return true;
        if (stmt[q] == 'o' || stmt[q] == 'x') {
            return q + 1 == n || isSpace(stmt[q + 1]) || stmt[q + 1] == '|';
        }
        return false;
    };

    auto findInlineClose = [&](size_t startPos, FlowEdgeStyle style, size_t& closeStart, size_t& closeEnd, bool& endArr) -> bool {
        bool inQ = false;
        for (size_t k = startPos; k < n; ++k) {
            if (inQ) {
                if (stmt[k] == '\\' && k + 1 < n) { ++k; continue; }
                if (stmt[k] == '"') inQ = false;
                continue;
            }
            if (stmt[k] == '"') {
                inQ = true;
                continue;
            }
            if (style == FlowEdgeStyle::Solid) {
                if (k + 1 < n && stmt[k] == '-' && stmt[k + 1] == '-') {
                    size_t endDash = k + 2;
                    while (endDash < n && stmt[endDash] == '-') ++endDash;
                    if (endDash < n && stmt[endDash] == '>') {
                        closeStart = k;
                        closeEnd = endDash + 1;
                        endArr = true;
                        return true;
                    }
                    if (endDash - k >= 3) {
                        closeStart = k;
                        closeEnd = endDash;
                        endArr = false;
                        return true;
                    }
                }
            } else if (style == FlowEdgeStyle::Thick) {
                if (k + 1 < n && stmt[k] == '=' && stmt[k + 1] == '=') {
                    size_t endEq = k + 2;
                    while (endEq < n && stmt[endEq] == '=') ++endEq;
                    if (endEq < n && stmt[endEq] == '>') {
                        closeStart = k;
                        closeEnd = endEq + 1;
                        endArr = true;
                        return true;
                    }
                    if (endEq - k >= 3) {
                        closeStart = k;
                        closeEnd = endEq;
                        endArr = false;
                        return true;
                    }
                }
            } else {
                if (k + 1 < n && stmt[k] == '-' && stmt[k + 1] == '.') {
                    size_t endD = k + 2;
                    while (endD < n && (stmt[endD] == '-' || stmt[endD] == '.')) ++endD;
                    if (endD < n && stmt[endD] == '>') {
                        closeStart = k;
                        closeEnd = endD + 1;
                        endArr = true;
                        return true;
                    }
                    if (endD > k + 2 && stmt[endD - 1] == '-') {
                        closeStart = k;
                        closeEnd = endD;
                        endArr = false;
                        return true;
                    }
                }
                if (k + 1 < n && stmt[k] == '.' && stmt[k + 1] == '-') {
                    size_t endD = k + 2;
                    while (endD < n && (stmt[endD] == '-' || stmt[endD] == '.')) ++endD;
                    if (endD < n && stmt[endD] == '>') {
                        closeStart = k;
                        closeEnd = endD + 1;
                        endArr = true;
                        return true;
                    }
                    if (endD - k >= 2 && stmt[endD - 1] == '-') {
                        closeStart = k;
                        closeEnd = endD;
                        endArr = false;
                        return true;
                    }
                }
            }
        }
        return false;
    };

    auto sliceIsValidNodeGroup = [&](std::string_view slice) -> bool {
        slice = trimSpaces(slice);
        if (slice.empty() || slice.front() == '"') return false;
        size_t sp = 0;
        ParsedNodeToken dummy{};
        if (!consumeNodeToken(slice, sp, dummy)) return false;
        while (sp < slice.size()) {
            while (sp < slice.size() && isSpace(slice[sp])) ++sp;
            if (sp == slice.size()) break;
            if (slice[sp] == '&') {
                ++sp;
                ParsedNodeToken nextDummy{};
                if (!consumeNodeToken(slice, sp, nextDummy)) return false;
            } else {
                return false;
            }
        }
        return true;
    };

    if (c0 == '-' && p + 1 < n && stmt[p + 1] == '.') {
        out.style = FlowEdgeStyle::Dashed;
        out.arrowStart = startArr;
        size_t q = p + 2;
        while (q < n && (stmt[q] == '.' || stmt[q] == '-')) ++q;
        if (isArrowEndMarker(q)) {
            out.arrowEnd = (stmt[q] == '>');
            pos = q + 1;
        } else if (q > p + 2 && stmt[q - 1] == '-') {
            size_t cs = 0, ce = 0;
            bool ea = false;
            if (q < n && isSpace(stmt[q]) && findInlineClose(q, FlowEdgeStyle::Dashed, cs, ce, ea) &&
                !sliceIsValidNodeGroup(stmt.substr(q, cs - q))) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, cs - q));
                out.arrowEnd = ea;
                pos = ce;
            } else {
                out.arrowEnd = false;
                pos = q;
            }
        } else {
            size_t cs = 0, ce = 0;
            bool ea = false;
            if (findInlineClose(p + 2, FlowEdgeStyle::Dashed, cs, ce, ea)) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(p + 2, cs - (p + 2)));
                out.arrowEnd = ea;
                pos = ce;
            } else {
                return false;
            }
        }
    }
    else if (c0 == '=' && p + 1 < n && stmt[p + 1] == '=') {
        out.style = FlowEdgeStyle::Thick;
        out.arrowStart = startArr;
        size_t q = p;
        while (q < n && stmt[q] == '=') ++q;
        if (q < n && stmt[q] == '>') {
            out.arrowEnd = true;
            pos = q + 1;
        } else if (q - p >= 3) {
            size_t cs = 0, ce = 0;
            bool ea = false;
            if (q < n && isSpace(stmt[q]) && findInlineClose(q, FlowEdgeStyle::Thick, cs, ce, ea) &&
                !sliceIsValidNodeGroup(stmt.substr(q, cs - q))) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, cs - q));
                out.arrowEnd = ea;
                pos = ce;
            } else {
                out.arrowEnd = false;
                pos = q;
            }
        } else {
            size_t cs = 0, ce = 0;
            bool ea = false;
            if (findInlineClose(q, FlowEdgeStyle::Thick, cs, ce, ea)) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, cs - q));
                out.arrowEnd = ea;
                pos = ce;
            } else {
                return false;
            }
        }
    }
    else if (c0 == '-' && p + 1 < n && (stmt[p + 1] == '-' || stmt[p + 1] == '>')) {
        out.style = FlowEdgeStyle::Solid;
        out.arrowStart = startArr;
        size_t q = p;
        while (q < n && stmt[q] == '-') ++q;
        if (isArrowEndMarker(q)) {
            out.arrowEnd = (stmt[q] == '>');
            pos = q + 1;
        } else if (q - p >= 3) {
            size_t cs = 0, ce = 0;
            bool ea = false;
            if (q < n && isSpace(stmt[q]) && findInlineClose(q, FlowEdgeStyle::Solid, cs, ce, ea) &&
                !sliceIsValidNodeGroup(stmt.substr(q, cs - q))) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, cs - q));
                out.arrowEnd = ea;
                pos = ce;
            } else {
                out.arrowEnd = false;
                pos = q;
            }
        } else if (q - p >= 2) {
            size_t cs = 0, ce = 0;
            bool ea = false;
            if (findInlineClose(q, FlowEdgeStyle::Solid, cs, ce, ea)) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, cs - q));
                out.arrowEnd = ea;
                pos = ce;
            } else {
                return false;
            }
        } else {
            return false;
        }
    } else {
        return false;
    }

    size_t lp = pos;
    while (lp < n && isSpace(stmt[lp])) ++lp;
    if (lp < n && stmt[lp] == '|') {
        size_t closePipe = lp + 1;
        bool inQ = false;
        while (closePipe < n) {
            if (stmt[closePipe] == '\\' && closePipe + 1 < n) { closePipe += 2; continue; }
            if (stmt[closePipe] == '"') { inQ = !inQ; ++closePipe; continue; }
            if (!inQ && stmt[closePipe] == '|') break;
            ++closePipe;
        }
        if (closePipe < n && stmt[closePipe] == '|') {
            out.labelUtf8 = cleanFlowLabel(stmt.substr(lp + 1, closePipe - lp - 1));
            pos = closePipe + 1;
        }
    }
    return true;
}

// Splits a line on top-level semicolons outside quotes and brackets/braces/parens,
// stripping any trailing Mermaid "%%" comment.
std::vector<std::string_view> splitStatementsOnLine(std::string_view line) {
    std::vector<std::string_view> out;
    size_t start = 0;
    bool inQuotes = false;
    bool inPipe = false;
    int braceDepth = 0;
    int bracketDepth = 0;
    int parenDepth = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (inQuotes && c == '\\' && i + 1 < line.size()) { ++i; continue; }
        if (c == '"') { inQuotes = !inQuotes; continue; }
        if (!inQuotes) {
            if (c == '|' && bracketDepth == 0 && parenDepth == 0 && braceDepth == 0) {
                if (inPipe) {
                    inPipe = false;
                } else {
                    bool hasClose = false;
                    bool q = false;
                    for (size_t j = i + 1; j < line.size(); ++j) {
                        if (line[j] == '\\' && j + 1 < line.size()) { ++j; continue; }
                        if (line[j] == '"') { q = !q; continue; }
                        if (!q && line[j] == '|') { hasClose = true; break; }
                    }
                    if (hasClose) inPipe = true;
                }
                continue;
            }
            if (inPipe) continue;
            if (c == '%' && i + 1 < line.size() && line[i + 1] == '%') {
                const auto seg = trimSpaces(line.substr(start, i - start));
                if (!seg.empty()) out.push_back(seg);
                return out;
            }
            if (c == '[') ++bracketDepth;
            else if (c == ']' && bracketDepth > 0) --bracketDepth;
            else if (c == '(') ++parenDepth;
            else if (c == ')' && parenDepth > 0) --parenDepth;
            else if (c == '{') ++braceDepth;
            else if (c == '}' && braceDepth > 0) --braceDepth;
            else if (c == ';' && bracketDepth == 0 && parenDepth == 0 && braceDepth == 0) {
                const auto seg = trimSpaces(line.substr(start, i - start));
                if (!seg.empty()) out.push_back(seg);
                start = i + 1;
            }
        }
    }
    const auto tail = trimSpaces(line.substr(start));
    if (!tail.empty()) out.push_back(tail);
    return out;
}

FlowPointF normalizeVec(float dx, float dy, FlowPointF fallback = {1.0f, 0.0f}) {
    const float len = std::hypot(dx, dy);
    if (len < 1e-4f) return fallback;
    return {dx / len, dy / len};
}

FlowPointF evalCubic(FlowPointF p0, FlowPointF c1, FlowPointF c2, FlowPointF p3, float t) {
    const float u = 1.0f - t;
    const float tt = t * t;
    const float uu = u * u;
    const float uuu = uu * u;
    const float ttt = tt * t;
    return {
        uuu * p0.x + 3.0f * uu * t * c1.x + 3.0f * u * tt * c2.x + ttt * p3.x,
        uuu * p0.y + 3.0f * uu * t * c1.y + 3.0f * u * tt * c2.y + ttt * p3.y,
    };
}

FlowPointF evalCubicTangent(FlowPointF p0, FlowPointF c1, FlowPointF c2, FlowPointF p3, float t) {
    const float u = 1.0f - t;
    const float dx = 3.0f * u * u * (c1.x - p0.x) + 6.0f * u * t * (c2.x - c1.x) + 3.0f * t * t * (p3.x - c2.x);
    const float dy = 3.0f * u * u * (c1.y - p0.y) + 6.0f * u * t * (c2.y - c1.y) + 3.0f * t * t * (p3.y - c2.y);
    return normalizeVec(dx, dy, normalizeVec(p3.x - p0.x, p3.y - p0.y));
}

}

// ----------------------------------------------------------------------------
// [SECTION:FLOWCHART_PARSER] Fence detection and Mermaid statement parser
// ----------------------------------------------------------------------------

bool isFlowchartFenceBlock(std::string_view lang, std::string_view codeUtf8) {
    const std::string norm = normalizeCodeLang(lang);
    if (norm == "flowchart") return true;
    if (norm != "mermaid") return false;

    size_t pos = 0;
    while (pos <= codeUtf8.size()) {
        const size_t nl = codeUtf8.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? codeUtf8.size() : nl;
        const std::string_view t = trimSpaces(codeUtf8.substr(pos, end - pos));
        if (!t.empty() && !(t.size() >= 2 && t[0] == '%' && t[1] == '%')) {
            FlowDirection dir{};
            return parseFlowchartHeaderLine(t, dir);
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return false;
}

FlowGraph parseFlowchart(std::string_view codeUtf8, std::string_view lang, int baseSourceLine) {
    (void)lang;
    static constexpr size_t kMaxFlowNodes = 2000;
    static constexpr size_t kMaxFlowEdges = 8000;
    static constexpr size_t kMaxFlowSubgraphs = 512;
    FlowGraph g{};
    std::unordered_map<std::string, uint32_t> idToIndex;
    std::vector<int> subgraphStack;

    auto upsertNode = [&](const ParsedNodeToken& tok, int lineIdx) -> uint32_t {
        const int curSub = subgraphStack.empty() ? -1 : subgraphStack.back();
        if (auto it = idToIndex.find(tok.id); it != idToIndex.end()) {
            auto& existing = g.nodes[it->second];
            if (tok.hasShape && !existing.hasExplicitDef) {
                existing.shape = tok.shape;
                existing.label = toWide(tok.labelUtf8);
                existing.hasExplicitDef = true;
                existing.sourceLine = lineIdx;
            }
            if (existing.subgraphId < 0 && curSub >= 0) {
                existing.subgraphId = curSub;
            }
            return it->second;
        }
        if (g.nodes.size() >= kMaxFlowNodes) return std::numeric_limits<uint32_t>::max();
        FlowNode fn{};
        fn.index = static_cast<uint32_t>(g.nodes.size());
        fn.id = tok.id;
        fn.label = toWide(tok.labelUtf8);
        fn.shape = tok.shape;
        fn.hasExplicitDef = tok.hasShape;
        fn.sourceLine = lineIdx;
        fn.subgraphId = curSub;
        idToIndex[fn.id] = fn.index;
        g.nodes.push_back(std::move(fn));
        return g.nodes.back().index;
    };

    auto isDirectiveStatement = [](std::string_view s) -> bool {
        static constexpr std::string_view kSpaceDirectives[] = {
            "style", "classDef", "class", "linkStyle", "click"
        };
        for (std::string_view kw : kSpaceDirectives) {
            if (startsWithCI(s, kw) && s.size() > kw.size() && isSpace(s[kw.size()])) {
                size_t after = kw.size();
                ParsedArrowToken dummyArrow{};
                if (consumeArrowToken(s, after, dummyArrow)) return false;
                return true;
            }
        }
        static constexpr std::string_view kColonDirectives[] = {
            "accTitle", "accDescr"
        };
        for (std::string_view kw : kColonDirectives) {
            if (startsWithCI(s, kw)) {
                if (s.size() == kw.size()) return true;
                const char nx = s[kw.size()];
                if (nx == ':' || nx == '{') return true;
                if (isSpace(nx)) {
                    size_t after = kw.size();
                    ParsedArrowToken dummyArrow{};
                    if (consumeArrowToken(s, after, dummyArrow)) return false;
                    return true;
                }
            }
        }
        return false;
    };

    bool passedHeader = false;
    int relLine = 0;
    size_t pos = 0;
    while (pos <= codeUtf8.size()) {
        const size_t nl = codeUtf8.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? codeUtf8.size() : nl;
        std::string_view rawLine = codeUtf8.substr(pos, end - pos);
        if (!rawLine.empty() && rawLine.back() == '\r') rawLine.remove_suffix(1);
        const int docLine = baseSourceLine + relLine++;

        const auto stmts = splitStatementsOnLine(rawLine);
        for (std::string_view stmt : stmts) {
            if (stmt.empty()) continue;

            if (!passedHeader) {
                FlowDirection hdrDir = FlowDirection::TB;
                if (parseFlowchartHeaderLine(stmt, hdrDir)) {
                    g.direction = hdrDir;
                    passedHeader = true;
                    continue;
                }
                passedHeader = true;
            }

            if (isDirectiveStatement(stmt)) {
                continue;
            }

            if (startsWithCI(stmt, "direction") && stmt.size() > 9 && isSpace(stmt[9])) {
                FlowDirection d{};
                if (parseFlowDirectionToken(trimSpaces(stmt.substr(10)), d)) {
                    if (subgraphStack.empty()) {
                        g.direction = d;
                    }
                    continue;
                }
            }

            if (startsWithCI(stmt, "subgraph") && (stmt.size() == 8 || isSpace(stmt[8]))) {
                if (g.subgraphs.size() >= kMaxFlowSubgraphs) {
                    // Preserve nesting stack balance so matching `end` closes the capped level cleanly.
                    subgraphStack.push_back(subgraphStack.empty() ? -1 : subgraphStack.back());
                    continue;
                }
                FlowSubgraph sg{};
                sg.id = static_cast<int>(g.subgraphs.size());
                sg.parentId = subgraphStack.empty() ? -1 : subgraphStack.back();
                sg.sourceLine = docLine;
                std::string_view rest = trimSpaces(stmt.substr(8));
                const size_t lb = rest.find('[');
                const size_t rb = rest.rfind(']');
                if (lb != std::string_view::npos && rb != std::string_view::npos && rb > lb &&
                    trimSpaces(rest.substr(rb + 1)).empty()) {
                    sg.key = std::string(trimSpaces(rest.substr(0, lb)));
                    sg.title = toWide(cleanFlowLabel(rest.substr(lb + 1, rb - lb - 1)));
                } else {
                    const std::string cleaned = cleanFlowLabel(rest);
                    sg.key = cleaned;
                    sg.title = toWide(cleaned);
                }
                if (sg.title.empty()) sg.title = L"Group";
                g.subgraphs.push_back(std::move(sg));
                subgraphStack.push_back(g.subgraphs.back().id);
                continue;
            }

            if (equalsCI(stmt, "end")) {
                if (!subgraphStack.empty()) subgraphStack.pop_back();
                continue;
            }

            // Parse chained node groups ("A & B --> C & D --> E") by forming
            // the Cartesian product of edges between consecutive '&' groups.
            size_t cursor = 0;
            auto consumeNodeGroup = [&](std::vector<uint32_t>& groupOut) -> bool {
                groupOut.clear();
                ParsedNodeToken tok{};
                if (!consumeNodeToken(stmt, cursor, tok)) return false;
                const uint32_t firstIdx = upsertNode(tok, docLine);
                if (firstIdx != std::numeric_limits<uint32_t>::max()) groupOut.push_back(firstIdx);
                while (cursor < stmt.size()) {
                    size_t look = cursor;
                    while (look < stmt.size() && isSpace(stmt[look])) ++look;
                    if (look < stmt.size() && stmt[look] == '&') {
                        cursor = look + 1;
                        ParsedNodeToken nextTok{};
                        if (!consumeNodeToken(stmt, cursor, nextTok)) break;
                        const uint32_t nextIdx = upsertNode(nextTok, docLine);
                        if (nextIdx != std::numeric_limits<uint32_t>::max()) groupOut.push_back(nextIdx);
                    } else {
                        break;
                    }
                }
                return !groupOut.empty();
            };

            std::vector<uint32_t> leftGroup;
            if (!consumeNodeGroup(leftGroup)) continue;

            while (cursor < stmt.size()) {
                ParsedArrowToken arrow{};
                if (!consumeArrowToken(stmt, cursor, arrow)) break;
                std::vector<uint32_t> rightGroup;
                if (!consumeNodeGroup(rightGroup)) break;

                for (uint32_t u : leftGroup) {
                    for (uint32_t v : rightGroup) {
                        if (g.edges.size() >= kMaxFlowEdges) break;
                        FlowEdge fe{};
                        fe.from = u;
                        fe.to = v;
                        fe.label = toWide(arrow.labelUtf8);
                        fe.style = arrow.style;
                        fe.arrowEnd = arrow.arrowEnd;
                        fe.arrowStart = arrow.arrowStart;
                        fe.sourceLine = docLine;
                        g.edges.push_back(std::move(fe));
                    }
                    if (g.edges.size() >= kMaxFlowEdges) break;
                }
                leftGroup = std::move(rightGroup);
            }
        }

        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }

    g.valid = !g.nodes.empty();
    return g;
}

FlowLayout layoutFlowchart(
    const FlowGraph& graph,
    const std::function<FlowSizeF(const FlowNode&)>& measureNode,
    const std::function<FlowSizeF(std::wstring_view)>& measureEdgeLabel,
    const FlowLayoutMetrics& metrics) {
    // ------------------------------------------------------------------------
    // [SECTION:SUGIYAMA_LAYERING_AND_ORDERING] Measurement, cycle removal, layering, and ordering
    // ------------------------------------------------------------------------

    FlowLayout out{};
    out.direction = graph.direction;
    if (!graph.valid || graph.nodes.empty()) return out;

    const size_t n = graph.nodes.size();
    const size_t m = graph.edges.size();
    const bool horiz = (graph.direction == FlowDirection::LR || graph.direction == FlowDirection::RL);
    const bool reversed = (graph.direction == FlowDirection::RL || graph.direction == FlowDirection::BT);

    std::vector<FlowSizeF> nodeSizes(n);
    for (size_t i = 0; i < n; ++i) {
        FlowSizeF sz = measureNode ? measureNode(graph.nodes[i]) : FlowSizeF{110.0f, 40.0f};
        sz.width = std::max(44.0f, sz.width);
        sz.height = std::max(28.0f, sz.height);
        nodeSizes[i] = sz;
    }

    std::vector<FlowSizeF> edgeLabelSizes(m);
    for (size_t i = 0; i < m; ++i) {
        if (!graph.edges[i].label.empty()) {
            edgeLabelSizes[i] = measureEdgeLabel
                ? measureEdgeLabel(graph.edges[i].label)
                : FlowSizeF{static_cast<float>(graph.edges[i].label.size()) * 9.0f + 14.0f, 22.0f};
        }
    }

    std::vector<std::vector<size_t>> adjEdges(n);
    std::vector<int> rawInDeg(n, 0);
    for (size_t ei = 0; ei < m; ++ei) {
        const auto& e = graph.edges[ei];
        if (e.from < n && e.to < n) {
            adjEdges[e.from].push_back(ei);
            if (e.from != e.to) ++rawInDeg[e.to];
        }
    }

    // Iterative three-color DFS (0 = unvisited, 1 = active, 2 = done) marks
    // self-loops and cycle-closing back-edges to obtain a DAG for layering.
    std::vector<bool> isSelfLoop(m, false);
    std::vector<bool> isBackEdge(m, false);
    std::vector<uint8_t> color(n, 0);

    struct DfsFrame {
        uint32_t u = 0;
        size_t nextEdge = 0;
    };
    std::vector<DfsFrame> dfsStack;
    auto runDfs = [&](uint32_t start) {
        color[start] = 1;
        dfsStack.push_back({start, 0});
        while (!dfsStack.empty()) {
            auto& top = dfsStack.back();
            const uint32_t u = top.u;
            if (top.nextEdge < adjEdges[u].size()) {
                const size_t ei = adjEdges[u][top.nextEdge++];
                const uint32_t v = graph.edges[ei].to;
                if (v == u) {
                    isSelfLoop[ei] = true;
                } else if (color[v] == 1) {
                    isBackEdge[ei] = true;
                } else if (color[v] == 0) {
                    color[v] = 1;
                    dfsStack.push_back({v, 0});
                }
            } else {
                color[u] = 2;
                dfsStack.pop_back();
            }
        }
    };

    for (size_t i = 0; i < n; ++i) {
        if (rawInDeg[i] == 0 && color[i] == 0) runDfs(static_cast<uint32_t>(i));
    }
    for (size_t i = 0; i < n; ++i) {
        if (color[i] == 0) runDfs(static_cast<uint32_t>(i));
    }

    std::vector<std::vector<uint32_t>> dagOut(n);
    std::vector<std::vector<uint32_t>> dagIn(n);
    std::vector<int> inDeg(n, 0);
    for (size_t ei = 0; ei < m; ++ei) {
        if (isSelfLoop[ei] || isBackEdge[ei]) continue;
        const uint32_t u = graph.edges[ei].from;
        const uint32_t v = graph.edges[ei].to;
        if (u >= n || v >= n) continue;
        dagOut[u].push_back(v);
        dagIn[v].push_back(u);
        ++inDeg[v];
    }

    // Longest-path topological layering (Kahn's algorithm) places every DAG edge
    // strictly forward: layer[v] >= layer[u] + 1.
    std::queue<uint32_t> q;
    std::vector<int> layer(n, 0);
    for (size_t i = 0; i < n; ++i) {
        if (inDeg[i] == 0) q.push(static_cast<uint32_t>(i));
    }
    while (!q.empty()) {
        const uint32_t u = q.front();
        q.pop();
        for (uint32_t v : dagOut[u]) {
            layer[v] = std::max(layer[v], layer[u] + 1);
            if (--inDeg[v] == 0) q.push(v);
        }
    }

    int maxLayer = 0;
    for (int l : layer) maxLayer = std::max(maxLayer, l);
    std::vector<std::vector<uint32_t>> layers(static_cast<size_t>(maxLayer + 1));
    for (size_t i = 0; i < n; ++i) {
        layers[static_cast<size_t>(layer[i])].push_back(static_cast<uint32_t>(i));
    }

    std::vector<float> orderPos(n, 0.0f);
    auto refreshOrderPos = [&]() {
        for (const auto& lv : layers) {
            for (size_t idx = 0; idx < lv.size(); ++idx) {
                orderPos[lv[idx]] = static_cast<float>(idx);
            }
        }
    };
    refreshOrderPos();

    // Four alternating top-down / bottom-up barycenter sweeps reduce crossings
    // using quantized integer keys for a strict weak ordering.
    std::vector<int64_t> baryKey(n, 0);
    for (int pass = 0; pass < 4; ++pass) {
        if (pass % 2 == 0) {
            for (size_t li = 1; li < layers.size(); ++li) {
                auto& lv = layers[li];
                for (uint32_t u : lv) {
                    double b = static_cast<double>(orderPos[u]);
                    if (!dagIn[u].empty()) {
                        double sum = 0.0;
                        for (uint32_t p : dagIn[u]) sum += static_cast<double>(orderPos[p]);
                        b = sum / static_cast<double>(dagIn[u].size());
                    }
                    baryKey[u] = static_cast<int64_t>(std::llround(b * 1000.0));
                }
                std::stable_sort(lv.begin(), lv.end(), [&](uint32_t a, uint32_t b) {
                    if (baryKey[a] != baryKey[b]) return baryKey[a] < baryKey[b];
                    return a < b;
                });
                refreshOrderPos();
            }
        } else {
            for (int li = maxLayer - 1; li >= 0; --li) {
                auto& lv = layers[static_cast<size_t>(li)];
                for (uint32_t u : lv) {
                    double b = static_cast<double>(orderPos[u]);
                    if (!dagOut[u].empty()) {
                        double sum = 0.0;
                        for (uint32_t c : dagOut[u]) sum += static_cast<double>(orderPos[c]);
                        b = sum / static_cast<double>(dagOut[u].size());
                    }
                    baryKey[u] = static_cast<int64_t>(std::llround(b * 1000.0));
                }
                std::stable_sort(lv.begin(), lv.end(), [&](uint32_t a, uint32_t b) {
                    if (baryKey[a] != baryKey[b]) return baryKey[a] < baryKey[b];
                    return a < b;
                });
                refreshOrderPos();
            }
        }
    }

    // ------------------------------------------------------------------------
    // [SECTION:COORDINATE_PROJECTION_AND_SUBGRAPHS] Coordinate assignment, mirroring, and subgraphs
    // ------------------------------------------------------------------------

    // Compute each layer's thickness along the main flow axis and widen
    // inter-layer gaps when adjacent-layer edge labels require extra room.
    std::vector<float> layerSpan(layers.size(), 0.0f);
    for (size_t li = 0; li < layers.size(); ++li) {
        for (uint32_t u : layers[li]) {
            layerSpan[li] = std::max(layerSpan[li], horiz ? nodeSizes[u].width : nodeSizes[u].height);
        }
    }

    std::vector<float> gapAfterLayer(layers.size(), metrics.rankGap);
    for (size_t ei = 0; ei < m; ++ei) {
        if (isSelfLoop[ei] || isBackEdge[ei]) continue;
        const auto& e = graph.edges[ei];
        if (e.label.empty() || e.from >= n || e.to >= n) continue;
        const int lu = layer[e.from];
        const int lv = layer[e.to];
        if (lv == lu + 1 && lu >= 0 && static_cast<size_t>(lu) < gapAfterLayer.size()) {
            const float needed = (horiz ? edgeLabelSizes[ei].width : edgeLabelSizes[ei].height) + 34.0f;
            gapAfterLayer[static_cast<size_t>(lu)] = std::max(gapAfterLayer[static_cast<size_t>(lu)], needed);
        }
    }

    std::vector<float> layerOrigin(layers.size(), 0.0f);
    float cursorMain = 0.0f;
    for (size_t li = 0; li < layers.size(); ++li) {
        layerOrigin[li] = cursorMain;
        cursorMain += layerSpan[li] + gapAfterLayer[li];
    }

    out.nodes.resize(n);
    for (size_t li = 0; li < layers.size(); ++li) {
        const auto& lv = layers[li];
        float totalCross = 0.0f;
        for (size_t k = 0; k < lv.size(); ++k) {
            const uint32_t u = lv[k];
            totalCross += horiz ? nodeSizes[u].height : nodeSizes[u].width;
            if (k > 0) totalCross += metrics.crossGap;
        }

        float curCross = -totalCross * 0.5f;
        for (uint32_t u : lv) {
            const float w = nodeSizes[u].width;
            const float h = nodeSizes[u].height;
            LaidOutFlowNode ln{};
            ln.index = u;
            ln.id = graph.nodes[u].id;
            ln.label = graph.nodes[u].label;
            ln.shape = graph.nodes[u].shape;
            ln.sourceLine = graph.nodes[u].sourceLine;
            ln.subgraphId = graph.nodes[u].subgraphId;
            ln.layer = static_cast<int>(li);
            if (horiz) {
                ln.x = layerOrigin[li] + (layerSpan[li] - w) * 0.5f;
                ln.y = curCross;
                curCross += h + metrics.crossGap;
            } else {
                ln.x = curCross;
                ln.y = layerOrigin[li] + (layerSpan[li] - h) * 0.5f;
                curCross += w + metrics.crossGap;
            }
            ln.width = w;
            ln.height = h;
            out.nodes[u] = std::move(ln);
        }
    }

    // Mirror canonical TB/LR coordinates across the primary axis for BT/RL.
    if (reversed) {
        for (auto& ln : out.nodes) {
            if (horiz) ln.x = -(ln.x + ln.width);
            else ln.y = -(ln.y + ln.height);
        }
    }

    // Compute nested subgraph bounding boxes bottom-up (deepest first so parent
    // boxes enclose padded child subgraphs), then reverse for outermost-first draw.
    if (!graph.subgraphs.empty()) {
        const size_t sgCount = graph.subgraphs.size();
        std::vector<int> sgDepth(sgCount, 0);
        // O(S) iterative 3-color memoized parent-chain depth (0=unvisited, 1=on-stack, 2=done).
        std::vector<uint8_t> color(sgCount, 0);
        std::vector<size_t> chain;
        chain.reserve(32);
        for (size_t i = 0; i < sgCount; ++i) {
            if (color[i] == 2) continue;
            chain.clear();
            int cur = static_cast<int>(i);
            int baseDepth = 0;
            while (cur >= 0 && static_cast<size_t>(cur) < sgCount) {
                const size_t u = static_cast<size_t>(cur);
                if (color[u] == 2) {
                    baseDepth = sgDepth[u] + 1;
                    break;
                }
                if (color[u] == 1) {
                    // Cycle guard: break cleanly without re-traversing.
                    baseDepth = 0;
                    break;
                }
                color[u] = 1;
                chain.push_back(u);
                cur = graph.subgraphs[u].parentId;
            }
            for (size_t k = chain.size(); k > 0; --k) {
                const size_t u = chain[k - 1];
                sgDepth[u] = baseDepth++;
                color[u] = 2;
            }
        }
        std::vector<size_t> order(sgCount);
        std::iota(order.begin(), order.end(), 0);
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return sgDepth[a] > sgDepth[b]; });

        std::vector<bool> sgValid(graph.subgraphs.size(), false);
        std::vector<float> sgMinX(graph.subgraphs.size(), std::numeric_limits<float>::max());
        std::vector<float> sgMinY(graph.subgraphs.size(), std::numeric_limits<float>::max());
        std::vector<float> sgMaxX(graph.subgraphs.size(), std::numeric_limits<float>::lowest());
        std::vector<float> sgMaxY(graph.subgraphs.size(), std::numeric_limits<float>::lowest());

        for (const auto& ln : out.nodes) {
            int sid = ln.subgraphId;
            if (sid >= 0 && sid < static_cast<int>(graph.subgraphs.size())) {
                const auto u = static_cast<size_t>(sid);
                sgValid[u] = true;
                sgMinX[u] = std::min(sgMinX[u], ln.x);
                sgMinY[u] = std::min(sgMinY[u], ln.y);
                sgMaxX[u] = std::max(sgMaxX[u], ln.x + ln.width);
                sgMaxY[u] = std::max(sgMaxY[u], ln.y + ln.height);
            }
        }
        for (size_t sid : order) {
            if (!sgValid[sid]) continue;
            sgMinX[sid] -= metrics.subgraphPadX;
            sgMaxX[sid] += metrics.subgraphPadX;
            sgMinY[sid] -= (metrics.subgraphPadY + metrics.subgraphHeaderH);
            sgMaxY[sid] += metrics.subgraphPadY;
            const int pid = graph.subgraphs[sid].parentId;
            if (pid >= 0 && pid < static_cast<int>(graph.subgraphs.size())) {
                const auto pu = static_cast<size_t>(pid);
                sgValid[pu] = true;
                sgMinX[pu] = std::min(sgMinX[pu], sgMinX[sid]);
                sgMinY[pu] = std::min(sgMinY[pu], sgMinY[sid]);
                sgMaxX[pu] = std::max(sgMaxX[pu], sgMaxX[sid]);
                sgMaxY[pu] = std::max(sgMaxY[pu], sgMaxY[sid]);
            }
        }
        std::reverse(order.begin(), order.end());
        for (size_t sid : order) {
            if (!sgValid[sid]) continue;
            LaidOutFlowSubgraph lsg{};
            lsg.id = graph.subgraphs[sid].id;
            lsg.depth = sgDepth[sid];
            lsg.title = graph.subgraphs[sid].title;
            lsg.x = sgMinX[sid];
            lsg.y = sgMinY[sid];
            lsg.width = sgMaxX[sid] - sgMinX[sid];
            lsg.height = sgMaxY[sid] - sgMinY[sid];
            lsg.headerH = metrics.subgraphHeaderH;
            out.subgraphs.push_back(std::move(lsg));
        }
    }

    // ------------------------------------------------------------------------
    // [SECTION:EDGE_ROUTING_AND_BOUNDS] Port assignment, loop/detour/forward routing, and bounds
    // ------------------------------------------------------------------------

    float globalMinY = std::numeric_limits<float>::max();
    float globalMaxY = std::numeric_limits<float>::lowest();
    float globalMinX = std::numeric_limits<float>::max();
    float globalMaxX = std::numeric_limits<float>::lowest();
    for (const auto& ln : out.nodes) {
        globalMinX = std::min(globalMinX, ln.x);
        globalMaxX = std::max(globalMaxX, ln.x + ln.width);
        globalMinY = std::min(globalMinY, ln.y);
        globalMaxY = std::max(globalMaxY, ln.y + ln.height);
    }

    std::vector<std::vector<size_t>> fwdOutEdges(n), fwdInEdges(n);
    for (size_t ei = 0; ei < m; ++ei) {
        if (isSelfLoop[ei] || isBackEdge[ei]) continue;
        const auto& e = graph.edges[ei];
        if (e.from < n && e.to < n) {
            fwdOutEdges[e.from].push_back(ei);
            fwdInEdges[e.to].push_back(ei);
        }
    }
    auto sortPorts = [&](std::vector<std::vector<size_t>>& ports, bool byTarget, std::vector<size_t>& portPos) {
        for (size_t u = 0; u < n; ++u) {
            std::sort(ports[u].begin(), ports[u].end(), [&](size_t a, size_t b) {
                const auto& na = out.nodes[byTarget ? graph.edges[a].to : graph.edges[a].from];
                const auto& nb = out.nodes[byTarget ? graph.edges[b].to : graph.edges[b].from];
                const float ca = horiz ? (na.y + na.height * 0.5f) : (na.x + na.width * 0.5f);
                const float cb = horiz ? (nb.y + nb.height * 0.5f) : (nb.x + nb.width * 0.5f);
                if (ca != cb) return ca < cb;
                return a < b;
            });
            for (size_t idx = 0; idx < ports[u].size(); ++idx) {
                portPos[ports[u][idx]] = idx;
            }
        }
    };
    std::vector<size_t> outPortPos(m, 0);
    std::vector<size_t> inPortPos(m, 0);
    sortPorts(fwdOutEdges, true, outPortPos);
    sortPorts(fwdInEdges, false, inPortPos);

    // Spread multiple forward edges across flat node faces; pointed/curved
    // shapes (Diamond, Hexagon, Circle, Stadium) keep a single center port.
    auto portOffset = [](size_t portCount, size_t posIdx, float maxSpan, FlowNodeShape shape) -> float {
        if (portCount <= 1) return 0.0f;
        if (shape == FlowNodeShape::Diamond || shape == FlowNodeShape::Hexagon ||
            shape == FlowNodeShape::Circle || shape == FlowNodeShape::DoubleCircle ||
            shape == FlowNodeShape::Stadium) {
            return 0.0f;
        }
        const float factor = 0.32f;
        const float frac = (static_cast<float>(posIdx) / static_cast<float>(portCount - 1)) - 0.5f;
        return frac * maxSpan * factor;
    };

    std::vector<int> parallelIdx(m, 0);
    std::vector<int> parallelCount(m, 1);
    {
        std::unordered_map<uint64_t, std::vector<size_t>> pairEdges;
        pairEdges.reserve(m);
        for (size_t ei = 0; ei < m; ++ei) {
            if (isSelfLoop[ei] || isBackEdge[ei]) continue;
            const uint64_t u = graph.edges[ei].from;
            const uint64_t v = graph.edges[ei].to;
            if (u >= n || v >= n) continue;
            pairEdges[(u << 32) | v].push_back(ei);
        }
        for (const auto& kv : pairEdges) {
            const auto& list = kv.second;
            if (list.size() > 1) {
                const int cnt = static_cast<int>(list.size());
                for (size_t k = 0; k < list.size(); ++k) {
                    parallelIdx[list[k]] = static_cast<int>(k);
                    parallelCount[list[k]] = cnt;
                }
            }
        }
    }

    // Projects a self-loop endpoint onto the exact contour of each of the 13
    // node shapes (top edge for LR/RL, right edge for TB/BT).
    auto selfLoopAnchor = [](const LaidOutFlowNode& node, bool horizLayout, float signedFrac, FlowPointF& pt) {
        const float w = node.width;
        const float h = node.height;
        const float cx = node.x + w * 0.5f;
        const float cy = node.y + h * 0.5f;
        const float sk = std::min(w * 0.16f, 12.0f);
        const float hx = std::min(w * 0.22f, 13.0f);
        if (horizLayout) {
            float dx = signedFrac * w;
            if (node.shape == FlowNodeShape::Parallelogram) dx += sk * 0.35f;
            else if (node.shape == FlowNodeShape::ParallelogramAlt) dx -= sk * 0.35f;
            else if (node.shape == FlowNodeShape::Trapezoid) {
                const float maxHalf = std::max(4.0f, w * 0.5f - sk - 2.0f);
                dx = std::clamp(dx, -maxHalf, maxHalf);
            }
            float yAnchor = node.y;
            if (node.shape == FlowNodeShape::Circle || node.shape == FlowNodeShape::DoubleCircle) {
                const float rx = std::max(1.0f, w * 0.5f);
                const float ry = std::max(1.0f, h * 0.5f);
                const float t = std::clamp(dx / rx, -0.95f, 0.95f);
                yAnchor = cy - ry * std::sqrt(std::max(0.0f, 1.0f - t * t));
            } else if (node.shape == FlowNodeShape::Diamond) {
                const float frac = std::min(1.0f, std::abs(dx) / std::max(1.0f, w * 0.5f));
                yAnchor = node.y + frac * (h * 0.5f);
            } else if (node.shape == FlowNodeShape::Hexagon) {
                const float flatHalf = std::max(0.0f, w * 0.5f - hx);
                if (std::abs(dx) > flatHalf && hx > 0.5f) {
                    const float over = std::min(1.0f, (std::abs(dx) - flatHalf) / hx);
                    yAnchor = node.y + over * (h * 0.5f);
                }
            } else if (node.shape == FlowNodeShape::Stadium) {
                const float rad = std::min(h * 0.5f, w * 0.5f);
                const float flatHalf = std::max(0.0f, w * 0.5f - rad);
                if (std::abs(dx) > flatHalf && rad > 0.5f) {
                    const float t = std::clamp((std::abs(dx) - flatHalf) / rad, 0.0f, 0.98f);
                    yAnchor = cy - rad * std::sqrt(std::max(0.0f, 1.0f - t * t));
                }
            }
            pt = {cx + dx, yAnchor};
        } else {
            const float dy = signedFrac * h;
            const float yAnchor = cy + dy;
            const float vFrac = std::clamp((yAnchor - node.y) / std::max(1.0f, h), 0.0f, 1.0f);
            float xAnchor = node.x + w;
            if (node.shape == FlowNodeShape::Circle || node.shape == FlowNodeShape::DoubleCircle) {
                const float rx = std::max(1.0f, w * 0.5f);
                const float ry = std::max(1.0f, h * 0.5f);
                const float t = std::clamp(dy / ry, -0.95f, 0.95f);
                xAnchor = cx + rx * std::sqrt(std::max(0.0f, 1.0f - t * t));
            } else if (node.shape == FlowNodeShape::Diamond) {
                const float frac = std::min(1.0f, std::abs(dy) / std::max(1.0f, h * 0.5f));
                xAnchor = node.x + w - frac * (w * 0.5f);
            } else if (node.shape == FlowNodeShape::Hexagon) {
                const float frac = std::min(1.0f, std::abs(dy) / std::max(1.0f, h * 0.5f));
                xAnchor = node.x + w - frac * hx;
            } else if (node.shape == FlowNodeShape::Stadium) {
                const float rad = std::min(h * 0.5f, w * 0.5f);
                const float t = std::clamp(std::abs(dy) / std::max(1.0f, rad), 0.0f, 0.98f);
                xAnchor = (node.x + w - rad) + rad * std::sqrt(std::max(0.0f, 1.0f - t * t));
            } else if (node.shape == FlowNodeShape::Parallelogram || node.shape == FlowNodeShape::TrapezoidAlt) {
                xAnchor = node.x + w - vFrac * sk;
            } else if (node.shape == FlowNodeShape::ParallelogramAlt || node.shape == FlowNodeShape::Trapezoid) {
                xAnchor = (node.x + w - sk) + vFrac * sk;
            }
            pt = {xAnchor, yAnchor};
        }
    };

    int backTrackIdx = 0;
    int skipTrackIdx = 0;
    std::vector<int> nodeSelfLoopCount(n, 0);
    out.edges.reserve(m);

    for (size_t ei = 0; ei < m; ++ei) {
        const auto& e = graph.edges[ei];
        if (e.from >= n || e.to >= n) continue;
        const auto& nu = out.nodes[e.from];
        const auto& nv = out.nodes[e.to];

        LaidOutFlowEdge le{};
        le.from = e.from;
        le.to = e.to;
        le.label = e.label;
        le.style = e.style;
        le.arrowEnd = e.arrowEnd;
        le.arrowStart = e.arrowStart;
        le.isBackEdge = isBackEdge[ei];
        le.isSelfLoop = isSelfLoop[ei];
        le.hasLabel = !e.label.empty();
        le.labelSize = edgeLabelSizes[ei];

        if (le.isSelfLoop) {
            const int selfIdx = nodeSelfLoopCount[e.from]++;
            const float rOut = 28.0f + static_cast<float>(selfIdx) * 14.0f;
            FlowPointF pEnd{};
            if (horiz) {
                selfLoopAnchor(nu, true, +0.18f, le.start);
                selfLoopAnchor(nu, true, -0.18f, pEnd);
                const float topY = std::min(le.start.y, pEnd.y);
                const FlowPointF c1 = {le.start.x + rOut * 0.7f, topY - rOut * 1.45f};
                const FlowPointF c2 = {pEnd.x - rOut * 0.7f, topY - rOut * 1.45f};
                le.segments.push_back({c1, c2, pEnd});
                le.endTangent = evalCubicTangent(le.start, c1, c2, pEnd, 1.0f);
                le.startTangent = evalCubicTangent(pEnd, c2, c1, le.start, 1.0f);
                le.labelCenter = evalCubic(le.start, c1, c2, pEnd, 0.5f);
            } else {
                selfLoopAnchor(nu, false, -0.18f, le.start);
                selfLoopAnchor(nu, false, +0.18f, pEnd);
                const float rightX = std::max(le.start.x, pEnd.x);
                const FlowPointF c1 = {rightX + rOut * 1.45f, le.start.y - rOut * 0.65f};
                const FlowPointF c2 = {rightX + rOut * 1.45f, pEnd.y + rOut * 0.65f};
                le.segments.push_back({c1, c2, pEnd});
                le.endTangent = evalCubicTangent(le.start, c1, c2, pEnd, 1.0f);
                le.startTangent = evalCubicTangent(pEnd, c2, c1, le.start, 1.0f);
                le.labelCenter = evalCubic(le.start, c1, c2, pEnd, 0.5f);
            }
            out.edges.push_back(std::move(le));
            continue;
        }

        if (le.isBackEdge) {
            const int track = backTrackIdx++;
            if (horiz) {
                const float spanMinX = std::min(nu.x, nv.x);
                const float spanMaxX = std::max(nu.x + nu.width, nv.x + nv.width);
                float ceilingY = std::min(nu.y, nv.y);
                for (const auto& other : out.nodes) {
                    if (other.x + other.width > spanMinX && other.x < spanMaxX) {
                        ceilingY = std::min(ceilingY, other.y);
                    }
                }
                for (const auto& sg : out.subgraphs) {
                    if (sg.x + sg.width > spanMinX && sg.x < spanMaxX) {
                        ceilingY = std::min(ceilingY, sg.y);
                    }
                }
                const float loopY = ceilingY - metrics.loopMargin - track * metrics.loopTrackStep;
                const float sx = nu.x + nu.width * 0.5f;
                const float sy = nu.y;
                const float ex = nv.x + nv.width * 0.5f;
                const float ey = nv.y;
                const float midX = (sx + ex) * 0.5f;

                le.start = {sx, sy};
                const FlowPointF mid{midX, loopY};
                const FlowPointF c1a{sx, loopY};
                const FlowPointF c2a{sx + (midX - sx) * 0.35f, loopY};
                const FlowPointF c1b{ex + (midX - ex) * 0.35f, loopY};
                const FlowPointF c2b{ex, loopY};
                le.segments.push_back({c1a, c2a, mid});
                le.segments.push_back({c1b, c2b, {ex, ey}});
                le.endTangent = {0.0f, 1.0f};
                le.startTangent = {0.0f, 1.0f};
                le.labelCenter = mid;
            } else {
                const float spanMinY = std::min(nu.y, nv.y);
                const float spanMaxY = std::max(nu.y + nu.height, nv.y + nv.height);
                float rightWallX = std::max(nu.x + nu.width, nv.x + nv.width);
                for (const auto& other : out.nodes) {
                    if (other.y + other.height > spanMinY && other.y < spanMaxY) {
                        rightWallX = std::max(rightWallX, other.x + other.width);
                    }
                }
                for (const auto& sg : out.subgraphs) {
                    if (sg.y + sg.height > spanMinY && sg.y < spanMaxY) {
                        rightWallX = std::max(rightWallX, sg.x + sg.width);
                    }
                }
                const float loopX = rightWallX + metrics.loopMargin + track * metrics.loopTrackStep;
                const float sx = nu.x + nu.width;
                const float sy = nu.y + nu.height * 0.5f;
                const float ex = nv.x + nv.width;
                const float ey = nv.y + nv.height * 0.5f;
                const float midY = (sy + ey) * 0.5f;

                le.start = {sx, sy};
                const FlowPointF mid{loopX, midY};
                const FlowPointF c1a{loopX, sy};
                const FlowPointF c2a{loopX, sy + (midY - sy) * 0.35f};
                const FlowPointF c1b{loopX, ey + (midY - ey) * 0.35f};
                const FlowPointF c2b{loopX, ey};
                le.segments.push_back({c1a, c2a, mid});
                le.segments.push_back({c1b, c2b, {ex, ey}});
                le.endTangent = {-1.0f, 0.0f};
                le.startTangent = {-1.0f, 0.0f};
                le.labelCenter = mid;
            }
            out.edges.push_back(std::move(le));
            continue;
        }

        const float outOff = portOffset(fwdOutEdges[e.from].size(), outPortPos[ei], horiz ? nu.height : nu.width, nu.shape);
        const float inOff = portOffset(fwdInEdges[e.to].size(), inPortPos[ei], horiz ? nv.height : nv.width, nv.shape);
        FlowPointF p0{}, p1{};
        if (horiz) {
            p0 = {reversed ? nu.x : (nu.x + nu.width), nu.y + nu.height * 0.5f + outOff};
            p1 = {reversed ? (nv.x + nv.width) : nv.x, nv.y + nv.height * 0.5f + inOff};
        } else {
            p0 = {nu.x + nu.width * 0.5f + outOff, reversed ? nu.y : (nu.y + nu.height)};
            p1 = {nv.x + nv.width * 0.5f + inOff, reversed ? (nv.y + nv.height) : nv.y};
        }

        // Forward edges spanning >1 layer detour outside the graph bounds if
        // any intermediate-layer node overlaps the straight bounding corridor.
        bool needsDetour = false;
        if (nv.layer > nu.layer + 1) {
            const float segMinX = std::min(p0.x, p1.x);
            const float segMaxX = std::max(p0.x, p1.x);
            const float segMinY = std::min(p0.y, p1.y);
            const float segMaxY = std::max(p0.y, p1.y);
            for (const auto& other : out.nodes) {
                if (other.index == nu.index || other.index == nv.index) continue;
                if (other.layer <= nu.layer || other.layer >= nv.layer) continue;
                const bool hitX = (other.x < segMaxX + 8.0f) && (other.x + other.width > segMinX - 8.0f);
                const bool hitY = (other.y < segMaxY + 8.0f) && (other.y + other.height > segMinY - 8.0f);
                if (hitX && hitY) {
                    needsDetour = true;
                    break;
                }
            }
        }

        le.start = p0;
        if (needsDetour) {
            const int track = skipTrackIdx++;
            if (horiz) {
                const float detourY = globalMaxY + metrics.loopMargin * 0.85f + track * metrics.loopTrackStep;
                const float midX = (p0.x + p1.x) * 0.5f;
                const float dirSign = reversed ? -1.0f : 1.0f;
                const FlowPointF mid{midX, detourY};
                le.segments.push_back({{p0.x + dirSign * 26.0f, p0.y}, {midX - dirSign * 30.0f, detourY}, mid});
                le.segments.push_back({{midX + dirSign * 30.0f, detourY}, {p1.x - dirSign * 26.0f, p1.y}, p1});
                le.endTangent = {dirSign, 0.0f};
                le.startTangent = {-dirSign, 0.0f};
                le.labelCenter = mid;
            } else {
                const float detourX = globalMinX - metrics.loopMargin * 0.85f - track * metrics.loopTrackStep;
                const float midY = (p0.y + p1.y) * 0.5f;
                const float dirSign = reversed ? -1.0f : 1.0f;
                const FlowPointF mid{detourX, midY};
                le.segments.push_back({{p0.x, p0.y + dirSign * 26.0f}, {detourX, midY - dirSign * 30.0f}, mid});
                le.segments.push_back({{detourX, midY + dirSign * 30.0f}, {p1.x, p1.y - dirSign * 26.0f}, p1});
                le.endTangent = {0.0f, dirSign};
                le.startTangent = {0.0f, -dirSign};
                le.labelCenter = mid;
            }
        } else {
            float paraOffset = 0.0f;
            if (parallelCount[ei] > 1) {
                const float sym = static_cast<float>(parallelIdx[ei]) -
                                  0.5f * static_cast<float>(parallelCount[ei] - 1);
                paraOffset = sym * 34.0f;
            }
            FlowPointF c1{}, c2{};
            if (horiz) {
                const float dx = p1.x - p0.x;
                c1 = {p0.x + dx * 0.48f, p0.y + paraOffset};
                c2 = {p1.x - dx * 0.48f, p1.y + paraOffset};
            } else {
                const float dy = p1.y - p0.y;
                c1 = {p0.x + paraOffset, p0.y + dy * 0.48f};
                c2 = {p1.x + paraOffset, p1.y - dy * 0.48f};
            }
            le.segments.push_back({c1, c2, p1});
            le.endTangent = evalCubicTangent(p0, c1, c2, p1, 1.0f);
            le.startTangent = evalCubicTangent(p1, c2, c1, p0, 1.0f);
            le.labelCenter = evalCubic(p0, c1, c2, p1, 0.5f);
        }

        out.edges.push_back(std::move(le));
    }

    // Final tight bounds across nodes, subgraphs, 4-step sampled cubic curves,
    // and centered edge label boxes.
    float minX = std::numeric_limits<float>::max();
    float minY = std::numeric_limits<float>::max();
    float maxX = std::numeric_limits<float>::lowest();
    float maxY = std::numeric_limits<float>::lowest();
    auto includePt = [&](float x, float y) {
        minX = std::min(minX, x);
        maxX = std::max(maxX, x);
        minY = std::min(minY, y);
        maxY = std::max(maxY, y);
    };
    for (const auto& ln : out.nodes) {
        includePt(ln.x, ln.y);
        includePt(ln.x + ln.width, ln.y + ln.height);
    }
    for (const auto& sg : out.subgraphs) {
        includePt(sg.x, sg.y);
        includePt(sg.x + sg.width, sg.y + sg.height);
    }
    for (const auto& le : out.edges) {
        includePt(le.start.x, le.start.y);
        FlowPointF prev = le.start;
        for (const auto& seg : le.segments) {
            for (int k = 1; k <= 4; ++k) {
                const auto pt = evalCubic(prev, seg.c1, seg.c2, seg.end, static_cast<float>(k) * 0.25f);
                includePt(pt.x, pt.y);
            }
            prev = seg.end;
        }
        if (le.hasLabel) {
            includePt(le.labelCenter.x - le.labelSize.width * 0.5f, le.labelCenter.y - le.labelSize.height * 0.5f);
            includePt(le.labelCenter.x + le.labelSize.width * 0.5f, le.labelCenter.y + le.labelSize.height * 0.5f);
        }
    }
    out.minX = minX;
    out.minY = minY;
    out.maxX = maxX;
    out.maxY = maxY;
    return out;
}

}
