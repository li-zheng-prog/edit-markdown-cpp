#pragma once
// Mermaid 流程图解析与二维分层自动布局引擎（支持 TB/BT/LR/RL 方向、回边绕行与嵌套子图）。
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// 流程图主延伸方向
enum class FlowDirection : unsigned char {
    TB = 0, // Top -> Bottom (TD / TB)
    BT,     // Bottom -> Top
    LR,     // Left -> Right
    RL,     // Right -> Left
};

// Mermaid 节点几何形状分类
enum class FlowNodeShape : unsigned char {
    Rect = 0,         // [text] or bare id
    Rounded,          // (text)
    Stadium,          // ([text])
    Subroutine,       // [[text]]
    Cylinder,         // [(text)]
    Circle,           // ((text))
    DoubleCircle,     // (((text)))
    Diamond,          // {text}
    Hexagon,          // {{text}}
    Parallelogram,    // [/text/]
    ParallelogramAlt, // [\text\]
    Trapezoid,        // [/text\]
    TrapezoidAlt,     // [\text/]
};

// 连线线型（实线 / 虚线 / 加粗）
enum class FlowEdgeStyle : unsigned char {
    Solid = 0, // -->, ---
    Dashed,    // -.->, -.-
    Thick,     // ==>, ===
};

// 解析后的流程图节点、有向边、子图及整图 AST
struct FlowNode {
    uint32_t index = 0;
    std::string id;
    std::wstring label;
    FlowNodeShape shape = FlowNodeShape::Rect;
    bool hasExplicitDef = false;
    int sourceLine = -1;
    int subgraphId = -1;
};

struct FlowEdge {
    uint32_t from = 0;
    uint32_t to = 0;
    std::wstring label;
    FlowEdgeStyle style = FlowEdgeStyle::Solid;
    bool arrowEnd = true;
    bool arrowStart = false;
    int sourceLine = -1;
};

struct FlowSubgraph {
    int id = 0;
    int parentId = -1;
    std::string key;
    std::wstring title;
    int sourceLine = -1;
};

struct FlowGraph {
    FlowDirection direction = FlowDirection::TB;
    std::vector<FlowNode> nodes;
    std::vector<FlowEdge> edges;
    std::vector<FlowSubgraph> subgraphs;
    bool valid = false;
};

struct FlowSizeF {
    float width = 0.0f;
    float height = 0.0f;
};

struct FlowPointF {
    float x = 0.0f;
    float y = 0.0f;
};

struct FlowLayoutMetrics {
    float rankGap = 64.0f;     // Gap between consecutive layers along main flow axis
    float crossGap = 32.0f;    // Gap between sibling nodes within the same layer
    float loopMargin = 34.0f;  // Detour margin for back-edges / loops
    float loopTrackStep = 24.0f;
    float subgraphPadX = 20.0f;
    float subgraphPadY = 18.0f;
    float subgraphHeaderH = 26.0f;
};

struct LaidOutFlowNode {
    uint32_t index = 0;
    std::string id;
    std::wstring label;
    FlowNodeShape shape = FlowNodeShape::Rect;
    int sourceLine = -1;
    int subgraphId = -1;
    int layer = 0;
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

struct FlowCubicSeg {
    FlowPointF c1;
    FlowPointF c2;
    FlowPointF end;
};

struct LaidOutFlowEdge {
    uint32_t from = 0;
    uint32_t to = 0;
    std::wstring label;
    FlowEdgeStyle style = FlowEdgeStyle::Solid;
    bool arrowEnd = true;
    bool arrowStart = false;
    bool isBackEdge = false;
    bool isSelfLoop = false;
    FlowPointF start;
    std::vector<FlowCubicSeg> segments;
    FlowPointF endTangent;   // Unit tangent pointing into `to`
    FlowPointF startTangent; // Unit tangent pointing into `from` (for arrowStart)
    bool hasLabel = false;
    FlowPointF labelCenter;
    FlowSizeF labelSize;
};

struct LaidOutFlowSubgraph {
    int id = 0;
    int depth = 0;
    std::wstring title;
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float headerH = 24.0f;
};

struct FlowLayout {
    FlowDirection direction = FlowDirection::TB;
    std::vector<LaidOutFlowNode> nodes;
    std::vector<LaidOutFlowEdge> edges;
    std::vector<LaidOutFlowSubgraph> subgraphs;
    float minX = 0.0f;
    float minY = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;

    float width() const { return maxX > minX ? (maxX - minX) : 0.0f; }
    float height() const { return maxY > minY ? (maxY - minY) : 0.0f; }
};

// 判断围栏代码块是否为 Mermaid 流程图（flowchart / graph）
// Returns true if the fenced code block represents a Mermaid flowchart (`flowchart` / `graph`).
bool isFlowchartFenceBlock(std::string_view lang, std::string_view codeUtf8);

// 将 Mermaid flowchart/graph 源码解析为带行号映射的有向图 AST
// Parses Mermaid flowchart / graph syntax into a directed FlowGraph AST with exact source lines.
FlowGraph parseFlowchart(std::string_view codeUtf8, std::string_view lang, int baseSourceLine = 0);

// 计算无重叠的二维分层流程图布局（支持四方向、回边绕行、自环及嵌套子图）
// Computes clean non-overlapping layered 2D graph layout supporting LR/RL/TB/BT, loops, and subgraphs.
FlowLayout layoutFlowchart(
    const FlowGraph& graph,
    const std::function<FlowSizeF(const FlowNode&)>& measureNode,
    const std::function<FlowSizeF(std::wstring_view)>& measureEdgeLabel = {},
    const FlowLayoutMetrics& metrics = {});

} // namespace moying
