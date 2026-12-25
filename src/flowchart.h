// ============================================================================
// @file    src/flowchart.h
// @module  layout.flowchart
// @layer   Layout
// @brief   Mermaid flowchart/graph AST types and Sugiyama layered layout API.
// @deps    STL only (<cstdint>, <functional>, <string>, <string_view>, <vector>)
// @exports FlowDirection, FlowNodeShape, FlowEdgeStyle, FlowNode, FlowEdge,
//          FlowSubgraph, FlowGraph, FlowSizeF, FlowPointF, FlowLayoutMetrics,
//          LaidOutFlowNode, FlowCubicSeg, LaidOutFlowEdge, LaidOutFlowSubgraph,
//          FlowLayout, isFlowchartFenceBlock, parseFlowchart, layoutFlowchart
// @index
//   [SECTION:FLOWCHART_GRAPH_TYPES] Parsed graph, node, edge, and subgraph AST
//   [SECTION:FLOWCHART_LAYOUT_TYPES] Sugiyama layout geometry and metrics
//   [SECTION:FLOWCHART_API] Detection, parsing, and layered layout entry points
// @invariants
//   - Source Mermaid code and FlowNode::id are UTF-8; display labels and
//     subgraph titles are UTF-16 std::wstring.
//   - All layout coordinates, sizes, and Bezier points use caller-chosen linear
//     units (DIP/px) matching measureNode and measureEdgeLabel.
//   - FlowNode::index equals its 0-based slot in FlowGraph::nodes and
//     FlowLayout::nodes; FlowEdge::from/to index into that array.
//   - subgraphId and FlowSubgraph::parentId use -1 as the "none" sentinel;
//     FlowLayout::subgraphs are ordered outermost-first for painter's-order draw.
//   - endTangent points into the target arrowhead; startTangent points into the
//     source arrowhead for bidirectional edges.
// ============================================================================

#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// ----------------------------------------------------------------------------
// [SECTION:FLOWCHART_GRAPH_TYPES] Parsed graph, node, edge, and subgraph AST
// ----------------------------------------------------------------------------

// Primary flow axis for layered layout (Mermaid TD aliases to TB).
enum class FlowDirection : unsigned char {
    TB = 0, // Top-to-bottom.
    BT,     // Bottom-to-top (mirrored vertically).
    LR,     // Left-to-right.
    RL,     // Right-to-left (mirrored horizontally).
};

// All 13 supported Mermaid flowchart node shapes.
enum class FlowNodeShape : unsigned char {
    Rect = 0,         // [label]
    Rounded,          // (label)
    Stadium,          // ([label])
    Subroutine,       // [[label]]
    Cylinder,         // [(label)]
    Circle,           // ((label))
    DoubleCircle,     // (((label)))
    Diamond,          // {label}
    Hexagon,          // {{label}}
    Parallelogram,    // [/label/]
    ParallelogramAlt, // [\label\]
    Trapezoid,        // [/label\]
    TrapezoidAlt,     // [\label/]
};

// Stroke style for flowchart edges.
enum class FlowEdgeStyle : unsigned char {
    Solid = 0, // -->, ---
    Dashed,    // -.->, -.-
    Thick,     // ==>, ===
};

// Parsed flowchart node. First explicit shape definition wins on re-reference.
struct FlowNode {
    uint32_t index = 0;           // 0-based index in FlowGraph::nodes.
    std::string id;               // UTF-8 Mermaid node identifier.
    std::wstring label;           // UTF-16 display text (defaults to id).
    FlowNodeShape shape = FlowNodeShape::Rect;
    bool hasExplicitDef = false;  // True once a shape/label syntax was seen.
    int sourceLine = -1;          // 0-based document line (-1 if unmapped).
    int subgraphId = -1;          // Innermost owning subgraph ID (-1 = top-level).
};

// Directed or undirected connection between two FlowGraph::nodes indices.
struct FlowEdge {
    uint32_t from = 0;
    uint32_t to = 0;
    std::wstring label;
    FlowEdgeStyle style = FlowEdgeStyle::Solid;
    bool arrowEnd = true;
    bool arrowStart = false;
    int sourceLine = -1;
};

// Nested Mermaid subgraph container.
struct FlowSubgraph {
    int id = 0;          // 0-based index in FlowGraph::subgraphs.
    int parentId = -1;   // Enclosing subgraph ID (-1 = outermost).
    std::string key;     // UTF-8 identifier/key before optional [title].
    std::wstring title;  // UTF-16 display title (falls back to L"Group").
    int sourceLine = -1;
};

