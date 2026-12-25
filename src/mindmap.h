// ============================================================================
// @file    src/mindmap.h
// @module  layout.mindmap
// @layer   Layout
// @brief   Mindmap AST, fence scanner, and RightTree/Bidirectional layout API.
// @deps    STL only (<cstdint>, <functional>, <string>, <string_view>,
//          <unordered_set>, <vector>)
// @exports MindmapNodeShape, MindmapLayoutMode, MindmapNode, MindmapDoc,
//          MindmapSizeF, MindmapLayoutMetrics, LaidOutMindmapNode, MindmapEdge,
//          MindmapLayout, ScannedFenceBlock, isMindmapFenceLang,
//          isMindmapFenceBlock, scanFencedCodeBlocks, parseMindmap,
//          layoutMindmap
// @index
//   [SECTION:MINDMAP_DATA_TYPES] Mindmap AST and document types
//   [SECTION:MINDMAP_LAYOUT_TYPES] Layout geometry, metrics, and fence metadata
//   [SECTION:MINDMAP_API] Detection, parsing, and tree layout functions
// @invariants
//   - Source inputs are UTF-8; parsed node labels (text) are UTF-16 wstring.
//   - Layout coordinates and metrics share caller-chosen linear units (DIP/px)
//     returned by the measureNode callback.
//   - Node IDs are deterministic 1-based preorder integers; 0 is the "no parent"
//     sentinel on the root node.
//   - branchIndex is -1 on the root and 0..N-1 for top-level branches, inherited
//     by all descendants; side is 0 (root), +1 (right), or -1 (left).
//   - Parsing caps tree depth at 64 and synthesizes a root if multiple roots exist.
// ============================================================================

#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace moying {

// ----------------------------------------------------------------------------
// [SECTION:MINDMAP_DATA_TYPES] Mindmap AST and document types
// ----------------------------------------------------------------------------

// Node outline shape parsed from Mermaid mindmap delimiters (Auto = theme default).
enum class MindmapNodeShape : unsigned char {
    Auto = 0,
    Rounded,
    Rect,
    Circle,
    DoubleCircle,
    Hexagon,
    Cloud,
};

// Spatial growth direction for layoutMindmap.
enum class MindmapLayoutMode : unsigned char {
    RightTree = 0,     // All branches grow to the right; root can collapse.
    Bidirectional = 1, // Top-level branches split left/right balanced by height.
};

// Parsed tree node in a Mermaid or Markdown-outline mindmap.
struct MindmapNode {
    uint32_t id = 0; // Deterministic 1-based preorder ID (assigned at finalize).
    std::wstring text;
    MindmapNodeShape shape = MindmapNodeShape::Auto;
    int depth = 0;         // 0 for root, incrementing by 1 per level.
    int branchIndex = -1;  // -1 for root; 0-based top-level branch index otherwise.
    int sourceLine = -1;   // 0-based document line (-1 if unmapped).
    std::vector<MindmapNode> children;
};

// Parsed mindmap document produced by parseMindmap.
struct MindmapDoc {
    MindmapNode root;
    bool isMermaid = false;     // True when parsed with Mermaid mindmap grammar.
    bool syntheticRoot = false; // True when multiple roots were wrapped in "Mind Map".
    bool valid = false;         // True when totalNodes > 0.
    int totalNodes = 0;
};

// ----------------------------------------------------------------------------
// [SECTION:MINDMAP_LAYOUT_TYPES] Layout geometry, metrics, and fence metadata
// ----------------------------------------------------------------------------

// Width/height pair returned by the caller's node measurement callback.
struct MindmapSizeF {
    float width = 0.0f;
    float height = 0.0f;
};

// Spacing and collapse-toggle geometry parameters (same units as measureNode).
struct MindmapLayoutMetrics {
    float hGap = 44.0f;         // Horizontal gap between non-root parent and children.
    float vGap = 12.0f;         // Vertical gap between sibling subtrees.
    float rootHGap = 54.0f;     // Horizontal gap between root and depth-1 branches.
    float toggleRadius = 8.0f;  // Hit/draw radius of collapse/expand toggle badge.
    float toggleOffset = 10.0f; // Offset from node outer edge to toggle center.
};

// Positioned visible node output by layoutMindmap.
struct LaidOutMindmapNode {
    uint32_t id = 0;
    uint32_t parentId = 0; // 0 for root.
    int depth = 0;
    int branchIndex = -1;
    int side = 0;          // 0 = root, +1 = right, -1 = left.
    int sourceLine = -1;
    MindmapNodeShape shape = MindmapNodeShape::Auto;
    std::wstring text;
    float x = 0.0f;        // Top-left X in layout space.
    float y = 0.0f;        // Top-left Y in layout space.
    float width = 0.0f;
    float height = 0.0f;
    bool hasChildren = false;
    bool collapsed = false;
    int hiddenDescendantCount = 0; // Total hidden descendants when collapsed.
    bool hasToggle = false;        // False on root in Bidirectional mode.
    float toggleCx = 0.0f;
    float toggleCy = 0.0f;
    float toggleRadius = 0.0f;
};

// Cubic Bezier connector from parent anchor (x0, y0) to child anchor (x1, y1).
struct MindmapEdge {
    uint32_t parentId = 0;
    uint32_t childId = 0;
    int branchIndex = -1;
    int childDepth = 1;
    int side = 1; // +1 = right, -1 = left.
    float x0 = 0.0f, y0 = 0.0f;
    float cx1 = 0.0f, cy1 = 0.0f;
    float cx2 = 0.0f, cy2 = 0.0f;
    float x1 = 0.0f, y1 = 0.0f;
};

// Complete positioned mindmap with tight bounding box including toggle badges.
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

// Source-line location of a Markdown fenced code block found by scanFencedCodeBlocks.
struct ScannedFenceBlock {
    std::string normLang; // Lowercased normalized info-string language token.
    int openFenceLine = 0; // 0-based line index of the opening fence.
    int bodyStartLine = 0; // 0-based line index of the first body line.
};

// ----------------------------------------------------------------------------
// [SECTION:MINDMAP_API] Detection, parsing, and tree layout functions
// ----------------------------------------------------------------------------

// Returns true if lang normalizes to "mindmap" or "markmap".
bool isMindmapFenceLang(std::string_view lang);

// Returns true if the fenced block is a mindmap/markmap block or a mermaid
// block whose first non-comment line starts with the "mindmap" directive.
bool isMindmapFenceBlock(std::string_view lang, std::string_view codeUtf8);

// Scans UTF-8 Markdown for fenced code blocks (respecting CommonMark blockquotes
// and list containers) to recover 0-based source line offsets for diagrams.
std::vector<ScannedFenceBlock> scanFencedCodeBlocks(std::string_view markdownUtf8);

// Parses UTF-8 mindmap source (Mermaid indentation or Markdown headings/lists).
// baseSourceLine is added to relative line numbers to produce document lines.
MindmapDoc parseMindmap(std::string_view codeUtf8, std::string_view lang, int baseSourceLine = 0);

// Computes node positions, Bezier edges, and bounds for doc. Returns an empty
// layout if !doc.valid; measureNode defaults to 96x32 when null.
MindmapLayout layoutMindmap(
    const MindmapDoc& doc,
    MindmapLayoutMode mode,
    const std::unordered_set<uint32_t>& collapsedIds,
    const std::function<MindmapSizeF(const MindmapNode&)>& measureNode,
    const MindmapLayoutMetrics& metrics = {});

}
