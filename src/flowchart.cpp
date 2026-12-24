// ===========================================================================
// Mermaid 流程图解析与分层有向图布局引擎
//
// 职责：
// 1. 语法解析（isFlowchartFenceBlock / parseFlowchart）：
//    支持 flowchart / graph 声明及 TB/TD/BT/LR/RL 方向，解析 13 种节点形状、
//    实线/虚线/粗线及双向箭头、内嵌/管道边标签、& 多节点组链式连接与嵌套 subgraph。
// 2. Sugiyama 风格分层布局（layoutFlowchart）：
//    节点与边标签测量 -> DFS 去环识别自环与回边 -> DAG 最长路径分层 ->
//    4 轮交替重心法减少边交叉 -> 主轴坐标与方向镜像 -> 嵌套子图自底向上包围盒 ->
//    端口分散、跨层碰撞绕行、回边外侧拱形通道与自环贝塞尔路径路由。
// ===========================================================================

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

// ---------------------------------------------------------------------------
// 头部指令、标签清洗与节点/箭头词法解析辅助
// ---------------------------------------------------------------------------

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

// 解析 `flowchart LR` / `graph TD` 头部行并提取布局方向（缺省为 TB）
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

// 清洗节点与边标签文本：剥离外层引号/反引号，并将 \n、转义字符及 <br> 转为真实文本
std::string cleanFlowLabel(std::string_view raw) {
    raw = trimSpaces(raw);
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
        raw = raw.substr(1, raw.size() - 2);
    }
    if (raw.size() >= 2 && raw.front() == '`' && raw.back() == '`') {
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

// 解析单个节点词素（标识 + 可选 13 种形状包裹 + 可选 :::class），推进游标 pos
// Parses one node token starting at `pos`, advancing `pos` past optional shape and `:::class`.
bool consumeNodeToken(std::string_view stmt, size_t& pos, ParsedNodeToken& out) {
    const size_t n = stmt.size();
    while (pos < n && isSpace(stmt[pos])) ++pos;
    if (pos >= n) return false;

    const size_t idStart = pos;
    while (pos < n) {
        const char c = stmt[pos];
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
        // Allow single '-' inside an identifier ONLY if not beginning an arrow (`--`, `-.`, `->`)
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

    // Optional shape wrapper immediately following node ID
    struct ShapeSpec {
        std::string_view open;
        std::string_view close;
        FlowNodeShape shape;
    };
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
        int depth = 1;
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
            if (stmt.compare(scan, closeSeq.size(), closeSeq) == 0) {
                if (!trackNest || depth == 1) return scan;
                --depth;
                scan += closeSeq.size();
                continue;
            }
            ++scan;
        }
        return std::string_view::npos;
    };

    // Disambiguate shared prefixes `[/` (Parallelogram `/]` vs Trapezoid `\]`) and `[\` (ParallelogramAlt `\]` vs TrapezoidAlt `/]`)
    if (pos + 2 <= n && (stmt.compare(pos, 2, "[/") == 0 || stmt.compare(pos, 2, "[\\") == 0)) {
        const bool slashOpen = (stmt[pos + 1] == '/');
        const size_t slashClose = scanQuotedClose(pos + 2, {}, "/]");
        const size_t backClose = scanQuotedClose(pos + 2, {}, "\\]");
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

    // Optional `:::className`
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

// 解析连接箭头词素（实线/虚线/粗线、单/双向箭头、箭身内联标签及末尾 |label|），推进游标 pos
// Consumes a Mermaid flowchart connector starting at `pos`:
//   -->, ---, --->, <-->
//   -.->, -.-, <-.->
//   ==>, ===, <==>
//   -- text -->, -. text .->, == text ==>
//   with optional trailing `|label|`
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

    // Case A: Dashed link `-.` ... (either `-.->`, `-.-`, or `-. label .->` / `-. label .-`)
    if (c0 == '-' && p + 1 < n && stmt[p + 1] == '.') {
        out.style = FlowEdgeStyle::Dashed;
        out.arrowStart = startArr;
        size_t q = p + 2;
        while (q < n && (stmt[q] == '.' || stmt[q] == '-')) ++q;
        if (q < n && (stmt[q] == '>' || stmt[q] == 'o' || stmt[q] == 'x')) {
            out.arrowEnd = (stmt[q] == '>');
            pos = q + 1;
        } else if (q > p + 2 && stmt[q - 1] == '-') {
            out.arrowEnd = false;
            pos = q;
        } else {
            const size_t dotEnd = stmt.find(".->", p + 2);
            const size_t dotPlain = stmt.find(".-", p + 2);
            if (dotEnd != std::string_view::npos && (dotPlain == std::string_view::npos || dotEnd <= dotPlain)) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(p + 2, dotEnd - (p + 2)));
                out.arrowEnd = true;
                pos = dotEnd + 3;
            } else if (dotPlain != std::string_view::npos) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(p + 2, dotPlain - (p + 2)));
                out.arrowEnd = false;
                pos = dotPlain + 2;
            } else {
                return false;
            }
        }
    }
    // Case B: Thick link `==` ... (`==>`, `===`, `== label ==>`)
    else if (c0 == '=' && p + 1 < n && stmt[p + 1] == '=') {
        out.style = FlowEdgeStyle::Thick;
        out.arrowStart = startArr;
        size_t q = p;
        while (q < n && stmt[q] == '=') ++q;
        if (q < n && stmt[q] == '>') {
            out.arrowEnd = true;
            pos = q + 1;
        } else if (q - p >= 3 && (q == n || isSpace(stmt[q]) || stmt[q] == '|')) {
            out.arrowEnd = false;
            pos = q;
        } else {
            const size_t closeArr = stmt.find("==>", q);
            const size_t closeLine = stmt.find("===", q);
            if (closeArr != std::string_view::npos && (closeLine == std::string_view::npos || closeArr <= closeLine)) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, closeArr - q));
                out.arrowEnd = true;
                pos = closeArr + 3;
            } else if (closeLine != std::string_view::npos) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, closeLine - q));
                out.arrowEnd = false;
                pos = closeLine + 3;
            } else {
                return false;
            }
        }
    }
    // Case C: Solid link `--` ... (`-->`, `--->`, `---`, `-- label -->`, `-- label ---`)
    else if (c0 == '-' && p + 1 < n && (stmt[p + 1] == '-' || stmt[p + 1] == '>')) {
        out.style = FlowEdgeStyle::Solid;
        out.arrowStart = startArr;
        size_t q = p;
        while (q < n && stmt[q] == '-') ++q;
        if (q < n && (stmt[q] == '>' || stmt[q] == 'o' || stmt[q] == 'x')) {
            out.arrowEnd = (stmt[q] == '>');
            pos = q + 1;
        } else if (q - p >= 3 && (q == n || isSpace(stmt[q]) || stmt[q] == '|')) {
            out.arrowEnd = false;
            pos = q;
        } else if (q - p >= 2) {
            // Inline label `-- label -->` or `-- label ---`
            const size_t closeArr = stmt.find("-->", q);
            const size_t closeLine = stmt.find("---", q);
            if (closeArr != std::string_view::npos && (closeLine == std::string_view::npos || closeArr <= closeLine)) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, closeArr - q));
                out.arrowEnd = true;
                pos = closeArr + 3;
            } else if (closeLine != std::string_view::npos) {
                out.labelUtf8 = cleanFlowLabel(stmt.substr(q, closeLine - q));
                out.arrowEnd = false;
                pos = closeLine + 3;
            } else {
                return false;
            }
        } else {
            return false;
        }
    } else {
        return false;
    }

    // Optional pipe label `|label|` immediately after arrow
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