// Complete parsed flowchart graph produced by parseFlowchart.
struct FlowGraph {
    FlowDirection direction = FlowDirection::TB;
    std::vector<FlowNode> nodes;
    std::vector<FlowEdge> edges;
    std::vector<FlowSubgraph> subgraphs;
    bool valid = false; // True when nodes is non-empty.
};

// ----------------------------------------------------------------------------
// [SECTION:FLOWCHART_LAYOUT_TYPES] Sugiyama layout geometry and metrics
// ----------------------------------------------------------------------------

// Width/height pair returned by measurement callbacks.
struct FlowSizeF {
    float width = 0.0f;
    float height = 0.0f;
};

// 2D point or unit tangent vector in layout space.
struct FlowPointF {
    float x = 0.0f;
    float y = 0.0f;
};

// Spacing and container padding parameters (same linear units as measureNode).
struct FlowLayoutMetrics {
    float rankGap = 64.0f;         // Minimum gap between adjacent layers along flow axis.
    float crossGap = 32.0f;        // Gap between sibling nodes within the same layer.
    float loopMargin = 34.0f;      // Clearance outside node bounds for back-edge/detour tracks.
    float loopTrackStep = 24.0f;   // Lane spacing between stacked back-edge/detour tracks.
    float subgraphPadX = 20.0f;    // Horizontal padding around subgraph contents.
    float subgraphPadY = 18.0f;    // Vertical padding above/below subgraph contents.
    float subgraphHeaderH = 26.0f; // Extra top band reserved for subgraph title bar.
};

// Positioned flowchart node output by layoutFlowchart.
struct LaidOutFlowNode {
    uint32_t index = 0;
    std::string id;
    std::wstring label;
    FlowNodeShape shape = FlowNodeShape::Rect;
    int sourceLine = -1;
    int subgraphId = -1;
    int layer = 0; // 0-based longest-path rank in the cycle-broken DAG.
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

// Single cubic Bezier curve segment continuing from the previous endpoint.
struct FlowCubicSeg {
    FlowPointF c1;
    FlowPointF c2;
    FlowPointF end;
};

// Routed edge path, arrowhead tangents, and optional centered label box.
struct LaidOutFlowEdge {
    uint32_t from = 0;
    uint32_t to = 0;
    std::wstring label;
    FlowEdgeStyle style = FlowEdgeStyle::Solid;
    bool arrowEnd = true;
    bool arrowStart = false;
    bool isBackEdge = false; // True for cycle-closing edges routed along exterior tracks.
    bool isSelfLoop = false; // True when from == to.
    FlowPointF start;
    std::vector<FlowCubicSeg> segments;
    FlowPointF endTangent;   // Unit vector pointing into target arrowhead.
    FlowPointF startTangent; // Unit vector pointing into source arrowhead.
    bool hasLabel = false;
    FlowPointF labelCenter;
    FlowSizeF labelSize;
};

// Positioned bounding box for a non-empty subgraph (emitted outermost-first).
struct LaidOutFlowSubgraph {
    int id = 0;
    int depth = 0; // Nesting depth (0 = outermost).
    std::wstring title;
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float headerH = 24.0f;
};

// Complete layered layout with tight bounds over nodes, subgraphs, curves, and labels.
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

// ----------------------------------------------------------------------------
// [SECTION:FLOWCHART_API] Detection, parsing, and layered layout entry points
// ----------------------------------------------------------------------------

// Returns true if lang is "flowchart", or "mermaid" whose first non-comment
// line starts with a "flowchart" or "graph" directive.
bool isFlowchartFenceBlock(std::string_view lang, std::string_view codeUtf8);

// Parses UTF-8 Mermaid flowchart/graph statements (directions, 13 node shapes,
// chained '&' groups, edge labels, nested subgraphs). Ignores styling directives.
FlowGraph parseFlowchart(std::string_view codeUtf8, std::string_view lang, int baseSourceLine = 0);

// Runs Sugiyama layered layout (cycle removal, longest-path layering, barycenter
// ordering, coordinate projection, subgraph boxing, Bezier edge routing).
// Returns an empty layout if !graph.valid; callbacks fall back to rough estimates.
FlowLayout layoutFlowchart(
    const FlowGraph& graph,
    const std::function<FlowSizeF(const FlowNode&)>& measureNode,
    const std::function<FlowSizeF(std::wstring_view)>& measureEdgeLabel = {},
    const FlowLayoutMetrics& metrics = {});

}
