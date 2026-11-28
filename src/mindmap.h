#pragma once
// 思维导图解析与二维布局引擎：兼容 Markdown/Markmap 大纲与 Mermaid mindmap 双语法，支持向右树状/双向发散布局与节点折叠。
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace moying {

// 思维导图节点外观形状
enum class MindmapNodeShape : unsigned char {
    Auto = 0,     // Default hierarchy styling (root pill, level-1 tonal card, deeper clean node)
    Rounded,      // Mermaid (text)
    Rect,         // Mermaid [text]
    Circle,       // Mermaid ((text))
    DoubleCircle, // Mermaid (((text))) or ))text((
    Hexagon,      // Mermaid {{text}}
    Cloud,        // Mermaid )text(
};

// 思维导图布局模式（向右树状 / 左右双向发散）
enum class MindmapLayoutMode : unsigned char {
    RightTree = 0,     // Default: Markmap-style rightward expanding tree
    Bidirectional = 1, // XMind-style center root expanding both left and right
};

// 解析后的思维导图树节点（携带源码行号用于点击跳转）
struct MindmapNode {
    uint32_t id = 0;            // 1-based stable pre-order node ID
    std::wstring text;          // Clean display label (UTF-16, may contain '\n')
    std::string rawUtf8;        // Original trimmed UTF-8 label
    MindmapNodeShape shape = MindmapNodeShape::Auto;
    int depth = 0;              // 0 = root, 1 = primary branch, ...
    int branchIndex = -1;       // 0..K-1 inherited from depth-1 branch; -1 for root
    int sourceLine = -1;        // 0-based line index in the Markdown document
    std::vector<MindmapNode> children;
};

struct MindmapDoc {
    MindmapNode root;
    bool isMermaid = false;
    bool syntheticRoot = false;
    bool valid = false;
    int totalNodes = 0;
};

struct MindmapSizeF {
    float width = 0.0f;
    float height = 0.0f;
};

struct MindmapLayoutMetrics {
    float hGap = 44.0f;         // Horizontal gap between parent and child columns
    float vGap = 12.0f;         // Vertical gap between sibling subtrees
    float rootHGap = 54.0f;     // Horizontal gap from root to primary branches
    float toggleRadius = 8.0f;  // Collapse/expand badge radius
    float toggleOffset = 10.0f; // Center offset from node outer edge
};

struct LaidOutMindmapNode {
    uint32_t id = 0;
    uint32_t parentId = 0;
    int depth = 0;
    int branchIndex = -1;
    int side = 0;               // 0 = root, +1 = right, -1 = left
    int sourceLine = -1;
    MindmapNodeShape shape = MindmapNodeShape::Auto;
    std::wstring text;
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    bool hasChildren = false;
    bool collapsed = false;
    int hiddenDescendantCount = 0;
    bool hasToggle = false;
    float toggleCx = 0.0f;
    float toggleCy = 0.0f;
    float toggleRadius = 0.0f;
};

struct MindmapEdge {
    uint32_t parentId = 0;
    uint32_t childId = 0;
    int branchIndex = -1;
    int childDepth = 1;
    int side = 1;
    float x0 = 0.0f, y0 = 0.0f;
    float cx1 = 0.0f, cy1 = 0.0f;
    float cx2 = 0.0f, cy2 = 0.0f;
    float x1 = 0.0f, y1 = 0.0f;
};

struct MindmapLayout {
    std::vector<LaidOutMindmapNode> nodes;
    std::vector<MindmapEdge> edges;
    float minX = 0.0f;
    float minY = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;

    float width() const { return maxX > minX ? (maxX - minX) : 0.0f; }
    float height() const { return maxY > minY ? (maxY - minY) : 0.0f; }
};

struct ScannedFenceBlock {
    std::string normLang;
    int openFenceLine = 0;  // 0-based line of ```lang
    int bodyStartLine = 0;  // 0-based first line inside fence body
};

// 判断围栏语言标识是否为显式思维导图语言（mindmap / markmap）
// Returns true for explicit mindmap fence languages ("mindmap", "markmap").
bool isMindmapFenceLang(std::string_view lang);

// 判断围栏代码块是否为思维导图（含以 mindmap 开头的 mermaid 代码块）
// Returns true if the fenced code block represents a mind map
// (```mindmap, ```markmap, or ```mermaid whose first content line is `mindmap`).
bool isMindmapFenceBlock(std::string_view lang, std::string_view codeUtf8);

// 扫描原始 UTF-8 Markdown 文档，提取所有围栏代码块的精确 0 基行号
// Scans original UTF-8 Markdown to locate exact 0-based line numbers of fenced code blocks.
std::vector<ScannedFenceBlock> scanFencedCodeBlocks(std::string_view markdownUtf8);

// 解析 Markdown/Markmap 大纲或 Mermaid mindmap 语法并记录各节点源码行号
// Parses either Markdown headings/indented lists (Markmap style) or Mermaid mindmap syntax.
// `baseSourceLine` is the 0-based line number of the first line inside the fenced block.
MindmapDoc parseMindmap(std::string_view codeUtf8, std::string_view lang, int baseSourceLine = 0);

// 计算向右树状或双向发散模式的无重叠二维思维导图布局（支持节点折叠态）
// Computes clean non-overlapping 2D layout for RightTree or Bidirectional modes,
// honoring collapsed nodes and caller-supplied node sizing.
MindmapLayout layoutMindmap(
    const MindmapDoc& doc,
    MindmapLayoutMode mode,
    const std::unordered_set<uint32_t>& collapsedIds,
    const std::function<MindmapSizeF(const MindmapNode&)>& measureNode,
    const MindmapLayoutMetrics& metrics = {});

} // namespace moying