// 按顶层分号 ';' 拆分单行中的多条语句（尊重引号与括号嵌套），并截断 '%%' 行尾注释
std::vector<std::string_view> splitStatementsOnLine(std::string_view line) {
    std::vector<std::string_view> out;
    size_t start = 0;
    bool inQuotes = false;
    int braceDepth = 0;
    int bracketDepth = 0;
    int parenDepth = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (inQuotes && c == '\\' && i + 1 < line.size()) { ++i; continue; }
        if (c == '"') { inQuotes = !inQuotes; continue; }
        if (!inQuotes) {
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

// ---------------------------------------------------------------------------
// 三次贝塞尔曲线几何求值（用于边采样包围盒、标签居中与箭头切向计算）
// ---------------------------------------------------------------------------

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

} // namespace

// ---------------------------------------------------------------------------
// 对外解析接口：围栏识别与图结构构建
// ---------------------------------------------------------------------------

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

// 解析 Mermaid 流程图源码为 FlowGraph（节点表、有向边表与嵌套子图栈）
FlowGraph parseFlowchart(std::string_view codeUtf8, std::string_view lang, int baseSourceLine) {
    (void)lang;
    FlowGraph g{};
    std::unordered_map<std::string, uint32_t> idToIndex;
    std::vector<int> subgraphStack;

    // 节点去重登记：若先被边隐式引用后又出现显式形状定义，则补齐形状、标签与源码行号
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

            // Skip styling / metadata directives
            if (startsWithCI(stmt, "style ") || startsWithCI(stmt, "classDef ") ||
                startsWithCI(stmt, "class ") || startsWithCI(stmt, "linkStyle ") ||
                startsWithCI(stmt, "click ") || startsWithCI(stmt, "accTitle") ||
                startsWithCI(stmt, "accDescr")) {
                continue;
            }

            // Optional `direction LR` inside flowchart
            if (startsWithCI(stmt, "direction ")) {
                if (subgraphStack.empty()) {
                    FlowDirection d{};
                    if (parseFlowDirectionToken(trimSpaces(stmt.substr(10)), d)) {
                        g.direction = d;
                    }
                }
                continue;
            }

            // `subgraph id [Title]` or `subgraph Title`
            if (startsWithCI(stmt, "subgraph") && (stmt.size() == 8 || isSpace(stmt[8]))) {
                FlowSubgraph sg{};
                sg.id = static_cast<int>(g.subgraphs.size());
                sg.parentId = subgraphStack.empty() ? -1 : subgraphStack.back();
                sg.sourceLine = docLine;
                std::string_view rest = trimSpaces(stmt.substr(8));
                // Check `id [Title]` pattern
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

            // Parse chained node groups connected by arrows: `A & B -->|yes| C[Work] --> D`
            size_t cursor = 0;
            auto consumeNodeGroup = [&](std::vector<uint32_t>& groupOut) -> bool {
                groupOut.clear();
                ParsedNodeToken tok{};
                if (!consumeNodeToken(stmt, cursor, tok)) return false;
                groupOut.push_back(upsertNode(tok, docLine));
                while (cursor < stmt.size()) {
                    size_t look = cursor;
                    while (look < stmt.size() && isSpace(stmt[look])) ++look;
                    if (look < stmt.size() && stmt[look] == '&') {
                        cursor = look + 1;
                        ParsedNodeToken nextTok{};
                        if (!consumeNodeToken(stmt, cursor, nextTok)) break;
                        groupOut.push_back(upsertNode(nextTok, docLine));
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

                // 左节点组与右节点组做笛卡尔积展开连边（支持 A & B --> C & D 语法）
                for (uint32_t u : leftGroup) {
                    for (uint32_t v : rightGroup) {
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

// ---------------------------------------------------------------------------
// 分层有向图布局引擎（Sugiyama 风格流水线）
// ---------------------------------------------------------------------------

// 将解析后的 FlowGraph 排布为完整的几何节点、嵌套子图框及贝塞尔路由边
FlowLayout layoutFlowchart(
    const FlowGraph& graph,
    const std::function<FlowSizeF(const FlowNode&)>& measureNode,
    const std::function<FlowSizeF(std::wstring_view)>& measureEdgeLabel,
    const FlowLayoutMetrics& metrics) {
    FlowLayout out{};
    out.direction = graph.direction;
    if (!graph.valid || graph.nodes.empty()) return out;

    const size_t n = graph.nodes.size();
    const size_t m = graph.edges.size();
    const bool horiz = (graph.direction == FlowDirection::LR || graph.direction == FlowDirection::RL);
    const bool reversed = (graph.direction == FlowDirection::RL || graph.direction == FlowDirection::BT);

    // 1. Measure nodes & edge labels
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

    // 2. DFS cycle breaking -> identify self-loops & back-edges
    // 使用三色 DFS 破环：优先从入度为 0 的源点出发，将指向栈上灰节点的边标记为回边
    std::vector<std::vector<size_t>> adjEdges(n);
    std::vector<int> rawInDeg(n, 0);
    for (size_t ei = 0; ei < m; ++ei) {
        const auto& e = graph.edges[ei];
        if (e.from < n && e.to < n) {
            adjEdges[e.from].push_back(ei);
            if (e.from != e.to) ++rawInDeg[e.to];
        }
    }

    std::vector<bool> isSelfLoop(m, false);
    std::vector<bool> isBackEdge(m, false);
    std::vector<uint8_t> color(n, 0); // 0=white, 1=gray(on stack), 2=black

    auto dfs = [&](auto&& self, uint32_t u) -> void {
        color[u] = 1;
        for (size_t ei : adjEdges[u]) {
            const uint32_t v = graph.edges[ei].to;
            if (v == u) {
                isSelfLoop[ei] = true;
            } else if (color[v] == 1) {
                isBackEdge[ei] = true;
            } else if (color[v] == 0) {
                self(self, v);
            }
        }
        color[u] = 2;
    };

    // Start from natural source nodes first, then remaining nodes in appearance order
    for (size_t i = 0; i < n; ++i) {
        if (rawInDeg[i] == 0 && color[i] == 0) dfs(dfs, static_cast<uint32_t>(i));
    }
    for (size_t i = 0; i < n; ++i) {
        if (color[i] == 0) dfs(dfs, static_cast<uint32_t>(i));
    }

    // 3. Longest-path layer assignment on the acyclic forward graph
    // 在剔除自环与回边后的 DAG 上执行 Kahn 拓扑排序，按最长前驱路径分配节点层级
    std::vector<std::vector<uint32_t>> dagOut(n);
    std::vector<std::vector<uint32_t>> dagIn(n);
    std::vector<int> inDeg(n, 0);
    for (size_t ei = 0; ei < m; ++ei) {
        if (isSelfLoop[ei] || isBackEdge[ei]) continue;
        const uint32_t u = graph.edges[ei].from;
        const uint32_t v = graph.edges[ei].to;
        dagOut[u].push_back(v);
        dagIn[v].push_back(u);
        ++inDeg[v];
    }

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

    // 4. Crossing reduction (4 alternating barycenter passes with stable order tie-break)
    // 4 轮正反交替重心法（Barycenter）层内排序，按前驱/后继平均序位重排以降低边交叉
    std::vector<float> orderPos(n, 0.0f);
    auto refreshOrderPos = [&]() {
        for (const auto& lv : layers) {
            for (size_t idx = 0; idx < lv.size(); ++idx) {
                orderPos[lv[idx]] = static_cast<float>(idx);
            }
        }
    };
    refreshOrderPos();

    for (int pass = 0; pass < 4; ++pass) {
        if (pass % 2 == 0) {
            for (size_t li = 1; li < layers.size(); ++li) {
                auto& lv = layers[li];
                std::stable_sort(lv.begin(), lv.end(), [&](uint32_t a, uint32_t b) {
                    auto bary = [&](uint32_t u) -> float {
                        if (dagIn[u].empty()) return orderPos[u];
                        float sum = 0.0f;
                        for (uint32_t p : dagIn[u]) sum += orderPos[p];
                        return sum / static_cast<float>(dagIn[u].size());
                    };
                    const float ba = bary(a);
                    const float bb = bary(b);
                    if (std::abs(ba - bb) > 1e-3f) return ba < bb;
                    return a < b;
                });
                refreshOrderPos();
            }
        } else {
            for (int li = maxLayer - 1; li >= 0; --li) {
                auto& lv = layers[static_cast<size_t>(li)];
                std::stable_sort(lv.begin(), lv.end(), [&](uint32_t a, uint32_t b) {
                    auto bary = [&](uint32_t u) -> float {
                        if (dagOut[u].empty()) return orderPos[u];
                        float sum = 0.0f;
                        for (uint32_t c : dagOut[u]) sum += orderPos[c];
                        return sum / static_cast<float>(dagOut[u].size());
                    };
                    const float ba = bary(a);
                    const float bb = bary(b);
                    if (std::abs(ba - bb) > 1e-3f) return ba < bb;
                    return a < b;
                });
                refreshOrderPos();
            }
        }
    }

    // 5. Compute per-layer gaps (expanding slightly when edges carry wide/tall labels)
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
        if (e.label.empty()) continue;
        const int lu = layer[e.from];
        const int lv = layer[e.to];
        if (lv == lu + 1 && lu >= 0 && static_cast<size_t>(lu) < gapAfterLayer.size()) {
            const float needed = (horiz ? edgeLabelSizes[ei].width : edgeLabelSizes[ei].height) + 34.0f;
            gapAfterLayer[static_cast<size_t>(lu)] = std::max(gapAfterLayer[static_cast<size_t>(lu)], needed);
        }
    }

    // Assign node coordinates in canonical (LR or TB) space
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

    // Mirror for RL / BT
    if (reversed) {
        for (auto& ln : out.nodes) {
            if (horiz) ln.x = -(ln.x + ln.width);
            else ln.y = -(ln.y + ln.height);
        }
    }

    // 6. Compute Subgraph bounding boxes (bottom-up for nesting)
    // 按嵌套深度从深到浅归并子图包围盒，再反序从外到内输出以便渲染层正确叠加背景
    if (!graph.subgraphs.empty()) {
        std::vector<int> sgDepth(graph.subgraphs.size(), 0);
        for (size_t i = 0; i < graph.subgraphs.size(); ++i) {
            int p = graph.subgraphs[i].parentId;
            int d = 0;
            while (p >= 0 && p < static_cast<int>(graph.subgraphs.size()) && d < 16) {
                ++d;
                p = graph.subgraphs[static_cast<size_t>(p)].parentId;
            }
            sgDepth[i] = d;
        }
        std::vector<size_t> order(graph.subgraphs.size());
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
        // Emit outer subgraphs first so painters layer cleanly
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

    // 7. Route edges cleanly (forward S-curves, skipping detours, arched back-edges, self-loops)
    // 分别处理四类边路径：自环弧、外侧多轨道拱形回边、跨中间层碰撞绕行边及常规前向 S 型贝塞尔曲线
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

    // Count forward outgoing / incoming ports per node for gentle spread when fan-out/fan-in > 1
    std::vector<std::vector<size_t>> fwdOutEdges(n), fwdInEdges(n);
    for (size_t ei = 0; ei < m; ++ei) {
        if (isSelfLoop[ei] || isBackEdge[ei]) continue;
        const auto& e = graph.edges[ei];
        if (e.from < n && e.to < n) {
            fwdOutEdges[e.from].push_back(ei);
            fwdInEdges[e.to].push_back(ei);
        }
    }
    auto sortPorts = [&](std::vector<std::vector<size_t>>& ports, bool byTarget) {
        for (size_t u = 0; u < n; ++u) {
            std::sort(ports[u].begin(), ports[u].end(), [&](size_t a, size_t b) {
                const auto& na = out.nodes[byTarget ? graph.edges[a].to : graph.edges[a].from];
                const auto& nb = out.nodes[byTarget ? graph.edges[b].to : graph.edges[b].from];
                const float ca = horiz ? (na.y + na.height * 0.5f) : (na.x + na.width * 0.5f);
                const float cb = horiz ? (nb.y + nb.height * 0.5f) : (nb.x + nb.width * 0.5f);
                return ca < cb;
            });
        }
    };
    sortPorts(fwdOutEdges, true);
    sortPorts(fwdInEdges, false);

    auto portOffset = [&](const std::vector<size_t>& list, size_t ei, float maxSpan, FlowNodeShape shape) -> float {
        if (list.size() <= 1) return 0.0f;
        // Anchor directly at vertices/poles for pointed or round shapes so arrows touch cleanly with zero gap
        if (shape == FlowNodeShape::Diamond || shape == FlowNodeShape::Hexagon ||
            shape == FlowNodeShape::Circle || shape == FlowNodeShape::DoubleCircle ||
            shape == FlowNodeShape::Stadium) {
            return 0.0f;
        }
        const float factor = 0.32f;
        size_t pos = 0;
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i] == ei) { pos = i; break; }
        }
        const float frac = (static_cast<float>(pos) / static_cast<float>(list.size() - 1)) - 0.5f;
        return frac * maxSpan * factor;
    };

    // Group parallel forward edges sharing the same (from, to) pair for symmetric curve separation
    std::vector<int> parallelIdx(m, 0);
    std::vector<int> parallelCount(m, 1);
    for (size_t ei = 0; ei < m; ++ei) {
        if (isSelfLoop[ei] || isBackEdge[ei]) continue;
        const uint32_t u = graph.edges[ei].from;
        const uint32_t v = graph.edges[ei].to;
        std::vector<size_t> samePair;
        for (size_t ej = 0; ej < m; ++ej) {
            if (isSelfLoop[ej] || isBackEdge[ej]) continue;
            if (graph.edges[ej].from == u && graph.edges[ej].to == v) samePair.push_back(ej);
        }
        if (samePair.size() > 1) {
            for (size_t k = 0; k < samePair.size(); ++k) {
                if (samePair[k] == ei) {
                    parallelIdx[ei] = static_cast<int>(k);
                    parallelCount[ei] = static_cast<int>(samePair.size());
                    break;
                }
            }
        }
    }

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
            const float rOut = 28.0f;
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
                // Arch gracefully over the top of the nodes spanned between `nu` and `nv`
                const float spanMinX = std::min(nu.x, nv.x);
                const float spanMaxX = std::max(nu.x + nu.width, nv.x + nv.width);
                float ceilingY = std::min(nu.y, nv.y);
                for (const auto& other : out.nodes) {
                    if (other.x + other.width > spanMinX && other.x < spanMaxX) {
                        ceilingY = std::min(ceilingY, other.y);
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
                // Arch gracefully around the right side of spanned rows
                const float spanMinY = std::min(nu.y, nv.y);
                const float spanMaxY = std::max(nu.y + nu.height, nv.y + nv.height);
                float rightWallX = std::max(nu.x + nu.width, nv.x + nv.width);
                for (const auto& other : out.nodes) {
                    if (other.y + other.height > spanMinY && other.y < spanMaxY) {
                        rightWallX = std::max(rightWallX, other.x + other.width);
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

        // Forward edge
        const float outOff = portOffset(fwdOutEdges[e.from], ei, horiz ? nu.height : nu.width, nu.shape);
        const float inOff = portOffset(fwdInEdges[e.to], ei, horiz ? nv.height : nv.width, nv.shape);
        FlowPointF p0{}, p1{};
        if (horiz) {
            p0 = {reversed ? nu.x : (nu.x + nu.width), nu.y + nu.height * 0.5f + outOff};
            p1 = {reversed ? (nv.x + nv.width) : nv.x, nv.y + nv.height * 0.5f + inOff};
        } else {
            p0 = {nu.x + nu.width * 0.5f + outOff, reversed ? nu.y : (nu.y + nu.height)};
            p1 = {nv.x + nv.width * 0.5f + inOff, reversed ? (nv.y + nv.height) : nv.y};
        }

        // Check if a long-span edge passes through an intermediate-layer node -> detour cleanly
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

    // 8. Compute total bounding box (nodes + subgraphs + routed edges + edge labels)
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

} // namespace moying
