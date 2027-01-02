// ============================================================================
// @file    src/preview_view.cpp
// @module  render.preview_view
// @layer   Render
// @brief   Direct2D/DirectWrite Markdown preview renderer, interactive diagrams, and PDF exporter.
// @deps    preview_view.h, com_ptr.h, document.h, dx_loader.h, flowchart.h, markdown.h, math_ast.h,
//          math_render.h, mindmap.h, pixel_draw.h, syntax.h, md4c, Win32, Direct2D 1.1, DirectWrite,
//          D3D11/DXGI 1.2, WIC, PrintDocumentPackageTarget, STL
// @exports ParsedMarkdownDoc, parseMarkdownDocument, MarkdownPreview, exportMarkdownToPdf
// @index
//   [SECTION:COM_D2D_HELPERS] D2D geometry, color, and continuous-corner helpers
//   [SECTION:TEXT_ENCODING_AND_PREPROCESS] UTF-16/HTML entity decoding, Obsidian syntax, clipboard
//   [SECTION:DIB_BACKBUFFER] 32-bit BGRA DIB backbuffer with SSE2 opaque alpha fixup
//   [SECTION:DWRITE_INLINE_AND_RENDERER] Custom DirectWrite effects, inline objects, text renderer
//   [SECTION:MARKDOWN_AST_MODELS] Internal Markdown block/inline/table AST and parser state
//   [SECTION:MD4C_PARSER_AND_POSTPROCESS] md4c callbacks, inline HTML, callouts, blank spacers
//   [SECTION:LAYOUT_AND_VISUAL_MODELS] LaidOutTextBox, PreparedBlock, VisualItem, diagram states
//   [SECTION:IMPL_STATE_AND_D2D_RESOURCES] Impl state, D2D/DWrite/D3D11 factory & swapchain lifecycle
//   [SECTION:DWRITE_TEXT_LAYOUT_AND_EVICTION] Pooled TextFormat, layout builders, offscreen eviction
//   [SECTION:BLOCK_PREBUILD_PIPELINE] Width-independent block prebuild (rebuildBlocks)
//   [SECTION:MINDMAP_LAYOUT_AND_INTERACTION] Mindmap sizing, layout/geometry cache, pan/zoom/hit-test
//   [SECTION:FLOWCHART_LAYOUT_AND_INTERACTION] Flowchart sizing, layout/geometry cache, pan/zoom/hit-test
//   [SECTION:WIDTH_REFLOW_LAYOUT] Width-dependent visual reflow (reflowForWidth) and table solver
//   [SECTION:SCROLL_AND_SMOOTH_ANIMATION] Scrollbar sync and QPC exponential-decay smooth scrolling
//   [SECTION:HIT_TEST_AND_SELECTION] Copy-button/text hit-testing, selection overlays, clipboard export
//   [SECTION:SPAN_AND_MINDMAP_PAINTING] Wrapped span backdrops, dot-grid brush, mindmap card painting
//   [SECTION:FLOWCHART_CARD_PAINTING] Flowchart card painting (subgraphs, edges, shapes)
//   [SECTION:VISUAL_RENDER_AND_BACKBUFFER_PAINT] Tile cache, hardware Present1, device recovery, paintToDc
//   [SECTION:WIN32_WNDPROC_AND_INPUT] Win32 message loop, input handling, content apply, wndProc
//   [SECTION:PUBLIC_PREVIEW_API] ParsedMarkdownDoc and MarkdownPreview public facade methods
//   [SECTION:PDF_PRINT_INFRASTRUCTURE] Print package status sink, scoped DLL loader, atomic rename
//   [SECTION:PDF_PAGINATION_AND_VECTOR_EXPORT] Multi-pass PDF pagination and D2D PrintControl export
//   [SECTION:PDF_RASTER_FALLBACK_AND_ENTRY] WIC JPEG encoder, 192-DPI PDF 1.4 writer, export entry
// @invariants
//   - Both hardware ID2D1DeviceContext (with DXGI Flip-Model SwapChain + 512px GPU tile cache) and
//     software ID2D1DCRenderTarget run at 96x96 DPI so 1 D2D unit equals 1 physical pixel;
//     all layout coordinates are pre-scaled by (currentDpi() / 96.0f).
//   - Two-stage layout pipeline: rebuildBlocks() builds width-independent TextLayouts/diagrams
//     and releases parsed.blocks; reflowForWidth() positions VisualItems without re-parsing.
//   - Documents with >250 blocks lazily evict offscreen IDWriteTextLayout instances outside
//     [-6*vh, +8*vh] after 1500 ms of scroll idle and rebuild them with cached code tokens.
//   - Inline objects (code pills, inline math) occupy U+FFFC slots in displayText and expand
//     back to source text on clipboard copy via LaidOutTextBox::inlineReplacements.
//   - PDF export tries vector ID2D1PrintControl (Microsoft Print to PDF) first, then falls back
//     to a zero-dependency 192-DPI WIC JPEG PDF 1.4 writer, committing atomically via .pdf.tmp.
// ============================================================================

#include "preview_view.h"
#include "com_ptr.h"
#include "document.h"
#include "dx_loader.h"
#include "flowchart.h"
#include "markdown.h"
#include "math_ast.h"
#include "math_render.h"
#include "mindmap.h"
#include "incremental_reflow.h"
#include "pixel_draw.h"
#include "preview_link.h"
#include "scroll_sync.h"
#include "syntax.h"
#include "vsync_clock.h"
#include "md4c.h"
extern "C" {
#include "entity.h"
}

#include <d2d1_1.h>
#include <d3d11.h>
#include <documenttarget.h>
#include <dwrite_3.h>
#include <dxgi1_2.h>
#include <objbase.h>
#include <ocidl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <wincodec.h>
#include <windowsx.h>
#include <winspool.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define MOYING_HAS_SSE2 1
#else
#define MOYING_HAS_SSE2 0
#endif
#include <limits>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:COM_D2D_HELPERS] D2D geometry, color, and continuous-corner helpers
// ----------------------------------------------------------------------------

constexpr wchar_t kPreviewClass[] = L"MoyingD2DPreview";
// Object Replacement Character placeholder in IDWriteTextLayout for inline pills and math boxes.
constexpr wchar_t kInlineObjectChar = L'\uFFFC';

D2D1_COLOR_F toD2dColor(COLORREF c, float alpha = 1.0f) {
    return D2D1_COLOR_F{
        GetRValue(c) / 255.0f,
        GetGValue(c) / 255.0f,
        GetBValue(c) / 255.0f,
        alpha,
    };
}

D2D1_RECT_F makeRectF(float l, float t, float r, float b) {
    return D2D1_RECT_F{l, t, r, b};
}

D2D1_ROUNDED_RECT makeRoundedRect(float l, float t, float r, float b, float rad) {
    return D2D1_ROUNDED_RECT{D2D1_RECT_F{l, t, r, b}, rad, rad};
}

D2D1_POINT_2F makePointF(float x, float y) {
    return D2D1_POINT_2F{x, y};
}

// Builds an Apple-style continuous-curvature rounded rectangle path geometry.
ComPtr<ID2D1PathGeometry> buildContinuousRectGeometry(
    ID2D1Factory* factory, float l, float t, float r, float b, float radius,
    bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    apple::emitContinuousRoundRect(
        l, t, r - l, b - t, radius,
        roundTL, roundTR, roundBR, roundBL,
        [&](apple::Point2F p) { sink->BeginFigure(makePointF(p.x, p.y), D2D1_FIGURE_BEGIN_FILLED); },
        [&](apple::Point2F p) { sink->AddLine(makePointF(p.x, p.y)); },
        [&](apple::Point2F c1, apple::Point2F c2, apple::Point2F end) {
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                makePointF(c1.x, c1.y), makePointF(c2.x, c2.y), makePointF(end.x, end.y)});
        },
        [&]() { sink->EndFigure(D2D1_FIGURE_END_CLOSED); });
    if (FAILED(sink->Close())) return {};
    return geom;
}

// Fallback: uses standard circular FillRoundedRectangle if path geometry creation fails.
void fillContinuousRect(
    ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1Brush* brush,
    float l, float t, float r, float b, float radius,
    bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
    if (!rt || !brush || r <= l || b <= t) return;
    if (auto geom = buildContinuousRectGeometry(factory, l, t, r, b, radius, roundTL, roundTR, roundBR, roundBL)) {
        rt->FillGeometry(geom.get(), brush);
    } else {
        const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, radius);
        rt->FillRoundedRectangle(&rr, brush);
    }
}

// Fallback: uses standard circular DrawRoundedRectangle if path geometry creation fails.
void drawContinuousRect(
    ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1Brush* brush,
    float l, float t, float r, float b, float radius, float strokeWidth,
    bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
    if (!rt || !brush || r <= l || b <= t || strokeWidth <= 0.0f) return;
    if (auto geom = buildContinuousRectGeometry(factory, l, t, r, b, radius, roundTL, roundTR, roundBR, roundBL)) {
        rt->DrawGeometry(geom.get(), brush, strokeWidth);
    } else {
        const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, radius);
        rt->DrawRoundedRectangle(&rr, brush, strokeWidth);
    }
}

D2D1_MATRIX_3X2_F identityMatrix() {
    D2D1_MATRIX_3X2_F m{};
    m._11 = 1.0f;
    m._22 = 1.0f;
    return m;
}

bool ptInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

// ----------------------------------------------------------------------------
// [SECTION:TEXT_ENCODING_AND_PREPROCESS] UTF-16/HTML entity decoding, Obsidian syntax, clipboard
// ----------------------------------------------------------------------------

// Appends a Unicode scalar value to a UTF-16 string, mapping invalid/surrogate values to U+FFFD.
void appendCodepointUtf16(std::wstring& out, unsigned cp) {
    if ((cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff || cp == 0) cp = 0xfffd;
    if (cp > 0xffff) {
        const unsigned pair = cp - 0x10000;
        out.push_back(static_cast<wchar_t>(0xd800 + (pair >> 10)));
        out.push_back(static_cast<wchar_t>(0xdc00 + (pair & 0x3ff)));
    } else {
        out.push_back(static_cast<wchar_t>(cp));
    }
}

// Strict RFC-3629 UTF-8 to UTF-16 decoder replacing overlong, truncated, and surrogate bytes with U+FFFD.
std::wstring utf8ToWideStrict(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80u) {
            out.push_back(static_cast<wchar_t>(b0));
            ++i;
            continue;
        }
        uint32_t cp = 0xFFFDu;
        size_t adv = 1;
        if ((b0 & 0xE0u) == 0xC0u && i + 1 < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            if ((b1 & 0xC0u) == 0x80u) {
                const uint32_t c = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
                if (c >= 0x80u) { cp = c; adv = 2; }
            }
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                const uint32_t c = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
                if (c >= 0x800u && !(c >= 0xD800u && c <= 0xDFFFu)) { cp = c; adv = 3; }
            }
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                const uint32_t c = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                                   ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
                if (c >= 0x10000u && c <= 0x10FFFFu) { cp = c; adv = 4; }
            }
        }
        appendCodepointUtf16(out, cp);
        i += adv;
    }
    return out;
}

std::wstring decodeEntity(std::string_view t) {
    std::wstring out;
    if (t.size() > 3 && t[1] == '#') {
        const bool hex = t[2] == 'x' || t[2] == 'X';
        unsigned cp = 0;
        const char* end = t.data() + t.size() - 1;
        const auto res = std::from_chars(t.data() + (hex ? 3 : 2), end, cp, hex ? 16 : 10);
        if (res.ec == std::errc{} && res.ptr == end) {
            appendCodepointUtf16(out, cp);
        } else {
            appendCodepointUtf16(out, 0xfffd);
        }
        return out;
    }
    if (const auto* item = entity_lookup(t.data(), t.size())) {
        appendCodepointUtf16(out, item->codepoints[0]);
        if (item->codepoints[1]) appendCodepointUtf16(out, item->codepoints[1]);
        return out;
    }
    return utf8ToWideStrict(t);
}

std::wstring decodeMdAttributeWide(const MD_ATTRIBUTE& attr) {
    if (!attr.text || attr.size == 0) return {};
    if (!attr.substr_offsets || !attr.substr_types) {
        return utf8ToWideStrict(std::string_view(attr.text, attr.size));
    }
    std::wstring out;
    out.reserve(attr.size);
    for (MD_SIZE i = 0; attr.substr_offsets[i] < attr.size; ++i) {
        const MD_SIZE off = attr.substr_offsets[i];
        const MD_SIZE next = std::min<MD_SIZE>(attr.substr_offsets[i + 1], attr.size);
        if (next <= off) continue;
        const std::string_view seg(attr.text + off, next - off);
        switch (attr.substr_types[i]) {
        case MD_TEXT_ENTITY:
            out += decodeEntity(seg);
            break;
        case MD_TEXT_NULLCHAR:
            appendCodepointUtf16(out, 0xFFFDu);
            break;
        default:
            out += utf8ToWideStrict(seg);
            break;
        }
    }
    return out;
}

std::string wideToUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string decodeMdAttributeUtf8(const MD_ATTRIBUTE& attr) {
    return wideToUtf8(decodeMdAttributeWide(attr));
}

// PUA sentinels emitted by preprocessObsidianSyntax to carry ==highlight== spans through md4c.
inline constexpr wchar_t kHighlightSentinelStart = L'\uE011';
inline constexpr wchar_t kHighlightSentinelEnd = L'\uE012';
inline constexpr std::string_view kHighlightSentinelStartUtf8 = "\xEE\x80\x91";
inline constexpr std::string_view kHighlightSentinelEndUtf8 = "\xEE\x80\x92";

// Pre-scans Markdown to strip Obsidian %%comments%% and tag ==highlights== with PUA sentinels,
// while leaving fenced/indented code blocks, inline backtick spans, and math sentinels untouched.
std::string preprocessObsidianSyntax(std::string_view md) {
    std::string out;
    out.reserve(md.size());

    struct OpenList {
        int quoteDepth = 0;
        size_t markerIndent = 0;
        size_t contentCol = 0;
        char markerKind = 0;
    };
    std::vector<OpenList> listStack;

    auto detectListMarker = [](std::string_view body, size_t& markerW, size_t& markerB, char& markerKind) -> bool {
        if (body.empty()) return false;
        if ((body[0] == '-' || body[0] == '*' || body[0] == '+') &&
            (body.size() == 1 || body[1] == ' ' || body[1] == '\t')) {
            markerKind = body[0];
            if (body.size() == 1) {
                markerW = 2;
                markerB = 1;
            } else {
                markerW = (body[1] == '\t') ? 4 : 2;
                markerB = 2;
            }
            return true;
        }
        size_t digits = 0;
        while (digits < body.size() && digits < 9 && body[digits] >= '0' && body[digits] <= '9') ++digits;
        if (digits > 0 && digits < body.size() && (body[digits] == '.' || body[digits] == ')') &&
            (digits + 1 == body.size() || body[digits + 1] == ' ' || body[digits + 1] == '\t')) {
            markerKind = body[digits];
            if (digits + 1 == body.size()) {
                markerW = digits + 2;
                markerB = digits + 1;
            } else {
                markerW = digits + 1 + ((body[digits + 1] == '\t') ? 3 : 1);
                markerB = digits + 2;
            }
            return true;
        }
        return false;
    };

    auto matchFenceOpen = [](std::string_view s, size_t& outWidth, char& outChar) -> bool {
        size_t idx = 0;
        while (idx < s.size() && s[idx] == ' ') ++idx;
        if (idx + 2 >= s.size()) return false;
        const char fc = s[idx];
        if (fc != '`' && fc != '~') return false;
        size_t k = idx;
        while (k < s.size() && s[k] == fc) ++k;
        const size_t fw = k - idx;
        if (fw < 3) return false;
        if (fc == '`' && s.find('`', k) != std::string_view::npos) return false;
        outWidth = fw;
        outChar = fc;
        return true;
    };

    size_t fenceWidth = 0;
    char fenceChar = 0;
    int fenceQuoteDepth = 0;
    size_t fenceBaseIndent = 0;
    bool prevBlankOrIndented = true;

    for (size_t pos = 0; pos < md.size();) {
        const size_t nl = md.find('\n', pos);
        const size_t lineEnd = (nl == std::string_view::npos) ? md.size() : nl;
        const size_t nextPos = (nl == std::string_view::npos) ? md.size() : (nl + 1);
        const std::string_view line = md.substr(pos, lineEnd - pos);

        size_t qPos = 0;
        int quoteDepth = 0;
        while (qPos < line.size()) {
            size_t sp = qPos;
            while (sp < line.size() && line[sp] == ' ' && sp - qPos < 3) ++sp;
            if (sp < line.size() && line[sp] == '>') {
                ++quoteDepth;
                qPos = sp + 1;
                if (qPos < line.size() && line[qPos] == ' ') ++qPos;
            } else {
                break;
            }
        }
        size_t fIdx = qPos;
        size_t indentCols = 0;
        const size_t lineBodyEnd = (line.size() > fIdx && line.back() == '\r') ? (line.size() - 1) : line.size();
        while (fIdx < lineBodyEnd && (line[fIdx] == ' ' || line[fIdx] == '\t')) {
            indentCols += (line[fIdx] == '\t') ? (4 - (indentCols % 4)) : 1;
            ++fIdx;
        }
        const bool isBlank = (fIdx >= lineBodyEnd);

        if (fenceWidth > 0) {
            if (quoteDepth < fenceQuoteDepth ||
                (fenceBaseIndent > 0 && !isBlank && quoteDepth == fenceQuoteDepth && indentCols < fenceBaseIndent)) {
                fenceWidth = 0;
            } else {
                out.append(md.substr(pos, nextPos - pos));
                if (!isBlank && quoteDepth == fenceQuoteDepth &&
                    indentCols >= fenceBaseIndent && indentCols <= fenceBaseIndent + 3 &&
                    line[fIdx] == fenceChar) {
                    size_t k = fIdx;
                    while (k < lineBodyEnd && line[k] == fenceChar) ++k;
                    if (k - fIdx >= fenceWidth) {
                        bool tailWs = true;
                        for (size_t t = k; t < lineBodyEnd; ++t) {
                            if (line[t] != ' ' && line[t] != '\t') { tailWs = false; break; }
                        }
                        if (tailWs) fenceWidth = 0;
                    }
                }
                prevBlankOrIndented = false;
                pos = nextPos;
                continue;
            }
        }

        while (!listStack.empty() && listStack.back().quoteDepth > quoteDepth) {
            listStack.pop_back();
        }
        if (isBlank) {
            out.append(md.substr(pos, nextPos - pos));
            prevBlankOrIndented = true;
            pos = nextPos;
            continue;
        }

        const std::string_view body = line.substr(fIdx, lineBodyEnd - fIdx);
        size_t markerW = 0;
        size_t markerB = 0;
        char markerKind = 0;
        const bool isList = detectListMarker(body, markerW, markerB, markerKind);
        while (!listStack.empty() && listStack.back().quoteDepth == quoteDepth &&
               indentCols < listStack.back().contentCol) {
            if (isList && indentCols >= listStack.back().markerIndent && markerKind == listStack.back().markerKind) {
                listStack.pop_back();
                break;
            }
            if (prevBlankOrIndented) {
                listStack.pop_back();
            } else {
                break;
            }
        }

        size_t baseIndent = (!listStack.empty() && listStack.back().quoteDepth == quoteDepth)
            ? listStack.back().contentCol
            : 0;

        if (indentCols >= baseIndent + 4 && prevBlankOrIndented) {
            out.append(md.substr(pos, nextPos - pos));
            prevBlankOrIndented = true;
            pos = nextPos;
            continue;
        }

        if (isList && indentCols <= baseIndent + 3) {
            listStack.push_back({quoteDepth, indentCols, indentCols + markerW, markerKind});
            baseIndent = listStack.back().contentCol;
            if (markerB < body.size() && matchFenceOpen(body.substr(markerB), fenceWidth, fenceChar)) {
                fenceQuoteDepth = quoteDepth;
                fenceBaseIndent = baseIndent;
                out.append(md.substr(pos, nextPos - pos));
                prevBlankOrIndented = false;
                pos = nextPos;
                continue;
            }
        } else if (indentCols <= baseIndent + 3 && matchFenceOpen(body, fenceWidth, fenceChar)) {
            fenceQuoteDepth = quoteDepth;
            fenceBaseIndent = baseIndent;
            out.append(md.substr(pos, nextPos - pos));
            prevBlankOrIndented = false;
            pos = nextPos;
            continue;
        }

        prevBlankOrIndented = false;

        std::string processed;
        processed.reserve(line.size());
        uint64_t unclosedTickMask = 0;
        std::unordered_set<size_t> unclosedLargeTicks;
        bool noClosingHighlight = false;
        auto isUnclosedTick = [&](size_t ticks) -> bool {
            return (ticks < 64) ? ((unclosedTickMask & (1ULL << ticks)) != 0)
                                : (unclosedLargeTicks.find(ticks) != unclosedLargeTicks.end());
        };
        auto markUnclosedTick = [&](size_t ticks) {
            if (ticks < 64) {
                unclosedTickMask |= (1ULL << ticks);
            } else {
                unclosedLargeTicks.insert(ticks);
            }
        };
        auto findClosingTicks = [&](size_t start, size_t ticks) -> size_t {
            if (isUnclosedTick(ticks)) return std::string_view::npos;
            size_t j = start;
            while (j < line.size()) {
                if (line[j] == '`') {
                    size_t ct = 0;
                    while (j + ct < line.size() && line[j + ct] == '`') ++ct;
                    if (ct == ticks) return j + ct;
                    j += ct;
                    continue;
                }
                ++j;
            }
            markUnclosedTick(ticks);
            return std::string_view::npos;
        };

        size_t i = 0;
        while (i < line.size()) {
            if (i + 3 <= line.size() && line.compare(i, 3, "\xEE\x80\x81") == 0) {
                const size_t endSent = line.find("\xEE\x80\x82", i + 3);
                if (endSent != std::string_view::npos) {
                    processed.append(line.substr(i, endSent + 3 - i));
                    i = endSent + 3;
                    continue;
                }
            }
            if (line[i] == '\\' && i + 1 < line.size()) {
                processed.append(line.substr(i, 2));
                i += 2;
                continue;
            }
            if (line[i] == '`') {
                size_t ticks = 0;
                while (i + ticks < line.size() && line[i + ticks] == '`') ++ticks;
                const size_t closeAt = findClosingTicks(i + ticks, ticks);
                if (closeAt != std::string_view::npos) {
                    processed.append(line.substr(i, closeAt - i));
                    i = closeAt;
                } else {
                    processed.append(line.substr(i, ticks));
                    i += ticks;
                }
                continue;
            }
            if (i + 1 < line.size() && line[i] == '%' && line[i + 1] == '%') {
                const size_t closeC = line.find("%%", i + 2);
                if (closeC != std::string_view::npos) {
                    i = closeC + 2;
                    continue;
                }
            }
            if (!noClosingHighlight && i + 1 < line.size() && line[i] == '=' && line[i + 1] == '=') {
                size_t runEq = 0;
                while (i + runEq < line.size() && line[i + runEq] == '=') ++runEq;
                if (runEq == 2 && i + 2 < line.size() && line[i + 2] != ' ' && line[i + 2] != '\t') {
                    size_t j = i + 2;
                    size_t closeAt = std::string_view::npos;
                    while (j < line.size()) {
                        if (j + 3 <= line.size() && line.compare(j, 3, "\xEE\x80\x81") == 0) {
                            const size_t es = line.find("\xEE\x80\x82", j + 3);
                            if (es != std::string_view::npos) { j = es + 3; continue; }
                        }
                        if (line[j] == '\\' && j + 1 < line.size()) { j += 2; continue; }
                        if (line[j] == '`') {
                            size_t ct = 0;
                            while (j + ct < line.size() && line[j + ct] == '`') ++ct;
                            const size_t tickEnd = findClosingTicks(j + ct, ct);
                            j = (tickEnd != std::string_view::npos) ? tickEnd : (j + ct);
                            continue;
                        }
                        if (line[j] == '=' && j + 1 < line.size() && line[j + 1] == '=') {
                            size_t cr = 0;
                            while (j + cr < line.size() && line[j + cr] == '=') ++cr;
                            if (cr == 2 && j > i + 2 && line[j - 1] != ' ' && line[j - 1] != '\t') {
                                closeAt = j;
                                break;
                            }
                            j += cr;
                            continue;
                        }
                        ++j;
                    }
                    if (closeAt != std::string_view::npos) {
                        processed.append(kHighlightSentinelStartUtf8);
                        processed.append(line.substr(i + 2, closeAt - (i + 2)));
                        processed.append(kHighlightSentinelEndUtf8);
                        i = closeAt + 2;
                        continue;
                    }
                    noClosingHighlight = true;
                }
                processed.append(line.substr(i, runEq));
                i += runEq;
                continue;
            }
            processed.push_back(line[i]);
            ++i;
        }
        out.append(processed);
        if (nl != std::string_view::npos) out.push_back('\n');
        pos = nextPos;
    }
    return out;
}

bool isHtmlBreakTag(std::string_view html) {
    size_t s = 0, e = html.size();
    while (s < e && (html[s] == ' ' || html[s] == '\t')) ++s;
    while (e > s && (html[e - 1] == ' ' || html[e - 1] == '\t')) --e;
    if (e - s < 4 || html[s] != '<' || html[e - 1] != '>') return false;
    ++s;
    --e;
    while (s < e && (html[s] == ' ' || html[s] == '\t')) ++s;
    if (e - s < 2) return false;
    char c0 = html[s];
    char c1 = html[s + 1];
    if (c0 >= 'A' && c0 <= 'Z') c0 = static_cast<char>(c0 - 'A' + 'a');
    if (c1 >= 'A' && c1 <= 'Z') c1 = static_cast<char>(c1 - 'A' + 'a');
    if (c0 != 'b' || c1 != 'r') return false;
    s += 2;
    while (s < e && (html[s] == ' ' || html[s] == '\t')) ++s;
    if (s < e && html[s] == '/') ++s;
    while (s < e && (html[s] == ' ' || html[s] == '\t')) ++s;
    return s == e;
}

// Win32: transfers HGLOBAL ownership to the clipboard on SetClipboardData success; frees mem on failure.
void copyTextToClipboard(HWND hwnd, const std::wstring& text) {
    if (!hwnd || text.empty()) return;
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        if (void* dst = GlobalLock(mem)) {
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) {
                GlobalFree(mem);
            }
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

// ----------------------------------------------------------------------------
// [SECTION:DIB_BACKBUFFER] 32-bit BGRA DIB backbuffer with SSE2 opaque alpha fixup
// ----------------------------------------------------------------------------

// Top-down 32-bit BGRA DIB section used as the software D2D DC render target backing store.
// Perf: allocates in 64-px buckets and shrinks only below 2/3 capacity to avoid resize churn.
class DibBackbuffer {
public:
    DibBackbuffer() = default;
    ~DibBackbuffer() { reset(); }
    DibBackbuffer(const DibBackbuffer&) = delete;
    DibBackbuffer& operator=(const DibBackbuffer&) = delete;

    HDC ensure(HDC targetDc, int width, int height) {
        const int reqW = std::max(1, width);
        const int reqH = std::max(1, height);
        if (!memDc_ || !bitmap_ || reqW > capW_ || reqH > capH_ ||
            (capW_ > 512 && reqW * 3 < capW_ * 2) || (capH_ > 512 && reqH * 3 < capH_ * 2)) {
            reset();
            memDc_ = CreateCompatibleDC(targetDc);
            if (!memDc_) return nullptr;
            const int allocW = ((reqW + 63) / 64) * 64;
            const int allocH = ((reqH + 63) / 64) * 64;
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = allocW;
            bmi.bmiHeader.biHeight = -allocH;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            bitmap_ = CreateDIBSection(memDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (!bitmap_ || !bits) {
                if (bitmap_) { DeleteObject(bitmap_); bitmap_ = nullptr; }
                DeleteDC(memDc_);
                memDc_ = nullptr;
                return nullptr;
            }
            oldBitmap_ = static_cast<HBITMAP>(SelectObject(memDc_, bitmap_));
            bits_ = bits;
            capW_ = allocW;
            capH_ = allocH;
        }
        return memDc_;
    }

    // Win32: D2D1_ALPHA_MODE_IGNORE leaves alpha bytes undefined; force 0xFF for DWM/layered blits.
    void makeOpaque(int width, int height) {
        if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
        const int w = std::min(width, capW_);
        const int h = std::min(height, capH_);
        if (w <= 0 || h <= 0) return;
        GdiFlush();
        auto* pixels = static_cast<uint32_t*>(bits_);
#if MOYING_HAS_SSE2
        const __m128i alphaOr = _mm_set1_epi32(static_cast<int>(0xFF000000u));
#endif
        for (int y = 0; y < h; ++y) {
            uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
            int x = 0;
#if MOYING_HAS_SSE2
            for (; x + 4 <= w; x += 4) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(row + x), _mm_or_si128(v, alphaOr));
            }
#endif
            for (; x < w; ++x) {
                row[x] |= 0xFF000000u;
            }
        }
    }

    void fillSolidOpaque(int width, int height, COLORREF color) {
        if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
        const int w = std::min(width, capW_);
        const int h = std::min(height, capH_);
        if (w <= 0 || h <= 0) return;
        GdiFlush();
        const uint32_t px = 0xFF000000u |
            (static_cast<uint32_t>(GetRValue(color)) << 16) |
            (static_cast<uint32_t>(GetGValue(color)) << 8) |
            static_cast<uint32_t>(GetBValue(color));
        auto* pixels = static_cast<uint32_t*>(bits_);
#if MOYING_HAS_SSE2
        const __m128i v = _mm_set1_epi32(static_cast<int>(px));
#endif
        for (int y = 0; y < h; ++y) {
            uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
            int x = 0;
#if MOYING_HAS_SSE2
            for (; x + 4 <= w; x += 4) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(row + x), v);
            }
#endif
            for (; x < w; ++x) {
                row[x] = px;
            }
        }
    }

    void reset() {
        if (memDc_) {
            if (oldBitmap_) {
                SelectObject(memDc_, oldBitmap_);
                oldBitmap_ = nullptr;
            }
            DeleteDC(memDc_);
            memDc_ = nullptr;
        }
        if (bitmap_) {
            DeleteObject(bitmap_);
            bitmap_ = nullptr;
        }
        bits_ = nullptr;
        capW_ = 0;
        capH_ = 0;
    }

    void* bits() const { return bits_; }
    int strideBytes() const { return capW_ * 4; }
    HDC dc() const { return memDc_; }
    int capW() const { return capW_; }
    int capH() const { return capH_; }

private:
    HDC memDc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HBITMAP oldBitmap_ = nullptr;
    void* bits_ = nullptr;
    int capW_ = 0;
    int capH_ = 0;
};

// ----------------------------------------------------------------------------
// [SECTION:DWRITE_INLINE_AND_RENDERER] Custom DirectWrite effects, inline objects, text renderer
// ----------------------------------------------------------------------------

static const GUID IID_MoyingColorEffect = {
    0x76f8278e, 0x3b2f, 0x49a1, {0x97, 0x8f, 0x48, 0xa6, 0xd6, 0x28, 0xb6, 0xd1}
};

static const GUID IID_MoyingCodePill = {
    0x4a5b32e1, 0x8c19, 0x4f36, {0x9b, 0x62, 0x0d, 0x9e, 0x8e, 0x5a, 0x71, 0xc3}
};

// Custom DirectWrite client drawing effect carrying optional foreground color and sup/sub Y-shift.
class ColorDrawingEffect final : public IUnknown {
public:
    explicit ColorDrawingEffect(D2D1_COLOR_F c, float yShift = 0.0f, bool explicitColor = true)
        : color(c), baselineShiftY(yShift), hasExplicitColor(explicitColor) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == IID_MoyingColorEffect) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) delete this;
        return n;
    }

    D2D1_COLOR_F color;
    float baselineShiftY = 0.0f;
    bool hasExplicitColor = true;

private:
    std::atomic<ULONG> refCount_{1};
};

struct DrawContext {
    ID2D1Factory* d2dFactory = nullptr;
    ID2D1RenderTarget* rt = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;
    D2D1_COLOR_F defaultColor{};
    float strokeScale = 1.0f;
};

// Inline code pill embedded at a U+FFFC slot; caches local-space squircle paths across scrolls.
class CodePillInlineObject final : public IDWriteInlineObject {
public:
    CodePillInlineObject(
        ComPtr<IDWriteTextLayout> innerLayout,
        float innerTextW,
        float pillHeight,
        float pillBaseline,
        float pillRadius,
        float padX,
        float marginX,
        float borderWidth,
        D2D1_COLOR_F bgColor,
        D2D1_COLOR_F borderColor,
        D2D1_COLOR_F fgColor)
        : innerLayout_(std::move(innerLayout)),
          innerTextW_(innerTextW),
          pillHeight_(pillHeight),
          pillBaseline_(pillBaseline),
          pillRadius_(pillRadius),
          padX_(padX),
          marginX_(marginX),
          borderWidth_(borderWidth),
          bgColor_(bgColor),
          borderColor_(borderColor),
          fgColor_(fgColor) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteInlineObject) || riid == IID_MoyingCodePill) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    void releaseCachedGeometries() {
        fillGeom_.reset();
        strokeGeom_.reset();
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE Draw(
        void* clientDrawingContext,
        IDWriteTextRenderer* renderer,
        FLOAT originX,
        FLOAT originY,
        BOOL,
        BOOL,
        IUnknown*) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush || !innerLayout_) return S_OK;

        const float pillLeft = std::round(originX + marginX_);
        const float pillW = std::round(innerTextW_ + padX_ * 2.0f);
        const float pillTop = std::round(originY);
        const float pillH = std::round(pillHeight_);

        if (!fillGeom_ && ctx->d2dFactory && pillW > 0.0f && pillH > 0.0f) {
            fillGeom_ = buildContinuousRectGeometry(ctx->d2dFactory, 0.0f, 0.0f, pillW, pillH, pillRadius_);
            const float half = borderWidth_ * 0.5f;
            strokeGeom_ = buildContinuousRectGeometry(ctx->d2dFactory,
                half, half, pillW - half, pillH - half, std::max(0.5f, pillRadius_ - half));
        }

        if (fillGeom_ && strokeGeom_) {
            D2D1_MATRIX_3X2_F savedMat{};
            ctx->rt->GetTransform(&savedMat);
            D2D1_MATRIX_3X2_F pillMat = savedMat;
            pillMat._31 += pillLeft * savedMat._11 + pillTop * savedMat._21;
            pillMat._32 += pillLeft * savedMat._12 + pillTop * savedMat._22;
            ctx->rt->SetTransform(pillMat);
            ctx->brush->SetColor(bgColor_);
            ctx->rt->FillGeometry(fillGeom_.get(), ctx->brush);
            ctx->brush->SetColor(borderColor_);
            ctx->rt->DrawGeometry(strokeGeom_.get(), ctx->brush, borderWidth_);
            ctx->rt->SetTransform(savedMat);
        } else {
            const float pillRight = pillLeft + pillW;
            const float pillBottom = pillTop + pillH;
            ctx->brush->SetColor(bgColor_);
            fillContinuousRect(ctx->d2dFactory, ctx->rt, ctx->brush, pillLeft, pillTop, pillRight, pillBottom, pillRadius_);

            const float half = borderWidth_ * 0.5f;
            ctx->brush->SetColor(borderColor_);
            drawContinuousRect(ctx->d2dFactory, ctx->rt, ctx->brush,
                pillLeft + half, pillTop + half, pillRight - half, pillBottom - half,
                std::max(0.5f, pillRadius_ - half), borderWidth_);
        }

        const D2D1_COLOR_F savedColor = ctx->defaultColor;
        ctx->defaultColor = fgColor_;
        innerLayout_->Draw(ctx, renderer, pillLeft + padX_, pillTop);
        ctx->defaultColor = savedColor;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override {
        if (!metrics) return E_POINTER;
        metrics->width = innerTextW_ + padX_ * 2.0f + marginX_ * 2.0f;
        metrics->height = pillHeight_;
        metrics->baseline = pillBaseline_;
        metrics->supportsSideways = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* overhangs) override {
        if (!overhangs) return E_POINTER;
        *overhangs = DWRITE_OVERHANG_METRICS{0.0f, 0.0f, 0.0f, 0.0f};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetBreakConditions(
        DWRITE_BREAK_CONDITION* before,
        DWRITE_BREAK_CONDITION* after) override {
        if (before) *before = DWRITE_BREAK_CONDITION_NEUTRAL;
        if (after) *after = DWRITE_BREAK_CONDITION_NEUTRAL;
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    ComPtr<IDWriteTextLayout> innerLayout_;
    ComPtr<ID2D1PathGeometry> fillGeom_;
    ComPtr<ID2D1PathGeometry> strokeGeom_;
    float innerTextW_ = 0.0f;
    float pillHeight_ = 22.0f;
    float pillBaseline_ = 16.5f;
    float pillRadius_ = 6.0f;
    float padX_ = 7.0f;
    float marginX_ = 2.5f;
    float borderWidth_ = 1.0f;
    D2D1_COLOR_F bgColor_{};
    D2D1_COLOR_F borderColor_{};
    D2D1_COLOR_F fgColor_{};
};

// Inline LaTeX formula embedded at a U+FFFC slot, aligned to MathBox::ascent baseline.
class MathInlineObject final : public IDWriteInlineObject {
public:
    MathInlineObject(
        std::shared_ptr<MathBox> box,
        float padX,
        D2D1_COLOR_F fgColor,
        bool strike = false,
        bool underline = false,
        float strikeOffset = 0.0f,
        float underlineOffset = 0.0f,
        float ruleThickness = 1.0f)
        : box_(std::move(box)),
          padX_(padX),
          fgColor_(fgColor),
          strike_(strike),
          underline_(underline),
          strikeOffset_(strikeOffset),
          underlineOffset_(underlineOffset),
          ruleThickness_(ruleThickness) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteInlineObject)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE Draw(
        void* clientDrawingContext,
        IDWriteTextRenderer*,
        FLOAT originX,
        FLOAT originY,
        BOOL,
        BOOL,
        IUnknown*) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush || !box_) return S_OK;
        const float baseY = originY + box_->ascent;
        box_->draw(ctx->rt, ctx->brush, originX + padX_, baseY, fgColor_);
        if (underline_ || strike_) {
            ctx->brush->SetColor(fgColor_);
            const float x0 = originX + padX_;
            const float x1 = x0 + box_->width;
            if (underline_) {
                const float uy = std::floor(baseY + underlineOffset_) + 0.5f;
                ctx->rt->DrawLine(D2D1_POINT_2F{x0, uy}, D2D1_POINT_2F{x1, uy}, ctx->brush, ruleThickness_);
            }
            if (strike_) {
                const float sy = std::floor(baseY - strikeOffset_) + 0.5f;
                ctx->rt->DrawLine(D2D1_POINT_2F{x0, sy}, D2D1_POINT_2F{x1, sy}, ctx->brush, ruleThickness_);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override {
        if (!metrics) return E_POINTER;
        if (!box_) {
            *metrics = DWRITE_INLINE_OBJECT_METRICS{0, 0, 0, FALSE};
            return S_OK;
        }
        metrics->width = box_->width + padX_ * 2.0f;
        metrics->height = box_->height();
        metrics->baseline = box_->ascent;
        metrics->supportsSideways = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* overhangs) override {
        if (!overhangs) return E_POINTER;
        *overhangs = DWRITE_OVERHANG_METRICS{0.0f, 0.0f, 0.0f, 0.0f};
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetBreakConditions(
        DWRITE_BREAK_CONDITION* before,
        DWRITE_BREAK_CONDITION* after) override {
        if (before) *before = DWRITE_BREAK_CONDITION_NEUTRAL;
        if (after) *after = DWRITE_BREAK_CONDITION_NEUTRAL;
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    std::shared_ptr<MathBox> box_;
    float padX_ = 0.0f;
    D2D1_COLOR_F fgColor_{};
    bool strike_ = false;
    bool underline_ = false;
    float strikeOffset_ = 0.0f;
    float underlineOffset_ = 0.0f;
    float ruleThickness_ = 1.0f;
};

// Custom IDWriteTextRenderer resolving ColorDrawingEffect color/baseline-shift into D2D calls.
// Invariant: GetPixelsPerDip returns 1.0f because layout units are already physical pixels.
class D2DTextRenderer final : public IDWriteTextRenderer {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) ||
            riid == __uuidof(IDWriteTextRenderer)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refCount_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override {
        if (!disabled) return E_POINTER;
        *disabled = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void* clientDrawingContext, DWRITE_MATRIX* transform) override {
        if (!transform) return E_POINTER;
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (ctx && ctx->rt) {
            D2D1_MATRIX_3X2_F m{};
            ctx->rt->GetTransform(&m);
            transform->m11 = m._11;
            transform->m12 = m._12;
            transform->m21 = m._21;
            transform->m22 = m._22;
            transform->dx = m._31;
            transform->dy = m._32;
        } else {
            *transform = DWRITE_MATRIX{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixelsPerDip) override {
        if (!pixelsPerDip) return E_POINTER;
        *pixelsPerDip = 1.0f;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(
        void* clientDrawingContext,
        FLOAT baselineOriginX,
        FLOAT baselineOriginY,
        DWRITE_MEASURING_MODE mode,
        const DWRITE_GLYPH_RUN* glyphRun,
        const DWRITE_GLYPH_RUN_DESCRIPTION*,
        IUnknown* drawingEffect) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush) return S_OK;
        float yShift = 0.0f;
        ctx->brush->SetColor(resolveEffect(ctx, drawingEffect, yShift));
        ctx->rt->DrawGlyphRun(makePointF(baselineOriginX, baselineOriginY + yShift), glyphRun, ctx->brush, mode);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(
        void* clientDrawingContext,
        FLOAT baselineOriginX,
        FLOAT baselineOriginY,
        const DWRITE_UNDERLINE* underline,
        IUnknown* drawingEffect) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush || !underline) return S_OK;
        float yShift = 0.0f;
        ctx->brush->SetColor(resolveEffect(ctx, drawingEffect, yShift));
        const float thick = std::max(1.0f, underline->thickness);
        const D2D1_RECT_F r = makeRectF(
            baselineOriginX,
            baselineOriginY + yShift + underline->offset,
            baselineOriginX + underline->width,
            baselineOriginY + yShift + underline->offset + thick);
        ctx->rt->FillRectangle(&r, ctx->brush);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawStrikethrough(
        void* clientDrawingContext,
        FLOAT baselineOriginX,
        FLOAT baselineOriginY,
        const DWRITE_STRIKETHROUGH* strikethrough,
        IUnknown* drawingEffect) override {
        auto* ctx = static_cast<DrawContext*>(clientDrawingContext);
        if (!ctx || !ctx->rt || !ctx->brush || !strikethrough) return S_OK;
        float yShift = 0.0f;
        ctx->brush->SetColor(resolveEffect(ctx, drawingEffect, yShift));
        const float thick = std::max(1.0f, strikethrough->thickness);
        const D2D1_RECT_F r = makeRectF(
            baselineOriginX,
            baselineOriginY + yShift + strikethrough->offset,
            baselineOriginX + strikethrough->width,
            baselineOriginY + yShift + strikethrough->offset + thick);
        ctx->rt->FillRectangle(&r, ctx->brush);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawInlineObject(
        void* clientDrawingContext,
        FLOAT originX,
        FLOAT originY,
        IDWriteInlineObject* object,
        BOOL isSideways,
        BOOL isRtl,
        IUnknown* drawingEffect) override {
        if (!object) return S_OK;
        return object->Draw(clientDrawingContext, this, originX, originY, isSideways, isRtl, drawingEffect);
    }

private:
    static D2D1_COLOR_F resolveEffect(DrawContext* ctx, IUnknown* effect, float& outYShift) {
        outYShift = 0.0f;
        if (effect) {
            void* raw = nullptr;
            if (SUCCEEDED(effect->QueryInterface(IID_MoyingColorEffect, &raw)) && raw) {
                auto* ce = static_cast<ColorDrawingEffect*>(raw);
                const D2D1_COLOR_F c = ce->hasExplicitColor ? ce->color : ctx->defaultColor;
                outYShift = ce->baselineShiftY;
                ce->Release();
                return c;
            }
        }
        return ctx->defaultColor;
    }

    std::atomic<ULONG> refCount_{1};
};

// ----------------------------------------------------------------------------
// [SECTION:MARKDOWN_AST_MODELS] Internal Markdown block/inline/table AST and parser state
// ----------------------------------------------------------------------------

struct CalloutInfo {
    CalloutKind kind = CalloutKind::Note;
    CalloutFold fold = CalloutFold::None;
    std::wstring rawType;
    std::wstring defaultTitle;
    uint64_t foldKey = 0;
};

struct InlineRun {
    std::wstring text;
    bool bold = false;
    bool italic = false;
    bool strike = false;
    bool code = false;
    bool math = false;
    bool mathDisplay = false;
    bool link = false;
    bool muted = false;
    bool highlight = false;
    bool underline = false;
    int8_t scriptPos = 0;
    std::wstring href;
};

struct TableCellAst {
    bool isHeader = false;
    MD_ALIGN align = MD_ALIGN_DEFAULT;
    std::vector<InlineRun> runs;
};

struct TableRowAst {
    bool isHeader = false;
    int sourceLine = 0;
    std::vector<TableCellAst> cells;
};

enum class BlockKind {
    Heading,
    CalloutHeader,
    Paragraph,
    CodeBlock,
    MathBlock,
    MindmapBlock,
    FlowchartBlock,
    Hr,
    BlankSpacer,
    Table,
};

struct BlockAst {
    BlockKind kind = BlockKind::Paragraph;
    int headingLevel = 1;
    CalloutKind calloutKind = CalloutKind::None;
    CalloutFold calloutFold = CalloutFold::None;
    uint32_t calloutQuoteId = 0;
    uint64_t calloutFoldKey = 0;
    int blankLines = 0;
    int quoteDepth = 0;
    std::vector<uint32_t> quoteIds;
    int listDepth = 0;
    bool isListItemStart = false;
    bool listOrdered = false;
    unsigned listIndex = 1;
    bool isTask = false;
    bool taskChecked = false;
    std::string codeLangUtf8;
    std::wstring codeLangDisplay;
    std::string codeUtf8;
    std::wstring codeText;
    std::wstring mathLatex;
    MindmapDoc mindmap;
    FlowGraph flowchart;
    int sourceStartLine = 0;
    int sourceEndLine = 0;
    int codeBodyStartLine = 0;
    std::vector<InlineRun> runs;
    int tableCols = 0;
    std::vector<TableRowAst> tableRows;
};

struct ParsedDocument {
    int totalSourceLines = 1;
    std::vector<BlockAst> blocks;
    std::unordered_map<uint32_t, CalloutInfo> quoteCallouts;
    std::unordered_map<uint32_t, int> quoteOuterListDepth;
};

// Accumulates md4c streaming events into a flat ParsedDocument block list with quote/list nesting.
struct ParseState {
    const std::vector<ExtractedMath>* mathItems = nullptr;
    const std::vector<ScannedFenceBlock>* scannedFences = nullptr;
    const std::vector<MD_OFFSET>* spacerLineStarts = nullptr;
    const std::vector<int>* spacerOrigLines = nullptr;
    int totalSourceLines = 1;
    size_t nextFenceCursor = 0;
    ParsedDocument doc;

    bool hasPendingLeafRange = false;
    MD_BLOCKTYPE pendingLeafType = MD_BLOCK_DOC;
    int pendingLeafStartLine = 0;
    int pendingLeafEndLine = 0;

    bool hasPendingTrRange = false;
    int pendingTrLine = 0;
    int lastMappedLine = 0;

    int mapOffsetToOrigLine(MD_OFFSET off) const {
        if (!spacerLineStarts || spacerLineStarts->empty() ||
            !spacerOrigLines || spacerOrigLines->empty()) {
            return 0;
        }
        const auto it = std::upper_bound(spacerLineStarts->begin(), spacerLineStarts->end(), off);
        size_t idx = (it == spacerLineStarts->begin())
            ? 0u
            : static_cast<size_t>((it - spacerLineStarts->begin()) - 1);
        if (idx >= spacerOrigLines->size()) {
            idx = spacerOrigLines->size() - 1;
        }
        return std::clamp((*spacerOrigLines)[idx], 0, std::max(0, totalSourceLines - 1));
    }

    void recordBlockRange(MD_BLOCKTYPE type, MD_OFFSET beg, MD_OFFSET end) {
        const int sLine = mapOffsetToOrigLine(beg);
        const int eLineRaw = mapOffsetToOrigLine(end);
        const int eLine = std::clamp(std::max(sLine + 1, eLineRaw + 1), sLine + 1, std::max(1, totalSourceLines));
        lastMappedLine = sLine;
        if (type == MD_BLOCK_TR) {
            hasPendingTrRange = true;
            pendingTrLine = sLine;
        } else {
            hasPendingLeafRange = true;
            pendingLeafType = type;
            pendingLeafStartLine = sLine;
            pendingLeafEndLine = eLine;
        }
    }

    void consumeLeafRange(MD_BLOCKTYPE expectedType, BlockAst& b) {
        if (hasPendingLeafRange && pendingLeafType == expectedType) {
            b.sourceStartLine = pendingLeafStartLine;
            b.sourceEndLine = pendingLeafEndLine;
            hasPendingLeafRange = false;
        } else {
            b.sourceStartLine = std::clamp(lastMappedLine, 0, std::max(0, totalSourceLines - 1));
            b.sourceEndLine = std::min(std::max(1, totalSourceLines), b.sourceStartLine + 1);
        }
    }

    struct ListFrame {
        bool ordered = false;
        unsigned nextIndex = 1;
    };
    std::vector<ListFrame> lists;
    std::vector<uint32_t> activeQuoteIds;
    std::vector<bool> activeQuoteSawBlock;
    uint32_t nextQuoteId = 1;
    bool pendingCalloutFirstPara = false;
    bool splitCalloutBodyPara = false;
    std::unordered_map<uint64_t, uint32_t> calloutSigCounts;

    bool pendingListMarker = false;
    bool pendingOrdered = false;
    unsigned pendingIndex = 1;
    bool pendingTask = false;
    bool pendingTaskChecked = false;

    bool inHeading = false;
    bool inParagraph = false;
    bool inCode = false;
    bool inTable = false;
    bool inThead = false;
    bool inCell = false;

    int boldDepth = 0;
    int italicDepth = 0;
    int strikeDepth = 0;
    int codeSpanDepth = 0;
    int underlineDepth = 0;
    int markDepth = 0;
    int supDepth = 0;
    int subDepth = 0;
    bool inHtmlComment = false;
    int htmlBoldDepth = 0;
    int htmlItalicDepth = 0;
    int htmlStrikeDepth = 0;
    int htmlCodeDepth = 0;
    std::vector<bool> imageHadAltStack;
    bool englishUi = false;
    std::vector<std::wstring> linkStack;

    // Resets only HTML-opened formatting depths at block/cell boundaries so unclosed tags cannot leak.
    void resetInlineHtmlStates() {
        while (htmlBoldDepth > 0) { if (boldDepth > 0) --boldDepth; --htmlBoldDepth; }
        while (htmlItalicDepth > 0) { if (italicDepth > 0) --italicDepth; --htmlItalicDepth; }
        while (htmlStrikeDepth > 0) { if (strikeDepth > 0) --strikeDepth; --htmlStrikeDepth; }
        while (htmlCodeDepth > 0) { if (codeSpanDepth > 0) --codeSpanDepth; --htmlCodeDepth; }
        underlineDepth = 0;
        markDepth = 0;
        supDepth = 0;
        subDepth = 0;
        inHtmlComment = false;
    }

    void attachContext(BlockAst& b) {
        b.quoteIds = activeQuoteIds;
        b.quoteDepth = static_cast<int>(activeQuoteIds.size());
        b.listDepth = static_cast<int>(lists.size());
        if (pendingListMarker) {
            b.isListItemStart = true;
            b.listOrdered = pendingOrdered;
            b.listIndex = pendingIndex;
            b.isTask = pendingTask;
            b.taskChecked = pendingTaskChecked;
            pendingListMarker = false;
        }
    }

    std::vector<InlineRun>* activeRuns() {
        auto& blocks = doc.blocks;
        if (inCell && !blocks.empty() && blocks.back().kind == BlockKind::Table &&
            !blocks.back().tableRows.empty() && !blocks.back().tableRows.back().cells.empty()) {
            return &blocks.back().tableRows.back().cells.back().runs;
        }
        if ((inParagraph || inHeading) && !blocks.empty()) {
            return &blocks.back().runs;
        }
        return nullptr;
    }

    void ensureParagraphForInline() {
        if (inCell || inParagraph || inHeading || inCode) return;
        if (!activeQuoteSawBlock.empty()) {
            activeQuoteSawBlock.back() = true;
        }
        BlockAst b{};
        b.kind = BlockKind::Paragraph;
        consumeLeafRange(MD_BLOCK_P, b);
        attachContext(b);
        doc.blocks.push_back(std::move(b));
        inParagraph = true;
    }

    void appendInlineRun(const std::wstring& s, bool isMath = false, bool isMathDisplay = false, bool forceMuted = false) {
        if (s.empty()) return;
        ensureParagraphForInline();
        auto* runs = activeRuns();
        if (!runs) return;

        if (!forceMuted && !imageHadAltStack.empty() && !imageHadAltStack.back()) {
            imageHadAltStack.back() = true;
            appendInlineRun(englishUi ? L": " : L"\uFF1A", false, false, true);
        }

        InlineRun r{};
        r.text = s;
        r.bold = boldDepth > 0;
        r.italic = italicDepth > 0;
        r.strike = strikeDepth > 0;
        r.code = !isMath && (codeSpanDepth > 0);
        r.math = isMath;
        r.mathDisplay = isMathDisplay;
        r.link = !linkStack.empty();
        r.muted = forceMuted || !imageHadAltStack.empty();
        r.highlight = !isMath && !r.code && (markDepth > 0);
        r.underline = underlineDepth > 0;
        r.scriptPos = (supDepth > 0) ? 1 : (subDepth > 0 ? -1 : 0);
        if (r.link) r.href = linkStack.back();

        if (!isMath && !runs->empty()) {
            auto& prev = runs->back();
            if (!prev.math && prev.bold == r.bold && prev.italic == r.italic && prev.strike == r.strike &&
                prev.code == r.code && prev.link == r.link && prev.muted == r.muted &&
                prev.highlight == r.highlight && prev.underline == r.underline &&
                prev.scriptPos == r.scriptPos && prev.href == r.href) {
                prev.text += r.text;
                return;
            }
        }
        runs->push_back(std::move(r));
    }

    void pushTextWithMathSentinels(const std::wstring& s) {
        if (s.empty()) return;
        if (inCode) {
            return;
        }

        auto pushSegmentWithHighlights = [&](const std::wstring& seg) {
            if (seg.empty()) return;
            if (codeSpanDepth > 0 ||
                (seg.find(kHighlightSentinelStart) == std::wstring::npos &&
                 seg.find(kHighlightSentinelEnd) == std::wstring::npos)) {
                appendInlineRun(seg, false, false);
                return;
            }
            size_t p = 0;
            while (p < seg.size()) {
                const size_t nOpen = seg.find(kHighlightSentinelStart, p);
                const size_t nClose = seg.find(kHighlightSentinelEnd, p);
                const size_t next = std::min(nOpen, nClose);
                if (next == std::wstring::npos) {
                    appendInlineRun(seg.substr(p), false, false);
                    break;
                }
                if (next > p) {
                    appendInlineRun(seg.substr(p, next - p), false, false);
                }
                if (next == nOpen) {
                    ++markDepth;
                } else if (markDepth > 0) {
                    --markDepth;
                }
                p = next + 1;
            }
        };

        if (!mathItems || s.find(kMathSentinelStart) == std::wstring::npos) {
            pushSegmentWithHighlights(s);
            return;
        }

        size_t pos = 0;
        while (pos < s.size()) {
            const size_t open = s.find(kMathSentinelStart, pos);
            if (open == std::wstring::npos) {
                pushSegmentWithHighlights(s.substr(pos));
                break;
            }
            if (open > pos) {
                pushSegmentWithHighlights(s.substr(pos, open - pos));
            }
            const size_t close = s.find(kMathSentinelEnd, open + 1);
            if (close != std::wstring::npos && open + 2 < close && s[open + 1] == L'M') {
                size_t idx = 0;
                bool valid = true;
                for (size_t k = open + 2; k < close; ++k) {
                    if (s[k] < L'0' || s[k] > L'9') { valid = false; break; }
                    idx = idx * 10 + static_cast<size_t>(s[k] - L'0');
                    if (idx >= mathItems->size()) { valid = false; break; }
                }
                if (valid && idx < mathItems->size()) {
                    const auto& item = (*mathItems)[idx];
                    if (codeSpanDepth > 0) {
                        const std::wstring rawDelim = item.display ? L"$$" : L"$";
                        appendInlineRun(rawDelim + utf8ToWideStrict(item.latex) + rawDelim, false, false);
                    } else {
                        appendInlineRun(utf8ToWideStrict(item.latex), true, item.display);
                    }
                    pos = close + 1;
                    continue;
                }
            }
            appendInlineRun(s.substr(open, 1), false, false);
            pos = open + 1;
        }
    }

    void pushCodeUtf8(std::string_view chunk) {
        if (!doc.blocks.empty() && doc.blocks.back().kind == BlockKind::CodeBlock) {
            doc.blocks.back().codeUtf8.append(chunk);
        }
    }

    bool tryPromotePendingCalloutHeader(bool splitBodyAfter) {
        if (!pendingCalloutFirstPara || doc.blocks.empty()) return false;
        auto& b = doc.blocks.back();
        if (b.kind != BlockKind::Paragraph || b.quoteIds.empty() || b.runs.empty()) {
            pendingCalloutFirstPara = false;
            return false;
        }
        const auto& firstRun = b.runs[0];
        if (firstRun.bold || firstRun.italic || firstRun.strike || firstRun.code ||
            firstRun.math || firstRun.link || firstRun.highlight || firstRun.underline ||
            firstRun.scriptPos != 0) {
            pendingCalloutFirstPara = false;
            return false;
        }
        const std::string firstUtf8 = wideToUtf8(firstRun.text);
        const ParsedCalloutHeader hdr = parseObsidianCalloutHeader(firstUtf8);
        if (!hdr.valid) {
            pendingCalloutFirstPara = false;
            return false;
        }

        const std::wstring rawTypeW = utf8ToWideStrict(hdr.rawType);
        const std::wstring defaultTitleW = utf8ToWideStrict(formatObsidianCalloutDefaultTitle(hdr.rawType));
        const std::wstring remainderW = (hdr.titleStart < firstUtf8.size())
            ? utf8ToWideStrict(std::string_view(firstUtf8).substr(hdr.titleStart))
            : std::wstring{};

        b.runs[0].text = remainderW;
        if (b.runs[0].text.empty()) {
            b.runs.erase(b.runs.begin());
        }
        while (!b.runs.empty() && !b.runs.front().code && !b.runs.front().math) {
            auto& t = b.runs.front().text;
            size_t p = 0;
            while (p < t.size() && (t[p] == L' ' || t[p] == L'\t')) ++p;
            if (p > 0) t.erase(0, p);
            if (t.empty()) b.runs.erase(b.runs.begin());
            else break;
        }
        while (!b.runs.empty() && !b.runs.back().code && !b.runs.back().math) {
            auto& t = b.runs.back().text;
            while (!t.empty() && (t.back() == L' ' || t.back() == L'\t')) t.pop_back();
            if (t.empty()) b.runs.pop_back();
            else break;
        }
        if (b.runs.empty()) {
            InlineRun defRun{};
            defRun.text = defaultTitleW;
            b.runs.push_back(std::move(defRun));
        }

        const uint32_t qid = b.quoteIds.back();
        uint64_t baseKey = 14695981039346656037ULL;
        for (char ch : hdr.rawType) {
            const unsigned char c = static_cast<unsigned char>(
                (ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch);
            baseKey ^= c;
            baseKey *= 1099511628211ULL;
        }
        baseKey ^= static_cast<uint64_t>(hdr.fold) + 0x9e3779b97f4a7c15ULL;
        baseKey *= 1099511628211ULL;
        for (const auto& r : b.runs) {
            for (wchar_t ch : r.text) {
                baseKey ^= static_cast<uint64_t>(ch);
                baseKey *= 1099511628211ULL;
            }
        }
        const uint32_t occ = calloutSigCounts[baseKey]++;
        const uint64_t foldKey = (baseKey ^ (static_cast<uint64_t>(occ) * 0x9e3779b97f4a7c15ULL)) | 1ULL;

        CalloutInfo info{};
        info.kind = hdr.kind;
        info.fold = hdr.fold;
        info.rawType = rawTypeW;
        info.defaultTitle = defaultTitleW;
        info.foldKey = foldKey;
        doc.quoteCallouts[qid] = info;

        b.kind = BlockKind::CalloutHeader;
        b.calloutKind = hdr.kind;
        b.calloutFold = hdr.fold;
        b.calloutQuoteId = qid;
        b.calloutFoldKey = foldKey;
        pendingCalloutFirstPara = false;

        if (splitBodyAfter) {
            const int origEndLine = b.sourceEndLine;
            const int bodyStartLine = std::min(std::max(0, totalSourceLines - 1), b.sourceStartLine + 1);
            b.sourceEndLine = std::max(b.sourceStartLine + 1, bodyStartLine);

            BlockAst body{};
            body.kind = BlockKind::Paragraph;
            body.quoteIds = b.quoteIds;
            body.quoteDepth = b.quoteDepth;
            body.listDepth = b.listDepth;
            body.sourceStartLine = bodyStartLine;
            body.sourceEndLine = std::max(bodyStartLine + 1, origEndLine);
            doc.blocks.push_back(std::move(body));
            splitCalloutBodyPara = true;
        }
        return true;
    }

    void closeParagraphIfOpen() {
        inParagraph = false;
        inHeading = false;
        pendingCalloutFirstPara = false;
        splitCalloutBodyPara = false;
        resetInlineHtmlStates();
    }
};

// ----------------------------------------------------------------------------
// [SECTION:MD4C_PARSER_AND_POSTPROCESS] md4c callbacks, inline HTML, callouts, blank spacers
// ----------------------------------------------------------------------------

// Guards C md4c callbacks against C++ exception unwinding across C stack frames.
template <class F>
int mdSafe(void* userdata, F&& fn) noexcept {
    try {
        fn(*static_cast<ParseState*>(userdata));
        return 0;
    } catch (...) {
        return 1;
    }
}

int mdBlockRange(MD_BLOCKTYPE type, MD_OFFSET beg, MD_OFFSET end, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        st.recordBlockRange(type, beg, end);
    });
}

void mdBlockRangeBridge(MD_BLOCKTYPE type, MD_OFFSET beg, MD_OFFSET end, void* userdata) {
    (void)mdBlockRange(type, beg, end, userdata);
}

int mdEnterBlock(MD_BLOCKTYPE type, void* detail, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        switch (type) {
        case MD_BLOCK_QUOTE: {
            st.closeParagraphIfOpen();
            if (!st.activeQuoteSawBlock.empty()) {
                st.activeQuoteSawBlock.back() = true;
            }
            const uint32_t qid = st.nextQuoteId++;
            st.doc.quoteOuterListDepth[qid] = static_cast<int>(st.lists.size());
            st.activeQuoteIds.push_back(qid);
            st.activeQuoteSawBlock.push_back(false);
            break;
        }
        case MD_BLOCK_UL:
            if (st.pendingListMarker) st.ensureParagraphForInline();
            st.closeParagraphIfOpen();
            if (!st.activeQuoteSawBlock.empty()) st.activeQuoteSawBlock.back() = true;
            st.lists.push_back({false, 1});
            break;
        case MD_BLOCK_OL: {
            if (st.pendingListMarker) st.ensureParagraphForInline();
            st.closeParagraphIfOpen();
            if (!st.activeQuoteSawBlock.empty()) st.activeQuoteSawBlock.back() = true;
            const auto* d = static_cast<const MD_BLOCK_OL_DETAIL*>(detail);
            st.lists.push_back({true, d ? d->start : 1u});
            break;
        }
        case MD_BLOCK_LI: {
            st.closeParagraphIfOpen();
            const auto* d = static_cast<const MD_BLOCK_LI_DETAIL*>(detail);
            st.pendingListMarker = true;
            if (!st.lists.empty()) {
                auto& frame = st.lists.back();
                st.pendingOrdered = frame.ordered;
                st.pendingIndex = frame.nextIndex;
                if (frame.ordered) ++frame.nextIndex;
            } else {
                st.pendingOrdered = false;
                st.pendingIndex = 1;
            }
            st.pendingTask = d && d->is_task != 0;
            st.pendingTaskChecked = d && d->is_task != 0 && d->task_mark != ' ';
            break;
        }
        case MD_BLOCK_H: {
            st.closeParagraphIfOpen();
            if (!st.activeQuoteSawBlock.empty()) st.activeQuoteSawBlock.back() = true;
            const auto* d = static_cast<const MD_BLOCK_H_DETAIL*>(detail);
            BlockAst b{};
            b.kind = BlockKind::Heading;
            b.headingLevel = static_cast<int>(std::clamp(d ? d->level : 1u, 1u, 6u));
            st.consumeLeafRange(MD_BLOCK_H, b);
            st.attachContext(b);
            st.doc.blocks.push_back(std::move(b));
            st.inHeading = true;
            break;
        }
        case MD_BLOCK_P: {
            st.closeParagraphIfOpen();
            bool isFirstDirectQuotePara = false;
            if (!st.activeQuoteIds.empty() && !st.activeQuoteSawBlock.empty()) {
                const uint32_t qid = st.activeQuoteIds.back();
                const int outerListD = st.doc.quoteOuterListDepth[qid];
                isFirstDirectQuotePara = !st.activeQuoteSawBlock.back() &&
                                         static_cast<int>(st.lists.size()) == outerListD;
                st.activeQuoteSawBlock.back() = true;
            }
            BlockAst b{};
            b.kind = BlockKind::Paragraph;
            st.consumeLeafRange(MD_BLOCK_P, b);
            st.attachContext(b);
            st.doc.blocks.push_back(std::move(b));
            st.inParagraph = true;
            st.pendingCalloutFirstPara = isFirstDirectQuotePara;
            st.splitCalloutBodyPara = false;
            break;
        }
        case MD_BLOCK_HR: {
            st.closeParagraphIfOpen();
            if (!st.activeQuoteSawBlock.empty()) st.activeQuoteSawBlock.back() = true;
            BlockAst b{};
            b.kind = BlockKind::Hr;
            st.consumeLeafRange(MD_BLOCK_HR, b);
            st.attachContext(b);
            st.doc.blocks.push_back(std::move(b));
            break;
        }
        case MD_BLOCK_CODE: {
            st.closeParagraphIfOpen();
            const auto* d = static_cast<const MD_BLOCK_CODE_DETAIL*>(detail);
            const bool isBlankSpacer = d && d->lang.text && d->lang.size > 0 &&
                std::string_view(d->lang.text, d->lang.size) == kBlankSpacerFenceLang;
            if (!isBlankSpacer && !st.activeQuoteSawBlock.empty()) {
                st.activeQuoteSawBlock.back() = true;
            }
            if (isBlankSpacer && st.pendingListMarker) {
                st.ensureParagraphForInline();
                st.closeParagraphIfOpen();
            }
            BlockAst b{};
            b.kind = BlockKind::CodeBlock;
            st.consumeLeafRange(MD_BLOCK_CODE, b);
            if (!isBlankSpacer && d && d->fence_char != 0) {
                b.codeBodyStartLine = std::min(std::max(1, st.totalSourceLines), b.sourceStartLine + 1);
            }
            if (isBlankSpacer) {
                b.quoteIds = st.activeQuoteIds;
                b.quoteDepth = static_cast<int>(st.activeQuoteIds.size());
                b.listDepth = static_cast<int>(st.lists.size());
            } else {
                st.attachContext(b);
            }
            if (d && d->lang.text && d->lang.size > 0) {
                b.codeLangUtf8 = decodeMdAttributeUtf8(d->lang);
                if (!isBlankSpacer) {
                    b.codeLangDisplay = displayCodeLang(b.codeLangUtf8);
                }
            } else {
                b.codeLangDisplay = L"Code";
            }
            st.doc.blocks.push_back(std::move(b));
            st.inCode = true;
            break;
        }
        case MD_BLOCK_TABLE: {
            st.closeParagraphIfOpen();
            if (!st.activeQuoteSawBlock.empty()) st.activeQuoteSawBlock.back() = true;
            const auto* d = static_cast<const MD_BLOCK_TABLE_DETAIL*>(detail);
            BlockAst b{};
            b.kind = BlockKind::Table;
            st.consumeLeafRange(MD_BLOCK_TABLE, b);
            st.attachContext(b);
            b.tableCols = std::max(1, static_cast<int>(d ? d->col_count : 1u));
            st.doc.blocks.push_back(std::move(b));
            st.inTable = true;
            break;
        }
        case MD_BLOCK_THEAD:
            st.inThead = true;
            break;
        case MD_BLOCK_TR:
            if (st.inTable && !st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::Table) {
                TableRowAst row{};
                row.isHeader = st.inThead;
                if (st.hasPendingTrRange) {
                    row.sourceLine = st.pendingTrLine;
                    st.hasPendingTrRange = false;
                } else {
                    row.sourceLine = st.doc.blocks.back().sourceStartLine;
                }
                st.doc.blocks.back().tableRows.push_back(std::move(row));
            }
            break;
        case MD_BLOCK_TH:
        case MD_BLOCK_TD:
            if (st.inTable && !st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::Table &&
                !st.doc.blocks.back().tableRows.empty()) {
                const auto* d = static_cast<const MD_BLOCK_TD_DETAIL*>(detail);
                TableCellAst cell{};
                cell.isHeader = (type == MD_BLOCK_TH);
                cell.align = d ? d->align : MD_ALIGN_DEFAULT;
                st.doc.blocks.back().tableRows.back().cells.push_back(std::move(cell));
                st.inCell = true;
            }
            break;
        default:
            break;
        }
    });
}

int mdLeaveBlock(MD_BLOCKTYPE type, void*, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        switch (type) {
        case MD_BLOCK_QUOTE:
            st.closeParagraphIfOpen();
            if (!st.activeQuoteIds.empty()) st.activeQuoteIds.pop_back();
            if (!st.activeQuoteSawBlock.empty()) st.activeQuoteSawBlock.pop_back();
            break;
        case MD_BLOCK_UL:
        case MD_BLOCK_OL:
            st.closeParagraphIfOpen();
            if (!st.lists.empty()) st.lists.pop_back();
            break;
        case MD_BLOCK_LI:
            if (st.pendingListMarker) {
                st.ensureParagraphForInline();
            }
            st.closeParagraphIfOpen();
            break;
        case MD_BLOCK_H:
            st.inHeading = false;
            break;
        case MD_BLOCK_P: {
            st.inParagraph = false;
            if (st.pendingCalloutFirstPara) {
                st.tryPromotePendingCalloutHeader(false);
            }
            if (st.splitCalloutBodyPara) {
                st.splitCalloutBodyPara = false;
                if (!st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::Paragraph &&
                    st.doc.blocks.back().runs.empty()) {
                    st.doc.blocks.pop_back();
                    break;
                }
            }
            if (!st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::Paragraph) {
                auto& b = st.doc.blocks.back();
                int displayMathIdx = -1;
                bool onlyDisplayMath = true;
                for (size_t i = 0; i < b.runs.size(); ++i) {
                    const auto& r = b.runs[i];
                    if (r.math && r.mathDisplay && !r.link) {
                        if (displayMathIdx >= 0) { onlyDisplayMath = false; break; }
                        displayMathIdx = static_cast<int>(i);
                    } else {
                        for (wchar_t ch : r.text) {
                            if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') {
                                onlyDisplayMath = false;
                                break;
                            }
                        }
                        if (!onlyDisplayMath) break;
                    }
                }
                if (onlyDisplayMath && displayMathIdx >= 0) {
                    b.kind = BlockKind::MathBlock;
                    b.mathLatex = std::move(b.runs[static_cast<size_t>(displayMathIdx)].text);
                    b.runs.clear();
                }
            }
            break;
        }
        case MD_BLOCK_CODE:
            if (!st.doc.blocks.empty() && st.doc.blocks.back().kind == BlockKind::CodeBlock) {
                auto& b = st.doc.blocks.back();
                while (!b.codeUtf8.empty() && (b.codeUtf8.back() == '\n' || b.codeUtf8.back() == '\r')) {
                    b.codeUtf8.pop_back();
                }
                if (b.codeLangUtf8 == kMathBlockFenceLang && st.mathItems) {
                    size_t idx = 0;
                    const char* s = b.codeUtf8.data();
                    const char* e = s + b.codeUtf8.size();
                    while (s < e && (*s == ' ' || *s == '\t')) ++s;
                    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) --e;
                    const auto res = std::from_chars(s, e, idx);
                    if (res.ec == std::errc{} && res.ptr == e && idx < st.mathItems->size()) {
                        b.kind = BlockKind::MathBlock;
                        b.mathLatex = utf8ToWideStrict((*st.mathItems)[idx].latex);
                        b.sourceStartLine = (*st.mathItems)[idx].sourceStartLine;
                        b.sourceEndLine = std::max(b.sourceStartLine + 1, (*st.mathItems)[idx].sourceEndLine);
                        b.codeText.clear();
                        b.codeUtf8.clear();
                    }
                } else if (b.codeLangUtf8 == kBlankSpacerFenceLang) {
                    int extraLines = 0;
                    const char* s = b.codeUtf8.data();
                    const char* e = s + b.codeUtf8.size();
                    while (s < e && (*s == ' ' || *s == '\t')) ++s;
                    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) --e;
                    const auto res = std::from_chars(s, e, extraLines);
                    if (res.ec == std::errc{} && res.ptr == e && extraLines > 0) {
                        b.kind = BlockKind::BlankSpacer;
                        b.blankLines = std::min(extraLines, 1000);
                        b.codeText.clear();
                        b.codeUtf8.clear();
                        b.codeLangUtf8.clear();
                        b.codeLangDisplay.clear();
                    } else {
                        st.doc.blocks.pop_back();
                    }
                } else if (isMathFenceLang(b.codeLangUtf8)) {
                    const int bodyLineCount = b.codeUtf8.empty()
                        ? 0
                        : 1 + static_cast<int>(std::count(b.codeUtf8.begin(), b.codeUtf8.end(), '\n'));
                    int bodyStartLine = b.codeBodyStartLine;
                    if (st.scannedFences) {
                        const std::string wantLang = normalizeCodeLang(b.codeLangUtf8);
                        for (size_t fi = st.nextFenceCursor; fi < st.scannedFences->size(); ++fi) {
                            if ((*st.scannedFences)[fi].normLang == wantLang) {
                                bodyStartLine = (*st.scannedFences)[fi].bodyStartLine;
                                st.nextFenceCursor = fi + 1;
                                break;
                            }
                        }
                    }
                    b.codeBodyStartLine = bodyStartLine;
                    if (!b.codeLangUtf8.empty() || b.codeBodyStartLine > b.sourceStartLine) {
                        b.sourceEndLine = std::clamp(
                            std::max(b.sourceEndLine, b.codeBodyStartLine + bodyLineCount + 1),
                            b.sourceStartLine + 1, std::max(1, st.totalSourceLines));
                    }
                    b.kind = BlockKind::MathBlock;
                    b.mathLatex = utf8ToWideStrict(b.codeUtf8);
                    b.codeText.clear();
                    b.codeUtf8.clear();
                } else {
                    const int bodyLineCount = b.codeUtf8.empty()
                        ? 0
                        : 1 + static_cast<int>(std::count(b.codeUtf8.begin(), b.codeUtf8.end(), '\n'));
                    b.codeText = utf8ToWideStrict(b.codeUtf8);
                    int bodyStartLine = b.codeBodyStartLine;
                    if (st.scannedFences && !b.codeLangUtf8.empty()) {
                        const std::string wantLang = normalizeCodeLang(b.codeLangUtf8);
                        for (size_t fi = st.nextFenceCursor; fi < st.scannedFences->size(); ++fi) {
                            if ((*st.scannedFences)[fi].normLang == wantLang) {
                                bodyStartLine = (*st.scannedFences)[fi].bodyStartLine;
                                st.nextFenceCursor = fi + 1;
                                break;
                            }
                        }
                    }
                    b.codeBodyStartLine = bodyStartLine;
                    if (!b.codeLangUtf8.empty() || b.codeBodyStartLine > b.sourceStartLine) {
                        b.sourceEndLine = std::clamp(
                            std::max(b.sourceEndLine, b.codeBodyStartLine + bodyLineCount + 1),
                            b.sourceStartLine + 1, std::max(1, st.totalSourceLines));
                    }
                    if (isMindmapFenceBlock(b.codeLangUtf8, b.codeUtf8)) {
                        MindmapDoc mm = parseMindmap(b.codeUtf8, b.codeLangUtf8, bodyStartLine);
                        if (mm.valid) {
                            if (mm.syntheticRoot) {
                                mm.root.text = st.englishUi ? L"Mind Map" : L"\u601D\u7EF4\u5BFC\u56FE";
                            }
                            b.kind = BlockKind::MindmapBlock;
                            b.mindmap = std::move(mm);
                        }
                    } else if (isFlowchartFenceBlock(b.codeLangUtf8, b.codeUtf8)) {
                        FlowGraph fg = parseFlowchart(b.codeUtf8, b.codeLangUtf8, bodyStartLine);
                        if (fg.valid) {
                            b.kind = BlockKind::FlowchartBlock;
                            b.flowchart = std::move(fg);
                        }
                    }
                }
            }
            st.inCode = false;
            break;
        case MD_BLOCK_TH:
        case MD_BLOCK_TD:
            st.inCell = false;
            st.resetInlineHtmlStates();
            break;
        case MD_BLOCK_THEAD:
            st.inThead = false;
            break;
        case MD_BLOCK_TABLE:
            st.inTable = false;
            break;
        default:
            break;
        }
    });
}

int mdEnterSpan(MD_SPANTYPE type, void* detail, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        switch (type) {
        case MD_SPAN_STRONG: ++st.boldDepth; break;
        case MD_SPAN_EM: ++st.italicDepth; break;
        case MD_SPAN_DEL: ++st.strikeDepth; break;
        case MD_SPAN_CODE: ++st.codeSpanDepth; break;
        case MD_SPAN_U: ++st.underlineDepth; break;
        case MD_SPAN_A: {
            const auto* d = static_cast<const MD_SPAN_A_DETAIL*>(detail);
            std::wstring href;
            if (d && d->href.text && d->href.size > 0) {
                href = decodeMdAttributeWide(d->href);
            }
            st.linkStack.push_back(std::move(href));
            break;
        }
        case MD_SPAN_IMG:
            if (!st.imageHadAltStack.empty() && !st.imageHadAltStack.back()) {
                st.imageHadAltStack.back() = true;
                st.appendInlineRun(st.englishUi ? L": " : L"\uFF1A", false, false, true);
            }
            st.appendInlineRun(st.englishUi ? L"[Image" : L"[\u56FE\u7247", false, false, true);
            st.imageHadAltStack.push_back(false);
            break;
        default:
            break;
        }
    });
}

int mdLeaveSpan(MD_SPANTYPE type, void*, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        switch (type) {
        case MD_SPAN_STRONG: if (st.boldDepth > 0) --st.boldDepth; break;
        case MD_SPAN_EM: if (st.italicDepth > 0) --st.italicDepth; break;
        case MD_SPAN_DEL: if (st.strikeDepth > 0) --st.strikeDepth; break;
        case MD_SPAN_CODE: if (st.codeSpanDepth > 0) --st.codeSpanDepth; break;
        case MD_SPAN_U: if (st.underlineDepth > 0) --st.underlineDepth; break;
        case MD_SPAN_A: if (!st.linkStack.empty()) st.linkStack.pop_back(); break;
        case MD_SPAN_IMG:
            st.appendInlineRun(L"]", false, false, true);
            if (!st.imageHadAltStack.empty()) st.imageHadAltStack.pop_back();
            break;
        default:
            break;
        }
    });
}

bool handleInlineHtmlTag(ParseState& st, std::string_view sv) {
    if (st.inHtmlComment) {
        if (sv.find("-->") != std::string_view::npos) st.inHtmlComment = false;
        return true;
    }
    size_t s = 0, e = sv.size();
    while (s < e && (sv[s] == ' ' || sv[s] == '\t' || sv[s] == '\r' || sv[s] == '\n')) ++s;
    while (e > s && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) --e;
    if (e - s >= 4 && sv.compare(s, 4, "<!--") == 0) {
        if (sv.find("-->", s + 4) == std::string_view::npos) st.inHtmlComment = true;
        return true;
    }
    if (e - s < 3 || sv[s] != '<' || sv[e - 1] != '>') return false;
    ++s;
    --e;
    while (s < e && (sv[s] == ' ' || sv[s] == '\t')) ++s;
    bool closing = false;
    if (s < e && sv[s] == '/') {
        closing = true;
        ++s;
        while (s < e && (sv[s] == ' ' || sv[s] == '\t')) ++s;
    }
    size_t nameEnd = s;
    while (nameEnd < e && ((sv[nameEnd] >= 'a' && sv[nameEnd] <= 'z') ||
                           (sv[nameEnd] >= 'A' && sv[nameEnd] <= 'Z') ||
                           (sv[nameEnd] >= '0' && sv[nameEnd] <= '9'))) {
        ++nameEnd;
    }
    if (nameEnd == s) return false;
    char lowerBuf[16]{};
    const size_t nLen = nameEnd - s;
    if (nLen >= sizeof(lowerBuf)) return false;
    for (size_t k = 0; k < nLen; ++k) {
        char ch = sv[s + k];
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        lowerBuf[k] = ch;
    }
    const std::string_view tag(lowerBuf, nLen);
    const bool selfClosing = (!closing && e > nameEnd && sv[e - 1] == '/');

    if (tag == "b" || tag == "strong") {
        if (closing) {
            if (st.htmlBoldDepth > 0) { --st.htmlBoldDepth; if (st.boldDepth > 0) --st.boldDepth; }
        } else if (!selfClosing) {
            ++st.boldDepth; ++st.htmlBoldDepth;
        }
        return true;
    }
    if (tag == "i" || tag == "em") {
        if (closing) {
            if (st.htmlItalicDepth > 0) { --st.htmlItalicDepth; if (st.italicDepth > 0) --st.italicDepth; }
        } else if (!selfClosing) {
            ++st.italicDepth; ++st.htmlItalicDepth;
        }
        return true;
    }
    if (tag == "u" || tag == "ins") {
        if (closing) {
            if (st.underlineDepth > 0) --st.underlineDepth;
        } else if (!selfClosing) {
            ++st.underlineDepth;
        }
        return true;
    }
    if (tag == "s" || tag == "del" || tag == "strike") {
        if (closing) {
            if (st.htmlStrikeDepth > 0) { --st.htmlStrikeDepth; if (st.strikeDepth > 0) --st.strikeDepth; }
        } else if (!selfClosing) {
            ++st.strikeDepth; ++st.htmlStrikeDepth;
        }
        return true;
    }
    if (tag == "code" || tag == "kbd") {
        if (closing) {
            if (st.htmlCodeDepth > 0) { --st.htmlCodeDepth; if (st.codeSpanDepth > 0) --st.codeSpanDepth; }
        } else if (!selfClosing) {
            ++st.codeSpanDepth; ++st.htmlCodeDepth;
        }
        return true;
    }
    if (tag == "mark") {
        if (closing) {
            if (st.markDepth > 0) --st.markDepth;
        } else if (!selfClosing) {
            ++st.markDepth;
        }
        return true;
    }
    if (tag == "sup") {
        if (closing) {
            if (st.supDepth > 0) --st.supDepth;
        } else if (!selfClosing) {
            ++st.supDepth;
        }
        return true;
    }
    if (tag == "sub") {
        if (closing) {
            if (st.subDepth > 0) --st.subDepth;
        } else if (!selfClosing) {
            ++st.subDepth;
        }
        return true;
    }
    return false;
}

int mdText(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size, void* userdata) {
    return mdSafe(userdata, [&](ParseState& st) {
        if (st.inCode) {
            if (type == MD_TEXT_NULLCHAR) {
                st.pushCodeUtf8("\xEF\xBF\xBD");
            } else if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR) {
                st.pushCodeUtf8("\n");
            } else if (text && size > 0) {
                st.pushCodeUtf8(std::string_view(text, size));
            }
            return;
        }
        if (st.inHtmlComment && type != MD_TEXT_HTML) {
            return;
        }
        switch (type) {
        case MD_TEXT_NULLCHAR: {
            std::wstring rep;
            appendCodepointUtf16(rep, 0xfffd);
            st.pushTextWithMathSentinels(rep);
            break;
        }
        case MD_TEXT_BR:
            if (st.inParagraph && st.pendingCalloutFirstPara && st.tryPromotePendingCalloutHeader(true)) {
                break;
            }
            st.appendInlineRun(L"\n", false, false);
            break;
        case MD_TEXT_SOFTBR:
            if (st.inParagraph && st.pendingCalloutFirstPara && st.tryPromotePendingCalloutHeader(true)) {
                break;
            }
            st.appendInlineRun(L" ", false, false);
            break;
        case MD_TEXT_ENTITY:
            st.appendInlineRun(decodeEntity(std::string_view(text, size)), false, false);
            break;
        case MD_TEXT_HTML:
            if (text && size > 0) {
                const std::string_view sv(text, size);
                if (isHtmlBreakTag(sv)) {
                    st.appendInlineRun(L"\n", false, false);
                } else if (handleInlineHtmlTag(st, sv)) {
                } else {
                    st.pushTextWithMathSentinels(utf8ToWideStrict(sv));
                }
            }
            break;
        default:
            if (text && size > 0) {
                st.pushTextWithMathSentinels(utf8ToWideStrict(std::string_view(text, size)));
            }
            break;
        }
    });
}

// Merges adjacent BlankSpacers in the same quote chain and strips leading/trailing boundary spacers.
void normalizeBlankSpacers(ParsedDocument& doc) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i + 1 < doc.blocks.size();) {
            auto& a = doc.blocks[i];
            const auto& b = doc.blocks[i + 1];
            if (a.kind == BlockKind::BlankSpacer && b.kind == BlockKind::BlankSpacer && a.quoteIds == b.quoteIds) {
                a.blankLines = std::min(1000, a.blankLines + b.blankLines);
                a.sourceEndLine = std::max(a.sourceEndLine, b.sourceEndLine);
                doc.blocks.erase(doc.blocks.begin() + static_cast<ptrdiff_t>(i + 1));
                changed = true;
            } else {
                ++i;
            }
        }
        auto hasQuoteId = [](const BlockAst& blk, uint32_t qid) {
            return std::find(blk.quoteIds.begin(), blk.quoteIds.end(), qid) != blk.quoteIds.end();
        };
        for (size_t i = 0; i < doc.blocks.size();) {
            const auto& b = doc.blocks[i];
            if (b.kind != BlockKind::BlankSpacer) {
                ++i;
                continue;
            }
            bool remove = (b.blankLines <= 0);
            if (!remove) {
                if (b.quoteIds.empty()) {
                    const bool hasPrev = (i > 0);
                    const bool hasNext = (i + 1 < doc.blocks.size());
                    if (!hasPrev || !hasNext) remove = true;
                } else {
                    const uint32_t qid = b.quoteIds.back();
                    const bool isCallout = doc.quoteCallouts.find(qid) != doc.quoteCallouts.end();
                    const bool hasPrev = isCallout || (i > 0 && hasQuoteId(doc.blocks[i - 1], qid));
                    const bool hasNext = (i + 1 < doc.blocks.size() && hasQuoteId(doc.blocks[i + 1], qid));
                    if (!hasPrev || !hasNext) remove = true;
                }
            }
            if (remove) {
                doc.blocks.erase(doc.blocks.begin() + static_cast<ptrdiff_t>(i));
                changed = true;
            } else {
                ++i;
            }
        }
    }
}

// Full parse pipeline: math extraction -> Obsidian syntax -> blank spacers -> md4c -> callout/spacer passes.
ParsedDocument parseMarkdownDoc(std::string_view utf8, bool englishUi = false) {
    int totalSourceLines = 1;
    for (char ch : utf8) {
        if (ch == '\n') ++totalSourceLines;
    }
    const MathPreprocessResult pre = extractMarkdownMath(utf8);
    const std::string withObsidian = preprocessObsidianSyntax(pre.markdown);
    std::vector<int> spacerLineMap;
    const std::string withSpacers = preserveExtraBlankLines(withObsidian, &spacerLineMap);
    std::vector<MD_OFFSET> spacerLineStarts;
    std::vector<int> spacerOrigLines;
    if (!withSpacers.empty()) {
        spacerLineStarts.reserve(spacerLineMap.size() + 1);
        spacerOrigLines.reserve(spacerLineMap.size() + 1);
        size_t lineStart = 0;
        for (size_t li = 0; lineStart < withSpacers.size(); ++li) {
            spacerLineStarts.push_back(static_cast<MD_OFFSET>(lineStart));
            int origLine = 0;
            if (!spacerLineMap.empty()) {
                const size_t smIdx = std::min(li, spacerLineMap.size() - 1);
                const int obsLine = std::max(0, spacerLineMap[smIdx]);
                if (!pre.lineMap.empty()) {
                    const size_t pmIdx = std::min(static_cast<size_t>(obsLine), pre.lineMap.size() - 1);
                    origLine = std::clamp(pre.lineMap[pmIdx], 0, totalSourceLines - 1);
                } else {
                    origLine = std::clamp(obsLine, 0, totalSourceLines - 1);
                }
            }
            spacerOrigLines.push_back(origLine);
            const size_t nl = withSpacers.find('\n', lineStart);
            if (nl == std::string::npos) break;
            lineStart = nl + 1;
        }
    }

    const std::vector<ScannedFenceBlock> scannedFences = scanFencedCodeBlocks(utf8);
    ParseState st{};
    st.mathItems = &pre.items;
    st.scannedFences = &scannedFences;
    st.spacerLineStarts = &spacerLineStarts;
    st.spacerOrigLines = &spacerOrigLines;
    st.totalSourceLines = totalSourceLines;
    st.doc.totalSourceLines = totalSourceLines;
    st.englishUi = englishUi;
    MD_PARSER parser{};
    parser.flags = MD_DIALECT_GITHUB | MD_FLAG_NOHTMLBLOCKS;
    parser.enter_block = mdEnterBlock;
    parser.leave_block = mdLeaveBlock;
    parser.enter_span = mdEnterSpan;
    parser.leave_span = mdLeaveSpan;
    parser.text = mdText;
    parser.block_range = mdBlockRangeBridge;
    if (withSpacers.size() <= std::numeric_limits<MD_SIZE>::max()) {
        md_parse(withSpacers.empty() ? "" : withSpacers.data(), static_cast<MD_SIZE>(withSpacers.size()), &parser, &st);
    }
    normalizeBlankSpacers(st.doc);
    return std::move(st.doc);
}

// ----------------------------------------------------------------------------
// [SECTION:LAYOUT_AND_VISUAL_MODELS] LaidOutTextBox, PreparedBlock, VisualItem, diagram states
// ----------------------------------------------------------------------------

// Maps a U+FFFC inline object position back to plain text for clipboard copy and selection overlays.
struct InlineReplacement {
    uint32_t pos = 0;
    std::wstring text;
    float marginX = 0.0f;
    float radius = 4.0f;
};

struct WrappedCodeSpan {
    uint32_t start = 0;
    uint32_t length = 0;
    float pillHeight = 22.0f;
    float pillRadius = 6.0f;
};

struct WrappedHighlightSpan {
    uint32_t start = 0;
    uint32_t length = 0;
    float radius = 4.0f;
};

struct LinkHitSpan {
    uint32_t start = 0;
    uint32_t length = 0;
    std::wstring href;
};

uint32_t countExplicitLines(std::wstring_view text) {
    uint32_t lines = 1;
    for (wchar_t ch : text) {
        if (ch == L'\n') ++lines;
    }
    return lines;
}

std::string wideToUtf8Simple(std::wstring_view w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

template <typename T>
void shrinkVectorIfOversized(std::vector<T>& v) {
    if (v.capacity() > 64u && v.size() * 4u < v.capacity()) {
        v.shrink_to_fit();
    }
}

struct RichSpanStyle {
    uint32_t start = 0;
    uint32_t len = 0;
    bool bold = false;
    bool italic = false;
    bool strike = false;
    bool link = false;
    bool muted = false;
    bool highlight = false;
    bool underline = false;
    int8_t scriptPos = 0;
    bool wrappedCode = false;
};

struct InlineAttachment {
    uint32_t pos = 0;
    ComPtr<IDWriteInlineObject> obj;
};

// Positioned DirectWrite text box with reflow memoization and optional offscreen layout eviction metadata.
struct LaidOutTextBox {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float minLineHeight = 20.0f;
    float firstLineBaseline = 16.0f;
    float lastMaxWidth = -1.0f;
    uint32_t explicitLineCount = 1;
    DWRITE_TEXT_ALIGNMENT textAlign = DWRITE_TEXT_ALIGNMENT_LEADING;
    bool hasTallInlineMath = false;
    bool hasMeasuredOnce = false;
    bool didSoftWrap = true;
    float unwrappedWidth = 0.0f;
    D2D1_COLOR_F defaultColor{};
    ComPtr<IDWriteTextLayout> layout;
    std::wstring displayText;
    std::vector<InlineReplacement> inlineReplacements;
    std::vector<WrappedCodeSpan> wrappedCodeSpans;
    std::vector<WrappedHighlightSpan> wrappedHighlightSpans;
    std::vector<LinkHitSpan> links;
    bool canEvict = false;
    bool isCodeBlock = false;
    float fontPx = 0.0f;
    float codeFontPx = 0.0f;
    float fmtLineSpacingPx = 0.0f;
    float fmtLineBaselinePx = 0.0f;
    bool defaultBold = false;
    bool defaultItalic = false;
    std::vector<RichSpanStyle> spanStyles;
    std::vector<InlineAttachment> inlineObjects;
    std::string codeLangNorm;
    std::vector<CodeTokenSpan> cachedCodeTokens;
    bool hasCachedCodeTokens = false;

    struct CachedSpanRect {
        D2D1_RECT_F relRect{};
        float radius = 0.0f;
    };
    std::vector<CachedSpanRect> cachedHighlightRects;
    std::vector<CachedSpanRect> cachedCodePillRects;
    float cachedSpanRectsWidth = -1.0f;
    bool spanRectsDirty = true;

    bool sameRowNext = false;
    bool isTableCell = false;
    bool isTableRowEnd = false;
    bool isMathBlock = false;
    bool hidden = false;
    bool hasClipRect = false;
    D2D1_RECT_F clipRect{};
    bool hasHitRect = false;
    D2D1_RECT_F hitRect{};

    // Perf: skips SetMaxWidth/GetMetrics when leading-aligned text fits unwrapped in both old and new widths.
    bool needsReflow(float newWidth) const {
        const float targetW = std::max(20.0f, newWidth);
        if (hasMeasuredOnce && !didSoftWrap && textAlign == DWRITE_TEXT_ALIGNMENT_LEADING &&
            targetW >= unwrappedWidth + 1.0f && lastMaxWidth >= unwrappedWidth + 1.0f) {
            return false;
        }
        return std::abs(lastMaxWidth - targetW) > 0.5f;
    }

    void reflowWidth(float newWidth) {
        width = std::max(20.0f, newWidth);
        if (std::abs(cachedSpanRectsWidth - width) > 0.5f) {
            spanRectsDirty = true;
        }
        if (!layout) {
            if (!hasMeasuredOnce) {
                height = minLineHeight;
            }
            return;
        }
        if (hasMeasuredOnce && !didSoftWrap && textAlign == DWRITE_TEXT_ALIGNMENT_LEADING &&
            width >= unwrappedWidth + 1.0f && lastMaxWidth >= unwrappedWidth + 1.0f) {
            return;
        }
        if (std::abs(lastMaxWidth - width) > 0.5f) {
            layout->SetMaxWidth(width);
            lastMaxWidth = width;
            spanRectsDirty = true;
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                height = std::max(minLineHeight, tm.height);
                didSoftWrap = (tm.lineCount > explicitLineCount);
                if (!didSoftWrap) {
                    unwrappedWidth = tm.widthIncludingTrailingWhitespace;
                }
            } else {
                height = minLineHeight;
                didSoftWrap = true;
            }
            if (!hasMeasuredOnce || hasTallInlineMath) {
                DWRITE_LINE_METRICS stackLm[8]{};
                std::vector<DWRITE_LINE_METRICS> heapLm;
                const UINT32 needed = std::max<UINT32>(1u, tm.lineCount);
                DWRITE_LINE_METRICS* lmPtr = stackLm;
                if (needed > 8u) {
                    heapLm.resize(needed);
                    lmPtr = heapLm.data();
                }
                UINT32 lc = 0;
                if (SUCCEEDED(layout->GetLineMetrics(lmPtr, needed, &lc)) && lc > 0 && lmPtr[0].baseline > 0.0f) {
                    firstLineBaseline = lmPtr[0].baseline;
                }
            }
            hasMeasuredOnce = true;
        }
    }

    std::wstring extractRange(uint32_t from, uint32_t to) const {
        from = std::min(from, static_cast<uint32_t>(displayText.size()));
        to = std::min(to, static_cast<uint32_t>(displayText.size()));
        if (to <= from) return {};

        std::wstring out;
        out.reserve(to - from + 16);
        size_t repIdx = 0;
        while (repIdx < inlineReplacements.size() && inlineReplacements[repIdx].pos < from) {
            ++repIdx;
        }
        for (uint32_t i = from; i < to; ++i) {
            if (repIdx < inlineReplacements.size() && inlineReplacements[repIdx].pos == i) {
                out += inlineReplacements[repIdx].text;
                ++repIdx;
            } else {
                out.push_back(displayText[i]);
            }
        }
        return out;
    }
};

struct PreparedTableRow {
    bool isHeader = false;
    int sourceLine = 0;
    std::vector<size_t> cellBoxIndices;
};

// Width-independent block artifact built by rebuildBlocks() and positioned by reflowForWidth().
struct PreparedBlock {
    BlockKind kind = BlockKind::Paragraph;
    int headingLevel = 1;
    CalloutKind calloutKind = CalloutKind::None;
    CalloutFold calloutFold = CalloutFold::None;
    uint32_t calloutQuoteId = 0;
    uint64_t calloutFoldKey = 0;
    int blankLines = 0;
    int quoteDepth = 0;
    std::vector<uint32_t> quoteIds;
    int listDepth = 0;
    bool isListItemStart = false;
    bool listOrdered = false;
    unsigned listIndex = 1;
    bool isTask = false;
    bool taskChecked = false;
    int sourceStartLine = 0;
    int sourceEndLine = 0;
    int codeBodyStartLine = 0;
    size_t textBoxIndex = 0;
    std::wstring codeLangDisplay;
    std::wstring mathLatex;
    std::shared_ptr<MathBox> mathBox;
    bool mathBuilt = true;
    size_t mindmapIndex = 0;
    MindmapDoc mindmap;
    bool mindmapLayoutsBuilt = true;
    std::unordered_map<uint32_t, ComPtr<IDWriteTextLayout>> mindmapNodeLayouts;
    std::unordered_map<uint32_t, MindmapSizeF> mindmapNodeSizes;
    std::unordered_map<uint32_t, MindmapSizeF> mindmapNodeTextSizes;
    std::unordered_map<uint32_t, float> mindmapNodePadX;
    std::unordered_map<uint32_t, float> mindmapNodePadY;
    size_t flowchartIndex = 0;
    FlowGraph flowchart;
    bool flowchartLayoutsBuilt = true;
    std::vector<ComPtr<IDWriteTextLayout>> flowNodeLayouts;
    std::vector<FlowSizeF> flowNodeSizes;
    std::vector<FlowSizeF> flowNodeTextSizes;
    std::vector<ComPtr<IDWriteTextLayout>> flowEdgeLabelLayouts;
    std::vector<FlowSizeF> flowEdgeLabelSizes;
    std::vector<FlowSizeF> flowEdgeLabelTextSizes;
    int tableCols = 0;
    bool tableWidthsExact = true;
    std::vector<float> tableColIdeal;
    std::vector<float> tableColMin;
    std::vector<PreparedTableRow> tableRows;

    // Viewport-priority incremental reflow state (updated by reflowForWidthImpl / stepBackfill).
    float cachedBlockTopY = 0.0f;
    float cachedBlockHeight = 0.0f;
    float cachedTargetWidth = 0.0f;
    float lastExactWidth = -1.0f;
    float lastExactContentH = 0.0f;
    float lastExactMinH = 0.0f;
    bool didWrapAtExactWidth = true;
    float unwrappedBlockWidth = 0.0f;
    bool reflowStale = true;
    uint64_t blockContentHash = 0;
};

// Flat paint-list entry in document-space physical pixels, emitted in back-to-front draw order.
struct VisualItem {
    enum class Kind {
        HeadingRule,
        HrLine,
        ListBullet,
        ListNumber,
        TaskBox,
        QuoteCard,
        CalloutHeader,
        CodeBlockCard,
        MathBlockCard,
        MindmapCard,
        FlowchartCard,
        TableFrame,
        TextBoxRef,
    };

    Kind kind = Kind::TextBoxRef;
    D2D1_RECT_F rect{};
    float radius = 0.0f;
    size_t textBoxIndex = 0;
    size_t blockIndex = 0;
    size_t mindmapIndex = 0;
    size_t flowchartIndex = 0;
    int listDepth = 0;
    int quoteDepth = 0;
    CalloutKind callout = CalloutKind::None;
    CalloutFold calloutFold = CalloutFold::None;
    bool calloutCollapsed = false;
    bool calloutHasBody = false;
    uint64_t calloutFoldKey = 0;
    float calloutCardTopY = 0.0f;
    D2D1_RECT_F calloutIconRect{};
    D2D1_RECT_F calloutChevronRect{};
    bool checked = false;
    bool isHeading = false;
    bool isCalloutTitle = false;
    std::wstring label;
    float headerBottomY = 0.0f;
    D2D1_RECT_F copyBtnRect{};
    float copyBtnRadius = 0.0f;
    std::shared_ptr<MathBox> mathBox;
    float mathScale = 1.0f;
    float mathOriginX = 0.0f;
    float mathBaselineY = 0.0f;
    std::vector<float> colXs;
    std::vector<float> rowYs;
    uint32_t lastDrawStamp = 0;

    static VisualItem make(Kind k, D2D1_RECT_F r, float rad = 0.0f, size_t tbIdx = 0) {
        VisualItem v{};
        v.kind = k;
        v.rect = r;
        v.radius = rad;
        v.textBoxIndex = tbIdx;
        return v;
    }
};

struct CopyButtonHit {
    D2D1_RECT_F rect{};
    size_t blockIndex = 0;
};

struct CalloutToggleHit {
    D2D1_RECT_F headerRect{};
    D2D1_RECT_F iconRect{};
    D2D1_RECT_F chevronRect{};
    uint64_t foldKey = 0;
    bool collapsed = false;
};

struct TextPos {
    int box = -1;
    uint32_t pos = 0;
};

bool posLess(const TextPos& a, const TextPos& b) {
    return a.box != b.box ? a.box < b.box : a.pos < b.pos;
}

bool posEqual(const TextPos& a, const TextPos& b) {
    return a.box == b.box && a.pos == b.pos;
}

struct CalloutStyleInfo {
    COLORREF accent;
};

CalloutStyleInfo calloutStyle(CalloutKind kind, bool dark, COLORREF fallbackPrimary) {
    switch (kind) {
    case CalloutKind::Note:
        return {dark ? RGB(0x4D, 0x9B, 0xFF) : RGB(0x08, 0x6D, 0xDD)};
    case CalloutKind::Abstract:
        return {dark ? RGB(0x3B, 0xD6, 0xD1) : RGB(0x00, 0x8F, 0x9C)};
    case CalloutKind::Info:
        return {dark ? RGB(0x4D, 0x9B, 0xFF) : RGB(0x08, 0x6D, 0xDD)};
    case CalloutKind::Todo:
        return {dark ? RGB(0x4D, 0x9B, 0xFF) : RGB(0x08, 0x6D, 0xDD)};
    case CalloutKind::Tip:
        return {dark ? RGB(0x38, 0xD6, 0xC4) : RGB(0x00, 0x96, 0x88)};
    case CalloutKind::Success:
        return {dark ? RGB(0x44, 0xCF, 0x6E) : RGB(0x0D, 0x8A, 0x3E)};
    case CalloutKind::Question:
        return {dark ? RGB(0xE8, 0xB8, 0x38) : RGB(0xB8, 0x7A, 0x00)};
    case CalloutKind::Warning:
        return {dark ? RGB(0xF0, 0x9A, 0x3E) : RGB(0xC9, 0x5E, 0x00)};
    case CalloutKind::Failure:
        return {dark ? RGB(0xFB, 0x5B, 0x62) : RGB(0xD3, 0x2F, 0x43)};
    case CalloutKind::Danger:
        return {dark ? RGB(0xFB, 0x5B, 0x62) : RGB(0xD3, 0x2F, 0x43)};
    case CalloutKind::Bug:
        return {dark ? RGB(0xFB, 0x5B, 0x62) : RGB(0xD3, 0x2F, 0x43)};
    case CalloutKind::Example:
        return {dark ? RGB(0xA8, 0x82, 0xFF) : RGB(0x78, 0x52, 0xEE)};
    case CalloutKind::Quote:
        return {dark ? RGB(0x9E, 0x9E, 0x9E) : RGB(0x6E, 0x77, 0x81)};
    default:
        return {fallbackPrimary};
    }
}

void drawCalloutIcon(
    ID2D1Factory* factory,
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    ID2D1StrokeStyle* stroke,
    CalloutKind kind,
    const D2D1_RECT_F& r,
    float s) {
    if (!rt || !br) return;
    const float sz = std::min(r.right - r.left, r.bottom - r.top);
    if (sz <= 1.0f) return;
    const float ox = r.left + ((r.right - r.left) - sz) * 0.5f;
    const float oy = r.top + ((r.bottom - r.top) - sz) * 0.5f;
    const float sw = std::max(1.2f, std::round(1.55f * s * 2.0f) * 0.5f);
    auto pt = [&](float u, float v) -> D2D1_POINT_2F {
        return makePointF(ox + u * sz, oy + v * sz);
    };
    auto drawClosedPoly = [&](std::initializer_list<D2D1_POINT_2F> pts) {
        if (!factory || pts.size() < 2) return;
        ComPtr<ID2D1PathGeometry> geom;
        if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geom->Open(sink.put())) || !sink) return;
        auto it = pts.begin();
        sink->BeginFigure(*it++, D2D1_FIGURE_BEGIN_HOLLOW);
        for (; it != pts.end(); ++it) sink->AddLine(*it);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (SUCCEEDED(sink->Close())) {
            rt->DrawGeometry(geom.get(), br, sw, stroke);
        }
    };

    switch (kind) {
    case CalloutKind::Note: {
        // Lucide pencil
        drawClosedPoly({pt(0.15f, 0.85f), pt(0.21f, 0.61f), pt(0.68f, 0.14f), pt(0.86f, 0.32f), pt(0.39f, 0.79f)});
        rt->DrawLine(pt(0.58f, 0.24f), pt(0.76f, 0.42f), br, sw, stroke);
        break;
    }
    case CalloutKind::Abstract: {
        // Lucide clipboard-list
        const D2D1_ROUNDED_RECT clip = makeRoundedRect(
            ox + 0.34f * sz, oy + 0.10f * sz, ox + 0.66f * sz, oy + 0.25f * sz, 0.05f * sz);
        rt->DrawRoundedRectangle(&clip, br, sw, stroke);
        if (factory) {
            ComPtr<ID2D1PathGeometry> geom;
            if (SUCCEEDED(factory->CreatePathGeometry(geom.put())) && geom) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(geom->Open(sink.put())) && sink) {
                    sink->BeginFigure(pt(0.34f, 0.18f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(pt(0.20f, 0.18f));
                    sink->AddLine(pt(0.20f, 0.88f));
                    sink->AddLine(pt(0.80f, 0.88f));
                    sink->AddLine(pt(0.80f, 0.18f));
                    sink->AddLine(pt(0.66f, 0.18f));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) {
                        rt->DrawGeometry(geom.get(), br, sw, stroke);
                    }
                }
            }
        }
        rt->DrawLine(pt(0.34f, 0.44f), pt(0.66f, 0.44f), br, sw, stroke);
        rt->DrawLine(pt(0.34f, 0.60f), pt(0.66f, 0.60f), br, sw, stroke);
        rt->DrawLine(pt(0.34f, 0.75f), pt(0.56f, 0.75f), br, sw, stroke);
        break;
    }
    case CalloutKind::Info: {
        // Lucide info
        const D2D1_ELLIPSE ring{pt(0.50f, 0.50f), 0.41f * sz, 0.41f * sz};
        rt->DrawEllipse(&ring, br, sw, stroke);
        rt->DrawLine(pt(0.50f, 0.46f), pt(0.50f, 0.72f), br, sw, stroke);
        const D2D1_ELLIPSE dot{pt(0.50f, 0.29f), 0.06f * sz, 0.06f * sz};
        rt->FillEllipse(&dot, br);
        break;
    }
    case CalloutKind::Todo: {
        // Lucide check-circle-2
        const D2D1_ELLIPSE ring{pt(0.50f, 0.50f), 0.41f * sz, 0.41f * sz};
        rt->DrawEllipse(&ring, br, sw, stroke);
        rt->DrawLine(pt(0.31f, 0.51f), pt(0.45f, 0.65f), br, sw, stroke);
        rt->DrawLine(pt(0.45f, 0.65f), pt(0.71f, 0.37f), br, sw, stroke);
        break;
    }
    case CalloutKind::Tip: {
        // Lucide flame
        if (factory) {
            ComPtr<ID2D1PathGeometry> geom;
            if (SUCCEEDED(factory->CreatePathGeometry(geom.put())) && geom) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(geom->Open(sink.put())) && sink) {
                    sink->BeginFigure(pt(0.50f, 0.90f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{pt(0.76f, 0.90f), pt(0.86f, 0.68f), pt(0.77f, 0.45f)});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{pt(0.71f, 0.30f), pt(0.60f, 0.21f), pt(0.52f, 0.10f)});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{pt(0.50f, 0.25f), pt(0.42f, 0.34f), pt(0.36f, 0.40f)});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{pt(0.34f, 0.32f), pt(0.30f, 0.27f), pt(0.27f, 0.26f)});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{pt(0.18f, 0.44f), pt(0.16f, 0.70f), pt(0.30f, 0.83f)});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{pt(0.36f, 0.88f), pt(0.43f, 0.90f), pt(0.50f, 0.90f)});
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sink->Close())) {
                        rt->DrawGeometry(geom.get(), br, sw, stroke);
                    }
                }
            }
        }
        break;
    }
    case CalloutKind::Success: {
        // Lucide check
        const float boldSw = sw * 1.15f;
        rt->DrawLine(pt(0.16f, 0.54f), pt(0.39f, 0.77f), br, boldSw, stroke);
        rt->DrawLine(pt(0.39f, 0.77f), pt(0.85f, 0.26f), br, boldSw, stroke);
        break;
    }
    case CalloutKind::Question: {
        // Lucide help-circle
        const D2D1_ELLIPSE ring{pt(0.50f, 0.50f), 0.41f * sz, 0.41f * sz};
        rt->DrawEllipse(&ring, br, sw, stroke);
        if (factory) {
            ComPtr<ID2D1PathGeometry> geom;
            if (SUCCEEDED(factory->CreatePathGeometry(geom.put())) && geom) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(geom->Open(sink.put())) && sink) {
                    sink->BeginFigure(pt(0.37f, 0.37f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{pt(0.37f, 0.25f), pt(0.63f, 0.25f), pt(0.63f, 0.38f)});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{pt(0.63f, 0.47f), pt(0.50f, 0.48f), pt(0.50f, 0.57f)});
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) {
                        rt->DrawGeometry(geom.get(), br, sw, stroke);
                    }
                }
            }
        }
        const D2D1_ELLIPSE dot{pt(0.50f, 0.72f), 0.058f * sz, 0.058f * sz};
        rt->FillEllipse(&dot, br);
        break;
    }
    case CalloutKind::Warning: {
        // Lucide alert-triangle
        drawClosedPoly({pt(0.50f, 0.13f), pt(0.89f, 0.84f), pt(0.11f, 0.84f)});
        rt->DrawLine(pt(0.50f, 0.38f), pt(0.50f, 0.58f), br, sw, stroke);
        const D2D1_ELLIPSE dot{pt(0.50f, 0.72f), 0.055f * sz, 0.055f * sz};
        rt->FillEllipse(&dot, br);
        break;
    }
    case CalloutKind::Failure: {
        // Lucide x
        const float boldSw = sw * 1.15f;
        rt->DrawLine(pt(0.22f, 0.22f), pt(0.78f, 0.78f), br, boldSw, stroke);
        rt->DrawLine(pt(0.78f, 0.22f), pt(0.22f, 0.78f), br, boldSw, stroke);
        break;
    }
    case CalloutKind::Danger: {
        // Lucide zap
        drawClosedPoly({
            pt(0.56f, 0.10f), pt(0.18f, 0.55f), pt(0.48f, 0.55f),
            pt(0.44f, 0.90f), pt(0.82f, 0.45f), pt(0.52f, 0.45f)
        });
        break;
    }
    case CalloutKind::Bug: {
        // Lucide bug
        const D2D1_ELLIPSE body{pt(0.50f, 0.59f), 0.22f * sz, 0.27f * sz};
        rt->DrawEllipse(&body, br, sw, stroke);
        const D2D1_ELLIPSE head{pt(0.50f, 0.25f), 0.11f * sz, 0.08f * sz};
        rt->DrawEllipse(&head, br, sw, stroke);
        rt->DrawLine(pt(0.42f, 0.18f), pt(0.32f, 0.09f), br, sw, stroke);
        rt->DrawLine(pt(0.58f, 0.18f), pt(0.68f, 0.09f), br, sw, stroke);
        rt->DrawLine(pt(0.28f, 0.47f), pt(0.13f, 0.41f), br, sw, stroke);
        rt->DrawLine(pt(0.27f, 0.59f), pt(0.10f, 0.59f), br, sw, stroke);
        rt->DrawLine(pt(0.29f, 0.72f), pt(0.14f, 0.79f), br, sw, stroke);
        rt->DrawLine(pt(0.72f, 0.47f), pt(0.87f, 0.41f), br, sw, stroke);
        rt->DrawLine(pt(0.73f, 0.59f), pt(0.90f, 0.59f), br, sw, stroke);
        rt->DrawLine(pt(0.71f, 0.72f), pt(0.86f, 0.79f), br, sw, stroke);
        rt->DrawLine(pt(0.50f, 0.36f), pt(0.50f, 0.85f), br, sw, stroke);
        break;
    }
    case CalloutKind::Example: {
        // Lucide list
        const float dotR = 0.055f * sz;
        for (float vy : {0.26f, 0.50f, 0.74f}) {
            const D2D1_ELLIPSE dot{pt(0.18f, vy), dotR, dotR};
            rt->FillEllipse(&dot, br);
            rt->DrawLine(pt(0.34f, vy), pt(0.86f, vy), br, sw, stroke);
        }
        break;
    }
    case CalloutKind::Quote: {
        // Lucide quote
        auto drawMark = [&](float x0) {
            const D2D1_ROUNDED_RECT box = makeRoundedRect(
                ox + x0 * sz, oy + 0.24f * sz, ox + (x0 + 0.28f) * sz, oy + 0.52f * sz, 0.06f * sz);
            rt->DrawRoundedRectangle(&box, br, sw, stroke);
            if (factory) {
                ComPtr<ID2D1PathGeometry> geom;
                if (SUCCEEDED(factory->CreatePathGeometry(geom.put())) && geom) {
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(geom->Open(sink.put())) && sink) {
                        sink->BeginFigure(pt(x0 + 0.28f, 0.48f), D2D1_FIGURE_BEGIN_HOLLOW);
                        sink->AddBezier(D2D1_BEZIER_SEGMENT{
                            pt(x0 + 0.28f, 0.68f), pt(x0 + 0.18f, 0.76f), pt(x0 + 0.08f, 0.78f)});
                        sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        if (SUCCEEDED(sink->Close())) {
                            rt->DrawGeometry(geom.get(), br, sw, stroke);
                        }
                    }
                }
            }
        };
        drawMark(0.13f);
        drawMark(0.57f);
        break;
    }
    default:
        break;
    }
}

void drawCalloutChevron(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    ID2D1StrokeStyle* stroke,
    const D2D1_RECT_F& r,
    bool collapsed,
    float s) {
    if (!rt || !br) return;
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float arm = std::min(r.right - r.left, r.bottom - r.top) * 0.26f;
    const float sw = std::max(1.3f, std::round(1.65f * s * 2.0f) * 0.5f);
    if (collapsed) {
        // Right-pointing chevron '>'
        rt->DrawLine(makePointF(cx - arm * 0.55f, cy - arm), makePointF(cx + arm * 0.55f, cy), br, sw, stroke);
        rt->DrawLine(makePointF(cx + arm * 0.55f, cy), makePointF(cx - arm * 0.55f, cy + arm), br, sw, stroke);
    } else {
        // Downward chevron 'v'
        rt->DrawLine(makePointF(cx - arm, cy - arm * 0.45f), makePointF(cx, cy + arm * 0.55f), br, sw, stroke);
        rt->DrawLine(makePointF(cx, cy + arm * 0.55f), makePointF(cx + arm, cy - arm * 0.45f), br, sw, stroke);
    }
}

COLORREF mindmapBranchColor(int branchIndex, bool dark, COLORREF fallbackPrimary) {
    static constexpr COLORREF kDarkBranches[] = {
        RGB(0x6C, 0xB4, 0xFF),
        RGB(0x56, 0xD3, 0x99),
        RGB(0xF5, 0xB8, 0x56),
        RGB(0xF6, 0x7D, 0x92),
        RGB(0xB5, 0x92, 0xFF),
        RGB(0x4E, 0xCF, 0xD6),
        RGB(0xF5, 0x98, 0x67),
        RGB(0x98, 0xD4, 0x64),
    };
    static constexpr COLORREF kLightBranches[] = {
        RGB(0x1D, 0x6F, 0xD8),
        RGB(0x14, 0x82, 0x55),
        RGB(0xC0, 0x76, 0x04),
        RGB(0xC9, 0x3A, 0x56),
        RGB(0x76, 0x4B, 0xE8),
        RGB(0x0D, 0x7E, 0x88),
        RGB(0xC6, 0x58, 0x18),
        RGB(0x4C, 0x7D, 0x10),
    };
    if (branchIndex < 0) return fallbackPrimary;
    const size_t idx = static_cast<size_t>(branchIndex) % 8u;
    return dark ? kDarkBranches[idx] : kLightBranches[idx];
}

ComPtr<ID2D1PathGeometry> buildHexagonGeometry(
    ID2D1Factory* factory, float l, float t, float r, float b, float chamfer) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    const float w = r - l;
    const float h = b - t;
    const float c = std::clamp(chamfer, 4.0f, std::min(w * 0.28f, h * 0.5f));
    const float cy = (t + b) * 0.5f;
    sink->BeginFigure(makePointF(l + c, t), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(makePointF(r - c, t));
    sink->AddLine(makePointF(r, cy));
    sink->AddLine(makePointF(r - c, b));
    sink->AddLine(makePointF(l + c, b));
    sink->AddLine(makePointF(l, cy));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

ComPtr<ID2D1PathGeometry> buildCloudGeometry(ID2D1Factory* factory, float l, float t, float r, float b) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    const float w = r - l;
    const float h = b - t;
    const float bulgeY = std::min(h * 0.22f, 8.0f);
    const float bulgeX = std::min(w * 0.10f, 8.0f);
    const float mx = (l + r) * 0.5f;
    const float cy = (t + b) * 0.5f;
    const float qx1 = l + w * 0.25f;
    const float qx3 = l + w * 0.75f;
    sink->BeginFigure(makePointF(l + bulgeX, t + bulgeY * 0.5f), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddBezier({makePointF(qx1 - w * 0.08f, t - bulgeY * 0.55f),
                     makePointF(mx - w * 0.04f, t - bulgeY * 0.55f),
                     makePointF(mx, t + bulgeY * 0.15f)});
    sink->AddBezier({makePointF(mx + w * 0.04f, t - bulgeY * 0.55f),
                     makePointF(qx3 + w * 0.08f, t - bulgeY * 0.55f),
                     makePointF(r - bulgeX, t + bulgeY * 0.5f)});
    sink->AddBezier({makePointF(r + bulgeX * 0.65f, t + h * 0.22f),
                     makePointF(r + bulgeX * 0.65f, b - h * 0.22f),
                     makePointF(r - bulgeX, b - bulgeY * 0.5f)});
    sink->AddBezier({makePointF(qx3 + w * 0.08f, b + bulgeY * 0.55f),
                     makePointF(mx + w * 0.04f, b + bulgeY * 0.55f),
                     makePointF(mx, b - bulgeY * 0.15f)});
    sink->AddBezier({makePointF(mx - w * 0.04f, b + bulgeY * 0.55f),
                     makePointF(qx1 - w * 0.08f, b + bulgeY * 0.55f),
                     makePointF(l + bulgeX, b - bulgeY * 0.5f)});
    sink->AddBezier({makePointF(l - bulgeX * 0.65f, b - h * 0.22f),
                     makePointF(l - bulgeX * 0.65f, t + h * 0.22f),
                     makePointF(l + bulgeX, t + bulgeY * 0.5f)});
    (void)cy;
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

struct MindmapToolbarHit {
    D2D1_RECT_F layoutBtnRect{};
    D2D1_RECT_F zoomOutBtnRect{};
    D2D1_RECT_F zoomPctRect{};
    D2D1_RECT_F zoomInBtnRect{};
    D2D1_RECT_F fitBtnRect{};
};

// Per-mindmap interactive viewport camera, collapse set, cached D2D paths, and toolbar hit rects.
struct MindmapRuntimeState {
    MindmapLayoutMode layoutMode = MindmapLayoutMode::RightTree;
    std::unordered_set<uint32_t> collapsedIds;
    std::wstring lastRootText;
    MindmapLayout layout;
    bool layoutDirty = true;
    std::vector<ComPtr<ID2D1PathGeometry>> edgeGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> nodeGeoms;
    float geomScale = 0.0f;
    bool geomsDirty = true;

    float panX = 0.0f;
    float panY = 0.0f;
    float zoom = 1.0f;
    bool userModifiedView = false;

    size_t blockIndex = 0;
    D2D1_RECT_F cardRect{};
    D2D1_RECT_F headerRect{};
    D2D1_RECT_F canvasRect{};
    float cardRadius = 12.0f;
    float btnRadius = 6.0f;
    MindmapToolbarHit toolbar{};

    uint32_t hoveredNodeId = 0;
    uint32_t hoveredToggleNodeId = 0;
    uint32_t activeNodeId = 0;
    int hoveredBtn = -1;
    bool diagramTileStale = false;
};

ComPtr<ID2D1PathGeometry> buildDiamondGeometry(
    ID2D1Factory* factory, float l, float t, float r, float b) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    const float mx = (l + r) * 0.5f;
    const float my = (t + b) * 0.5f;
    sink->BeginFigure(makePointF(mx, t), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(makePointF(r, my));
    sink->AddLine(makePointF(mx, b));
    sink->AddLine(makePointF(l, my));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

ComPtr<ID2D1PathGeometry> buildSlantedQuadGeometry(
    ID2D1Factory* factory, float l, float t, float r, float b,
    float tlDx, float trDx, float brDx, float blDx) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory || r <= l || b <= t) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    sink->BeginFigure(makePointF(l + tlDx, t), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(makePointF(r + trDx, t));
    sink->AddLine(makePointF(r + brDx, b));
    sink->AddLine(makePointF(l + blDx, b));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

ComPtr<ID2D1PathGeometry> buildArrowheadGeometry(
    ID2D1Factory* factory, FlowPointF tip, FlowPointF dir, float len, float halfW) {
    ComPtr<ID2D1PathGeometry> geom;
    if (!factory) return geom;
    if (FAILED(factory->CreatePathGeometry(geom.put())) || !geom) return {};
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geom->Open(sink.put())) || !sink) return {};
    const float bx = tip.x - dir.x * len;
    const float by = tip.y - dir.y * len;
    const float px = -dir.y * halfW;
    const float py = dir.x * halfW;
    sink->BeginFigure(makePointF(tip.x, tip.y), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(makePointF(bx + px, by + py));
    sink->AddLine(makePointF(bx + dir.x * (len * 0.22f), by + dir.y * (len * 0.22f)));
    sink->AddLine(makePointF(bx - px, by - py));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return geom;
}

// Per-flowchart interactive viewport camera, cached D2D paths, and toolbar hit rects.
struct FlowchartRuntimeState {
    FlowLayout layout;
    bool layoutDirty = true;
    std::string lastSignature;
    std::vector<ComPtr<ID2D1PathGeometry>> subgraphGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> edgeGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> arrowEndGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> arrowStartGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> edgeLabelGeoms;
    std::vector<ComPtr<ID2D1PathGeometry>> nodeGeoms;
    float geomScale = 0.0f;
    bool geomsDirty = true;

    float panX = 0.0f;
    float panY = 0.0f;
    float zoom = 1.0f;
    bool userModifiedView = false;

    size_t blockIndex = 0;
    D2D1_RECT_F cardRect{};
    D2D1_RECT_F headerRect{};
    D2D1_RECT_F canvasRect{};
    float cardRadius = 12.0f;
    float btnRadius = 6.0f;
    MindmapToolbarHit toolbar{};

    int hoveredNodeIdx = -1;
    int activeNodeIdx = -1;
    int hoveredBtn = -1;
    bool diagramTileStale = false;
};

}

// ----------------------------------------------------------------------------
// [SECTION:IMPL_STATE_AND_D2D_RESOURCES] Impl state, D2D/DWrite factory lifecycle, resource pools
// ----------------------------------------------------------------------------

// 64-bit FNV-1a hash used to skip redundant re-parses and verify live sourceProvider freshness.
uint64_t hashUtf8Source(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

struct MarkdownPreview::Impl {
    HWND hwnd = nullptr;
    HINSTANCE instance = nullptr;
    MaterialPalette palette{};
    int baseFontPt = 12;
    ResolvedFonts fonts{};
    bool englishUi = false;
    bool limitLineWidth = true;
    uint64_t sourceHash = 0;
    size_t sourceLen = 0;
    std::string fallbackSourceUtf8;
    std::function<std::string_view()> sourceProvider;
    bool hasParsedSource = false;
    bool astBlocksLoaded = false;
    bool loadingPlaceholder = false;
    ParsedDocument parsed;

    std::string_view resolveSourceUtf8() const {
        if (sourceProvider) {
            const std::string_view live = sourceProvider();
            if (live.size() == sourceLen && hashUtf8Source(live) == sourceHash) {
                return live;
            }
        }
        return fallbackSourceUtf8;
    }
    std::function<void()> scrollCallback;
    std::function<void()> userScrollInputCallback;
    std::function<void(double)> overscrollCallback;
    std::function<void(bool)> scrollMetricsCallback;
    std::function<void(int)> sourceLineCallback;
    std::function<void(std::wstring_view, std::wstring_view)> relativeLinkCallback;
    std::function<void()> frameWakeCallback;

    ComPtr<ID2D1Factory> d2dFactory;
    ComPtr<ID2D1Factory1> d2dFactory1;
    ComPtr<IDWriteFactory> dwriteFactory;
    ComPtr<ID2D1DCRenderTarget> dcTarget;
    ComPtr<ID2D1SolidColorBrush> brush;

    bool hardwareBackendDisabled = false;
    int hwConsecutiveFailures = 0;
    bool isWarpDevice = false;
    bool swapChainFlipModel = false;
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<ID2D1Device> d2dDevice;
    ComPtr<ID2D1DeviceContext> d2dCtx;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID2D1Bitmap1> swapBackBitmap;
    ComPtr<ID2D1SolidColorBrush> gpuBrush;
    ComPtr<ID2D1Bitmap1> readbackTargetBitmap;
    ComPtr<ID2D1Bitmap1> cpuReadStagingBitmap;
    int swapW = 0;
    int swapH = 0;
    COLORREF swapChainBgColor = CLR_INVALID;
    int readbackW = 0;
    int readbackH = 0;

    static constexpr int kTileH = 512;
    static constexpr float kSpatialBinH = 512.0f;
    static constexpr size_t kMaxPreviewTiles = 16;

    enum class RenderLayer {
        Full,
        StaticTile,
        DynamicOverlay,
    };

    struct PreviewTile {
        int tileIndex = -1;
        int widthPx = 0;
        uint64_t contentGen = 0;
        uint64_t lastUsedTick = 0;
        bool dirty = true;
        ComPtr<ID2D1Bitmap1> bitmap;
    };

    std::vector<PreviewTile> tilePool;
    uint64_t tileContentGen = 1;
    uint64_t tileLruTick = 0;
    int scrollDir = 0;

    std::vector<std::vector<uint32_t>> visualBins;
    std::vector<std::vector<uint32_t>> textBoxBins;
    std::vector<uint32_t> frameVisIndices;
    std::vector<DWRITE_HIT_TEST_METRICS> hitMetricsScratch;
    uint32_t drawStampGen = 0;

    ComPtr<ID2D1BitmapBrush> dotGridBrush;
    ID2D1RenderTarget* dotGridOwnerRt = nullptr;
    float cachedDotBaseScale = 0.0f;
    float cachedDotRadius = 0.0f;
    COLORREF cachedDotColor = 0;
    BYTE cachedDotAlpha = 0;
    ComPtr<ID2D1StrokeStyle> dashedStrokeStyle;
    ComPtr<ID2D1StrokeStyle> roundStrokeStyle;
    ComPtr<D2DTextRenderer> textRenderer;
    DibBackbuffer backbuffer;
    bool backbufferValid = false;
    bool backbufferOpaque = false;
    bool requireOpaqueAlpha = false;
    int backbufferW = 0;
    int backbufferH = 0;
    float backbufferScrollY = -1.0f;

    ComPtr<IDWriteTextFormat> listNumFmt;
    ComPtr<IDWriteTextFormat> codeLangFmt;
    ComPtr<IDWriteTextFormat> copyBtnFmt;
    ComPtr<IDWriteTextFormat> mindmapBadgeFmt;
    ComPtr<IDWriteTextFormat> mindmapHintFmt;

    struct TextFormatPoolKey {
        std::wstring family;
        std::wstring fallbackFamily;
        int fontPxTenths = 0;
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
        DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL;
        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING;
        DWRITE_PARAGRAPH_ALIGNMENT paraAlign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR;
        DWRITE_WORD_WRAPPING wrap = DWRITE_WORD_WRAPPING_EMERGENCY_BREAK;
        DWRITE_LINE_SPACING_METHOD lineSpacingMethod = DWRITE_LINE_SPACING_METHOD_DEFAULT;
        int lineSpacingTenths = 0;
        int lineBaselineTenths = 0;
        int tabStopTenths = 0;

        bool operator==(const TextFormatPoolKey& o) const {
            return fontPxTenths == o.fontPxTenths &&
                   weight == o.weight &&
                   style == o.style &&
                   align == o.align &&
                   paraAlign == o.paraAlign &&
                   wrap == o.wrap &&
                   lineSpacingMethod == o.lineSpacingMethod &&
                   lineSpacingTenths == o.lineSpacingTenths &&
                   lineBaselineTenths == o.lineBaselineTenths &&
                   tabStopTenths == o.tabStopTenths &&
                   family == o.family &&
                   fallbackFamily == o.fallbackFamily;
        }
    };
    struct TextFormatPoolEntry {
        TextFormatPoolKey key;
        ComPtr<IDWriteTextFormat> fmt;
        uint64_t lastUsed = 0;
    };
    static constexpr size_t kMaxTextFormatPool = 16;
    std::vector<TextFormatPoolEntry> textFormatPool;
    uint64_t textFormatPoolTick = 0;

    ComPtr<ColorDrawingEffect> sharedLinkEffect;
    ComPtr<ColorDrawingEffect> sharedMutedEffect;
    ComPtr<ColorDrawingEffect> sharedCodeEffect;
    std::array<ComPtr<ColorDrawingEffect>, kCodeTokenCount> sharedTokenEffects;
    struct ScriptEffectEntry {
        uint32_t rgba = 0;
        int shiftTenths = 0;
        bool explicitColor = false;
        ComPtr<ColorDrawingEffect> effect;
    };
    std::vector<ScriptEffectEntry> scriptEffectPool;
    bool sharedEffectsValid = false;
    bool sharedEffectsDark = false;
    COLORREF sharedEffectsPrimary = 0;
    COLORREF sharedEffectsMuted = 0;
    COLORREF sharedEffectsCode = 0;

    struct RoundRectGeomKey {
        int wTenths = 0;
        int hTenths = 0;
        int rTenths = 0;
        uint8_t cornerMask = 0x0F;
        bool operator==(const RoundRectGeomKey& o) const {
            return wTenths == o.wTenths && hTenths == o.hTenths &&
                   rTenths == o.rTenths && cornerMask == o.cornerMask;
        }
    };
    struct RoundRectGeomEntry {
        RoundRectGeomKey key;
        ComPtr<ID2D1PathGeometry> geom;
        uint64_t lastUsed = 0;
    };
    static constexpr size_t kMaxRoundRectGeomPool = 24;
    std::vector<RoundRectGeomEntry> roundRectGeomPool;
    uint64_t roundRectGeomTick = 0;

    std::vector<LaidOutTextBox> textBoxes;
    std::vector<PreparedBlock> preparedBlocks;
    std::vector<VisualItem> visuals;
    std::vector<CopyButtonHit> copyButtons;
    std::vector<CalloutToggleHit> calloutToggles;
    std::unordered_map<uint64_t, bool> calloutFoldOverrides;
    std::vector<MindmapRuntimeState> mindmapStates;
    std::vector<FlowchartRuntimeState> flowchartStates;

    int builtDpi = 0;
    int dpiOverride = 0;
    bool printMode = false;
    int layoutWidthPx = 0;
    int viewHeightPx = 1;
    float contentHeightPx = 0.0f;
    float scrollYPx = 0.0f;
    double savedScrollRatio = -1.0;
    int totalSourceLines = 1;
    std::vector<ScrollAnchor> scrollAnchors;
    uint64_t builtBlocksStyleKey = 0;
    bool suppressScrollCb = false;
    bool blocksDirty = true;
    bool reflowDirty = true;
    bool inLayoutSync = false;
    bool deferLayoutSync = false;
    bool inReflow = false;
    bool interactiveResize = false;
    ResizeAnchor resizeAnchor{};
    bool backfillPending = false;
    size_t backfillNextBlock = 0;
    int backfillWidthPx = 0;
    int backfillHeightPx = 1;
    float exactWindowTopY = 0.0f;
    float exactWindowBotY = 0.0f;
    bool partialVisualsActive = false;
    int lastSbMax = -1;
    int lastSbPage = -1;
    int lastSbPos = -1;

    static constexpr UINT_PTR kSmoothTimerId = 1;
    static constexpr UINT_PTR kCopyFeedbackTimerId = 2;
    static constexpr UINT_PTR kPaintRetryTimerId = 3;
    static constexpr UINT_PTR kLayoutEvictTimerId = 4;
    static constexpr UINT_PTR kBackfillTimerId = 5;
    static constexpr UINT_PTR kSelectionScrollTimerId = 6;
    static constexpr int kMaxPaintRetries = 3;
    int paintRetryCount = 0;
    uint64_t committedPaintSeq = 0;
    int lastPaintedW = 0;
    int lastPaintedH = 0;
    bool lastPaintCommitted = false;
    bool lastPaintFallback = false;
    bool smoothActive = false;
    bool smoothFast = false;
    bool smoothNotify = true;
    double smoothCurrentY = 0.0;
    double smoothTargetY = 0.0;
    LARGE_INTEGER smoothLastTick{};
    LARGE_INTEGER qpcFreq{};
    LONGLONG lastWheelQpc = 0;
    LONGLONG smoothLastStepQpc = 0;
    double cachedRefreshHz = 0.0;
    double accumulatedReflowMs = 0.0;
    UINT cachedFrameIntervalMs = 0;

    bool selecting = false;
    bool movedDuringPress = false;
    POINT pressClientPt{};
    POINT lastSelectClientPt{};
    float selectionEdgeVelocityPxPerSec = 0.0f;
    LONGLONG selectionEdgeLastQpc = 0;
    TextPos selAnchor{};
    TextPos selFocus{};
    std::wstring hoveredHref;
    int hoveredCopyBlock = -1;
    int copiedBlock = -1;
    uint64_t hoveredCalloutToggleKey = 0;

    int activeMindmapBlock = -1;
    int hoveredMindmapIdx = -1;
    int hoveredFlowchartIdx = -1;
    bool trackingMouseLeave = false;
    bool panningMindmap = false;
    bool panningIsFlowchart = false;
    bool movedDuringPan = false;
    size_t panMindmapIdx = 0;
    POINT panStartClientPt{};
    float panStartX = 0.0f;
    float panStartY = 0.0f;
    uint32_t pressedMindmapNodeId = 0;
    int pressedFlowNodeIdx = -1;
    int pressedMindmapSourceLine = -1;

    Impl() {
        QueryPerformanceFrequency(&qpcFreq);
    }

    int currentDpi() const {
        if (dpiOverride > 0) return dpiOverride;
        return std::max(96, px::windowDpi(hwnd));
    }

    double monitorRefreshHz() {
        if (cachedRefreshHz >= 30.0) return cachedRefreshHz;
        cachedRefreshHz = VsyncClock::queryMonitorRefreshHz(hwnd);
        return cachedRefreshHz;
    }

    UINT frameIntervalMs() {
        if (cachedFrameIntervalMs != 0) return cachedFrameIntervalMs;
        const double hz = monitorRefreshHz();
        cachedFrameIntervalMs = std::clamp(static_cast<UINT>(std::lround(1000.0 / hz)), 2u, 33u);
        return cachedFrameIntervalMs;
    }

    float maxScrollPx() const {
        return std::max(0.0f, contentHeightPx - static_cast<float>(viewHeightPx));
    }

    bool initFactories() {
        if (!d2dFactory) {
            HRESULT hr = createD2D1FactoryDynamic(
                D2D1_FACTORY_TYPE_SINGLE_THREADED,
                __uuidof(ID2D1Factory1),
                nullptr,
                reinterpret_cast<void**>(d2dFactory1.put()));
            if (SUCCEEDED(hr) && d2dFactory1) {
                d2dFactory.reset(d2dFactory1.get());
                d2dFactory1->AddRef();
            } else {
                d2dFactory1.reset();
                hr = createD2D1FactoryDynamic(
                    D2D1_FACTORY_TYPE_SINGLE_THREADED,
                    __uuidof(ID2D1Factory),
                    nullptr,
                    reinterpret_cast<void**>(d2dFactory.put()));
                if (FAILED(hr)) return false;
            }
        } else if (!d2dFactory1) {
            d2dFactory->QueryInterface(__uuidof(ID2D1Factory1), reinterpret_cast<void**>(d2dFactory1.put()));
        }
        if (!dashedStrokeStyle && d2dFactory) {
            D2D1_STROKE_STYLE_PROPERTIES props{};
            props.startCap = D2D1_CAP_STYLE_ROUND;
            props.endCap = D2D1_CAP_STYLE_ROUND;
            props.dashCap = D2D1_CAP_STYLE_ROUND;
            props.lineJoin = D2D1_LINE_JOIN_ROUND;
            props.miterLimit = 10.0f;
            props.dashStyle = D2D1_DASH_STYLE_CUSTOM;
            props.dashOffset = 0.0f;
            static constexpr FLOAT kDashes[] = {4.5f, 3.5f};
            d2dFactory->CreateStrokeStyle(&props, kDashes, 2, dashedStrokeStyle.put());
        }
        if (!roundStrokeStyle && d2dFactory) {
            D2D1_STROKE_STYLE_PROPERTIES props{};
            props.startCap = D2D1_CAP_STYLE_ROUND;
            props.endCap = D2D1_CAP_STYLE_ROUND;
            props.dashCap = D2D1_CAP_STYLE_ROUND;
            props.lineJoin = D2D1_LINE_JOIN_ROUND;
            props.miterLimit = 10.0f;
            props.dashStyle = D2D1_DASH_STYLE_SOLID;
            props.dashOffset = 0.0f;
            d2dFactory->CreateStrokeStyle(&props, nullptr, 0, roundStrokeStyle.put());
        }
        if (!dwriteFactory) {
            const HRESULT hr = createDWriteFactoryDynamic(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwriteFactory.put()));
            if (FAILED(hr)) return false;
        }
        if (!textRenderer) {
            textRenderer.reset(new D2DTextRenderer());
        }
        return true;
    }

    void invalidateAllTiles() {
        ++tileContentGen;
        if (tileContentGen == 0) tileContentGen = 1;
    }

    void invalidateTilesForRect(const D2D1_RECT_F& r) {
        const int t0 = std::max(0, static_cast<int>(std::floor((r.top - 4.0f) / static_cast<float>(kTileH))));
        const int t1 = std::max(t0, static_cast<int>(std::floor((r.bottom + 4.0f) / static_cast<float>(kTileH))));
        for (auto& tile : tilePool) {
            if (tile.tileIndex >= t0 && tile.tileIndex <= t1) {
                tile.dirty = true;
            }
        }
    }

    void releaseReadbackBitmaps() {
        readbackTargetBitmap.reset();
        cpuReadStagingBitmap.reset();
        readbackW = 0;
        readbackH = 0;
    }

    void discardHardwareResources() {
        if (d2dCtx && dotGridOwnerRt == d2dCtx.get()) {
            dotGridBrush.reset();
            cachedDotBaseScale = 0.0f;
            dotGridOwnerRt = nullptr;
        }
        tilePool.clear();
        releaseReadbackBitmaps();
        gpuBrush.reset();
        swapBackBitmap.reset();
        if (d2dCtx) {
            d2dCtx->SetTarget(nullptr);
            d2dCtx.reset();
        }
        swapChain.reset();
        d2dDevice.reset();
        dxgiDevice.reset();
        d3dDevice.reset();
        swapW = 0;
        swapH = 0;
        swapChainBgColor = CLR_INVALID;
        swapChainFlipModel = false;
        isWarpDevice = false;
    }

    void discardSoftwareResources() {
        if (dcTarget && dotGridOwnerRt == dcTarget.get()) {
            dotGridBrush.reset();
            cachedDotBaseScale = 0.0f;
            dotGridOwnerRt = nullptr;
        }
        brush.reset();
        dcTarget.reset();
    }

    void discardDeviceResources() {
        discardHardwareResources();
        discardSoftwareResources();
        dotGridBrush.reset();
        cachedDotBaseScale = 0.0f;
        dotGridOwnerRt = nullptr;
        roundRectGeomPool.clear();
    }

    void clearSharedEffects() {
        sharedLinkEffect.reset();
        sharedMutedEffect.reset();
        sharedCodeEffect.reset();
        for (auto& eff : sharedTokenEffects) eff.reset();
        scriptEffectPool.clear();
        sharedEffectsValid = false;
    }

    void ensureSharedEffects() {
        if (sharedEffectsValid &&
            sharedEffectsDark == palette.dark &&
            sharedEffectsPrimary == palette.primary &&
            sharedEffectsMuted == palette.onSurfaceVariant &&
            sharedEffectsCode == palette.syntaxCode) {
            return;
        }
        sharedLinkEffect.reset(new ColorDrawingEffect(toD2dColor(palette.primary)));
        sharedMutedEffect.reset(new ColorDrawingEffect(toD2dColor(palette.onSurfaceVariant)));
        sharedCodeEffect.reset(new ColorDrawingEffect(toD2dColor(palette.syntaxCode)));
        const VsCodePalette vsPal = vscodeCodePalette(palette.dark);
        for (size_t t = 0; t < kCodeTokenCount; ++t) {
            sharedTokenEffects[t].reset(new ColorDrawingEffect(toD2dColor(vsPal.tokens[t])));
        }
        scriptEffectPool.clear();
        sharedEffectsValid = true;
        sharedEffectsDark = palette.dark;
        sharedEffectsPrimary = palette.primary;
        sharedEffectsMuted = palette.onSurfaceVariant;
        sharedEffectsCode = palette.syntaxCode;
    }

    ColorDrawingEffect* getScriptEffect(D2D1_COLOR_F color, float yShift, bool explicitColor) {
        const auto quantByte = [](float v) -> uint32_t {
            return static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(v * 255.0f)), 0, 255));
        };
        const uint32_t rgba = (quantByte(color.r) << 24) | (quantByte(color.g) << 16) |
                              (quantByte(color.b) << 8) | quantByte(color.a);
        const int shiftTenths = static_cast<int>(std::lround(yShift * 10.0f));
        for (const auto& entry : scriptEffectPool) {
            if (entry.rgba == rgba && entry.shiftTenths == shiftTenths &&
                entry.explicitColor == explicitColor && entry.effect) {
                return entry.effect.get();
            }
        }
        ComPtr<ColorDrawingEffect> eff;
        eff.reset(new ColorDrawingEffect(color, yShift, explicitColor));
        ColorDrawingEffect* raw = eff.get();
        if (scriptEffectPool.size() >= 24u) {
            scriptEffectPool.erase(scriptEffectPool.begin());
        }
        scriptEffectPool.push_back({rgba, shiftTenths, explicitColor, std::move(eff)});
        return raw;
    }

    ID2D1PathGeometry* getCachedContinuousRect(
        float w, float h, float radius,
        bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
        if (!d2dFactory || w <= 0.0f || h <= 0.0f) return nullptr;
        const uint8_t mask = static_cast<uint8_t>((roundTL ? 1u : 0u) | (roundTR ? 2u : 0u) |
                                                  (roundBR ? 4u : 0u) | (roundBL ? 8u : 0u));
        const RoundRectGeomKey key{
            static_cast<int>(std::lround(w * 10.0f)),
            static_cast<int>(std::lround(h * 10.0f)),
            static_cast<int>(std::lround(radius * 10.0f)),
            mask,
        };
        if (key.wTenths <= 0 || key.hTenths <= 0) return nullptr;
        ++roundRectGeomTick;
        for (auto& entry : roundRectGeomPool) {
            if (entry.key == key && entry.geom) {
                entry.lastUsed = roundRectGeomTick;
                return entry.geom.get();
            }
        }
        auto geom = buildContinuousRectGeometry(
            d2dFactory.get(), 0.0f, 0.0f,
            static_cast<float>(key.wTenths) * 0.1f,
            static_cast<float>(key.hTenths) * 0.1f,
            static_cast<float>(key.rTenths) * 0.1f,
            roundTL, roundTR, roundBR, roundBL);
        if (!geom) return nullptr;
        ID2D1PathGeometry* raw = geom.get();
        if (roundRectGeomPool.size() >= kMaxRoundRectGeomPool) {
            auto oldest = std::min_element(roundRectGeomPool.begin(), roundRectGeomPool.end(),
                [](const RoundRectGeomEntry& a, const RoundRectGeomEntry& b) { return a.lastUsed < b.lastUsed; });
            *oldest = {key, std::move(geom), roundRectGeomTick};
        } else {
            roundRectGeomPool.push_back({key, std::move(geom), roundRectGeomTick});
        }
        return raw;
    }

    void fillContinuousRectCached(
        ID2D1RenderTarget* rt, ID2D1Brush* br,
        float l, float t, float r, float b, float radius,
        bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
        if (!rt || !br || r <= l || b <= t) return;
        if (ID2D1PathGeometry* geom = getCachedContinuousRect(r - l, b - t, radius, roundTL, roundTR, roundBR, roundBL)) {
            D2D1_MATRIX_3X2_F savedMat{};
            rt->GetTransform(&savedMat);
            D2D1_MATRIX_3X2_F trans = savedMat;
            trans._31 += l * savedMat._11 + t * savedMat._21;
            trans._32 += l * savedMat._12 + t * savedMat._22;
            rt->SetTransform(trans);
            rt->FillGeometry(geom, br);
            rt->SetTransform(savedMat);
        } else {
            const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, radius);
            rt->FillRoundedRectangle(&rr, br);
        }
    }

    void drawContinuousRectCached(
        ID2D1RenderTarget* rt, ID2D1Brush* br,
        float l, float t, float r, float b, float radius, float strokeWidth,
        bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
        if (!rt || !br || r <= l || b <= t || strokeWidth <= 0.0f) return;
        if (ID2D1PathGeometry* geom = getCachedContinuousRect(r - l, b - t, radius, roundTL, roundTR, roundBR, roundBL)) {
            D2D1_MATRIX_3X2_F savedMat{};
            rt->GetTransform(&savedMat);
            D2D1_MATRIX_3X2_F trans = savedMat;
            trans._31 += l * savedMat._11 + t * savedMat._21;
            trans._32 += l * savedMat._12 + t * savedMat._22;
            rt->SetTransform(trans);
            rt->DrawGeometry(geom, br, strokeWidth);
            rt->SetTransform(savedMat);
        } else {
            const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, radius);
            rt->DrawRoundedRectangle(&rr, br, strokeWidth);
        }
    }

    // Win32: binds a 96-DPI software ID2D1DCRenderTarget so D2D coordinates map 1:1 to physical DIB pixels.
    // Used by PDF raster export and as a fallback when D3D11/DXGI hardware resources are unavailable.
    bool ensureDeviceResources() {
        if (!initFactories()) return false;
        if (dcTarget && brush) return true;

        D2D1_RENDER_TARGET_PROPERTIES props{};
        props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
        props.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
        props.dpiX = 96.0f;
        props.dpiY = 96.0f;
        props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
        props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;

        HRESULT hr = d2dFactory->CreateDCRenderTarget(&props, dcTarget.put());
        if (FAILED(hr) || !dcTarget) return false;

        dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);

        hr = dcTarget->CreateSolidColorBrush(toD2dColor(palette.onSurface), brush.put());
        if (FAILED(hr)) {
            discardSoftwareResources();
            return false;
        }
        return true;
    }

    bool bindSwapChainBackBuffer(int curW, int curH) {
        if (!swapChain || !d2dCtx) return false;
        ComPtr<IDXGISurface> dxgiSurface;
        if (FAILED(swapChain->GetBuffer(0, __uuidof(IDXGISurface),
                reinterpret_cast<void**>(dxgiSurface.put()))) || !dxgiSurface) {
            return false;
        }
        D2D1_BITMAP_PROPERTIES1 bp{};
        bp.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
        bp.dpiX = 96.0f;
        bp.dpiY = 96.0f;
        bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        if (FAILED(d2dCtx->CreateBitmapFromDxgiSurface(dxgiSurface.get(), &bp, swapBackBitmap.put())) ||
            !swapBackBitmap) {
            return false;
        }
        swapW = curW;
        swapH = curH;
        return true;
    }

    // Hardware D3D11 + Direct2D 1.1 + DXGI Flip-Model SwapChain (DXGI_ALPHA_MODE_IGNORE for Acrylic).
    bool ensureHardwareResources(int curW, int curH, bool needSwapChain = true) {
        if (printMode || !hwnd || curW <= 0 || curH <= 0 || hardwareBackendDisabled) return false;
        if (!initFactories() || !d2dFactory1) return false;

        if (!d3dDevice || !dxgiDevice || !d2dDevice || !d2dCtx || !gpuBrush) {
            discardHardwareResources();
            SharedDxDevice dx{};
            if (!createSharedDxDevice(dx, d2dFactory1.get(), true)) {
                // Allow caller's consecutive-failure backoff (3 retries) to handle transient GPU TDR.
                return false;
            }
            d3dDevice = std::move(dx.d3dDevice);
            dxgiDevice = std::move(dx.dxgiDevice);
            d2dDevice = std::move(dx.d2dDevice);
            isWarpDevice = dx.isWarp;

            if (FAILED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d2dCtx.put())) || !d2dCtx) {
                discardHardwareResources();
                return false;
            }
            d2dCtx->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
            d2dCtx->SetDpi(96.0f, 96.0f);
            d2dCtx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            d2dCtx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);

            if (FAILED(d2dCtx->CreateSolidColorBrush(toD2dColor(palette.onSurface), gpuBrush.put())) || !gpuBrush) {
                discardHardwareResources();
                return false;
            }
        }

        if (!needSwapChain) {
            return true;
        }

        if (!swapChain) {
            ComPtr<IDXGIAdapter> adapter;
            if (FAILED(dxgiDevice->GetAdapter(adapter.put())) || !adapter) {
                discardHardwareResources();
                return false;
            }
            ComPtr<IDXGIFactory2> factory2;
            if (FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(factory2.put()))) ||
                !factory2) {
                discardHardwareResources();
                return false;
            }

            struct SwapCfg {
                DXGI_SWAP_EFFECT effect;
                DXGI_SCALING scaling;
                bool flip;
            };
            static constexpr SwapCfg kCfgs[] = {
                {DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_SCALING_NONE, true},
                {DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_SCALING_STRETCH, true},
                {DXGI_SWAP_EFFECT_DISCARD, DXGI_SCALING_STRETCH, false},
            };
            for (const auto& cfg : kCfgs) {
                DXGI_SWAP_CHAIN_DESC1 desc{};
                desc.Width = static_cast<UINT>(curW);
                desc.Height = static_cast<UINT>(curH);
                desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                desc.Stereo = FALSE;
                desc.SampleDesc.Count = 1;
                desc.SampleDesc.Quality = 0;
                desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                desc.BufferCount = 2;
                desc.Scaling = cfg.scaling;
                desc.SwapEffect = cfg.effect;
                desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
                desc.Flags = 0;
                ComPtr<IDXGISwapChain1> sc;
                if (SUCCEEDED(factory2->CreateSwapChainForHwnd(
                        d3dDevice.get(), hwnd, &desc, nullptr, nullptr, sc.put())) && sc) {
                    swapChain = std::move(sc);
                    swapChainFlipModel = cfg.flip;
                    break;
                }
            }
            if (!swapChain) {
                discardHardwareResources();
                return false;
            }
            if (!bindSwapChainBackBuffer(curW, curH)) {
                discardHardwareResources();
                return false;
            }
            swapChainBgColor = CLR_INVALID;
            syncSwapChainBackgroundColor();
        } else if (swapW != curW || swapH != curH || !swapBackBitmap) {
            // Release all D2D references to the swap chain buffer before ResizeBuffers.
            d2dCtx->SetTarget(nullptr);
            swapBackBitmap.reset();
            const HRESULT rhr = swapChain->ResizeBuffers(
                0, static_cast<UINT>(curW), static_cast<UINT>(curH), DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(rhr) || !bindSwapChainBackBuffer(curW, curH)) {
                discardHardwareResources();
                return false;
            }
            syncSwapChainBackgroundColor();
        } else {
            syncSwapChainBackgroundColor();
        }
        return true;
    }

    void syncSwapChainBackgroundColor() {
        if (!swapChain) return;
        if (swapChainBgColor == palette.cardBg) return;
        const DXGI_RGBA dxgiBg{
            static_cast<float>(GetRValue(palette.cardBg)) / 255.0f,
            static_cast<float>(GetGValue(palette.cardBg)) / 255.0f,
            static_cast<float>(GetBValue(palette.cardBg)) / 255.0f,
            1.0f
        };
        if (SUCCEEDED(swapChain->SetBackgroundColor(&dxgiBg))) {
            swapChainBgColor = palette.cardBg;
        }
    }

    bool ensureReadbackTargetBitmap(int curW, int curH) {
        if (!d2dCtx || curW <= 0 || curH <= 0) return false;
        const bool oversized = !interactiveResize &&
            ((readbackW > 512 && curW * 3 < readbackW * 2) ||
             (readbackH > 512 && curH * 3 < readbackH * 2));
        if (readbackTargetBitmap && curW <= readbackW && curH <= readbackH && !oversized) {
            return true;
        }
        releaseReadbackBitmaps();

        const int capW = std::max(64, (curW + 63) & ~63);
        const int capH = std::max(64, (curH + 63) & ~63);
        const D2D1_SIZE_U sz{static_cast<UINT32>(capW), static_cast<UINT32>(capH)};
        D2D1_BITMAP_PROPERTIES1 targetProps{};
        targetProps.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
        targetProps.dpiX = 96.0f;
        targetProps.dpiY = 96.0f;
        targetProps.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
        if (FAILED(d2dCtx->CreateBitmap(sz, nullptr, 0, &targetProps, readbackTargetBitmap.put())) ||
            !readbackTargetBitmap) {
            releaseReadbackBitmaps();
            return false;
        }
        readbackW = capW;
        readbackH = capH;
        return true;
    }

    bool ensureReadbackBitmaps(int curW, int curH) {
        if (!ensureReadbackTargetBitmap(curW, curH)) return false;
        if (cpuReadStagingBitmap) {
            const D2D1_SIZE_U curSz = cpuReadStagingBitmap->GetPixelSize();
            if (static_cast<int>(curSz.width) == readbackW &&
                static_cast<int>(curSz.height) == readbackH) {
                return true;
            }
            cpuReadStagingBitmap.reset();
        }
        const D2D1_SIZE_U sz{static_cast<UINT32>(readbackW), static_cast<UINT32>(readbackH)};
        D2D1_BITMAP_PROPERTIES1 cpuProps{};
        cpuProps.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
        cpuProps.dpiX = 96.0f;
        cpuProps.dpiY = 96.0f;
        cpuProps.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        if (FAILED(d2dCtx->CreateBitmap(sz, nullptr, 0, &cpuProps, cpuReadStagingBitmap.put())) ||
            !cpuReadStagingBitmap) {
            releaseReadbackBitmaps();
            return false;
        }
        return true;
    }

    const wchar_t* bodyEnFont() const {
        return fonts.en.empty() ? px::systemDefaultFontFamily() : fonts.en.c_str();
    }
    const wchar_t* bodyZhFont() const {
        return fonts.zh.empty() ? px::systemDefaultFontFamily() : fonts.zh.c_str();
    }
    const wchar_t* monoCodeFont() const {
        return fonts.code.empty() ? defaultCodeFontFamily() : fonts.code.c_str();
    }

    // ----------------------------------------------------------------------------
    // [SECTION:DWRITE_TEXT_LAYOUT_AND_EVICTION] Pooled TextFormat, layout builders, offscreen eviction
    // ----------------------------------------------------------------------------

    // Perf: pools up to kMaxTextFormatPool (16) LRU IDWriteTextFormat objects quantized to 0.1 px.
    ComPtr<IDWriteTextFormat> createTextFormat(
        const wchar_t* family,
        float fontPx,
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
        bool attachCjkFallback = false,
        DWRITE_WORD_WRAPPING wrap = DWRITE_WORD_WRAPPING_EMERGENCY_BREAK,
        DWRITE_PARAGRAPH_ALIGNMENT paraAlign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
        DWRITE_LINE_SPACING_METHOD lineSpacingMethod = DWRITE_LINE_SPACING_METHOD_DEFAULT,
        float lineSpacingPx = 0.0f,
        float lineBaselinePx = 0.0f,
        float tabStopPx = 0.0f,
        bool allowPool = true) {
        ComPtr<IDWriteTextFormat> fmt;
        if (!dwriteFactory) return fmt;

        const bool usePool = allowPool && (lineSpacingMethod != DWRITE_LINE_SPACING_METHOD_PROPORTIONAL);
        const int fontPxTenths = std::max(1, static_cast<int>(std::lround(fontPx * 10.0f)));
        const int lsTenths = (lineSpacingMethod == DWRITE_LINE_SPACING_METHOD_UNIFORM)
            ? static_cast<int>(std::lround(lineSpacingPx * 10.0f)) : 0;
        const int lbTenths = (lineSpacingMethod == DWRITE_LINE_SPACING_METHOD_UNIFORM)
            ? static_cast<int>(std::lround(lineBaselinePx * 10.0f)) : 0;
        const int tabTenths = (tabStopPx > 0.0f) ? static_cast<int>(std::lround(tabStopPx * 10.0f)) : 0;

        TextFormatPoolKey key{};
        if (usePool) {
            key.family = family ? family : L"";
            key.fallbackFamily = attachCjkFallback ? bodyZhFont() : L"";
            key.fontPxTenths = fontPxTenths;
            key.weight = weight;
            key.style = style;
            key.align = align;
            key.paraAlign = paraAlign;
            key.wrap = wrap;
            key.lineSpacingMethod = lineSpacingMethod;
            key.lineSpacingTenths = lsTenths;
            key.lineBaselineTenths = lbTenths;
            key.tabStopTenths = tabTenths;
            ++textFormatPoolTick;
            for (auto& entry : textFormatPool) {
                if (entry.key == key && entry.fmt) {
                    entry.lastUsed = textFormatPoolTick;
                    return entry.fmt;
                }
            }
        }

        const float createPx = usePool ? (static_cast<float>(fontPxTenths) * 0.1f) : fontPx;
        HRESULT hr = dwriteFactory->CreateTextFormat(
            family,
            nullptr,
            weight,
            style,
            DWRITE_FONT_STRETCH_NORMAL,
            createPx,
            px::systemDefaultLocaleName(),
            fmt.put());
        if (FAILED(hr) || !fmt) return fmt;
        fmt->SetWordWrapping(wrap);
        fmt->SetTextAlignment(align);
        if (paraAlign != DWRITE_PARAGRAPH_ALIGNMENT_NEAR) {
            fmt->SetParagraphAlignment(paraAlign);
        }
        if (lineSpacingMethod == DWRITE_LINE_SPACING_METHOD_UNIFORM && lsTenths > 0) {
            fmt->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM,
                static_cast<float>(lsTenths) * 0.1f, static_cast<float>(lbTenths) * 0.1f);
        }
        if (tabTenths > 0) {
            fmt->SetIncrementalTabStop(static_cast<float>(tabTenths) * 0.1f);
        }
        if (attachCjkFallback) {
            applyFontFallback(dwriteFactory.get(), fmt.get(), bodyZhFont());
        }
        if (usePool) {
            if (textFormatPool.size() >= kMaxTextFormatPool) {
                auto oldest = std::min_element(textFormatPool.begin(), textFormatPool.end(),
                    [](const TextFormatPoolEntry& a, const TextFormatPoolEntry& b) { return a.lastUsed < b.lastUsed; });
                *oldest = {std::move(key), fmt, textFormatPoolTick};
            } else {
                textFormatPool.push_back({std::move(key), fmt, textFormatPoolTick});
            }
        }
        return fmt;
    }

    // Builds an IDWriteTextLayout for rich inline runs; switches to proportional line spacing when
    // tall inline math is present so tall formulas expand line height instead of clipping vertically.
    bool buildRichTextLayoutInto(
        LaidOutTextBox& box,
        const std::vector<RichSpanStyle>& spanStyles,
        const std::vector<InlineAttachment>& inlineObjects) {
        if (!dwriteFactory) return false;
        ensureSharedEffects();

        const wchar_t* bodyFont = bodyEnFont();
        const wchar_t* zhFont = bodyZhFont();
        const wchar_t* monoFont = monoCodeFont();
        const D2D1_COLOR_F linkColor = toD2dColor(palette.primary);
        const D2D1_COLOR_F mutedColor = toD2dColor(palette.onSurfaceVariant);

        ComPtr<IDWriteTextFormat> fmt;
        if (!box.hasTallInlineMath) {
            fmt = createTextFormat(
                bodyFont,
                box.fontPx,
                box.defaultBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                box.defaultItalic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                box.textAlign,
                true,
                DWRITE_WORD_WRAPPING_EMERGENCY_BREAK,
                DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                DWRITE_LINE_SPACING_METHOD_UNIFORM,
                box.fmtLineSpacingPx,
                box.fmtLineBaselinePx,
                0.0f,
                true);
        } else {
            fmt = createTextFormat(
                bodyFont,
                box.fontPx,
                box.defaultBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                box.defaultItalic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                box.textAlign,
                true,
                DWRITE_WORD_WRAPPING_EMERGENCY_BREAK,
                DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                DWRITE_LINE_SPACING_METHOD_DEFAULT,
                0.0f,
                0.0f,
                0.0f,
                false);
            if (fmt) {
                float natH = box.fontPx * 1.32f;
                {
                    ComPtr<IDWriteTextLayout> refLayout;
                    if (SUCCEEDED(dwriteFactory->CreateTextLayout(
                            L"Ag\u4E2D", 3, fmt.get(), 1000.0f, 1000.0f, refLayout.put())) && refLayout) {
                        applyMixedScriptFonts(refLayout.get(), L"Ag\u4E2D", 0, bodyFont, zhFont);
                        DWRITE_TEXT_METRICS rtm{};
                        if (SUCCEEDED(refLayout->GetMetrics(&rtm)) && rtm.height > 0.0f) {
                            natH = rtm.height;
                        }
                    }
                }
                const float propFactor = std::clamp(box.fmtLineSpacingPx / std::max(1.0f, natH), 1.0f, 1.55f);
                ComPtr<IDWriteTextFormat3> fmt3;
                ComPtr<IDWriteTextFormat2> fmt2;
                if (SUCCEEDED(fmt->QueryInterface(__uuidof(IDWriteTextFormat3), reinterpret_cast<void**>(fmt3.put()))) && fmt3) {
                    DWRITE_LINE_SPACING sp{};
                    sp.method = DWRITE_LINE_SPACING_METHOD_PROPORTIONAL;
                    sp.height = propFactor;
                    sp.baseline = 1.0f;
                    sp.leadingBefore = 0.5f;
                    sp.fontLineGapUsage = DWRITE_FONT_LINE_GAP_USAGE_DEFAULT;
                    fmt3->SetLineSpacing(&sp);
                } else if (SUCCEEDED(fmt->QueryInterface(__uuidof(IDWriteTextFormat2), reinterpret_cast<void**>(fmt2.put()))) && fmt2) {
                    DWRITE_LINE_SPACING sp{};
                    sp.method = DWRITE_LINE_SPACING_METHOD_PROPORTIONAL;
                    sp.height = propFactor;
                    sp.baseline = 1.0f;
                    sp.leadingBefore = 0.5f;
                    sp.fontLineGapUsage = DWRITE_FONT_LINE_GAP_USAGE_DEFAULT;
                    fmt2->SetLineSpacing(&sp);
                } else {
                    fmt->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, propFactor, 1.0f);
                }
            }
        }
        if (!fmt) return false;

        const float initMaxW = (box.hasMeasuredOnce && box.width > 0.0f) ? box.width : 1000.0f;
        const HRESULT hr = dwriteFactory->CreateTextLayout(
            box.displayText.c_str(),
            static_cast<UINT32>(box.displayText.size()),
            fmt.get(),
            initMaxW,
            200000.0f,
            box.layout.put());
        if (FAILED(hr) || !box.layout) return false;

        applyMixedScriptFonts(box.layout.get(), box.displayText, 0, bodyFont, zhFont);

        for (const auto& sp : spanStyles) {
            const DWRITE_TEXT_RANGE range{sp.start, sp.len};
            if (sp.wrappedCode) {
                box.layout->SetFontFamilyName(monoFont, range);
                applyMixedScriptFonts(box.layout.get(),
                    std::wstring_view(box.displayText).substr(sp.start, sp.len),
                    sp.start, monoFont, zhFont);
                box.layout->SetFontSize(sp.scriptPos != 0 ? (box.codeFontPx * 0.72f) : box.codeFontPx, range);
                box.layout->SetDrawingEffect(sp.link ? sharedLinkEffect.get() : sharedCodeEffect.get(), range);
            } else if (sp.scriptPos != 0) {
                box.layout->SetFontSize(box.fontPx * 0.72f, range);
            }
            if (sp.bold) box.layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, range);
            if (sp.italic) box.layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
            if (sp.strike) box.layout->SetStrikethrough(TRUE, range);
            if (sp.link || sp.underline) {
                box.layout->SetUnderline(TRUE, range);
            }
            if (sp.scriptPos != 0) {
                const float yShift = (sp.scriptPos > 0) ? (-box.fontPx * 0.28f) : (box.fontPx * 0.14f);
                if (sp.link) {
                    box.layout->SetDrawingEffect(getScriptEffect(linkColor, yShift, true), range);
                } else if (sp.muted) {
                    box.layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
                    box.layout->SetDrawingEffect(getScriptEffect(mutedColor, yShift, true), range);
                } else if (!sp.wrappedCode) {
                    box.layout->SetDrawingEffect(getScriptEffect(box.defaultColor, yShift, false), range);
                }
            } else if (sp.link) {
                box.layout->SetDrawingEffect(sharedLinkEffect.get(), range);
            } else if (sp.muted) {
                box.layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
                box.layout->SetDrawingEffect(sharedMutedEffect.get(), range);
            }
        }

        for (const auto& ia : inlineObjects) {
            box.layout->SetInlineObject(ia.obj.get(), DWRITE_TEXT_RANGE{ia.pos, 1});
        }
        if (box.hasMeasuredOnce && box.width > 0.0f) {
            box.lastMaxWidth = box.width;
        }
        return true;
    }

    // Builds a syntax-highlighted monospace IDWriteTextLayout using shared per-token drawing effects.
    bool buildCodeBlockLayoutInto(
        LaidOutTextBox& box,
        std::string_view codeUtf8,
        const std::string& normLang) {
        if (!dwriteFactory) return false;
        ensureSharedEffects();

        const wchar_t* cFont = monoCodeFont();
        const wchar_t* zFont = bodyZhFont();
        auto fmt = createTextFormat(
            cFont,
            box.codeFontPx,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            true,
            DWRITE_WORD_WRAPPING_EMERGENCY_BREAK,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
            DWRITE_LINE_SPACING_METHOD_UNIFORM,
            box.fmtLineSpacingPx,
            box.fmtLineBaselinePx,
            box.codeFontPx * 2.4f,
            true);
        if (!fmt) return false;

        const float initMaxW = (box.hasMeasuredOnce && box.width > 0.0f) ? box.width : 1000.0f;
        if (FAILED(dwriteFactory->CreateTextLayout(
                box.displayText.c_str(),
                static_cast<UINT32>(box.displayText.size()),
                fmt.get(),
                initMaxW,
                200000.0f,
                box.layout.put())) || !box.layout) {
            return false;
        }

        applyMixedScriptFonts(box.layout.get(), box.displayText, 0, cFont, zFont);
        if (!box.hasCachedCodeTokens) {
            if (!normLang.empty() && normLang != "text") {
                box.cachedCodeTokens = tokenizeCodeForUtf16(codeUtf8, normLang);
            }
            box.hasCachedCodeTokens = true;
        }
        if (!box.cachedCodeTokens.empty()) {
            const uint32_t maxLen = static_cast<uint32_t>(box.displayText.size());
            for (const auto& sp : box.cachedCodeTokens) {
                if (sp.start >= maxLen || sp.length == 0) continue;
                const uint32_t clampedLen = std::min(sp.length, maxLen - sp.start);
                const DWRITE_TEXT_RANGE range{sp.start, clampedLen};
                const size_t ti = static_cast<size_t>(sp.token);
                if (sp.token != CodeToken::Plain && ti < kCodeTokenCount && sharedTokenEffects[ti]) {
                    box.layout->SetDrawingEffect(sharedTokenEffects[ti].get(), range);
                }
                if (sp.token == CodeToken::Comment) {
                    box.layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
                }
            }
        }
        if (box.hasMeasuredOnce && box.width > 0.0f) {
            box.lastMaxWidth = box.width;
        }
        return true;
    }

    bool ensureTextBoxLayout(LaidOutTextBox& tb) {
        if (tb.layout) return true;
        if (tb.isMathBlock || !tb.canEvict) return false;
        if (tb.isCodeBlock) {
            const std::string utf8 = tb.hasCachedCodeTokens ? std::string{} : wideToUtf8Simple(tb.displayText);
            return buildCodeBlockLayoutInto(tb, utf8, tb.codeLangNorm);
        }
        return buildRichTextLayoutInto(tb, tb.spanStyles, tb.inlineObjects);
    }

    static constexpr size_t kLargeDocBlockThreshold = 160u;

    void scheduleLayoutEviction() {
        if (printMode || preparedBlocks.size() <= kLargeDocBlockThreshold || !hwnd || !IsWindow(hwnd)) return;
        if (smoothActive || selecting || panningMindmap || interactiveResize || backfillPending) return;
        SetTimer(hwnd, kLayoutEvictTimerId, 1500, nullptr);
    }

    // Perf: for large docs (>160 blocks), drops offscreen TextLayouts and pill path geometries outside
    // [-6*vh, +8*vh] on a 1500 ms idle-scroll debounce timer; rebuilt lazily using cached code tokens.
    void evictOffscreenLayouts() {
        if (printMode || preparedBlocks.size() <= kLargeDocBlockThreshold) return;
        if (smoothActive || selecting || panningMindmap || interactiveResize || backfillPending) return;
        const float vh = static_cast<float>(std::max(1, viewHeightPx));
        const float keepTop = scrollYPx - 6.0f * vh;
        const float keepBot = scrollYPx + 8.0f * vh;
        for (auto& tb : textBoxes) {
            if (!tb.canEvict || !tb.layout || !tb.hasMeasuredOnce) continue;
            const float tbTop = tb.hasHitRect ? tb.hitRect.top : tb.y;
            const float tbBot = tb.hasHitRect ? tb.hitRect.bottom : (tb.y + tb.height);
            if (tbBot < keepTop || tbTop > keepBot) {
                tb.layout.reset();
                for (auto& ia : tb.inlineObjects) {
                    if (!ia.obj) continue;
                    ComPtr<CodePillInlineObject> pill;
                    if (SUCCEEDED(ia.obj->QueryInterface(IID_MoyingCodePill, reinterpret_cast<void**>(pill.put()))) && pill) {
                        pill->releaseCachedGeometries();
                    }
                }
            }
        }
    }

    struct MathBoxCacheKey {
        std::wstring latex;
        int fontPxTenths = 0;
        bool displayStyle = false;
        bool operator==(const MathBoxCacheKey& o) const {
            return fontPxTenths == o.fontPxTenths && displayStyle == o.displayStyle && latex == o.latex;
        }
    };
    struct MathBoxCacheHash {
        size_t operator()(const MathBoxCacheKey& k) const {
            size_t h = std::hash<std::wstring>{}(k.latex);
            h ^= static_cast<size_t>(k.fontPxTenths) * 0x9e3779b9u + (h << 6) + (h >> 2);
            h ^= (k.displayStyle ? 0x517cc1b7u : 0u) + (h << 6) + (h >> 2);
            return h;
        }
    };
    using MathBoxCache = std::unordered_map<MathBoxCacheKey, std::shared_ptr<MathBox>, MathBoxCacheHash>;

    std::shared_ptr<MathBox> getOrLayoutMath(
        const std::wstring& latex,
        float fontPx,
        bool displayStyle,
        float scale,
        MathBoxCache* cache) {
        if (!dwriteFactory) return nullptr;
        const int tenths = static_cast<int>(std::round(fontPx * 10.0f));
        if (cache) {
            MathBoxCacheKey key{latex, tenths, displayStyle};
            if (auto it = cache->find(key); it != cache->end()) {
                return it->second;
            }
            auto box = layoutLatexMath(latex, dwriteFactory.get(), static_cast<float>(tenths) * 0.1f, displayStyle, scale, &fonts);
            cache->emplace(std::move(key), box);
            return box;
        }
        return layoutLatexMath(latex, dwriteFactory.get(), fontPx, displayStyle, scale, &fonts);
    }

    // Builds a LaidOutTextBox from inline runs, choosing atomic CodePillInlineObject for short single-line
    // code spans and wrap-capable wrappedCodeSpans backdrops for long or multiline code spans.
    size_t buildRichTextBox(
        const std::vector<InlineRun>& runs,
        float fontPx,
        float lineSpacingPx,
        float lineBaselinePx,
        float pillHeightPx,
        float pillRadiusPx,
        float codeFontPx,
        float scale,
        D2D1_COLOR_F defaultColor,
        bool defaultBold,
        bool defaultItalic,
        DWRITE_TEXT_ALIGNMENT align,
        bool isTableCell,
        bool sameRowNext,
        bool isTableRowEnd,
        MathBoxCache* mathCache = nullptr,
        bool largeDoc = false,
        size_t* atomicPillBudget = nullptr) {

        LaidOutTextBox box{};
        box.minLineHeight = lineSpacingPx;
        box.firstLineBaseline = lineBaselinePx;
        box.textAlign = align;
        box.defaultColor = defaultColor;
        box.isTableCell = isTableCell;
        box.sameRowNext = sameRowNext;
        box.isTableRowEnd = isTableRowEnd;
        box.fontPx = fontPx;
        box.codeFontPx = codeFontPx;
        box.fmtLineSpacingPx = lineSpacingPx;
        box.fmtLineBaselinePx = lineBaselinePx;
        box.defaultBold = defaultBold;
        box.defaultItalic = defaultItalic;

        const wchar_t* zhFont = bodyZhFont();
        const wchar_t* monoFont = monoCodeFont();

        const float padX = std::round(fontPx * 0.42f);
        const float marginX = std::round(fontPx * 0.15f);
        const float borderW = std::max(1.0f, std::round(0.85f * scale));
        const float innerBaseline = pillHeightPx * 0.5f + 0.355f * codeFontPx;
        const float pillBaseline = pillHeightPx * 0.5f + 0.355f * fontPx;
        const float maxAtomicPillW = isTableCell ? (135.0f * scale) : (320.0f * scale);
        const size_t maxAtomicChars = isTableCell ? 18u : 42u;

        const D2D1_COLOR_F pillBg = toD2dColor(palette.codeSurface);
        const D2D1_COLOR_F pillBorder = toD2dColor(palette.outlineVariant, palette.dark ? 0.45f : 0.58f);
        const D2D1_COLOR_F pillFg = toD2dColor(palette.syntaxCode);
        const D2D1_COLOR_F linkColor = toD2dColor(palette.primary);
        const D2D1_COLOR_F mutedColor = toD2dColor(palette.onSurfaceVariant);

        bool blockHasInlineCode = false;
        for (const auto& cr : runs) {
            if (cr.code && !cr.text.empty()) {
                blockHasInlineCode = true;
                break;
            }
        }
        ComPtr<IDWriteTextFormat> codeFmt;
        if (blockHasInlineCode) {
            codeFmt = createTextFormat(monoFont, codeFontPx, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING, true, DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        std::vector<RichSpanStyle> spanStyles;
        std::vector<InlineAttachment> inlineObjects;
        bool hasTallInlineMath = false;

        for (const auto& r : runs) {
            if (r.text.empty()) continue;

            if (r.math && dwriteFactory) {
                auto mbox = getOrLayoutMath(r.text, fontPx * 1.04f, r.mathDisplay, scale, mathCache);
                if (mbox) {
                    if (mbox->height() > lineSpacingPx * 0.94f || mbox->ascent > lineBaselinePx * 0.94f) {
                        hasTallInlineMath = true;
                    }
                    const float mathPadX = std::max(1.5f * scale, fontPx * 0.12f);
                    const uint32_t pos = static_cast<uint32_t>(box.displayText.size());
                    box.displayText.push_back(kInlineObjectChar);
                    const std::wstring copyTex = (r.mathDisplay ? L"$$" : L"$") + r.text + (r.mathDisplay ? L"$$" : L"$");
                    box.inlineReplacements.push_back({pos, copyTex, 0.0f, 4.0f * scale});
                    if (r.link && !r.href.empty()) {
                        box.links.push_back({pos, 1, r.href});
                    }
                    const D2D1_COLOR_F mathColor = r.link ? linkColor : (r.muted ? mutedColor : defaultColor);
                    const float strikeOff = fontPx * 0.30f;
                    const float underlineOff = std::max(fontPx * 0.14f, mbox->descent * 0.85f);
                    const float ruleThick = std::max(1.0f, fontPx * 0.062f);
                    ComPtr<IDWriteInlineObject> mobj;
                    mobj.reset(new MathInlineObject(
                        std::move(mbox), mathPadX, mathColor,
                        r.strike, r.link || r.underline, strikeOff, underlineOff, ruleThick));
                    inlineObjects.push_back({pos, std::move(mobj)});
                    continue;
                }
            }

            const bool hasPillBudget = !atomicPillBudget || (*atomicPillBudget > 0u);
            const bool canTryAtomicPill = r.code && codeFmt && dwriteFactory && hasPillBudget &&
                r.text.size() <= maxAtomicChars && r.text.find(L'\n') == std::wstring::npos;

            if (canTryAtomicPill) {
                if (atomicPillBudget) --(*atomicPillBudget);
                ComPtr<IDWriteTextLayout> innerLayout;
                const HRESULT hr = dwriteFactory->CreateTextLayout(
                    r.text.c_str(),
                    static_cast<UINT32>(r.text.size()),
                    codeFmt.get(),
                    20000.0f,
                    pillHeightPx,
                    innerLayout.put());
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(hr) && innerLayout) {
                    applyMixedScriptFonts(innerLayout.get(), r.text, 0, monoFont, zhFont);
                }
                if (SUCCEEDED(hr) && innerLayout && SUCCEEDED(innerLayout->GetMetrics(&tm)) &&
                    (tm.widthIncludingTrailingWhitespace + (padX + marginX) * 2.0f) <= maxAtomicPillW) {
                    innerLayout->SetMaxWidth(tm.widthIncludingTrailingWhitespace + 2.0f);
                    innerLayout->SetMaxHeight(pillHeightPx);
                    innerLayout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, pillHeightPx, innerBaseline);
                    const DWRITE_TEXT_RANGE fullRange{0, static_cast<UINT32>(r.text.size())};
                    if (r.bold || defaultBold) innerLayout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, fullRange);
                    if (r.strike) innerLayout->SetStrikethrough(TRUE, fullRange);
                    if (r.link || r.underline) innerLayout->SetUnderline(TRUE, fullRange);

                    const uint32_t pos = static_cast<uint32_t>(box.displayText.size());
                    box.displayText.push_back(kInlineObjectChar);
                    box.inlineReplacements.push_back({pos, r.text, marginX, pillRadiusPx});
                    if (r.link && !r.href.empty()) {
                        box.links.push_back({pos, 1, r.href});
                    }

                    ComPtr<IDWriteInlineObject> pill;
                    pill.reset(new CodePillInlineObject(
                        std::move(innerLayout),
                        tm.widthIncludingTrailingWhitespace,
                        pillHeightPx,
                        pillBaseline,
                        pillRadiusPx,
                        padX,
                        marginX,
                        borderW,
                        pillBg,
                        pillBorder,
                        r.link ? linkColor : pillFg));
                    inlineObjects.push_back({pos, std::move(pill)});
                    continue;
                }
            }

            if (r.code) {
                const uint32_t start = static_cast<uint32_t>(box.displayText.size());
                box.displayText += r.text;
                const uint32_t len = static_cast<uint32_t>(r.text.size());
                spanStyles.push_back({start, len, r.bold || defaultBold, false, r.strike, r.link, false,
                    false, r.underline, r.scriptPos, true});
                box.wrappedCodeSpans.push_back({start, len, pillHeightPx, pillRadiusPx});
                if (r.link && !r.href.empty()) {
                    box.links.push_back({start, len, r.href});
                }
                continue;
            }

            const uint32_t start = static_cast<uint32_t>(box.displayText.size());
            box.displayText += r.text;
            const uint32_t len = static_cast<uint32_t>(r.text.size());
            spanStyles.push_back({start, len, r.bold || defaultBold, r.italic || defaultItalic, r.strike,
                r.link, r.muted, r.highlight, r.underline, r.scriptPos, false});
            if (r.highlight) {
                box.wrappedHighlightSpans.push_back({start, len, std::round(4.0f * scale)});
            }
            if (r.link && !r.href.empty()) {
                box.links.push_back({start, len, r.href});
            }
        }

        box.hasTallInlineMath = hasTallInlineMath;
        box.explicitLineCount = countExplicitLines(box.displayText);
        if (largeDoc && !printMode) {
            // Defer DirectWrite TextLayout creation for large documents until the block enters
            // the visible viewport window or incremental background backfill processes it.
            size_t weightedChars = 0;
            for (wchar_t ch : box.displayText) {
                weightedChars += (ch >= 0x2E80) ? 2u : 1u;
            }
            const size_t charsPerLine = isTableCell ? 22u : 72u;
            const size_t estWrapped = std::max<size_t>(
                std::max<size_t>(1u, box.explicitLineCount),
                (weightedChars + charsPerLine - 1u) / charsPerLine);
            box.height = std::max(box.minLineHeight, box.minLineHeight * static_cast<float>(estWrapped));
            box.canEvict = true;
            box.spanStyles = std::move(spanStyles);
            box.inlineObjects = std::move(inlineObjects);
        } else if (dwriteFactory) {
            buildRichTextLayoutInto(box, spanStyles, inlineObjects);
        }

        const size_t idx = textBoxes.size();
        textBoxes.push_back(std::move(box));
        return idx;
    }

    struct CellWidthMetrics {
        float minW = 48.0f;
        float idealW = 64.0f;
    };

    static CellWidthMetrics estimateCellWidthsFast(std::wstring_view text, float fontPx, float scale) {
        CellWidthMetrics out{44.0f * scale, 56.0f * scale};
        if (text.empty()) return out;
        float curLineW = 0.0f;
        float maxLineW = 0.0f;
        float curTokW = 0.0f;
        float maxTokW = 44.0f * scale;
        for (wchar_t ch : text) {
            if (ch == L'\n') {
                maxLineW = std::max(maxLineW, curLineW);
                maxTokW = std::max(maxTokW, std::min(curTokW, 110.0f * scale));
                curLineW = 0.0f;
                curTokW = 0.0f;
                continue;
            }
            const float cw = (ch >= 0x2E80) ? (fontPx * 1.0f) : (fontPx * 0.56f);
            curLineW += cw;
            if (ch == L' ' || ch == L'\t' || ch >= 0x3000) {
                maxTokW = std::max(maxTokW, std::min(curTokW, 110.0f * scale));
                curTokW = 0.0f;
            } else {
                curTokW += cw;
            }
        }
        maxLineW = std::max(maxLineW, curLineW);
        maxTokW = std::max(maxTokW, std::min(curTokW, 110.0f * scale));
        out.minW = std::clamp(maxTokW, 44.0f * scale, 120.0f * scale);
        out.idealW = std::max(out.minW, maxLineW);
        return out;
    }

    void ensurePreparedBlockBuilt(PreparedBlock& b, float baseFontPx, float s) {
        switch (b.kind) {
        case BlockKind::MathBlock:
            if (!b.mathBuilt) {
                b.mathBox = getOrLayoutMath(b.mathLatex, baseFontPx * 1.18f, true, s, nullptr);
                if (b.textBoxIndex < textBoxes.size()) {
                    textBoxes[b.textBoxIndex].minLineHeight = b.mathBox
                        ? b.mathBox->height()
                        : std::ceil(baseFontPx * 1.72f);
                }
                b.mathBuilt = true;
            }
            break;
        case BlockKind::MindmapBlock:
            if (!b.mindmapLayoutsBuilt) {
                prepareMindmapNodeLayouts(b, baseFontPx, s);
                b.mindmapLayoutsBuilt = true;
                if (b.mindmapIndex < mindmapStates.size()) {
                    auto& st = mindmapStates[b.mindmapIndex];
                    for (auto it = st.collapsedIds.begin(); it != st.collapsedIds.end();) {
                        if (b.mindmapNodeSizes.find(*it) == b.mindmapNodeSizes.end()) {
                            it = st.collapsedIds.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    st.layoutDirty = true;
                }
            }
            break;
        case BlockKind::FlowchartBlock:
            if (!b.flowchartLayoutsBuilt) {
                prepareFlowchartLayouts(b, baseFontPx, s);
                b.flowchartLayoutsBuilt = true;
                if (b.flowchartIndex < flowchartStates.size()) {
                    flowchartStates[b.flowchartIndex].layoutDirty = true;
                }
            }
            break;
        default:
            break;
        }
    }

    // Estimates table cell minimum (longest unbreakable token) and ideal (single-line) widths in px.
    CellWidthMetrics measureCellWidths(
        const TableCellAst& cell,
        float fontPx,
        float codeFontPx,
        float scale,
        MathBoxCache* mathCache = nullptr) {
        CellWidthMetrics out{48.0f * scale, 56.0f * scale};
        if (!dwriteFactory) return out;
        const wchar_t* bodyFont = bodyEnFont();
        const wchar_t* zhFont = bodyZhFont();
        const wchar_t* monoFont = monoCodeFont();
        const float padX = std::round(fontPx * 0.42f);
        const float marginX = std::round(fontPx * 0.15f);

        auto bodyFmt = createTextFormat(bodyFont, fontPx,
            cell.isHeader ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true, DWRITE_WORD_WRAPPING_NO_WRAP);
        bool cellHasInlineCode = false;
        for (const auto& cr : cell.runs) {
            if (cr.code && !cr.text.empty()) {
                cellHasInlineCode = true;
                break;
            }
        }
        ComPtr<IDWriteTextFormat> codeFmt;
        if (cellHasInlineCode) {
            codeFmt = createTextFormat(monoFont, codeFontPx,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true,
                DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        auto measurePiece = [&](std::wstring_view piece, IDWriteTextFormat* fmt, const wchar_t* primaryFam) -> float {
            if (piece.empty() || !fmt) return 0.0f;
            ComPtr<IDWriteTextLayout> tl;
            if (SUCCEEDED(dwriteFactory->CreateTextLayout(piece.data(), static_cast<UINT32>(piece.size()),
                    fmt, 20000.0f, 200.0f, tl.put())) && tl) {
                applyMixedScriptFonts(tl.get(), piece, 0, primaryFam, zhFont);
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) return tm.widthIncludingTrailingWhitespace;
            }
            return 0.0f;
        };

        float curLineW = 0.0f;
        float maxLineW = 0.0f;
        float maxTokenW = 48.0f * scale;

        for (const auto& r : cell.runs) {
            if (r.text.empty()) continue;
            if (r.math) {
                auto mbox = getOrLayoutMath(r.text, fontPx * 1.04f, r.mathDisplay, scale, mathCache);
                const float mw = mbox ? (mbox->width + fontPx * 0.3f) : (fontPx * 2.0f);
                curLineW += mw;
                maxTokenW = std::max(maxTokenW, std::min(mw, 120.0f * scale));
                continue;
            }

            IDWriteTextFormat* fmt = r.code ? codeFmt.get() : bodyFmt.get();
            const wchar_t* primaryFam = r.code ? monoFont : bodyFont;
            size_t start = 0;
            while (start <= r.text.size()) {
                const size_t nl = r.text.find(L'\n', start);
                const std::wstring_view seg = (nl == std::wstring::npos)
                    ? std::wstring_view(r.text).substr(start)
                    : std::wstring_view(r.text).substr(start, nl - start);
                if (!seg.empty()) {
                    const float sw = measurePiece(seg, fmt, primaryFam);
                    curLineW += sw + (r.code && seg.size() <= 18 ? (padX + marginX) * 2.0f : 0.0f);
                    size_t ws = 0;
                    while (ws < seg.size()) {
                        while (ws < seg.size() && (seg[ws] == L' ' || seg[ws] == L'\t')) ++ws;
                        size_t we = ws;
                        while (we < seg.size() && seg[we] != L' ' && seg[we] != L'\t' && seg[we] < 0x3000) ++we;
                        if (we > ws) {
                            const float tw = measurePiece(seg.substr(ws, std::min<size_t>(we - ws, 16)), fmt, primaryFam);
                            maxTokenW = std::max(maxTokenW, std::min(tw, 110.0f * scale));
                            ws = we;
                        } else if (ws < seg.size()) {
                            ++ws;
                        }
                    }
                }
                if (nl == std::wstring::npos) break;
                maxLineW = std::max(maxLineW, curLineW);
                curLineW = 0.0f;
                start = nl + 1;
            }
        }
        maxLineW = std::max(maxLineW, curLineW);
        out.minW = std::clamp(maxTokenW, 44.0f * scale, 120.0f * scale);
        out.idealW = std::max(out.minW, maxLineW);
        return out;
    }

    // ----------------------------------------------------------------------------
    // [SECTION:BLOCK_PREBUILD_PIPELINE] Width-independent block prebuild (rebuildBlocks)
    // ----------------------------------------------------------------------------

    static void hashCombineU64(uint64_t& h, uint64_t v) noexcept {
        h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    }

    static void hashCombineBytes(uint64_t& h, const void* data, size_t bytes) noexcept {
        const auto* p = static_cast<const unsigned char*>(data);
        uint64_t fnv = 14695981039346656037ULL;
        for (size_t i = 0; i < bytes; ++i) {
            fnv ^= p[i];
            fnv *= 1099511628211ULL;
        }
        hashCombineU64(h, fnv);
    }

    static void hashCombineWstr(uint64_t& h, std::wstring_view ws) noexcept {
        hashCombineU64(h, static_cast<uint64_t>(ws.size()));
        if (!ws.empty()) {
            hashCombineBytes(h, ws.data(), ws.size() * sizeof(wchar_t));
        }
    }

    static void hashCombineStr(uint64_t& h, std::string_view s) noexcept {
        hashCombineU64(h, static_cast<uint64_t>(s.size()));
        if (!s.empty()) {
            hashCombineBytes(h, s.data(), s.size());
        }
    }

    static void hashInlineRuns(uint64_t& h, const std::vector<InlineRun>& runs) noexcept {
        hashCombineU64(h, static_cast<uint64_t>(runs.size()));
        for (const auto& r : runs) {
            hashCombineWstr(h, r.text);
            const uint64_t flags =
                (static_cast<uint64_t>(r.bold) << 0) |
                (static_cast<uint64_t>(r.italic) << 1) |
                (static_cast<uint64_t>(r.strike) << 2) |
                (static_cast<uint64_t>(r.code) << 3) |
                (static_cast<uint64_t>(r.math) << 4) |
                (static_cast<uint64_t>(r.mathDisplay) << 5) |
                (static_cast<uint64_t>(r.link) << 6) |
                (static_cast<uint64_t>(r.muted) << 7) |
                (static_cast<uint64_t>(r.highlight) << 8) |
                (static_cast<uint64_t>(r.underline) << 9) |
                (static_cast<uint64_t>(static_cast<unsigned char>(r.scriptPos)) << 10);
            hashCombineU64(h, flags);
            if (!r.href.empty()) hashCombineWstr(h, r.href);
        }
    }

    uint64_t computeBlocksStyleKey(int dpi, bool largeDoc) const noexcept {
        uint64_t h = 0x517cc1b727220a95ULL;
        hashCombineU64(h, static_cast<uint64_t>(dpi));
        hashCombineU64(h, static_cast<uint64_t>(std::clamp(baseFontPt, 9, 22)));
        hashCombineU64(h, static_cast<uint64_t>(palette.dark ? 1 : 0));
        hashCombineU64(h, static_cast<uint64_t>(palette.onSurface));
        hashCombineU64(h, static_cast<uint64_t>(palette.onSurfaceVariant));
        hashCombineU64(h, static_cast<uint64_t>(palette.primary));
        hashCombineU64(h, static_cast<uint64_t>(palette.secondary));
        hashCombineU64(h, static_cast<uint64_t>(palette.tertiary));
        hashCombineU64(h, static_cast<uint64_t>(palette.codeSurface));
        hashCombineU64(h, static_cast<uint64_t>(palette.cardBg));
        hashCombineU64(h, static_cast<uint64_t>(palette.outlineVariant));
        hashCombineU64(h, static_cast<uint64_t>(palette.selectionBg));
        hashCombineWstr(h, fonts.zh);
        hashCombineWstr(h, fonts.en);
        hashCombineWstr(h, fonts.code);
        hashCombineWstr(h, fonts.math);
        hashCombineU64(h, static_cast<uint64_t>(englishUi ? 1 : 0));
        hashCombineU64(h, static_cast<uint64_t>(largeDoc ? 1 : 0));
        hashCombineU64(h, static_cast<uint64_t>(printMode ? 1 : 0));
        return h;
    }

    static uint64_t computeBlockAstHash(const BlockAst& b, const ParsedDocument& doc) noexcept {
        uint64_t h = 0x9e3779b97f4a7c15ULL;
        hashCombineU64(h, static_cast<uint64_t>(b.kind));
        hashCombineU64(h, static_cast<uint64_t>(b.headingLevel));
        hashCombineU64(h, static_cast<uint64_t>(b.calloutKind));
        hashCombineU64(h, static_cast<uint64_t>(b.calloutFold));
        hashCombineU64(h, static_cast<uint64_t>(b.calloutQuoteId));
        hashCombineU64(h, b.calloutFoldKey);
        hashCombineU64(h, static_cast<uint64_t>(b.blankLines));
        hashCombineU64(h, static_cast<uint64_t>(b.quoteDepth));
        hashCombineU64(h, static_cast<uint64_t>(b.quoteIds.size()));
        for (const uint32_t qid : b.quoteIds) {
            hashCombineU64(h, qid);
            if (auto it = doc.quoteCallouts.find(qid); it != doc.quoteCallouts.end()) {
                hashCombineU64(h, static_cast<uint64_t>(it->second.kind));
                hashCombineU64(h, static_cast<uint64_t>(it->second.fold));
                hashCombineU64(h, it->second.foldKey);
            }
            if (auto it = doc.quoteOuterListDepth.find(qid); it != doc.quoteOuterListDepth.end()) {
                hashCombineU64(h, static_cast<uint64_t>(it->second));
            }
        }
        hashCombineU64(h, static_cast<uint64_t>(b.listDepth));
        hashCombineU64(h, static_cast<uint64_t>(b.isListItemStart ? 1 : 0));
        hashCombineU64(h, static_cast<uint64_t>(b.listOrdered ? 1 : 0));
        hashCombineU64(h, static_cast<uint64_t>(b.listIndex));
        hashCombineU64(h, static_cast<uint64_t>(b.isTask ? 1 : 0));
        hashCombineU64(h, static_cast<uint64_t>(b.taskChecked ? 1 : 0));

        switch (b.kind) {
        case BlockKind::Heading:
        case BlockKind::CalloutHeader:
        case BlockKind::Paragraph:
            hashInlineRuns(h, b.runs);
            break;
        case BlockKind::CodeBlock:
            hashCombineStr(h, b.codeLangUtf8);
            hashCombineWstr(h, b.codeLangDisplay);
            hashCombineStr(h, b.codeUtf8);
            break;
        case BlockKind::MathBlock:
            hashCombineWstr(h, b.mathLatex);
            break;
        case BlockKind::MindmapBlock:
            hashCombineWstr(h, b.codeText);
            hashCombineU64(h, static_cast<uint64_t>(b.mindmap.valid ? 1 : 0));
            hashCombineU64(h, static_cast<uint64_t>(b.sourceStartLine));
            break;
        case BlockKind::FlowchartBlock:
            hashCombineWstr(h, b.codeText);
            hashCombineU64(h, static_cast<uint64_t>(b.flowchart.valid ? 1 : 0));
            hashCombineU64(h, static_cast<uint64_t>(b.sourceStartLine));
            break;
        case BlockKind::Table:
            hashCombineU64(h, static_cast<uint64_t>(b.tableCols));
            hashCombineU64(h, static_cast<uint64_t>(b.tableRows.size()));
            for (const auto& row : b.tableRows) {
                hashCombineU64(h, static_cast<uint64_t>(row.isHeader ? 1 : 0));
                hashCombineU64(h, static_cast<uint64_t>(row.cells.size()));
                for (const auto& cell : row.cells) {
                    hashCombineU64(h, static_cast<uint64_t>(cell.isHeader ? 1 : 0));
                    hashCombineU64(h, static_cast<uint64_t>(cell.align));
                    hashInlineRuns(h, cell.runs);
                }
            }
            break;
        case BlockKind::Hr:
        case BlockKind::BlankSpacer:
            break;
        }
        return h;
    }

    // Stage 1 layout: builds DPI-scaled text boxes, math boxes, diagram layouts, and table column
    // width metrics independently of viewport width, reusing unchanged PreparedBlocks by content hash.
    // Invariant: frees parsed.blocks upon completion (astBlocksLoaded = false); later rebuilds
    // lazily re-parse from resolveSourceUtf8() if needed.
    void rebuildBlocks() {
        blocksDirty = false;
        reflowDirty = true;
        backfillPending = false;
        backfillNextBlock = 0;
        partialVisualsActive = false;
        resizeAnchor = {};
        if (hwnd && IsWindow(hwnd)) {
            KillTimer(hwnd, kBackfillTimerId);
        }
        lastSbMax = -1;
        lastSbPage = -1;
        lastSbPos = -1;
        visuals.clear();
        copyButtons.clear();
        calloutToggles.clear();
        visualBins.clear();
        textBoxBins.clear();
        invalidateAllTiles();

        if (loadingPlaceholder) {
            builtDpi = currentDpi();
            builtBlocksStyleKey = 0;
            textBoxes.clear();
            preparedBlocks.clear();
            mindmapStates.clear();
            flowchartStates.clear();
            activeMindmapBlock = -1;
            scrollAnchors.clear();
            return;
        }

        if (!astBlocksLoaded && parsed.blocks.empty()) {
            const std::string_view src = resolveSourceUtf8();
            if (!src.empty()) {
                parsed = parseMarkdownDoc(src, englishUi);
                astBlocksLoaded = !parsed.blocks.empty();
            }
        }
        totalSourceLines = std::max(1, parsed.totalSourceLines);

        if (parsed.blocks.empty()) {
            builtDpi = currentDpi();
            builtBlocksStyleKey = 0;
            textBoxes.clear();
            preparedBlocks.clear();
            mindmapStates.clear();
            flowchartStates.clear();
            activeMindmapBlock = -1;
            scrollAnchors.clear();
            std::vector<BlockAst>().swap(parsed.blocks);
            astBlocksLoaded = false;
            return;
        }

        if (!initFactories()) return;

        const int dpi = currentDpi();
        const bool largeDoc = !printMode && parsed.blocks.size() > kLargeDocBlockThreshold;
        const uint64_t nextStyleKey = computeBlocksStyleKey(dpi, largeDoc);
        const bool canReuseOld = !printMode && !preparedBlocks.empty() && builtBlocksStyleKey == nextStyleKey;

        std::vector<PreparedBlock> oldPrepared = std::move(preparedBlocks);
        std::vector<LaidOutTextBox> oldBoxes = std::move(textBoxes);
        std::vector<MindmapRuntimeState> oldMindmapStates = std::move(mindmapStates);
        std::vector<FlowchartRuntimeState> oldFlowchartStates = std::move(flowchartStates);
        const int prevActiveMindmapOldIdx = activeMindmapBlock;
        activeMindmapBlock = -1;

        preparedBlocks.clear();
        textBoxes.clear();
        mindmapStates.clear();
        flowchartStates.clear();

        builtDpi = dpi;
        builtBlocksStyleKey = nextStyleKey;
        const float s = dpi / 96.0f;
        const float baseFontPx = std::clamp(baseFontPt, 9, 22) * (dpi / 72.0f);
        const float bodyLineSpacing = std::ceil(baseFontPx * 1.72f);
        const float bodyLineBaseline = std::round(bodyLineSpacing * 0.72f);
        const float unifiedCodeFontPx = baseFontPx * 0.88f;
        const float unifiedPillHeight = std::ceil(baseFontPx * 1.42f);
        const float unifiedPillRadius = std::clamp(std::round(unifiedPillHeight * 0.24f), 4.0f * s, 6.0f * s);

        listNumFmt = createTextFormat(bodyEnFont(), baseFontPx,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, true,
            DWRITE_WORD_WRAPPING_NO_WRAP);

        codeLangFmt = createTextFormat(bodyEnFont(), std::max(10.5f * s, baseFontPx * 0.74f),
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true,
            DWRITE_WORD_WRAPPING_NO_WRAP, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        copyBtnFmt = createTextFormat(englishUi ? bodyEnFont() : bodyZhFont(), std::max(10.0f * s, baseFontPx * 0.72f),
            DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true,
            DWRITE_WORD_WRAPPING_NO_WRAP, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        mindmapBadgeFmt = createTextFormat(bodyEnFont(), std::max(9.0f * s, baseFontPx * 0.68f),
            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true,
            DWRITE_WORD_WRAPPING_NO_WRAP, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        mindmapHintFmt = createTextFormat(englishUi ? bodyEnFont() : bodyZhFont(), std::max(9.5f * s, baseFontPx * 0.68f),
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true,
            DWRITE_WORD_WRAPPING_NO_WRAP, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        const VsCodePalette vsPal = vscodeCodePalette(palette.dark);
        ensureSharedEffects();

        std::unordered_map<uint64_t, std::vector<size_t>> oldByHash;
        std::vector<bool> oldUsed;
        std::vector<bool> oldMmUsed(oldMindmapStates.size(), false);
        std::vector<bool> oldFlowUsed(oldFlowchartStates.size(), false);
        if (canReuseOld) {
            oldUsed.assign(oldPrepared.size(), false);
            oldByHash.reserve(oldPrepared.size());
            // Push in reverse so pop_back() consumes matching blocks in forward document order.
            for (size_t idx = oldPrepared.size(); idx-- > 0;) {
                oldByHash[oldPrepared[idx].blockContentHash].push_back(idx);
            }
        } else {
            oldPrepared.clear();
            oldBoxes.clear();
        }

        preparedBlocks.reserve(parsed.blocks.size());
        MathBoxCache mathBoxCache;
        size_t atomicPillBudget = largeDoc ? 96u : 0u;
        size_t* atomicPillBudgetPtr = largeDoc ? &atomicPillBudget : nullptr;
        size_t mindmapCount = 0;
        size_t flowchartCount = 0;

        for (size_t newBlockIdx = 0; newBlockIdx < parsed.blocks.size(); ++newBlockIdx) {
            const auto& b = parsed.blocks[newBlockIdx];
            const uint64_t blkHash = computeBlockAstHash(b, parsed);

            if (canReuseOld) {
                auto itPool = oldByHash.find(blkHash);
                if (itPool != oldByHash.end()) {
                    size_t matchedOldIdx = static_cast<size_t>(-1);
                    while (!itPool->second.empty()) {
                        const size_t cand = itPool->second.back();
                        itPool->second.pop_back();
                        if (!oldUsed[cand] && oldPrepared[cand].kind == b.kind) {
                            matchedOldIdx = cand;
                            break;
                        }
                    }
                    if (matchedOldIdx != static_cast<size_t>(-1)) {
                        oldUsed[matchedOldIdx] = true;
                        PreparedBlock reused = std::move(oldPrepared[matchedOldIdx]);
                        reused.sourceStartLine = b.sourceStartLine;
                        reused.sourceEndLine = b.sourceEndLine;
                        reused.codeBodyStartLine = b.codeBodyStartLine;
                        reused.blockContentHash = blkHash;

                        if (reused.kind == BlockKind::Heading ||
                            reused.kind == BlockKind::CalloutHeader ||
                            reused.kind == BlockKind::Paragraph ||
                            reused.kind == BlockKind::CodeBlock ||
                            reused.kind == BlockKind::MathBlock) {
                            if (reused.textBoxIndex < oldBoxes.size()) {
                                const size_t newTbIdx = textBoxes.size();
                                textBoxes.push_back(std::move(oldBoxes[reused.textBoxIndex]));
                                reused.textBoxIndex = newTbIdx;
                            }
                        } else if (reused.kind == BlockKind::MindmapBlock) {
                            const size_t newMmIdx = mindmapCount++;
                            if (reused.textBoxIndex < oldBoxes.size()) {
                                const size_t newTbIdx = textBoxes.size();
                                textBoxes.push_back(std::move(oldBoxes[reused.textBoxIndex]));
                                reused.textBoxIndex = newTbIdx;
                            }
                            if (reused.mindmapIndex < oldMindmapStates.size() && !oldMmUsed[reused.mindmapIndex]) {
                                oldMmUsed[reused.mindmapIndex] = true;
                                MindmapRuntimeState st = std::move(oldMindmapStates[reused.mindmapIndex]);
                                st.blockIndex = newBlockIdx;
                                st.hoveredNodeId = 0;
                                st.hoveredToggleNodeId = 0;
                                st.hoveredBtn = -1;
                                st.diagramTileStale = false;
                                mindmapStates.push_back(std::move(st));
                            } else {
                                MindmapRuntimeState st{};
                                st.blockIndex = newBlockIdx;
                                st.lastRootText = reused.mindmap.root.text;
                                st.layoutDirty = true;
                                mindmapStates.push_back(std::move(st));
                            }
                            reused.mindmapIndex = newMmIdx;
                            if (static_cast<int>(matchedOldIdx) == prevActiveMindmapOldIdx) {
                                activeMindmapBlock = static_cast<int>(newBlockIdx);
                            }
                        } else if (reused.kind == BlockKind::FlowchartBlock) {
                            const size_t newFcIdx = flowchartCount++;
                            if (reused.textBoxIndex < oldBoxes.size()) {
                                const size_t newTbIdx = textBoxes.size();
                                textBoxes.push_back(std::move(oldBoxes[reused.textBoxIndex]));
                                reused.textBoxIndex = newTbIdx;
                            }
                            if (reused.flowchartIndex < oldFlowchartStates.size() && !oldFlowUsed[reused.flowchartIndex]) {
                                oldFlowUsed[reused.flowchartIndex] = true;
                                FlowchartRuntimeState st = std::move(oldFlowchartStates[reused.flowchartIndex]);
                                st.blockIndex = newBlockIdx;
                                st.hoveredNodeIdx = -1;
                                st.hoveredBtn = -1;
                                st.diagramTileStale = false;
                                flowchartStates.push_back(std::move(st));
                            } else {
                                FlowchartRuntimeState st{};
                                st.blockIndex = newBlockIdx;
                                st.layoutDirty = true;
                                flowchartStates.push_back(std::move(st));
                            }
                            reused.flowchartIndex = newFcIdx;
                            if (static_cast<int>(matchedOldIdx) == prevActiveMindmapOldIdx) {
                                activeMindmapBlock = static_cast<int>(newBlockIdx);
                            }
                        } else if (reused.kind == BlockKind::Table) {
                            for (size_t r = 0; r < reused.tableRows.size(); ++r) {
                                auto& row = reused.tableRows[r];
                                if (r < b.tableRows.size()) {
                                    row.sourceLine = b.tableRows[r].sourceLine;
                                }
                                for (size_t& cellTbIdx : row.cellBoxIndices) {
                                    if (cellTbIdx < oldBoxes.size()) {
                                        const size_t newIdx = textBoxes.size();
                                        textBoxes.push_back(std::move(oldBoxes[cellTbIdx]));
                                        cellTbIdx = newIdx;
                                    }
                                }
                            }
                        }

                        preparedBlocks.push_back(std::move(reused));
                        continue;
                    }
                }
            }

            PreparedBlock pb{};
            pb.kind = b.kind;
            pb.headingLevel = b.headingLevel;
            pb.calloutKind = b.calloutKind;
            pb.calloutFold = b.calloutFold;
            pb.calloutQuoteId = b.calloutQuoteId;
            pb.calloutFoldKey = b.calloutFoldKey;
            pb.blankLines = b.blankLines;
            pb.quoteDepth = b.quoteDepth;
            pb.quoteIds = b.quoteIds;
            pb.listDepth = b.listDepth;
            pb.isListItemStart = b.isListItemStart;
            pb.listOrdered = b.listOrdered;
            pb.listIndex = b.listIndex;
            pb.isTask = b.isTask;
            pb.taskChecked = b.taskChecked;
            pb.sourceStartLine = b.sourceStartLine;
            pb.sourceEndLine = b.sourceEndLine;
            pb.codeBodyStartLine = b.codeBodyStartLine;
            pb.codeLangDisplay = b.codeLangDisplay;
            pb.tableCols = b.tableCols;
            pb.blockContentHash = blkHash;

            switch (b.kind) {
            case BlockKind::Heading: {
                static constexpr float kScales[6] = {1.82f, 1.42f, 1.22f, 1.08f, 1.00f, 0.94f};
                const int lvl = std::clamp(b.headingLevel, 1, 6);
                const float hFont = baseFontPx * kScales[lvl - 1];
                const float hLine = std::ceil(hFont * 1.42f);
                const float hBase = std::round(hLine * 0.76f);
                const float hPillH = std::ceil(hFont * 1.32f);
                const float hPillR = std::clamp(std::round(hPillH * 0.22f), 4.5f * s, 8.0f * s);
                const D2D1_COLOR_F hColor = (lvl == 6)
                    ? toD2dColor(palette.onSurfaceVariant)
                    : toD2dColor(palette.onSurface);

                pb.textBoxIndex = buildRichTextBox(
                    b.runs, hFont, hLine, hBase, hPillH, hPillR, hFont * 0.85f, s,
                    hColor, true, false, DWRITE_TEXT_ALIGNMENT_LEADING, false, false, false,
                    &mathBoxCache, largeDoc, atomicPillBudgetPtr);
                break;
            }
            case BlockKind::CalloutHeader: {
                const auto cs = calloutStyle(b.calloutKind, palette.dark, palette.primary);
                const float titleFontPx = baseFontPx;
                const float titleLineSpacing = std::ceil(titleFontPx * 1.48f);
                const float titleLineBaseline = std::round(titleLineSpacing * 0.74f);
                const float titlePillH = std::ceil(titleFontPx * 1.36f);
                const float titlePillR = std::clamp(std::round(titlePillH * 0.24f), 4.0f * s, 6.0f * s);
                pb.textBoxIndex = buildRichTextBox(
                    b.runs, titleFontPx, titleLineSpacing, titleLineBaseline,
                    titlePillH, titlePillR, unifiedCodeFontPx, s,
                    toD2dColor(cs.accent), true, false, DWRITE_TEXT_ALIGNMENT_LEADING, false, false, false,
                    &mathBoxCache, largeDoc, atomicPillBudgetPtr);
                break;
            }
            case BlockKind::Paragraph: {
                const bool inCallout = !b.quoteIds.empty() &&
                    parsed.quoteCallouts.find(b.quoteIds.back()) != parsed.quoteCallouts.end();
                const bool inPlainQuote = b.quoteDepth > 0 && !inCallout;
                const D2D1_COLOR_F pColor = inPlainQuote
                    ? toD2dColor(palette.onSurfaceVariant)
                    : toD2dColor(palette.onSurface);
                pb.textBoxIndex = buildRichTextBox(
                    b.runs, baseFontPx, bodyLineSpacing, bodyLineBaseline,
                    unifiedPillHeight, unifiedPillRadius, unifiedCodeFontPx, s,
                    pColor, false, false, DWRITE_TEXT_ALIGNMENT_LEADING, false, false, false,
                    &mathBoxCache, largeDoc, atomicPillBudgetPtr);
                break;
            }
            case BlockKind::CodeBlock: {
                const float codeFontPx = baseFontPx * 0.90f;
                const float codeLine = std::ceil(codeFontPx * 1.54f);
                const float codeBase = std::round(codeLine * 0.74f);

                LaidOutTextBox box{};
                box.minLineHeight = codeLine;
                box.firstLineBaseline = codeBase;
                box.textAlign = DWRITE_TEXT_ALIGNMENT_LEADING;
                box.defaultColor = toD2dColor(vsPal.tokens[static_cast<size_t>(CodeToken::Plain)]);
                box.displayText = b.codeText;
                box.explicitLineCount = countExplicitLines(box.displayText);
                box.isCodeBlock = true;
                box.codeFontPx = codeFontPx;
                box.fmtLineSpacingPx = codeLine;
                box.fmtLineBaselinePx = codeBase;

                const std::string normLang = normalizeCodeLang(b.codeLangUtf8);
                if (largeDoc && !printMode) {
                    box.canEvict = true;
                    box.codeLangNorm = normLang;
                    box.height = std::max(codeLine, codeLine * static_cast<float>(std::max<size_t>(1u, box.explicitLineCount)));
                } else if (dwriteFactory) {
                    buildCodeBlockLayoutInto(box, b.codeUtf8, normLang);
                }
                pb.textBoxIndex = textBoxes.size();
                textBoxes.push_back(std::move(box));
                break;
            }
            case BlockKind::MathBlock: {
                pb.mathLatex = b.mathLatex;
                if (largeDoc && !printMode) {
                    pb.mathBuilt = false;
                } else {
                    pb.mathBox = getOrLayoutMath(b.mathLatex, baseFontPx * 1.18f, true, s, &mathBoxCache);
                    pb.mathBuilt = true;
                }

                LaidOutTextBox box{};
                box.minLineHeight = pb.mathBox ? pb.mathBox->height() : (bodyLineSpacing * 2.0f);
                box.height = box.minLineHeight;
                box.defaultColor = toD2dColor(palette.onSurface);
                box.displayText = L"$$\n" + b.mathLatex + L"\n$$";
                box.isMathBlock = true;
                pb.textBoxIndex = textBoxes.size();
                textBoxes.push_back(std::move(box));
                break;
            }
            case BlockKind::MindmapBlock: {
                const size_t mmIdx = mindmapCount++;
                pb.mindmapIndex = mmIdx;
                pb.mindmap = b.mindmap;

                if (largeDoc && !printMode) {
                    pb.mindmapLayoutsBuilt = false;
                } else {
                    prepareMindmapNodeLayouts(pb, baseFontPx, s);
                    pb.mindmapLayoutsBuilt = true;
                }

                MindmapRuntimeState st{};
                if (mmIdx < oldMindmapStates.size() && !oldMmUsed[mmIdx]) {
                    oldMmUsed[mmIdx] = true;
                    st = std::move(oldMindmapStates[mmIdx]);
                }
                st.blockIndex = newBlockIdx;
                if (!st.lastRootText.empty() && st.lastRootText != pb.mindmap.root.text) {
                    st.collapsedIds.clear();
                    st.userModifiedView = false;
                    st.activeNodeId = 0;
                }
                st.lastRootText = pb.mindmap.root.text;
                if (pb.mindmapLayoutsBuilt) {
                    for (auto it = st.collapsedIds.begin(); it != st.collapsedIds.end();) {
                        if (pb.mindmapNodeSizes.find(*it) == pb.mindmapNodeSizes.end()) {
                            it = st.collapsedIds.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                st.layoutDirty = true;
                st.hoveredNodeId = 0;
                st.hoveredToggleNodeId = 0;
                st.hoveredBtn = -1;
                st.diagramTileStale = false;
                mindmapStates.push_back(std::move(st));
                if (static_cast<int>(newBlockIdx) == prevActiveMindmapOldIdx) {
                    activeMindmapBlock = static_cast<int>(newBlockIdx);
                }

                LaidOutTextBox box{};
                box.minLineHeight = bodyLineSpacing;
                box.defaultColor = toD2dColor(palette.onSurface);
                box.displayText = b.codeText;
                box.isMathBlock = true;
                pb.textBoxIndex = textBoxes.size();
                textBoxes.push_back(std::move(box));
                break;
            }
            case BlockKind::FlowchartBlock: {
                const size_t fcIdx = flowchartCount++;
                pb.flowchartIndex = fcIdx;
                pb.flowchart = b.flowchart;

                if (largeDoc && !printMode) {
                    pb.flowchartLayoutsBuilt = false;
                } else {
                    prepareFlowchartLayouts(pb, baseFontPx, s);
                    pb.flowchartLayoutsBuilt = true;
                }

                FlowchartRuntimeState st{};
                if (fcIdx < oldFlowchartStates.size() && !oldFlowUsed[fcIdx]) {
                    oldFlowUsed[fcIdx] = true;
                    st = std::move(oldFlowchartStates[fcIdx]);
                }
                st.blockIndex = newBlockIdx;
                const std::string sig = std::to_string(static_cast<int>(pb.flowchart.direction)) + ":" +
                    (pb.flowchart.nodes.empty() ? std::string{} : pb.flowchart.nodes[0].id);
                if (!st.lastSignature.empty() && st.lastSignature != sig) {
                    st.userModifiedView = false;
                    st.activeNodeIdx = -1;
                }
                st.lastSignature = sig;
                st.layoutDirty = true;
                st.hoveredNodeIdx = -1;
                st.hoveredBtn = -1;
                st.diagramTileStale = false;
                flowchartStates.push_back(std::move(st));
                if (static_cast<int>(newBlockIdx) == prevActiveMindmapOldIdx) {
                    activeMindmapBlock = static_cast<int>(newBlockIdx);
                }

                LaidOutTextBox box{};
                box.minLineHeight = bodyLineSpacing;
                box.defaultColor = toD2dColor(palette.onSurface);
                box.displayText = b.codeText;
                box.isMathBlock = true;
                pb.textBoxIndex = textBoxes.size();
                textBoxes.push_back(std::move(box));
                break;
            }
            case BlockKind::Hr:
            case BlockKind::BlankSpacer:
                break;

            case BlockKind::Table: {
                if (b.tableRows.empty()) break;
                const int cols = std::clamp(b.tableCols, 1, 24);
                pb.tableCols = cols;
                const float cellPadX = std::round(12.0f * s);
                pb.tableColIdeal.assign(static_cast<size_t>(cols), 64.0f * s);
                pb.tableColMin.assign(static_cast<size_t>(cols), 52.0f * s);
                pb.tableWidthsExact = !(largeDoc && !printMode);

                for (const auto& row : b.tableRows) {
                    PreparedTableRow pr{};
                    pr.isHeader = row.isHeader;
                    pr.sourceLine = row.sourceLine;
                    pr.cellBoxIndices.reserve(static_cast<size_t>(cols));

                    for (int c = 0; c < cols; ++c) {
                        const bool hasCell = c < static_cast<int>(row.cells.size());
                        const auto& cell = hasCell ? row.cells[static_cast<size_t>(c)] : TableCellAst{};

                        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING;
                        if (cell.align == MD_ALIGN_CENTER) align = DWRITE_TEXT_ALIGNMENT_CENTER;
                        else if (cell.align == MD_ALIGN_RIGHT) align = DWRITE_TEXT_ALIGNMENT_TRAILING;

                        const size_t tbIdx = buildRichTextBox(
                            cell.runs, baseFontPx, bodyLineSpacing, bodyLineBaseline,
                            unifiedPillHeight, unifiedPillRadius, unifiedCodeFontPx, s,
                            toD2dColor(palette.onSurface),
                            row.isHeader || cell.isHeader,
                            false,
                            align,
                            true,
                            c + 1 < cols,
                            c + 1 == cols,
                            &mathBoxCache,
                            largeDoc,
                            atomicPillBudgetPtr);
                        if (hasCell) {
                            const auto m = pb.tableWidthsExact
                                ? measureCellWidths(cell, baseFontPx, unifiedCodeFontPx, s, &mathBoxCache)
                                : estimateCellWidthsFast(textBoxes[tbIdx].displayText, baseFontPx, s);
                            pb.tableColIdeal[static_cast<size_t>(c)] =
                                std::max(pb.tableColIdeal[static_cast<size_t>(c)], m.idealW + cellPadX * 2.0f);
                            pb.tableColMin[static_cast<size_t>(c)] =
                                std::max(pb.tableColMin[static_cast<size_t>(c)], m.minW + cellPadX * 2.0f);
                        }
                        pr.cellBoxIndices.push_back(tbIdx);
                    }
                    pb.tableRows.push_back(std::move(pr));
                }
                break;
            }
            }

            preparedBlocks.push_back(std::move(pb));
        }

        if (activeMindmapBlock >= static_cast<int>(preparedBlocks.size()) ||
            (activeMindmapBlock >= 0 &&
             preparedBlocks[static_cast<size_t>(activeMindmapBlock)].kind != BlockKind::MindmapBlock &&
             preparedBlocks[static_cast<size_t>(activeMindmapBlock)].kind != BlockKind::FlowchartBlock)) {
            activeMindmapBlock = -1;
        }
        std::vector<BlockAst>().swap(parsed.blocks);
        astBlocksLoaded = false;
        shrinkVectorIfOversized(textBoxes);
        shrinkVectorIfOversized(preparedBlocks);
        shrinkVectorIfOversized(visuals);
        shrinkVectorIfOversized(copyButtons);
        shrinkVectorIfOversized(calloutToggles);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:MINDMAP_LAYOUT_AND_INTERACTION] Mindmap sizing, layout/geometry cache, pan/zoom/hit-test
    // ----------------------------------------------------------------------------

    // Pre-measures every mindmap node's DirectWrite text layout and shape-padded box size at current DPI.
    void prepareMindmapNodeLayouts(PreparedBlock& pb, float baseFontPx, float s) {
        pb.mindmapNodeLayouts.clear();
        pb.mindmapNodeSizes.clear();
        pb.mindmapNodeTextSizes.clear();
        pb.mindmapNodePadX.clear();
        pb.mindmapNodePadY.clear();
        if (!dwriteFactory || !pb.mindmap.valid) return;

        const wchar_t* enFont = bodyEnFont();
        const wchar_t* zhFont = bodyZhFont();

        auto rootFmt = createTextFormat(enFont, baseFontPx * 1.04f,
            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        auto branchFmt = createTextFormat(enFont, baseFontPx * 0.94f,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        auto leafFmt = createTextFormat(enFont, baseFontPx * 0.88f,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);

        const float maxRootW = std::round(230.0f * s);
        const float maxBranchW = std::round(210.0f * s);

        auto buildNode = [&](auto&& self, const MindmapNode& node) -> void {
            IDWriteTextFormat* fmt = (node.depth == 0) ? rootFmt.get()
                : (node.depth == 1 ? branchFmt.get() : leafFmt.get());
            const float maxTextW = (node.depth == 0) ? maxRootW : maxBranchW;
            const std::wstring& label = node.text.empty() ? L" " : node.text;

            float textW = 48.0f * s;
            float textH = baseFontPx * 1.35f;
            ComPtr<IDWriteTextLayout> tl;
            if (fmt && SUCCEEDED(dwriteFactory->CreateTextLayout(
                    label.c_str(), static_cast<UINT32>(label.size()),
                    fmt, maxTextW, 1000.0f, tl.put())) && tl) {
                applyMixedScriptFonts(tl.get(), label, 0, enFont, zhFont);
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) {
                    textW = std::max(12.0f * s, std::ceil(tm.widthIncludingTrailingWhitespace));
                    textH = std::max(baseFontPx * 1.25f, std::ceil(tm.height));
                    tl->SetMaxWidth(textW + 2.0f);
                    tl->SetMaxHeight(textH + 2.0f);
                }
            }

            float padX = (node.depth == 0 ? 18.0f : (node.depth == 1 ? 14.0f : 12.0f)) * s;
            float padY = (node.depth == 0 ? 10.0f : (node.depth == 1 ? 7.5f : 6.0f)) * s;
            switch (node.shape) {
            case MindmapNodeShape::Hexagon:
                padX += 10.0f * s;
                break;
            case MindmapNodeShape::Circle:
            case MindmapNodeShape::DoubleCircle:
                padX += 8.0f * s;
                padY += 4.5f * s;
                break;
            case MindmapNodeShape::Cloud:
                padX += 8.0f * s;
                padY += 5.0f * s;
                break;
            default:
                break;
            }
            if (node.depth >= 2 && node.shape == MindmapNodeShape::Auto) {
                padX += 3.0f * s;
            }

            pb.mindmapNodeLayouts[node.id] = std::move(tl);
            pb.mindmapNodeSizes[node.id] = {std::ceil(textW + padX * 2.0f), std::ceil(textH + padY * 2.0f)};
            pb.mindmapNodeTextSizes[node.id] = {textW, textH};
            pb.mindmapNodePadX[node.id] = padX;
            pb.mindmapNodePadY[node.id] = padY;

            for (const auto& child : node.children) {
                self(self, child);
            }
        };
        buildNode(buildNode, pb.mindmap.root);
    }

    void ensureMindmapLayout(const PreparedBlock& pb, MindmapRuntimeState& st, float s) {
        if (!st.layoutDirty) return;
        MindmapLayoutMetrics m{};
        m.hGap = std::round(44.0f * s);
        m.rootHGap = std::round(56.0f * s);
        m.vGap = std::round(11.0f * s);
        m.toggleRadius = std::round(7.5f * s);
        m.toggleOffset = std::round(10.0f * s);
        st.layout = layoutMindmap(
            pb.mindmap,
            st.layoutMode,
            st.collapsedIds,
            [&](const MindmapNode& node) -> MindmapSizeF {
                auto it = pb.mindmapNodeSizes.find(node.id);
                return (it != pb.mindmapNodeSizes.end()) ? it->second : MindmapSizeF{80.0f * s, 30.0f * s};
            },
            m);
        st.layoutDirty = false;
        st.geomsDirty = true;
    }

    void ensureMindmapGeoms(MindmapRuntimeState& st, float s) {
        if (!d2dFactory) return;
        if (!st.geomsDirty && std::abs(st.geomScale - s) < 1e-3f &&
            st.edgeGeoms.size() == st.layout.edges.size() &&
            st.nodeGeoms.size() == st.layout.nodes.size()) {
            return;
        }
        st.edgeGeoms.clear();
        st.edgeGeoms.resize(st.layout.edges.size());
        for (size_t i = 0; i < st.layout.edges.size(); ++i) {
            const auto& edge = st.layout.edges[i];
            ComPtr<ID2D1PathGeometry> path;
            if (FAILED(d2dFactory->CreatePathGeometry(path.put())) || !path) continue;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(path->Open(sink.put())) || !sink) continue;
            sink->BeginFigure(makePointF(edge.x0, edge.y0), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddBezier(D2D1_BEZIER_SEGMENT{
                makePointF(edge.cx1, edge.cy1),
                makePointF(edge.cx2, edge.cy2),
                makePointF(edge.x1, edge.y1),
            });
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close())) {
                st.edgeGeoms[i] = std::move(path);
            }
        }
        st.nodeGeoms.clear();
        st.nodeGeoms.resize(st.layout.nodes.size());
        for (size_t i = 0; i < st.layout.nodes.size(); ++i) {
            const auto& n = st.layout.nodes[i];
            const float l = n.x;
            const float t = n.y;
            const float r = n.x + n.width;
            const float b = n.y + n.height;
            switch (n.shape) {
            case MindmapNodeShape::Hexagon:
                st.nodeGeoms[i] = buildHexagonGeometry(d2dFactory.get(), l, t, r, b, 12.0f * s);
                break;
            case MindmapNodeShape::Cloud:
                st.nodeGeoms[i] = buildCloudGeometry(d2dFactory.get(), l, t, r, b);
                break;
            case MindmapNodeShape::Rect:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, 3.5f * s);
                break;
            case MindmapNodeShape::Rounded:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, std::min(n.height * 0.5f, 14.0f * s));
                break;
            case MindmapNodeShape::Auto: {
                const bool isRoot = (n.depth == 0);
                const bool isPrimary = (n.depth == 1);
                const float rad = isRoot ? std::min(n.height * 0.5f, 12.0f * s)
                    : (isPrimary ? 9.0f * s : 7.0f * s);
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, rad);
                break;
            }
            default:
                break;
            }
        }
        st.geomScale = s;
        st.geomsDirty = false;
    }

    void fitMindmapToCanvas(size_t mmIdx, float s) {
        if (mmIdx >= mindmapStates.size()) return;
        auto& st = mindmapStates[mmIdx];
        const float canvasW = std::max(40.0f, st.canvasRect.right - st.canvasRect.left);
        const float canvasH = std::max(40.0f, st.canvasRect.bottom - st.canvasRect.top);
        const float margin = 22.0f * s;
        const float availW = std::max(24.0f, canvasW - margin * 2.0f);
        const float availH = std::max(24.0f, canvasH - margin * 2.0f);
        const float worldW = std::max(1.0f, st.layout.width());
        const float worldH = std::max(1.0f, st.layout.height());
        const float fitZoom = std::clamp(std::min(availW / worldW, availH / worldH), 0.25f, 1.12f);
        const float worldCx = (st.layout.minX + st.layout.maxX) * 0.5f;
        const float worldCy = (st.layout.minY + st.layout.maxY) * 0.5f;
        st.zoom = fitZoom;
        st.panX = canvasW * 0.5f - worldCx * st.zoom;
        st.panY = canvasH * 0.5f - worldCy * st.zoom;
    }

    void zoomMindmapAt(size_t mmIdx, float docX, float docY, float factor) {
        if (mmIdx >= mindmapStates.size()) return;
        auto& st = mindmapStates[mmIdx];
        const float localX = docX - st.canvasRect.left;
        const float localY = docY - st.canvasRect.top;
        const float worldX = (localX - st.panX) / std::max(0.01f, st.zoom);
        const float worldY = (localY - st.panY) / std::max(0.01f, st.zoom);
        st.zoom = std::clamp(st.zoom * factor, 0.22f, 3.0f);
        st.panX = localX - worldX * st.zoom;
        st.panY = localY - worldY * st.zoom;
        st.userModifiedView = true;
    }

    // Toggles node collapse state while anchoring the node's screen position if the user panned/zoomed.
    void toggleMindmapNodeCollapse(size_t mmIdx, uint32_t nodeId) {
        if (mmIdx >= mindmapStates.size() || nodeId == 0) return;
        auto& st = mindmapStates[mmIdx];
        if (st.blockIndex >= preparedBlocks.size()) return;
        const auto& pb = preparedBlocks[st.blockIndex];
        if (pb.kind != BlockKind::MindmapBlock) return;

        float oldX = 0.0f, oldY = 0.0f;
        bool hadOld = false;
        for (const auto& n : st.layout.nodes) {
            if (n.id == nodeId) {
                oldX = n.x;
                oldY = n.y + n.height * 0.5f;
                hadOld = true;
                break;
            }
        }

        if (st.collapsedIds.find(nodeId) != st.collapsedIds.end()) {
            st.collapsedIds.erase(nodeId);
        } else {
            st.collapsedIds.insert(nodeId);
        }
        st.layoutDirty = true;
        const float s = currentDpi() / 96.0f;
        ensureMindmapLayout(pb, st, s);

        if (!st.userModifiedView) {
            fitMindmapToCanvas(mmIdx, s);
        } else if (hadOld) {
            for (const auto& n : st.layout.nodes) {
                if (n.id == nodeId) {
                    const float newX = n.x;
                    const float newY = n.y + n.height * 0.5f;
                    st.panX += (oldX - newX) * st.zoom;
                    st.panY += (oldY - newY) * st.zoom;
                    break;
                }
            }
        }
    }

    int hitTestMindmapToolbar(size_t mmIdx, float docX, float docY) const {
        if (mmIdx >= mindmapStates.size()) return -1;
        const auto& tb = mindmapStates[mmIdx].toolbar;
        if (tb.layoutBtnRect.right > tb.layoutBtnRect.left && ptInRectF(tb.layoutBtnRect, docX, docY)) return 0;
        if (tb.zoomOutBtnRect.right > tb.zoomOutBtnRect.left && ptInRectF(tb.zoomOutBtnRect, docX, docY)) return 1;
        if (tb.zoomInBtnRect.right > tb.zoomInBtnRect.left && ptInRectF(tb.zoomInBtnRect, docX, docY)) return 2;
        if (tb.fitBtnRect.right > tb.fitBtnRect.left && ptInRectF(tb.fitBtnRect, docX, docY)) return 3;
        return -1;
    }

    void hitTestMindmapCanvas(
        size_t mmIdx, float docX, float docY,
        uint32_t& outToggleNodeId, uint32_t& outNodeId, int& outSourceLine) const {
        outToggleNodeId = 0;
        outNodeId = 0;
        outSourceLine = -1;
        if (mmIdx >= mindmapStates.size()) return;
        const auto& st = mindmapStates[mmIdx];
        if (!ptInRectF(st.canvasRect, docX, docY)) return;

        const float worldX = (docX - st.canvasRect.left - st.panX) / std::max(0.01f, st.zoom);
        const float worldY = (docY - st.canvasRect.top - st.panY) / std::max(0.01f, st.zoom);
        const float extraHit = 4.0f / std::max(0.25f, st.zoom);

        for (const auto& n : st.layout.nodes) {
            if (!n.hasToggle) continue;
            const float halfW = (n.collapsed && n.hiddenDescendantCount >= 10)
                ? (n.toggleRadius * 1.45f)
                : n.toggleRadius;
            const float dx = worldX - n.toggleCx;
            const float dy = worldY - n.toggleCy;
            if (std::abs(dx) <= halfW + extraHit && std::abs(dy) <= n.toggleRadius + extraHit) {
                outToggleNodeId = n.id;
                return;
            }
        }

        for (const auto& n : st.layout.nodes) {
            if (worldX >= n.x && worldX <= n.x + n.width && worldY >= n.y && worldY <= n.y + n.height) {
                outNodeId = n.id;
                outSourceLine = n.sourceLine;
                return;
            }
        }
    }

    int findMindmapAtDocPoint(float docX, float docY, bool canvasOnly) const {
        for (size_t i = 0; i < mindmapStates.size(); ++i) {
            const auto& r = canvasOnly ? mindmapStates[i].canvasRect : mindmapStates[i].cardRect;
            if (r.right > r.left && r.bottom > r.top && ptInRectF(r, docX, docY)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // ----------------------------------------------------------------------------
    // [SECTION:FLOWCHART_LAYOUT_AND_INTERACTION] Flowchart sizing, layout/geometry cache, pan/zoom/hit-test
    // ----------------------------------------------------------------------------

    // Pre-measures flowchart node labels and edge label pills with shape-specific padding at current DPI.
    void prepareFlowchartLayouts(PreparedBlock& pb, float baseFontPx, float s) {
        pb.flowNodeLayouts.clear();
        pb.flowNodeSizes.clear();
        pb.flowNodeTextSizes.clear();
        pb.flowEdgeLabelLayouts.clear();
        pb.flowEdgeLabelSizes.clear();
        pb.flowEdgeLabelTextSizes.clear();
        if (!dwriteFactory || !pb.flowchart.valid) return;

        const wchar_t* enFont = bodyEnFont();
        const wchar_t* zhFont = bodyZhFont();

        auto nodeFmt = createTextFormat(enFont, baseFontPx * 0.92f,
            DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        auto edgeFmt = createTextFormat(enFont, std::max(10.0f * s, baseFontPx * 0.78f),
            DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);

        const float maxNodeTextW = std::round(190.0f * s);
        const float maxEdgeTextW = std::round(140.0f * s);

        pb.flowNodeLayouts.resize(pb.flowchart.nodes.size());
        pb.flowNodeSizes.resize(pb.flowchart.nodes.size());
        pb.flowNodeTextSizes.resize(pb.flowchart.nodes.size());
        for (size_t i = 0; i < pb.flowchart.nodes.size(); ++i) {
            const auto& node = pb.flowchart.nodes[i];
            const std::wstring& lbl = node.label.empty() ? L" " : node.label;
            float tw = 52.0f * s;
            float th = baseFontPx * 1.32f;
            ComPtr<IDWriteTextLayout> tl;
            if (nodeFmt && SUCCEEDED(dwriteFactory->CreateTextLayout(
                    lbl.c_str(), static_cast<UINT32>(lbl.size()),
                    nodeFmt.get(), maxNodeTextW, 600.0f, tl.put())) && tl) {
                applyMixedScriptFonts(tl.get(), lbl, 0, enFont, zhFont);
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) {
                    tw = std::max(16.0f * s, std::ceil(tm.widthIncludingTrailingWhitespace));
                    th = std::max(baseFontPx * 1.25f, std::ceil(tm.height));
                    tl->SetMaxWidth(tw + 2.0f);
                    tl->SetMaxHeight(th + 2.0f);
                }
            }

            float boxW = tw + 28.0f * s;
            float boxH = th + 16.0f * s;
            switch (node.shape) {
            case FlowNodeShape::Diamond:
                boxW = std::ceil(tw * 1.42f + th * 0.90f + 26.0f * s);
                boxH = std::ceil(th * 1.65f + tw * 0.28f + 20.0f * s);
                break;
            case FlowNodeShape::Hexagon:
                boxW = std::ceil(tw + 44.0f * s);
                boxH = std::ceil(th + 18.0f * s);
                break;
            case FlowNodeShape::Stadium:
                boxW = std::ceil(tw + 34.0f * s);
                boxH = std::ceil(th + 16.0f * s);
                break;
            case FlowNodeShape::Circle:
            case FlowNodeShape::DoubleCircle: {
                const float d = std::ceil(std::max(tw + 28.0f * s, th + 24.0f * s));
                boxW = std::min(d, tw + 40.0f * s);
                boxH = std::max(th + 22.0f * s, std::min(d, 74.0f * s));
                break;
            }
            case FlowNodeShape::Cylinder:
                boxW = std::ceil(tw + 32.0f * s);
                boxH = std::ceil(th + 26.0f * s);
                break;
            case FlowNodeShape::Subroutine:
            case FlowNodeShape::Parallelogram:
            case FlowNodeShape::ParallelogramAlt:
            case FlowNodeShape::Trapezoid:
            case FlowNodeShape::TrapezoidAlt:
                boxW = std::ceil(tw + 40.0f * s);
                boxH = std::ceil(th + 16.0f * s);
                break;
            default:
                break;
            }
            pb.flowNodeLayouts[i] = std::move(tl);
            pb.flowNodeSizes[i] = {boxW, boxH};
            pb.flowNodeTextSizes[i] = {tw, th};
        }

        pb.flowEdgeLabelLayouts.resize(pb.flowchart.edges.size());
        pb.flowEdgeLabelSizes.resize(pb.flowchart.edges.size());
        pb.flowEdgeLabelTextSizes.resize(pb.flowchart.edges.size());
        for (size_t i = 0; i < pb.flowchart.edges.size(); ++i) {
            const auto& lbl = pb.flowchart.edges[i].label;
            if (lbl.empty()) continue;
            float tw = 22.0f * s;
            float th = baseFontPx * 1.10f;
            ComPtr<IDWriteTextLayout> tl;
            if (edgeFmt && SUCCEEDED(dwriteFactory->CreateTextLayout(
                    lbl.c_str(), static_cast<UINT32>(lbl.size()),
                    edgeFmt.get(), maxEdgeTextW, 300.0f, tl.put())) && tl) {
                applyMixedScriptFonts(tl.get(), lbl, 0, enFont, zhFont);
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(tl->GetMetrics(&tm))) {
                    tw = std::max(10.0f * s, std::ceil(tm.widthIncludingTrailingWhitespace));
                    th = std::max(baseFontPx * 1.05f, std::ceil(tm.height));
                    tl->SetMaxWidth(tw + 2.0f);
                    tl->SetMaxHeight(th + 2.0f);
                }
            }
            pb.flowEdgeLabelLayouts[i] = std::move(tl);
            pb.flowEdgeLabelSizes[i] = {std::ceil(tw + 14.0f * s), std::ceil(th + 6.0f * s)};
            pb.flowEdgeLabelTextSizes[i] = {tw, th};
        }
    }

    void ensureFlowchartLayout(const PreparedBlock& pb, FlowchartRuntimeState& st, float s) {
        if (!st.layoutDirty) return;
        FlowLayoutMetrics m{};
        m.rankGap = std::round(62.0f * s);
        m.crossGap = std::round(28.0f * s);
        m.loopMargin = std::round(34.0f * s);
        m.loopTrackStep = std::round(24.0f * s);
        m.subgraphPadX = std::round(18.0f * s);
        m.subgraphPadY = std::round(16.0f * s);
        m.subgraphHeaderH = std::round(24.0f * s);

        size_t edgeMeasureCursor = 0;
        st.layout = layoutFlowchart(
            pb.flowchart,
            [&](const FlowNode& node) -> FlowSizeF {
                return (node.index < pb.flowNodeSizes.size())
                    ? pb.flowNodeSizes[node.index]
                    : FlowSizeF{100.0f * s, 36.0f * s};
            },
            [&](std::wstring_view) -> FlowSizeF {
                while (edgeMeasureCursor < pb.flowchart.edges.size() &&
                       pb.flowchart.edges[edgeMeasureCursor].label.empty()) {
                    ++edgeMeasureCursor;
                }
                if (edgeMeasureCursor < pb.flowEdgeLabelSizes.size()) {
                    return pb.flowEdgeLabelSizes[edgeMeasureCursor++];
                }
                return {36.0f * s, 20.0f * s};
            },
            m);
        st.layoutDirty = false;
        st.geomsDirty = true;
    }

    void ensureFlowchartGeoms(FlowchartRuntimeState& st, float s) {
        if (!d2dFactory) return;
        if (!st.geomsDirty && std::abs(st.geomScale - s) < 1e-3f &&
            st.subgraphGeoms.size() == st.layout.subgraphs.size() &&
            st.edgeGeoms.size() == st.layout.edges.size() &&
            st.nodeGeoms.size() == st.layout.nodes.size()) {
            return;
        }
        st.subgraphGeoms.clear();
        st.subgraphGeoms.resize(st.layout.subgraphs.size());
        for (size_t i = 0; i < st.layout.subgraphs.size(); ++i) {
            const auto& sg = st.layout.subgraphs[i];
            st.subgraphGeoms[i] = buildContinuousRectGeometry(
                d2dFactory.get(), sg.x, sg.y, sg.x + sg.width, sg.y + sg.height, 10.0f * s);
        }

        const size_t ec = st.layout.edges.size();
        st.edgeGeoms.clear();
        st.arrowEndGeoms.clear();
        st.arrowStartGeoms.clear();
        st.edgeLabelGeoms.clear();
        st.edgeGeoms.resize(ec);
        st.arrowEndGeoms.resize(ec);
        st.arrowStartGeoms.resize(ec);
        st.edgeLabelGeoms.resize(ec);
        for (size_t ei = 0; ei < ec; ++ei) {
            const auto& e = st.layout.edges[ei];
            if (e.segments.empty()) continue;
            ComPtr<ID2D1PathGeometry> path;
            if (SUCCEEDED(d2dFactory->CreatePathGeometry(path.put())) && path) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(path->Open(sink.put())) && sink) {
                    sink->BeginFigure(makePointF(e.start.x, e.start.y), D2D1_FIGURE_BEGIN_HOLLOW);
                    for (const auto& seg : e.segments) {
                        sink->AddBezier(D2D1_BEZIER_SEGMENT{
                            makePointF(seg.c1.x, seg.c1.y),
                            makePointF(seg.c2.x, seg.c2.y),
                            makePointF(seg.end.x, seg.end.y),
                        });
                    }
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) {
                        st.edgeGeoms[ei] = std::move(path);
                    }
                }
            }
            const float arrLen = (e.style == FlowEdgeStyle::Thick ? 10.5f : 8.5f) * s;
            const float arrHalfW = (e.style == FlowEdgeStyle::Thick ? 5.2f : 4.2f) * s;
            if (e.arrowEnd) {
                st.arrowEndGeoms[ei] = buildArrowheadGeometry(
                    d2dFactory.get(), e.segments.back().end, e.endTangent, arrLen, arrHalfW);
            }
            if (e.arrowStart) {
                st.arrowStartGeoms[ei] = buildArrowheadGeometry(
                    d2dFactory.get(), e.start, e.startTangent, arrLen, arrHalfW);
            }
            if (e.hasLabel) {
                const float pw = e.labelSize.width;
                const float ph = e.labelSize.height;
                const float pl = e.labelCenter.x - pw * 0.5f;
                const float pt = e.labelCenter.y - ph * 0.5f;
                const float pRad = std::min(ph * 0.5f, 6.0f * s);
                st.edgeLabelGeoms[ei] = buildContinuousRectGeometry(
                    d2dFactory.get(), pl, pt, pl + pw, pt + ph, pRad);
            }
        }

        st.nodeGeoms.clear();
        st.nodeGeoms.resize(st.layout.nodes.size());
        for (size_t i = 0; i < st.layout.nodes.size(); ++i) {
            const auto& n = st.layout.nodes[i];
            const float l = n.x;
            const float t = n.y;
            const float r = n.x + n.width;
            const float b = n.y + n.height;
            switch (n.shape) {
            case FlowNodeShape::Diamond:
                st.nodeGeoms[i] = buildDiamondGeometry(d2dFactory.get(), l, t, r, b);
                break;
            case FlowNodeShape::Hexagon:
                st.nodeGeoms[i] = buildHexagonGeometry(d2dFactory.get(), l, t, r, b, 13.0f * s);
                break;
            case FlowNodeShape::Subroutine:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, 5.0f * s);
                break;
            case FlowNodeShape::Parallelogram: {
                const float sk = std::min(n.width * 0.16f, 12.0f * s);
                st.nodeGeoms[i] = buildSlantedQuadGeometry(d2dFactory.get(), l, t, r, b, sk, 0.0f, -sk, 0.0f);
                break;
            }
            case FlowNodeShape::ParallelogramAlt: {
                const float sk = std::min(n.width * 0.16f, 12.0f * s);
                st.nodeGeoms[i] = buildSlantedQuadGeometry(d2dFactory.get(), l, t, r, b, 0.0f, -sk, 0.0f, sk);
                break;
            }
            case FlowNodeShape::Trapezoid: {
                const float sk = std::min(n.width * 0.16f, 12.0f * s);
                st.nodeGeoms[i] = buildSlantedQuadGeometry(d2dFactory.get(), l, t, r, b, sk, -sk, 0.0f, 0.0f);
                break;
            }
            case FlowNodeShape::TrapezoidAlt: {
                const float sk = std::min(n.width * 0.16f, 12.0f * s);
                st.nodeGeoms[i] = buildSlantedQuadGeometry(d2dFactory.get(), l, t, r, b, 0.0f, 0.0f, -sk, sk);
                break;
            }
            case FlowNodeShape::Rounded:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, std::min(n.height * 0.45f, 12.0f * s));
                break;
            case FlowNodeShape::Rect:
                st.nodeGeoms[i] = buildContinuousRectGeometry(d2dFactory.get(), l, t, r, b, 7.0f * s);
                break;
            default:
                break;
            }
        }
        st.geomScale = s;
        st.geomsDirty = false;
    }

    void fitFlowchartToCanvas(size_t fcIdx, float s) {
        if (fcIdx >= flowchartStates.size()) return;
        auto& st = flowchartStates[fcIdx];
        const float canvasW = std::max(40.0f, st.canvasRect.right - st.canvasRect.left);
        const float canvasH = std::max(40.0f, st.canvasRect.bottom - st.canvasRect.top);
        const float margin = 24.0f * s;
        const float availW = std::max(24.0f, canvasW - margin * 2.0f);
        const float availH = std::max(24.0f, canvasH - margin * 2.0f);
        const float worldW = std::max(1.0f, st.layout.width());
        const float worldH = std::max(1.0f, st.layout.height());
        const float fitZoom = std::clamp(std::min(availW / worldW, availH / worldH), 0.25f, 1.10f);
        const float worldCx = (st.layout.minX + st.layout.maxX) * 0.5f;
        const float worldCy = (st.layout.minY + st.layout.maxY) * 0.5f;
        st.zoom = fitZoom;
        st.panX = canvasW * 0.5f - worldCx * st.zoom;
        st.panY = canvasH * 0.5f - worldCy * st.zoom;
    }

    void zoomFlowchartAt(size_t fcIdx, float docX, float docY, float factor) {
        if (fcIdx >= flowchartStates.size()) return;
        auto& st = flowchartStates[fcIdx];
        const float localX = docX - st.canvasRect.left;
        const float localY = docY - st.canvasRect.top;
        const float worldX = (localX - st.panX) / std::max(0.01f, st.zoom);
        const float worldY = (localY - st.panY) / std::max(0.01f, st.zoom);
        st.zoom = std::clamp(st.zoom * factor, 0.22f, 3.0f);
        st.panX = localX - worldX * st.zoom;
        st.panY = localY - worldY * st.zoom;
        st.userModifiedView = true;
    }

    int hitTestFlowchartToolbar(size_t fcIdx, float docX, float docY) const {
        if (fcIdx >= flowchartStates.size()) return -1;
        const auto& tb = flowchartStates[fcIdx].toolbar;
        if (tb.zoomOutBtnRect.right > tb.zoomOutBtnRect.left && ptInRectF(tb.zoomOutBtnRect, docX, docY)) return 1;
        if (tb.zoomInBtnRect.right > tb.zoomInBtnRect.left && ptInRectF(tb.zoomInBtnRect, docX, docY)) return 2;
        if (tb.fitBtnRect.right > tb.fitBtnRect.left && ptInRectF(tb.fitBtnRect, docX, docY)) return 3;
        return -1;
    }

    void hitTestFlowchartCanvas(size_t fcIdx, float docX, float docY, int& outNodeIdx, int& outSourceLine) const {
        outNodeIdx = -1;
        outSourceLine = -1;
        if (fcIdx >= flowchartStates.size()) return;
        const auto& st = flowchartStates[fcIdx];
        if (!ptInRectF(st.canvasRect, docX, docY)) return;
        const float worldX = (docX - st.canvasRect.left - st.panX) / std::max(0.01f, st.zoom);
        const float worldY = (docY - st.canvasRect.top - st.panY) / std::max(0.01f, st.zoom);
        for (const auto& n : st.layout.nodes) {
            if (worldX >= n.x && worldX <= n.x + n.width && worldY >= n.y && worldY <= n.y + n.height) {
                outNodeIdx = static_cast<int>(n.index);
                outSourceLine = n.sourceLine;
                return;
            }
        }
    }

    int findFlowchartAtDocPoint(float docX, float docY, bool canvasOnly) const {
        for (size_t i = 0; i < flowchartStates.size(); ++i) {
            const auto& r = canvasOnly ? flowchartStates[i].canvasRect : flowchartStates[i].cardRect;
            if (r.right > r.left && r.bottom > r.top && ptInRectF(r, docX, docY)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // ----------------------------------------------------------------------------
    // [SECTION:WIDTH_REFLOW_LAYOUT] Width-dependent visual reflow (reflowForWidth) and table solver
    // ----------------------------------------------------------------------------

    float currentPadTopPx() const {
        return printMode ? 0.0f : std::round(8.0f * (static_cast<float>(currentDpi()) / 96.0f));
    }

    ResizeAnchor captureCurrentResizeAnchor() const {
        if (preparedBlocks.empty()) {
            return {};
        }
        std::vector<ReflowBlockSpan> spans;
        spans.reserve(preparedBlocks.size());
        for (const auto& pb : preparedBlocks) {
            spans.push_back({pb.cachedBlockTopY, pb.cachedBlockHeight, pb.reflowStale});
        }
        return captureResizeAnchor(spans, scrollYPx, currentPadTopPx());
    }

    // Shared 3-regime table column solver and cell reflow used by both full/exact reflow and chunked backfill.
    float solveAndLayoutTableBlock(
        size_t blockIdx,
        PreparedBlock& b,
        float blockLeft,
        float blockW,
        float tableTopY,
        float s,
        float bodyLineSpacing,
        float containerRadius,
        bool emitVisuals,
        bool openedCalloutHeader,
        float calloutTopY,
        std::vector<ScrollAnchor>* outAnchors,
        float padTopForAnchor) {
        if (b.tableRows.empty() || b.tableCols <= 0) return 0.0f;
        const int cols = b.tableCols;
        const float cellPadX = std::round(11.0f * s);
        const float cellPadY = std::round(7.0f * s);

        if (!b.tableWidthsExact) {
            const float measurePadX = std::round(12.0f * s);
            b.tableColIdeal.assign(static_cast<size_t>(cols), 64.0f * s);
            for (const auto& row : b.tableRows) {
                for (int c = 0; c < cols && c < static_cast<int>(row.cellBoxIndices.size()); ++c) {
                    auto& tb = textBoxes[row.cellBoxIndices[static_cast<size_t>(c)]];
                    if (tb.displayText.empty()) continue;
                    if (!tb.layout && tb.canEvict) {
                        ensureTextBoxLayout(tb);
                    }
                    if (tb.layout) {
                        tb.layout->SetMaxWidth(20000.0f);
                        DWRITE_TEXT_METRICS tm{};
                        if (SUCCEEDED(tb.layout->GetMetrics(&tm))) {
                            const float ideal = std::max(b.tableColMin[static_cast<size_t>(c)] - measurePadX * 2.0f,
                                tm.widthIncludingTrailingWhitespace);
                            b.tableColIdeal[static_cast<size_t>(c)] =
                                std::max(b.tableColIdeal[static_cast<size_t>(c)], ideal + measurePadX * 2.0f);
                        }
                        tb.lastMaxWidth = -1.0f;
                    }
                }
            }
            b.tableWidthsExact = true;
        }

        std::vector<float> colW(static_cast<size_t>(cols), blockW / cols);
        float sumIdeal = 0.0f;
        float sumMin = 0.0f;
        for (int c = 0; c < cols; ++c) {
            sumIdeal += b.tableColIdeal[static_cast<size_t>(c)];
            sumMin += b.tableColMin[static_cast<size_t>(c)];
        }

        // Three-regime column width solver:
        // 1) sumIdeal <= blockW: distribute extra slack proportionally to ideal width;
        // 2) sumMin < blockW < sumIdeal: distribute slack above min by excess^0.72;
        // 3) sumMin >= blockW: scale down proportionally with a 24*s floor and renormalize.
        if (sumIdeal > 1.0f) {
            if (sumIdeal <= blockW) {
                const float extra = blockW - sumIdeal;
                for (int c = 0; c < cols; ++c) {
                    const float share = b.tableColIdeal[static_cast<size_t>(c)] / sumIdeal;
                    colW[static_cast<size_t>(c)] = b.tableColIdeal[static_cast<size_t>(c)] + extra * share;
                }
            } else if (sumMin < blockW) {
                const float availExtra = blockW - sumMin;
                std::vector<float> weights(static_cast<size_t>(cols), 0.0f);
                float totalWeight = 0.0f;
                for (int c = 0; c < cols; ++c) {
                    const float excess = std::max(0.0f, b.tableColIdeal[static_cast<size_t>(c)] - b.tableColMin[static_cast<size_t>(c)]);
                    weights[static_cast<size_t>(c)] = std::pow(excess, 0.72f);
                    totalWeight += weights[static_cast<size_t>(c)];
                }
                for (int c = 0; c < cols; ++c) {
                    const float add = (totalWeight > 0.01f) ? (availExtra * weights[static_cast<size_t>(c)] / totalWeight) : (availExtra / cols);
                    colW[static_cast<size_t>(c)] = b.tableColMin[static_cast<size_t>(c)] + add;
                }
            } else {
                const float scaleDown = blockW / sumMin;
                for (int c = 0; c < cols; ++c) {
                    colW[static_cast<size_t>(c)] = std::max(24.0f * s, b.tableColMin[static_cast<size_t>(c)] * scaleDown);
                }
                float total = 0.0f;
                for (float w : colW) total += w;
                if (total > 0.0f) {
                    const float norm = blockW / total;
                    for (float& w : colW) w *= norm;
                }
            }
        }

        std::vector<float> colXs;
        colXs.reserve(static_cast<size_t>(cols) + 1);
        const float tableLeft = std::round(blockLeft);
        const float tableRight = std::round(blockLeft + blockW);
        float cx = tableLeft;
        colXs.push_back(cx);
        for (int c = 0; c < cols; ++c) {
            cx = (c + 1 == cols) ? tableRight : std::round(cx + colW[static_cast<size_t>(c)]);
            colXs.push_back(cx);
        }

        const float tableTop = std::round(tableTopY);
        float ry = tableTop;
        float headerBottomY = tableTop;
        std::vector<float> rowYs;
        if (emitVisuals) {
            rowYs.reserve(b.tableRows.size() + 1);
            rowYs.push_back(ry);
        }

        size_t frameIdx = 0;
        if (emitVisuals) {
            frameIdx = visuals.size();
            visuals.push_back(VisualItem{});
        }

        for (size_t rIdx = 0; rIdx < b.tableRows.size(); ++rIdx) {
            const auto& row = b.tableRows[rIdx];
            if (emitVisuals && outAnchors && !printMode) {
                const float rowTopY = (rIdx == 0 && openedCalloutHeader) ? calloutTopY : ry;
                const double anchorY = std::max(0.0, static_cast<double>(rowTopY - padTopForAnchor));
                outAnchors->push_back({static_cast<double>(std::max(0, row.sourceLine)), anchorY});
            }
            float rowH = bodyLineSpacing + cellPadY * 2.0f;
            for (int c = 0; c < cols && c < static_cast<int>(row.cellBoxIndices.size()); ++c) {
                const size_t tbIdx = row.cellBoxIndices[static_cast<size_t>(c)];
                auto& tb = textBoxes[tbIdx];
                const float actualColW = std::max(12.0f, colXs[static_cast<size_t>(c) + 1] - colXs[static_cast<size_t>(c)]);
                const float effPadX = std::min(cellPadX, actualColW * 0.2f);
                const float innerW = std::max(8.0f, actualColW - effPadX * 2.0f);
                tb.x = colXs[static_cast<size_t>(c)] + effPadX;
                tb.y = ry + cellPadY;
                if (!tb.layout && tb.canEvict && tb.needsReflow(innerW)) {
                    ensureTextBoxLayout(tb);
                }
                tb.reflowWidth(innerW);
                rowH = std::max(rowH, std::ceil(tb.height + cellPadY * 2.0f));
            }

            const float nextRy = std::round(ry + rowH);
            const float snappedRowH = nextRy - ry;
            for (int c = 0; c < cols && c < static_cast<int>(row.cellBoxIndices.size()); ++c) {
                const size_t tbIdx = row.cellBoxIndices[static_cast<size_t>(c)];
                auto& tb = textBoxes[tbIdx];
                const float availH = snappedRowH - cellPadY * 2.0f;
                if (tb.height < availH - 1.0f) {
                    tb.y = ry + cellPadY + (availH - tb.height) * 0.5f;
                }
                const float cellL = colXs[static_cast<size_t>(c)];
                const float cellR = colXs[static_cast<size_t>(c) + 1];
                tb.hasClipRect = true;
                tb.clipRect = makeRectF(cellL + 1.0f, ry + 1.0f, std::max(cellL + 2.0f, cellR - 1.0f), std::max(ry + 2.0f, nextRy - 1.0f));
                tb.hasHitRect = true;
                tb.hitRect = makeRectF(cellL, ry, cellR, nextRy);

                if (emitVisuals) {
                    visuals.push_back(VisualItem::make(VisualItem::Kind::TextBoxRef,
                        makeRectF(cellL, ry, cellR, nextRy), 0.0f, tbIdx));
                }
            }

            ry = nextRy;
            if (emitVisuals) {
                rowYs.push_back(ry);
            }
            if (row.isHeader) headerBottomY = ry;
        }

        if (emitVisuals) {
            VisualItem frame{};
            frame.kind = VisualItem::Kind::TableFrame;
            frame.rect = makeRectF(tableLeft, tableTop, tableRight, ry);
            frame.radius = containerRadius;
            frame.headerBottomY = headerBottomY;
            frame.colXs = std::move(colXs);
            frame.rowYs = std::move(rowYs);
            frame.blockIndex = blockIdx;
            visuals[frameIdx] = std::move(frame);
        }

        const float tableH = std::max(1.0f, ry - tableTop);
        b.lastExactWidth = blockW;
        b.lastExactContentH = tableH;
        b.lastExactMinH = static_cast<float>(b.tableRows.size()) * (bodyLineSpacing + cellPadY * 2.0f);
        b.didWrapAtExactWidth = true;
        b.reflowStale = false;
        return ry;
    }

    bool isCalloutCollapsed(uint32_t qid) const {
        const auto it = parsed.quoteCallouts.find(qid);
        if (it == parsed.quoteCallouts.end()) return false;
        const auto& info = it->second;
        if (info.fold == CalloutFold::None) return false;
        if (printMode) {
            return info.fold == CalloutFold::Collapsed;
        }
        if (const auto ov = calloutFoldOverrides.find(info.foldKey); ov != calloutFoldOverrides.end()) {
            return ov->second;
        }
        return info.fold == CalloutFold::Collapsed;
    }

    bool isBlockHiddenByCollapse(const PreparedBlock& b) const {
        if (b.quoteIds.empty()) return false;
        const size_t checkCount = (b.kind == BlockKind::CalloutHeader)
            ? (b.quoteIds.size() - 1u)
            : b.quoteIds.size();
        for (size_t k = 0; k < checkCount; ++k) {
            if (isCalloutCollapsed(b.quoteIds[k])) return true;
        }
        return false;
    }

    bool hasVisibleBodyAfterHeader(size_t headerIdx, uint32_t qid) const {
        if (isCalloutCollapsed(qid)) return false;
        if (headerIdx + 1u >= preparedBlocks.size()) return false;
        const auto& next = preparedBlocks[headerIdx + 1u];
        return std::find(next.quoteIds.begin(), next.quoteIds.end(), qid) != next.quoteIds.end();
    }

    void pruneCalloutFoldOverrides() {
        if (calloutFoldOverrides.empty()) return;
        for (auto it = calloutFoldOverrides.begin(); it != calloutFoldOverrides.end();) {
            bool found = false;
            for (const auto& [qid, info] : parsed.quoteCallouts) {
                (void)qid;
                if (info.fold != CalloutFold::None && info.foldKey == it->first) {
                    found = true;
                    break;
                }
            }
            if (!found) it = calloutFoldOverrides.erase(it);
            else ++it;
        }
    }

    void toggleCalloutFold(uint64_t foldKey, bool currentlyCollapsed) {
        if (foldKey == 0) return;
        calloutFoldOverrides[foldKey] = !currentlyCollapsed;
        selAnchor = {};
        selFocus = {};
        hoveredHref.clear();
        reflowDirty = true;
        backbufferValid = false;
        resetPaintRetry();
        if (hwnd) {
            syncLayoutAndScrollBar();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (frameWakeCallback) frameWakeCallback();
    }

    const CalloutToggleHit* hitTestCalloutToggle(float xPx, float yPx) const {
        for (const auto& hit : calloutToggles) {
            if (ptInRectF(hit.headerRect, xPx, yPx) ||
                ptInRectF(hit.iconRect, xPx, yPx) ||
                ptInRectF(hit.chevronRect, xPx, yPx)) {
                return &hit;
            }
        }
        return nullptr;
    }

    // Stage 2 layout: positions PreparedBlocks into flat document-space VisualItems for (widthPx, heightPx)
    // without re-parsing Markdown. Uses viewport-priority incremental layout both during interactive
    // resize (>40 blocks) and on initial/full reflow of large documents (>160 blocks), scheduling
    // time-sliced background backfill so opening or scrolling large files never freezes the UI thread.
    void reflowForWidth(int widthPx, int heightPx) {
        if (blocksDirty || builtDpi != currentDpi()) {
            rebuildBlocks();
        }
        const bool largeIncremental = !printMode && preparedBlocks.size() > kLargeDocBlockThreshold;
        const bool useIncremental = (interactiveResize && !printMode && preparedBlocks.size() > 40u) || largeIncremental;
        reflowForWidthImpl(widthPx, heightPx, useIncremental, interactiveResize && resizeAnchor.valid);
        if (largeIncremental && !interactiveResize && partialVisualsActive) {
            backfillPending = true;
            backfillNextBlock = 0;
            backfillWidthPx = layoutWidthPx;
            backfillHeightPx = viewHeightPx;
            if (frameWakeCallback) {
                frameWakeCallback();
            } else if (hwnd && IsWindow(hwnd)) {
                SetTimer(hwnd, kBackfillTimerId, 1, nullptr);
            }
        }
    }

    void reflowForWidthImpl(int widthPx, int heightPx, bool interactiveMode, bool preserveAnchor) {
        if (inReflow) return;
        inReflow = true;
        LARGE_INTEGER rfStart{};
        if (!printMode) {
            QueryPerformanceCounter(&rfStart);
        }
        if (blocksDirty || builtDpi != currentDpi()) {
            rebuildBlocks();
        }
        reflowDirty = false;
        layoutWidthPx = std::max(60, widthPx);
        viewHeightPx = std::max(20, heightPx);
        if (!interactiveMode) {
            backfillPending = false;
            backfillNextBlock = 0;
            if (hwnd && IsWindow(hwnd)) {
                KillTimer(hwnd, kBackfillTimerId);
            }
        }
        visuals.clear();
        copyButtons.clear();
        calloutToggles.clear();
        for (auto& tb : textBoxes) {
            tb.hidden = false;
        }

        const int dpi = currentDpi();
        const float s = dpi / 96.0f;
        const float viewW = static_cast<float>(layoutWidthPx);
        const float basePadLeft = printMode ? 0.0f : std::round(20.0f * s);
        const float basePadRight = printMode ? 0.0f : std::round(18.0f * s);
        const float padTop = printMode ? 0.0f : std::round(8.0f * s);
        const float padBottom = printMode ? 0.0f : std::round(24.0f * s);
        const float availW = std::max(100.0f * s, viewW - basePadLeft - basePadRight);
        float padLeft = basePadLeft;
        float contentW = availW;
        if (!printMode && limitLineWidth) {
            const float maxLineW = std::round(static_cast<float>(kReadableLineWidthDp) * s);
            if (availW > maxLineW) {
                contentW = maxLineW;
                padLeft = std::max(basePadLeft, std::round((viewW - contentW) * 0.5f));
            }
        }

        const float baseFontPx = std::clamp(baseFontPt, 9, 22) * (dpi / 72.0f);
        const float bodyLineSpacing = std::ceil(baseFontPx * 1.72f);
        const float bodyLineBaseline = std::round(bodyLineSpacing * 0.72f);
        const float containerRadius = std::round(apple::kPreviewCardRadiusDp * s);
        const float listIndentStep = std::max(24.0f * s, std::round(baseFontPx * 1.75f));
        const float quoteInnerLeft = std::round(14.0f * s);
        const float quoteInnerRight = 0.0f;
        const float quoteTopPad = std::round(2.0f * s);
        const float quoteBotPad = std::round(2.0f * s);
        const float calloutPadX = std::round(14.0f * s);
        const float calloutTopPad = std::round(10.0f * s);
        const float calloutBotPad = std::round(10.0f * s);
        const float calloutCardRadius = std::min(containerRadius, std::round(10.0f * s));

        ResizeAnchor activeAnchor = resizeAnchor;
        if (preserveAnchor && (!activeAnchor.valid || activeAnchor.blockIndex >= preparedBlocks.size())) {
            activeAnchor = captureCurrentResizeAnchor();
        } else if (!preserveAnchor && interactiveMode && !activeAnchor.valid) {
            activeAnchor = captureCurrentResizeAnchor();
        }

        size_t exactStart = 0;
        size_t exactEnd = preparedBlocks.size();
        if (interactiveMode && preparedBlocks.size() > 40u) {
            std::vector<float> estHeights(preparedBlocks.size(), bodyLineSpacing);
            for (size_t i = 0; i < preparedBlocks.size(); ++i) {
                const auto& pb = preparedBlocks[i];
                if (isBlockHiddenByCollapse(pb)) {
                    estHeights[i] = 0.0f;
                    continue;
                }
                if (pb.lastExactWidth > 0.0f) {
                    const float approxW = std::max(60.0f * s, contentW - pb.listDepth * listIndentStep);
                    if (!pb.didWrapAtExactWidth && approxW >= pb.unwrappedBlockWidth + 1.0f &&
                        pb.lastExactWidth >= pb.unwrappedBlockWidth + 1.0f) {
                        estHeights[i] = std::max(1.0f, pb.lastExactContentH);
                    } else {
                        estHeights[i] = estimateScaledBlockHeight(
                            pb.lastExactWidth, pb.lastExactContentH, approxW,
                            pb.lastExactMinH > 0.0f ? pb.lastExactMinH : bodyLineSpacing);
                    }
                } else if (pb.cachedBlockHeight > 0.0f) {
                    estHeights[i] = pb.cachedBlockHeight;
                } else if ((pb.kind == BlockKind::Heading || pb.kind == BlockKind::CalloutHeader ||
                            pb.kind == BlockKind::Paragraph || pb.kind == BlockKind::CodeBlock) &&
                           pb.textBoxIndex < textBoxes.size() &&
                           textBoxes[pb.textBoxIndex].height > 0.0f) {
                    estHeights[i] = textBoxes[pb.textBoxIndex].height;
                } else if (pb.kind == BlockKind::Table && !pb.tableRows.empty()) {
                    estHeights[i] = static_cast<float>(pb.tableRows.size()) * (bodyLineSpacing + std::round(14.0f * s));
                } else if (pb.kind == BlockKind::MindmapBlock || pb.kind == BlockKind::FlowchartBlock) {
                    estHeights[i] = std::round(280.0f * s);
                } else if (pb.kind == BlockKind::MathBlock) {
                    estHeights[i] = bodyLineSpacing * 2.2f;
                }
            }
            const size_t anchorIdx = activeAnchor.valid
                ? std::min(activeAnchor.blockIndex, preparedBlocks.size() - 1u)
                : 0u;
            const ExactReflowWindow win = computeExactReflowWindow(
                estHeights, anchorIdx, static_cast<float>(viewHeightPx));
            exactStart = win.start;
            exactEnd = win.end;
        }
        visuals.reserve((exactEnd - exactStart) * 3u + 16u);

        constexpr size_t kNoVisual = static_cast<size_t>(-1);
        struct ActiveQuote {
            uint32_t id = 0;
            size_t visualIdx = kNoVisual;
            float startY = 0.0f;
            float left = 0.0f;
            float right = 0.0f;
            float contentLeft = 0.0f;
            float contentRight = 0.0f;
            float radius = 0.0f;
            float botPad = 0.0f;
            int depth = 1;
            CalloutKind callout = CalloutKind::None;
        };
        std::vector<ActiveQuote> openQuotes;

        auto currentContainerRadius = [&]() -> float {
            return containerRadius;
        };

        float y = padTop;
        std::vector<ScrollAnchor> rawAnchors;
        if (!printMode) {
            rawAnchors.reserve(preparedBlocks.size() * 2u + 4u);
        }
        auto pushAnchor = [&](int docLine, float blockY) {
            if (printMode) return;
            const double anchorY = std::max(0.0, static_cast<double>(blockY - padTop));
            rawAnchors.push_back({static_cast<double>(std::max(0, docLine)), anchorY});
        };

        auto materializeOpenQuote = [&](ActiveQuote& aq, float curBottomY) {
            if (aq.visualIdx != kNoVisual) return;
            aq.visualIdx = visuals.size();
            VisualItem qc{};
            qc.kind = VisualItem::Kind::QuoteCard;
            qc.rect = makeRectF(aq.left, aq.startY, aq.right, std::max(aq.startY + quoteTopPad, curBottomY));
            qc.radius = aq.radius;
            qc.quoteDepth = aq.depth;
            qc.callout = aq.callout;
            visuals.push_back(std::move(qc));
        };

        auto closeQuotesDownTo = [&](size_t targetDepth) {
            while (openQuotes.size() > targetDepth) {
                const auto q = openQuotes.back();
                openQuotes.pop_back();
                y += q.botPad;
                if (q.visualIdx != kNoVisual && q.visualIdx < visuals.size()) {
                    visuals[q.visualIdx].rect.bottom = y;
                }
                if (openQuotes.size() == targetDepth) {
                    y += std::round((openQuotes.empty() ? 10.0f : 8.0f) * s);
                }
            }
        };

        auto emitListMarker = [&](const PreparedBlock& b, float anchorX, float firstLineY, float firstLineBaseline, float firstLineH) {
            if (!b.isListItemStart) return;
            const float markerCenterY = firstLineY + firstLineBaseline - baseFontPx * 0.34f;
            if (b.isTask) {
                const float sz = std::clamp(std::round(baseFontPx * 0.86f), 12.0f * s, 18.0f * s);
                const float mx = anchorX - sz - std::round(7.0f * s);
                VisualItem tk{};
                tk.kind = VisualItem::Kind::TaskBox;
                tk.rect = makeRectF(mx, markerCenterY - sz * 0.5f, mx + sz, markerCenterY + sz * 0.5f);
                tk.radius = std::clamp(std::round(sz * 0.26f), std::round(3.5f * s), std::round(5.0f * s));
                tk.checked = b.taskChecked;
                visuals.push_back(std::move(tk));
            } else if (b.listOrdered) {
                size_t digits = 1;
                for (unsigned tmp = b.listIndex; tmp >= 10; tmp /= 10) ++digits;
                const float numW = std::max(listIndentStep, baseFontPx * (1.25f + 0.62f * static_cast<float>(digits)));
                float rightX = anchorX - std::round(7.0f * s);
                float leftX = rightX - numW;
                if (printMode && leftX < 0.0f) {
                    leftX = 0.0f;
                    rightX = std::max(rightX, leftX + baseFontPx * (0.9f + 0.62f * static_cast<float>(digits)));
                }
                VisualItem num{};
                num.kind = VisualItem::Kind::ListNumber;
                num.rect = makeRectF(leftX, firstLineY, rightX, firstLineY + firstLineH);
                num.label = std::to_wstring(b.listIndex) + L".";
                visuals.push_back(std::move(num));
            } else {
                const float r = std::clamp(baseFontPx * 0.16f, 2.4f * s, 3.6f * s);
                const float cx = anchorX - std::round(11.0f * s);
                VisualItem bul{};
                bul.kind = VisualItem::Kind::ListBullet;
                bul.rect = makeRectF(cx - r, markerCenterY - r, cx + r, markerCenterY + r);
                bul.listDepth = b.listDepth;
                visuals.push_back(std::move(bul));
            }
        };

        float anchorNewTopY = 0.0f;
        float anchorNewHeight = 1.0f;
        bool anchorCaptured = false;

        for (size_t i = 0; i < preparedBlocks.size(); ++i) {
            auto& b = preparedBlocks[i];
            if (isBlockHiddenByCollapse(b)) {
                auto hideBox = [&](size_t tbIdx) {
                    if (tbIdx < textBoxes.size()) textBoxes[tbIdx].hidden = true;
                };
                switch (b.kind) {
                case BlockKind::Heading:
                case BlockKind::CalloutHeader:
                case BlockKind::Paragraph:
                case BlockKind::CodeBlock:
                case BlockKind::MathBlock:
                case BlockKind::MindmapBlock:
                case BlockKind::FlowchartBlock:
                    hideBox(b.textBoxIndex);
                    break;
                case BlockKind::Table:
                    for (const auto& row : b.tableRows) {
                        for (const size_t tbIdx : row.cellBoxIndices) hideBox(tbIdx);
                    }
                    break;
                case BlockKind::Hr:
                case BlockKind::BlankSpacer:
                    break;
                }
                b.cachedBlockTopY = y;
                b.cachedBlockHeight = 0.0f;
                pushAnchor(b.sourceStartLine, y);
                continue;
            }
            const bool inExact = (i >= exactStart && i < exactEnd);

            size_t common = 0;
            while (common < openQuotes.size() && common < b.quoteIds.size() &&
                   openQuotes[common].id == b.quoteIds[common]) {
                ++common;
            }
            closeQuotesDownTo(common);

            if (inExact) {
                for (auto& oq : openQuotes) {
                    if (oq.visualIdx == kNoVisual) {
                        materializeOpenQuote(oq, y);
                    }
                }
            }

            const bool openedCalloutHeader = false;
            const float calloutTopY = y;
            for (size_t d = common; d < b.quoteIds.size(); ++d) {
                const uint32_t qid = b.quoteIds[d];
                if (openQuotes.empty() && i > 0) {
                    y += std::round(2.0f * s);
                }
                int outerListD = 0;
                if (auto it = parsed.quoteOuterListDepth.find(qid); it != parsed.quoteOuterListDepth.end()) {
                    outerListD = it->second;
                }
                int parentBaseListD = 0;
                if (!openQuotes.empty()) {
                    if (auto it = parsed.quoteOuterListDepth.find(openQuotes.back().id); it != parsed.quoteOuterListDepth.end()) {
                        parentBaseListD = it->second;
                    }
                }
                const float outerLeft = openQuotes.empty()
                    ? (padLeft + outerListD * listIndentStep)
                    : std::min(openQuotes.back().contentRight - 60.0f * s,
                               openQuotes.back().contentLeft + std::max(0, outerListD - parentBaseListD) * listIndentStep);
                const float outerRight = openQuotes.empty()
                    ? (padLeft + contentW)
                    : openQuotes.back().contentRight;

                CalloutKind ck = CalloutKind::None;
                if (auto it = parsed.quoteCallouts.find(qid); it != parsed.quoteCallouts.end()) {
                    ck = it->second.kind;
                }

                const bool isCallout = (ck != CalloutKind::None);
                const float qPadL = isCallout ? calloutPadX : quoteInnerLeft;
                const float qPadR = isCallout ? calloutPadX : quoteInnerRight;
                const float qTopP = isCallout ? calloutTopPad : quoteTopPad;
                const float qBotP = isCallout ? calloutBotPad : quoteBotPad;
                float qRadius = isCallout ? calloutCardRadius : currentContainerRadius();
                if (isCallout && !openQuotes.empty() && openQuotes.back().callout != CalloutKind::None) {
                    qRadius = apple::concentricRadius(
                        openQuotes.back().radius,
                        apple::kQuoteInnerPadDp * s,
                        apple::kMinNestedRadiusDp * s);
                }

                ActiveQuote aq{};
                aq.id = qid;
                aq.startY = y;
                aq.left = outerLeft;
                aq.right = std::max(outerLeft + 80.0f * s, outerRight);
                aq.contentLeft = aq.left + qPadL;
                aq.contentRight = std::max(aq.contentLeft + 60.0f * s, aq.right - qPadR);
                aq.radius = qRadius;
                aq.botPad = qBotP;
                aq.depth = static_cast<int>(d + 1);
                aq.callout = ck;
                if (inExact) {
                    materializeOpenQuote(aq, y + qTopP);
                }
                openQuotes.push_back(aq);

                y += qTopP;
            }

            const bool isLastInInnerQuote = !openQuotes.empty() &&
                (i + 1 >= preparedBlocks.size() ||
                 preparedBlocks[i + 1].quoteIds.size() < openQuotes.size() ||
                 preparedBlocks[i + 1].quoteIds[openQuotes.size() - 1] != openQuotes.back().id);

            const float containerLeft = openQuotes.empty() ? padLeft : openQuotes.back().contentLeft;
            const float containerRight = openQuotes.empty() ? (padLeft + contentW) : openQuotes.back().contentRight;
            int quoteBaseListDepth = 0;
            if (!openQuotes.empty()) {
                if (auto it = parsed.quoteOuterListDepth.find(openQuotes.back().id); it != parsed.quoteOuterListDepth.end()) {
                    quoteBaseListDepth = it->second;
                }
            }
            const int relListDepth = std::max(0, b.listDepth - quoteBaseListDepth);
            const float blockLeft = openQuotes.empty()
                ? (padLeft + b.listDepth * listIndentStep)
                : std::min(containerRight - 60.0f * s, containerLeft + relListDepth * listIndentStep);
            const float blockW = std::max(60.0f * s, containerRight - blockLeft);
            b.cachedTargetWidth = blockW;
            float markerAnchorX = blockLeft;
            if (!openQuotes.empty() && relListDepth == 0 && b.listDepth > 0) {
                for (const auto& oq : openQuotes) {
                    int oqListD = 0;
                    if (auto it = parsed.quoteOuterListDepth.find(oq.id); it != parsed.quoteOuterListDepth.end()) {
                        oqListD = it->second;
                    }
                    if (oqListD >= b.listDepth) {
                        markerAnchorX = oq.left;
                        break;
                    }
                }
            }

            const int endAnchorLine = std::max(b.sourceStartLine + 1, b.sourceEndLine);
            float blockSpanTopY = openedCalloutHeader ? calloutTopY : y;
            float blockSpanBotY = y;

            switch (b.kind) {
            case BlockKind::Heading: {
                const int lvl = std::clamp(b.headingLevel, 1, 6);
                if (i > 0 && openQuotes.empty()) {
                    y += std::round((lvl <= 2 ? 14.0f : 10.0f) * s);
                } else if (!openQuotes.empty() && i > 0 && preparedBlocks[i - 1].quoteIds == b.quoteIds) {
                    y += std::round(6.0f * s);
                }
                auto& tb = textBoxes[b.textBoxIndex];
                const float textTopY = y;
                float textH = tb.minLineHeight;
                if (inExact) {
                    tb.x = blockLeft;
                    tb.y = y;
                    if (!tb.layout && tb.canEvict && tb.needsReflow(blockW)) {
                        ensureTextBoxLayout(tb);
                    }
                    tb.reflowWidth(blockW);
                    textH = tb.height;
                    b.lastExactWidth = blockW;
                    b.lastExactContentH = tb.height;
                    b.lastExactMinH = tb.minLineHeight;
                    b.didWrapAtExactWidth = tb.didSoftWrap;
                    b.unwrappedBlockWidth = tb.unwrappedWidth;
                    b.reflowStale = false;
                    emitListMarker(b, markerAnchorX, tb.y, tb.firstLineBaseline, tb.minLineHeight);
                    auto hVis = VisualItem::make(VisualItem::Kind::TextBoxRef,
                        makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height), 0.0f, b.textBoxIndex);
                    hVis.isHeading = true;
                    hVis.blockIndex = i;
                    visuals.push_back(std::move(hVis));
                } else {
                    if (b.lastExactWidth > 0.0f) {
                        if (!b.didWrapAtExactWidth && blockW >= b.unwrappedBlockWidth + 1.0f &&
                            b.lastExactWidth >= b.unwrappedBlockWidth + 1.0f) {
                            textH = b.lastExactContentH;
                        } else {
                            textH = estimateScaledBlockHeight(b.lastExactWidth, b.lastExactContentH, blockW, tb.minLineHeight);
                        }
                    } else if (tb.height > 0.0f) {
                        textH = tb.height;
                    }
                    b.reflowStale = true;
                }
                y += textH;

                blockSpanTopY = openedCalloutHeader ? calloutTopY : textTopY;
                blockSpanBotY = y;
                if (lvl == 1) {
                    y += std::round(7.0f * s);
                    const float rh = std::max(1.0f, std::round(1.0f * s));
                    if (inExact) {
                        visuals.push_back(VisualItem::make(VisualItem::Kind::HeadingRule,
                            makeRectF(blockLeft, y, blockLeft + blockW, y + rh), rh * 0.5f, 0));
                    }
                    blockSpanBotY = y + rh;
                    y += isLastInInnerQuote ? std::round(4.0f * s) : std::round(13.0f * s);
                } else {
                    y += isLastInInnerQuote ? std::round(2.0f * s) : std::round(9.0f * s);
                }
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                pushAnchor(endAnchorLine, std::max(blockSpanTopY, blockSpanBotY));
                break;
            }

            case BlockKind::CalloutHeader: {
                auto& tb = textBoxes[b.textBoxIndex];
                const float iconSize = std::round(std::clamp(baseFontPx * 0.96f, 14.0f * s, 20.0f * s));
                const float iconGap = std::round(8.0f * s);
                const float chevronSize = std::round(std::clamp(baseFontPx * 0.80f, 12.0f * s, 16.0f * s));
                const float chevronGap = std::round(8.0f * s);
                const bool foldable = (b.calloutFold != CalloutFold::None);
                const bool collapsed = isCalloutCollapsed(b.calloutQuoteId);
                const float headerLeft = blockLeft;
                const float headerRight = blockLeft + blockW;
                const float titleLeft = headerLeft + iconSize + iconGap;
                const float titleRight = foldable
                    ? std::max(titleLeft + 40.0f * s, headerRight - chevronSize - chevronGap)
                    : headerRight;
                const float titleW = std::max(40.0f * s, titleRight - titleLeft);
                b.cachedTargetWidth = titleW;

                const float headerTop = y;
                const float cardTopY = openQuotes.empty() ? headerTop : openQuotes.back().startY;
                float textH = std::max(tb.minLineHeight, iconSize);
                if (inExact) {
                    tb.x = titleLeft;
                    tb.y = headerTop;
                    if (!tb.layout && tb.canEvict && tb.needsReflow(titleW)) {
                        ensureTextBoxLayout(tb);
                    }
                    tb.reflowWidth(titleW);
                    const float headerH = std::max(tb.height, iconSize);
                    if (tb.height < headerH) {
                        tb.y = headerTop + std::round((headerH - tb.height) * 0.5f);
                    }
                    textH = headerH;
                    b.lastExactWidth = titleW;
                    b.lastExactContentH = headerH;
                    b.lastExactMinH = std::max(tb.minLineHeight, iconSize);
                    b.didWrapAtExactWidth = tb.didSoftWrap;
                    b.unwrappedBlockWidth = tb.unwrappedWidth;
                    b.reflowStale = false;

                    const float opticalCenterY = tb.y + tb.firstLineBaseline - baseFontPx * 0.34f;
                    const float iconTop = std::clamp(
                        std::round(opticalCenterY - iconSize * 0.5f),
                        headerTop,
                        std::max(headerTop, headerTop + headerH - iconSize));
                    const D2D1_RECT_F iconR = makeRectF(headerLeft, iconTop, headerLeft + iconSize, iconTop + iconSize);
                    D2D1_RECT_F chevR{};
                    if (foldable) {
                        const float chevTop = std::clamp(
                            std::round(opticalCenterY - chevronSize * 0.5f),
                            headerTop,
                            std::max(headerTop, headerTop + headerH - chevronSize));
                        chevR = makeRectF(headerRight - chevronSize, chevTop, headerRight, chevTop + chevronSize);
                    }

                    const D2D1_RECT_F hdrRect = makeRectF(headerLeft, headerTop, headerRight, headerTop + headerH);
                    emitListMarker(b, markerAnchorX, tb.y, tb.firstLineBaseline, tb.minLineHeight);

                    const bool hasBody = hasVisibleBodyAfterHeader(i, b.calloutQuoteId);
                    VisualItem ch{};
                    ch.kind = VisualItem::Kind::CalloutHeader;
                    ch.rect = hdrRect;
                    ch.radius = std::round(6.0f * s);
                    ch.callout = b.calloutKind;
                    ch.calloutFold = b.calloutFold;
                    ch.calloutCollapsed = collapsed;
                    ch.calloutHasBody = hasBody;
                    ch.calloutFoldKey = b.calloutFoldKey;
                    ch.calloutCardTopY = cardTopY;
                    ch.calloutIconRect = iconR;
                    ch.calloutChevronRect = chevR;
                    ch.blockIndex = i;
                    visuals.push_back(std::move(ch));

                    auto titleVis = VisualItem::make(VisualItem::Kind::TextBoxRef,
                        makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height), 0.0f, b.textBoxIndex);
                    titleVis.isCalloutTitle = true;
                    titleVis.calloutCardTopY = cardTopY;
                    titleVis.blockIndex = i;
                    visuals.push_back(std::move(titleVis));

                    if (!printMode && foldable) {
                        const float padHit = std::round(4.0f * s);
                        const D2D1_RECT_F hitHdr = makeRectF(
                            hdrRect.left - padHit, hdrRect.top - padHit,
                            hdrRect.right + padHit, hdrRect.bottom + padHit);
                        const D2D1_RECT_F hitIcon = makeRectF(
                            iconR.left - padHit, iconR.top - padHit,
                            iconR.right + padHit, iconR.bottom + padHit);
                        const D2D1_RECT_F hitChev = makeRectF(
                            chevR.left - padHit, chevR.top - padHit,
                            chevR.right + padHit, chevR.bottom + padHit);
                        calloutToggles.push_back({hitHdr, hitIcon, hitChev, b.calloutFoldKey, collapsed});
                    }
                } else {
                    if (b.lastExactWidth > 0.0f) {
                        if (!b.didWrapAtExactWidth && titleW >= b.unwrappedBlockWidth + 1.0f &&
                            b.lastExactWidth >= b.unwrappedBlockWidth + 1.0f) {
                            textH = b.lastExactContentH;
                        } else {
                            textH = estimateScaledBlockHeight(
                                b.lastExactWidth, b.lastExactContentH, titleW, std::max(tb.minLineHeight, iconSize));
                        }
                    } else if (tb.height > 0.0f) {
                        textH = std::max(tb.height, iconSize);
                    }
                    b.reflowStale = true;
                }

                blockSpanTopY = cardTopY;
                blockSpanBotY = std::max(blockSpanTopY, headerTop + textH);
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                pushAnchor(endAnchorLine, blockSpanBotY);
                const bool hasBody = hasVisibleBodyAfterHeader(i, b.calloutQuoteId);
                y = headerTop + textH + (hasBody ? std::round(7.0f * s) : 0.0f);
                break;
            }

            case BlockKind::Paragraph: {
                auto& tb = textBoxes[b.textBoxIndex];
                const float textTopY = y;
                float textH = tb.minLineHeight;
                if (inExact) {
                    tb.x = blockLeft;
                    tb.y = y;
                    if (!tb.layout && tb.canEvict && tb.needsReflow(blockW)) {
                        ensureTextBoxLayout(tb);
                    }
                    tb.reflowWidth(blockW);
                    textH = tb.height;
                    b.lastExactWidth = blockW;
                    b.lastExactContentH = tb.height;
                    b.lastExactMinH = tb.minLineHeight;
                    b.didWrapAtExactWidth = tb.didSoftWrap;
                    b.unwrappedBlockWidth = tb.unwrappedWidth;
                    b.reflowStale = false;
                    emitListMarker(b, markerAnchorX, tb.y, tb.firstLineBaseline, bodyLineSpacing);
                    visuals.push_back(VisualItem::make(VisualItem::Kind::TextBoxRef,
                        makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height), 0.0f, b.textBoxIndex));
                } else {
                    if (b.lastExactWidth > 0.0f) {
                        if (!b.didWrapAtExactWidth && blockW >= b.unwrappedBlockWidth + 1.0f &&
                            b.lastExactWidth >= b.unwrappedBlockWidth + 1.0f) {
                            textH = b.lastExactContentH;
                        } else {
                            textH = estimateScaledBlockHeight(b.lastExactWidth, b.lastExactContentH, blockW, tb.minLineHeight);
                        }
                    } else if (tb.height > 0.0f) {
                        textH = tb.height;
                    }
                    b.reflowStale = true;
                }
                blockSpanTopY = openedCalloutHeader ? calloutTopY : textTopY;
                blockSpanBotY = std::max(blockSpanTopY, textTopY + textH);
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                pushAnchor(endAnchorLine, blockSpanBotY);
                const float afterGap = isLastInInnerQuote
                    ? 0.0f
                    : std::round((b.listDepth > 0 ? 6.0f : (!openQuotes.empty() ? 8.0f : 10.0f)) * s);
                y += textH + afterGap;
                break;
            }

            case BlockKind::CodeBlock: {
                const float cardRadius = currentContainerRadius();
                const float btnPad = std::round(apple::kCodeHeaderPadDp * s);
                const float hdrH = std::round(32.0f * s);
                const float padX = std::round(14.0f * s);
                const float padY = std::round(10.0f * s);

                auto& tb = textBoxes[b.textBoxIndex];
                const float codeInnerW = std::max(50.0f * s, blockW - padX * 2.0f);
                float textH = tb.minLineHeight;
                if (inExact) {
                    tb.x = blockLeft + padX;
                    tb.y = y + hdrH + padY;
                    if (!tb.layout && tb.canEvict && tb.needsReflow(codeInnerW)) {
                        ensureTextBoxLayout(tb);
                    }
                    tb.reflowWidth(codeInnerW);
                    textH = tb.height;
                    b.lastExactWidth = codeInnerW;
                    b.lastExactContentH = tb.height;
                    b.lastExactMinH = tb.minLineHeight;
                    b.didWrapAtExactWidth = tb.didSoftWrap;
                    b.unwrappedBlockWidth = tb.unwrappedWidth;
                    b.reflowStale = false;
                } else {
                    if (b.lastExactWidth > 0.0f) {
                        if (!b.didWrapAtExactWidth && codeInnerW >= b.unwrappedBlockWidth + 1.0f &&
                            b.lastExactWidth >= b.unwrappedBlockWidth + 1.0f) {
                            textH = b.lastExactContentH;
                        } else {
                            textH = estimateScaledBlockHeight(b.lastExactWidth, b.lastExactContentH, codeInnerW, tb.minLineHeight);
                        }
                    } else if (tb.height > 0.0f) {
                        textH = tb.height;
                    }
                    b.reflowStale = true;
                }
                const float cardH = hdrH + textH + padY * 2.0f;

                if (inExact) {
                    emitListMarker(b, markerAnchorX, y + std::round(4.0f * s), bodyLineBaseline, bodyLineSpacing);

                    const float btnW = std::round(56.0f * s);
                    const float btnH = std::max(std::round(16.0f * s), hdrH - btnPad * 2.0f);
                    const float btnRight = blockLeft + blockW - btnPad;
                    const float btnTop = y + btnPad;
                    const D2D1_RECT_F copyBtnR = makeRectF(btnRight - btnW, btnTop, btnRight, btnTop + btnH);
                    const float copyBtnRRad = apple::concentricRadius(
                        cardRadius, btnPad, std::round(apple::kMinControlRadiusDp * s));

                    VisualItem card{};
                    card.kind = VisualItem::Kind::CodeBlockCard;
                    card.rect = makeRectF(blockLeft, y, blockLeft + blockW, y + cardH);
                    card.radius = cardRadius;
                    card.label = b.codeLangDisplay;
                    card.headerBottomY = y + hdrH;
                    card.copyBtnRect = copyBtnR;
                    card.copyBtnRadius = copyBtnRRad;
                    card.blockIndex = i;
                    visuals.push_back(std::move(card));

                    copyButtons.push_back({copyBtnR, i});

                    visuals.push_back(VisualItem::make(VisualItem::Kind::TextBoxRef,
                        makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height), 0.0f, b.textBoxIndex));
                }

                blockSpanTopY = openedCalloutHeader ? calloutTopY : y;
                blockSpanBotY = std::max(blockSpanTopY, y + cardH);
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                if (inExact && b.codeBodyStartLine > b.sourceStartLine && b.codeBodyStartLine < endAnchorLine) {
                    pushAnchor(b.codeBodyStartLine, std::max(blockSpanTopY, tb.y));
                }
                pushAnchor(endAnchorLine, blockSpanBotY);

                y += cardH + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                break;
            }

            case BlockKind::MathBlock: {
                const float padX = std::round(8.0f * s);
                const float padY = std::round(8.0f * s);
                const float innerW = std::max(60.0f * s, blockW - padX * 2.0f);
                if (inExact) {
                    ensurePreparedBlockBuilt(b, baseFontPx, s);
                }
                float cardH = std::max(bodyLineSpacing + padY * 2.0f, bodyLineSpacing * 2.0f + padY * 2.0f);
                if (inExact || b.mathBuilt) {
                    const float rawW = b.mathBox ? std::max(1.0f, b.mathBox->width) : 1.0f;
                    const float rawH = b.mathBox ? b.mathBox->height() : bodyLineSpacing;
                    const float rawA = b.mathBox ? b.mathBox->ascent : bodyLineBaseline;
                    const float mathScale = (rawW > innerW) ? std::max(0.45f, innerW / rawW) : 1.0f;
                    const float scaledW = rawW * mathScale;
                    const float actualH = rawH * mathScale;
                    cardH = std::max(bodyLineSpacing + padY * 2.0f, actualH + padY * 2.0f);

                    if (inExact) {
                        emitListMarker(b, markerAnchorX, y + padY, bodyLineBaseline, bodyLineSpacing);

                        VisualItem card{};
                        card.kind = VisualItem::Kind::MathBlockCard;
                        card.rect = makeRectF(blockLeft, y, blockLeft + blockW, y + cardH);
                        card.radius = std::round(6.0f * s);
                        card.textBoxIndex = b.textBoxIndex;
                        card.blockIndex = i;
                        card.mathBox = b.mathBox;
                        card.mathScale = mathScale;
                        card.mathOriginX = (scaledW > innerW)
                            ? (blockLeft + padX)
                            : (blockLeft + padX + (innerW - scaledW) * 0.5f);
                        card.mathBaselineY = y + (cardH - actualH) * 0.5f + rawA * mathScale;
                        visuals.push_back(std::move(card));

                        auto& tb = textBoxes[b.textBoxIndex];
                        tb.x = card.rect.left;
                        tb.y = card.rect.top;
                        tb.width = blockW;
                        tb.height = cardH;
                        tb.hasHitRect = true;
                        tb.hitRect = card.rect;
                        b.lastExactWidth = blockW;
                        b.lastExactContentH = cardH;
                        b.lastExactMinH = cardH;
                        b.didWrapAtExactWidth = false;
                        b.unwrappedBlockWidth = rawW + padX * 2.0f;
                        b.reflowStale = false;
                    } else {
                        b.reflowStale = true;
                    }
                } else {
                    if (b.lastExactContentH > 0.0f) cardH = b.lastExactContentH;
                    else if (b.cachedBlockHeight > 0.0f) cardH = b.cachedBlockHeight;
                    b.reflowStale = true;
                }

                blockSpanTopY = openedCalloutHeader ? calloutTopY : y;
                blockSpanBotY = std::max(blockSpanTopY, y + cardH);
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                pushAnchor(endAnchorLine, blockSpanBotY);

                y += cardH + (isLastInInnerQuote ? 0.0f : std::round(8.0f * s));
                break;
            }

            case BlockKind::MindmapBlock: {
                if (b.mindmapIndex >= mindmapStates.size()) break;
                auto& st = mindmapStates[b.mindmapIndex];
                st.blockIndex = i;
                const float hdrH = std::round(34.0f * s);
                float cardH = (b.lastExactContentH > 0.0f)
                    ? b.lastExactContentH
                    : (b.cachedBlockHeight > 0.0f ? b.cachedBlockHeight : (hdrH + std::round(280.0f * s)));

                if (inExact) {
                    ensurePreparedBlockBuilt(b, baseFontPx, s);
                    ensureMindmapLayout(b, st, s);
                    const float cardRadius = currentContainerRadius();
                    const float btnPad = std::round(apple::kCodeHeaderPadDp * s);
                    const float natH = st.layout.height() + 56.0f * s;
                    const float canvasH = std::clamp(std::round(natH), std::round(240.0f * s), std::round(440.0f * s));
                    cardH = hdrH + canvasH;

                    emitListMarker(b, markerAnchorX, y + std::round(6.0f * s), bodyLineBaseline, bodyLineSpacing);

                    st.cardRect = makeRectF(blockLeft, y, blockLeft + blockW, y + cardH);
                    st.headerRect = makeRectF(blockLeft, y, blockLeft + blockW, y + hdrH);
                    st.canvasRect = makeRectF(blockLeft + 1.0f, y + hdrH, blockLeft + blockW - 1.0f, y + cardH - 1.0f);
                    st.cardRadius = cardRadius;
                    st.btnRadius = apple::concentricRadius(
                        cardRadius, btnPad, std::round(apple::kMinControlRadiusDp * s));

                    const float btnH = std::max(std::round(18.0f * s), hdrH - btnPad * 2.0f);
                    const float btnTop = y + btnPad;
                    const float btnGap = std::round(4.0f * s);
                    const float minTitleReserve = blockLeft + std::round(96.0f * s);
                    float curRight = blockLeft + blockW - btnPad;

                    auto placeBtn = [&](float w) -> D2D1_RECT_F {
                        if (curRight - w < minTitleReserve) return makeRectF(0, 0, 0, 0);
                        D2D1_RECT_F r = makeRectF(curRight - w, btnTop, curRight, btnTop + btnH);
                        curRight = r.left - btnGap;
                        return r;
                    };

                    st.toolbar = {};
                    st.toolbar.fitBtnRect = placeBtn(std::round((englishUi ? 38.0f : 44.0f) * s));
                    st.toolbar.zoomInBtnRect = placeBtn(std::round(24.0f * s));
                    st.toolbar.zoomPctRect = placeBtn(std::round(40.0f * s));
                    st.toolbar.zoomOutBtnRect = placeBtn(std::round(24.0f * s));
                    curRight -= std::round(3.0f * s);
                    st.toolbar.layoutBtnRect = placeBtn(std::round((englishUi ? 76.0f : 68.0f) * s));

                    if (!st.userModifiedView) {
                        fitMindmapToCanvas(b.mindmapIndex, s);
                    }

                    VisualItem card{};
                    card.kind = VisualItem::Kind::MindmapCard;
                    card.rect = st.cardRect;
                    card.radius = cardRadius;
                    card.textBoxIndex = b.textBoxIndex;
                    card.blockIndex = i;
                    card.mindmapIndex = b.mindmapIndex;
                    card.headerBottomY = y + hdrH;
                    visuals.push_back(std::move(card));

                    auto& tb = textBoxes[b.textBoxIndex];
                    tb.x = st.cardRect.left;
                    tb.y = st.cardRect.top;
                    tb.width = blockW;
                    tb.height = cardH;
                    tb.hasHitRect = false;
                    b.lastExactWidth = blockW;
                    b.lastExactContentH = cardH;
                    b.lastExactMinH = cardH;
                    b.didWrapAtExactWidth = false;
                    b.reflowStale = false;
                } else {
                    b.reflowStale = true;
                }

                blockSpanTopY = openedCalloutHeader ? calloutTopY : y;
                blockSpanBotY = std::max(blockSpanTopY, y + cardH);
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                pushAnchor(endAnchorLine, blockSpanBotY);

                y += cardH + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                break;
            }

            case BlockKind::FlowchartBlock: {
                if (b.flowchartIndex >= flowchartStates.size()) break;
                auto& st = flowchartStates[b.flowchartIndex];
                st.blockIndex = i;
                const float hdrH = std::round(34.0f * s);
                float cardH = (b.lastExactContentH > 0.0f)
                    ? b.lastExactContentH
                    : (b.cachedBlockHeight > 0.0f ? b.cachedBlockHeight : (hdrH + std::round(260.0f * s)));

                if (inExact) {
                    ensurePreparedBlockBuilt(b, baseFontPx, s);
                    ensureFlowchartLayout(b, st, s);
                    const float cardRadius = currentContainerRadius();
                    const float btnPad = std::round(apple::kCodeHeaderPadDp * s);
                    const float natH = st.layout.height() + 56.0f * s;
                    const float canvasH = std::clamp(std::round(natH), std::round(210.0f * s), std::round(440.0f * s));
                    cardH = hdrH + canvasH;

                    emitListMarker(b, markerAnchorX, y + std::round(6.0f * s), bodyLineBaseline, bodyLineSpacing);

                    st.cardRect = makeRectF(blockLeft, y, blockLeft + blockW, y + cardH);
                    st.headerRect = makeRectF(blockLeft, y, blockLeft + blockW, y + hdrH);
                    st.canvasRect = makeRectF(blockLeft + 1.0f, y + hdrH, blockLeft + blockW - 1.0f, y + cardH - 1.0f);
                    st.cardRadius = cardRadius;
                    st.btnRadius = apple::concentricRadius(
                        cardRadius, btnPad, std::round(apple::kMinControlRadiusDp * s));

                    const float btnH = std::max(std::round(18.0f * s), hdrH - btnPad * 2.0f);
                    const float btnTop = y + btnPad;
                    const float btnGap = std::round(4.0f * s);
                    const float minTitleReserve = blockLeft + std::round(96.0f * s);
                    float curRight = blockLeft + blockW - btnPad;
                    auto placeBtn = [&](float w) -> D2D1_RECT_F {
                        if (curRight - w < minTitleReserve) return makeRectF(0, 0, 0, 0);
                        D2D1_RECT_F r = makeRectF(curRight - w, btnTop, curRight, btnTop + btnH);
                        curRight = r.left - btnGap;
                        return r;
                    };

                    st.toolbar = {};
                    st.toolbar.fitBtnRect = placeBtn(std::round((englishUi ? 38.0f : 44.0f) * s));
                    st.toolbar.zoomInBtnRect = placeBtn(std::round(24.0f * s));
                    st.toolbar.zoomPctRect = placeBtn(std::round(40.0f * s));
                    st.toolbar.zoomOutBtnRect = placeBtn(std::round(24.0f * s));

                    if (!st.userModifiedView) {
                        fitFlowchartToCanvas(b.flowchartIndex, s);
                    }

                    VisualItem card{};
                    card.kind = VisualItem::Kind::FlowchartCard;
                    card.rect = st.cardRect;
                    card.radius = cardRadius;
                    card.textBoxIndex = b.textBoxIndex;
                    card.blockIndex = i;
                    card.flowchartIndex = b.flowchartIndex;
                    card.headerBottomY = y + hdrH;
                    visuals.push_back(std::move(card));

                    auto& tb = textBoxes[b.textBoxIndex];
                    tb.x = st.cardRect.left;
                    tb.y = st.cardRect.top;
                    tb.width = blockW;
                    tb.height = cardH;
                    tb.hasHitRect = false;
                    b.lastExactWidth = blockW;
                    b.lastExactContentH = cardH;
                    b.lastExactMinH = cardH;
                    b.didWrapAtExactWidth = false;
                    b.reflowStale = false;
                } else {
                    b.reflowStale = true;
                }

                blockSpanTopY = openedCalloutHeader ? calloutTopY : y;
                blockSpanBotY = std::max(blockSpanTopY, y + cardH);
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                pushAnchor(endAnchorLine, blockSpanBotY);

                y += cardH + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                break;
            }

            case BlockKind::Hr: {
                if (inExact) {
                    emitListMarker(b, markerAnchorX, y, bodyLineBaseline, bodyLineSpacing);
                }
                blockSpanTopY = openedCalloutHeader ? calloutTopY : y;
                y += std::round(8.0f * s);
                const float hh = std::max(1.0f, std::round(1.5f * s));
                if (inExact) {
                    visuals.push_back(VisualItem::make(VisualItem::Kind::HrLine,
                        makeRectF(blockLeft, y, blockLeft + blockW, y + hh), hh * 0.5f, 0));
                }
                blockSpanBotY = std::max(blockSpanTopY, y + hh);
                b.lastExactWidth = blockW;
                b.lastExactContentH = std::max(1.0f, blockSpanBotY - blockSpanTopY);
                b.lastExactMinH = b.lastExactContentH;
                b.didWrapAtExactWidth = false;
                b.reflowStale = !inExact;
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                pushAnchor(endAnchorLine, blockSpanBotY);
                y += isLastInInnerQuote ? std::round(4.0f * s) : std::round(16.0f * s);
                break;
            }

            case BlockKind::BlankSpacer: {
                blockSpanTopY = openedCalloutHeader ? calloutTopY : y;
                if (b.blankLines > 0) {
                    y += static_cast<float>(b.blankLines) * bodyLineSpacing;
                }
                blockSpanBotY = std::max(blockSpanTopY, y);
                b.lastExactWidth = blockW;
                b.lastExactContentH = std::max(1.0f, blockSpanBotY - blockSpanTopY);
                b.lastExactMinH = b.lastExactContentH;
                b.didWrapAtExactWidth = false;
                b.reflowStale = !inExact;
                pushAnchor(b.sourceStartLine, blockSpanTopY);
                pushAnchor(endAnchorLine, blockSpanBotY);
                break;
            }

            case BlockKind::Table: {
                if (b.tableRows.empty() || b.tableCols <= 0) break;
                const float cellPadY = std::round(7.0f * s);
                if (inExact) {
                    emitListMarker(b, markerAnchorX, y + cellPadY, bodyLineBaseline, bodyLineSpacing);
                    const float ry = solveAndLayoutTableBlock(
                        i, b, blockLeft, blockW, y, s, bodyLineSpacing, currentContainerRadius(),
                        true, openedCalloutHeader, calloutTopY, &rawAnchors, padTop);
                    const float tableTop = std::round(y);
                    blockSpanTopY = openedCalloutHeader ? calloutTopY : tableTop;
                    blockSpanBotY = std::max(tableTop, ry);
                    pushAnchor(endAnchorLine, blockSpanBotY);
                    y = ry + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                } else {
                    const float minTableH = static_cast<float>(b.tableRows.size()) * (bodyLineSpacing + cellPadY * 2.0f);
                    const float estH = (b.lastExactWidth > 0.0f)
                        ? estimateScaledBlockHeight(b.lastExactWidth, b.lastExactContentH, blockW, minTableH)
                        : (b.cachedBlockHeight > 0.0f ? b.cachedBlockHeight : minTableH);
                    const float tableTop = std::round(y);
                    const float ry = tableTop + estH;
                    blockSpanTopY = openedCalloutHeader ? calloutTopY : tableTop;
                    blockSpanBotY = std::max(tableTop, ry);
                    b.reflowStale = true;
                    pushAnchor(b.sourceStartLine, blockSpanTopY);
                    pushAnchor(endAnchorLine, blockSpanBotY);
                    y = ry + (isLastInInnerQuote ? 0.0f : std::round(10.0f * s));
                }
                break;
            }
            }

            b.cachedBlockTopY = blockSpanTopY;
            b.cachedBlockHeight = std::max(1.0f, blockSpanBotY - blockSpanTopY);
            if (activeAnchor.valid && i == activeAnchor.blockIndex) {
                anchorNewTopY = b.cachedBlockTopY;
                anchorNewHeight = b.cachedBlockHeight;
                anchorCaptured = true;
            }
        }

        closeQuotesDownTo(0);

        contentHeightPx = std::max(static_cast<float>(viewHeightPx), y + padBottom);
        partialVisualsActive = !printMode && (exactStart > 0u || exactEnd < preparedBlocks.size());
        if (partialVisualsActive && exactEnd > exactStart) {
            exactWindowTopY = (exactStart == 0u) ? 0.0f : preparedBlocks[exactStart].cachedBlockTopY;
            exactWindowBotY = (exactEnd >= preparedBlocks.size())
                ? contentHeightPx
                : (preparedBlocks[exactEnd - 1u].cachedBlockTopY + preparedBlocks[exactEnd - 1u].cachedBlockHeight);
        } else {
            exactWindowTopY = 0.0f;
            exactWindowBotY = contentHeightPx;
        }

        if (!printMode) {
            const double contentScrollEndY = std::max(
                0.0, static_cast<double>(contentHeightPx) - static_cast<double>(padTop));
            scrollAnchors = normalizeScrollAnchors(
                std::move(rawAnchors), std::max(1, totalSourceLines), contentScrollEndY);
        }
        const float maxS = maxScrollPx();
        if (savedScrollRatio >= 0.0) {
            scrollYPx = std::clamp(static_cast<float>(savedScrollRatio * static_cast<double>(maxS)), 0.0f, maxS);
            savedScrollRatio = -1.0;
        } else if (preserveAnchor && anchorCaptured) {
            scrollYPx = resolveAnchoredScrollY(activeAnchor, anchorNewTopY, anchorNewHeight, maxS);
        } else {
            scrollYPx = std::clamp(scrollYPx, 0.0f, maxS);
        }
        if (smoothActive) {
            smoothCurrentY = std::clamp(smoothCurrentY, 0.0, static_cast<double>(maxS));
            smoothTargetY = std::clamp(smoothTargetY, 0.0, static_cast<double>(maxS));
        }
        rebuildSpatialBins();
        invalidateAllTiles();
        shrinkVectorIfOversized(visuals);
        shrinkVectorIfOversized(copyButtons);
        shrinkVectorIfOversized(calloutToggles);
        if (!printMode && qpcFreq.QuadPart > 0) {
            LARGE_INTEGER rfEnd{};
            QueryPerformanceCounter(&rfEnd);
            if (rfEnd.QuadPart >= rfStart.QuadPart) {
                accumulatedReflowMs += static_cast<double>(rfEnd.QuadPart - rfStart.QuadPart) * 1000.0 /
                                       static_cast<double>(qpcFreq.QuadPart);
            }
        }
        inReflow = false;
    }

    void ensureViewportVisualsReady() {
        if (!partialVisualsActive || printMode || blocksDirty || reflowDirty || inReflow) return;
        const float visTop = std::max(0.0f, scrollYPx);
        const float visBot = visTop + static_cast<float>(viewHeightPx);
        if (visTop < exactWindowTopY - 2.0f || visBot > exactWindowBotY + 2.0f) {
            resizeAnchor = captureCurrentResizeAnchor();
            reflowForWidthImpl(layoutWidthPx, viewHeightPx, true, resizeAnchor.valid);
            resizeAnchor = {};
        }
    }

    void stepBackfill(double budgetMs) {
        if (!backfillPending || interactiveResize || printMode) return;
        if (blocksDirty || reflowDirty || layoutWidthPx != backfillWidthPx || viewHeightPx != backfillHeightPx) {
            backfillPending = false;
            backfillNextBlock = 0;
            if (hwnd && IsWindow(hwnd)) {
                KillTimer(hwnd, kBackfillTimerId);
            }
            return;
        }
        if (preparedBlocks.empty()) {
            backfillPending = false;
            partialVisualsActive = false;
            return;
        }

        LARGE_INTEGER bfStart{};
        QueryPerformanceCounter(&bfStart);
        const double invFreqMs = (qpcFreq.QuadPart > 0) ? (1000.0 / static_cast<double>(qpcFreq.QuadPart)) : 0.0;

        const int dpi = currentDpi();
        const float s = dpi / 96.0f;
        const float baseFontPx = std::clamp(baseFontPt, 9, 22) * (dpi / 72.0f);
        const float bodyLineSpacing = std::ceil(baseFontPx * 1.72f);
        const float containerRadius = std::round(apple::kPreviewCardRadiusDp * s);
        const float padX = std::round(14.0f * s);
        const bool largeDoc = preparedBlocks.size() > kLargeDocBlockThreshold;
        const float vh = static_cast<float>(std::max(1, viewHeightPx));
        const float keepTop = scrollYPx - 6.0f * vh;
        const float keepBot = scrollYPx + 8.0f * vh;

        auto maybeEvictBox = [&](LaidOutTextBox& tb, float topY, float botY) {
            if (!largeDoc || !tb.canEvict || !tb.layout || !tb.hasMeasuredOnce) return;
            if (botY < keepTop || topY > keepBot) {
                tb.layout.reset();
                for (auto& ia : tb.inlineObjects) {
                    if (!ia.obj) continue;
                    ComPtr<CodePillInlineObject> pill;
                    if (SUCCEEDED(ia.obj->QueryInterface(IID_MoyingCodePill, reinterpret_cast<void**>(pill.put()))) && pill) {
                        pill->releaseCachedGeometries();
                    }
                }
            }
        };

        while (backfillNextBlock < preparedBlocks.size()) {
            auto& b = preparedBlocks[backfillNextBlock];
            if (b.reflowStale && !isBlockHiddenByCollapse(b)) {
                const float blockW = std::max(60.0f * s, b.cachedTargetWidth);
                switch (b.kind) {
                case BlockKind::Heading:
                case BlockKind::CalloutHeader:
                case BlockKind::Paragraph: {
                    auto& tb = textBoxes[b.textBoxIndex];
                    if (!tb.layout && tb.canEvict && tb.needsReflow(blockW)) {
                        ensureTextBoxLayout(tb);
                    }
                    tb.reflowWidth(blockW);
                    b.lastExactWidth = blockW;
                    b.lastExactContentH = tb.height;
                    b.lastExactMinH = tb.minLineHeight;
                    b.didWrapAtExactWidth = tb.didSoftWrap;
                    b.unwrappedBlockWidth = tb.unwrappedWidth;
                    b.reflowStale = false;
                    maybeEvictBox(tb, b.cachedBlockTopY, b.cachedBlockTopY + b.cachedBlockHeight);
                    break;
                }
                case BlockKind::CodeBlock: {
                    auto& tb = textBoxes[b.textBoxIndex];
                    const float codeInnerW = std::max(50.0f * s, blockW - padX * 2.0f);
                    if (!tb.layout && tb.canEvict && tb.needsReflow(codeInnerW)) {
                        ensureTextBoxLayout(tb);
                    }
                    tb.reflowWidth(codeInnerW);
                    b.lastExactWidth = codeInnerW;
                    b.lastExactContentH = tb.height;
                    b.lastExactMinH = tb.minLineHeight;
                    b.didWrapAtExactWidth = tb.didSoftWrap;
                    b.unwrappedBlockWidth = tb.unwrappedWidth;
                    b.reflowStale = false;
                    maybeEvictBox(tb, b.cachedBlockTopY, b.cachedBlockTopY + b.cachedBlockHeight);
                    break;
                }
                case BlockKind::Table: {
                    solveAndLayoutTableBlock(
                        backfillNextBlock, b, 0.0f, blockW, b.cachedBlockTopY, s,
                        bodyLineSpacing, containerRadius, false, false, 0.0f, nullptr, 0.0f);
                    for (const auto& row : b.tableRows) {
                        for (const size_t tbIdx : row.cellBoxIndices) {
                            maybeEvictBox(textBoxes[tbIdx], b.cachedBlockTopY, b.cachedBlockTopY + b.cachedBlockHeight);
                        }
                    }
                    break;
                }
                case BlockKind::MathBlock: {
                    ensurePreparedBlockBuilt(b, baseFontPx, s);
                    const float mathPadX = std::round(8.0f * s);
                    const float mathPadY = std::round(8.0f * s);
                    const float innerW = std::max(60.0f * s, blockW - mathPadX * 2.0f);
                    const float rawW = b.mathBox ? std::max(1.0f, b.mathBox->width) : 1.0f;
                    const float rawH = b.mathBox ? b.mathBox->height() : bodyLineSpacing;
                    const float mathScale = (rawW > innerW) ? std::max(0.45f, innerW / rawW) : 1.0f;
                    const float cardH = std::max(bodyLineSpacing + mathPadY * 2.0f, rawH * mathScale + mathPadY * 2.0f);
                    b.lastExactWidth = blockW;
                    b.lastExactContentH = cardH;
                    b.lastExactMinH = cardH;
                    b.didWrapAtExactWidth = false;
                    b.unwrappedBlockWidth = rawW + mathPadX * 2.0f;
                    b.reflowStale = false;
                    break;
                }
                case BlockKind::MindmapBlock: {
                    ensurePreparedBlockBuilt(b, baseFontPx, s);
                    if (b.mindmapIndex < mindmapStates.size()) {
                        auto& st = mindmapStates[b.mindmapIndex];
                        ensureMindmapLayout(b, st, s);
                        const float hdrH = std::round(34.0f * s);
                        const float natH = st.layout.height() + 56.0f * s;
                        const float canvasH = std::clamp(std::round(natH), std::round(240.0f * s), std::round(440.0f * s));
                        b.lastExactWidth = blockW;
                        b.lastExactContentH = hdrH + canvasH;
                        b.lastExactMinH = hdrH + canvasH;
                        b.didWrapAtExactWidth = false;
                    }
                    b.reflowStale = false;
                    break;
                }
                case BlockKind::FlowchartBlock: {
                    ensurePreparedBlockBuilt(b, baseFontPx, s);
                    if (b.flowchartIndex < flowchartStates.size()) {
                        auto& st = flowchartStates[b.flowchartIndex];
                        ensureFlowchartLayout(b, st, s);
                        const float hdrH = std::round(34.0f * s);
                        const float natH = st.layout.height() + 56.0f * s;
                        const float canvasH = std::clamp(std::round(natH), std::round(210.0f * s), std::round(440.0f * s));
                        b.lastExactWidth = blockW;
                        b.lastExactContentH = hdrH + canvasH;
                        b.lastExactMinH = hdrH + canvasH;
                        b.didWrapAtExactWidth = false;
                    }
                    b.reflowStale = false;
                    break;
                }
                default:
                    b.reflowStale = false;
                    break;
                }
            }
            ++backfillNextBlock;
            if (invFreqMs > 0.0) {
                LARGE_INTEGER bfNow{};
                QueryPerformanceCounter(&bfNow);
                const double elapsedMs = static_cast<double>(bfNow.QuadPart - bfStart.QuadPart) * invFreqMs;
                if (elapsedMs >= budgetMs) {
                    break;
                }
            }
        }

        if (!printMode && qpcFreq.QuadPart > 0) {
            LARGE_INTEGER bfEnd{};
            QueryPerformanceCounter(&bfEnd);
            if (bfEnd.QuadPart >= bfStart.QuadPart) {
                accumulatedReflowMs += static_cast<double>(bfEnd.QuadPart - bfStart.QuadPart) * invFreqMs;
            }
        }

        if (backfillNextBlock >= preparedBlocks.size()) {
            backfillPending = false;
            backfillNextBlock = 0;
            if (hwnd && IsWindow(hwnd)) {
                KillTimer(hwnd, kBackfillTimerId);
            }
            const ResizeAnchor settleAnchor = captureCurrentResizeAnchor();
            resizeAnchor = settleAnchor;
            reflowForWidthImpl(layoutWidthPx, viewHeightPx, false, settleAnchor.valid);
            resizeAnchor = {};
            updateScrollBar(false);
            if (hwnd && IsWindow(hwnd)) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (!frameWakeCallback && hwnd && IsWindow(hwnd)) {
            SetTimer(hwnd, kBackfillTimerId, 1, nullptr);
        }
    }

    void rebuildSpatialBins() {
        if (printMode) {
            visualBins.clear();
            textBoxBins.clear();
            return;
        }
        const float safeContentH = (std::isfinite(contentHeightPx) && contentHeightPx > 0.0f)
            ? std::min(contentHeightPx, 1e8f) : 0.0f;
        const int numBins = std::max(1, static_cast<int>(std::ceil(safeContentH / kSpatialBinH)) + 1);
        visualBins.assign(static_cast<size_t>(numBins), {});
        textBoxBins.assign(static_cast<size_t>(numBins), {});
        drawStampGen = 0;

        constexpr float kBinPad = 4.0f;
        auto binRange = [&](float rawTop, float rawBot, int& outB0, int& outB1) -> bool {
            if (!std::isfinite(rawTop) || !std::isfinite(rawBot)) return false;
            const float top = std::min(rawTop, rawBot);
            const float bot = std::max(rawTop, rawBot);
            const float f0 = std::floor((top - kBinPad) / kSpatialBinH);
            const float f1 = std::floor((bot + kBinPad) / kSpatialBinH);
            if (!std::isfinite(f0) || !std::isfinite(f1)) return false;
            outB0 = std::clamp(static_cast<int>(std::clamp(f0, 0.0f, static_cast<float>(numBins - 1))), 0, numBins - 1);
            outB1 = std::clamp(static_cast<int>(std::clamp(f1, static_cast<float>(outB0), static_cast<float>(numBins - 1))), outB0, numBins - 1);
            return true;
        };
        for (size_t i = 0; i < visuals.size(); ++i) {
            auto& item = visuals[i];
            item.lastDrawStamp = 0;
            int b0 = 0, b1 = 0;
            if (!binRange(item.rect.top, item.rect.bottom, b0, b1)) continue;
            for (int b = b0; b <= b1; ++b) {
                visualBins[static_cast<size_t>(b)].push_back(static_cast<uint32_t>(i));
            }
        }
        if (partialVisualsActive) {
            for (const auto& item : visuals) {
                if ((item.kind == VisualItem::Kind::TextBoxRef || item.kind == VisualItem::Kind::MathBlockCard) &&
                    item.textBoxIndex < textBoxes.size()) {
                    const auto& tb = textBoxes[item.textBoxIndex];
                    const float top = tb.hasHitRect ? tb.hitRect.top : tb.y;
                    const float bot = tb.hasHitRect ? tb.hitRect.bottom : (tb.y + tb.height);
                    int b0 = 0, b1 = 0;
                    if (!binRange(top, bot, b0, b1)) continue;
                    for (int b = b0; b <= b1; ++b) {
                        textBoxBins[static_cast<size_t>(b)].push_back(static_cast<uint32_t>(item.textBoxIndex));
                    }
                }
            }
        } else {
            for (size_t i = 0; i < textBoxes.size(); ++i) {
                const auto& tb = textBoxes[i];
                if (tb.hidden) continue;
                const float top = tb.hasHitRect ? tb.hitRect.top : tb.y;
                const float bot = tb.hasHitRect ? tb.hitRect.bottom : (tb.y + tb.height);
                int b0 = 0, b1 = 0;
                if (!binRange(top, bot, b0, b1)) continue;
                for (int b = b0; b <= b1; ++b) {
                    textBoxBins[static_cast<size_t>(b)].push_back(static_cast<uint32_t>(i));
                }
            }
        }
    }

    // ----------------------------------------------------------------------------
    // [SECTION:SCROLL_AND_SMOOTH_ANIMATION] Scrollbar sync and QPC exponential-decay smooth scrolling
    // ----------------------------------------------------------------------------

    void updateScrollBar(bool userActivity = false) {
        if (!hwnd) return;
        const int totalPx = static_cast<int>(std::ceil(contentHeightPx));
        const int pagePx = std::max(1, viewHeightPx);
        const int posPx = std::clamp(static_cast<int>(std::lround(scrollYPx)), 0, std::max(0, totalPx - pagePx));
        const int maxVal = std::max(0, totalPx - 1);
        const bool changed = (maxVal != lastSbMax || pagePx != lastSbPage || posPx != lastSbPos);
        lastSbMax = maxVal;
        lastSbPage = pagePx;
        lastSbPos = posPx;
        if ((changed || userActivity) && scrollMetricsCallback) {
            scrollMetricsCallback(userActivity);
        }
    }

    // Syncs layout to current client rect; re-checks rect once after scrollbar update in case
    // showing/hiding host scrollbars changed the viewport dimensions.
    void syncLayoutAndScrollBar() {
        if (!hwnd || inLayoutSync || deferLayoutSync) return;
        inLayoutSync = true;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w1 = std::max(1, static_cast<int>(rc.right - rc.left));
        const int h1 = std::max(1, static_cast<int>(rc.bottom - rc.top));
        if (blocksDirty || reflowDirty || w1 != layoutWidthPx || h1 != viewHeightPx) {
            reflowForWidth(w1, h1);
            updateScrollBar();
            RECT rc2{};
            GetClientRect(hwnd, &rc2);
            const int w2 = std::max(1, static_cast<int>(rc2.right - rc2.left));
            const int h2 = std::max(1, static_cast<int>(rc2.bottom - rc2.top));
            if (w2 != w1 || h2 != h1) {
                reflowForWidth(w2, h2);
                updateScrollBar();
            }
        }
        inLayoutSync = false;
    }

    void setScrollYPx(float nextY, bool notify) {
        const float clamped = std::clamp(nextY, 0.0f, maxScrollPx());
        const int prevPixel = static_cast<int>(std::lround(scrollYPx));
        const int nextPixel = static_cast<int>(std::lround(clamped));
        scrollYPx = clamped;
        ensureViewportVisualsReady();
        if (nextPixel == prevPixel) return;
        scrollDir = (nextPixel > prevPixel) ? 1 : -1;
        backbufferValid = false;
        updateScrollBar(notify && !suppressScrollCb);
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        if (notify && !suppressScrollCb && scrollCallback) {
            scrollCallback();
        }
        if (!smoothActive) {
            scheduleLayoutEviction();
        }
    }

    float wheelStepPx() const {
        UINT wheelLines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &wheelLines, 0);
        if (wheelLines == WHEEL_PAGESCROLL) {
            return std::max(48.0f, static_cast<float>(viewHeightPx) * 0.85f);
        }
        const float linePx = std::clamp(baseFontPt, 9, 22) * (currentDpi() / 72.0f) * 1.55f;
        return std::max(24.0f, linePx * static_cast<float>(std::max(1u, wheelLines)));
    }

    void cancelSmoothScroll() noexcept {
        if (smoothActive) {
            smoothActive = false;
            smoothFast = false;
            if (hwnd) KillTimer(hwnd, kSmoothTimerId);
        }
        smoothCurrentY = static_cast<double>(scrollYPx);
        smoothTargetY = smoothCurrentY;
    }

    void smoothScrollTo(double targetY, bool fastResponse, bool notify) {
        const double maxS = static_cast<double>(maxScrollPx());
        const double clamped = std::clamp(targetY, 0.0, maxS);
        if (!hwnd || !IsWindowVisible(hwnd)) {
            cancelSmoothScroll();
            setScrollYPx(static_cast<float>(clamped), notify);
            return;
        }
        if (!smoothActive) {
            smoothCurrentY = static_cast<double>(scrollYPx);
        }
        smoothTargetY = clamped;
        smoothFast = fastResponse;
        smoothNotify = notify;
        if (std::abs(smoothTargetY - smoothCurrentY) < 0.5) {
            cancelSmoothScroll();
            setScrollYPx(static_cast<float>(clamped), notify);
            if (frameWakeCallback) {
                frameWakeCallback();
            }
            return;
        }
        if (!smoothActive) {
            smoothActive = true;
            if (frameWakeCallback) {
                const double framePeriod = 1.0 / std::clamp(monitorRefreshHz(), 30.0, 500.0);
                LARGE_INTEGER nowQpc{};
                QueryPerformanceCounter(&nowQpc);
                double sinceStepSec = framePeriod;
                if (qpcFreq.QuadPart > 0 && smoothLastStepQpc > 0 && nowQpc.QuadPart >= smoothLastStepQpc) {
                    sinceStepSec = static_cast<double>(nowQpc.QuadPart - smoothLastStepQpc) /
                                   static_cast<double>(qpcFreq.QuadPart);
                }
                if (sinceStepSec > 0.5 * framePeriod && qpcFreq.QuadPart > 0) {
                    const double initDt = std::clamp(sinceStepSec, 0.002, framePeriod);
                    const LONGLONG deltaTicks = std::max<LONGLONG>(
                        1, static_cast<LONGLONG>(std::llround(initDt * static_cast<double>(qpcFreq.QuadPart))));
                    smoothLastTick.QuadPart = nowQpc.QuadPart - deltaTicks;
                    stepSmoothScrollAt(nowQpc.QuadPart, false);
                } else {
                    smoothLastTick = nowQpc;
                }
                frameWakeCallback();
            } else {
                QueryPerformanceCounter(&smoothLastTick);
                SetTimer(hwnd, kSmoothTimerId, frameIntervalMs(), nullptr);
            }
        }
    }

    void notifyUserScrollInput() {
        if (userScrollInputCallback) {
            userScrollInputCallback();
        }
    }

    void smoothScrollBy(double deltaY, bool touchpadLike) {
        if (std::abs(deltaY) < 0.01) return;
        notifyUserScrollInput();
        if (!smoothActive) {
            smoothCurrentY = static_cast<double>(scrollYPx);
            smoothTargetY = smoothCurrentY;
        } else {
            const double remaining = smoothTargetY - smoothCurrentY;
            if ((remaining > 2.0 && deltaY < 0.0) || (remaining < -2.0 && deltaY > 0.0)) {
                smoothTargetY = smoothCurrentY;
            }
        }
        const double desiredTarget = smoothTargetY + deltaY;
        const double maxS = static_cast<double>(maxScrollPx());
        if (overscrollCallback &&
            ((deltaY > 0.0 && desiredTarget > maxS + 0.5) ||
             (deltaY < 0.0 && desiredTarget < -0.5))) {
            overscrollCallback(deltaY);
        }
        smoothScrollTo(desiredTarget, touchpadLike, true);
    }

    // Advances smooth scroll with QPC frame-rate-independent exponential decay (faster lambda for touchpad).
    void stepSmoothScrollAt(LONGLONG nowQpcVal, bool allowUpdateWindow) {
        if (!smoothActive) {
            if (hwnd && !frameWakeCallback) KillTimer(hwnd, kSmoothTimerId);
            return;
        }
        const double maxS = static_cast<double>(maxScrollPx());
        smoothTargetY = std::clamp(smoothTargetY, 0.0, maxS);

        LARGE_INTEGER now{};
        if (nowQpcVal > 0) {
            now.QuadPart = nowQpcVal;
        } else {
            QueryPerformanceCounter(&now);
        }
        double dt = 0.016;
        if (qpcFreq.QuadPart > 0 && smoothLastTick.QuadPart > 0) {
            dt = static_cast<double>(now.QuadPart - smoothLastTick.QuadPart) /
                 static_cast<double>(qpcFreq.QuadPart);
            dt = std::clamp(dt, 0.001, 0.050);
        }
        smoothLastTick = now;
        smoothLastStepQpc = now.QuadPart;

        const double diff = smoothTargetY - smoothCurrentY;
        const bool notify = smoothNotify;
        if (std::abs(diff) <= 0.6) {
            smoothCurrentY = smoothTargetY;
            smoothActive = false;
            smoothFast = false;
            if (hwnd && !frameWakeCallback) KillTimer(hwnd, kSmoothTimerId);
            setScrollYPx(static_cast<float>(smoothTargetY), notify);
            scheduleLayoutEviction();
            if (allowUpdateWindow && hwnd) UpdateWindow(hwnd);
            return;
        }

        const double lambda = smoothFast ? 44.0 : 25.0;
        const double alpha = 1.0 - std::exp(-lambda * dt);
        double step = diff * alpha;
        const double minStep = std::min(std::abs(diff), 0.75 * (dt * 60.0));
        if (std::abs(step) < minStep) {
            step = (diff > 0.0) ? minStep : -minStep;
        }
        smoothCurrentY = std::clamp(smoothCurrentY + step, 0.0, maxS);

        if (std::abs(smoothTargetY - smoothCurrentY) <= 0.5) {
            smoothCurrentY = smoothTargetY;
            smoothActive = false;
            smoothFast = false;
            if (hwnd && !frameWakeCallback) KillTimer(hwnd, kSmoothTimerId);
            setScrollYPx(static_cast<float>(smoothTargetY), notify);
            scheduleLayoutEviction();
        } else {
            setScrollYPx(static_cast<float>(smoothCurrentY), notify);
        }
        if (allowUpdateWindow && hwnd) UpdateWindow(hwnd);
    }

    void stepSelectionEdgeScrollAt(LONGLONG nowQpcVal, bool allowUpdateWindow) {
        if (!selecting || std::abs(selectionEdgeVelocityPxPerSec) <= 0.5f) {
            selectionEdgeVelocityPxPerSec = 0.0f;
            selectionEdgeLastQpc = 0;
            if (hwnd && !frameWakeCallback) KillTimer(hwnd, kSelectionScrollTimerId);
            return;
        }
        LARGE_INTEGER now{};
        if (nowQpcVal > 0) {
            now.QuadPart = nowQpcVal;
        } else {
            QueryPerformanceCounter(&now);
        }
        double dt = 0.016;
        if (qpcFreq.QuadPart > 0 && selectionEdgeLastQpc > 0 && now.QuadPart >= selectionEdgeLastQpc) {
            dt = static_cast<double>(now.QuadPart - selectionEdgeLastQpc) /
                 static_cast<double>(qpcFreq.QuadPart);
            dt = std::clamp(dt, 0.001, 0.050);
        }
        selectionEdgeLastQpc = now.QuadPart;

        const float prevY = scrollYPx;
        const float nextY = static_cast<float>(scrollYPx + static_cast<double>(selectionEdgeVelocityPxPerSec) * dt);
        notifyUserScrollInput();
        setScrollYPx(nextY, true);
        if (std::abs(scrollYPx - prevY) > 0.05f || movedDuringPress) {
            selFocus = hitTestDoc(
                static_cast<float>(lastSelectClientPt.x),
                static_cast<float>(lastSelectClientPt.y) + scrollYPx);
            backbufferValid = false;
            if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (allowUpdateWindow && hwnd) UpdateWindow(hwnd);
    }

    void stepSmoothScroll() {
        stepSmoothScrollAt(0, !static_cast<bool>(frameWakeCallback));
    }

    // ----------------------------------------------------------------------------
    // [SECTION:HIT_TEST_AND_SELECTION] Copy-button/text hit-testing, selection overlays, clipboard export
    // ----------------------------------------------------------------------------

    int hitTestCopyButton(float xPx, float yPx) const {
        for (const auto& btn : copyButtons) {
            if (ptInRectF(btn.rect, xPx, yPx)) {
                return static_cast<int>(btn.blockIndex);
            }
        }
        return -1;
    }

    bool hasSelection() const {
        return selAnchor.box >= 0 && selFocus.box >= 0 && !posEqual(selAnchor, selFocus);
    }

    std::pair<TextPos, TextPos> orderedSelection() const {
        if (posLess(selAnchor, selFocus)) return {selAnchor, selFocus};
        return {selFocus, selAnchor};
    }

    // Maps document-space (xPx, yPx) to a TextPos (and optional link href) using 512px spatial
    // bins, preferring explicit hitRects and falling back to nearest box by (dy * 1000 + dx).
    TextPos hitTestDoc(float xPx, float yPx, std::wstring* outHref = nullptr) {
        if (outHref) outHref->clear();
        if (textBoxes.empty()) return {};

        int bestIdx = -1;
        if (!textBoxBins.empty()) {
            const int numBins = static_cast<int>(textBoxBins.size());
            const int centerBin = std::clamp(static_cast<int>(std::floor(yPx / kSpatialBinH)), 0, numBins - 1);
            for (const uint32_t idx : textBoxBins[static_cast<size_t>(centerBin)]) {
                const auto& tb = textBoxes[idx];
                if (tb.hasHitRect && ptInRectF(tb.hitRect, xPx, yPx)) {
                    bestIdx = static_cast<int>(idx);
                    break;
                }
            }
            if (bestIdx < 0) {
                float bestDist = std::numeric_limits<float>::max();
                auto considerBin = [&](int binIdx) {
                    for (const uint32_t idx : textBoxBins[static_cast<size_t>(binIdx)]) {
                        const auto& tb = textBoxes[idx];
                        if (!tb.layout && !tb.canEvict && !tb.isMathBlock) continue;
                        const D2D1_RECT_F r = tb.hasHitRect
                            ? tb.hitRect
                            : makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height);
                        const float dx = (xPx < r.left) ? (r.left - xPx) : (xPx > r.right ? xPx - r.right : 0.0f);
                        const float dy = (yPx < r.top) ? (r.top - yPx) : (yPx > r.bottom ? yPx - r.bottom : 0.0f);
                        const float dist = dy * 1000.0f + dx;
                        if (dist < bestDist) {
                            bestDist = dist;
                            bestIdx = static_cast<int>(idx);
                        }
                    }
                };
                for (int d = 0; d < numBins; ++d) {
                    const int lo = centerBin - d;
                    const int hi = centerBin + d;
                    bool anyInRange = false;
                    if (lo >= 0) {
                        const float binBot = static_cast<float>(lo + 1) * kSpatialBinH;
                        const float minPossibleDy = std::max(0.0f, yPx - binBot);
                        if (bestIdx < 0 || d <= 1 || minPossibleDy * 1000.0f <= bestDist + 4000.0f) {
                            considerBin(lo);
                            anyInRange = true;
                        }
                    }
                    if (hi != lo && hi < numBins) {
                        const float binTop = static_cast<float>(hi) * kSpatialBinH;
                        const float minPossibleDy = std::max(0.0f, binTop - yPx);
                        if (bestIdx < 0 || d <= 1 || minPossibleDy * 1000.0f <= bestDist + 4000.0f) {
                            considerBin(hi);
                            anyInRange = true;
                        }
                    }
                    if (bestIdx >= 0 && bestDist == 0.0f) break;
                    if (!anyInRange) break;
                }
            }
        } else {
            for (size_t i = 0; i < textBoxes.size(); ++i) {
                const auto& tb = textBoxes[i];
                if (tb.hidden) continue;
                if (tb.hasHitRect && ptInRectF(tb.hitRect, xPx, yPx)) {
                    bestIdx = static_cast<int>(i);
                    break;
                }
            }

            if (bestIdx < 0) {
                float bestDist = std::numeric_limits<float>::max();
                for (size_t i = 0; i < textBoxes.size(); ++i) {
                    const auto& tb = textBoxes[i];
                    if (tb.hidden) continue;
                    if (!tb.layout && !tb.canEvict && !tb.isMathBlock) continue;
                    const D2D1_RECT_F r = tb.hasHitRect
                        ? tb.hitRect
                        : makeRectF(tb.x, tb.y, tb.x + tb.width, tb.y + tb.height);
                    const float dx = (xPx < r.left) ? (r.left - xPx) : (xPx > r.right ? xPx - r.right : 0.0f);
                    const float dy = (yPx < r.top) ? (r.top - yPx) : (yPx > r.bottom ? yPx - r.bottom : 0.0f);
                    const float dist = dy * 1000.0f + dx;
                    if (dist < bestDist) {
                        bestDist = dist;
                        bestIdx = static_cast<int>(i);
                        if (dist == 0.0f) break;
                    }
                }
            }
        }
        if (bestIdx < 0) return {};

        auto& tb = textBoxes[static_cast<size_t>(bestIdx)];
        if (!tb.isMathBlock && !tb.layout && tb.canEvict) {
            ensureTextBoxLayout(tb);
        }
        if (tb.isMathBlock || !tb.layout) {
            const float midX = tb.x + tb.width * 0.5f;
            return {bestIdx, (xPx >= midX) ? static_cast<uint32_t>(tb.displayText.size()) : 0u};
        }

        BOOL isTrailing = FALSE;
        BOOL isInside = FALSE;
        DWRITE_HIT_TEST_METRICS htm{};
        if (SUCCEEDED(tb.layout->HitTestPoint(xPx - tb.x, yPx - tb.y, &isTrailing, &isInside, &htm))) {
            uint32_t pos = htm.textPosition + (isTrailing ? htm.length : 0u);
            pos = std::min(pos, static_cast<uint32_t>(tb.displayText.size()));
            if (outHref && isInside) {
                for (const auto& lk : tb.links) {
                    if (htm.textPosition >= lk.start && htm.textPosition < lk.start + lk.length) {
                        *outHref = lk.href;
                        break;
                    }
                }
            }
            return {bestIdx, pos};
        }
        return {bestIdx, 0};
    }

    // Serializes the active selection to CF_UNICODETEXT, joining table cells with tabs, rows with CRLF,
    // and separate blocks with blank lines while expanding U+FFFC inline replacements.
    void copySelectionToClipboard() const {
        if (!hasSelection() || !hwnd) return;
        const auto [start, end] = orderedSelection();
        std::wstring result;
        bool wroteAny = false;
        for (int i = start.box; i <= end.box && i < static_cast<int>(textBoxes.size()); ++i) {
            const auto& tb = textBoxes[static_cast<size_t>(i)];
            if (tb.hidden) continue;
            if (wroteAny) {
                int prevIdx = i - 1;
                while (prevIdx >= start.box && textBoxes[static_cast<size_t>(prevIdx)].hidden) --prevIdx;
                if (prevIdx >= start.box) {
                    const auto& prevTb = textBoxes[static_cast<size_t>(prevIdx)];
                    if (prevTb.sameRowNext) {
                        result += L"\t";
                    } else if (prevTb.isTableRowEnd && tb.isTableCell) {
                        result += L"\r\n";
                    } else {
                        result += L"\r\n\r\n";
                    }
                }
            }
            const uint32_t from = (i == start.box) ? start.pos : 0u;
            const uint32_t to = (i == end.box) ? end.pos : static_cast<uint32_t>(tb.displayText.size());
            result += tb.extractRange(from, to);
            wroteAny = true;
        }
        copyTextToClipboard(hwnd, result);
    }

    void drawSelectionForBox(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                             size_t boxIdx, const LaidOutTextBox& tb, float s, bool overlayOverText = false) {
        if (!hasSelection() || !tb.layout || !rt || !br) return;
        const auto [start, end] = orderedSelection();
        const int idx = static_cast<int>(boxIdx);
        if (idx < start.box || idx > end.box) return;

        const uint32_t maxLen = static_cast<uint32_t>(tb.displayText.size());
        const uint32_t from = std::min((idx == start.box) ? start.pos : 0u, maxLen);
        const uint32_t to = std::min((idx == end.box) ? end.pos : maxLen, maxLen);
        if (to <= from) return;

        UINT32 count = 0;
        tb.layout->HitTestTextRange(from, to - from, tb.x, tb.y, nullptr, 0, &count);
        if (count == 0) return;
        if (hitMetricsScratch.size() < count) hitMetricsScratch.resize(count);
        if (FAILED(tb.layout->HitTestTextRange(from, to - from, tb.x, tb.y, hitMetricsScratch.data(), count, &count))) return;

        if (overlayOverText) {
            br->SetColor(toD2dColor(palette.primary, palette.dark ? 0.30f : 0.22f));
        } else {
            br->SetColor(toD2dColor(palette.selectionBg, 0.92f));
        }
        for (UINT32 k = 0; k < count; ++k) {
            const auto& m = hitMetricsScratch[k];
            const D2D1_ROUNDED_RECT rr = makeRoundedRect(
                m.left, m.top + s, m.left + m.width, m.top + m.height - s, 3.5f * s);
            rt->FillRoundedRectangle(&rr, br);
        }
    }

    void drawSelectionPillOverlay(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                                  size_t boxIdx, const LaidOutTextBox& tb) {
        if (!hasSelection() || !tb.layout || tb.inlineReplacements.empty() || !rt || !br) return;
        const auto [start, end] = orderedSelection();
        const int idx = static_cast<int>(boxIdx);
        if (idx < start.box || idx > end.box) return;

        const uint32_t maxLen = static_cast<uint32_t>(tb.displayText.size());
        const uint32_t from = std::min((idx == start.box) ? start.pos : 0u, maxLen);
        const uint32_t to = std::min((idx == end.box) ? end.pos : maxLen, maxLen);
        if (to <= from) return;

        br->SetColor(toD2dColor(palette.primary, palette.dark ? 0.30f : 0.24f));
        for (const auto& rep : tb.inlineReplacements) {
            if (rep.pos < from || rep.pos >= to) continue;
            UINT32 count = 0;
            tb.layout->HitTestTextRange(rep.pos, 1, tb.x, tb.y, nullptr, 0, &count);
            if (count == 0) continue;
            if (hitMetricsScratch.size() < count) hitMetricsScratch.resize(count);
            if (FAILED(tb.layout->HitTestTextRange(rep.pos, 1, tb.x, tb.y, hitMetricsScratch.data(), count, &count))) continue;
            for (UINT32 k = 0; k < count; ++k) {
                const auto& m = hitMetricsScratch[k];
                const D2D1_ROUNDED_RECT rr = makeRoundedRect(
                    m.left + rep.marginX, m.top, m.left + m.width - rep.marginX, m.top + m.height, rep.radius);
                rt->FillRoundedRectangle(&rr, br);
            }
        }
    }

    // ----------------------------------------------------------------------------
    // [SECTION:SPAN_AND_MINDMAP_PAINTING] Wrapped span backdrops, dot-grid brush, mindmap card painting
    // ----------------------------------------------------------------------------

    void ensureCachedSpanRects(LaidOutTextBox& tb, float s) {
        if (!tb.layout) return;
        if (!tb.spanRectsDirty && std::abs(tb.cachedSpanRectsWidth - tb.width) <= 0.5f) return;

        tb.cachedHighlightRects.clear();
        tb.cachedCodePillRects.clear();

        for (const auto& sp : tb.wrappedHighlightSpans) {
            UINT32 count = 0;
            tb.layout->HitTestTextRange(sp.start, sp.length, 0.0f, 0.0f, nullptr, 0, &count);
            if (count == 0) continue;
            if (hitMetricsScratch.size() < count) hitMetricsScratch.resize(count);
            if (FAILED(tb.layout->HitTestTextRange(sp.start, sp.length, 0.0f, 0.0f,
                    hitMetricsScratch.data(), count, &count))) {
                continue;
            }
            for (UINT32 k = 0; k < count; ++k) {
                const auto& m = hitMetricsScratch[k];
                const float left = std::round(m.left - 1.5f * s);
                const float right = std::round(m.left + m.width + 1.5f * s);
                const float top = std::round(m.top + 1.0f * s);
                const float bot = std::round(m.top + m.height - 1.0f * s);
                if (right > left && bot > top) {
                    tb.cachedHighlightRects.push_back({makeRectF(left, top, right, bot), sp.radius});
                }
            }
        }

        for (const auto& sp : tb.wrappedCodeSpans) {
            UINT32 count = 0;
            tb.layout->HitTestTextRange(sp.start, sp.length, 0.0f, 0.0f, nullptr, 0, &count);
            if (count == 0) continue;
            if (hitMetricsScratch.size() < count) hitMetricsScratch.resize(count);
            if (FAILED(tb.layout->HitTestTextRange(sp.start, sp.length, 0.0f, 0.0f,
                    hitMetricsScratch.data(), count, &count))) {
                continue;
            }
            for (UINT32 k = 0; k < count; ++k) {
                const auto& m = hitMetricsScratch[k];
                const float midY = m.top + m.height * 0.5f;
                const float top = std::round(midY - sp.pillHeight * 0.5f);
                const float bot = std::round(midY + sp.pillHeight * 0.5f);
                const float left = std::round(m.left - 2.5f * s);
                const float right = std::round(m.left + m.width + 2.5f * s);
                if (right > left && bot > top) {
                    tb.cachedCodePillRects.push_back({makeRectF(left, top, right, bot), sp.pillRadius});
                }
            }
        }

        tb.cachedSpanRectsWidth = tb.width;
        tb.spanRectsDirty = false;
    }

    void drawWrappedHighlightSpans(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, LaidOutTextBox& tb, float s) {
        if (tb.wrappedHighlightSpans.empty() || !tb.layout || !rt || !br) return;
        ensureCachedSpanRects(tb, s);
        if (tb.cachedHighlightRects.empty()) return;
        const D2D1_COLOR_F hlBg = palette.dark
            ? toD2dColor(RGB(0x6B, 0x56, 0x16), 0.72f)
            : toD2dColor(RGB(0xFF, 0xEB, 0x3B), 0.55f);
        br->SetColor(hlBg);
        for (const auto& sr : tb.cachedHighlightRects) {
            const D2D1_ROUNDED_RECT rr{
                makeRectF(tb.x + sr.relRect.left, tb.y + sr.relRect.top,
                          tb.x + sr.relRect.right, tb.y + sr.relRect.bottom),
                sr.radius, sr.radius};
            rt->FillRoundedRectangle(&rr, br);
        }
    }

    void drawWrappedCodeSpans(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, LaidOutTextBox& tb, float s) {
        if (tb.wrappedCodeSpans.empty() || !tb.layout || !rt || !br) return;
        ensureCachedSpanRects(tb, s);
        if (tb.cachedCodePillRects.empty()) return;
        const D2D1_COLOR_F pillBg = toD2dColor(palette.codeSurface);
        const D2D1_COLOR_F pillBorder = toD2dColor(palette.outlineVariant, palette.dark ? 0.45f : 0.58f);
        const float borderW = std::max(1.0f, std::round(0.85f * s));
        const float half = borderW * 0.5f;

        for (const auto& sr : tb.cachedCodePillRects) {
            const float left = tb.x + sr.relRect.left;
            const float top = tb.y + sr.relRect.top;
            const float right = tb.x + sr.relRect.right;
            const float bot = tb.y + sr.relRect.bottom;
            const D2D1_ROUNDED_RECT bgRr = makeRoundedRect(left, top, right, bot, sr.radius);
            br->SetColor(pillBg);
            rt->FillRoundedRectangle(&bgRr, br);
            const D2D1_ROUNDED_RECT bdRr = makeRoundedRect(
                left + half, top + half, right - half, bot - half, std::max(0.5f, sr.radius - half));
            br->SetColor(pillBorder);
            rt->DrawRoundedRectangle(&bdRr, br, borderW);
        }
    }

    // Perf: caches a fixed 64x64 wrapped premultiplied BGRA tile ID2D1BitmapBrush per theme/DPI
    // and updates only its GPU transform matrix during arbitrary diagram zoom/pan.
    void drawDotGrid(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                     const D2D1_RECT_F& canvasRect, float panX, float panY, float zoom, float s, bool forPrint) {
        float worldStep = 28.0f * s;
        while (worldStep * zoom < 14.0f * s) worldStep *= 2.0f;
        const float screenStep = worldStep * zoom;
        if (screenStep < 10.0f) return;

        const float ox = std::fmod(panX, screenStep);
        const float oy = std::fmod(panY, screenStep);
        const float startX = canvasRect.left + (ox < 0.0f ? ox + screenStep : ox);
        const float startY = canvasRect.top + (oy < 0.0f ? oy + screenStep : oy);
        const float dotR = std::clamp(1.05f * s, 0.9f, 1.8f);
        const float dotAlphaF = palette.dark ? 0.12f : 0.14f;

        if (!forPrint && ((d2dCtx && rt == d2dCtx.get()) || (dcTarget && rt == dcTarget.get()))) {
            if (dotGridOwnerRt != rt) {
                dotGridBrush.reset();
                cachedDotBaseScale = 0.0f;
                dotGridOwnerRt = rt;
            }
            constexpr int kDotTilePx = 64;
            const BYTE alphaByte = static_cast<BYTE>(std::lround(dotAlphaF * 255.0f));
            if (!dotGridBrush || std::abs(cachedDotBaseScale - s) > 0.01f ||
                std::abs(cachedDotRadius - dotR) > 0.05f ||
                cachedDotColor != palette.onSurfaceVariant || cachedDotAlpha != alphaByte) {
                dotGridBrush.reset();
                std::vector<uint32_t> pixels(static_cast<size_t>(kDotTilePx) * static_cast<size_t>(kDotTilePx), 0u);
                const float rCol = GetRValue(palette.onSurfaceVariant) / 255.0f;
                const float gCol = GetGValue(palette.onSurfaceVariant) / 255.0f;
                const float bCol = GetBValue(palette.onSurfaceVariant) / 255.0f;
                const float cx = kDotTilePx * 0.5f;
                const float cy = kDotTilePx * 0.5f;
                const float tileDotR = std::clamp(
                    dotR * (static_cast<float>(kDotTilePx) / std::max(1.0f, 28.0f * s)),
                    1.5f, 6.0f);
                const int pad = static_cast<int>(std::ceil(tileDotR + 1.5f));
                const int y0 = std::max(0, static_cast<int>(std::floor(cy - pad)));
                const int y1 = std::min(kDotTilePx - 1, static_cast<int>(std::ceil(cy + pad)));
                const int x0 = std::max(0, static_cast<int>(std::floor(cx - pad)));
                const int x1 = std::min(kDotTilePx - 1, static_cast<int>(std::ceil(cx + pad)));
                for (int py = y0; py <= y1; ++py) {
                    const float dy = (py + 0.5f) - cy;
                    for (int px = x0; px <= x1; ++px) {
                        const float dx = (px + 0.5f) - cx;
                        const float dist = std::sqrt(dx * dx + dy * dy);
                        const float cov = std::clamp(tileDotR + 0.5f - dist, 0.0f, 1.0f);
                        if (cov <= 0.0f) continue;
                        const float a = dotAlphaF * cov;
                        const uint32_t ua = static_cast<uint32_t>(std::lround(a * 255.0f));
                        const uint32_t ur = static_cast<uint32_t>(std::lround(rCol * a * 255.0f));
                        const uint32_t ug = static_cast<uint32_t>(std::lround(gCol * a * 255.0f));
                        const uint32_t ub = static_cast<uint32_t>(std::lround(bCol * a * 255.0f));
                        pixels[static_cast<size_t>(py) * static_cast<size_t>(kDotTilePx) + static_cast<size_t>(px)] =
                            (ua << 24) | (ur << 16) | (ug << 8) | ub;
                    }
                }
                D2D1_BITMAP_PROPERTIES bmpProps{};
                bmpProps.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
                bmpProps.dpiX = 96.0f;
                bmpProps.dpiY = 96.0f;
                ComPtr<ID2D1Bitmap> tileBmp;
                if (SUCCEEDED(rt->CreateBitmap(D2D1_SIZE_U{static_cast<UINT32>(kDotTilePx), static_cast<UINT32>(kDotTilePx)},
                        pixels.data(), static_cast<UINT32>(kDotTilePx * 4), &bmpProps, tileBmp.put())) && tileBmp) {
                    D2D1_BITMAP_BRUSH_PROPERTIES brushProps{};
                    brushProps.extendModeX = D2D1_EXTEND_MODE_WRAP;
                    brushProps.extendModeY = D2D1_EXTEND_MODE_WRAP;
                    brushProps.interpolationMode = D2D1_BITMAP_INTERPOLATION_MODE_LINEAR;
                    if (SUCCEEDED(rt->CreateBitmapBrush(tileBmp.get(), &brushProps, nullptr, dotGridBrush.put()))) {
                        cachedDotBaseScale = s;
                        cachedDotRadius = dotR;
                        cachedDotColor = palette.onSurfaceVariant;
                        cachedDotAlpha = alphaByte;
                    }
                }
            }
            if (dotGridBrush) {
                const float tileScale = screenStep / static_cast<float>(kDotTilePx);
                D2D1_MATRIX_3X2_F m = identityMatrix();
                m._11 = tileScale;
                m._22 = tileScale;
                m._31 = startX - screenStep * 0.5f;
                m._32 = startY - screenStep * 0.5f;
                dotGridBrush->SetTransform(&m);
                rt->FillRectangle(&canvasRect, dotGridBrush.get());
                return;
            }
        }

        br->SetColor(toD2dColor(palette.onSurfaceVariant, dotAlphaF));
        for (float gy = startY; gy < canvasRect.bottom; gy += screenStep) {
            for (float gx = startX; gx < canvasRect.right; gx += screenStep) {
                const D2D1_ELLIPSE dot{makePointF(gx, gy), dotR, dotR};
                rt->FillEllipse(&dot, br);
            }
        }
    }

    void drawMindmapCard(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                         const VisualItem& item, float s, DrawContext& drawCtx, bool forPrint,
                         bool suppressInteractive = false) {
        if (item.mindmapIndex >= mindmapStates.size() || item.blockIndex >= preparedBlocks.size() || !rt || !br) return;
        auto& st = mindmapStates[item.mindmapIndex];
        const auto& pb = preparedBlocks[item.blockIndex];
        if (pb.kind != BlockKind::MindmapBlock || !pb.mindmap.valid) return;

        ensureMindmapLayout(pb, st, s);
        ensureMindmapGeoms(st, s);
        const bool isActive = !forPrint && !suppressInteractive && (activeMindmapBlock == static_cast<int>(item.blockIndex));
        const bool isCardHovered = !forPrint && !suppressInteractive && (hoveredMindmapIdx == static_cast<int>(item.mindmapIndex));

        const COLORREF canvasBg = blendColor(palette.cardBg, palette.surfaceContainer, palette.dark ? 0.36f : 0.42f);
        const COLORREF headerBg = blendColor(palette.cardBg, palette.codeSurface, palette.dark ? 0.64f : 0.72f);

        br->SetColor(toD2dColor(canvasBg));
        fillContinuousRectCached(rt, br,
            item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);

        if (item.headerBottomY > item.rect.top) {
            br->SetColor(toD2dColor(headerBg));
            fillContinuousRectCached(rt, br,
                item.rect.left, item.rect.top, item.rect.right, item.headerBottomY,
                item.radius, true, true, false, false);
            const float divY = std::floor(item.headerBottomY) + 0.5f;
            br->SetColor(toD2dColor(palette.outlineVariant, 0.55f));
            rt->DrawLine(makePointF(item.rect.left, divY), makePointF(item.rect.right, divY),
                br, std::max(1.0f, std::round(1.0f * s)));
        }

        if (codeLangFmt) {
            float titleRight = item.rect.right - 12.0f * s;
            if (!forPrint) {
                if (st.toolbar.layoutBtnRect.right > st.toolbar.layoutBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.layoutBtnRect.left - 8.0f * s);
                } else if (st.toolbar.zoomOutBtnRect.right > st.toolbar.zoomOutBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.zoomOutBtnRect.left - 8.0f * s);
                } else if (st.toolbar.fitBtnRect.right > st.toolbar.fitBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.fitBtnRect.left - 8.0f * s);
                }
            }
            if (titleRight > item.rect.left + 32.0f * s) {
                std::wstring title = englishUi ? L"Mind Map" : L"\u601D\u7EF4\u5BFC\u56FE";
                if (pb.mindmap.isMermaid && (titleRight - item.rect.left) > 165.0f * s) {
                    title += L" \u00B7 Mermaid";
                }
                const D2D1_RECT_F tr = makeRectF(item.rect.left + 12.0f * s, item.rect.top, titleRight, item.headerBottomY);
                br->SetColor(toD2dColor(palette.onSurfaceVariant));
                rt->DrawText(title.c_str(), static_cast<UINT32>(title.size()), codeLangFmt.get(), &tr, br);
            }
        }

        if (!forPrint && copyBtnFmt) {
            auto drawHdrBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, int btnId, bool highlighted) {
                if (r.right <= r.left) return;
                const bool hov = !suppressInteractive && (st.hoveredBtn == btnId);
                const D2D1_ROUNDED_RECT rr = makeRoundedRect(r.left, r.top, r.right, r.bottom, st.btnRadius);
                if (highlighted) {
                    br->SetColor(toD2dColor(palette.primaryContainer, hov ? 1.0f : 0.86f));
                    rt->FillRoundedRectangle(&rr, br);
                } else if (hov) {
                    br->SetColor(toD2dColor(palette.onSurface, palette.dark ? 0.13f : 0.09f));
                    rt->FillRoundedRectangle(&rr, br);
                } else {
                    br->SetColor(toD2dColor(palette.onSurface, palette.dark ? 0.05f : 0.04f));
                    rt->FillRoundedRectangle(&rr, br);
                }
                br->SetColor(toD2dColor(highlighted ? palette.onPrimaryContainer : palette.onSurfaceVariant));
                rt->DrawText(label, static_cast<UINT32>(wcslen(label)), copyBtnFmt.get(), &r, br);
            };

            const bool isBidir = (st.layoutMode == MindmapLayoutMode::Bidirectional);
            const wchar_t* layoutLbl = englishUi
                ? (isBidir ? L"Both Sides" : L"Right Tree")
                : (isBidir ? L"\u5DE6\u53F3\u53D1\u6563" : L"\u5411\u53F3\u6811\u72B6");
            drawHdrBtn(st.toolbar.layoutBtnRect, layoutLbl, 0, isBidir);
            drawHdrBtn(st.toolbar.zoomOutBtnRect, L"\u2212", 1, false);
            drawHdrBtn(st.toolbar.zoomInBtnRect, L"+", 2, false);
            drawHdrBtn(st.toolbar.fitBtnRect, englishUi ? L"Fit" : L"\u9002\u914D", 3, false);

            if (st.toolbar.zoomPctRect.right > st.toolbar.zoomPctRect.left) {
                const int pct = static_cast<int>(std::lround(st.zoom * 100.0f));
                const std::wstring pctStr = std::to_wstring(pct) + L"%";
                br->SetColor(toD2dColor(palette.onSurfaceVariant, 0.88f));
                rt->DrawText(pctStr.c_str(), static_cast<UINT32>(pctStr.size()),
                    copyBtnFmt.get(), &st.toolbar.zoomPctRect, br);
            }
        }

        if (st.canvasRect.right > st.canvasRect.left + 2.0f && st.canvasRect.bottom > st.canvasRect.top + 2.0f) {
            rt->PushAxisAlignedClip(&st.canvasRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            drawDotGrid(rt, br, st.canvasRect, st.panX, st.panY, st.zoom, s, forPrint);

            D2D1_MATRIX_3X2_F savedMat{};
            rt->GetTransform(&savedMat);
            D2D1_MATRIX_3X2_F cam{};
            cam._11 = st.zoom * savedMat._11;
            cam._22 = st.zoom * savedMat._22;
            cam._31 = (st.canvasRect.left + st.panX) * savedMat._11 + savedMat._31;
            cam._32 = (st.canvasRect.top + st.panY) * savedMat._22 + savedMat._32;
            rt->SetTransform(cam);
            // Win32: use grayscale text antialiasing under zoomed camera transforms to avoid ClearType color fringing.
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

            for (size_t ei = 0; ei < st.layout.edges.size(); ++ei) {
                if (ei >= st.edgeGeoms.size() || !st.edgeGeoms[ei]) continue;
                const auto& edge = st.layout.edges[ei];
                const COLORREF bCol = mindmapBranchColor(edge.branchIndex, palette.dark, palette.primary);
                const float sw = (edge.childDepth == 1 ? 2.4f : (edge.childDepth == 2 ? 1.8f : 1.4f)) * s;
                br->SetColor(toD2dColor(bCol, palette.dark ? 0.78f : 0.72f));
                rt->DrawGeometry(st.edgeGeoms[ei].get(), br, sw);
            }

            for (size_t ni = 0; ni < st.layout.nodes.size(); ++ni) {
                const auto& n = st.layout.nodes[ni];
                ID2D1PathGeometry* cachedGeom = (ni < st.nodeGeoms.size()) ? st.nodeGeoms[ni].get() : nullptr;
                const COLORREF bCol = mindmapBranchColor(n.branchIndex, palette.dark, palette.primary);
                const bool isRoot = (n.depth == 0);
                const bool isPrimary = (n.depth == 1);
                const bool isHovered = !forPrint && !suppressInteractive && (n.id == st.hoveredNodeId);
                const bool isSelectedNode = !forPrint && (n.id == st.activeNodeId);

                COLORREF fillCol = canvasBg;
                COLORREF borderCol = bCol;
                float borderAlpha = 0.55f;
                float borderW = 1.2f * s;
                D2D1_COLOR_F textColor = toD2dColor(palette.onSurface);

                if (isRoot) {
                    fillCol = palette.primary;
                    borderCol = palette.primary;
                    borderAlpha = 1.0f;
                    borderW = 1.6f * s;
                    textColor = toD2dColor(palette.onPrimary);
                } else if (isPrimary) {
                    fillCol = blendColor(canvasBg, bCol, palette.dark ? (isHovered ? 0.30f : 0.22f) : (isHovered ? 0.20f : 0.13f));
                    borderAlpha = isHovered ? 0.96f : 0.78f;
                    borderW = (isHovered ? 1.9f : 1.5f) * s;
                } else {
                    fillCol = blendColor(canvasBg, palette.cardBg, palette.dark ? 0.72f : 0.92f);
                    if (isHovered) {
                        fillCol = blendColor(fillCol, bCol, palette.dark ? 0.18f : 0.10f);
                    }
                    borderAlpha = isHovered ? 0.90f : 0.42f;
                    borderW = (isHovered ? 1.6f : 1.05f) * s;
                }

                const float l = n.x;
                const float t = n.y;
                const float r = n.x + n.width;
                const float b = n.y + n.height;

                if (isSelectedNode) {
                    const float ringOff = 3.0f * s;
                    const float ringR = (n.shape == MindmapNodeShape::Circle || n.shape == MindmapNodeShape::DoubleCircle)
                        ? ((n.height + ringOff * 2.0f) * 0.5f)
                        : std::min((n.height + ringOff * 2.0f) * 0.5f, 12.0f * s);
                    const D2D1_ROUNDED_RECT ringRr = makeRoundedRect(
                        l - ringOff, t - ringOff, r + ringOff, b + ringOff, ringR);
                    br->SetColor(toD2dColor(isRoot ? palette.primary : bCol, 0.65f));
                    rt->DrawRoundedRectangle(&ringRr, br, 1.8f * s);
                }

                switch (n.shape) {
                case MindmapNodeShape::Hexagon:
                case MindmapNodeShape::Cloud: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        br->SetColor(toD2dColor(borderCol, borderAlpha));
                        rt->DrawGeometry(cachedGeom, br, borderW);
                    }
                    break;
                }
                case MindmapNodeShape::Circle:
                case MindmapNodeShape::DoubleCircle: {
                    const float rad = n.height * 0.5f;
                    const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, rad);
                    br->SetColor(toD2dColor(fillCol));
                    rt->FillRoundedRectangle(&rr, br);
                    br->SetColor(toD2dColor(borderCol, borderAlpha));
                    rt->DrawRoundedRectangle(&rr, br, borderW);
                    if (n.shape == MindmapNodeShape::DoubleCircle) {
                        const float ins = 3.2f * s;
                        const D2D1_ROUNDED_RECT inner = makeRoundedRect(
                            l + ins, t + ins, r - ins, b - ins, std::max(2.0f, rad - ins));
                        br->SetColor(toD2dColor(isRoot ? palette.onPrimary : borderCol, isRoot ? 0.55f : borderAlpha));
                        rt->DrawRoundedRectangle(&inner, br, std::max(1.0f, 1.1f * s));
                    }
                    break;
                }
                case MindmapNodeShape::Rect:
                case MindmapNodeShape::Rounded: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        br->SetColor(toD2dColor(borderCol, borderAlpha));
                        rt->DrawGeometry(cachedGeom, br, borderW);
                    }
                    break;
                }
                case MindmapNodeShape::Auto:
                default: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        if (!isRoot || isHovered) {
                            br->SetColor(toD2dColor(borderCol, borderAlpha));
                            rt->DrawGeometry(cachedGeom, br, borderW);
                        }
                    } else {
                        const float rad = isRoot ? std::min(n.height * 0.5f, 12.0f * s)
                            : (isPrimary ? 9.0f * s : 7.0f * s);
                        br->SetColor(toD2dColor(fillCol));
                        fillContinuousRectCached(rt, br, l, t, r, b, rad);
                        if (!isRoot || isHovered) {
                            br->SetColor(toD2dColor(borderCol, borderAlpha));
                            drawContinuousRectCached(rt, br, l, t, r, b, rad, borderW);
                        }
                    }
                    if (n.depth >= 2) {
                        const float barW = 3.0f * s;
                        const float barInset = 4.0f * s;
                        const float bx = (n.side >= 0) ? (l + barInset) : (r - barInset - barW);
                        const D2D1_ROUNDED_RECT bar = makeRoundedRect(
                            bx, t + 5.0f * s, bx + barW, b - 5.0f * s, barW * 0.5f);
                        br->SetColor(toD2dColor(bCol, 0.85f));
                        rt->FillRoundedRectangle(&bar, br);
                    }
                    break;
                }
                }

                if (auto it = pb.mindmapNodeLayouts.find(n.id); it != pb.mindmapNodeLayouts.end() && it->second) {
                    const float padX = pb.mindmapNodePadX.count(n.id) ? pb.mindmapNodePadX.at(n.id) : 12.0f * s;
                    const float padY = pb.mindmapNodePadY.count(n.id) ? pb.mindmapNodePadY.at(n.id) : 6.0f * s;
                    float drawX = l + padX;
                    float drawY = t + padY;
                    if (isRoot || n.shape != MindmapNodeShape::Auto) {
                        if (auto tsIt = pb.mindmapNodeTextSizes.find(n.id); tsIt != pb.mindmapNodeTextSizes.end()) {
                            drawX = l + (n.width - tsIt->second.width) * 0.5f;
                            drawY = t + (n.height - tsIt->second.height) * 0.5f;
                        }
                    } else if (n.depth >= 2) {
                        drawX += (n.side >= 0) ? (2.5f * s) : (-2.5f * s);
                    }
                    drawCtx.defaultColor = textColor;
                    it->second->Draw(&drawCtx, textRenderer.get(), drawX, drawY);
                }
            }

            for (const auto& n : st.layout.nodes) {
                if (!n.hasToggle) continue;
                if (forPrint && !n.collapsed) continue;
                const COLORREF bCol = mindmapBranchColor(n.branchIndex, palette.dark, palette.primary);
                const bool hovToggle = !forPrint && !suppressInteractive && (n.id == st.hoveredToggleNodeId);
                const bool hovParent = !forPrint && !suppressInteractive && (n.id == st.hoveredNodeId);

                const float stemStartX = (n.side >= 0) ? (n.x + n.width) : n.x;
                const float stemSw = (n.depth == 0 ? 2.4f : (n.depth == 1 ? 1.8f : 1.4f)) * s;
                br->SetColor(toD2dColor(bCol, palette.dark ? 0.78f : 0.72f));
                rt->DrawLine(
                    makePointF(stemStartX, n.toggleCy),
                    makePointF(n.toggleCx, n.toggleCy),
                    br, stemSw);

                if (n.collapsed) {
                    const std::wstring cnt = std::to_wstring(std::max(1, n.hiddenDescendantCount));
                    const float rY = n.toggleRadius * (hovToggle ? 1.12f : 1.0f);
                    const float rX = (cnt.size() >= 2) ? (rY * 1.42f) : rY;
                    const D2D1_ROUNDED_RECT bgRr = makeRoundedRect(
                        n.toggleCx - rX, n.toggleCy - rY, n.toggleCx + rX, n.toggleCy + rY, rY);
                    br->SetColor(toD2dColor(bCol));
                    rt->FillRoundedRectangle(&bgRr, br);
                    br->SetColor(toD2dColor(canvasBg));
                    rt->DrawRoundedRectangle(&bgRr, br, 1.35f * s);
                    if (mindmapBadgeFmt) {
                        br->SetColor(toD2dColor(contrastTextOn(bCol)));
                        const D2D1_RECT_F tr = makeRectF(
                            n.toggleCx - rX, n.toggleCy - rY, n.toggleCx + rX, n.toggleCy + rY);
                        rt->DrawText(cnt.c_str(), static_cast<UINT32>(cnt.size()),
                            mindmapBadgeFmt.get(), &tr, br);
                    }
                } else {
                    const float alpha = (hovToggle || hovParent) ? 0.96f : 0.62f;
                    const float rad = n.toggleRadius * (hovToggle ? 0.96f : 0.80f);
                    const D2D1_ELLIPSE el{makePointF(n.toggleCx, n.toggleCy), rad, rad};
                    br->SetColor(toD2dColor(hovToggle ? bCol : canvasBg, hovToggle ? 1.0f : 0.95f));
                    rt->FillEllipse(&el, br);
                    br->SetColor(toD2dColor(bCol, alpha));
                    rt->DrawEllipse(&el, br, 1.25f * s);
                    const float halfBar = rad * 0.48f;
                    br->SetColor(toD2dColor(hovToggle ? contrastTextOn(bCol) : bCol, alpha));
                    rt->DrawLine(
                        makePointF(n.toggleCx - halfBar, n.toggleCy),
                        makePointF(n.toggleCx + halfBar, n.toggleCy),
                        br, 1.4f * s);
                }
            }

            rt->SetTextAntialiasMode(forPrint ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
            rt->SetTransform(savedMat);

            if ((isCardHovered || isActive) && mindmapHintFmt &&
                (st.canvasRect.right - st.canvasRect.left) > 220.0f * s) {
                const wchar_t* hint = isActive
                    ? (englishUi ? L"Drag to pan \u00B7 Wheel to zoom \u00B7 Click node to jump"
                                 : L"\u62D6\u62FD\u5E73\u79FB \u00B7 \u6EDA\u8F6E\u7F29\u653E \u00B7 \u70B9\u51FB\u8282\u70B9\u8DF3\u8F6C\u6E90\u7801")
                    : (englishUi ? L"Click node to jump \u00B7 Ctrl+Wheel to zoom"
                                 : L"\u70B9\u51FB\u8282\u70B9\u8DF3\u8F6C\u6E90\u7801 \u00B7 Ctrl+\u6EDA\u8F6E\u7F29\u653E");
                const float hPad = 8.0f * s;
                const float pillH = 20.0f * s;
                const float pillW = std::min(st.canvasRect.right - st.canvasRect.left - 16.0f * s,
                    std::round((isActive ? 248.0f : 210.0f) * s));
                const D2D1_RECT_F hr = makeRectF(
                    st.canvasRect.left + hPad,
                    st.canvasRect.bottom - pillH - hPad,
                    st.canvasRect.left + hPad + pillW,
                    st.canvasRect.bottom - hPad);
                const D2D1_ROUNDED_RECT hrRr = makeRoundedRect(hr.left, hr.top, hr.right, hr.bottom, 6.0f * s);
                br->SetColor(toD2dColor(palette.cardBg, palette.dark ? 0.78f : 0.84f));
                rt->FillRoundedRectangle(&hrRr, br);
                const D2D1_RECT_F htr = makeRectF(hr.left + 7.0f * s, hr.top, hr.right - 6.0f * s, hr.bottom);
                br->SetColor(toD2dColor(palette.onSurfaceVariant, 0.82f));
                rt->DrawText(hint, static_cast<UINT32>(wcslen(hint)), mindmapHintFmt.get(), &htr, br);
            }

            rt->PopAxisAlignedClip();
        }

        const float strokeW = std::max(1.0f, std::round((isActive ? 1.35f : 1.0f) * s));
        const float half = strokeW * 0.5f;
        br->SetColor(isActive
            ? toD2dColor(palette.primary, palette.dark ? 0.68f : 0.58f)
            : toD2dColor(palette.outlineVariant, 0.58f));
        drawContinuousRectCached(rt, br,
            item.rect.left + half, item.rect.top + half,
            item.rect.right - half, item.rect.bottom - half,
            std::max(0.5f, item.radius - half), strokeW);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:FLOWCHART_CARD_PAINTING] Flowchart card painting (subgraphs, edges, shapes)
    // ----------------------------------------------------------------------------

    void drawFlowchartCard(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                           const VisualItem& item, float s, DrawContext& drawCtx, bool forPrint,
                           bool suppressInteractive = false) {
        if (item.flowchartIndex >= flowchartStates.size() || item.blockIndex >= preparedBlocks.size() || !rt || !br) return;
        auto& st = flowchartStates[item.flowchartIndex];
        const auto& pb = preparedBlocks[item.blockIndex];
        if (pb.kind != BlockKind::FlowchartBlock || !pb.flowchart.valid) return;

        ensureFlowchartLayout(pb, st, s);
        ensureFlowchartGeoms(st, s);
        const bool isActive = !forPrint && !suppressInteractive && (activeMindmapBlock == static_cast<int>(item.blockIndex));
        const bool isCardHovered = !forPrint && !suppressInteractive && (hoveredFlowchartIdx == static_cast<int>(item.flowchartIndex));

        const COLORREF canvasBg = blendColor(palette.cardBg, palette.surfaceContainer, palette.dark ? 0.36f : 0.42f);
        const COLORREF headerBg = blendColor(palette.cardBg, palette.codeSurface, palette.dark ? 0.64f : 0.72f);

        br->SetColor(toD2dColor(canvasBg));
        fillContinuousRectCached(rt, br,
            item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);

        if (item.headerBottomY > item.rect.top) {
            br->SetColor(toD2dColor(headerBg));
            fillContinuousRectCached(rt, br,
                item.rect.left, item.rect.top, item.rect.right, item.headerBottomY,
                item.radius, true, true, false, false);
            const float divY = std::floor(item.headerBottomY) + 0.5f;
            br->SetColor(toD2dColor(palette.outlineVariant, 0.55f));
            rt->DrawLine(makePointF(item.rect.left, divY), makePointF(item.rect.right, divY),
                br, std::max(1.0f, std::round(1.0f * s)));
        }

        if (codeLangFmt) {
            float titleRight = item.rect.right - 12.0f * s;
            if (!forPrint) {
                if (st.toolbar.zoomOutBtnRect.right > st.toolbar.zoomOutBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.zoomOutBtnRect.left - 8.0f * s);
                } else if (st.toolbar.fitBtnRect.right > st.toolbar.fitBtnRect.left) {
                    titleRight = std::min(titleRight, st.toolbar.fitBtnRect.left - 8.0f * s);
                }
            }
            if (titleRight > item.rect.left + 32.0f * s) {
                const wchar_t* dirTag = L"TD";
                if (pb.flowchart.direction == FlowDirection::LR) dirTag = L"LR";
                else if (pb.flowchart.direction == FlowDirection::RL) dirTag = L"RL";
                else if (pb.flowchart.direction == FlowDirection::BT) dirTag = L"BT";
                std::wstring title = englishUi ? L"Flowchart" : L"\u6D41\u7A0B\u56FE";
                if ((titleRight - item.rect.left) > 155.0f * s) {
                    title += L" \u00B7 ";
                    title += dirTag;
                }
                const D2D1_RECT_F tr = makeRectF(item.rect.left + 12.0f * s, item.rect.top, titleRight, item.headerBottomY);
                br->SetColor(toD2dColor(palette.onSurfaceVariant));
                rt->DrawText(title.c_str(), static_cast<UINT32>(title.size()), codeLangFmt.get(), &tr, br);
            }
        }

        if (!forPrint && copyBtnFmt) {
            auto drawHdrBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, int btnId) {
                if (r.right <= r.left) return;
                const bool hov = !suppressInteractive && (st.hoveredBtn == btnId);
                const D2D1_ROUNDED_RECT rr = makeRoundedRect(r.left, r.top, r.right, r.bottom, st.btnRadius);
                br->SetColor(toD2dColor(palette.onSurface, hov ? (palette.dark ? 0.13f : 0.09f) : (palette.dark ? 0.05f : 0.04f)));
                rt->FillRoundedRectangle(&rr, br);
                br->SetColor(toD2dColor(palette.onSurfaceVariant));
                rt->DrawText(label, static_cast<UINT32>(wcslen(label)), copyBtnFmt.get(), &r, br);
            };
            drawHdrBtn(st.toolbar.zoomOutBtnRect, L"\u2212", 1);
            drawHdrBtn(st.toolbar.zoomInBtnRect, L"+", 2);
            drawHdrBtn(st.toolbar.fitBtnRect, englishUi ? L"Fit" : L"\u9002\u914D", 3);
            if (st.toolbar.zoomPctRect.right > st.toolbar.zoomPctRect.left) {
                const int pct = static_cast<int>(std::lround(st.zoom * 100.0f));
                const std::wstring pctStr = std::to_wstring(pct) + L"%";
                br->SetColor(toD2dColor(palette.onSurfaceVariant, 0.88f));
                rt->DrawText(pctStr.c_str(), static_cast<UINT32>(pctStr.size()),
                    copyBtnFmt.get(), &st.toolbar.zoomPctRect, br);
            }
        }

        if (st.canvasRect.right > st.canvasRect.left + 2.0f && st.canvasRect.bottom > st.canvasRect.top + 2.0f) {
            rt->PushAxisAlignedClip(&st.canvasRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            drawDotGrid(rt, br, st.canvasRect, st.panX, st.panY, st.zoom, s, forPrint);

            D2D1_MATRIX_3X2_F savedMat{};
            rt->GetTransform(&savedMat);
            D2D1_MATRIX_3X2_F cam{};
            cam._11 = st.zoom * savedMat._11;
            cam._22 = st.zoom * savedMat._22;
            cam._31 = (st.canvasRect.left + st.panX) * savedMat._11 + savedMat._31;
            cam._32 = (st.canvasRect.top + st.panY) * savedMat._22 + savedMat._32;
            rt->SetTransform(cam);
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

            for (size_t sgi = 0; sgi < st.layout.subgraphs.size(); ++sgi) {
                const auto& sg = st.layout.subgraphs[sgi];
                const COLORREF sgFill = blendColor(canvasBg, palette.primary, palette.dark ? 0.08f : 0.05f);
                if (sgi < st.subgraphGeoms.size() && st.subgraphGeoms[sgi]) {
                    br->SetColor(toD2dColor(sgFill));
                    rt->FillGeometry(st.subgraphGeoms[sgi].get(), br);
                    br->SetColor(toD2dColor(palette.primary, palette.dark ? 0.36f : 0.32f));
                    rt->DrawGeometry(st.subgraphGeoms[sgi].get(), br, 1.2f * s, dashedStrokeStyle.get());
                }
                if (codeLangFmt && !sg.title.empty()) {
                    const D2D1_RECT_F tr = makeRectF(sg.x + 10.0f * s, sg.y + 2.0f * s,
                        sg.x + sg.width - 10.0f * s, sg.y + sg.headerH);
                    br->SetColor(toD2dColor(palette.primary, 0.90f));
                    rt->DrawText(sg.title.c_str(), static_cast<UINT32>(sg.title.size()),
                        codeLangFmt.get(), &tr, br);
                }
            }

            const COLORREF edgeCol = blendColor(palette.onSurfaceVariant, palette.primary, 0.38f);
            for (size_t ei = 0; ei < st.layout.edges.size(); ++ei) {
                const auto& e = st.layout.edges[ei];
                if (e.segments.empty()) continue;

                if (ei < st.edgeGeoms.size() && st.edgeGeoms[ei]) {
                    const float sw = (e.style == FlowEdgeStyle::Thick ? 2.8f : 1.75f) * s;
                    br->SetColor(toD2dColor(edgeCol, palette.dark ? 0.88f : 0.82f));
                    ID2D1StrokeStyle* ss = (e.style == FlowEdgeStyle::Dashed) ? dashedStrokeStyle.get() : nullptr;
                    rt->DrawGeometry(st.edgeGeoms[ei].get(), br, sw, ss);
                }

                br->SetColor(toD2dColor(edgeCol, palette.dark ? 0.94f : 0.90f));
                if (e.arrowEnd && ei < st.arrowEndGeoms.size() && st.arrowEndGeoms[ei]) {
                    rt->FillGeometry(st.arrowEndGeoms[ei].get(), br);
                }
                if (e.arrowStart && ei < st.arrowStartGeoms.size() && st.arrowStartGeoms[ei]) {
                    rt->FillGeometry(st.arrowStartGeoms[ei].get(), br);
                }

                if (e.hasLabel && ei < pb.flowEdgeLabelLayouts.size() && pb.flowEdgeLabelLayouts[ei]) {
                    const float pw = e.labelSize.width;
                    const float ph = e.labelSize.height;
                    const float pl = e.labelCenter.x - pw * 0.5f;
                    const float pt = e.labelCenter.y - ph * 0.5f;
                    const COLORREF pillBg = blendColor(canvasBg, palette.cardBg, palette.dark ? 0.85f : 0.95f);
                    if (ei < st.edgeLabelGeoms.size() && st.edgeLabelGeoms[ei]) {
                        br->SetColor(toD2dColor(pillBg, 0.96f));
                        rt->FillGeometry(st.edgeLabelGeoms[ei].get(), br);
                        br->SetColor(toD2dColor(palette.outlineVariant, 0.50f));
                        rt->DrawGeometry(st.edgeLabelGeoms[ei].get(), br, 1.0f * s);
                    }

                    const auto& ts = pb.flowEdgeLabelTextSizes[ei];
                    drawCtx.defaultColor = toD2dColor(palette.onSurfaceVariant);
                    pb.flowEdgeLabelLayouts[ei]->Draw(&drawCtx, textRenderer.get(),
                        pl + (pw - ts.width) * 0.5f, pt + (ph - ts.height) * 0.5f);
                }
            }

            const COLORREF decisionCol = palette.dark ? RGB(0xF5, 0xB8, 0x56) : RGB(0xC0, 0x76, 0x04);
            const COLORREF terminalCol = palette.dark ? RGB(0x56, 0xD3, 0x99) : RGB(0x14, 0x82, 0x55);
            const COLORREF processCol = palette.primary;

            for (size_t ni = 0; ni < st.layout.nodes.size(); ++ni) {
                const auto& n = st.layout.nodes[ni];
                ID2D1PathGeometry* cachedGeom = (ni < st.nodeGeoms.size()) ? st.nodeGeoms[ni].get() : nullptr;
                const bool isHovered = !forPrint && !suppressInteractive && (static_cast<int>(n.index) == st.hoveredNodeIdx);
                const bool isSelectedNode = !forPrint && (static_cast<int>(n.index) == st.activeNodeIdx);

                COLORREF accent = processCol;
                if (n.shape == FlowNodeShape::Diamond || n.shape == FlowNodeShape::Hexagon) {
                    accent = decisionCol;
                } else if (n.shape == FlowNodeShape::Stadium || n.shape == FlowNodeShape::Circle ||
                           n.shape == FlowNodeShape::DoubleCircle) {
                    accent = terminalCol;
                }

                const COLORREF fillCol = blendColor(canvasBg, accent,
                    palette.dark ? (isHovered ? 0.28f : 0.18f) : (isHovered ? 0.18f : 0.11f));
                const float borderW = (isHovered ? 2.0f : 1.5f) * s;
                const float borderAlpha = isHovered ? 0.98f : 0.78f;

                const float l = n.x;
                const float t = n.y;
                const float r = n.x + n.width;
                const float b = n.y + n.height;

                if (isSelectedNode) {
                    const float ro = 3.5f * s;
                    const D2D1_ROUNDED_RECT ringRr = makeRoundedRect(
                        l - ro, t - ro, r + ro, b + ro, 10.0f * s);
                    br->SetColor(toD2dColor(accent, 0.65f));
                    rt->DrawRoundedRectangle(&ringRr, br, 1.8f * s);
                }

                switch (n.shape) {
                case FlowNodeShape::Stadium:
                case FlowNodeShape::Circle:
                case FlowNodeShape::DoubleCircle: {
                    const float rad = n.height * 0.5f;
                    const D2D1_ROUNDED_RECT rr = makeRoundedRect(l, t, r, b, rad);
                    br->SetColor(toD2dColor(fillCol));
                    rt->FillRoundedRectangle(&rr, br);
                    br->SetColor(toD2dColor(accent, borderAlpha));
                    rt->DrawRoundedRectangle(&rr, br, borderW);
                    if (n.shape == FlowNodeShape::DoubleCircle) {
                        const float ins = 3.5f * s;
                        const D2D1_ROUNDED_RECT inner = makeRoundedRect(
                            l + ins, t + ins, r - ins, b - ins, std::max(2.0f, rad - ins));
                        rt->DrawRoundedRectangle(&inner, br, 1.1f * s);
                    }
                    break;
                }
                case FlowNodeShape::Cylinder: {
                    const float ry = std::min(n.height * 0.16f, 7.0f * s);
                    const float rx = n.width * 0.5f;
                    const float cx = (l + r) * 0.5f;
                    const D2D1_RECT_F bodyR = makeRectF(l, t + ry, r, b - ry);
                    const D2D1_ELLIPSE topE{makePointF(cx, t + ry), rx, ry};
                    const D2D1_ELLIPSE botE{makePointF(cx, b - ry), rx, ry};
                    br->SetColor(toD2dColor(fillCol));
                    rt->FillEllipse(&botE, br);
                    br->SetColor(toD2dColor(accent, borderAlpha));
                    rt->DrawEllipse(&botE, br, borderW);
                    br->SetColor(toD2dColor(fillCol));
                    rt->FillRectangle(&bodyR, br);
                    rt->FillEllipse(&topE, br);
                    br->SetColor(toD2dColor(accent, borderAlpha));
                    rt->DrawLine(makePointF(l, t + ry), makePointF(l, b - ry), br, borderW);
                    rt->DrawLine(makePointF(r, t + ry), makePointF(r, b - ry), br, borderW);
                    rt->DrawEllipse(&topE, br, borderW);
                    break;
                }
                case FlowNodeShape::Subroutine: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        br->SetColor(toD2dColor(accent, borderAlpha));
                        rt->DrawGeometry(cachedGeom, br, borderW);
                    }
                    const float ins = 8.0f * s;
                    rt->DrawLine(makePointF(l + ins, t), makePointF(l + ins, b), br, 1.25f * s);
                    rt->DrawLine(makePointF(r - ins, t), makePointF(r - ins, b), br, 1.25f * s);
                    break;
                }
                default: {
                    if (cachedGeom) {
                        br->SetColor(toD2dColor(fillCol));
                        rt->FillGeometry(cachedGeom, br);
                        br->SetColor(toD2dColor(accent, borderAlpha));
                        rt->DrawGeometry(cachedGeom, br, borderW);
                    }
                    break;
                }
                }

                if (n.index < pb.flowNodeLayouts.size() && pb.flowNodeLayouts[n.index]) {
                    const auto& ts = pb.flowNodeTextSizes[n.index];
                    const float cyShift = (n.shape == FlowNodeShape::Cylinder) ? (2.5f * s) : 0.0f;
                    drawCtx.defaultColor = toD2dColor(palette.onSurface);
                    pb.flowNodeLayouts[n.index]->Draw(&drawCtx, textRenderer.get(),
                        l + (n.width - ts.width) * 0.5f, t + (n.height - ts.height) * 0.5f + cyShift);
                }
            }

            rt->SetTextAntialiasMode(forPrint ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
            rt->SetTransform(savedMat);

            if ((isCardHovered || isActive) && mindmapHintFmt &&
                (st.canvasRect.right - st.canvasRect.left) > 220.0f * s) {
                const wchar_t* hint = isActive
                    ? (englishUi ? L"Drag to pan \u00B7 Wheel to zoom \u00B7 Click node to jump"
                                 : L"\u62D6\u62FD\u5E73\u79FB \u00B7 \u6EDA\u8F6E\u7F29\u653E \u00B7 \u70B9\u51FB\u8282\u70B9\u8DF3\u8F6C\u6E90\u7801")
                    : (englishUi ? L"Click node to jump \u00B7 Ctrl+Wheel to zoom"
                                 : L"\u70B9\u51FB\u8282\u70B9\u8DF3\u8F6C\u6E90\u7801 \u00B7 Ctrl+\u6EDA\u8F6E\u7F29\u653E");
                const float hPad = 8.0f * s;
                const float pillH = 20.0f * s;
                const float pillW = std::min(st.canvasRect.right - st.canvasRect.left - 16.0f * s,
                    std::round((isActive ? 248.0f : 210.0f) * s));
                const D2D1_RECT_F hr = makeRectF(
                    st.canvasRect.left + hPad,
                    st.canvasRect.bottom - pillH - hPad,
                    st.canvasRect.left + hPad + pillW,
                    st.canvasRect.bottom - hPad);
                const D2D1_ROUNDED_RECT hrRr = makeRoundedRect(hr.left, hr.top, hr.right, hr.bottom, 6.0f * s);
                br->SetColor(toD2dColor(palette.cardBg, palette.dark ? 0.78f : 0.84f));
                rt->FillRoundedRectangle(&hrRr, br);
                const D2D1_RECT_F htr = makeRectF(hr.left + 7.0f * s, hr.top, hr.right - 6.0f * s, hr.bottom);
                br->SetColor(toD2dColor(palette.onSurfaceVariant, 0.82f));
                rt->DrawText(hint, static_cast<UINT32>(wcslen(hint)), mindmapHintFmt.get(), &htr, br);
            }

            rt->PopAxisAlignedClip();
        }

        const float strokeW = std::max(1.0f, std::round((isActive ? 1.35f : 1.0f) * s));
        const float half = strokeW * 0.5f;
        br->SetColor(isActive
            ? toD2dColor(palette.primary, palette.dark ? 0.68f : 0.58f)
            : toD2dColor(palette.outlineVariant, 0.58f));
        drawContinuousRectCached(rt, br,
            item.rect.left + half, item.rect.top + half,
            item.rect.right - half, item.rect.bottom - half,
            std::max(0.5f, item.radius - half), strokeW);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:VISUAL_RENDER_AND_BACKBUFFER_PAINT] Tile cache, hardware Present1, device recovery, paintToDc
    // ----------------------------------------------------------------------------

    bool isMindmapDynamic(size_t mmIdx, size_t blockIdx) const {
        if (activeMindmapBlock == static_cast<int>(blockIdx)) return true;
        if (hoveredMindmapIdx == static_cast<int>(mmIdx)) return true;
        if (panningMindmap && !panningIsFlowchart && panMindmapIdx == mmIdx) return true;
        if (mmIdx < mindmapStates.size() && mindmapStates[mmIdx].diagramTileStale) return true;
        return false;
    }

    bool isFlowchartDynamic(size_t fcIdx, size_t blockIdx) const {
        if (activeMindmapBlock == static_cast<int>(blockIdx)) return true;
        if (hoveredFlowchartIdx == static_cast<int>(fcIdx)) return true;
        if (panningMindmap && panningIsFlowchart && panMindmapIdx == fcIdx) return true;
        if (fcIdx < flowchartStates.size() && flowchartStates[fcIdx].diagramTileStale) return true;
        return false;
    }

    void flushStaleDiagramTilesIfSettled() {
        for (size_t i = 0; i < mindmapStates.size(); ++i) {
            auto& st = mindmapStates[i];
            if (!st.diagramTileStale) continue;
            const bool activeOrHov =
                (activeMindmapBlock == static_cast<int>(st.blockIndex)) ||
                (hoveredMindmapIdx == static_cast<int>(i)) ||
                (panningMindmap && !panningIsFlowchart && panMindmapIdx == i);
            if (!activeOrHov) {
                invalidateTilesForRect(st.cardRect);
                st.diagramTileStale = false;
            }
        }
        for (size_t i = 0; i < flowchartStates.size(); ++i) {
            auto& st = flowchartStates[i];
            if (!st.diagramTileStale) continue;
            const bool activeOrHov =
                (activeMindmapBlock == static_cast<int>(st.blockIndex)) ||
                (hoveredFlowchartIdx == static_cast<int>(i)) ||
                (panningMindmap && panningIsFlowchart && panMindmapIdx == i);
            if (!activeOrHov) {
                invalidateTilesForRect(st.cardRect);
                st.diagramTileStale = false;
            }
        }
    }

    void drawCodeCopyButton(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                            const VisualItem& item, const VsCodePalette& vsPal) {
        if (!copyBtnFmt || item.copyBtnRect.right <= item.copyBtnRect.left) return;
        const bool isCopied = (copiedBlock == static_cast<int>(item.blockIndex));
        const bool isHov = (hoveredCopyBlock == static_cast<int>(item.blockIndex));
        const float btnR = item.copyBtnRadius;
        const D2D1_ROUNDED_RECT btnRr = makeRoundedRect(
            item.copyBtnRect.left, item.copyBtnRect.top,
            item.copyBtnRect.right, item.copyBtnRect.bottom, btnR);
        if (isCopied) {
            br->SetColor(toD2dColor(palette.primaryContainer));
            rt->FillRoundedRectangle(&btnRr, br);
        } else if (isHov) {
            br->SetColor(toD2dColor(palette.onSurface, palette.dark ? 0.12f : 0.08f));
            rt->FillRoundedRectangle(&btnRr, br);
        }
        const wchar_t* lbl = isCopied
            ? (englishUi ? L"Copied" : L"\u5DF2\u590D\u5236")
            : (englishUi ? L"Copy" : L"\u590D\u5236");
        br->SetColor(toD2dColor(isCopied ? palette.onPrimaryContainer : vsPal.headerText));
        rt->DrawText(lbl, static_cast<UINT32>(wcslen(lbl)), copyBtnFmt.get(), &item.copyBtnRect, br);
    }

    void drawVisualItem(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                        const VisualItem& item, float s, DrawContext& drawCtx,
                        const VsCodePalette& vsPal, bool forPrint, RenderLayer layer) {
        if (layer == RenderLayer::DynamicOverlay) {
            if (forPrint) return;
            switch (item.kind) {
            case VisualItem::Kind::CalloutHeader:
                if (item.calloutFold != CalloutFold::None &&
                    item.calloutFoldKey != 0 &&
                    item.calloutFoldKey == hoveredCalloutToggleKey) {
                    const auto cs = calloutStyle(item.callout, palette.dark, palette.primary);
                    const float pad = std::round(4.0f * s);
                    br->SetColor(toD2dColor(cs.accent, palette.dark ? 0.16f : 0.11f));
                    fillContinuousRectCached(rt, br,
                        item.calloutChevronRect.left - pad,
                        item.calloutChevronRect.top - pad,
                        item.calloutChevronRect.right + pad,
                        item.calloutChevronRect.bottom + pad,
                        std::round(5.0f * s));
                }
                break;
            case VisualItem::Kind::CodeBlockCard:
                drawCodeCopyButton(rt, br, item, vsPal);
                break;
            case VisualItem::Kind::MathBlockCard:
                if (hasSelection()) {
                    const auto [selS, selE] = orderedSelection();
                    const int bIdx = static_cast<int>(item.textBoxIndex);
                    const bool isSelected =
                        (bIdx > selS.box && bIdx < selE.box) ||
                        (bIdx == selS.box && (selE.box > bIdx || selE.pos > selS.pos)) ||
                        (bIdx == selE.box && selE.box > selS.box && selE.pos > 0);
                    if (isSelected) {
                        br->SetColor(toD2dColor(palette.primary, palette.dark ? 0.30f : 0.22f));
                        fillContinuousRectCached(rt, br,
                            item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
                    }
                }
                break;
            case VisualItem::Kind::MindmapCard:
                if (isMindmapDynamic(item.mindmapIndex, item.blockIndex)) {
                    br->SetColor(toD2dColor(palette.cardBg));
                    rt->FillRectangle(&item.rect, br);
                    drawMindmapCard(rt, br, item, s, drawCtx, false, false);
                }
                break;
            case VisualItem::Kind::FlowchartCard:
                if (isFlowchartDynamic(item.flowchartIndex, item.blockIndex)) {
                    br->SetColor(toD2dColor(palette.cardBg));
                    rt->FillRectangle(&item.rect, br);
                    drawFlowchartCard(rt, br, item, s, drawCtx, false, false);
                }
                break;
            case VisualItem::Kind::TextBoxRef:
                if (hasSelection() && item.textBoxIndex < textBoxes.size()) {
                    const auto [selS, selE] = orderedSelection();
                    const int bIdx = static_cast<int>(item.textBoxIndex);
                    if (bIdx >= selS.box && bIdx <= selE.box) {
                        auto& tb = textBoxes[item.textBoxIndex];
                        if (!tb.layout && tb.canEvict) {
                            ensureTextBoxLayout(tb);
                        }
                        if (tb.layout) {
                            if (tb.hasClipRect) {
                                rt->PushAxisAlignedClip(&tb.clipRect, D2D1_ANTIALIAS_MODE_ALIASED);
                            }
                            drawSelectionForBox(rt, br, item.textBoxIndex, tb, s, true);
                            drawSelectionPillOverlay(rt, br, item.textBoxIndex, tb);
                            if (tb.hasClipRect) {
                                rt->PopAxisAlignedClip();
                            }
                        }
                    }
                }
                break;
            default:
                break;
            }
            return;
        }

        switch (item.kind) {
        case VisualItem::Kind::HeadingRule: {
            br->SetColor(toD2dColor(palette.outlineVariant, 0.55f));
            const D2D1_ROUNDED_RECT rr = makeRoundedRect(item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
            rt->FillRoundedRectangle(&rr, br);
            break;
        }
        case VisualItem::Kind::HrLine: {
            br->SetColor(toD2dColor(palette.outlineVariant, 0.65f));
            const D2D1_ROUNDED_RECT rr = makeRoundedRect(item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
            rt->FillRoundedRectangle(&rr, br);
            break;
        }
        case VisualItem::Kind::ListBullet: {
            br->SetColor(toD2dColor(palette.primary));
            const float cx = (item.rect.left + item.rect.right) * 0.5f;
            const float cy = (item.rect.top + item.rect.bottom) * 0.5f;
            const float r = (item.rect.right - item.rect.left) * 0.5f;
            if (item.listDepth <= 1) {
                const D2D1_ELLIPSE el{makePointF(cx, cy), r, r};
                rt->FillEllipse(&el, br);
            } else if (item.listDepth == 2) {
                const D2D1_ELLIPSE el{makePointF(cx, cy), r, r};
                rt->DrawEllipse(&el, br, 1.35f * s);
            } else {
                const D2D1_ROUNDED_RECT rr = makeRoundedRect(
                    item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, 1.5f * s);
                rt->FillRoundedRectangle(&rr, br);
            }
            break;
        }
        case VisualItem::Kind::ListNumber: {
            if (listNumFmt && !item.label.empty()) {
                br->SetColor(toD2dColor(palette.primary));
                rt->DrawText(item.label.c_str(), static_cast<UINT32>(item.label.size()),
                    listNumFmt.get(), &item.rect, br);
            }
            break;
        }
        case VisualItem::Kind::TaskBox: {
            if (item.checked) {
                const D2D1_ROUNDED_RECT rr = makeRoundedRect(
                    item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
                br->SetColor(toD2dColor(palette.primary));
                rt->FillRoundedRectangle(&rr, br);
                br->SetColor(toD2dColor(palette.onPrimary));
                const float w = item.rect.right - item.rect.left;
                const float h = item.rect.bottom - item.rect.top;
                const D2D1_POINT_2F p1 = makePointF(item.rect.left + w * 0.24f, item.rect.top + h * 0.52f);
                const D2D1_POINT_2F p2 = makePointF(item.rect.left + w * 0.44f, item.rect.top + h * 0.72f);
                const D2D1_POINT_2F p3 = makePointF(item.rect.left + w * 0.78f, item.rect.top + h * 0.30f);
                rt->DrawLine(p1, p2, br, 1.8f * s);
                rt->DrawLine(p2, p3, br, 1.8f * s);
            } else {
                const float sw = 1.35f * s;
                const float half = sw * 0.5f;
                const D2D1_ROUNDED_RECT rr = makeRoundedRect(
                    item.rect.left + half, item.rect.top + half,
                    item.rect.right - half, item.rect.bottom - half,
                    std::max(0.5f, item.radius - half));
                br->SetColor(toD2dColor(palette.outline));
                rt->DrawRoundedRectangle(&rr, br, sw);
            }
            break;
        }
        case VisualItem::Kind::QuoteCard: {
            if (item.callout != CalloutKind::None) {
                const auto cs = calloutStyle(item.callout, palette.dark, palette.primary);
                const COLORREF bgBase = forPrint ? RGB(255, 255, 255) : palette.cardBg;
                const float tintAlpha = forPrint ? 0.07f : (palette.dark ? 0.13f : 0.085f);
                const COLORREF fillColor = blendColor(bgBase, cs.accent, tintAlpha);
                br->SetColor(toD2dColor(fillColor));
                fillContinuousRectCached(rt, br,
                    item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);

                const float strokeW = std::max(1.0f, std::round(1.0f * s));
                const float half = strokeW * 0.5f;
                br->SetColor(toD2dColor(cs.accent, forPrint ? 0.28f : (palette.dark ? 0.30f : 0.22f)));
                drawContinuousRectCached(rt, br,
                    item.rect.left + half, item.rect.top + half,
                    item.rect.right - half, item.rect.bottom - half,
                    std::max(0.5f, item.radius - half), strokeW);
            } else {
                const COLORREF accentColor = (item.quoteDepth <= 1)
                    ? palette.primary
                    : blendColor(palette.primary, palette.tertiary, 0.45f);

                const float barW = 3.5f * s;
                const float barLeft = item.rect.left + std::round(1.0f * s);
                const float barPadY = std::round(2.0f * s);
                const float barTop = item.rect.top + barPadY;
                const float barBot = std::max(barTop + barW, item.rect.bottom - barPadY);
                const D2D1_ROUNDED_RECT barRr = makeRoundedRect(
                    barLeft, barTop, barLeft + barW, barBot, barW * 0.5f);
                br->SetColor(toD2dColor(accentColor));
                rt->FillRoundedRectangle(&barRr, br);
            }
            break;
        }
        case VisualItem::Kind::CalloutHeader: {
            const auto cs = calloutStyle(item.callout, palette.dark, palette.primary);
            const bool isFoldable = (item.calloutFold != CalloutFold::None);
            if (layer == RenderLayer::Full && !forPrint && isFoldable &&
                item.calloutFoldKey != 0 && item.calloutFoldKey == hoveredCalloutToggleKey) {
                const float pad = std::round(4.0f * s);
                br->SetColor(toD2dColor(cs.accent, palette.dark ? 0.16f : 0.11f));
                fillContinuousRectCached(rt, br,
                    item.calloutChevronRect.left - pad,
                    item.calloutChevronRect.top - pad,
                    item.calloutChevronRect.right + pad,
                    item.calloutChevronRect.bottom + pad,
                    std::round(5.0f * s));
            }
            br->SetColor(toD2dColor(cs.accent));
            drawCalloutIcon(drawCtx.d2dFactory, rt, br, roundStrokeStyle.get(),
                item.callout, item.calloutIconRect, s);
            if (isFoldable) {
                br->SetColor(toD2dColor(cs.accent, forPrint ? 0.78f : 0.85f));
                drawCalloutChevron(rt, br, roundStrokeStyle.get(),
                    item.calloutChevronRect, item.calloutCollapsed, s);
            }
            break;
        }
        case VisualItem::Kind::CodeBlockCard: {
            br->SetColor(toD2dColor(vsPal.bg));
            fillContinuousRectCached(rt, br,
                item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);

            if (item.headerBottomY > item.rect.top) {
                br->SetColor(toD2dColor(vsPal.headerBg));
                fillContinuousRectCached(rt, br,
                    item.rect.left, item.rect.top, item.rect.right, item.headerBottomY,
                    item.radius, true, true, false, false);
                const float divY = std::floor(item.headerBottomY) + 0.5f;
                br->SetColor(toD2dColor(vsPal.border));
                rt->DrawLine(makePointF(item.rect.left, divY), makePointF(item.rect.right, divY),
                    br, std::max(1.0f, std::round(1.0f * s)));
            }

            const float strokeW = std::max(1.0f, std::round(1.0f * s));
            const float half = strokeW * 0.5f;
            br->SetColor(toD2dColor(vsPal.border));
            drawContinuousRectCached(rt, br,
                item.rect.left + half, item.rect.top + half,
                item.rect.right - half, item.rect.bottom - half,
                std::max(0.5f, item.radius - half), strokeW);

            if (!item.label.empty() && codeLangFmt) {
                const float langRight = forPrint
                    ? (item.rect.right - 12.0f * s)
                    : std::max(item.rect.left + 40.0f * s, item.copyBtnRect.left - 8.0f * s);
                const D2D1_RECT_F langR = makeRectF(
                    item.rect.left + 12.0f * s, item.rect.top, langRight, item.headerBottomY);
                br->SetColor(toD2dColor(vsPal.headerText));
                rt->DrawText(item.label.c_str(), static_cast<UINT32>(item.label.size()),
                    codeLangFmt.get(), &langR, br);
            }

            if (layer == RenderLayer::Full && !forPrint) {
                drawCodeCopyButton(rt, br, item, vsPal);
            }
            break;
        }
        case VisualItem::Kind::MathBlockCard: {
            if (layer == RenderLayer::Full && !forPrint && hasSelection()) {
                const auto [selS, selE] = orderedSelection();
                const int bIdx = static_cast<int>(item.textBoxIndex);
                const bool isSelected =
                    (bIdx > selS.box && bIdx < selE.box) ||
                    (bIdx == selS.box && (selE.box > bIdx || selE.pos > selS.pos)) ||
                    (bIdx == selE.box && selE.box > selS.box && selE.pos > 0);
                if (isSelected) {
                    br->SetColor(toD2dColor(palette.selectionBg, 0.55f));
                    fillContinuousRectCached(rt, br,
                        item.rect.left, item.rect.top, item.rect.right, item.rect.bottom, item.radius);
                }
            }

            if (item.mathBox) {
                const D2D1_COLOR_F fg = toD2dColor(palette.onSurface);
                rt->PushAxisAlignedClip(item.rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                if (std::abs(item.mathScale - 1.0f) > 0.01f) {
                    D2D1_MATRIX_3X2_F saved{};
                    rt->GetTransform(&saved);
                    D2D1_MATRIX_3X2_F m{};
                    m._11 = item.mathScale * saved._11;
                    m._12 = item.mathScale * saved._12;
                    m._21 = item.mathScale * saved._21;
                    m._22 = item.mathScale * saved._22;
                    m._31 = item.mathOriginX * saved._11 + item.mathBaselineY * saved._21 + saved._31;
                    m._32 = item.mathOriginX * saved._12 + item.mathBaselineY * saved._22 + saved._32;
                    rt->SetTransform(m);
                    item.mathBox->draw(rt, br, 0.0f, 0.0f, fg);
                    rt->SetTransform(saved);
                } else {
                    item.mathBox->draw(rt, br, item.mathOriginX, item.mathBaselineY, fg);
                }
                rt->PopAxisAlignedClip();
            }
            break;
        }
        case VisualItem::Kind::MindmapCard: {
            drawMindmapCard(rt, br, item, s, drawCtx, forPrint, layer == RenderLayer::StaticTile);
            break;
        }
        case VisualItem::Kind::FlowchartCard: {
            drawFlowchartCard(rt, br, item, s, drawCtx, forPrint, layer == RenderLayer::StaticTile);
            break;
        }
        case VisualItem::Kind::TableFrame: {
            const bool hasBodyRows = item.rowYs.size() > 2;
            if (item.headerBottomY > item.rect.top) {
                const COLORREF hdrFill = blendColor(palette.cardBg, palette.codeSurface, palette.dark ? 0.78f : 0.75f);
                br->SetColor(toD2dColor(hdrFill));
                fillContinuousRectCached(rt, br,
                    item.rect.left, item.rect.top, item.rect.right, item.headerBottomY,
                    item.radius, true, true, !hasBodyRows, !hasBodyRows);
            }

            if (hasBodyRows) {
                const COLORREF zebraFill = blendColor(palette.cardBg, palette.surfaceContainer, palette.dark ? 0.34f : 0.38f);
                br->SetColor(toD2dColor(zebraFill));
                for (size_t r = 1; r + 1 < item.rowYs.size(); ++r) {
                    if (r % 2 == 0) {
                        const float y0 = item.rowYs[r];
                        const float y1 = item.rowYs[r + 1];
                        const bool isLastRow = (r + 2 == item.rowYs.size());
                        if (isLastRow) {
                            fillContinuousRectCached(rt, br,
                                item.rect.left, y0, item.rect.right, y1,
                                item.radius, false, false, true, true);
                        } else {
                            const D2D1_RECT_F band = makeRectF(item.rect.left, y0, item.rect.right, y1);
                            rt->FillRectangle(&band, br);
                        }
                    }
                }
            }

            const float lineW = std::max(1.0f, std::round(1.0f * s));
            for (size_t r = 1; r + 1 < item.rowYs.size(); ++r) {
                const bool isHdrSep = (std::abs(item.rowYs[r] - item.headerBottomY) < 1.5f);
                const float ry = std::floor(item.rowYs[r]) + 0.5f;
                br->SetColor(toD2dColor(palette.outlineVariant, isHdrSep ? 0.80f : 0.45f));
                rt->DrawLine(makePointF(item.rect.left, ry), makePointF(item.rect.right, ry),
                    br, isHdrSep ? std::max(1.5f, lineW * 1.4f) : lineW);
            }
            br->SetColor(toD2dColor(palette.outlineVariant, 0.45f));
            for (size_t c = 1; c + 1 < item.colXs.size(); ++c) {
                const float cx = std::floor(item.colXs[c]) + 0.5f;
                rt->DrawLine(makePointF(cx, item.rect.top), makePointF(cx, item.rect.bottom), br, lineW);
            }

            const float half = lineW * 0.5f;
            br->SetColor(toD2dColor(palette.outlineVariant, 0.68f));
            drawContinuousRectCached(rt, br,
                item.rect.left + half, item.rect.top + half,
                item.rect.right - half, item.rect.bottom - half,
                std::max(0.5f, item.radius - half), lineW);
            break;
        }
        case VisualItem::Kind::TextBoxRef: {
            if (item.textBoxIndex >= textBoxes.size()) break;
            auto& tb = textBoxes[item.textBoxIndex];
            if (!tb.layout && tb.canEvict) {
                ensureTextBoxLayout(tb);
            }
            if (!tb.layout) break;
            if (tb.hasClipRect) {
                rt->PushAxisAlignedClip(&tb.clipRect, D2D1_ANTIALIAS_MODE_ALIASED);
            }
            drawWrappedHighlightSpans(rt, br, tb, s);
            drawWrappedCodeSpans(rt, br, tb, s);
            if (layer == RenderLayer::Full && !forPrint) {
                drawSelectionForBox(rt, br, item.textBoxIndex, tb, s, false);
            }
            drawCtx.defaultColor = tb.defaultColor;
            tb.layout->Draw(&drawCtx, textRenderer.get(), tb.x, tb.y);
            if (layer == RenderLayer::Full && !forPrint) {
                drawSelectionPillOverlay(rt, br, item.textBoxIndex, tb);
            }
            if (tb.hasClipRect) {
                rt->PopAxisAlignedClip();
            }
            break;
        }
        }
    }

    // Draws all VisualItems intersecting [visTop, visBot] into rt using 512px spatial bins when available.
    void drawVisualsToTarget(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                             float s, float visTop, float visBot, bool forPrint,
                             RenderLayer layer = RenderLayer::Full) {
        if (!rt || !br) return;
        const VsCodePalette vsPal = vscodeCodePalette(palette.dark);

        DrawContext drawCtx{};
        drawCtx.d2dFactory = d2dFactory.get();
        drawCtx.rt = rt;
        drawCtx.brush = br;
        drawCtx.strokeScale = s;

        if (!printMode && !forPrint && !visualBins.empty()) {
            const int numBins = static_cast<int>(visualBins.size());
            const int b0 = std::clamp(static_cast<int>(std::floor(visTop / kSpatialBinH)), 0, numBins - 1);
            const int b1 = std::clamp(static_cast<int>(std::floor(visBot / kSpatialBinH)), b0, numBins - 1);
            if (b0 == b1) {
                for (const uint32_t idx : visualBins[static_cast<size_t>(b0)]) {
                    const auto& item = visuals[idx];
                    if (item.rect.bottom < visTop || item.rect.top > visBot) continue;
                    drawVisualItem(rt, br, item, s, drawCtx, vsPal, false, layer);
                }
            } else {
                if (drawStampGen == 0xFFFFFFFFu) {
                    for (auto& v : visuals) v.lastDrawStamp = 0;
                    drawStampGen = 1;
                } else {
                    ++drawStampGen;
                }
                const uint32_t stamp = drawStampGen;
                frameVisIndices.clear();
                for (int b = b0; b <= b1; ++b) {
                    for (const uint32_t idx : visualBins[static_cast<size_t>(b)]) {
                        auto& item = visuals[idx];
                        if (item.lastDrawStamp == stamp) continue;
                        item.lastDrawStamp = stamp;
                        if (item.rect.bottom < visTop || item.rect.top > visBot) continue;
                        frameVisIndices.push_back(idx);
                    }
                }
                std::sort(frameVisIndices.begin(), frameVisIndices.end());
                for (const uint32_t idx : frameVisIndices) {
                    drawVisualItem(rt, br, visuals[idx], s, drawCtx, vsPal, false, layer);
                }
            }
            return;
        }

        for (const auto& item : visuals) {
            if (item.rect.bottom < visTop || item.rect.top > visBot) continue;
            drawVisualItem(rt, br, item, s, drawCtx, vsPal, forPrint, layer);
        }
    }

    const PreviewTile* findValidTile(int tileIdx, int curW) const {
        for (const auto& tile : tilePool) {
            if (tile.tileIndex == tileIdx && tile.widthPx == curW &&
                tile.contentGen == tileContentGen && !tile.dirty && tile.bitmap) {
                return &tile;
            }
        }
        return nullptr;
    }

    PreviewTile* acquireOrRenderTile(int tileIdx, int curW, float s, bool& outRasterized, HRESULT& outErrHr) {
        outRasterized = false;
        outErrHr = S_OK;
        if (!d2dCtx || !gpuBrush || tileIdx < 0 || curW <= 0) return nullptr;

        for (auto& tile : tilePool) {
            if (tile.tileIndex == tileIdx && tile.widthPx == curW &&
                tile.contentGen == tileContentGen && !tile.dirty && tile.bitmap) {
                tile.lastUsedTick = ++tileLruTick;
                return &tile;
            }
        }

        PreviewTile* slot = nullptr;
        for (auto& tile : tilePool) {
            if (tile.tileIndex == tileIdx && tile.widthPx == curW) {
                slot = &tile;
                break;
            }
        }
        if (!slot && tilePool.size() < kMaxPreviewTiles) {
            tilePool.emplace_back();
            slot = &tilePool.back();
        }
        if (!slot) {
            auto oldest = std::min_element(tilePool.begin(), tilePool.end(),
                [](const PreviewTile& a, const PreviewTile& b) { return a.lastUsedTick < b.lastUsedTick; });
            slot = &(*oldest);
        }

        if (!slot->bitmap || slot->widthPx != curW) {
            slot->bitmap.reset();
            D2D1_BITMAP_PROPERTIES1 props{};
            props.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
            props.dpiX = 96.0f;
            props.dpiY = 96.0f;
            props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
            const D2D1_SIZE_U sz{static_cast<UINT32>(curW), static_cast<UINT32>(kTileH)};
            const HRESULT chr = d2dCtx->CreateBitmap(sz, nullptr, 0, &props, slot->bitmap.put());
            if (FAILED(chr) || !slot->bitmap) {
                outErrHr = chr;
                slot->widthPx = 0;
                slot->dirty = true;
                return nullptr;
            }
            slot->widthPx = curW;
        }

        const VsCodePalette vsPal = vscodeCodePalette(palette.dark);
        DrawContext drawCtx{};
        drawCtx.d2dFactory = d2dFactory.get();
        drawCtx.rt = d2dCtx.get();
        drawCtx.brush = gpuBrush.get();
        drawCtx.strokeScale = s;

        d2dCtx->SetTarget(slot->bitmap.get());
        d2dCtx->BeginDraw();
        d2dCtx->SetTransform(identityMatrix());
        d2dCtx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        d2dCtx->Clear(toD2dColor(palette.cardBg));

        D2D1_MATRIX_3X2_F tileMat = identityMatrix();
        tileMat._32 = -static_cast<float>(tileIdx * kTileH);
        d2dCtx->SetTransform(tileMat);

        if (static_cast<size_t>(tileIdx) < visualBins.size()) {
            const float tileTop = static_cast<float>(tileIdx * kTileH) - 4.0f;
            const float tileBot = static_cast<float>((tileIdx + 1) * kTileH) + 4.0f;
            for (const uint32_t idx : visualBins[static_cast<size_t>(tileIdx)]) {
                const auto& item = visuals[idx];
                if (item.rect.bottom < tileTop || item.rect.top > tileBot) continue;
                drawVisualItem(d2dCtx.get(), gpuBrush.get(), item, s, drawCtx, vsPal, false, RenderLayer::StaticTile);
            }
        }

        const HRESULT endHr = d2dCtx->EndDraw();
        d2dCtx->SetTarget(nullptr);
        if (FAILED(endHr)) {
            outErrHr = endHr;
            slot->dirty = true;
            return nullptr;
        }

        slot->tileIndex = tileIdx;
        slot->widthPx = curW;
        slot->contentGen = tileContentGen;
        slot->dirty = false;
        slot->lastUsedTick = ++tileLruTick;
        outRasterized = true;
        return slot;
    }

    bool renderHardwareSceneToTarget(ID2D1Bitmap1* targetBmp, int curW, int curH, HRESULT& outErrHr) {
        outErrHr = S_OK;
        if (!d2dCtx || !gpuBrush || !targetBmp || curW <= 0 || curH <= 0) return false;

        ensureViewportVisualsReady();

        if (loadingPlaceholder || visuals.empty()) {
            d2dCtx->SetTarget(targetBmp);
            d2dCtx->BeginDraw();
            d2dCtx->SetTransform(identityMatrix());
            d2dCtx->Clear(toD2dColor(palette.cardBg));
            const HRESULT endHr = d2dCtx->EndDraw();
            d2dCtx->SetTarget(nullptr);
            if (FAILED(endHr)) {
                outErrHr = endHr;
                return false;
            }
            return true;
        }

        const float s = currentDpi() / 96.0f;
        const int scrollInt = static_cast<int>(std::lround(scrollYPx));

        // During continuous interactive resize, bypass the tile cache (widths change every frame)
        // and draw only the visible viewport directly to the target bitmap.
        if (interactiveResize) {
            d2dCtx->SetTarget(targetBmp);
            d2dCtx->BeginDraw();
            d2dCtx->SetTransform(identityMatrix());
            d2dCtx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
            d2dCtx->Clear(toD2dColor(palette.cardBg));

            D2D1_MATRIX_3X2_F scrollMat = identityMatrix();
            scrollMat._32 = -static_cast<float>(scrollInt);
            d2dCtx->SetTransform(scrollMat);
            const float visTop = static_cast<float>(scrollInt) - 40.0f * s;
            const float visBot = static_cast<float>(scrollInt + curH) + 40.0f * s;
            drawVisualsToTarget(d2dCtx.get(), gpuBrush.get(), s, visTop, visBot, false, RenderLayer::Full);

            const HRESULT endHr = d2dCtx->EndDraw();
            d2dCtx->SetTarget(nullptr);
            if (FAILED(endHr)) {
                outErrHr = endHr;
                return false;
            }
            return true;
        }

        flushStaleDiagramTilesIfSettled();

        const int maxTileIdx = std::max(0, static_cast<int>(visualBins.size()) - 1);
        const int firstTile = std::clamp(scrollInt / kTileH, 0, maxTileIdx);
        const int lastTile = std::clamp((scrollInt + curH - 1) / kTileH, firstTile, maxTileIdx);

        int rasterizedCount = 0;
        for (int ti = firstTile; ti <= lastTile; ++ti) {
            bool didRast = false;
            if (!acquireOrRenderTile(ti, curW, s, didRast, outErrHr)) {
                return false;
            }
            if (didRast) ++rasterizedCount;
        }

        // Pre-rasterize one adjacent tile ahead of scroll direction when approaching a tile boundary.
        if (rasterizedCount == 0 && scrollDir != 0) {
            if (scrollDir > 0 && lastTile < maxTileIdx &&
                (scrollInt + curH) > (lastTile + 1) * kTileH - 160 &&
                (lastTile + 1) * kTileH < static_cast<int>(std::ceil(contentHeightPx))) {
                bool dummy = false;
                HRESULT preErr = S_OK;
                acquireOrRenderTile(lastTile + 1, curW, s, dummy, preErr);
            } else if (scrollDir < 0 && firstTile > 0 &&
                       scrollInt < firstTile * kTileH + 160) {
                bool dummy = false;
                HRESULT preErr = S_OK;
                acquireOrRenderTile(firstTile - 1, curW, s, dummy, preErr);
            }
        }

        d2dCtx->SetTarget(targetBmp);
        d2dCtx->BeginDraw();
        d2dCtx->SetTransform(identityMatrix());
        d2dCtx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        d2dCtx->Clear(toD2dColor(palette.cardBg));

        for (int ti = firstTile; ti <= lastTile; ++ti) {
            const PreviewTile* tile = findValidTile(ti, curW);
            if (!tile || !tile->bitmap) continue;
            const float dstTop = static_cast<float>(ti * kTileH - scrollInt);
            const D2D1_RECT_F dstR{0.0f, dstTop, static_cast<float>(curW), dstTop + static_cast<float>(kTileH)};
            const D2D1_RECT_F srcR{0.0f, 0.0f, static_cast<float>(curW), static_cast<float>(kTileH)};
            d2dCtx->DrawBitmap(tile->bitmap.get(), &dstR, 1.0f,
                D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &srcR);
        }

        D2D1_MATRIX_3X2_F scrollMat = identityMatrix();
        scrollMat._32 = -static_cast<float>(scrollInt);
        d2dCtx->SetTransform(scrollMat);
        const float visTop = static_cast<float>(scrollInt) - 40.0f * s;
        const float visBot = static_cast<float>(scrollInt + curH) + 40.0f * s;
        drawVisualsToTarget(d2dCtx.get(), gpuBrush.get(), s, visTop, visBot, false, RenderLayer::DynamicOverlay);

        const HRESULT endHr = d2dCtx->EndDraw();
        d2dCtx->SetTarget(nullptr);
        if (FAILED(endHr)) {
            outErrHr = endHr;
            return false;
        }
        return true;
    }

    bool prepareHardwareTilesForViewport(int curW, int curH, HRESULT& outErrHr) {
        outErrHr = S_OK;
        if (!d2dCtx || !gpuBrush || curW <= 0 || curH <= 0) return false;
        if (interactiveResize || loadingPlaceholder || visuals.empty()) return true;

        ensureViewportVisualsReady();
        flushStaleDiagramTilesIfSettled();

        const float s = currentDpi() / 96.0f;
        const int scrollInt = static_cast<int>(std::lround(scrollYPx));
        const int maxTileIdx = std::max(0, static_cast<int>(visualBins.size()) - 1);
        const int firstTile = std::clamp(scrollInt / kTileH, 0, maxTileIdx);
        const int lastTile = std::clamp((scrollInt + curH - 1) / kTileH, firstTile, maxTileIdx);

        int rasterizedCount = 0;
        for (int ti = firstTile; ti <= lastTile; ++ti) {
            bool didRast = false;
            if (!acquireOrRenderTile(ti, curW, s, didRast, outErrHr)) {
                return false;
            }
            if (didRast) ++rasterizedCount;
        }

        if (rasterizedCount == 0 && scrollDir != 0) {
            if (scrollDir > 0 && lastTile < maxTileIdx &&
                (scrollInt + curH) > (lastTile + 1) * kTileH - 160 &&
                (lastTile + 1) * kTileH < static_cast<int>(std::ceil(contentHeightPx))) {
                bool dummy = false;
                HRESULT preErr = S_OK;
                acquireOrRenderTile(lastTile + 1, curW, s, dummy, preErr);
            } else if (scrollDir < 0 && firstTile > 0 &&
                       scrollInt < firstTile * kTileH + 160) {
                bool dummy = false;
                HRESULT preErr = S_OK;
                acquireOrRenderTile(firstTile - 1, curW, s, dummy, preErr);
            }
        }
        return true;
    }

    bool renderHardwareAndPresent(int curW, int curH, bool forWindowPaint) {
        if (printMode || !hwnd || curW <= 0 || curH <= 0 || hardwareBackendDisabled) return false;
        if (blocksDirty || reflowDirty || curW != layoutWidthPx || curH != viewHeightPx) {
            reflowForWidth(curW, curH);
        } else {
            ensureViewportVisualsReady();
        }

        const bool isVisibleHwnd = (IsWindowVisible(hwnd) != FALSE);
        for (int attempt = 0; attempt < 2; ++attempt) {
            // Prepare D2D device context and pre-rasterize tiles (or offscreen interactive frame)
            // BEFORE creating or resizing the DXGI SwapChain so DWM never observes an empty/black
            // buffer between CreateSwapChainForHwnd/ResizeBuffers and Present1.
            if (!ensureHardwareResources(curW, curH, false)) {
                if (hardwareBackendDisabled) return false;
                if (attempt == 0) {
                    discardHardwareResources();
                    continue;
                }
                if (++hwConsecutiveFailures >= 3) hardwareBackendDisabled = true;
                return false;
            }

            HRESULT errHr = S_OK;
            const bool needSwapAllocOrResize = (!swapChain || !swapBackBitmap || swapW != curW || swapH != curH);
            bool renderedToOffscreen = false;
            if (interactiveResize && isVisibleHwnd && needSwapAllocOrResize &&
                ensureReadbackTargetBitmap(curW, curH)) {
                if (!renderHardwareSceneToTarget(readbackTargetBitmap.get(), curW, curH, errHr)) {
                    const bool canRetry = (attempt == 0) && (isDeviceLostHr(errHr) || shouldDiscardDeviceResourcesForHr(errHr));
                    if (shouldDiscardDeviceResourcesForHr(errHr)) {
                        discardHardwareResources();
                    }
                    if (canRetry) continue;
                    if (++hwConsecutiveFailures >= 3) hardwareBackendDisabled = true;
                    return false;
                }
                renderedToOffscreen = true;
            } else if (!interactiveResize && !loadingPlaceholder && !visuals.empty()) {
                if (!prepareHardwareTilesForViewport(curW, curH, errHr)) {
                    const bool canRetry = (attempt == 0) && (isDeviceLostHr(errHr) || shouldDiscardDeviceResourcesForHr(errHr));
                    if (shouldDiscardDeviceResourcesForHr(errHr)) {
                        discardHardwareResources();
                    }
                    if (canRetry) continue;
                    if (++hwConsecutiveFailures >= 3) hardwareBackendDisabled = true;
                    return false;
                }
            }

            if (!ensureHardwareResources(curW, curH, true)) {
                if (hardwareBackendDisabled) return false;
                if (attempt == 0) {
                    discardHardwareResources();
                    continue;
                }
                if (++hwConsecutiveFailures >= 3) hardwareBackendDisabled = true;
                return false;
            }

            bool backBufferReady = false;
            if (renderedToOffscreen && readbackTargetBitmap && swapBackBitmap) {
                const D2D1_POINT_2U dstPt{0, 0};
                const D2D1_RECT_U srcU{0, 0, static_cast<UINT32>(curW), static_cast<UINT32>(curH)};
                const HRESULT copyHr = swapBackBitmap->CopyFromBitmap(&dstPt, readbackTargetBitmap.get(), &srcU);
                if (SUCCEEDED(copyHr)) {
                    backBufferReady = true;
                } else if (isDeviceLostHr(copyHr)) {
                    discardHardwareResources();
                    if (attempt == 0) continue;
                    if (++hwConsecutiveFailures >= 3) hardwareBackendDisabled = true;
                    return false;
                }
            }

            if (!backBufferReady && !renderHardwareSceneToTarget(swapBackBitmap.get(), curW, curH, errHr)) {
                const bool canRetry = (attempt == 0) && (isDeviceLostHr(errHr) || shouldDiscardDeviceResourcesForHr(errHr));
                if (shouldDiscardDeviceResourcesForHr(errHr)) {
                    discardHardwareResources();
                }
                if (canRetry) continue;
                if (++hwConsecutiveFailures >= 3) hardwareBackendDisabled = true;
                return false;
            }

            DXGI_PRESENT_PARAMETERS presentParams{};
            const UINT syncInterval = (frameWakeCallback || !isVisibleHwnd) ? 0u : 1u;
            const HRESULT presentHr = swapChain->Present1(syncInterval, 0, &presentParams);
            if (FAILED(presentHr)) {
                const bool lost = isDeviceLostHr(presentHr);
                if (lost || shouldDiscardDeviceResourcesForHr(presentHr)) {
                    discardHardwareResources();
                }
                if (lost && attempt == 0) continue;
                if (++hwConsecutiveFailures >= 3) hardwareBackendDisabled = true;
                return false;
            }

            hwConsecutiveFailures = 0;
            if (forWindowPaint) {
                resetPaintRetry();
                lastPaintCommitted = true;
                lastPaintFallback = false;
                lastPaintedW = curW;
                lastPaintedH = curH;
                ++committedPaintSeq;
            }
            return true;
        }
        return false;
    }

    bool renderHardwareToMemoryDc(HDC targetDc, int destX, int destY, int curW, int curH, bool ensureOpaqueAlpha) {
        if (printMode || !hwnd || !targetDc || curW <= 0 || curH <= 0 || hardwareBackendDisabled) return false;
        if (blocksDirty || reflowDirty || curW != layoutWidthPx || curH != viewHeightPx) {
            reflowForWidth(curW, curH);
        } else {
            ensureViewportVisualsReady();
        }
        if (!ensureHardwareResources(curW, curH, false) || !ensureReadbackBitmaps(curW, curH)) {
            return false;
        }
        HRESULT errHr = S_OK;
        if (!renderHardwareSceneToTarget(readbackTargetBitmap.get(), curW, curH, errHr)) {
            if (shouldDiscardDeviceResourcesForHr(errHr)) {
                discardHardwareResources();
            }
            return false;
        }

        const D2D1_POINT_2U dstPt{0, 0};
        const D2D1_RECT_U srcU{0, 0, static_cast<UINT32>(curW), static_cast<UINT32>(curH)};
        if (FAILED(cpuReadStagingBitmap->CopyFromBitmap(&dstPt, readbackTargetBitmap.get(), &srcU))) {
            releaseReadbackBitmaps();
            return false;
        }
        D2D1_MAPPED_RECT mapped{};
        if (FAILED(cpuReadStagingBitmap->Map(D2D1_MAP_OPTIONS_READ, &mapped)) || !mapped.bits) {
            releaseReadbackBitmaps();
            return false;
        }

        HDC memDc = backbuffer.ensure(targetDc, curW, curH);
        if (!memDc || !backbuffer.bits()) {
            cpuReadStagingBitmap->Unmap();
            return false;
        }
        const size_t rowBytes = static_cast<size_t>(curW) * 4u;
        const auto* srcBytes = static_cast<const uint8_t*>(mapped.bits);
        auto* dstBytes = static_cast<uint8_t*>(backbuffer.bits());
        const size_t dstStride = static_cast<size_t>(backbuffer.strideBytes());
        for (int y = 0; y < curH; ++y) {
            std::memcpy(dstBytes + static_cast<size_t>(y) * dstStride,
                srcBytes + static_cast<size_t>(y) * static_cast<size_t>(mapped.pitch), rowBytes);
        }
        cpuReadStagingBitmap->Unmap();

        if (ensureOpaqueAlpha) {
            backbuffer.makeOpaque(curW, curH);
        }
        if (BitBlt(targetDc, destX, destY, curW, curH, memDc, 0, 0, SRCCOPY) == FALSE) {
            return false;
        }
        backbufferValid = true;
        backbufferOpaque = ensureOpaqueAlpha;
        backbufferW = curW;
        backbufferH = curH;
        backbufferScrollY = scrollYPx;
        return true;
    }

    static bool isDeviceLostHr(HRESULT hr) {
        return hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET) ||
               hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_REMOVED) ||
               hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_RESET) ||
               hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_HUNG);
    }

    static bool shouldDiscardDeviceResourcesForHr(HRESULT hr) {
        return isDeviceLostHr(hr) ||
               hr == static_cast<HRESULT>(D2DERR_INVALID_TARGET) ||
               hr == static_cast<HRESULT>(D2DERR_WRONG_STATE) ||
               hr == static_cast<HRESULT>(D2DERR_DISPLAY_STATE_INVALID) ||
               hr == static_cast<HRESULT>(D2DERR_INTERNAL_ERROR) ||
               hr == static_cast<HRESULT>(D2DERR_TARGET_NOT_GDI_COMPATIBLE) ||
               hr == E_OUTOFMEMORY;
    }

    static bool fillSolidDirectGdi(HDC targetDc, int destX, int destY, int curW, int curH, COLORREF color) {
        if (!targetDc || curW <= 0 || curH <= 0) return false;
        const COLORREF prevBg = SetBkColor(targetDc, color);
        if (prevBg == CLR_INVALID) return false;
        const RECT r{destX, destY, destX + curW, destY + curH};
        const BOOL ok = ExtTextOutW(targetDc, 0, 0, ETO_OPAQUE, &r, nullptr, 0, nullptr);
        SetBkColor(targetDc, prevBg);
        return ok != FALSE;
    }

    void resetPaintRetry() {
        paintRetryCount = 0;
        if (hwnd && IsWindow(hwnd)) {
            KillTimer(hwnd, kPaintRetryTimerId);
        }
    }

    // Schedules exponential-backoff WM_PAINT retries (16/48/120 ms, up to kMaxPaintRetries) after a fallback fill.
    bool schedulePaintRetry() {
        if (!hwnd || !IsWindow(hwnd)) return false;
        if (paintRetryCount >= kMaxPaintRetries) return false;
        ++paintRetryCount;
        const UINT delayMs = (paintRetryCount == 1) ? 16u : ((paintRetryCount == 2) ? 48u : 120u);
        return SetTimer(hwnd, kPaintRetryTimerId, delayMs, nullptr) != 0;
    }

    // Double-buffered D2D -> DibBackbuffer -> BitBlt pipeline with 2-attempt device-lost recovery
    // and solid theme-colored GDI fallback so the window never presents uninitialized memory.
    void paintToDc(HDC targetDc, int curW, int curH, bool ensureOpaqueAlpha = false, bool forWindowPaint = false,
                   int destX = 0, int destY = 0) {
        if (!targetDc || curW <= 0 || curH <= 0) return;

        if (blocksDirty || reflowDirty || curW != layoutWidthPx || curH != viewHeightPx) {
            reflowForWidth(curW, curH);
        } else {
            ensureViewportVisualsReady();
        }

        auto commitThemeFallback = [&](HDC fallbackMemDc) {
            backbufferValid = false;
            backbufferOpaque = false;
            bool filledOk = false;
            if (ensureOpaqueAlpha) {
                if (fallbackMemDc) {
                    backbuffer.fillSolidOpaque(curW, curH, palette.cardBg);
                    filledOk = (BitBlt(targetDc, destX, destY, curW, curH, fallbackMemDc, 0, 0, SRCCOPY) != FALSE);
                }
                if (!filledOk) {
                    filledOk = px::fillSolidOpaque(targetDc, RECT{destX, destY, destX + curW, destY + curH}, palette.cardBg);
                }
            } else {
                filledOk = fillSolidDirectGdi(targetDc, destX, destY, curW, curH, palette.cardBg);
            }
            if (forWindowPaint) {
                lastPaintFallback = true;
                if (filledOk) {
                    lastPaintCommitted = true;
                    lastPaintedW = curW;
                    lastPaintedH = curH;
                    ++committedPaintSeq;
                } else {
                    lastPaintCommitted = false;
                }
                schedulePaintRetry();
            }
        };

        HDC memDc = backbuffer.ensure(targetDc, curW, curH);
        if (!memDc) {
            commitThemeFallback(nullptr);
            return;
        }

        if (loadingPlaceholder || visuals.empty()) {
            if (ensureOpaqueAlpha) {
                backbuffer.fillSolidOpaque(curW, curH, palette.cardBg);
            } else {
                px::fillSolid(memDc, RECT{0, 0, curW, curH}, palette.cardBg);
            }
            if (BitBlt(targetDc, destX, destY, curW, curH, memDc, 0, 0, SRCCOPY) != FALSE) {
                backbufferValid = true;
                backbufferOpaque = ensureOpaqueAlpha;
                backbufferW = curW;
                backbufferH = curH;
                backbufferScrollY = scrollYPx;
                if (forWindowPaint) {
                    resetPaintRetry();
                    lastPaintCommitted = true;
                    lastPaintFallback = false;
                    lastPaintedW = curW;
                    lastPaintedH = curH;
                    ++committedPaintSeq;
                }
            } else {
                commitThemeFallback(nullptr);
            }
            return;
        }

        const RECT bindRect{0, 0, curW, curH};
        const float s = currentDpi() / 96.0f;

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!ensureDeviceResources()) {
                discardDeviceResources();
                commitThemeFallback(memDc);
                return;
            }

            const HRESULT bindHr = dcTarget->BindDC(memDc, &bindRect);
            if (FAILED(bindHr)) {
                const bool canImmediateRetry = (attempt == 0) && shouldDiscardDeviceResourcesForHr(bindHr);
                if (shouldDiscardDeviceResourcesForHr(bindHr)) {
                    discardDeviceResources();
                }
                if (canImmediateRetry) {
                    continue;
                }
                commitThemeFallback(memDc);
                return;
            }

            dcTarget->BeginDraw();
            dcTarget->SetTransform(identityMatrix());
            dcTarget->Clear(toD2dColor(palette.cardBg));

            D2D1_MATRIX_3X2_F scrollMat = identityMatrix();
            scrollMat._32 = -std::round(scrollYPx);
            dcTarget->SetTransform(scrollMat);

            const float visTop = scrollYPx - 40.0f * s;
            const float visBot = scrollYPx + static_cast<float>(curH) + 40.0f * s;

            drawVisualsToTarget(dcTarget.get(), brush.get(), s, visTop, visBot, false);

            const HRESULT endHr = dcTarget->EndDraw();
            if (FAILED(endHr)) {
                backbufferValid = false;
                backbufferOpaque = false;
                const bool lost = isDeviceLostHr(endHr);
                if (shouldDiscardDeviceResourcesForHr(endHr)) {
                    discardDeviceResources();
                }
                if (lost && attempt == 0) {
                    continue;
                }
                commitThemeFallback(memDc);
                return;
            }

            if (ensureOpaqueAlpha) backbuffer.makeOpaque(curW, curH);
            if (BitBlt(targetDc, destX, destY, curW, curH, memDc, 0, 0, SRCCOPY) != FALSE) {
                backbufferValid = true;
                backbufferOpaque = ensureOpaqueAlpha;
                backbufferW = curW;
                backbufferH = curH;
                backbufferScrollY = scrollYPx;
                if (forWindowPaint) {
                    resetPaintRetry();
                    lastPaintCommitted = true;
                    lastPaintFallback = false;
                    lastPaintedW = curW;
                    lastPaintedH = curH;
                    ++committedPaintSeq;
                }
            } else {
                commitThemeFallback(nullptr);
            }
            return;
        }

        commitThemeFallback(memDc);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:WIN32_WNDPROC_AND_INPUT] Win32 message loop, input handling, content apply, wndProc
    // ----------------------------------------------------------------------------

    LRESULT handleMessage(HWND wnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_SIZE: {
            RECT rc{};
            GetClientRect(wnd, &rc);
            const int curW = static_cast<int>(rc.right - rc.left);
            const int curH = static_cast<int>(rc.bottom - rc.top);
            if (curW != lastPaintedW || curH != lastPaintedH) {
                lastPaintCommitted = false;
            }
            if (curW != backbufferW || curH != backbufferH) {
                backbufferValid = false;
                backbufferOpaque = false;
            }
            resetPaintRetry();
            syncLayoutAndScrollBar();
            InvalidateRect(wnd, nullptr, FALSE);
            return 0;
        }

        case WM_DISPLAYCHANGE:
            cachedFrameIntervalMs = 0;
            cachedRefreshHz = 0.0;
            hardwareBackendDisabled = false;
            hwConsecutiveFailures = 0;
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC paintDc = BeginPaint(wnd, &ps);
            RECT rc{};
            GetClientRect(wnd, &rc);
            const int curW = static_cast<int>(rc.right - rc.left);
            const int curH = static_cast<int>(rc.bottom - rc.top);
            if (paintDc && curW > 0 && curH > 0 && !hardwareBackendDisabled) {
                if (renderHardwareAndPresent(curW, curH, true)) {
                    EndPaint(wnd, &ps);
                    return 0;
                }
            }
            // Perf: fast-path partial BitBlt of ps.rcPaint from valid DIB backbuffer when scroll, size,
            // and opaque-alpha state all match without re-running Direct2D.
            if (paintDc && curW > 0 && curH > 0 &&
                backbufferValid && !blocksDirty && !reflowDirty &&
                backbufferW == curW && backbufferH == curH &&
                std::abs(backbufferScrollY - scrollYPx) <= 0.5f &&
                (!requireOpaqueAlpha || backbufferOpaque)) {
                if (HDC memDc = backbuffer.dc()) {
                    const int bx = std::clamp(static_cast<int>(ps.rcPaint.left), 0, curW);
                    const int by = std::clamp(static_cast<int>(ps.rcPaint.top), 0, curH);
                    const int br = std::clamp(static_cast<int>(ps.rcPaint.right), bx, curW);
                    const int bb = std::clamp(static_cast<int>(ps.rcPaint.bottom), by, curH);
                    const int bw = br - bx;
                    const int bh = bb - by;
                    if ((bw <= 0 || bh <= 0) ||
                        BitBlt(paintDc, bx, by, bw, bh, memDc, bx, by, SRCCOPY) != FALSE) {
                        resetPaintRetry();
                        lastPaintCommitted = true;
                        lastPaintFallback = false;
                        lastPaintedW = curW;
                        lastPaintedH = curH;
                        ++committedPaintSeq;
                        EndPaint(wnd, &ps);
                        return 0;
                    }
                }
            }
            paintToDc(paintDc, curW, curH, requireOpaqueAlpha, true);
            EndPaint(wnd, &ps);
            return 0;
        }

        case WM_PRINTCLIENT: {
            RECT rc{};
            GetClientRect(wnd, &rc);
            const int curW = static_cast<int>(rc.right - rc.left);
            const int curH = static_cast<int>(rc.bottom - rc.top);
            HDC targetDc = reinterpret_cast<HDC>(wParam);
            if (!hardwareBackendDisabled && renderHardwareToMemoryDc(targetDc, 0, 0, curW, curH, true)) {
                return 0;
            }
            paintToDc(targetDc, curW, curH, true, false);
            return 0;
        }

        case WM_TIMER:
            if (wParam == kSmoothTimerId) {
                stepSmoothScroll();
            } else if (wParam == kCopyFeedbackTimerId) {
                KillTimer(wnd, kCopyFeedbackTimerId);
                copiedBlock = -1;
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
            } else if (wParam == kPaintRetryTimerId) {
                KillTimer(wnd, kPaintRetryTimerId);
                if (IsWindowVisible(wnd)) {
                    InvalidateRect(wnd, nullptr, FALSE);
                }
            } else if (wParam == kLayoutEvictTimerId) {
                KillTimer(wnd, kLayoutEvictTimerId);
                evictOffscreenLayouts();
            } else if (wParam == kBackfillTimerId) {
                KillTimer(wnd, kBackfillTimerId);
                stepBackfill(2.0);
            } else if (wParam == kSelectionScrollTimerId) {
                stepSelectionEdgeScrollAt(0, !static_cast<bool>(frameWakeCallback));
            }
            return 0;

        case WM_MOUSEWHEEL: {
            RECT wndRc{};
            GetWindowRect(wnd, &wndRc);
            const POINT screenPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!PtInRect(&wndRc, screenPt)) {
                return DefWindowProcW(wnd, msg, wParam, lParam);
            }
            const int rawDelta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (rawDelta != 0) {
                POINT clientPt = screenPt;
                ScreenToClient(wnd, &clientPt);
                const float docX = static_cast<float>(clientPt.x);
                const float docY = static_cast<float>(clientPt.y) + scrollYPx;
                // Route wheel to diagram zoom when cursor is inside an active diagram canvas, Ctrl is held,
                // or the document itself has no vertical scroll range.
                const int mmIdx = findMindmapAtDocPoint(docX, docY, true);
                if (mmIdx >= 0) {
                    auto& st = mindmapStates[static_cast<size_t>(mmIdx)];
                    const bool ctrlHeld = (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0;
                    const bool isActive = (activeMindmapBlock == static_cast<int>(st.blockIndex));
                    if (ctrlHeld || isActive || maxScrollPx() <= 1.0f) {
                        const float factor = std::pow(1.12f, static_cast<float>(rawDelta) / static_cast<float>(WHEEL_DELTA));
                        zoomMindmapAt(static_cast<size_t>(mmIdx), docX, docY, factor);
                        st.diagramTileStale = true;
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        if (frameWakeCallback) frameWakeCallback();
                        return 0;
                    }
                }
                const int fcIdx = findFlowchartAtDocPoint(docX, docY, true);
                if (fcIdx >= 0) {
                    auto& st = flowchartStates[static_cast<size_t>(fcIdx)];
                    const bool ctrlHeld = (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0;
                    const bool isActive = (activeMindmapBlock == static_cast<int>(st.blockIndex));
                    if (ctrlHeld || isActive || maxScrollPx() <= 1.0f) {
                        const float factor = std::pow(1.12f, static_cast<float>(rawDelta) / static_cast<float>(WHEEL_DELTA));
                        zoomFlowchartAt(static_cast<size_t>(fcIdx), docX, docY, factor);
                        st.diagramTileStale = true;
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        if (frameWakeCallback) frameWakeCallback();
                        return 0;
                    }
                }

                LARGE_INTEGER nowWheel{};
                QueryPerformanceCounter(&nowWheel);
                double sinceLastSec = 1.0;
                if (qpcFreq.QuadPart > 0 && lastWheelQpc > 0) {
                    sinceLastSec = static_cast<double>(nowWheel.QuadPart - lastWheelQpc) /
                                   static_cast<double>(qpcFreq.QuadPart);
                }
                lastWheelQpc = nowWheel.QuadPart;
                const bool touchpadLike = (std::abs(rawDelta) < WHEEL_DELTA) && (sinceLastSec < 0.08);
                const double deltaPx = -(static_cast<double>(rawDelta) / static_cast<double>(WHEEL_DELTA)) *
                                       static_cast<double>(wheelStepPx());
                smoothScrollBy(deltaPx, touchpadLike);
                if (maxScrollPx() > 0.5f && scrollMetricsCallback) {
                    scrollMetricsCallback(true);
                }
            }
            return 0;
        }

        case WM_VSCROLL: {
            const double lineStep = 36.0 * (currentDpi() / 96.0);
            const WORD code = LOWORD(wParam);
            switch (code) {
            case SB_LINEUP: smoothScrollBy(-lineStep, false); break;
            case SB_LINEDOWN: smoothScrollBy(lineStep, false); break;
            case SB_PAGEUP: smoothScrollBy(-static_cast<double>(viewHeightPx) * 0.85, false); break;
            case SB_PAGEDOWN: smoothScrollBy(static_cast<double>(viewHeightPx) * 0.85, false); break;
            case SB_TOP: notifyUserScrollInput(); smoothScrollTo(0.0, false, true); break;
            case SB_BOTTOM: notifyUserScrollInput(); smoothScrollTo(static_cast<double>(maxScrollPx()), false, true); break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION: {
                SCROLLINFO si{};
                si.cbSize = sizeof(si);
                si.fMask = SIF_TRACKPOS;
                if (GetScrollInfo(wnd, SB_VERT, &si)) {
                    notifyUserScrollInput();
                    cancelSmoothScroll();
                    setScrollYPx(static_cast<float>(si.nTrackPos), true);
                    if (frameWakeCallback) {
                        frameWakeCallback();
                    } else {
                        UpdateWindow(wnd);
                    }
                }
                break;
            }
            default: break;
            }
            return 0;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                if (panningMindmap) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return TRUE;
                }
                bool mmHand = false;
                bool mmCanvas = false;
                if (hoveredMindmapIdx >= 0 && hoveredMindmapIdx < static_cast<int>(mindmapStates.size())) {
                    const auto& st = mindmapStates[static_cast<size_t>(hoveredMindmapIdx)];
                    mmHand = (st.hoveredBtn >= 0 || st.hoveredToggleNodeId != 0 || st.hoveredNodeId != 0);
                    mmCanvas = !mmHand;
                } else if (hoveredFlowchartIdx >= 0 && hoveredFlowchartIdx < static_cast<int>(flowchartStates.size())) {
                    const auto& st = flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)];
                    mmHand = (st.hoveredBtn >= 0 || st.hoveredNodeIdx >= 0);
                    mmCanvas = !mmHand;
                }
                const bool hand = mmHand || !hoveredHref.empty() || hoveredCopyBlock >= 0 || hoveredCalloutToggleKey != 0;
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : (mmCanvas ? IDC_ARROW : IDC_IBEAM)));
                return TRUE;
            }
            return DefWindowProcW(wnd, msg, wParam, lParam);
        }

        case WM_LBUTTONDOWN: {
            SetFocus(wnd);
            const float xPx = static_cast<float>(GET_X_LPARAM(lParam));
            const float yPx = static_cast<float>(GET_Y_LPARAM(lParam)) + scrollYPx;

            for (const auto& btn : copyButtons) {
                if (ptInRectF(btn.rect, xPx, yPx)) {
                    if (btn.blockIndex < preparedBlocks.size()) {
                        const auto& pb = preparedBlocks[btn.blockIndex];
                        if (pb.textBoxIndex < textBoxes.size()) {
                            copyTextToClipboard(wnd, textBoxes[pb.textBoxIndex].displayText);
                        }
                    }
                    copiedBlock = static_cast<int>(btn.blockIndex);
                    SetTimer(wnd, kCopyFeedbackTimerId, 1500, nullptr);
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }
            }

            for (const auto& ct : calloutToggles) {
                if (ptInRectF(ct.chevronRect, xPx, yPx) || ptInRectF(ct.iconRect, xPx, yPx)) {
                    toggleCalloutFold(ct.foldKey, ct.collapsed);
                    return 0;
                }
            }

            const int mmIdx = findMindmapAtDocPoint(xPx, yPx, false);
            if (mmIdx >= 0) {
                auto& st = mindmapStates[static_cast<size_t>(mmIdx)];
                activeMindmapBlock = static_cast<int>(st.blockIndex);
                const int btn = hitTestMindmapToolbar(static_cast<size_t>(mmIdx), xPx, yPx);
                if (btn >= 0) {
                    const float s = currentDpi() / 96.0f;
                    if (btn == 0) {
                        st.layoutMode = (st.layoutMode == MindmapLayoutMode::RightTree)
                            ? MindmapLayoutMode::Bidirectional
                            : MindmapLayoutMode::RightTree;
                        st.layoutDirty = true;
                        st.userModifiedView = false;
                        if (st.blockIndex < preparedBlocks.size()) {
                            ensureMindmapLayout(preparedBlocks[st.blockIndex], st, s);
                        }
                        fitMindmapToCanvas(static_cast<size_t>(mmIdx), s);
                    } else if (btn == 1 || btn == 2) {
                        const float cx = (st.canvasRect.left + st.canvasRect.right) * 0.5f;
                        const float cy = (st.canvasRect.top + st.canvasRect.bottom) * 0.5f;
                        zoomMindmapAt(static_cast<size_t>(mmIdx), cx, cy, (btn == 2) ? 1.22f : (1.0f / 1.22f));
                    } else if (btn == 3) {
                        st.userModifiedView = false;
                        fitMindmapToCanvas(static_cast<size_t>(mmIdx), s);
                    }
                    st.diagramTileStale = true;
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }

                if (ptInRectF(st.canvasRect, xPx, yPx)) {
                    uint32_t toggleId = 0, nodeId = 0;
                    int srcLine = -1;
                    hitTestMindmapCanvas(static_cast<size_t>(mmIdx), xPx, yPx, toggleId, nodeId, srcLine);
                    if (toggleId != 0) {
                        toggleMindmapNodeCollapse(static_cast<size_t>(mmIdx), toggleId);
                        st.diagramTileStale = true;
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        return 0;
                    }
                    SetCapture(wnd);
                    panningMindmap = true;
                    panningIsFlowchart = false;
                    movedDuringPan = false;
                    panMindmapIdx = static_cast<size_t>(mmIdx);
                    panStartClientPt = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    panStartX = st.panX;
                    panStartY = st.panY;
                    pressedMindmapNodeId = nodeId;
                    pressedFlowNodeIdx = -1;
                    pressedMindmapSourceLine = srcLine;
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }

            const int fcIdx = findFlowchartAtDocPoint(xPx, yPx, false);
            if (fcIdx >= 0) {
                auto& st = flowchartStates[static_cast<size_t>(fcIdx)];
                activeMindmapBlock = static_cast<int>(st.blockIndex);
                const int btn = hitTestFlowchartToolbar(static_cast<size_t>(fcIdx), xPx, yPx);
                if (btn >= 0) {
                    const float s = currentDpi() / 96.0f;
                    if (btn == 1 || btn == 2) {
                        const float cx = (st.canvasRect.left + st.canvasRect.right) * 0.5f;
                        const float cy = (st.canvasRect.top + st.canvasRect.bottom) * 0.5f;
                        zoomFlowchartAt(static_cast<size_t>(fcIdx), cx, cy, (btn == 2) ? 1.22f : (1.0f / 1.22f));
                    } else if (btn == 3) {
                        st.userModifiedView = false;
                        fitFlowchartToCanvas(static_cast<size_t>(fcIdx), s);
                    }
                    st.diagramTileStale = true;
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }

                if (ptInRectF(st.canvasRect, xPx, yPx)) {
                    int nodeIdx = -1, srcLine = -1;
                    hitTestFlowchartCanvas(static_cast<size_t>(fcIdx), xPx, yPx, nodeIdx, srcLine);
                    SetCapture(wnd);
                    panningMindmap = true;
                    panningIsFlowchart = true;
                    movedDuringPan = false;
                    panMindmapIdx = static_cast<size_t>(fcIdx);
                    panStartClientPt = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    panStartX = st.panX;
                    panStartY = st.panY;
                    pressedMindmapNodeId = 0;
                    pressedFlowNodeIdx = nodeIdx;
                    pressedMindmapSourceLine = srcLine;
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    return 0;
                }
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }

            if (activeMindmapBlock >= 0) {
                activeMindmapBlock = -1;
            }

            SetCapture(wnd);
            selecting = true;
            movedDuringPress = false;
            pressClientPt = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            lastSelectClientPt = pressClientPt;
            selectionEdgeVelocityPxPerSec = 0.0f;
            selectionEdgeLastQpc = 0;
            selAnchor = hitTestDoc(xPx, yPx);
            selFocus = selAnchor;
            backbufferValid = false;
            InvalidateRect(wnd, nullptr, FALSE);
            if (frameWakeCallback) frameWakeCallback();
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            SetFocus(wnd);
            const float xPx = static_cast<float>(GET_X_LPARAM(lParam));
            const float yPx = static_cast<float>(GET_Y_LPARAM(lParam)) + scrollYPx;

            const int mmIdx = findMindmapAtDocPoint(xPx, yPx, true);
            if (mmIdx >= 0) {
                uint32_t toggleId = 0, nodeId = 0;
                int srcLine = -1;
                hitTestMindmapCanvas(static_cast<size_t>(mmIdx), xPx, yPx, toggleId, nodeId, srcLine);
                if (toggleId != 0) {
                    toggleMindmapNodeCollapse(static_cast<size_t>(mmIdx), toggleId);
                } else if (nodeId != 0) {
                    toggleMindmapNodeCollapse(static_cast<size_t>(mmIdx), nodeId);
                } else {
                    auto& st = mindmapStates[static_cast<size_t>(mmIdx)];
                    st.userModifiedView = false;
                    fitMindmapToCanvas(static_cast<size_t>(mmIdx), currentDpi() / 96.0f);
                }
                mindmapStates[static_cast<size_t>(mmIdx)].diagramTileStale = true;
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }
            const int fcIdx = findFlowchartAtDocPoint(xPx, yPx, true);
            if (fcIdx >= 0) {
                auto& st = flowchartStates[static_cast<size_t>(fcIdx)];
                st.userModifiedView = false;
                fitFlowchartToCanvas(static_cast<size_t>(fcIdx), currentDpi() / 96.0f);
                st.diagramTileStale = true;
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                return 0;
            }

            const TextPos hit = hitTestDoc(xPx, yPx);
            if (hit.box >= 0 && hit.box < static_cast<int>(textBoxes.size())) {
                const auto& tb = textBoxes[static_cast<size_t>(hit.box)];
                const auto& txt = tb.displayText;
                if (tb.isMathBlock) {
                    selAnchor = {hit.box, 0};
                    selFocus = {hit.box, static_cast<uint32_t>(txt.size())};
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                } else if (!txt.empty()) {
                    uint32_t s = std::min(hit.pos, static_cast<uint32_t>(txt.size() - 1));
                    uint32_t e = s + 1;
                    auto isWordChar = [](wchar_t ch) {
                        return ch == kInlineObjectChar || (ch > 0x20 && ch != L',' && ch != L'.' &&
                            ch != L'(' && ch != L')' && ch != L'/' && ch != L'\uFF0C' && ch != L'\u3002' &&
                            ch != L'\uFF1A' && ch != L'\uFF1B');
                    };
                    if (txt[s] != kInlineObjectChar && isWordChar(txt[s])) {
                        while (s > 0 && isWordChar(txt[s - 1]) && txt[s - 1] != kInlineObjectChar) --s;
                        while (e < txt.size() && isWordChar(txt[e]) && txt[e] != kInlineObjectChar) ++e;
                    }
                    selAnchor = {hit.box, s};
                    selFocus = {hit.box, e};
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (panningMindmap || selecting) {
                MSG nextMsg{};
                while (PeekMessageW(&nextMsg, wnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {
                    lParam = nextMsg.lParam;
                }
            }
            const int mx = GET_X_LPARAM(lParam);
            const int my = GET_Y_LPARAM(lParam);
            const float xPx = static_cast<float>(mx);
            const float yPx = static_cast<float>(my) + scrollYPx;

            if (panningMindmap) {
                const int dx = mx - panStartClientPt.x;
                const int dy = my - panStartClientPt.y;
                if (std::abs(dx) > 3 || std::abs(dy) > 3) {
                    movedDuringPan = true;
                }
                if (movedDuringPan) {
                    if (panningIsFlowchart && panMindmapIdx < flowchartStates.size()) {
                        auto& st = flowchartStates[panMindmapIdx];
                        st.panX = panStartX + static_cast<float>(dx);
                        st.panY = panStartY + static_cast<float>(dy);
                        st.userModifiedView = true;
                        st.diagramTileStale = true;
                    } else if (!panningIsFlowchart && panMindmapIdx < mindmapStates.size()) {
                        auto& st = mindmapStates[panMindmapIdx];
                        st.panX = panStartX + static_cast<float>(dx);
                        st.panY = panStartY + static_cast<float>(dy);
                        st.userModifiedView = true;
                        st.diagramTileStale = true;
                    }
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    if (frameWakeCallback) frameWakeCallback();
                }
                return 0;
            }

            if (selecting) {
                if (std::abs(mx - pressClientPt.x) > 3 || std::abs(my - pressClientPt.y) > 3) {
                    movedDuringPress = true;
                }
                lastSelectClientPt = POINT{mx, my};
                RECT rc{};
                GetClientRect(wnd, &rc);
                const float s = currentDpi() / 96.0f;
                const float prevVel = selectionEdgeVelocityPxPerSec;
                if (my < 0) {
                    const float over = static_cast<float>(-my);
                    selectionEdgeVelocityPxPerSec = -std::clamp(120.0f * s + over * 6.0f, 120.0f * s, 1400.0f * s);
                    cancelSmoothScroll();
                } else if (my > rc.bottom) {
                    const float over = static_cast<float>(my - rc.bottom);
                    selectionEdgeVelocityPxPerSec = std::clamp(120.0f * s + over * 6.0f, 120.0f * s, 1400.0f * s);
                    cancelSmoothScroll();
                } else {
                    selectionEdgeVelocityPxPerSec = 0.0f;
                    selectionEdgeLastQpc = 0;
                    if (!frameWakeCallback) KillTimer(wnd, kSelectionScrollTimerId);
                }
                if (std::abs(selectionEdgeVelocityPxPerSec) > 0.5f && std::abs(prevVel) <= 0.5f) {
                    LARGE_INTEGER nowQpc{};
                    QueryPerformanceCounter(&nowQpc);
                    selectionEdgeLastQpc = nowQpc.QuadPart;
                    if (!frameWakeCallback) {
                        SetTimer(wnd, kSelectionScrollTimerId, frameIntervalMs(), nullptr);
                    }
                }
                selFocus = hitTestDoc(xPx, yPx);
                backbufferValid = false;
                InvalidateRect(wnd, nullptr, FALSE);
                if (frameWakeCallback) frameWakeCallback();
                return 0;
            }

            bool mmHoverChanged = false;
            const int nextMmIdx = findMindmapAtDocPoint(xPx, yPx, false);
            if (nextMmIdx != hoveredMindmapIdx) {
                if (hoveredMindmapIdx >= 0 && hoveredMindmapIdx < static_cast<int>(mindmapStates.size())) {
                    auto& oldSt = mindmapStates[static_cast<size_t>(hoveredMindmapIdx)];
                    oldSt.hoveredBtn = -1;
                    oldSt.hoveredNodeId = 0;
                    oldSt.hoveredToggleNodeId = 0;
                }
                hoveredMindmapIdx = nextMmIdx;
                mmHoverChanged = true;
            }
            if (nextMmIdx >= 0) {
                if (hoveredFlowchartIdx >= 0 && hoveredFlowchartIdx < static_cast<int>(flowchartStates.size())) {
                    flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)].hoveredBtn = -1;
                    flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)].hoveredNodeIdx = -1;
                    hoveredFlowchartIdx = -1;
                    mmHoverChanged = true;
                }
                auto& st = mindmapStates[static_cast<size_t>(nextMmIdx)];
                const int nextBtn = hitTestMindmapToolbar(static_cast<size_t>(nextMmIdx), xPx, yPx);
                uint32_t nextToggle = 0, nextNode = 0;
                int unusedLine = -1;
                if (nextBtn < 0) {
                    hitTestMindmapCanvas(static_cast<size_t>(nextMmIdx), xPx, yPx, nextToggle, nextNode, unusedLine);
                }
                if (nextBtn != st.hoveredBtn || nextToggle != st.hoveredToggleNodeId || nextNode != st.hoveredNodeId) {
                    st.hoveredBtn = nextBtn;
                    st.hoveredToggleNodeId = nextToggle;
                    st.hoveredNodeId = nextNode;
                    mmHoverChanged = true;
                }
                if (!trackingMouseLeave) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
                    TrackMouseEvent(&tme);
                    trackingMouseLeave = true;
                }
                const bool hand = (nextBtn >= 0 || nextToggle != 0 || nextNode != 0);
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                if (mmHoverChanged) {
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    if (frameWakeCallback) frameWakeCallback();
                }
                return 0;
            }

            const int nextFcIdx = findFlowchartAtDocPoint(xPx, yPx, false);
            if (nextFcIdx != hoveredFlowchartIdx) {
                if (hoveredFlowchartIdx >= 0 && hoveredFlowchartIdx < static_cast<int>(flowchartStates.size())) {
                    auto& oldSt = flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)];
                    oldSt.hoveredBtn = -1;
                    oldSt.hoveredNodeIdx = -1;
                }
                hoveredFlowchartIdx = nextFcIdx;
                mmHoverChanged = true;
            }
            if (nextFcIdx >= 0) {
                auto& st = flowchartStates[static_cast<size_t>(nextFcIdx)];
                const int nextBtn = hitTestFlowchartToolbar(static_cast<size_t>(nextFcIdx), xPx, yPx);
                int nextNodeIdx = -1, unusedLine = -1;
                if (nextBtn < 0) {
                    hitTestFlowchartCanvas(static_cast<size_t>(nextFcIdx), xPx, yPx, nextNodeIdx, unusedLine);
                }
                if (nextBtn != st.hoveredBtn || nextNodeIdx != st.hoveredNodeIdx) {
                    st.hoveredBtn = nextBtn;
                    st.hoveredNodeIdx = nextNodeIdx;
                    mmHoverChanged = true;
                }
                if (!trackingMouseLeave) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
                    TrackMouseEvent(&tme);
                    trackingMouseLeave = true;
                }
                const bool hand = (nextBtn >= 0 || nextNodeIdx >= 0);
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                if (mmHoverChanged) {
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    if (frameWakeCallback) frameWakeCallback();
                }
                return 0;
            }

            const int nextCopy = hitTestCopyButton(xPx, yPx);
            const CalloutToggleHit* toggleHit = (nextCopy < 0) ? hitTestCalloutToggle(xPx, yPx) : nullptr;
            const uint64_t nextToggleKey = toggleHit ? toggleHit->foldKey : 0;
            std::wstring href;
            if (nextCopy < 0) {
                hitTestDoc(xPx, yPx, &href);
                if (!href.empty() && classifyPreviewLink(href).kind == PreviewLinkKind::Invalid) {
                    href.clear();
                }
            }

            if (!trackingMouseLeave) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
                TrackMouseEvent(&tme);
                trackingMouseLeave = true;
            }
            if (mmHoverChanged || nextCopy != hoveredCopyBlock || nextToggleKey != hoveredCalloutToggleKey || href != hoveredHref) {
                const bool copyChanged = (nextCopy != hoveredCopyBlock);
                const bool toggleChanged = (nextToggleKey != hoveredCalloutToggleKey);
                hoveredCopyBlock = nextCopy;
                hoveredCalloutToggleKey = nextToggleKey;
                hoveredHref = std::move(href);
                const bool hand = !hoveredHref.empty() || hoveredCopyBlock >= 0 || hoveredCalloutToggleKey != 0;
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_IBEAM));
                if (mmHoverChanged || copyChanged || toggleChanged) {
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                    if (frameWakeCallback) frameWakeCallback();
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (panningMindmap) {
                const bool wasClick = !movedDuringPan;
                const bool isFlow = panningIsFlowchart;
                const size_t mmIdx = panMindmapIdx;
                const uint32_t clickedNodeId = pressedMindmapNodeId;
                const int clickedFlowIdx = pressedFlowNodeIdx;
                const int clickedLine = pressedMindmapSourceLine;
                panningMindmap = false;
                panningIsFlowchart = false;
                movedDuringPan = false;
                pressedMindmapNodeId = 0;
                pressedFlowNodeIdx = -1;
                pressedMindmapSourceLine = -1;
                if (GetCapture() == wnd) ReleaseCapture();

                if (wasClick) {
                    if (isFlow && clickedFlowIdx >= 0 && mmIdx < flowchartStates.size()) {
                        flowchartStates[mmIdx].activeNodeIdx = clickedFlowIdx;
                        flowchartStates[mmIdx].diagramTileStale = true;
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        if (clickedLine >= 0 && sourceLineCallback) {
                            sourceLineCallback(clickedLine);
                        }
                    } else if (!isFlow && clickedNodeId != 0 && mmIdx < mindmapStates.size()) {
                        mindmapStates[mmIdx].activeNodeId = clickedNodeId;
                        mindmapStates[mmIdx].diagramTileStale = true;
                        backbufferValid = false;
                        InvalidateRect(wnd, nullptr, FALSE);
                        if (clickedLine >= 0 && sourceLineCallback) {
                            sourceLineCallback(clickedLine);
                        }
                    }
                }
                scheduleLayoutEviction();
                return 0;
            }

            const bool wasSelecting = selecting;
            const bool wasClick = wasSelecting && !movedDuringPress;
            selecting = false;
            selectionEdgeVelocityPxPerSec = 0.0f;
            selectionEdgeLastQpc = 0;
            KillTimer(wnd, kSelectionScrollTimerId);
            if (frameWakeCallback) frameWakeCallback();
            if (GetCapture() == wnd) ReleaseCapture();
            scheduleLayoutEviction();
            if (wasClick) {
                const float xPx = static_cast<float>(GET_X_LPARAM(lParam));
                const float yPx = static_cast<float>(GET_Y_LPARAM(lParam)) + scrollYPx;
                std::wstring href;
                hitTestDoc(xPx, yPx, &href);
                const ClassifiedPreviewLink link = classifyPreviewLink(href);
                switch (link.kind) {
                case PreviewLinkKind::ExternalUrl:
                    ShellExecuteW(wnd, L"open", link.target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    break;
                case PreviewLinkKind::HeadingAnchor:
                    scrollToHeadingAnchorImpl(link.target, true);
                    break;
                case PreviewLinkKind::RelativeMarkdown:
                    if (relativeLinkCallback) {
                        relativeLinkCallback(link.target, link.fragment);
                    }
                    break;
                case PreviewLinkKind::Invalid:
                default:
                    if (const auto* ct = hitTestCalloutToggle(xPx, yPx)) {
                        toggleCalloutFold(ct->foldKey, ct->collapsed);
                    }
                    break;
                }
            }
            return 0;
        }

        case WM_CAPTURECHANGED:
            selecting = false;
            selectionEdgeVelocityPxPerSec = 0.0f;
            selectionEdgeLastQpc = 0;
            KillTimer(wnd, kSelectionScrollTimerId);
            panningMindmap = false;
            if (frameWakeCallback) frameWakeCallback();
            return 0;

        case WM_MOUSELEAVE:
            trackingMouseLeave = false;
            {
                bool needRepaint = false;
                if (hoveredMindmapIdx >= 0 && hoveredMindmapIdx < static_cast<int>(mindmapStates.size())) {
                    auto& st = mindmapStates[static_cast<size_t>(hoveredMindmapIdx)];
                    st.hoveredBtn = -1;
                    st.hoveredNodeId = 0;
                    st.hoveredToggleNodeId = 0;
                    needRepaint = true;
                }
                hoveredMindmapIdx = -1;
                if (hoveredFlowchartIdx >= 0 && hoveredFlowchartIdx < static_cast<int>(flowchartStates.size())) {
                    auto& st = flowchartStates[static_cast<size_t>(hoveredFlowchartIdx)];
                    st.hoveredBtn = -1;
                    st.hoveredNodeIdx = -1;
                    needRepaint = true;
                }
                hoveredFlowchartIdx = -1;
                if (hoveredCopyBlock != -1) {
                    hoveredCopyBlock = -1;
                    needRepaint = true;
                }
                if (hoveredCalloutToggleKey != 0) {
                    hoveredCalloutToggleKey = 0;
                    needRepaint = true;
                }
                hoveredHref.clear();
                if (needRepaint) {
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
            }
            return 0;

        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrl && wParam == 'C') {
                copySelectionToClipboard();
                return 0;
            }
            if (ctrl && wParam == 'A') {
                int firstVis = -1;
                int lastVis = -1;
                for (int i = 0; i < static_cast<int>(textBoxes.size()); ++i) {
                    if (!textBoxes[static_cast<size_t>(i)].hidden) {
                        if (firstVis < 0) firstVis = i;
                        lastVis = i;
                    }
                }
                if (firstVis >= 0 && lastVis >= firstVis) {
                    selAnchor = {firstVis, 0};
                    selFocus = {
                        lastVis,
                        static_cast<uint32_t>(textBoxes[static_cast<size_t>(lastVis)].displayText.size()),
                    };
                    backbufferValid = false;
                    InvalidateRect(wnd, nullptr, FALSE);
                }
                return 0;
            }
            const double lineStep = 36.0 * (currentDpi() / 96.0);
            switch (wParam) {
            case VK_UP: smoothScrollBy(-lineStep, false); return 0;
            case VK_DOWN: smoothScrollBy(lineStep, false); return 0;
            case VK_PRIOR: smoothScrollBy(-static_cast<double>(viewHeightPx) * 0.85, false); return 0;
            case VK_NEXT: smoothScrollBy(static_cast<double>(viewHeightPx) * 0.85, false); return 0;
            case VK_HOME: notifyUserScrollInput(); smoothScrollTo(0.0, false, true); return 0;
            case VK_END: notifyUserScrollInput(); smoothScrollTo(static_cast<double>(maxScrollPx()), false, true); return 0;
            default: break;
            }
            return DefWindowProcW(wnd, msg, wParam, lParam);
        }

        case WM_DESTROY:
            cancelSmoothScroll();
            interactiveResize = false;
            backfillPending = false;
            backfillNextBlock = 0;
            KillTimer(wnd, kCopyFeedbackTimerId);
            KillTimer(wnd, kPaintRetryTimerId);
            KillTimer(wnd, kLayoutEvictTimerId);
            KillTimer(wnd, kBackfillTimerId);
            KillTimer(wnd, kSelectionScrollTimerId);
            discardDeviceResources();
            backbuffer.reset();
            return 0;

        case WM_NCDESTROY:
            SetWindowLongPtrW(wnd, GWLP_USERDATA, 0);
            hwnd = nullptr;
            return DefWindowProcW(wnd, msg, wParam, lParam);

        default:
            return DefWindowProcW(wnd, msg, wParam, lParam);
        }
    }

    void resetInteractionState() {
        selAnchor = {};
        selFocus = {};
        selecting = false;
        selectionEdgeVelocityPxPerSec = 0.0f;
        selectionEdgeLastQpc = 0;
        if (hwnd) KillTimer(hwnd, kSelectionScrollTimerId);
        movedDuringPress = false;
        panningMindmap = false;
        panningIsFlowchart = false;
        movedDuringPan = false;
        pressedMindmapNodeId = 0;
        pressedFlowNodeIdx = -1;
        pressedMindmapSourceLine = -1;
        hoveredCopyBlock = -1;
        copiedBlock = -1;
        hoveredCalloutToggleKey = 0;
        hoveredHref.clear();
        hoveredMindmapIdx = -1;
        hoveredFlowchartIdx = -1;
        if (hwnd && GetCapture() == hwnd) {
            ReleaseCapture();
        }
    }

    bool scrollToHeadingAnchorImpl(std::wstring_view anchor, bool animate) {
        if (anchor.empty()) return false;
        syncLayoutAndScrollBar();
        std::unordered_map<std::wstring, int> slugCounts;
        for (const auto& b : preparedBlocks) {
            if (b.kind != BlockKind::Heading || b.textBoxIndex >= textBoxes.size()) continue;
            const auto& tb = textBoxes[b.textBoxIndex];
            const std::wstring headingText = tb.extractRange(0, static_cast<uint32_t>(tb.displayText.size()));
            const std::wstring baseSlug = slugifyHeadingText(headingText);
            int dupIdx = 0;
            if (!baseSlug.empty()) {
                auto [it, inserted] = slugCounts.emplace(baseSlug, 0);
                if (!inserted) {
                    dupIdx = ++(it->second);
                }
            }
            if (headingMatchesAnchor(headingText, anchor, dupIdx)) {
                const float rawY = (!partialVisualsActive && tb.y > 0.0f) ? tb.y : b.cachedBlockTopY;
                const float marginPx = 16.0f * (static_cast<float>(currentDpi()) / 96.0f);
                const double targetY = std::clamp(
                    static_cast<double>(std::max(0.0f, rawY - marginPx)),
                    0.0,
                    static_cast<double>(maxScrollPx()));
                notifyUserScrollInput();
                if (animate) {
                    smoothScrollTo(targetY, false, true);
                } else {
                    cancelSmoothScroll();
                    setScrollYPx(static_cast<float>(targetY), true);
                }
                if (frameWakeCallback) frameWakeCallback();
                return true;
            }
        }
        return false;
    }

    // Applies new UTF-8 Markdown (with optional off-thread ParsedDocument), short-circuiting on identical
    // length + FNV-1a hash and releasing fallbackSourceUtf8 whenever sourceProvider holds matching live bytes.
    void applyMarkdownContent(std::string_view utf8, ParsedDocument* preParsed) {
        const bool hadPlaceholder = loadingPlaceholder;
        loadingPlaceholder = false;
        const uint64_t newHash = hashUtf8Source(utf8);
        const size_t newLen = utf8.size();
        if (!preParsed && !hadPlaceholder && hasParsedSource && sourceLen == newLen && sourceHash == newHash) {
            if (hwnd && (blocksDirty || reflowDirty)) {
                backbufferValid = false;
                resetPaintRetry();
                syncLayoutAndScrollBar();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return;
        }
        hasParsedSource = true;
        savedScrollRatio = -1.0;
        sourceHash = newHash;
        sourceLen = newLen;
        if (utf8.empty()) {
            std::string().swap(fallbackSourceUtf8);
            std::vector<BlockAst>().swap(parsed.blocks);
            parsed.totalSourceLines = 1;
            parsed.quoteCallouts.clear();
            parsed.quoteOuterListDepth.clear();
            totalSourceLines = 1;
            scrollAnchors.clear();
            astBlocksLoaded = false;
            std::vector<LaidOutTextBox>().swap(textBoxes);
            std::vector<PreparedBlock>().swap(preparedBlocks);
            std::vector<VisualItem>().swap(visuals);
            std::vector<CopyButtonHit>().swap(copyButtons);
            std::vector<CalloutToggleHit>().swap(calloutToggles);
            calloutFoldOverrides.clear();
            std::vector<MindmapRuntimeState>().swap(mindmapStates);
            std::vector<FlowchartRuntimeState>().swap(flowchartStates);
            std::vector<std::vector<uint32_t>>().swap(visualBins);
            std::vector<std::vector<uint32_t>>().swap(textBoxBins);
            invalidateAllTiles();
            scrollDir = 0;
        } else {
            bool backedByProvider = false;
            if (sourceProvider) {
                const std::string_view live = sourceProvider();
                if (live.size() == newLen && hashUtf8Source(live) == newHash) {
                    backedByProvider = true;
                }
            }
            if (backedByProvider) {
                std::string().swap(fallbackSourceUtf8);
            } else {
                fallbackSourceUtf8.assign(utf8.data(), utf8.size());
                if (fallbackSourceUtf8.capacity() > 65536u && utf8.size() * 4u < fallbackSourceUtf8.capacity()) {
                    fallbackSourceUtf8.shrink_to_fit();
                }
            }
            if (preParsed) {
                parsed = std::move(*preParsed);
            } else {
                parsed = parseMarkdownDoc(utf8, englishUi);
            }
            pruneCalloutFoldOverrides();
            astBlocksLoaded = true;
        }
        selAnchor = {};
        selFocus = {};
        hoveredHref.clear();
        hoveredCopyBlock = -1;
        copiedBlock = -1;
        hoveredCalloutToggleKey = 0;
        panningMindmap = false;
        panningIsFlowchart = false;
        hoveredMindmapIdx = -1;
        hoveredFlowchartIdx = -1;
        blocksDirty = true;
        reflowDirty = true;
        backbufferValid = false;
        resetPaintRetry();
        if (hwnd) {
            syncLayoutAndScrollBar();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    static LRESULT CALLBACK wndProc(HWND wnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(wnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
            SetWindowLongPtrW(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd = wnd;
        }
        return self ? self->handleMessage(wnd, msg, wParam, lParam) : DefWindowProcW(wnd, msg, wParam, lParam);
    }
};

// ----------------------------------------------------------------------------
// [SECTION:PUBLIC_PREVIEW_API] ParsedMarkdownDoc and MarkdownPreview public facade methods
// ----------------------------------------------------------------------------

struct ParsedMarkdownDoc::Data {
    ParsedDocument doc;
};

ParsedMarkdownDoc::ParsedMarkdownDoc() = default;
ParsedMarkdownDoc::~ParsedMarkdownDoc() = default;
ParsedMarkdownDoc::ParsedMarkdownDoc(ParsedMarkdownDoc&&) noexcept = default;
ParsedMarkdownDoc& ParsedMarkdownDoc::operator=(ParsedMarkdownDoc&&) noexcept = default;

void ParsedMarkdownDoc::reset() noexcept {
    data.reset();
}

ParsedMarkdownDoc parseMarkdownDocument(std::string_view utf8, bool englishUi) {
    ParsedMarkdownDoc out;
    out.data = std::make_unique<ParsedMarkdownDoc::Data>();
    out.data->doc = parseMarkdownDoc(utf8, englishUi);
    return out;
}

MarkdownPreview::MarkdownPreview() : impl_(std::make_unique<Impl>()) {}

MarkdownPreview::~MarkdownPreview() {
    if (impl_ && impl_->hwnd && IsWindow(impl_->hwnd)) {
        DestroyWindow(impl_->hwnd);
    }
}

bool MarkdownPreview::create(
    HWND parent,
    HINSTANCE instance,
    int controlId,
    const MaterialPalette& palette,
    int baseFontPt,
    const ResolvedFonts& fonts,
    bool englishUi,
    bool limitLineWidth) {
    impl_->instance = instance;
    impl_->palette = palette;
    impl_->baseFontPt = std::clamp(baseFontPt, 9, 22);
    impl_->fonts = fonts;
    impl_->englishUi = englishUi;
    impl_->limitLineWidth = limitLineWidth;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = Impl::wndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
        wc.lpszClassName = kPreviewClass;
        SetLastError(0);
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
        registered = true;
    }

    HWND wnd = CreateWindowExW(
        0,
        kPreviewClass,
        nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP,
        0, 0, 1, 1,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(controlId)),
        instance,
        impl_.get());
    if (!wnd) return false;

    impl_->hwnd = wnd;
    SetWindowTheme(wnd, palette.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    return true;
}

void MarkdownPreview::configureInitial(
    const ResolvedFonts& fonts,
    bool englishUi,
    bool limitLineWidth,
    std::string_view utf8) {
    if (!impl_) return;
    impl_->deferLayoutSync = true;
    impl_->fonts = fonts;
    impl_->englishUi = englishUi;
    impl_->limitLineWidth = limitLineWidth;
    impl_->hasParsedSource = true;
    impl_->savedScrollRatio = -1.0;
    impl_->sourceHash = hashUtf8Source(utf8);
    impl_->sourceLen = utf8.size();
    bool backedByProvider = false;
    if (impl_->sourceProvider) {
        const std::string_view live = impl_->sourceProvider();
        if (live.size() == utf8.size() && hashUtf8Source(live) == impl_->sourceHash) {
            backedByProvider = true;
        }
    }
    if (backedByProvider) {
        std::string().swap(impl_->fallbackSourceUtf8);
    } else {
        impl_->fallbackSourceUtf8.assign(utf8.data(), utf8.size());
    }
    impl_->parsed = parseMarkdownDoc(utf8, impl_->englishUi);
    impl_->calloutFoldOverrides.clear();
    impl_->astBlocksLoaded = !utf8.empty();
    impl_->selAnchor = {};
    impl_->selFocus = {};
    impl_->hoveredHref.clear();
    impl_->hoveredCopyBlock = -1;
    impl_->copiedBlock = -1;
    impl_->hoveredCalloutToggleKey = 0;
    impl_->panningMindmap = false;
    impl_->panningIsFlowchart = false;
    impl_->hoveredMindmapIdx = -1;
    impl_->hoveredFlowchartIdx = -1;
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    impl_->deferLayoutSync = false;
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

HWND MarkdownPreview::hwnd() const {
    return impl_ ? impl_->hwnd : nullptr;
}

void MarkdownPreview::setMarkdown(std::string_view utf8) {
    if (!impl_) return;
    impl_->applyMarkdownContent(utf8, nullptr);
}

void MarkdownPreview::setParsedMarkdown(std::string_view utf8, ParsedMarkdownDoc&& parsed) {
    if (!impl_) return;
    ParsedDocument* pre = parsed.data ? &parsed.data->doc : nullptr;
    impl_->applyMarkdownContent(utf8, pre);
    parsed.data.reset();
}

void MarkdownPreview::setSourceProvider(std::function<std::string_view()> provider) {
    if (!impl_) return;
    impl_->sourceProvider = std::move(provider);
    if (impl_->sourceProvider && !impl_->fallbackSourceUtf8.empty()) {
        const std::string_view live = impl_->sourceProvider();
        if (live.size() == impl_->sourceLen && hashUtf8Source(live) == impl_->sourceHash) {
            std::string().swap(impl_->fallbackSourceUtf8);
        }
    }
}

void MarkdownPreview::setLoadingPlaceholder(bool loading) {
    if (!impl_ || impl_->loadingPlaceholder == loading) return;
    impl_->loadingPlaceholder = loading;
    if (loading) {
        impl_->resetInteractionState();
        std::vector<LaidOutTextBox>().swap(impl_->textBoxes);
        std::vector<PreparedBlock>().swap(impl_->preparedBlocks);
        std::vector<VisualItem>().swap(impl_->visuals);
        std::vector<CopyButtonHit>().swap(impl_->copyButtons);
        std::vector<CalloutToggleHit>().swap(impl_->calloutToggles);
    }
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setTheme(const MaterialPalette& palette) {
    if (!impl_) return;
    impl_->palette = palette;
    impl_->resetInteractionState();
    impl_->syncSwapChainBackgroundColor();
    impl_->clearSharedEffects();
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        SetWindowTheme(impl_->hwnd, palette.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setRequireOpaqueAlpha(bool require) {
    if (!impl_ || impl_->requireOpaqueAlpha == require) return;
    impl_->requireOpaqueAlpha = require;
    if (require && !impl_->backbufferOpaque) {
        impl_->backbufferValid = false;
        impl_->lastPaintCommitted = false;
        if (impl_->hwnd && IsWindow(impl_->hwnd)) {
            InvalidateRect(impl_->hwnd, nullptr, FALSE);
        }
    }
}

void MarkdownPreview::setEnglishUi(bool english) {
    if (!impl_ || impl_->englishUi == english) return;
    impl_->englishUi = english;
    impl_->resetInteractionState();
    const std::string_view src = impl_->resolveSourceUtf8();
    impl_->parsed = parseMarkdownDoc(src, impl_->englishUi);
    impl_->astBlocksLoaded = !src.empty();
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setLimitLineWidth(bool limit) {
    if (!impl_ || impl_->limitLineWidth == limit) return;
    impl_->limitLineWidth = limit;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setFontSizePt(int pt) {
    if (!impl_) return;
    const int clamped = std::clamp(pt, 9, 22);
    if (impl_->baseFontPt == clamped) return;
    impl_->baseFontPt = clamped;
    impl_->resetInteractionState();
    impl_->textFormatPool.clear();
    impl_->clearSharedEffects();
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setFonts(const ResolvedFonts& fonts) {
    if (!impl_ || impl_->fonts == fonts) return;
    impl_->fonts = fonts;
    impl_->resetInteractionState();
    impl_->textFormatPool.clear();
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->resetPaintRetry();
    if (impl_->hwnd) {
        impl_->syncLayoutAndScrollBar();
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

void MarkdownPreview::setScrollCallback(std::function<void()> cb) {
    if (impl_) impl_->scrollCallback = std::move(cb);
}

void MarkdownPreview::setUserScrollInputCallback(std::function<void()> cb) {
    if (impl_) impl_->userScrollInputCallback = std::move(cb);
}

void MarkdownPreview::setOverscrollCallback(std::function<void(double deltaPx)> cb) {
    if (impl_) impl_->overscrollCallback = std::move(cb);
}

void MarkdownPreview::setScrollMetricsCallback(std::function<void(bool userActivity)> cb) {
    if (impl_) impl_->scrollMetricsCallback = std::move(cb);
}

void MarkdownPreview::setSourceLineCallback(std::function<void(int)> cb) {
    if (impl_) impl_->sourceLineCallback = std::move(cb);
}

void MarkdownPreview::setRelativeLinkCallback(std::function<void(std::wstring_view, std::wstring_view)> cb) {
    if (impl_) impl_->relativeLinkCallback = std::move(cb);
}

bool MarkdownPreview::scrollToHeadingAnchor(std::wstring_view anchor, bool animate) {
    return impl_ ? impl_->scrollToHeadingAnchorImpl(anchor, animate) : false;
}

double MarkdownPreview::scrollRatio() const {
    if (!impl_) return 0.0;
    const float maxS = impl_->maxScrollPx();
    if (maxS <= 0.5f) return 0.0;
    return std::clamp(static_cast<double>(impl_->scrollYPx / maxS), 0.0, 1.0);
}

float MarkdownPreview::scrollYPx() const {
    return impl_ ? impl_->scrollYPx : 0.0f;
}

float MarkdownPreview::maxScrollPx() const {
    return impl_ ? impl_->maxScrollPx() : 0.0f;
}

float MarkdownPreview::contentHeightPx() const {
    return impl_ ? impl_->contentHeightPx : 0.0f;
}

float MarkdownPreview::viewportHeightPx() const {
    return impl_ ? static_cast<float>(impl_->viewHeightPx) : 1.0f;
}

void MarkdownPreview::setScrollRatio(double ratio, bool animate) {
    if (!impl_) return;
    impl_->savedScrollRatio = -1.0;
    impl_->syncLayoutAndScrollBar();
    const float maxS = impl_->maxScrollPx();
    const double target = std::clamp(ratio, 0.0, 1.0) * static_cast<double>(maxS);
    if (!animate && !impl_->smoothActive && std::abs(target - static_cast<double>(impl_->scrollYPx)) <= 0.5) {
        return;
    }
    if (animate) {
        impl_->smoothScrollTo(target, false, false);
        return;
    }
    impl_->cancelSmoothScroll();
    impl_->suppressScrollCb = true;
    impl_->setScrollYPx(static_cast<float>(target), false);
    impl_->suppressScrollCb = false;
}

float MarkdownPreview::scrollYForSourceLine(double docLine, double edMaxTopDocLine) const {
    if (!impl_) return 0.0f;
    impl_->syncLayoutAndScrollBar();
    const double pvMax = static_cast<double>(impl_->maxScrollPx());
    const double y = previewYForSourceLine(impl_->scrollAnchors, docLine, edMaxTopDocLine, pvMax);
    return static_cast<float>(std::clamp(y, 0.0, pvMax));
}

double MarkdownPreview::sourceLineForScrollY(float yPx, double edMaxTopDocLine) const {
    if (!impl_) return 0.0;
    impl_->syncLayoutAndScrollBar();
    const double pvMax = static_cast<double>(impl_->maxScrollPx());
    return sourceLineForPreviewY(impl_->scrollAnchors, static_cast<double>(yPx), edMaxTopDocLine, pvMax);
}

void MarkdownPreview::setScrollYPx(float yPx, bool animate) {
    if (!impl_) return;
    impl_->savedScrollRatio = -1.0;
    impl_->syncLayoutAndScrollBar();
    const float maxS = impl_->maxScrollPx();
    const float target = std::clamp(yPx, 0.0f, maxS);
    if (!animate && !impl_->smoothActive && std::abs(target - impl_->scrollYPx) <= 0.5f) {
        return;
    }
    if (animate) {
        impl_->smoothScrollTo(static_cast<double>(target), false, false);
        return;
    }
    impl_->cancelSmoothScroll();
    impl_->suppressScrollCb = true;
    impl_->setScrollYPx(target, false);
    impl_->suppressScrollCb = false;
}

double MarkdownPreview::remainingSmoothScrollDeltaPx() const {
    if (!impl_ || !impl_->smoothActive) return 0.0;
    return impl_->smoothTargetY - impl_->smoothCurrentY;
}

void MarkdownPreview::continueSmoothScrollAt(float yPx, double remainingDeltaPx) {
    if (!impl_) return;
    impl_->savedScrollRatio = -1.0;
    impl_->syncLayoutAndScrollBar();
    const float maxS = impl_->maxScrollPx();
    const float clampedY = std::clamp(yPx, 0.0f, maxS);
    const bool wasFast = impl_->smoothFast;
    const bool keepSmooth = std::isfinite(remainingDeltaPx) && std::abs(remainingDeltaPx) > 1.0 &&
                            impl_->hwnd && IsWindowVisible(impl_->hwnd);
    impl_->cancelSmoothScroll();
    impl_->suppressScrollCb = true;
    impl_->setScrollYPx(clampedY, false);
    impl_->suppressScrollCb = false;
    if (keepSmooth) {
        const double nextTarget = std::clamp(
            static_cast<double>(clampedY) + remainingDeltaPx, 0.0, static_cast<double>(maxS));
        if (std::abs(nextTarget - static_cast<double>(clampedY)) > 1.0) {
            impl_->smoothScrollTo(nextTarget, wasFast, true);
        }
    }
}

void MarkdownPreview::cancelSmoothScroll() {
    if (!impl_) return;
    const bool wasActive = impl_->smoothActive;
    impl_->cancelSmoothScroll();
    if (wasActive && impl_->frameWakeCallback) {
        impl_->frameWakeCallback();
    }
}

void MarkdownPreview::resetScroll() {
    if (!impl_) return;
    impl_->savedScrollRatio = -1.0;
    impl_->cancelSmoothScroll();
    impl_->suppressScrollCb = true;
    impl_->setScrollYPx(0.0f, false);
    impl_->suppressScrollCb = false;
}

void MarkdownPreview::onDpiChanged() {
    if (!impl_ || !impl_->hwnd) return;
    impl_->resetInteractionState();
    impl_->cachedFrameIntervalMs = 0;
    impl_->cachedRefreshHz = 0.0;
    impl_->textFormatPool.clear();
    impl_->roundRectGeomPool.clear();
    impl_->clearSharedEffects();
    impl_->blocksDirty = true;
    impl_->reflowDirty = true;
    impl_->backbufferValid = false;
    impl_->lastPaintCommitted = false;
    impl_->resetPaintRetry();
    impl_->syncLayoutAndScrollBar();
    InvalidateRect(impl_->hwnd, nullptr, FALSE);
}

// Saves scroll ratio before clearing layout/AST caches so the next reflow restores reading position.
void MarkdownPreview::releaseTransientBuffers(bool releaseDeviceTarget, bool releaseDocCaches) {
    if (!impl_) return;
    impl_->backbuffer.reset();
    impl_->backbufferValid = false;
    impl_->backbufferOpaque = false;
    impl_->backbufferW = 0;
    impl_->backbufferH = 0;
    impl_->backbufferScrollY = -1.0f;
    impl_->lastPaintedW = 0;
    impl_->lastPaintedH = 0;
    impl_->lastPaintCommitted = false;
    impl_->releaseReadbackBitmaps();
    if (releaseDeviceTarget) {
        impl_->discardDeviceResources();
    }
    if (releaseDocCaches) {
        impl_->interactiveResize = false;
        impl_->backfillPending = false;
        impl_->backfillNextBlock = 0;
        impl_->partialVisualsActive = false;
        impl_->resizeAnchor = {};
        if (impl_->hwnd && IsWindow(impl_->hwnd)) {
            KillTimer(impl_->hwnd, Impl::kBackfillTimerId);
        }
        impl_->resetInteractionState();
        if (impl_->savedScrollRatio < 0.0 && !impl_->blocksDirty && !impl_->reflowDirty && impl_->maxScrollPx() > 0.5f) {
            impl_->savedScrollRatio = std::clamp(
                static_cast<double>(impl_->scrollYPx / impl_->maxScrollPx()), 0.0, 1.0);
        }
        impl_->cancelSmoothScroll();
        if (impl_->hwnd && IsWindow(impl_->hwnd)) {
            KillTimer(impl_->hwnd, Impl::kLayoutEvictTimerId);
        }
        for (auto& st : impl_->mindmapStates) {
            std::vector<ComPtr<ID2D1PathGeometry>>().swap(st.edgeGeoms);
            std::vector<ComPtr<ID2D1PathGeometry>>().swap(st.nodeGeoms);
            st.layout = {};
            st.layoutDirty = true;
            st.geomsDirty = true;
            st.diagramTileStale = false;
        }
        for (auto& st : impl_->flowchartStates) {
            std::vector<ComPtr<ID2D1PathGeometry>>().swap(st.subgraphGeoms);
            std::vector<ComPtr<ID2D1PathGeometry>>().swap(st.edgeGeoms);
            std::vector<ComPtr<ID2D1PathGeometry>>().swap(st.arrowEndGeoms);
            std::vector<ComPtr<ID2D1PathGeometry>>().swap(st.arrowStartGeoms);
            std::vector<ComPtr<ID2D1PathGeometry>>().swap(st.edgeLabelGeoms);
            std::vector<ComPtr<ID2D1PathGeometry>>().swap(st.nodeGeoms);
            st.layout = {};
            st.layoutDirty = true;
            st.geomsDirty = true;
            st.diagramTileStale = false;
        }
        std::vector<LaidOutTextBox>().swap(impl_->textBoxes);
        std::vector<PreparedBlock>().swap(impl_->preparedBlocks);
        std::vector<VisualItem>().swap(impl_->visuals);
        std::vector<CopyButtonHit>().swap(impl_->copyButtons);
        std::vector<CalloutToggleHit>().swap(impl_->calloutToggles);
        impl_->calloutFoldOverrides.clear();
        impl_->hoveredCalloutToggleKey = 0;
        std::vector<std::vector<uint32_t>>().swap(impl_->visualBins);
        std::vector<std::vector<uint32_t>>().swap(impl_->textBoxBins);
        std::vector<uint32_t>().swap(impl_->frameVisIndices);
        std::vector<DWRITE_HIT_TEST_METRICS>().swap(impl_->hitMetricsScratch);
        impl_->invalidateAllTiles();
        impl_->scrollDir = 0;
        std::vector<BlockAst>().swap(impl_->parsed.blocks);
        impl_->parsed.quoteCallouts.clear();
        impl_->parsed.quoteOuterListDepth.clear();
        impl_->astBlocksLoaded = false;
        impl_->builtBlocksStyleKey = 0;
        impl_->textFormatPool.clear();
        impl_->roundRectGeomPool.clear();
        impl_->clearSharedEffects();
        impl_->listNumFmt.reset();
        impl_->codeLangFmt.reset();
        impl_->copyBtnFmt.reset();
        impl_->mindmapBadgeFmt.reset();
        impl_->mindmapHintFmt.reset();
        impl_->blocksDirty = true;
        impl_->reflowDirty = true;
    }
}

bool MarkdownPreview::blitBackbuffer(HDC destDc, int destX, int destY, int srcX, int srcY, int w, int h) const {
    if (!impl_ || !impl_->hwnd || !destDc || w <= 0 || h <= 0) return false;
    if (!impl_->backbufferValid || impl_->blocksDirty || impl_->reflowDirty) return false;
    RECT rc{};
    GetClientRect(impl_->hwnd, &rc);
    const int curW = static_cast<int>(rc.right - rc.left);
    const int curH = static_cast<int>(rc.bottom - rc.top);
    if (curW <= 0 || curH <= 0 || impl_->backbufferW != curW || impl_->backbufferH != curH) return false;
    if (std::abs(impl_->backbufferScrollY - impl_->scrollYPx) > 0.5f) return false;
    HDC memDc = impl_->backbuffer.dc();
    if (!memDc) return false;
    if (srcX < 0) {
        destX -= srcX;
        w += srcX;
        srcX = 0;
    }
    if (srcY < 0) {
        destY -= srcY;
        h += srcY;
        srcY = 0;
    }
    w = std::min(w, curW - srcX);
    h = std::min(h, curH - srcY);
    if (w <= 0 || h <= 0) return false;
    GdiFlush();
    return BitBlt(destDc, destX, destY, w, h, memDc, srcX, srcY, SRCCOPY) != FALSE;
}

bool MarkdownPreview::renderToDc(HDC destDc, int destX, int destY, int width, int height, bool ensureOpaqueAlpha) {
    if (!impl_ || !destDc || width <= 0 || height <= 0) return false;
    if (impl_->backbufferValid && !impl_->blocksDirty && !impl_->reflowDirty &&
        impl_->backbufferW == width && impl_->backbufferH == height &&
        std::abs(impl_->backbufferScrollY - impl_->scrollYPx) <= 0.5f) {
        HDC memDc = impl_->backbuffer.dc();
        if (memDc) {
            if (ensureOpaqueAlpha && !impl_->backbufferOpaque) {
                impl_->backbuffer.makeOpaque(width, height);
                impl_->backbufferOpaque = true;
            }
            GdiFlush();
            if (BitBlt(destDc, destX, destY, width, height, memDc, 0, 0, SRCCOPY) != FALSE) {
                return true;
            }
        }
    }
    if (!impl_->hardwareBackendDisabled &&
        impl_->renderHardwareToMemoryDc(destDc, destX, destY, width, height, ensureOpaqueAlpha)) {
        return true;
    }
    impl_->paintToDc(destDc, width, height, ensureOpaqueAlpha, false, destX, destY);
    return true;
}

uint64_t MarkdownPreview::committedPaintSeq() const {
    return impl_ ? impl_->committedPaintSeq : 0;
}

bool MarkdownPreview::hasCommittedFrameForSize(int width, int height) const {
    if (!impl_ || !impl_->hwnd || width <= 0 || height <= 0) return false;
    return impl_->lastPaintCommitted &&
           impl_->lastPaintedW == width &&
           impl_->lastPaintedH == height;
}

void MarkdownPreview::setInteractiveResize(bool active) {
    if (!impl_) return;
    if (active) {
        if (impl_->interactiveResize) return;
        if (impl_->blocksDirty || impl_->reflowDirty) {
            impl_->syncLayoutAndScrollBar();
        }
        impl_->backfillPending = false;
        impl_->backfillNextBlock = 0;
        if (impl_->hwnd && IsWindow(impl_->hwnd)) {
            KillTimer(impl_->hwnd, Impl::kBackfillTimerId);
            KillTimer(impl_->hwnd, Impl::kLayoutEvictTimerId);
        }
        impl_->resizeAnchor = impl_->captureCurrentResizeAnchor();
        impl_->interactiveResize = true;
        return;
    }

    if (!impl_->interactiveResize) return;
    impl_->interactiveResize = false;
    impl_->releaseReadbackBitmaps();
    if (impl_->printMode || impl_->loadingPlaceholder || impl_->preparedBlocks.empty()) {
        impl_->partialVisualsActive = false;
        impl_->backfillPending = false;
        impl_->resizeAnchor = {};
        return;
    }

    bool anyStale = impl_->partialVisualsActive;
    if (!anyStale) {
        for (const auto& pb : impl_->preparedBlocks) {
            if (pb.reflowStale) {
                anyStale = true;
                break;
            }
        }
    }
    if (!anyStale) {
        impl_->resizeAnchor = {};
        impl_->invalidateAllTiles();
        if (impl_->hwnd && IsWindow(impl_->hwnd)) {
            InvalidateRect(impl_->hwnd, nullptr, FALSE);
        }
        return;
    }

    if (impl_->preparedBlocks.size() <= 40u) {
        const ResizeAnchor settleAnchor = impl_->captureCurrentResizeAnchor();
        impl_->resizeAnchor = settleAnchor;
        impl_->reflowForWidthImpl(impl_->layoutWidthPx, impl_->viewHeightPx, false, settleAnchor.valid);
        impl_->resizeAnchor = {};
        impl_->updateScrollBar(false);
        if (impl_->hwnd && IsWindow(impl_->hwnd)) {
            InvalidateRect(impl_->hwnd, nullptr, FALSE);
        }
        return;
    }

    impl_->backfillPending = true;
    impl_->backfillNextBlock = 0;
    impl_->backfillWidthPx = impl_->layoutWidthPx;
    impl_->backfillHeightPx = impl_->viewHeightPx;
    impl_->invalidateAllTiles();
    if (impl_->hwnd && IsWindow(impl_->hwnd)) {
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
    if (impl_->frameWakeCallback) {
        impl_->frameWakeCallback();
    } else if (impl_->hwnd && IsWindow(impl_->hwnd)) {
        SetTimer(impl_->hwnd, Impl::kBackfillTimerId, 1, nullptr);
    }
}

bool MarkdownPreview::isHardwareActive() const {
    return impl_ && !impl_->hardwareBackendDisabled && impl_->d2dCtx && impl_->swapChain;
}

void MarkdownPreview::setFrameWakeCallback(std::function<void()> cb) {
    if (!impl_) return;
    impl_->frameWakeCallback = std::move(cb);
    if (impl_->frameWakeCallback && impl_->hwnd && IsWindow(impl_->hwnd)) {
        KillTimer(impl_->hwnd, Impl::kSmoothTimerId);
        KillTimer(impl_->hwnd, Impl::kBackfillTimerId);
        KillTimer(impl_->hwnd, Impl::kSelectionScrollTimerId);
    }
}

bool MarkdownPreview::hasActiveFrameWork() const {
    return impl_ && (impl_->smoothActive || impl_->backfillPending ||
        (impl_->selecting && std::abs(impl_->selectionEdgeVelocityPxPerSec) > 0.5f));
}

bool MarkdownPreview::stepFrame(LONGLONG nowQpc) {
    if (!impl_) return false;
    const bool wasScrolling = impl_->smoothActive;
    if (impl_->smoothActive) {
        impl_->stepSmoothScrollAt(nowQpc, false);
    }
    if (impl_->selecting && std::abs(impl_->selectionEdgeVelocityPxPerSec) > 0.5f) {
        impl_->stepSelectionEdgeScrollAt(nowQpc, false);
    }
    // Yield incremental offscreen backfill while actively smooth-scrolling so wheel/trackpad
    // scroll frames receive 100% of the frame budget; backfill resumes automatically once idle.
    if (impl_->backfillPending && !impl_->interactiveResize && !wasScrolling && !impl_->smoothActive) {
        impl_->stepBackfill(2.0);
    }
    return hasActiveFrameWork();
}

void MarkdownPreview::presentIfDirty() {
    if (!impl_ || !impl_->hwnd || !IsWindow(impl_->hwnd) || !IsWindowVisible(impl_->hwnd)) return;
    if (GetUpdateRect(impl_->hwnd, nullptr, FALSE) != FALSE) {
        UpdateWindow(impl_->hwnd);
    }
}

bool MarkdownPreview::prepareForReveal() {
    if (!impl_ || !impl_->hwnd || !IsWindow(impl_->hwnd) || impl_->printMode || impl_->hardwareBackendDisabled) {
        return false;
    }
    RECT rc{};
    if (!GetClientRect(impl_->hwnd, &rc)) return false;
    const int curW = static_cast<int>(rc.right - rc.left);
    const int curH = static_cast<int>(rc.bottom - rc.top);
    if (curW <= 0 || curH <= 0) return false;
    if (!impl_->renderHardwareAndPresent(curW, curH, true)) {
        return false;
    }
    ValidateRect(impl_->hwnd, nullptr);
    return true;
}

double MarkdownPreview::consumeReflowMs() {
    if (!impl_) return 0.0;
    const double ms = impl_->accumulatedReflowMs;
    impl_->accumulatedReflowMs = 0.0;
    return ms;
}

// ----------------------------------------------------------------------------
// [SECTION:PDF_PRINT_INFRASTRUCTURE] Print package status sink, scoped DLL loader, atomic rename
// ----------------------------------------------------------------------------

namespace {

// CLSID_PrintDocumentPackageTargetFactory for Windows Document Target printing.
constexpr GUID kClsidPrintDocPkgFactory = {
    0x348ef17d, 0x6c81, 0x4982, {0x92, 0xb4, 0xee, 0x18, 0x8a, 0x43, 0x86, 0x7a}
};

struct PdfPageSlice {
    float startY = 0.0f;
    float endY = 0.0f;
};

// COM status callback signaling a Win32 event when the Windows print spooler finishes a PDF package.
class PrintPackageStatusSink final : public IPrintDocumentPackageStatusEvent {
public:
    PrintPackageStatusSink() : doneEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~PrintPackageStatusSink() {
        if (doneEvent_) CloseHandle(doneEvent_);
    }

    HANDLE eventHandle() const { return doneEvent_; }
    PrintDocumentPackageCompletion completion() const { return completion_.load(std::memory_order_acquire); }
    HRESULT packageError() const { return packageError_.load(std::memory_order_acquire); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDispatch) ||
            riid == __uuidof(IPrintDocumentPackageStatusEvent)) {
            *ppv = static_cast<IPrintDocumentPackageStatusEvent*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refs_;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* pctinfo) override {
        if (pctinfo) *pctinfo = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo** ppTInfo) override {
        if (ppTInfo) *ppTInfo = nullptr;
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE PackageStatusUpdated(PrintDocumentPackageStatus* packageStatus) override {
        if (packageStatus) {
            packageError_.store(packageStatus->PackageStatus, std::memory_order_release);
            completion_.store(packageStatus->Completion, std::memory_order_release);
            if (packageStatus->Completion == PrintDocumentPackageCompletion_Completed ||
                packageStatus->Completion == PrintDocumentPackageCompletion_Canceled ||
                packageStatus->Completion == PrintDocumentPackageCompletion_Failed) {
                if (doneEvent_) SetEvent(doneEvent_);
            }
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1};
    HANDLE doneEvent_ = nullptr;
    std::atomic<PrintDocumentPackageCompletion> completion_{PrintDocumentPackageCompletion_InProgress};
    std::atomic<HRESULT> packageError_{S_OK};
};

std::wstring formatWin32ErrorMsg(DWORD code, bool english) {
    if (code == 0) return english ? L"Unknown system error." : L"\u672A\u77E5\u7CFB\u7EDF\u9519\u8BEF\u3002";
    wchar_t* msgBuf = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD len = FormatMessageW(flags, nullptr, code, 0, reinterpret_cast<LPWSTR>(&msgBuf), 0, nullptr);
    std::wstring res;
    if (len > 0 && msgBuf) {
        res.assign(msgBuf, len);
        while (!res.empty() && (res.back() == L'\r' || res.back() == L'\n' || res.back() == L' ')) {
            res.pop_back();
        }
    }
    if (msgBuf) LocalFree(msgBuf);
    if (res.empty()) {
        res = (english ? L"Error code " : L"\u9519\u8BEF\u7801 ") + std::to_wstring(code);
    }
    return res;
}

struct ScopedModule {
    HMODULE h = nullptr;
    explicit ScopedModule(HMODULE mod = nullptr) : h(mod) {}
    ~ScopedModule() {
        if (h) FreeLibrary(h);
    }
    ScopedModule(const ScopedModule&) = delete;
    ScopedModule& operator=(const ScopedModule&) = delete;
};

using ShCreateMemStreamFn = IStream*(WINAPI*)(const BYTE*, UINT);
using ShCreateStreamOnFileExFn = HRESULT(WINAPI*)(LPCWSTR, DWORD, DWORD, BOOL, IStream*, IStream**);

bool writeAllToHandle(HANDLE file, const void* data, size_t size, DWORD& errOut) {
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t writtenTotal = 0;
    while (writtenTotal < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - writtenTotal, 4u * 1024u * 1024u));
        DWORD written = 0;
        if (!WriteFile(file, ptr + writtenTotal, chunk, &written, nullptr) || written == 0) {
            errOut = GetLastError();
            return false;
        }
        writtenTotal += written;
    }
    return true;
}

// Atomically replaces targetPath with tempPath, retrying transient sharing/lock errors up to 6 times.
bool replaceFileAtomically(const std::wstring& tempPath, const std::wstring& targetPath, bool english, std::wstring& errorOut) {
    DWORD lastErr = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (MoveFileExW(tempPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        lastErr = GetLastError();
        if (lastErr != ERROR_SHARING_VIOLATION && lastErr != ERROR_ACCESS_DENIED && lastErr != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(static_cast<DWORD>(15 * (attempt + 1)));
    }
    DeleteFileW(tempPath.c_str());
    errorOut = formatWin32ErrorMsg(lastErr, english);
    return false;
}

}

// ----------------------------------------------------------------------------
// [SECTION:PDF_PAGINATION_AND_VECTOR_EXPORT] Multi-pass PDF pagination and D2D PrintControl export
// ----------------------------------------------------------------------------

struct PdfExportHelper {
// Multi-pass (up to 4 iterations) A4 page-break solver: keeps atomic cards whole, splits tables at
// row boundaries, splits paragraphs/code at DWrite line metrics, and avoids orphaned headings/callouts.
static std::vector<PdfPageSlice> computePdfPages(MarkdownPreview::Impl& impl, float printableH, float scale) {
    std::vector<PdfPageSlice> pages;
    const float docH = std::max(1.0f, impl.contentHeightPx);
    const float minAdvance = 24.0f * scale;
    const float orphanMargin = 48.0f * scale;

    float curY = 0.0f;
    while (curY < docH - 0.5f) {
        if (curY + printableH >= docH - 0.5f) {
            pages.push_back({curY, docH});
            break;
        }

        float splitY = curY + printableH;
        for (int pass = 0; pass < 4; ++pass) {
            const float prevSplitY = splitY;
            for (const auto& v : impl.visuals) {
                if (v.kind == VisualItem::Kind::QuoteCard) continue;
                if (v.rect.bottom <= curY + 0.5f || v.rect.top >= splitY - 0.5f) continue;
                if (v.rect.bottom <= splitY + 0.5f) continue;

                const float itemH = v.rect.bottom - v.rect.top;
                switch (v.kind) {
                case VisualItem::Kind::HeadingRule:
                case VisualItem::Kind::HrLine:
                case VisualItem::Kind::ListBullet:
                case VisualItem::Kind::ListNumber:
                case VisualItem::Kind::TaskBox:
                case VisualItem::Kind::CalloutHeader: {
                    const float hdrTop = (v.calloutCardTopY > 0.0f)
                        ? std::min(v.rect.top, v.calloutCardTopY)
                        : v.rect.top;
                    if (hdrTop > curY + minAdvance && itemH <= printableH) {
                        splitY = std::min(splitY, hdrTop);
                    }
                    break;
                }
                case VisualItem::Kind::MathBlockCard:
                case VisualItem::Kind::MindmapCard:
                case VisualItem::Kind::FlowchartCard:
                    if (v.rect.top > curY + minAdvance && itemH <= printableH) {
                        splitY = std::min(splitY, v.rect.top);
                    }
                    break;

                case VisualItem::Kind::CodeBlockCard:
                    if (v.rect.top > curY + minAdvance && itemH <= printableH * 0.85f) {
                        splitY = std::min(splitY, v.rect.top);
                    } else if (v.rect.top > curY + minAdvance && splitY < v.headerBottomY + 24.0f * scale) {
                        splitY = std::min(splitY, v.rect.top);
                    }
                    break;

                case VisualItem::Kind::TableFrame:
                    if (v.rect.top > curY + minAdvance && itemH <= printableH * 0.85f) {
                        splitY = std::min(splitY, v.rect.top);
                    } else if (!v.rowYs.empty()) {
                        float bestRowY = -1.0f;
                        for (float ry : v.rowYs) {
                            if (ry <= splitY + 0.5f && ry > curY + minAdvance) {
                                bestRowY = ry;
                            }
                        }
                        if (bestRowY <= v.headerBottomY + 1.0f && v.rect.top > curY + minAdvance) {
                            splitY = std::min(splitY, v.rect.top);
                        } else if (bestRowY > curY + minAdvance) {
                            splitY = std::min(splitY, bestRowY);
                        }
                    }
                    break;

                case VisualItem::Kind::TextBoxRef: {
                    if (v.textBoxIndex >= impl.textBoxes.size()) break;
                    auto& tb = impl.textBoxes[v.textBoxIndex];
                    if (tb.isTableCell) break;
                    if (v.isCalloutTitle && itemH <= printableH) {
                        const float hdrTop = (v.calloutCardTopY > 0.0f)
                            ? std::min(v.rect.top, v.calloutCardTopY)
                            : v.rect.top;
                        if (hdrTop > curY + minAdvance) {
                            splitY = std::min(splitY, hdrTop);
                        }
                        break;
                    }
                    if (v.isHeading && v.rect.top > curY + minAdvance && itemH <= printableH) {
                        splitY = std::min(splitY, v.rect.top);
                        break;
                    }
                    if (!tb.layout && tb.canEvict) {
                        impl.ensureTextBoxLayout(tb);
                    }
                    if (!tb.layout) break;
                    UINT32 lineCount = 0;
                    tb.layout->GetLineMetrics(nullptr, 0, &lineCount);
                    if (lineCount == 0) break;
                    std::vector<DWRITE_LINE_METRICS> lines(lineCount);
                    if (FAILED(tb.layout->GetLineMetrics(lines.data(), lineCount, &lineCount)) || lineCount == 0) break;
                    float ly = tb.y;
                    float lastFitBottom = -1.0f;
                    for (UINT32 li = 0; li < lineCount; ++li) {
                        const float nextLy = ly + lines[li].height;
                        if (nextLy <= splitY + 0.5f) {
                            lastFitBottom = nextLy;
                        } else {
                            break;
                        }
                        ly = nextLy;
                    }
                    if (lastFitBottom < 0.0f) {
                        if (tb.y > curY + minAdvance) {
                            splitY = std::min(splitY, tb.y);
                        }
                    } else if (lastFitBottom > curY + minAdvance) {
                        splitY = std::min(splitY, lastFitBottom);
                    }
                    break;
                }

                default:
                    break;
                }
            }

            for (const auto& v : impl.visuals) {
                const bool isHeaderItem = (v.kind == VisualItem::Kind::TextBoxRef && v.isHeading) ||
                                          (v.kind == VisualItem::Kind::CalloutHeader && v.calloutHasBody);
                if (!isHeaderItem) continue;
                if (v.rect.top > curY + minAdvance && v.rect.bottom <= splitY + 0.5f &&
                    (splitY - v.rect.bottom) < orphanMargin) {
                    bool hasBodyBelow = false;
                    for (const auto& other : impl.visuals) {
                        if (&other == &v) continue;
                        if (other.kind == VisualItem::Kind::QuoteCard || other.kind == VisualItem::Kind::HeadingRule) continue;
                        if (other.rect.top >= v.rect.bottom - 1.0f && other.rect.bottom <= splitY + 0.5f) {
                            hasBodyBelow = true;
                            break;
                        }
                    }
                    if (!hasBodyBelow) {
                        const float hdrTop = (v.kind == VisualItem::Kind::CalloutHeader && v.calloutCardTopY > 0.0f)
                            ? std::min(v.rect.top, v.calloutCardTopY)
                            : v.rect.top;
                        splitY = std::min(splitY, hdrTop);
                    }
                }
            }

            if (std::abs(splitY - prevSplitY) < 0.5f) break;
        }

        if (splitY <= curY + 16.0f * scale) {
            splitY = std::min(docH, curY + printableH);
        }
        pages.push_back({curY, splitY});
        curY = splitY;
    }

    if (pages.empty()) {
        pages.push_back({0.0f, docH});
    }
    return pages;
}

template <typename Fn>
static Fn loadSystemProc(HMODULE mod, const char* name) {
    if (!mod) return nullptr;
    const FARPROC raw = GetProcAddress(mod, name);
    Fn fn = nullptr;
    if (raw) {
        std::memcpy(&fn, &raw, sizeof(fn));
    }
    return fn;
}

static bool hasMicrosoftPrintToPdfPrinter() {
    ScopedModule winspool{LoadLibraryExW(L"winspool.drv", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    using OpenPrinterWFn = BOOL(WINAPI*)(LPWSTR, LPHANDLE, LPPRINTER_DEFAULTSW);
    using ClosePrinterFn = BOOL(WINAPI*)(HANDLE);
    const auto openPrinter = loadSystemProc<OpenPrinterWFn>(winspool.h, "OpenPrinterW");
    const auto closePrinter = loadSystemProc<ClosePrinterFn>(winspool.h, "ClosePrinter");
    if (!openPrinter || !closePrinter) return false;

    HANDLE printer = nullptr;
    if (!openPrinter(const_cast<LPWSTR>(L"Microsoft Print to PDF"), &printer, nullptr) || !printer) {
        return false;
    }
    closePrinter(printer);
    return true;
}

static ComPtr<IStream> createA4PrintTicketStream(ShCreateMemStreamFn createMemStream) {
    static constexpr char kTicket[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<psf:PrintTicket xmlns:psf=\"http://schemas.microsoft.com/windows/2003/08/printing/printschemaframework\" "
        "xmlns:psk=\"http://schemas.microsoft.com/windows/2003/08/printing/printschemakeywords\" "
        "xmlns:xsd=\"http://www.w3.org/2001/XMLSchema\" "
        "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" version=\"1\">"
        "<psf:Feature name=\"psk:PageMediaSize\">"
        "<psf:Option name=\"psk:ISOA4\">"
        "<psf:ScoredProperty name=\"psk:MediaSizeWidth\"><psf:Value xsi:type=\"xsd:integer\">210000</psf:Value></psf:ScoredProperty>"
        "<psf:ScoredProperty name=\"psk:MediaSizeHeight\"><psf:Value xsi:type=\"xsd:integer\">297000</psf:Value></psf:ScoredProperty>"
        "</psf:Option>"
        "</psf:Feature>"
        "<psf:Feature name=\"psk:PageOrientation\">"
        "<psf:Option name=\"psk:Portrait\"/>"
        "</psf:Feature>"
        "</psf:PrintTicket>";
    ComPtr<IStream> st;
    if (createMemStream) {
        st.reset(createMemStream(reinterpret_cast<const BYTE*>(kTicket), static_cast<UINT>(sizeof(kTicket) - 1)));
    }
    return st;
}

static void drawPdfPageFooter(
    ID2D1RenderTarget* rt,
    ID2D1SolidColorBrush* br,
    IDWriteTextFormat* footerFmt,
    COLORREF mutedColor,
    float pageW,
    float footerTop,
    float footerBottom,
    size_t pageIndex,
    size_t pageCount) {
    if (!rt || !br || !footerFmt || pageCount == 0) return;
    const std::wstring label = std::to_wstring(pageIndex + 1) + L" / " + std::to_wstring(pageCount);
    const D2D1_RECT_F rc = makeRectF(0.0f, footerTop, pageW, footerBottom);
    br->SetColor(toD2dColor(mutedColor, 0.72f));
    rt->DrawText(label.c_str(), static_cast<UINT32>(label.size()), footerFmt, &rc, br);
}

// Primary vector PDF path: renders A4 pages to ID2D1CommandList via WARP D3D11 + ID2D1PrintControl
// targeting "Microsoft Print to PDF", then validates %PDF- header and %%EOF trailer before committing.
static bool exportPdfViaD2DPrintControl(
    std::string_view utf8,
    const PdfExportOptions& options,
    const MaterialPalette& printPalette,
    const std::wstring& tempPath,
    std::wstring& errorOut) {
    if (!hasMicrosoftPrintToPdfPrinter()) return false;

    constexpr float kPageW = 793.7008f;
    constexpr float kPageH = 1122.5197f;
    constexpr float kMarginX = 68.0f;
    constexpr float kMarginTop = 64.0f;
    constexpr float kMarginBottom = 68.0f;
    constexpr float kPrintableW = kPageW - kMarginX * 2.0f;
    constexpr float kPrintableH = kPageH - kMarginTop - kMarginBottom;

    ScopedModule d3d11Mod{LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    ScopedModule shlwapiMod{LoadLibraryExW(L"shlwapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    const auto createD3D11Device = loadSystemProc<PFN_D3D11_CREATE_DEVICE>(d3d11Mod.h, "D3D11CreateDevice");
    const auto createMemStream = loadSystemProc<ShCreateMemStreamFn>(shlwapiMod.h, "SHCreateMemStream");
    const auto createStreamOnFileEx = loadSystemProc<ShCreateStreamOnFileExFn>(shlwapiMod.h, "SHCreateStreamOnFileEx");
    if (!createD3D11Device) return false;

    bool ok = false;
    {
        ComPtr<ID3D11Device> d3dDevice;
        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
            D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_1,
        };
        HRESULT hr = createD3D11Device(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            d3dDevice.put(), nullptr, nullptr);
        if (FAILED(hr) || !d3dDevice) return false;

        ComPtr<IDXGIDevice> dxgiDevice;
        hr = d3dDevice->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDevice.put()));
        if (FAILED(hr) || !dxgiDevice) return false;

        ComPtr<ID2D1Factory1> d2dFactory1;
        hr = createD2D1FactoryDynamic(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            __uuidof(ID2D1Factory1),
            nullptr,
            reinterpret_cast<void**>(d2dFactory1.put()));
        if (FAILED(hr) || !d2dFactory1) return false;

        ComPtr<ID2D1Device> d2dDevice;
        hr = d2dFactory1->CreateDevice(dxgiDevice.get(), d2dDevice.put());
        if (FAILED(hr) || !d2dDevice) return false;

        ComPtr<ID2D1DeviceContext> d2dCtx;
        hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d2dCtx.put());
        if (FAILED(hr) || !d2dCtx) return false;

        ComPtr<ID2D1SolidColorBrush> pdfBrush;
        hr = d2dCtx->CreateSolidColorBrush(toD2dColor(printPalette.onSurface), pdfBrush.put());
        if (FAILED(hr) || !pdfBrush) return false;

        ComPtr<IWICImagingFactory> wicFactory;
        hr = CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            __uuidof(IWICImagingFactory), reinterpret_cast<void**>(wicFactory.put()));
        if (FAILED(hr) || !wicFactory) return false;

        MarkdownPreview::Impl layoutImpl;
        layoutImpl.d2dFactory.reset(d2dFactory1.get());
        d2dFactory1->AddRef();
        layoutImpl.palette = printPalette;
        layoutImpl.baseFontPt = std::clamp(options.baseFontPt, 9, 22);
        layoutImpl.fonts = options.fonts;
        layoutImpl.englishUi = options.englishUi;
        layoutImpl.dpiOverride = 96;
        layoutImpl.printMode = true;
        layoutImpl.sourceHash = hashUtf8Source(utf8);
        layoutImpl.sourceLen = utf8.size();
        layoutImpl.parsed = parseMarkdownDoc(utf8, layoutImpl.englishUi);
        layoutImpl.astBlocksLoaded = !utf8.empty();
        if (!layoutImpl.initFactories()) return false;
        layoutImpl.reflowForWidth(static_cast<int>(std::lround(kPrintableW)), static_cast<int>(std::lround(kPrintableH)));

        const auto pages = computePdfPages(layoutImpl, kPrintableH, 1.0f);
        auto footerFmt = layoutImpl.createTextFormat(
            layoutImpl.bodyEnFont(), 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, true, DWRITE_WORD_WRAPPING_EMERGENCY_BREAK,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        ComPtr<IStream> outputStream;
        bool usingFileStream = false;
        if (createStreamOnFileEx) {
            hr = createStreamOnFileEx(
                tempPath.c_str(),
                STGM_READWRITE | STGM_SHARE_EXCLUSIVE | STGM_FAILIFTHERE,
                FILE_ATTRIBUTE_NORMAL,
                TRUE,
                nullptr,
                outputStream.put());
            if (SUCCEEDED(hr) && outputStream) {
                usingFileStream = true;
            }
        }
        if (!outputStream) {
            hr = CreateStreamOnHGlobal(nullptr, TRUE, outputStream.put());
            if (FAILED(hr) || !outputStream) return false;
        }

        ComPtr<IPrintDocumentPackageTargetFactory> targetFactory;
        hr = CoCreateInstance(
            kClsidPrintDocPkgFactory, nullptr, CLSCTX_INPROC_SERVER,
            __uuidof(IPrintDocumentPackageTargetFactory), reinterpret_cast<void**>(targetFactory.put()));
        if (FAILED(hr) || !targetFactory) {
            outputStream.reset();
            if (usingFileStream) DeleteFileW(tempPath.c_str());
            return false;
        }

        auto jobTicket = createA4PrintTicketStream(createMemStream);
        const std::wstring jobTitle = options.documentTitle.empty() ? L"Edit Markdown" : options.documentTitle;
        ComPtr<IPrintDocumentPackageTarget> docTarget;
        hr = targetFactory->CreateDocumentPackageTargetForPrintJob(
            L"Microsoft Print to PDF",
            jobTitle.c_str(),
            outputStream.get(),
            jobTicket.get(),
            docTarget.put());
        if (FAILED(hr) || !docTarget) {
            outputStream.reset();
            if (usingFileStream) DeleteFileW(tempPath.c_str());
            return false;
        }

        ComPtr<PrintPackageStatusSink> statusSink;
        statusSink.reset(new PrintPackageStatusSink());
        if (!statusSink->eventHandle()) {
            docTarget->Cancel();
            docTarget.reset();
            outputStream.reset();
            if (usingFileStream) DeleteFileW(tempPath.c_str());
            return false;
        }

        ComPtr<IConnectionPoint> connPoint;
        DWORD connCookie = 0;
        bool advised = false;
        {
            ComPtr<IConnectionPointContainer> cpc;
            if (SUCCEEDED(docTarget->QueryInterface(__uuidof(IConnectionPointContainer), reinterpret_cast<void**>(cpc.put()))) && cpc) {
                if (SUCCEEDED(cpc->FindConnectionPoint(__uuidof(IPrintDocumentPackageStatusEvent), connPoint.put())) && connPoint) {
                    const HRESULT advHr = connPoint->Advise(
                        static_cast<IPrintDocumentPackageStatusEvent*>(statusSink.get()), &connCookie);
                    advised = SUCCEEDED(advHr) && connCookie != 0;
                }
            }
        }
        // Invariant: Never proceed without a valid status event subscription; reading outputStream
        // without awaiting spooler completion races with the Print Spooler background writer.
        if (!advised) {
            docTarget->Cancel();
            connPoint.reset();
            docTarget.reset();
            outputStream.reset();
            if (usingFileStream) DeleteFileW(tempPath.c_str());
            return false;
        }

        D2D1_PRINT_CONTROL_PROPERTIES printProps{};
        printProps.fontSubset = D2D1_PRINT_FONT_SUBSET_MODE_DEFAULT;
        printProps.rasterDPI = 150.0f;
        printProps.colorSpace = D2D1_COLOR_SPACE_SRGB;

        ComPtr<ID2D1PrintControl> printControl;
        hr = d2dDevice->CreatePrintControl(wicFactory.get(), docTarget.get(), &printProps, printControl.put());
        if (FAILED(hr) || !printControl) {
            docTarget->Cancel();
            if (connPoint && connCookie) connPoint->Unadvise(connCookie);
            docTarget.reset();
            outputStream.reset();
            if (usingFileStream) DeleteFileW(tempPath.c_str());
            return false;
        }

        bool allPagesOk = true;
        for (size_t pi = 0; pi < pages.size(); ++pi) {
            const auto& pg = pages[pi];
            ComPtr<ID2D1CommandList> cmdList;
            hr = d2dCtx->CreateCommandList(cmdList.put());
            if (FAILED(hr) || !cmdList) {
                allPagesOk = false;
                break;
            }

            d2dCtx->SetTarget(cmdList.get());
            d2dCtx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            d2dCtx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            d2dCtx->BeginDraw();
            d2dCtx->SetTransform(identityMatrix());

            pdfBrush->SetColor(D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 1.0f});
            const D2D1_RECT_F fullPage = makeRectF(0.0f, 0.0f, kPageW, kPageH);
            d2dCtx->FillRectangle(&fullPage, pdfBrush.get());

            const float sliceH = std::max(1.0f, std::min(kPrintableH, pg.endY - pg.startY));
            const D2D1_RECT_F clipRc = makeRectF(kMarginX, kMarginTop, kPageW - kMarginX, kMarginTop + sliceH);
            d2dCtx->PushAxisAlignedClip(&clipRc, D2D1_ANTIALIAS_MODE_ALIASED);

            D2D1_MATRIX_3X2_F pageMat = identityMatrix();
            pageMat._31 = kMarginX;
            pageMat._32 = kMarginTop - pg.startY;
            d2dCtx->SetTransform(pageMat);

            layoutImpl.drawVisualsToTarget(d2dCtx.get(), pdfBrush.get(), 1.0f,
                pg.startY - 24.0f, pg.endY + 24.0f, true);

            d2dCtx->SetTransform(identityMatrix());
            d2dCtx->PopAxisAlignedClip();

            drawPdfPageFooter(d2dCtx.get(), pdfBrush.get(), footerFmt.get(),
                printPalette.onSurfaceVariant, kPageW, kPageH - kMarginBottom + 16.0f, kPageH - 18.0f,
                pi, pages.size());

            hr = d2dCtx->EndDraw();
            d2dCtx->SetTarget(nullptr);
            if (FAILED(hr) || FAILED(cmdList->Close())) {
                allPagesOk = false;
                break;
            }

            auto pageTicket = createA4PrintTicketStream(createMemStream);
            hr = printControl->AddPage(cmdList.get(), D2D1_SIZE_F{kPageW, kPageH}, pageTicket.get());
            if (FAILED(hr)) {
                allPagesOk = false;
                break;
            }
        }

        HRESULT closeHr = E_FAIL;
        if (allPagesOk) {
            closeHr = printControl->Close();
            printControl.reset();
            if (SUCCEEDED(closeHr)) {
                HANDLE h = statusSink->eventHandle();
                DWORD waitIdx = 0;
                const HRESULT waitHr = CoWaitForMultipleHandles(0, 20000, 1, &h, &waitIdx);
                if (FAILED(waitHr) ||
                    statusSink->completion() != PrintDocumentPackageCompletion_Completed) {
                    docTarget->Cancel();
                    allPagesOk = false;
                }
            } else {
                docTarget->Cancel();
                allPagesOk = false;
            }
        } else {
            docTarget->Cancel();
            printControl.reset();
        }

        if (connPoint && connCookie) connPoint->Unadvise(connCookie);
        docTarget.reset();
        jobTicket.reset();

        if (usingFileStream) {
            if (allPagesOk && SUCCEEDED(closeHr)) {
                outputStream->Commit(STGC_DEFAULT);
            }
            outputStream.reset();
            if (allPagesOk && SUCCEEDED(closeHr)) {
                HANDLE verifyFile = CreateFileW(tempPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                bool validPdf = false;
                if (verifyFile != INVALID_HANDLE_VALUE) {
                    LARGE_INTEGER fsz{};
                    if (GetFileSizeEx(verifyFile, &fsz) && fsz.QuadPart >= 128) {
                        char head[5]{};
                        DWORD headRead = 0;
                        const bool headOk = ReadFile(verifyFile, head, 5, &headRead, nullptr) &&
                            headRead == 5 && std::memcmp(head, "%PDF-", 5) == 0;
                        if (headOk) {
                            const LONGLONG tailSize = std::min<LONGLONG>(128, fsz.QuadPart);
                            LARGE_INTEGER seekPos{};
                            seekPos.QuadPart = fsz.QuadPart - tailSize;
                            char tail[128]{};
                            DWORD tailRead = 0;
                            if (SetFilePointerEx(verifyFile, seekPos, nullptr, FILE_BEGIN) &&
                                ReadFile(verifyFile, tail, static_cast<DWORD>(tailSize), &tailRead, nullptr) &&
                                tailRead > 0 &&
                                std::string_view(tail, tailRead).find("%%EOF") != std::string_view::npos) {
                                validPdf = true;
                            }
                        }
                    }
                    CloseHandle(verifyFile);
                }
                if (validPdf) {
                    ok = true;
                } else {
                    DeleteFileW(tempPath.c_str());
                }
            } else {
                DeleteFileW(tempPath.c_str());
            }
        } else if (allPagesOk && SUCCEEDED(closeHr)) {
            STATSTG stat{};
            if (SUCCEEDED(outputStream->Stat(&stat, STATFLAG_NONAME)) &&
                stat.cbSize.QuadPart >= 128 && stat.cbSize.QuadPart <= 256ll * 1024 * 1024) {
                const uint64_t totalBytes = static_cast<uint64_t>(stat.cbSize.QuadPart);
                LARGE_INTEGER zero{};
                outputStream->Seek(zero, STREAM_SEEK_SET, nullptr);

                HANDLE file = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr,
                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE) {
                    char buf[65536];
                    char head[5]{};
                    size_t headFilled = 0;
                    char tail[128]{};
                    size_t tailLen = 0;
                    uint64_t totalRead = 0;
                    bool streamOk = true;
                    DWORD writeErr = ERROR_SUCCESS;

                    while (totalRead < totalBytes) {
                        const ULONG toRead = static_cast<ULONG>(std::min<uint64_t>(sizeof(buf), totalBytes - totalRead));
                        ULONG bytesRead = 0;
                        const HRESULT rhr = outputStream->Read(buf, toRead, &bytesRead);
                        if (FAILED(rhr) || bytesRead == 0) {
                            streamOk = false;
                            break;
                        }
                        if (headFilled < sizeof(head)) {
                            const size_t take = std::min<size_t>(sizeof(head) - headFilled, bytesRead);
                            std::memcpy(head + headFilled, buf, take);
                            headFilled += take;
                        }
                        if (bytesRead >= sizeof(tail)) {
                            std::memcpy(tail, buf + (bytesRead - sizeof(tail)), sizeof(tail));
                            tailLen = sizeof(tail);
                        } else {
                            const size_t keep = std::min(tailLen, sizeof(tail) - bytesRead);
                            if (keep > 0) {
                                std::memmove(tail, tail + (tailLen - keep), keep);
                            }
                            std::memcpy(tail + keep, buf, bytesRead);
                            tailLen = keep + bytesRead;
                        }
                        if (!writeAllToHandle(file, buf, bytesRead, writeErr)) {
                            streamOk = false;
                            errorOut = formatWin32ErrorMsg(writeErr, options.englishUi);
                            break;
                        }
                        totalRead += bytesRead;
                    }
                    if (streamOk && !FlushFileBuffers(file)) {
                        streamOk = false;
                        errorOut = formatWin32ErrorMsg(GetLastError(), options.englishUi);
                    }
                    CloseHandle(file);
                    const bool validPdf = streamOk &&
                        totalRead == totalBytes &&
                        headFilled == 5 && std::memcmp(head, "%PDF-", 5) == 0 &&
                        std::string_view(tail, tailLen).find("%%EOF") != std::string_view::npos;
                    if (!validPdf) {
                        DeleteFileW(tempPath.c_str());
                    } else {
                        ok = true;
                    }
                } else {
                    errorOut = formatWin32ErrorMsg(GetLastError(), options.englishUi);
                }
            }
        }
        // Win32: release print/D2D/D3D11 COM interfaces in strict reverse dependency order before stack unwind.
        printControl.reset();
        docTarget.reset();
        connPoint.reset();
        statusSink.reset();
        targetFactory.reset();
        outputStream.reset();
        footerFmt.reset();
        layoutImpl.discardDeviceResources();
        layoutImpl.d2dFactory.reset();
        wicFactory.reset();
        pdfBrush.reset();
        d2dCtx.reset();
        d2dDevice.reset();
        d2dFactory1.reset();
        dxgiDevice.reset();
        d3dDevice.reset();
    }
    return ok;
}

// ----------------------------------------------------------------------------
// [SECTION:PDF_RASTER_FALLBACK_AND_ENTRY] WIC JPEG encoder, 192-DPI PDF 1.4 writer, export entry
// ----------------------------------------------------------------------------

// Converts top-down 32bpp BGRA DIB pixels to 4-byte-aligned 24bpp BGR and encodes quality-0.92 JPEG via WIC.
static bool encodeBgraToJpeg(
    IWICImagingFactory* wic,
    const void* bgraBits,
    int width,
    int height,
    int strideBytes,
    std::vector<uint8_t>& outJpeg) {
    outJpeg.clear();
    if (!wic || !bgraBits || width <= 0 || height <= 0 || strideBytes < width * 4) return false;

    ComPtr<IStream> memStream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, memStream.put())) || !memStream) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, encoder.put())) || !encoder) return false;
    if (FAILED(encoder->Initialize(memStream.get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(encoder->CreateNewFrame(frame.put(), props.put())) || !frame) return false;
    if (props) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT val{};
        val.vt = VT_R4;
        val.fltVal = 0.92f;
        props->Write(1, &opt, &val);
    }
    if (FAILED(frame->Initialize(props.get()))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) return false;

    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&pf)) || !IsEqualGUID(pf, GUID_WICPixelFormat24bppBGR)) return false;

    const UINT bgrStride = static_cast<UINT>(((width * 3 + 3) / 4) * 4);
    std::vector<uint8_t> bgr(static_cast<size_t>(bgrStride) * static_cast<size_t>(height), 255u);
    const auto* srcBytes = static_cast<const uint8_t*>(bgraBits);
    for (int y = 0; y < height; ++y) {
        const uint8_t* sRow = srcBytes + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
        uint8_t* dRow = bgr.data() + static_cast<size_t>(y) * static_cast<size_t>(bgrStride);
        for (int x = 0; x < width; ++x) {
            dRow[x * 3 + 0] = sRow[x * 4 + 0];
            dRow[x * 3 + 1] = sRow[x * 4 + 1];
            dRow[x * 3 + 2] = sRow[x * 4 + 2];
        }
    }

    if (FAILED(frame->WritePixels(static_cast<UINT>(height), bgrStride, static_cast<UINT>(bgr.size()), bgr.data()))) {
        return false;
    }
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) return false;

    STATSTG stat{};
    if (FAILED(memStream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0 ||
        stat.cbSize.QuadPart > 128ll * 1024 * 1024) {
        return false;
    }
    const size_t totalBytes = static_cast<size_t>(stat.cbSize.QuadPart);
    outJpeg.resize(totalBytes);
    LARGE_INTEGER zero{};
    memStream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG bytesRead = 0;
    if (FAILED(memStream->Read(outJpeg.data(), static_cast<ULONG>(totalBytes), &bytesRead)) || bytesRead != totalBytes) {
        outJpeg.clear();
        return false;
    }
    return true;
}

// Fallback: zero-dependency 192-DPI A4 (1587x2245 px -> 595.28x841.89 pt) PDF 1.4 writer embedding
// one DCTDecode JPEG XObject per page; used when Microsoft Print to PDF is unavailable or fails.
static bool exportPdfViaWicJpegFallback(
    std::string_view utf8,
    const PdfExportOptions& options,
    const MaterialPalette& printPalette,
    const std::wstring& tempPath,
    std::wstring& errorOut) {
    constexpr int kDpi = 192;
    constexpr float kScale = kDpi / 96.0f;
    constexpr int kPageW = 1587;
    constexpr int kPageH = 2245;
    constexpr float kMarginX = 68.0f * kScale;
    constexpr float kMarginTop = 64.0f * kScale;
    constexpr float kMarginBottom = 68.0f * kScale;
    constexpr float kPrintableW = static_cast<float>(kPageW) - kMarginX * 2.0f;
    constexpr float kPrintableH = static_cast<float>(kPageH) - kMarginTop - kMarginBottom;

    ComPtr<IWICImagingFactory> wicFactory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            __uuidof(IWICImagingFactory), reinterpret_cast<void**>(wicFactory.put()))) || !wicFactory) {
        errorOut = options.englishUi ? L"Failed to initialize Windows Imaging Component."
                                     : L"\u65E0\u6CD5\u521D\u59CB\u5316 Windows \u56FE\u50CF\u7EC4\u4EF6\u3002";
        return false;
    }

    MarkdownPreview::Impl impl;
    impl.palette = printPalette;
    impl.baseFontPt = std::clamp(options.baseFontPt, 9, 22);
    impl.fonts = options.fonts;
    impl.englishUi = options.englishUi;
    impl.dpiOverride = kDpi;
    impl.printMode = true;
    impl.sourceHash = hashUtf8Source(utf8);
    impl.sourceLen = utf8.size();
    impl.parsed = parseMarkdownDoc(utf8, impl.englishUi);
    impl.astBlocksLoaded = !utf8.empty();
    if (!impl.ensureDeviceResources()) {
        errorOut = options.englishUi ? L"Failed to initialize Direct2D renderer."
                                     : L"\u65E0\u6CD5\u521D\u59CB\u5316 Direct2D \u6E32\u67D3\u5F15\u64CE\u3002";
        return false;
    }
    impl.reflowForWidth(static_cast<int>(std::lround(kPrintableW)), static_cast<int>(std::lround(kPrintableH)));

    const auto pages = computePdfPages(impl, kPrintableH, kScale);
    if (pages.empty()) return false;
    auto footerFmt = impl.createTextFormat(
        impl.bodyEnFont(), 10.5f * kScale, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER, true, DWRITE_WORD_WRAPPING_EMERGENCY_BREAK,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    HDC screenDc = GetDC(nullptr);
    HDC memDc = impl.backbuffer.ensure(screenDc, kPageW, kPageH);
    if (screenDc) ReleaseDC(nullptr, screenDc);
    if (!memDc) {
        errorOut = options.englishUi ? L"Failed to allocate PDF page buffer."
                                     : L"\u65E0\u6CD5\u5206\u914D PDF \u9875\u9762\u7F13\u51B2\u533A\u3002";
        return false;
    }

    HANDLE file = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        errorOut = formatWin32ErrorMsg(GetLastError(), options.englishUi);
        return false;
    }

    uint64_t fileOffset = 0;
    auto writeRaw = [&](const void* data, size_t len) -> bool {
        DWORD err = ERROR_SUCCESS;
        if (!writeAllToHandle(file, data, len, err)) {
            errorOut = formatWin32ErrorMsg(err, options.englishUi);
            return false;
        }
        fileOffset += len;
        return true;
    };
    auto writeStr = [&](std::string_view sv) -> bool {
        return sv.empty() || writeRaw(sv.data(), sv.size());
    };
    auto failAndClose = [&]() -> bool {
        CloseHandle(file);
        DeleteFileW(tempPath.c_str());
        return false;
    };

    const size_t n = pages.size();
    const size_t totalObjs = 2 + n * 3;
    std::vector<uint64_t> objOffsets(totalObjs + 1, 0);

    auto beginObj = [&](size_t id) -> bool {
        objOffsets[id] = fileOffset;
        const std::string hdr = std::to_string(id) + " 0 obj\n";
        return writeStr(hdr);
    };

    if (!writeStr("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n")) return failAndClose();
    if (!beginObj(1) || !writeStr("<< /Type /Catalog /Pages 2 0 R >>\nendobj\n")) return failAndClose();

    std::string pagesObj = "<< /Type /Pages /Count " + std::to_string(n) + " /Kids [";
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) pagesObj += ' ';
        pagesObj += std::to_string(5 + i * 3) + " 0 R";
    }
    pagesObj += "] >>\nendobj\n";
    if (!beginObj(2) || !writeStr(pagesObj)) return failAndClose();

    std::vector<uint8_t> jpg;
    const std::string content = "q\n595.28 0 0 841.89 0 0 cm\n/Im0 Do\nQ\n";
    const RECT bindRect{0, 0, kPageW, kPageH};

    for (size_t pi = 0; pi < n; ++pi) {
        const auto& pg = pages[pi];
        if (FAILED(impl.dcTarget->BindDC(memDc, &bindRect))) {
            errorOut = options.englishUi ? L"Failed to bind Direct2D render target."
                                         : L"\u65E0\u6CD5\u7ED1\u5B9A Direct2D \u6E32\u67D3\u76EE\u6807\u3002";
            return failAndClose();
        }

        impl.dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        impl.dcTarget->BeginDraw();
        impl.dcTarget->SetTransform(identityMatrix());
        impl.dcTarget->Clear(D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 1.0f});

        const float sliceH = std::max(1.0f, std::min(kPrintableH, pg.endY - pg.startY));
        const D2D1_RECT_F clipRc = makeRectF(kMarginX, kMarginTop, static_cast<float>(kPageW) - kMarginX, kMarginTop + sliceH);
        impl.dcTarget->PushAxisAlignedClip(&clipRc, D2D1_ANTIALIAS_MODE_ALIASED);

        D2D1_MATRIX_3X2_F pageMat = identityMatrix();
        pageMat._31 = kMarginX;
        pageMat._32 = kMarginTop - pg.startY;
        impl.dcTarget->SetTransform(pageMat);

        impl.drawVisualsToTarget(impl.dcTarget.get(), impl.brush.get(), kScale,
            pg.startY - 24.0f * kScale, pg.endY + 24.0f * kScale, true);

        impl.dcTarget->SetTransform(identityMatrix());
        impl.dcTarget->PopAxisAlignedClip();

        drawPdfPageFooter(impl.dcTarget.get(), impl.brush.get(), footerFmt.get(),
            printPalette.onSurfaceVariant, static_cast<float>(kPageW),
            static_cast<float>(kPageH) - kMarginBottom + 16.0f * kScale,
            static_cast<float>(kPageH) - 18.0f * kScale,
            pi, n);

        if (FAILED(impl.dcTarget->EndDraw())) {
            errorOut = options.englishUi ? L"Direct2D failed while rendering PDF page."
                                         : L"\u6E32\u67D3 PDF \u9875\u9762\u65F6\u53D1\u751F Direct2D \u9519\u8BEF\u3002";
            return failAndClose();
        }
        GdiFlush();

        if (!encodeBgraToJpeg(wicFactory.get(), impl.backbuffer.bits(), kPageW, kPageH, impl.backbuffer.strideBytes(), jpg)) {
            errorOut = options.englishUi ? L"Failed to encode PDF page image."
                                         : L"\u7F16\u7801 PDF \u9875\u9762\u56FE\u50CF\u5931\u8D25\u3002";
            return failAndClose();
        }

        const size_t imgId = 3 + pi * 3;
        const size_t contentId = 4 + pi * 3;
        const size_t pageId = 5 + pi * 3;

        const std::string imgDict =
            "<< /Type /XObject /Subtype /Image /Width " + std::to_string(kPageW) +
            " /Height " + std::to_string(kPageH) +
            " /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length " +
            std::to_string(jpg.size()) + " >>\nstream\n";
        if (!beginObj(imgId) || !writeStr(imgDict) ||
            !writeRaw(jpg.data(), jpg.size()) || !writeStr("\nendstream\nendobj\n")) {
            return failAndClose();
        }
        jpg.clear();

        const std::string contentObj =
            "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream\nendobj\n";
        if (!beginObj(contentId) || !writeStr(contentObj)) return failAndClose();

        const std::string pageObj =
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595.28 841.89] "
            "/Resources << /XObject << /Im0 " + std::to_string(imgId) + " 0 R >> >> "
            "/Contents " + std::to_string(contentId) + " 0 R >>\nendobj\n";
        if (!beginObj(pageId) || !writeStr(pageObj)) return failAndClose();
    }

    const uint64_t xrefPos = fileOffset;
    std::string trailer;
    trailer.reserve(64 + totalObjs * 22);
    trailer += "xref\n0 " + std::to_string(totalObjs + 1) + "\n";
    trailer += "0000000000 65535 f \n";
    for (size_t id = 1; id <= totalObjs; ++id) {
        char entry[32]{};
        std::snprintf(entry, sizeof(entry), "%010llu 00000 n \n", static_cast<unsigned long long>(objOffsets[id]));
        trailer += entry;
    }
    trailer += "trailer\n<< /Size " + std::to_string(totalObjs + 1) + " /Root 1 0 R >>\nstartxref\n" +
               std::to_string(xrefPos) + "\n%%EOF\n";
    if (!writeStr(trailer)) return failAndClose();

    if (!FlushFileBuffers(file)) {
        errorOut = formatWin32ErrorMsg(GetLastError(), options.englishUi);
        return failAndClose();
    }
    CloseHandle(file);
    return true;
}
};

// Exports UTF-8 Markdown to a light-mode white-background A4 PDF atomically via a .pdf.tmp sibling,
// then trims the process working set after large PDF buffers are freed.
bool exportMarkdownToPdf(std::string_view utf8, const PdfExportOptions& options, std::wstring& errorOut) {
    errorOut.clear();
    if (options.outputPath.empty()) {
        errorOut = options.englishUi ? L"Output path is empty." : L"\u8F93\u51FA\u8DEF\u5F84\u4E3A\u7A7A\u3002";
        return false;
    }

    struct ScopedComInit {
        bool needUninit = false;
        ScopedComInit() {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            needUninit = (hr == S_OK || hr == S_FALSE);
        }
        ~ScopedComInit() {
            if (needUninit) CoUninitialize();
        }
    } comGuard;

    MaterialPalette printPalette = buildMaterialPalette(options.accentSeed, false);
    printPalette.cardBg = RGB(255, 255, 255);
    printPalette.surfaceContainerLowest = RGB(255, 255, 255);

    GUID id{};
    if (FAILED(CoCreateGuid(&id))) {
        errorOut = options.englishUi ? L"Failed to generate temporary PDF filename."
                                     : L"\u65E0\u6CD5\u751F\u6210\u4E34\u65F6 PDF \u6587\u4EF6\u540D\u3002";
        return false;
    }
    wchar_t hexId[36]{};
    std::swprintf(hexId, std::size(hexId), L"%08x%04x%04x%02x%02x%02x%02x%02x%02x%02x%02x",
        static_cast<unsigned>(id.Data1),
        static_cast<unsigned>(id.Data2),
        static_cast<unsigned>(id.Data3),
        static_cast<unsigned>(id.Data4[0]),
        static_cast<unsigned>(id.Data4[1]),
        static_cast<unsigned>(id.Data4[2]),
        static_cast<unsigned>(id.Data4[3]),
        static_cast<unsigned>(id.Data4[4]),
        static_cast<unsigned>(id.Data4[5]),
        static_cast<unsigned>(id.Data4[6]),
        static_cast<unsigned>(id.Data4[7]));
    const std::wstring tempName = std::wstring(L".m-") + hexId + L".pdf.tmp";
    const size_t slash = options.outputPath.find_last_of(L"\\/");
    const std::wstring tempPath = (slash != std::wstring::npos)
        ? (options.outputPath.substr(0, slash + 1) + tempName)
        : tempName;

    bool exported = false;
    std::wstring primaryErr;
    if (PdfExportHelper::exportPdfViaD2DPrintControl(utf8, options, printPalette, tempPath, primaryErr)) {
        exported = replaceFileAtomically(tempPath, options.outputPath, options.englishUi, errorOut);
    } else if (!primaryErr.empty()) {
        DeleteFileW(tempPath.c_str());
        errorOut = std::move(primaryErr);
    } else {
        DeleteFileW(tempPath.c_str());
        if (PdfExportHelper::exportPdfViaWicJpegFallback(utf8, options, printPalette, tempPath, errorOut)) {
            exported = replaceFileAtomically(tempPath, options.outputPath, options.englishUi, errorOut);
        } else {
            DeleteFileW(tempPath.c_str());
            if (errorOut.empty()) {
                errorOut = options.englishUi ? L"Failed to export PDF document." : L"\u5BFC\u51FA PDF \u6587\u6863\u5931\u8D25\u3002";
            }
        }
    }

    HeapCompact(GetProcessHeap(), 0);
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    return exported;
}

}
