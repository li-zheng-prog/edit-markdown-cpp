// ============================================================================
// @file    src/pixel_draw.cpp
// @module  ui.pixel_draw
// @layer   UI
// @brief   GDI/GDI+ rendering backend implementing offscreen 32bpp buffers, squircles, vector icons, mixed-script text, and Material You controls.
// @deps    pixel_draw.h, apple_corners.h, fonts.h, theme.h, Win32 GDI/GDI+ (<gdiplus.h>), optional SSE2 (<emmintrin.h>)
// @exports GraphicsSession, DoubleBuffer, CachedBuffer, ScopedClip, font/DPI helpers, shape/icon/text/control primitives
// @index
//   [SECTION:INTERNAL_PATH_AND_PIXEL] GDI+ Path Builders, Active Context State, and Premultiplied Pixel Math
//   [SECTION:INTERNAL_SCRATCH_AND_FONTS] Alpha Text Scratch Surface, ScopedGraphics, and Mixed-Script Font Engine
//   [SECTION:SESSION_AND_DOUBLE_BUFFER] GDI+ Session Lifecycle and Transient DoubleBuffer
//   [SECTION:CACHED_BUFFER_LIFECYCLE] CachedBuffer Allocation, Context Stack, and Direct Buffer Ops
//   [SECTION:CACHED_BUFFER_COMPOSITING] CachedBuffer SSE2 Alpha Compositing, Presentation, and ScopedClip
//   [SECTION:FONTS_AND_DPI] Global UI Font Resolution and DPI Scaling Helpers
//   [SECTION:SHAPE_AND_SURFACE_PRIMITIVES] Solid, Squircle, Tab, Card, and Elevated Surface Primitives
//   [SECTION:VECTOR_ICONS] Procedural 24px Vector Icon Rasterizer
//   [SECTION:TEXT_RENDERING] Alpha-Aware Text Rasterization and Mixed-Script Measurement
//   [SECTION:MATERIAL_CONTROLS] Material You Buttons, FAB, Switch, Segmented Control, Swatch, and Snackbar
// @invariants
//   - Thread-local active CachedBuffer state (t_activeDc/t_activeGraphics/t_activeBuffer) is stack-managed by CachedBuffer::begin() and deactivateContext().
//   - Direct CPU writes to CachedBuffer::bits_ require GdiFlush(), no arbitrary HRGN clip (fastPixelDirect_), and t_activeClipDepth == 0.
//   - Alpha-aware surfaces store top-down 32bpp premultiplied BGRA; GDI text and solid fills are routed through alpha-preserving paths whenever t_activeAlphaAware is set.
// ============================================================================

#include "pixel_draw.h"
#include "fonts.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define MOYING_HAS_SSE2 1
#else
#define MOYING_HAS_SSE2 0
#endif
#include <string>
#include <unordered_map>

// Win32: <gdiplus.h> relies on unqualified min/max even when NOMINMAX is defined.
namespace Gdiplus {
using std::max;
using std::min;
}
#include <gdiplus.h>

namespace moying::px {

// ----------------------------------------------------------------------------
// [SECTION:INTERNAL_PATH_AND_PIXEL] GDI+ Path Builders, Active Context State, and Premultiplied Pixel Math
// ----------------------------------------------------------------------------

namespace {

Gdiplus::Color toGdip(COLORREF c, BYTE alpha = 255) {
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}

// Appends a uniform-radius Apple continuous squircle contour into a GDI+ GraphicsPath.
void buildRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r,
                        bool roundTL = true, bool roundTR = true, bool roundBR = true, bool roundBL = true) {
    if (w <= 0.0f || h <= 0.0f) return;
    Gdiplus::PointF cur{};
    apple::emitContinuousRoundRect(
        x, y, w, h, r,
        roundTL, roundTR, roundBR, roundBL,
        [&](apple::Point2F p) {
            path.StartFigure();
            cur = Gdiplus::PointF(p.x, p.y);
        },
        [&](apple::Point2F p) {
            const Gdiplus::PointF next(p.x, p.y);
            path.AddLine(cur, next);
            cur = next;
        },
        [&](apple::Point2F c1, apple::Point2F c2, apple::Point2F end) {
            const Gdiplus::PointF p1(c1.x, c1.y);
            const Gdiplus::PointF p2(c2.x, c2.y);
            const Gdiplus::PointF p3(end.x, end.y);
            path.AddBezier(cur, p1, p2, p3);
            cur = p3;
        },
        [&]() {
            path.CloseFigure();
        });
}

void buildRoundRectRadiiPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h,
                             float rTL, float rTR, float rBR, float rBL) {
    if (w <= 0.0f || h <= 0.0f) return;
    Gdiplus::PointF cur{};
    apple::emitContinuousRoundRectRadii(
        x, y, w, h, rTL, rTR, rBR, rBL,
        [&](apple::Point2F p) {
            path.StartFigure();
            cur = Gdiplus::PointF(p.x, p.y);
        },
        [&](apple::Point2F p) {
            const Gdiplus::PointF next(p.x, p.y);
            path.AddLine(cur, next);
            cur = next;
        },
        [&](apple::Point2F c1, apple::Point2F c2, apple::Point2F end) {
            const Gdiplus::PointF p1(c1.x, c1.y);
            const Gdiplus::PointF p2(c2.x, c2.y);
            const Gdiplus::PointF p3(end.x, end.y);
            path.AddBezier(cur, p1, p2, p3);
            cur = p3;
        },
        [&]() {
            path.CloseFigure();
        });
}

// Appends a closed corner wedge (curve + inner box overlap) used by drawCard's fast-cross decomposition.
template <typename MapFn>
void addCornerWedge(Gdiplus::GraphicsPath& path, const apple::CornerSpec& cs, float overlap, MapFn&& mapFn) {
    auto toPt = [&](apple::Point2F p) {
        const apple::Point2F m = mapFn(p);
        return Gdiplus::PointF(m.x, m.y);
    };
    path.StartFigure();
    Gdiplus::PointF cur = toPt(apple::Point2F{overlap, 0.0f});
    const Gdiplus::PointF entry = toPt(apple::Point2F{cs.reach, 0.0f});
    if (std::abs(entry.X - cur.X) > 1e-4f || std::abs(entry.Y - cur.Y) > 1e-4f) {
        path.AddLine(cur, entry);
        cur = entry;
    }
    if (cs.hasTransition) {
        const auto& s0 = cs.segs[0];
        const Gdiplus::PointF e0 = toPt(s0.end);
        path.AddBezier(cur, toPt(s0.c1), toPt(s0.c2), e0);
        cur = e0;
    }
    {
        const auto& s1 = cs.segs[1];
        const Gdiplus::PointF e1 = toPt(s1.end);
        path.AddBezier(cur, toPt(s1.c1), toPt(s1.c2), e1);
        cur = e1;
    }
    if (cs.hasTransition) {
        const auto& s2 = cs.segs[2];
        const Gdiplus::PointF e2 = toPt(s2.end);
        path.AddBezier(cur, toPt(s2.c1), toPt(s2.c2), e2);
        cur = e2;
    }
    const Gdiplus::PointF exitEdge = toPt(apple::Point2F{0.0f, overlap});
    if (std::abs(exitEdge.X - cur.X) > 1e-4f || std::abs(exitEdge.Y - cur.Y) > 1e-4f) {
        path.AddLine(cur, exitEdge);
        cur = exitEdge;
    }
    path.AddLine(cur, toPt(apple::Point2F{overlap, overlap}));
    path.CloseFigure();
}

void setupQuality(Gdiplus::Graphics& g) {
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    g.SetCompositingQuality(Gdiplus::CompositingQualityDefault);
}

// Invariant: Thread-local active CachedBuffer context lets stateless px::* draw functions reuse
// the bound Gdiplus::Graphics and detect alphaAware/direct-DIB eligibility without API plumbing.
// Nested ScopedClip increments t_activeClipDepth to inhibit unclipped direct pixel writes.
thread_local HDC t_activeDc = nullptr;
thread_local Gdiplus::Graphics* t_activeGraphics = nullptr;
thread_local bool t_activeAlphaAware = false;
thread_local CachedBuffer* t_activeBuffer = nullptr;
thread_local int t_activeClipDepth = 0;

// Perf: Exact integer (c * a + 128) / 255 rounding via ((t + (t >> 8)) >> 8) for 8-bit premultiplied BGRA pixels.
inline uint32_t scalePremulPixel(uint32_t px, uint32_t a) {
    uint32_t rb = (px & 0x00FF00FFu) * a + 0x00800080u;
    rb = ((rb + ((rb >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    uint32_t ag = ((px >> 8) & 0x00FF00FFu) * a + 0x00800080u;
    ag = ((ag + ((ag >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    return rb | (ag << 8);
}

inline uint32_t scaleOpaqueToPremulPixel(uint32_t px, uint32_t a) {
    uint32_t rb = (px & 0x00FF00FFu) * a + 0x00800080u;
    rb = ((rb + ((rb >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    uint32_t g = (((px >> 8) & 0xFFu) * a) + 128u;
    g = (g + (g >> 8)) >> 8;
    return rb | (g << 8) | (a << 24);
}

inline uint32_t blendPremulOverPixel(uint32_t s, uint32_t d, uint32_t invSa) {
    uint32_t dRb = (d & 0x00FF00FFu) * invSa + 0x00800080u;
    dRb = ((dRb + ((dRb >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    uint32_t dAg = ((d >> 8) & 0x00FF00FFu) * invSa + 0x00800080u;
    dAg = ((dAg + ((dAg >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    const uint32_t b = std::min(255u, (s & 0xFFu) + (dRb & 0xFFu));
    const uint32_t g = std::min(255u, ((s >> 8) & 0xFFu) + (dAg & 0xFFu));
    const uint32_t r = std::min(255u, ((s >> 16) & 0xFFu) + ((dRb >> 16) & 0xFFu));
    const uint32_t a = std::min(255u, ((s >> 24) & 0xFFu) + ((dAg >> 16) & 0xFFu));
    return b | (g << 8) | (r << 16) | (a << 24);
}

#if MOYING_HAS_SSE2
inline __m128i sse2MulDiv255(__m128i v16, __m128i a16) {
    const __m128i bias = _mm_set1_epi16(128);
    const __m128i t = _mm_add_epi16(_mm_mullo_epi16(v16, a16), bias);
    return _mm_srli_epi16(_mm_add_epi16(t, _mm_srli_epi16(t, 8)), 8);
}
#endif

// ----------------------------------------------------------------------------
// [SECTION:INTERNAL_SCRATCH_AND_FONTS] Alpha Text Scratch Surface, ScopedGraphics, and Mixed-Script Font Engine
// ----------------------------------------------------------------------------

// Thread-local reusable 32bpp top-down DIB for rasterizing GDI ClearType text onto a contrasting solid backdrop
// before extracting luminance-based premultiplied alpha coverage.
class TextAlphaScratch {
public:
    ~TextAlphaScratch() { reset(); }

    // Perf: Quantizes backing surface to 64x32 multiples and shrinks only when usage falls below 1/4 of a large allocation.
    bool ensure(HDC refDc, int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (dc_ && bmp_ && bits_ && w <= capW_ && h <= capH_ &&
            !(capW_ > 1024 && w * 4 < capW_) && !(capH_ > 256 && h * 4 < capH_)) {
            return true;
        }
        reset();
        dc_ = CreateCompatibleDC(refDc);
        if (!dc_) return false;
        const int allocW = ((w + 63) / 64) * 64;
        const int allocH = ((h + 31) / 32) * 32;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = allocW;
        bmi.bmiHeader.biHeight = -allocH;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        bmp_ = CreateDIBSection(dc_, &bmi, DIB_RGB_COLORS, &bits_, nullptr, 0);
        if (!bmp_ || !bits_) {
            reset();
            return false;
        }
        oldBmp_ = static_cast<HBITMAP>(SelectObject(dc_, bmp_));
        capW_ = allocW;
        capH_ = allocH;
        return true;
    }

    void reset() {
        if (dc_) {
            if (oldBmp_) {
                SelectObject(dc_, oldBmp_);
                oldBmp_ = nullptr;
            }
            DeleteDC(dc_);
            dc_ = nullptr;
        }
        if (bmp_) {
            DeleteObject(bmp_);
            bmp_ = nullptr;
        }
        bits_ = nullptr;
        capW_ = 0;
        capH_ = 0;
    }

    HDC dc() const { return dc_; }
    uint32_t* pixels() const { return static_cast<uint32_t*>(bits_); }
    int stride() const { return capW_; }

private:
    HDC dc_ = nullptr;
    HBITMAP bmp_ = nullptr;
    HBITMAP oldBmp_ = nullptr;
    void* bits_ = nullptr;
    int capW_ = 0;
    int capH_ = 0;
};

thread_local TextAlphaScratch t_textScratch;
thread_local TextAlphaScratch t_rotatedTextScratch;

// Borrows t_activeGraphics when dc matches the active CachedBuffer; otherwise creates a transient GDI+ Graphics.
class ScopedGraphics {
public:
    explicit ScopedGraphics(HDC dc) {
        if (dc && dc == t_activeDc && t_activeGraphics) {
            if (t_activeBuffer) {
                t_activeBuffer->flushGdiIfNeeded();
            }
            g_ = t_activeGraphics;
        } else {
            owned_ = new Gdiplus::Graphics(dc);
            setupQuality(*owned_);
            g_ = owned_;
        }
    }
    ~ScopedGraphics() {
        delete owned_;
    }
    ScopedGraphics(const ScopedGraphics&) = delete;
    ScopedGraphics& operator=(const ScopedGraphics&) = delete;

    Gdiplus::Graphics& get() { return *g_; }

private:
    Gdiplus::Graphics* g_ = nullptr;
    Gdiplus::Graphics* owned_ = nullptr;
};

wchar_t g_systemFontFace[LF_FACESIZE] = {};
wchar_t g_systemLocale[LOCALE_NAME_MAX_LENGTH] = {};
bool g_systemFontLoaded = false;
std::wstring g_globalUiZhFace;
std::wstring g_globalUiEnFace;

struct CompanionFontKey {
    LONG height = 0;
    LONG weight = 0;
    BYTE italic = 0;
    bool operator==(const CompanionFontKey& o) const {
        return height == o.height && weight == o.weight && italic == o.italic;
    }
};

struct CompanionFontKeyHash {
    size_t operator()(const CompanionFontKey& k) const {
        return (static_cast<size_t>(k.height) * 1315423911u) ^
               (static_cast<size_t>(k.weight) * 2654435761u) ^
               static_cast<size_t>(k.italic);
    }
};

std::unordered_map<CompanionFontKey, HFONT, CompanionFontKeyHash> g_companionCjkFonts;

void clearCompanionCjkFonts() {
    for (auto& kv : g_companionCjkFonts) {
        if (kv.second) DeleteObject(kv.second);
    }
    g_companionCjkFonts.clear();
}

bool uiFaceEquals(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

bool hasDistinctGlobalUiFonts() {
    const wchar_t* zh = uiZhFontFamily();
    const wchar_t* en = uiEnFontFamily();
    return zh && en && zh[0] != L'\0' && !uiFaceEquals(zh, en);
}

// Perf: Derives and caches a CJK companion HFONT matching baseFont's height/weight/italic metrics.
HFONT getCompanionCjkFont(HFONT baseFont) {
    if (!baseFont) return nullptr;
    LOGFONTW lf{};
    if (GetObjectW(baseFont, sizeof(lf), &lf) <= 0) return baseFont;
    const wchar_t* zh = uiZhFontFamily();
    if (!zh || zh[0] == L'\0' || uiFaceEquals(lf.lfFaceName, zh)) return baseFont;

    const CompanionFontKey key{lf.lfHeight, lf.lfWeight, lf.lfItalic};
    if (const auto it = g_companionCjkFonts.find(key); it != g_companionCjkFonts.end() && it->second) {
        return it->second;
    }
    wcsncpy_s(lf.lfFaceName, LF_FACESIZE, zh, _TRUNCATE);
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    HFONT derived = CreateFontIndirectW(&lf);
    if (!derived) return baseFont;
    g_companionCjkFonts.emplace(key, derived);
    return derived;
}

// Renders UTF-16 text via GDI, splitting mixed CJK/Latin single-line runs across companion fonts with aligned baselines.
void drawTextInternal(HDC dc, const RECT& r, std::wstring_view text, HFONT font, UINT format, bool useUiMixedFonts) {
    if (text.empty()) return;
    if (!useUiMixedFonts || !hasDistinctGlobalUiFonts()) {
        const HGDIOBJ old = SelectObject(dc, font);
        RECT copy = r;
        DrawTextW(dc, text.data(), static_cast<int>(text.size()), &copy, format);
        SelectObject(dc, old);
        return;
    }

    const auto runs = splitScriptFontRuns(text);
    if (runs.empty()) return;

    if (runs.size() == 1) {
        HFONT useFont = runs[0].isCjk ? getCompanionCjkFont(font) : font;
        const HGDIOBJ old = SelectObject(dc, useFont);
        RECT copy = r;
        DrawTextW(dc, text.data(), static_cast<int>(text.size()), &copy, format);
        SelectObject(dc, old);
        return;
    }

    // Fallback: Multi-line wrapped text delegates layout to DrawTextW with the CJK font rather than manual run wrapping.
    if ((format & DT_SINGLELINE) == 0) {
        HFONT useFont = getCompanionCjkFont(font);
        const HGDIOBJ old = SelectObject(dc, useFont);
        RECT copy = r;
        DrawTextW(dc, text.data(), static_cast<int>(text.size()), &copy, format);
        SelectObject(dc, old);
        return;
    }

    const int rw = static_cast<int>(r.right - r.left);
    const int rh = static_cast<int>(r.bottom - r.top);
    if (rw <= 0 || rh <= 0) return;

    HFONT cjkFont = getCompanionCjkFont(font);
    TEXTMETRICW tmEn{};
    TEXTMETRICW tmZh{};
    const HGDIOBJ old = SelectObject(dc, font);
    GetTextMetricsW(dc, &tmEn);
    SelectObject(dc, cjkFont);
    GetTextMetricsW(dc, &tmZh);

    auto measureSeg = [&](std::wstring_view seg, HFONT f) -> int {
        if (seg.empty()) return 0;
        SelectObject(dc, f);
        SIZE sz{};
        GetTextExtentPoint32W(dc, seg.data(), static_cast<int>(seg.size()), &sz);
        return sz.cx;
    };

    struct DrawPiece {
        std::wstring_view seg;
        HFONT f = nullptr;
        int ascent = 0;
        int width = 0;
    };

    std::vector<DrawPiece> pieces;
    pieces.reserve(runs.size() + 1);
    int totalW = 0;
    for (const auto& run : runs) {
        const std::wstring_view seg = text.substr(run.start, run.length);
        HFONT f = run.isCjk ? cjkFont : font;
        const int w = measureSeg(seg, f);
        pieces.push_back({seg, f, run.isCjk ? tmZh.tmAscent : tmEn.tmAscent, w});
        totalW += w;
    }

    if ((format & DT_END_ELLIPSIS) != 0 && totalW > rw) {
        static constexpr std::wstring_view kEllipsis = L"...";
        const int ellW = measureSeg(kEllipsis, font);
        const int budget = std::max(0, rw - ellW);
        std::vector<DrawPiece> clipped;
        int usedW = 0;
        for (const auto& p : pieces) {
            if (usedW + p.width <= budget) {
                clipped.push_back(p);
                usedW += p.width;
            } else {
                const int rem = budget - usedW;
                size_t bestLen = 0;
                int bestW = 0;
                size_t k = 0;
                // Invariant: Step across UTF-16 surrogate pairs atomically so truncation never splits a code point.
                while (k < p.seg.size()) {
                    const uint16_t w0 = static_cast<uint16_t>(p.seg[k]);
                    const size_t step = (w0 >= 0xD800u && w0 <= 0xDBFFu && k + 1 < p.seg.size()) ? 2 : 1;
                    const size_t nextLen = k + step;
                    const int nw = measureSeg(p.seg.substr(0, nextLen), p.f);
                    if (nw > rem) break;
                    bestLen = nextLen;
                    bestW = nw;
                    k = nextLen;
                }
                if (bestLen > 0) {
                    clipped.push_back({p.seg.substr(0, bestLen), p.f, p.ascent, bestW});
                    usedW += bestW;
                }
                break;
            }
        }
        clipped.push_back({kEllipsis, font, tmEn.tmAscent, ellW});
        usedW += ellW;
        pieces = std::move(clipped);
        totalW = usedW;
    }

    int x = r.left;
    if ((format & DT_CENTER) != 0) {
        x = r.left + (rw - totalW) / 2;
    } else if ((format & DT_RIGHT) != 0) {
        x = r.right - totalW;
    }

    const int refH = std::max(tmEn.tmHeight, tmZh.tmHeight);
    const int refAsc = std::max(tmEn.tmAscent, tmZh.tmAscent);
    int baselineY = r.top + refAsc;
    if ((format & DT_VCENTER) != 0) {
        baselineY = r.top + (rh - refH) / 2 + refAsc;
    } else if ((format & DT_BOTTOM) != 0) {
        baselineY = r.bottom - (refH - refAsc);
    }

    for (const auto& p : pieces) {
        if (p.seg.empty()) continue;
        SelectObject(dc, p.f);
        ExtTextOutW(dc, x, baselineY - p.ascent, ETO_CLIPPED, &r,
            p.seg.data(), static_cast<UINT>(p.seg.size()), nullptr);
        x += p.width;
    }
    SelectObject(dc, old);
}

void loadSystemFontInfo() {
    const std::wstring face = systemDefaultFontFamilyCached();
    wcsncpy_s(g_systemFontFace, LF_FACESIZE, face.c_str(), _TRUNCATE);
    const std::wstring locale = readSystemDefaultLocaleName();
    wcsncpy_s(g_systemLocale, LOCALE_NAME_MAX_LENGTH, locale.c_str(), _TRUNCATE);
    g_systemFontLoaded = true;
}

}

// ----------------------------------------------------------------------------
// [SECTION:SESSION_AND_DOUBLE_BUFFER] GDI+ Session Lifecycle and Transient DoubleBuffer
// ----------------------------------------------------------------------------

GraphicsSession::GraphicsSession() {
    Gdiplus::GdiplusStartupInput input{};
    initialized_ = (Gdiplus::GdiplusStartup(&token_, &input, nullptr) == Gdiplus::Ok);
}

GraphicsSession::~GraphicsSession() {
    // Win32: Release cached GDI HFONTs before shutting down GDI+; all CachedBuffers must already be destroyed.
    clearCompanionCjkFonts();
    if (initialized_) {
        Gdiplus::GdiplusShutdown(token_);
    }
}

DoubleBuffer::DoubleBuffer(HDC targetDc, const RECT& rect) : targetDc_(targetDc), rect_(rect) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    const int w = static_cast<int>(rect.right - rect.left);
    const int h = static_cast<int>(rect.bottom - rect.top);
    memDc_ = CreateCompatibleDC(targetDc);
    if (memDc_) {
        bitmap_ = CreateCompatibleBitmap(targetDc, w, h);
        if (bitmap_) {
            oldBitmap_ = static_cast<HBITMAP>(SelectObject(memDc_, bitmap_));
            SetViewportOrgEx(memDc_, -rect.left, -rect.top, nullptr);
        } else {
            // Fallback: Leave memDc_ null so dc() returns targetDc_ for direct painting.
            DeleteDC(memDc_);
            memDc_ = nullptr;
        }
    }
}

DoubleBuffer::~DoubleBuffer() {
    if (memDc_ && bitmap_) {
        SetViewportOrgEx(memDc_, 0, 0, nullptr);
        if (rect_.right > rect_.left && rect_.bottom > rect_.top) {
            const int w = static_cast<int>(rect_.right - rect_.left);
            const int h = static_cast<int>(rect_.bottom - rect_.top);
            BitBlt(targetDc_, rect_.left, rect_.top, w, h, memDc_, 0, 0, SRCCOPY);
        }
        SelectObject(memDc_, oldBitmap_);
        DeleteObject(bitmap_);
        DeleteDC(memDc_);
    }
}

// ----------------------------------------------------------------------------
// [SECTION:CACHED_BUFFER_LIFECYCLE] CachedBuffer Allocation, Context Stack, and Direct Buffer Ops
// ----------------------------------------------------------------------------

CachedBuffer::~CachedBuffer() {
    reset();
}

CachedBuffer::CachedBuffer(CachedBuffer&& other) noexcept {
    swap(other);
}

CachedBuffer& CachedBuffer::operator=(CachedBuffer&& other) noexcept {
    if (this != &other) {
        reset();
        swap(other);
    }
    return *this;
}

void CachedBuffer::swap(CachedBuffer& other) noexcept {
    if (this == &other) return;
    deactivateContext();
    other.deactivateContext();
    std::swap(memDc_, other.memDc_);
    std::swap(bitmap_, other.bitmap_);
    std::swap(oldBitmap_, other.oldBitmap_);
    std::swap(bits_, other.bits_);
    std::swap(gdipBitmap_, other.gdipBitmap_);
    std::swap(gdipGraphics_, other.gdipGraphics_);
    std::swap(capW_, other.capW_);
    std::swap(capH_, other.capH_);
    std::swap(originX_, other.originX_);
    std::swap(originY_, other.originY_);
    std::swap(alphaAware_, other.alphaAware_);
    std::swap(fastPixelDirect_, other.fastPixelDirect_);
    std::swap(gdiDirty_, other.gdiDirty_);
    std::swap(activeDirtyRect_, other.activeDirtyRect_);
}

void CachedBuffer::deactivateContext() {
    if (memDc_ && t_activeDc == memDc_) {
        if (savedPrevActive_) {
            t_activeDc = prevActiveDc_;
            t_activeGraphics = static_cast<Gdiplus::Graphics*>(prevActiveGraphics_);
            t_activeAlphaAware = prevActiveAlphaAware_;
            t_activeBuffer = prevActiveBuffer_;
            savedPrevActive_ = false;
            prevActiveDc_ = nullptr;
            prevActiveGraphics_ = nullptr;
            prevActiveAlphaAware_ = false;
            prevActiveBuffer_ = nullptr;
        } else {
            t_activeDc = nullptr;
            t_activeGraphics = nullptr;
            t_activeAlphaAware = false;
            t_activeBuffer = nullptr;
        }
    }
    if (memDc_) {
        SetViewportOrgEx(memDc_, 0, 0, nullptr);
    }
    if (gdipGraphics_) {
        static_cast<Gdiplus::Graphics*>(gdipGraphics_)->ResetTransform();
    }
    fastPixelDirect_ = false;
}

void CachedBuffer::reset() {
    deactivateContext();
    if (gdipGraphics_) {
        delete static_cast<Gdiplus::Graphics*>(gdipGraphics_);
        gdipGraphics_ = nullptr;
    }
    if (gdipBitmap_) {
        delete static_cast<Gdiplus::Bitmap*>(gdipBitmap_);
        gdipBitmap_ = nullptr;
    }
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
    originX_ = 0;
    originY_ = 0;
    alphaAware_ = false;
    gdiDirty_ = false;
    activeDirtyRect_ = RECT{0, 0, 0, 0};
}

HDC CachedBuffer::begin(HDC targetDc, int width, int height, const RECT& dirtyRect, bool alphaAware,
    HRGN updateRgn, int originX, int originY, bool allowShrink) {
    return beginImpl(targetDc, width, height, dirtyRect, alphaAware, updateRgn, originX, originY, true, allowShrink);
}

HDC CachedBuffer::beginOffscreen(HDC targetDc, int width, int height, const RECT& dirtyRect, bool alphaAware,
    HRGN updateRgn, int originX, int originY, bool allowShrink) {
    return beginImpl(targetDc, width, height, dirtyRect, alphaAware, updateRgn, originX, originY, false, allowShrink);
}

HDC CachedBuffer::beginImpl(HDC targetDc, int width, int height, const RECT& dirtyRect, bool alphaAware,
    HRGN updateRgn, int originX, int originY, bool allowFallback, bool allowShrink) {
    const HDC failDc = allowFallback ? targetDc : nullptr;
    if (!targetDc && !allowFallback) return nullptr;
    const int reqW = std::max(1, width);
    const int reqH = std::max(1, height);
    // Perf: Quantize 32bpp top-down DIB to 64px multiples and shrink only when allowShrink is true and usage < 2/3 of >512px capacity.
    const bool needShrink = allowShrink &&
        ((capW_ > 512 && reqW * 3 < capW_ * 2) || (capH_ > 512 && reqH * 3 < capH_ * 2));
    const bool needAlloc = !memDc_ || !bitmap_ || alphaAware != alphaAware_ || reqW > capW_ || reqH > capH_ || needShrink;
    if (needAlloc) {
        reset();
        memDc_ = CreateCompatibleDC(targetDc);
        if (memDc_) {
            const int allocW = ((reqW + 63) / 64) * 64;
            const int allocH = ((reqH + 63) / 64) * 64;
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = allocW;
            bmi.bmiHeader.biHeight = -allocH;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            bitmap_ = CreateDIBSection(memDc_, &bmi, DIB_RGB_COLORS, &bits_, nullptr, 0);
            if (bitmap_ && bits_) {
                oldBitmap_ = static_cast<HBITMAP>(SelectObject(memDc_, bitmap_));
                capW_ = allocW;
                capH_ = allocH;
                alphaAware_ = alphaAware;
                auto* bmp = new Gdiplus::Bitmap(allocW, allocH, allocW * 4,
                    alphaAware ? PixelFormat32bppPARGB : PixelFormat32bppRGB,
                    static_cast<BYTE*>(bits_));
                if (bmp->GetLastStatus() != Gdiplus::Ok) {
                    delete bmp;
                    reset();
                    return failDc;
                }
                auto* grp = new Gdiplus::Graphics(bmp);
                if (grp->GetLastStatus() != Gdiplus::Ok) {
                    delete grp;
                    delete bmp;
                    reset();
                    return failDc;
                }
                setupQuality(*grp);
                gdipBitmap_ = bmp;
                gdipGraphics_ = grp;
            } else {
                if (bitmap_) { DeleteObject(bitmap_); bitmap_ = nullptr; }
                DeleteDC(memDc_);
                memDc_ = nullptr;
            }
        }
    }
    if (!memDc_) return failDc;
    gdiDirty_ = false;
    originX_ = originX;
    originY_ = originY;
    // Win32: SelectClipRgn interprets region coordinates in device units (ignoring viewport origin),
    // so updateRgn must be shifted by (-originX_, -originY_) before applying SetViewportOrgEx.
    SetViewportOrgEx(memDc_, 0, 0, nullptr);
    if (updateRgn && (originX_ != 0 || originY_ != 0)) {
        HRGN shiftedRgn = CreateRectRgn(0, 0, 0, 0);
        if (shiftedRgn) {
            CombineRgn(shiftedRgn, updateRgn, nullptr, RGN_COPY);
            OffsetRgn(shiftedRgn, -originX_, -originY_);
            SelectClipRgn(memDc_, shiftedRgn);
            DeleteObject(shiftedRgn);
        } else {
            SelectClipRgn(memDc_, nullptr);
        }
    } else {
        SelectClipRgn(memDc_, updateRgn);
    }
    SetViewportOrgEx(memDc_, -originX_, -originY_, nullptr);
    IntersectClipRect(memDc_, dirtyRect.left, dirtyRect.top, dirtyRect.right, dirtyRect.bottom);
    activeDirtyRect_ = RECT{
        std::clamp(static_cast<int>(dirtyRect.left) - originX_, 0, capW_),
        std::clamp(static_cast<int>(dirtyRect.top) - originY_, 0, capH_),
        std::clamp(static_cast<int>(dirtyRect.right) - originX_, 0, capW_),
        std::clamp(static_cast<int>(dirtyRect.bottom) - originY_, 0, capH_)
    };
    // Invariant: Direct DIB CPU writes are safe only when no arbitrary HRGN clip is active.
    fastPixelDirect_ = (bits_ != nullptr && updateRgn == nullptr);
    if (auto* grp = static_cast<Gdiplus::Graphics*>(gdipGraphics_)) {
        grp->ResetTransform();
        if (originX_ != 0 || originY_ != 0) {
            grp->TranslateTransform(static_cast<Gdiplus::REAL>(-originX_), static_cast<Gdiplus::REAL>(-originY_));
        }
        const Gdiplus::Rect dirtyGdip(dirtyRect.left, dirtyRect.top,
            std::max(0, static_cast<int>(dirtyRect.right - dirtyRect.left)),
            std::max(0, static_cast<int>(dirtyRect.bottom - dirtyRect.top)));
        if (updateRgn) {
            Gdiplus::Region gdiRgn(updateRgn);
            grp->SetClip(&gdiRgn, Gdiplus::CombineModeReplace);
            grp->SetClip(dirtyGdip, Gdiplus::CombineModeIntersect);
        } else {
            grp->ResetClip();
            grp->SetClip(dirtyGdip);
        }
        // Invariant: Save outer active buffer context to support nested offscreen CachedBuffer draws.
        if (t_activeBuffer != this) {
            prevActiveDc_ = t_activeDc;
            prevActiveGraphics_ = t_activeGraphics;
            prevActiveAlphaAware_ = t_activeAlphaAware;
            prevActiveBuffer_ = t_activeBuffer;
            savedPrevActive_ = true;
        }
        t_activeDc = memDc_;
        t_activeGraphics = grp;
        t_activeAlphaAware = alphaAware_;
        t_activeBuffer = this;
    }
    return memDc_;
}

void CachedBuffer::excludeRect(const RECT& r) {
    if (!memDc_) return;
    if (r.right > r.left && r.bottom > r.top) {
        fastPixelDirect_ = false;
        ExcludeClipRect(memDc_, r.left, r.top, r.right, r.bottom);
        if (auto* grp = static_cast<Gdiplus::Graphics*>(gdipGraphics_)) {
            grp->SetClip(Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top),
                Gdiplus::CombineModeExclude);
        }
    }
}

void CachedBuffer::flushGdiIfNeeded() {
    if (gdiDirty_) {
        GdiFlush();
        gdiDirty_ = false;
    }
}

void CachedBuffer::clearTransparentFast(const RECT& r) {
    if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
    const int x0 = std::max(static_cast<int>(activeDirtyRect_.left), std::clamp(static_cast<int>(r.left) - originX_, 0, capW_));
    const int y0 = std::max(static_cast<int>(activeDirtyRect_.top), std::clamp(static_cast<int>(r.top) - originY_, 0, capH_));
    const int x1 = std::min(static_cast<int>(activeDirtyRect_.right), std::clamp(static_cast<int>(r.right) - originX_, 0, capW_));
    const int y1 = std::min(static_cast<int>(activeDirtyRect_.bottom), std::clamp(static_cast<int>(r.bottom) - originY_, 0, capH_));
    if (x1 <= x0 || y1 <= y0) return;
    // Win32: Flush queued GDI operations before directly mutating DIB pixel memory on CPU.
    GdiFlush();
    gdiDirty_ = false;
    auto* pixels = static_cast<uint32_t*>(bits_);
    const size_t rowBytes = static_cast<size_t>(x1 - x0) * sizeof(uint32_t);
    for (int y = y0; y < y1; ++y) {
        std::memset(pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_) + x0, 0, rowBytes);
    }
}

void CachedBuffer::makeRectOpaque(const RECT& r) {
    if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
    const int x0 = std::clamp(static_cast<int>(r.left) - originX_, 0, capW_);
    const int y0 = std::clamp(static_cast<int>(r.top) - originY_, 0, capH_);
    const int x1 = std::clamp(static_cast<int>(r.right) - originX_, 0, capW_);
    const int y1 = std::clamp(static_cast<int>(r.bottom) - originY_, 0, capH_);
    if (x1 <= x0 || y1 <= y0) return;
    GdiFlush();
    gdiDirty_ = false;
    auto* pixels = static_cast<uint32_t*>(bits_);
#if MOYING_HAS_SSE2
    const __m128i alphaOr = _mm_set1_epi32(static_cast<int>(0xFF000000u));
#endif
    for (int y = y0; y < y1; ++y) {
        uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
        int x = x0;
#if MOYING_HAS_SSE2
        for (; x + 4 <= x1; x += 4) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(row + x), _mm_or_si128(v, alphaOr));
        }
#endif
        for (; x < x1; ++x) {
            row[x] |= 0xFF000000u;
        }
    }
}

bool CachedBuffer::shiftVerticalRows(int dy, int maxX, int height) {
    if (!memDc_ || !bitmap_ || !bits_ || capW_ <= 0 || capH_ <= 0) return false;
    const int h = std::min(height, capH_);
    const int copyW = std::min(maxX, capW_);
    if (h <= 0 || copyW <= 0 || dy == 0 || std::abs(dy) >= h) return false;
    GdiFlush();
    gdiDirty_ = false;
    auto* pixels = static_cast<uint32_t*>(bits_);
    const size_t rowBytes = static_cast<size_t>(copyW) * sizeof(uint32_t);
    if (dy > 0) {
        for (int y = 0; y < h - dy; ++y) {
            std::memmove(
                pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_),
                pixels + static_cast<size_t>(y + dy) * static_cast<size_t>(capW_),
                rowBytes);
        }
    } else {
        const int k = -dy;
        for (int y = h - 1; y >= k; --y) {
            std::memmove(
                pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_),
                pixels + static_cast<size_t>(y - k) * static_cast<size_t>(capW_),
                rowBytes);
        }
    }
    return true;
}

void CachedBuffer::finish() {
    deactivateContext();
    if (memDc_ && bitmap_) {
        GdiFlush();
        gdiDirty_ = false;
    }
}

// ----------------------------------------------------------------------------
// [SECTION:CACHED_BUFFER_COMPOSITING] CachedBuffer SSE2 Alpha Compositing, Presentation, and ScopedClip
// ----------------------------------------------------------------------------

void CachedBuffer::compositeSubRectOnto(HDC destDc, const RECT& clipDest, int destX, int destY,
    int srcX, int srcY, int srcW, int srcH, BYTE opacity) const {
    if (!memDc_ || !bitmap_ || !destDc || opacity == 0) return;
    if (srcW <= 0 || srcH <= 0) return;
    if (clipDest.right <= clipDest.left || clipDest.bottom <= clipDest.top) return;

    if (srcX < 0) {
        destX -= srcX;
        srcW += srcX;
        srcX = 0;
    }
    if (srcY < 0) {
        destY -= srcY;
        srcH += srcY;
        srcY = 0;
    }
    if (srcX + srcW > capW_) srcW = capW_ - srcX;
    if (srcY + srcH > capH_) srcH = capH_ - srcY;
    if (srcW <= 0 || srcH <= 0) return;

    int dstX0 = std::max(static_cast<int>(clipDest.left), destX);
    int dstY0 = std::max(static_cast<int>(clipDest.top), destY);
    int dstX1 = std::min(static_cast<int>(clipDest.right), destX + srcW);
    int dstY1 = std::min(static_cast<int>(clipDest.bottom), destY + srcH);
    if (dstX1 <= dstX0 || dstY1 <= dstY0) return;

    // Perf: Direct SSE2 premultiplied-over fast path between two unclipped 32bpp CachedBuffer DIBs,
    // avoiding GdiAlphaBlend kernel transitions during layered animations and card composition.
    if (destDc == t_activeDc && t_activeBuffer && t_activeClipDepth == 0 &&
        t_activeBuffer->canDirectPixelWrite() && bits_ && t_activeBuffer != this) {
        const int offX = t_activeBuffer->originX_;
        const int offY = t_activeBuffer->originY_;
        const int bufX0 = std::max(dstX0 - offX, static_cast<int>(t_activeBuffer->activeDirtyRect_.left));
        const int bufY0 = std::max(dstY0 - offY, static_cast<int>(t_activeBuffer->activeDirtyRect_.top));
        const int bufX1 = std::min(dstX1 - offX, static_cast<int>(t_activeBuffer->activeDirtyRect_.right));
        const int bufY1 = std::min(dstY1 - offY, static_cast<int>(t_activeBuffer->activeDirtyRect_.bottom));
        const int copyW = bufX1 - bufX0;
        const int copyH = bufY1 - bufY0;
        if (copyW <= 0 || copyH <= 0) return;
        const int adjSrcX = srcX + ((bufX0 + offX) - destX);
        const int adjSrcY = srcY + ((bufY0 + offY) - destY);
        if (adjSrcX < 0 || adjSrcY < 0 || adjSrcX + copyW > capW_ || adjSrcY + copyH > capH_) return;
        dstX0 = bufX0;
        dstY0 = bufY0;

        GdiFlush();
        t_activeBuffer->gdiDirty_ = false;
        const auto* srcPixels = static_cast<const uint32_t*>(bits_);
        auto* dstPixels = static_cast<uint32_t*>(t_activeBuffer->bits_);
        const int srcStride = capW_;
        const int dstStride = t_activeBuffer->capW_;
        const uint32_t a = opacity;

        if (alphaAware_) {
            if (a == 255u) {
#if MOYING_HAS_SSE2
                const __m128i zero = _mm_setzero_si128();
                const __m128i alphaMask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
                const __m128i c255 = _mm_set1_epi16(255);
#endif
                for (int y = 0; y < copyH; ++y) {
                    const uint32_t* sRow = srcPixels + static_cast<size_t>(adjSrcY + y) * static_cast<size_t>(srcStride) + adjSrcX;
                    uint32_t* dRow = dstPixels + static_cast<size_t>(dstY0 + y) * static_cast<size_t>(dstStride) + dstX0;
                    int x = 0;
#if MOYING_HAS_SSE2
                    for (; x + 4 <= copyW; x += 4) {
                        const __m128i s4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sRow + x));
                        if (_mm_movemask_epi8(_mm_cmpeq_epi32(s4, zero)) == 0xFFFF) continue;
                        if (_mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(s4, alphaMask), alphaMask)) == 0xFFFF) {
                            _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + x), s4);
                            continue;
                        }
                        const __m128i d4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dRow + x));
                        if (_mm_movemask_epi8(_mm_cmpeq_epi32(d4, zero)) == 0xFFFF) {
                            _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + x), s4);
                            continue;
                        }
                        const __m128i sLo = _mm_unpacklo_epi8(s4, zero);
                        const __m128i sHi = _mm_unpackhi_epi8(s4, zero);
                        const __m128i saLo = _mm_shufflehi_epi16(_mm_shufflelo_epi16(sLo, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
                        const __m128i saHi = _mm_shufflehi_epi16(_mm_shufflelo_epi16(sHi, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
                        const __m128i dLo = sse2MulDiv255(_mm_unpacklo_epi8(d4, zero), _mm_sub_epi16(c255, saLo));
                        const __m128i dHi = sse2MulDiv255(_mm_unpackhi_epi8(d4, zero), _mm_sub_epi16(c255, saHi));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + x),
                            _mm_packus_epi16(_mm_add_epi16(sLo, dLo), _mm_add_epi16(sHi, dHi)));
                    }
#endif
                    for (; x < copyW; ++x) {
                        const uint32_t s = sRow[x];
                        if (s == 0u) continue;
                        const uint32_t sa = s >> 24;
                        if (sa == 255u) {
                            dRow[x] = s;
                        } else {
                            const uint32_t d = dRow[x];
                            dRow[x] = (d == 0u) ? s : blendPremulOverPixel(s, d, 255u - sa);
                        }
                    }
                }
            } else {
#if MOYING_HAS_SSE2
                const __m128i zero = _mm_setzero_si128();
                const __m128i a16 = _mm_set1_epi16(static_cast<short>(a));
                const __m128i c255 = _mm_set1_epi16(255);
#endif
                for (int y = 0; y < copyH; ++y) {
                    const uint32_t* sRow = srcPixels + static_cast<size_t>(adjSrcY + y) * static_cast<size_t>(srcStride) + adjSrcX;
                    uint32_t* dRow = dstPixels + static_cast<size_t>(dstY0 + y) * static_cast<size_t>(dstStride) + dstX0;
                    int x = 0;
#if MOYING_HAS_SSE2
                    for (; x + 4 <= copyW; x += 4) {
                        const __m128i s4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sRow + x));
                        if (_mm_movemask_epi8(_mm_cmpeq_epi32(s4, zero)) == 0xFFFF) continue;
                        const __m128i sLo = sse2MulDiv255(_mm_unpacklo_epi8(s4, zero), a16);
                        const __m128i sHi = sse2MulDiv255(_mm_unpackhi_epi8(s4, zero), a16);
                        const __m128i d4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dRow + x));
                        if (_mm_movemask_epi8(_mm_cmpeq_epi32(d4, zero)) == 0xFFFF) {
                            _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + x), _mm_packus_epi16(sLo, sHi));
                            continue;
                        }
                        const __m128i saLo = _mm_shufflehi_epi16(_mm_shufflelo_epi16(sLo, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
                        const __m128i saHi = _mm_shufflehi_epi16(_mm_shufflelo_epi16(sHi, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
                        const __m128i dLo = sse2MulDiv255(_mm_unpacklo_epi8(d4, zero), _mm_sub_epi16(c255, saLo));
                        const __m128i dHi = sse2MulDiv255(_mm_unpackhi_epi8(d4, zero), _mm_sub_epi16(c255, saHi));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + x),
                            _mm_packus_epi16(_mm_add_epi16(sLo, dLo), _mm_add_epi16(sHi, dHi)));
                    }
#endif
                    for (; x < copyW; ++x) {
                        const uint32_t raw = sRow[x];
                        if (raw == 0u) continue;
                        const uint32_t s = scalePremulPixel(raw, a);
                        const uint32_t sa = s >> 24;
                        if (sa == 0u) continue;
                        const uint32_t d = dRow[x];
                        dRow[x] = (d == 0u) ? s : blendPremulOverPixel(s, d, 255u - sa);
                    }
                }
            }
        } else {
            if (a == 255u) {
                const bool dstAlpha = t_activeBuffer->alphaAware_;
#if MOYING_HAS_SSE2
                const __m128i alphaOr = _mm_set1_epi32(static_cast<int>(0xFF000000u));
#endif
                for (int y = 0; y < copyH; ++y) {
                    const uint32_t* sRow = srcPixels + static_cast<size_t>(adjSrcY + y) * static_cast<size_t>(srcStride) + adjSrcX;
                    uint32_t* dRow = dstPixels + static_cast<size_t>(dstY0 + y) * static_cast<size_t>(dstStride) + dstX0;
                    if (!dstAlpha) {
                        std::memcpy(dRow, sRow, static_cast<size_t>(copyW) * sizeof(uint32_t));
                    } else {
                        int x = 0;
#if MOYING_HAS_SSE2
                        for (; x + 4 <= copyW; x += 4) {
                            const __m128i s4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sRow + x));
                            _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + x), _mm_or_si128(s4, alphaOr));
                        }
#endif
                        for (; x < copyW; ++x) {
                            dRow[x] = sRow[x] | 0xFF000000u;
                        }
                    }
                }
            } else {
                const uint32_t invA = 255u - a;
#if MOYING_HAS_SSE2
                const __m128i zero = _mm_setzero_si128();
                const __m128i a16 = _mm_set1_epi16(static_cast<short>(a));
                const __m128i invA16 = _mm_set1_epi16(static_cast<short>(invA));
                const __m128i alphaOr = _mm_set1_epi32(static_cast<int>(0xFF000000u));
#endif
                for (int y = 0; y < copyH; ++y) {
                    const uint32_t* sRow = srcPixels + static_cast<size_t>(adjSrcY + y) * static_cast<size_t>(srcStride) + adjSrcX;
                    uint32_t* dRow = dstPixels + static_cast<size_t>(dstY0 + y) * static_cast<size_t>(dstStride) + dstX0;
                    int x = 0;
#if MOYING_HAS_SSE2
                    for (; x + 4 <= copyW; x += 4) {
                        const __m128i s4 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(sRow + x)), alphaOr);
                        const __m128i sLo = sse2MulDiv255(_mm_unpacklo_epi8(s4, zero), a16);
                        const __m128i sHi = sse2MulDiv255(_mm_unpackhi_epi8(s4, zero), a16);
                        const __m128i d4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dRow + x));
                        if (_mm_movemask_epi8(_mm_cmpeq_epi32(d4, zero)) == 0xFFFF) {
                            _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + x), _mm_packus_epi16(sLo, sHi));
                            continue;
                        }
                        const __m128i dLo = sse2MulDiv255(_mm_unpacklo_epi8(d4, zero), invA16);
                        const __m128i dHi = sse2MulDiv255(_mm_unpackhi_epi8(d4, zero), invA16);
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + x),
                            _mm_packus_epi16(_mm_add_epi16(sLo, dLo), _mm_add_epi16(sHi, dHi)));
                    }
#endif
                    for (; x < copyW; ++x) {
                        const uint32_t s = scaleOpaqueToPremulPixel(sRow[x], a);
                        const uint32_t d = dRow[x];
                        dRow[x] = (d == 0u) ? s : blendPremulOverPixel(s, d, invA);
                    }
                }
            }
        }
        return;
    }

    // Fallback: Use GdiAlphaBlend for arbitrary destination DCs or when active clipping prevents direct DIB access.
    const int copyW = dstX1 - dstX0;
    const int copyH = dstY1 - dstY0;
    if (copyW <= 0 || copyH <= 0) return;

    const int adjSrcX = srcX + (dstX0 - destX);
    const int adjSrcY = srcY + (dstY0 - destY);
    if (adjSrcX < 0 || adjSrcY < 0 || adjSrcX + copyW > capW_ || adjSrcY + copyH > capH_) return;

    SelectClipRgn(memDc_, nullptr);
    GdiFlush();
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = opacity;
    bf.AlphaFormat = alphaAware_ ? AC_SRC_ALPHA : 0;
    GdiAlphaBlend(destDc, dstX0, dstY0, copyW, copyH, memDc_, adjSrcX, adjSrcY, copyW, copyH, bf);
    GdiFlush();
}

void CachedBuffer::compositeOnto(HDC destDc, int destW, int destH, int offsetX, int offsetY,
    int srcW, int srcH, BYTE opacity) const {
    if (destW <= 0 || destH <= 0) return;
    compositeSubRectOnto(destDc, RECT{0, 0, destW, destH}, offsetX, offsetY, 0, 0, srcW, srcH, opacity);
}

void CachedBuffer::drawScaledFrom(const CachedBuffer& src, int srcW, int srcH,
    float dstX, float dstY, float dstW, float dstH) {
    if (!gdipGraphics_ || !src.gdipBitmap_ || srcW <= 0 || srcH <= 0 || dstW <= 0.5f || dstH <= 0.5f) return;
    auto* g = static_cast<Gdiplus::Graphics*>(gdipGraphics_);
    auto* bmp = static_cast<Gdiplus::Bitmap*>(src.gdipBitmap_);
    const auto oldInterp = g->GetInterpolationMode();
    const auto oldOffset = g->GetPixelOffsetMode();
    g->SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
    g->SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g->DrawImage(bmp, Gdiplus::RectF(dstX, dstY, dstW, dstH),
        0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH), Gdiplus::UnitPixel);
    g->SetPixelOffsetMode(oldOffset);
    g->SetInterpolationMode(oldInterp);
}

bool CachedBuffer::blitSubRectTo(HDC destDc, int destX, int destY, int srcX, int srcY, int w, int h) const {
    if (!memDc_ || !bitmap_ || !destDc || w <= 0 || h <= 0) return false;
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
    if (srcX >= capW_ || srcY >= capH_) return false;
    w = std::min(w, capW_ - srcX);
    h = std::min(h, capH_ - srcY);
    if (w <= 0 || h <= 0) return false;
    SelectClipRgn(memDc_, nullptr);
    GdiFlush();
    return BitBlt(destDc, destX, destY, w, h, memDc_, srcX, srcY, SRCCOPY) != FALSE;
}

// Extracts glyph alpha coverage from a black-on-white or white-on-black GDI text scratch DIB
// using BT.601 luma ((77R + 150G + 29B + 128) >> 8) and blends premultiplied color directly onto bits_.
void CachedBuffer::blendTextScratch(const RECT& dstRect, int srcW, int srcH, const uint32_t* srcPixels,
    int srcStride, COLORREF color, BYTE alpha, bool darkText, uint32_t bgFill) {
    if (!bits_ || !srcPixels || capW_ <= 0 || capH_ <= 0 || srcW <= 0 || srcH <= 0 || alpha == 0) return;
    const int dl = static_cast<int>(dstRect.left) - originX_;
    const int dt = static_cast<int>(dstRect.top) - originY_;
    const int dr = static_cast<int>(dstRect.right) - originX_;
    const int db = static_cast<int>(dstRect.bottom) - originY_;
    const int x0 = std::max<int>({dl, static_cast<int>(activeDirtyRect_.left), 0});
    const int y0 = std::max<int>({dt, static_cast<int>(activeDirtyRect_.top), 0});
    const int x1 = std::min<int>({dr, static_cast<int>(activeDirtyRect_.right), dl + srcW, capW_});
    const int y1 = std::min<int>({db, static_cast<int>(activeDirtyRect_.bottom), dt + srcH, capH_});
    if (x1 <= x0 || y1 <= y0) return;

    const uint32_t cr = GetRValue(color);
    const uint32_t cg = GetGValue(color);
    const uint32_t cb = GetBValue(color);
    const uint32_t opaquePx = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
    flushGdiIfNeeded();
    auto* dstPixels = static_cast<uint32_t*>(bits_);
    const int srcOffX = x0 - dl;
    const int countX = x1 - x0;

    for (int y = y0; y < y1; ++y) {
        const uint32_t* sRow = srcPixels +
            static_cast<size_t>(y - dt) * static_cast<size_t>(srcStride) + srcOffX;
        uint32_t* dRow = dstPixels + static_cast<size_t>(y) * static_cast<size_t>(capW_) + x0;
        for (int col = 0; col < countX; ++col) {
            const uint32_t v = sRow[col] & 0x00FFFFFFu;
            if (v == bgFill) continue;
            const uint32_t b = v & 0xFFu;
            const uint32_t g = (v >> 8) & 0xFFu;
            const uint32_t rr = (v >> 16) & 0xFFu;
            const uint32_t luma = (77u * rr + 150u * g + 29u * b + 128u) >> 8;
            uint32_t a = darkText ? (255u - luma) : luma;
            if (alpha < 255u) {
                a = (a * static_cast<uint32_t>(alpha) + 127u) / 255u;
            }
            if (a == 0u) continue;
            if (a == 255u) {
                dRow[col] = opaquePx;
            } else {
                const uint32_t pr = (cr * a + 127u) / 255u;
                const uint32_t pg = (cg * a + 127u) / 255u;
                const uint32_t pb = (cb * a + 127u) / 255u;
                const uint32_t s = (a << 24) | (pr << 16) | (pg << 8) | pb;
                dRow[col] = blendPremulOverPixel(s, dRow[col], 255u - a);
            }
        }
    }
}

bool CachedBuffer::presentLayered(HWND hwnd, POINT screenPos, SIZE size, BYTE opacity) {
    finish();
    if (!hwnd || !memDc_ || !bitmap_ || size.cx <= 0 || size.cy <= 0) return false;
    SelectClipRgn(memDc_, nullptr);
    POINT srcPt{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = opacity;
    bf.AlphaFormat = AC_SRC_ALPHA;
    return UpdateLayeredWindow(hwnd, nullptr, &screenPos, &size, memDc_, &srcPt, 0, &bf, ULW_ALPHA) != FALSE;
}

void CachedBuffer::writeAlphaHitMask(int width, int height, const RECT* rects, size_t count, bool clearFirst) {
    if (!bits_ || capW_ <= 0 || capH_ <= 0 || width <= 0 || height <= 0) return;
    flushGdiIfNeeded();
    const int w = std::min(width, capW_);
    const int h = std::min(height, capH_);
    auto* pixels = static_cast<uint32_t*>(bits_);
    if (clearFirst) {
        for (int y = 0; y < h; ++y) {
            std::memset(pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_), 0,
                static_cast<size_t>(w) * sizeof(uint32_t));
        }
    }
    if (!rects || count == 0u) return;
    for (size_t i = 0; i < count; ++i) {
        const int x0 = std::clamp(static_cast<int>(rects[i].left), 0, w);
        const int y0 = std::clamp(static_cast<int>(rects[i].top), 0, h);
        const int x1 = std::clamp(static_cast<int>(rects[i].right), 0, w);
        const int y1 = std::clamp(static_cast<int>(rects[i].bottom), 0, h);
        for (int y = y0; y < y1; ++y) {
            uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
            for (int x = x0; x < x1; ++x) {
                if (clearFirst || (row[x] & 0xFF000000u) == 0u) {
                    row[x] = 0x01000000u; // Premultiplied BGRA (0,0,0,1): hit-testable yet visually invisible.
                }
            }
        }
    }
}

void CachedBuffer::present(HDC targetDc, const RECT& dirtyRect, bool forceOpaqueTopRow) {
    deactivateContext();
    if (!memDc_ || !bitmap_) return;
    int dstX = std::max(0, static_cast<int>(dirtyRect.left));
    int dstY = std::max(0, static_cast<int>(dirtyRect.top));
    int w = std::max(0, static_cast<int>(dirtyRect.right) - dstX);
    int h = std::max(0, static_cast<int>(dirtyRect.bottom) - dstY);
    int srcX = dstX - originX_;
    int srcY = dstY - originY_;
    if (srcX < 0) {
        dstX -= srcX;
        w += srcX;
        srcX = 0;
    }
    if (srcY < 0) {
        dstY -= srcY;
        h += srcY;
        srcY = 0;
    }
    w = std::min(w, capW_ - srcX);
    h = std::min(h, capH_ - srcY);
    if (w <= 0 || h <= 0) return;

    if (alphaAware_) {
        GdiFlush();
        gdiDirty_ = false;
    } else if (forceOpaqueTopRow) {
        flushGdiIfNeeded();
    }
    // Win32: Force top scanline alpha=0xFF when requested so DWM frame extension never treats y=0 as transparent glass.
    if (forceOpaqueTopRow && bits_ && dstY == 0 && srcY == 0 && capW_ > 0) {
        flushGdiIfNeeded();
        auto* row = static_cast<DWORD*>(bits_);
        const int endX = std::min(capW_, srcX + w);
        for (int px = srcX; px < endX; ++px) {
            row[px] |= 0xFF000000u;
        }
    }
    SelectClipRgn(memDc_, nullptr);
    BitBlt(targetDc, dstX, dstY, w, h, memDc_, srcX, srcY, SRCCOPY);
}

ScopedClip::ScopedClip(HDC dc, const RECT& rect) : dc_(dc) {
    if (dc_) {
        savedDc_ = SaveDC(dc_);
        IntersectClipRect(dc_, rect.left, rect.top, rect.right, rect.bottom);
        // Invariant: Keep GDI+ clip synchronized with GDI clip and inhibit unclipped direct DIB writes while active.
        if (dc_ == t_activeDc && t_activeGraphics) {
            ++t_activeClipDepth;
            gdipGraphics_ = t_activeGraphics;
            gdipState_ = static_cast<unsigned int>(t_activeGraphics->Save());
            t_activeGraphics->SetClip(
                Gdiplus::Rect(rect.left, rect.top,
                    std::max(0, static_cast<int>(rect.right - rect.left)),
                    std::max(0, static_cast<int>(rect.bottom - rect.top))),
                Gdiplus::CombineModeIntersect);
        }
    }
}

ScopedClip::~ScopedClip() {
    if (gdipGraphics_) {
        static_cast<Gdiplus::Graphics*>(gdipGraphics_)->Restore(static_cast<Gdiplus::GraphicsState>(gdipState_));
        if (t_activeClipDepth > 0) --t_activeClipDepth;
    }
    if (dc_ && savedDc_ != 0) {
        RestoreDC(dc_, savedDc_);
    }
}

ScopedBufferOrigin::ScopedBufferOrigin(HDC dc, int dx, int dy) : dc_(dc), dx_(dx), dy_(dy) {
    if (!dc_ || (dx_ == 0 && dy_ == 0)) return;
    if (dc_ == t_activeDc && t_activeBuffer) {
        buf_ = t_activeBuffer;
        buf_->flushGdiIfNeeded();
        buf_->originX_ += dx_;
        buf_->originY_ += dy_;
        SetViewportOrgEx(buf_->memDc_, -buf_->originX_, -buf_->originY_, nullptr);
        if (auto* g = static_cast<Gdiplus::Graphics*>(buf_->gdipGraphics_)) {
            g->TranslateTransform(static_cast<Gdiplus::REAL>(-dx_), static_cast<Gdiplus::REAL>(-dy_));
        }
    } else {
        GetViewportOrgEx(dc_, &prevOrg_);
        SetViewportOrgEx(dc_, prevOrg_.x - dx_, prevOrg_.y - dy_, nullptr);
        shiftedGdi_ = true;
    }
}

ScopedBufferOrigin::~ScopedBufferOrigin() {
    if (buf_) {
        buf_->flushGdiIfNeeded();
        buf_->originX_ -= dx_;
        buf_->originY_ -= dy_;
        SetViewportOrgEx(buf_->memDc_, -buf_->originX_, -buf_->originY_, nullptr);
        if (auto* g = static_cast<Gdiplus::Graphics*>(buf_->gdipGraphics_)) {
            g->TranslateTransform(static_cast<Gdiplus::REAL>(dx_), static_cast<Gdiplus::REAL>(dy_));
        }
    } else if (shiftedGdi_ && dc_) {
        SetViewportOrgEx(dc_, prevOrg_.x, prevOrg_.y, nullptr);
    }
}

// ----------------------------------------------------------------------------
// [SECTION:FONTS_AND_DPI] Global UI Font Resolution and DPI Scaling Helpers
// ----------------------------------------------------------------------------

void refreshSystemDefaultFont() {
    refreshSystemDefaultFontCache();
    loadSystemFontInfo();
    clearCompanionCjkFonts();
}

void setGlobalUiFonts(std::wstring_view zhFamily, std::wstring_view enFamily) {
    if (g_globalUiZhFace != zhFamily) {
        clearCompanionCjkFonts();
        g_globalUiZhFace.assign(zhFamily.data(), zhFamily.size());
    }
    g_globalUiEnFace.assign(enFamily.data(), enFamily.size());
}

const wchar_t* uiZhFontFamily() {
    return g_globalUiZhFace.empty() ? systemDefaultFontFamily() : g_globalUiZhFace.c_str();
}

const wchar_t* uiEnFontFamily() {
    return g_globalUiEnFace.empty() ? systemDefaultFontFamily() : g_globalUiEnFace.c_str();
}

const wchar_t* systemDefaultFontFamily() {
    if (!g_systemFontLoaded) {
        loadSystemFontInfo();
    }
    return g_systemFontFace;
}

const wchar_t* systemDefaultLocaleName() {
    if (!g_systemFontLoaded) {
        loadSystemFontInfo();
    }
    return g_systemLocale;
}

const wchar_t* preferredUiFontFamily() {
    return uiEnFontFamily();
}

const wchar_t* preferredDisplayFontFamily() {
    return uiEnFontFamily();
}

const wchar_t* preferredMonoFontFamily() {
    return uiEnFontFamily();
}

HFONT createUiFont(int pxHeight, int weight, const wchar_t* family) {
    return CreateFontW(-pxHeight, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, family);
}

int dpiScale(int value, int dpi) {
    return MulDiv(value, std::max(96, dpi), 96);
}

float dpiScaleF(float value, int dpi) {
    return value * (static_cast<float>(std::max(96, dpi)) / 96.0f);
}

int windowDpi(HWND hwnd) {
    if (!hwnd) return std::max(96, static_cast<int>(GetDpiForSystem()));
    const UINT d = GetDpiForWindow(hwnd);
    return d ? static_cast<int>(d) : 96;
}

int scaleFor(HWND hwnd, int value) {
    return dpiScale(value, windowDpi(hwnd));
}

// ----------------------------------------------------------------------------
// [SECTION:SHAPE_AND_SURFACE_PRIMITIVES] Solid, Squircle, Tab, Card, and Elevated Surface Primitives
// ----------------------------------------------------------------------------

void clearTransparent(HDC dc, const RECT& r) {
    const int w = static_cast<int>(r.right - r.left);
    const int h = static_cast<int>(r.bottom - r.top);
    if (w <= 0 || h <= 0) return;
    if (dc && dc == t_activeDc && t_activeAlphaAware) {
        if (t_activeBuffer && t_activeClipDepth == 0 && t_activeBuffer->canDirectPixelWrite()) {
            t_activeBuffer->clearTransparentFast(r);
            return;
        }
        if (t_activeGraphics) {
            if (t_activeBuffer) {
                t_activeBuffer->flushGdiIfNeeded();
            }
            Gdiplus::Graphics& g = *t_activeGraphics;
            const auto oldSmooth = g.GetSmoothingMode();
            const auto oldOffset = g.GetPixelOffsetMode();
            const auto oldComp = g.GetCompositingMode();
            g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
            g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
            Gdiplus::SolidBrush zeroBrush(Gdiplus::Color(0, 0, 0, 0));
            g.FillRectangle(&zeroBrush, static_cast<int>(r.left), static_cast<int>(r.top), w, h);
            g.SetCompositingMode(oldComp);
            g.SetPixelOffsetMode(oldOffset);
            g.SetSmoothingMode(oldSmooth);
        }
    }
}

void fillSolid(HDC dc, const RECT& r, COLORREF color) {
    if (r.right <= r.left || r.bottom <= r.top) return;
    // Win32: GDI ExtTextOutW(ETO_OPAQUE) zeroes alpha bytes on 32bpp DIBs; use GDI+ SourceCopy on alphaAware buffers.
    if (dc && dc == t_activeDc && t_activeGraphics && t_activeAlphaAware) {
        if (t_activeBuffer) {
            t_activeBuffer->flushGdiIfNeeded();
        }
        Gdiplus::Graphics& g = *t_activeGraphics;
        const auto oldSmooth = g.GetSmoothingMode();
        const auto oldOffset = g.GetPixelOffsetMode();
        const auto oldComp = g.GetCompositingMode();
        g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
        g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        Gdiplus::SolidBrush brush(toGdip(color, 255));
        g.FillRectangle(&brush, static_cast<int>(r.left), static_cast<int>(r.top),
            static_cast<int>(r.right - r.left), static_cast<int>(r.bottom - r.top));
        g.SetCompositingMode(oldComp);
        g.SetPixelOffsetMode(oldOffset);
        g.SetSmoothingMode(oldSmooth);
        return;
    }
    const COLORREF prev = SetBkColor(dc, color);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &r, nullptr, 0, nullptr);
    SetBkColor(dc, prev);
    if (dc && dc == t_activeDc && t_activeBuffer) {
        t_activeBuffer->markGdiDirty();
    }
}

// Win32: Stretches a 1x1 32bpp DIB with explicit 0xFF alpha so GDI fills opaque pixels without GDI+ overhead.
bool fillSolidOpaque(HDC dc, const RECT& r, COLORREF color) {
    if (!dc || r.right <= r.left || r.bottom <= r.top) return false;
    HDC memDc = CreateCompatibleDC(dc);
    if (!memDc) return false;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = 1;
    bmi.bmiHeader.biHeight = -1;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        *static_cast<uint32_t*>(bits) = 0xFF000000u |
            (static_cast<uint32_t>(GetRValue(color)) << 16) |
            (static_cast<uint32_t>(GetGValue(color)) << 8) |
            static_cast<uint32_t>(GetBValue(color));
        HGDIOBJ oldBmp = SelectObject(memDc, bmp);
        const int prevMode = SetStretchBltMode(dc, COLORONCOLOR);
        ok = (StretchBlt(dc, r.left, r.top, r.right - r.left, r.bottom - r.top,
            memDc, 0, 0, 1, 1, SRCCOPY) != FALSE);
        if (ok && dc == t_activeDc && t_activeBuffer) {
            t_activeBuffer->markGdiDirty();
        }
        if (prevMode != 0) SetStretchBltMode(dc, prevMode);
        SelectObject(memDc, oldBmp);
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(memDc);
    return ok;
}

void fillSolidAlpha(HDC dc, const RECT& r, COLORREF color, BYTE alpha) {
    if (r.right <= r.left || r.bottom <= r.top || alpha == 0) return;
    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();
    const auto oldSmooth = g.GetSmoothingMode();
    const auto oldOffset = g.GetPixelOffsetMode();
    g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeNone);
    Gdiplus::SolidBrush brush(toGdip(color, alpha));
    g.FillRectangle(&brush, static_cast<int>(r.left), static_cast<int>(r.top),
        static_cast<int>(r.right - r.left), static_cast<int>(r.bottom - r.top));
    g.SetPixelOffsetMode(oldOffset);
    g.SetSmoothingMode(oldSmooth);
}

void fillRoundRect(HDC dc, const RECT& r, float radius, COLORREF fill) {
    fillRoundRectAlpha(dc, r, radius, fill, 255);
}

void fillRoundRectAlpha(HDC dc, const RECT& r, float radius, COLORREF fill, BYTE fillAlpha) {
    if (fillAlpha == 0) return;
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 0.0f || h <= 0.0f) return;
    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();
    Gdiplus::GraphicsPath path;
    buildRoundRectPath(path, static_cast<float>(r.left), static_cast<float>(r.top), w, h, radius);
    Gdiplus::SolidBrush brush(toGdip(fill, fillAlpha));
    g.FillPath(&brush, &path);
}

void fillRoundRectRadiiF(HDC dc, float x, float y, float w, float h,
    float rTL, float rTR, float rBR, float rBL, COLORREF fill, BYTE fillAlpha) {
    if (fillAlpha == 0 || w <= 0.0f || h <= 0.0f) return;
    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();
    Gdiplus::GraphicsPath path;
    buildRoundRectRadiiPath(path, x, y, w, h, rTL, rTR, rBR, rBL);
    Gdiplus::SolidBrush brush(toGdip(fill, fillAlpha));
    g.FillPath(&brush, &path);
}

void fillRoundRectRadii(HDC dc, const RECT& r, float rTL, float rTR, float rBR, float rBL,
    COLORREF fill, BYTE fillAlpha) {
    fillRoundRectRadiiF(dc, static_cast<float>(r.left), static_cast<float>(r.top),
        static_cast<float>(r.right - r.left), static_cast<float>(r.bottom - r.top),
        rTL, rTR, rBR, rBL, fill, fillAlpha);
}

void strokeRoundRect(HDC dc, const RECT& r, float radius, COLORREF stroke, float strokeWidth) {
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 1.0f || h <= 1.0f) return;
    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();
    const float half = strokeWidth * 0.5f;
    Gdiplus::GraphicsPath path;
    buildRoundRectPath(path, static_cast<float>(r.left) + half, static_cast<float>(r.top) + half,
        w - strokeWidth, h - strokeWidth, std::max(0.0f, radius - half));
    Gdiplus::Pen pen(toGdip(stroke), strokeWidth);
    g.DrawPath(&pen, &path);
}

void fillStrokeRoundRect(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF stroke, float strokeWidth) {
    fillStrokeRoundRectAlpha(dc, r, radius, fill, 255, stroke, 255, strokeWidth);
}

void fillStrokeRoundRectAlpha(HDC dc, const RECT& r, float radius, COLORREF fill, BYTE fillAlpha,
    COLORREF stroke, BYTE strokeAlpha, float strokeWidth) {
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 1.0f || h <= 1.0f) return;
    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();
    const float half = strokeWidth * 0.5f;
    Gdiplus::GraphicsPath path;
    buildRoundRectPath(path, static_cast<float>(r.left) + half, static_cast<float>(r.top) + half,
        w - strokeWidth, h - strokeWidth, std::max(0.0f, radius - half));
    if (fillAlpha > 0) {
        Gdiplus::SolidBrush brush(toGdip(fill, fillAlpha));
        g.FillPath(&brush, &path);
    }
    if (strokeWidth > 0.0f && strokeAlpha > 0) {
        Gdiplus::Pen pen(toGdip(stroke, strokeAlpha), strokeWidth);
        g.DrawPath(&pen, &path);
    }
}

void fillCircle(HDC dc, float cx, float cy, float radius, COLORREF fill) {
    fillCircleAlpha(dc, cx, cy, radius, fill, 255);
}

void fillCircleAlpha(HDC dc, float cx, float cy, float radius, COLORREF fill, BYTE fillAlpha) {
    if (radius <= 0.0f || fillAlpha == 0) return;
    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();
    Gdiplus::SolidBrush brush(toGdip(fill, fillAlpha));
    g.FillEllipse(&brush, cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);
}

void strokeCircle(HDC dc, float cx, float cy, float radius, COLORREF stroke, float strokeWidth) {
    if (radius <= 0.0f) return;
    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();
    Gdiplus::Pen pen(toGdip(stroke), strokeWidth);
    g.DrawEllipse(&pen, cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);
}

void drawBrowserTab(HDC dc, const RECT& r, float topRadius, float footRadius,
    COLORREF fill, COLORREF stroke, BYTE strokeAlpha, float strokeWidth,
    float bottomOverlapPx, BYTE fillAlpha) {
    if (fillAlpha == 0) return;
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 4.0f || h <= 4.0f) return;

    const float x0 = static_cast<float>(r.left) + 0.5f;
    const float x1 = static_cast<float>(r.right) - 0.5f;
    const float y0 = static_cast<float>(r.top) + 0.5f;
    const float y1 = static_cast<float>(r.bottom) + (bottomOverlapPx > 0.0f ? 0.5f : -0.5f);
    const float spanX = x1 - x0;
    const float spanY = y1 - y0;
    if (spanX <= 2.0f || spanY <= 2.0f) return;

    const apple::CornerSpec topCs = apple::computeCornerSpec(
        topRadius, spanX * 0.5f, spanY * 0.56f, apple::kCornerSmoothing);
    const float topReach = topCs.active ? topCs.reach : 0.0f;
    const float remY = std::max(0.0f, spanY - topReach);
    const float footMaxReach = std::min(remY, footRadius * (1.0f + apple::kCornerSmoothing));
    const apple::CornerSpec footCs = (footRadius > 0.5f && footMaxReach > 0.5f)
        ? apple::computeCornerSpec(footRadius, footMaxReach, remY, apple::kCornerSmoothing)
        : apple::CornerSpec{};
    const float footReach = footCs.active ? footCs.reach : 0.0f;

    auto appendTabSilhouette = [&](Gdiplus::GraphicsPath& path) {
        path.StartFigure();
        Gdiplus::PointF cur(x0 - footReach, y1);

        auto emitLine = [&](Gdiplus::PointF target) {
            if (std::abs(target.X - cur.X) > 1e-4f || std::abs(target.Y - cur.Y) > 1e-4f) {
                path.AddLine(cur, target);
                cur = target;
            }
        };
        auto emitCorner = [&](const apple::CornerSpec& cs, auto&& mapFn) {
            if (!cs.active) return;
            auto toPt = [&](apple::Point2F p) {
                const apple::Point2F m = mapFn(p);
                return Gdiplus::PointF(m.x, m.y);
            };
            if (cs.hasTransition) {
                const auto& s0 = cs.segs[0];
                const Gdiplus::PointF e0 = toPt(s0.end);
                path.AddBezier(cur, toPt(s0.c1), toPt(s0.c2), e0);
                cur = e0;
            }
            {
                const auto& s1 = cs.segs[1];
                const Gdiplus::PointF e1 = toPt(s1.end);
                path.AddBezier(cur, toPt(s1.c1), toPt(s1.c2), e1);
                cur = e1;
            }
            if (cs.hasTransition) {
                const auto& s2 = cs.segs[2];
                const Gdiplus::PointF e2 = toPt(s2.end);
                path.AddBezier(cur, toPt(s2.c1), toPt(s2.c2), e2);
                cur = e2;
            }
        };

        emitCorner(footCs, [x0, y1](apple::Point2F pt) { return apple::Point2F{x0 - pt.x, y1 - pt.y}; });

        emitLine(Gdiplus::PointF(x0, y0 + topReach));
        emitCorner(topCs, [x0, y0](apple::Point2F pt) { return apple::Point2F{x0 + pt.y, y0 + pt.x}; });

        emitLine(Gdiplus::PointF(x1 - topReach, y0));
        emitCorner(topCs, [x1, y0](apple::Point2F pt) { return apple::Point2F{x1 - pt.x, y0 + pt.y}; });

        emitLine(Gdiplus::PointF(x1, y1 - footReach));
        emitCorner(footCs, [x1, y1](apple::Point2F pt) { return apple::Point2F{x1 + pt.y, y1 - pt.x}; });
    };

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    // Extend the fill downward by bottomOverlapPx to cover the seam beneath an active tab
    // while keeping the rim stroke open along the silhouette (no bottom border line).
    Gdiplus::GraphicsPath fillPath;
    appendTabSilhouette(fillPath);
    if (bottomOverlapPx > 0.0f) {
        const float bridgeY = y1 + bottomOverlapPx;
        fillPath.AddLine(Gdiplus::PointF(x1 + footReach, y1), Gdiplus::PointF(x1 + footReach, bridgeY));
        fillPath.AddLine(Gdiplus::PointF(x1 + footReach, bridgeY), Gdiplus::PointF(x0 - footReach, bridgeY));
    }
    fillPath.CloseFigure();

    Gdiplus::SolidBrush fillBrush(toGdip(fill, fillAlpha));
    g.FillPath(&fillBrush, &fillPath);

    const BYTE effStrokeAlpha = static_cast<BYTE>((static_cast<int>(strokeAlpha) * static_cast<int>(fillAlpha) + 127) / 255);
    if (strokeWidth > 0.0f && effStrokeAlpha > 0) {
        Gdiplus::GraphicsPath outlinePath;
        appendTabSilhouette(outlinePath);
        Gdiplus::Pen rimPen(toGdip(stroke, effStrokeAlpha), strokeWidth);
        rimPen.SetStartCap(Gdiplus::LineCapFlat);
        rimPen.SetEndCap(Gdiplus::LineCapFlat);
        rimPen.SetLineJoin(Gdiplus::LineJoinRound);
        g.DrawPath(&rimPen, &outlinePath);
    }
}

void drawCard(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF outline, bool dark) {
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 2.0f || h <= 2.0f) return;

    const float rad = std::min(radius, std::min(w, h) * 0.5f);
    const float cr = std::max(0.5f, rad - 0.5f);
    const float x0 = static_cast<float>(r.left) + 0.5f;
    const float y0 = static_cast<float>(r.top) + 0.5f;
    const float x1 = static_cast<float>(r.right) - 0.5f;
    const float y1 = static_cast<float>(r.bottom) - 0.5f;
    const apple::CornerSpec cs = apple::computeCornerSpec(cr, (w - 1.0f) * 0.5f, (h - 1.0f) * 0.5f);
    const int pi = std::max(1, static_cast<int>(std::ceil(cs.active ? cs.reach : rad)));
    // Perf: Fast-cross decomposition fills the card interior with 3 axis-aligned rects and only
    // rasterizes 4 small Bezier corner wedges in GDI+, avoiding full-area anti-aliased path fill cost.
    const bool useFastCross = cs.active && (r.right - r.left > pi * 2 + 2) && (r.bottom - r.top > pi * 2 + 2);
    const bool alphaMode = (dc && dc == t_activeDc && t_activeGraphics && t_activeAlphaAware);

    if (alphaMode) {
        ScopedGraphics sg(dc);
        Gdiplus::Graphics& g = sg.get();

        {
            Gdiplus::GraphicsPath shadow;
            buildRoundRectPath(shadow, x0, y0 + 1.0f, w - 1.0f, h - 1.0f, cr);
            Gdiplus::Pen shadowPen(dark
                ? Gdiplus::Color(44, 0, 0, 0)
                : Gdiplus::Color(24, 15, 23, 42), 2.0f);
            g.DrawPath(&shadowPen, &shadow);
        }

        Gdiplus::GraphicsPath cardPath;
        buildRoundRectPath(cardPath, x0, y0, w - 1.0f, h - 1.0f, cr);
        Gdiplus::SolidBrush fillBrush(toGdip(fill));

        if (useFastCross) {
            fillSolid(dc, RECT{r.left + pi, r.top + 1, r.right - pi, r.bottom - 1}, fill);
            fillSolid(dc, RECT{r.left + 1, r.top + pi, r.left + pi, r.bottom - pi}, fill);
            fillSolid(dc, RECT{r.right - pi, r.top + pi, r.right - 1, r.bottom - pi}, fill);

            const float spanX = static_cast<float>((r.right - r.left) - pi * 2);
            const float spanY = static_cast<float>((r.bottom - r.top) - pi * 2);
            g.FillRectangle(&fillBrush, static_cast<float>(r.left + pi), y0, spanX, 1.0f);
            g.FillRectangle(&fillBrush, static_cast<float>(r.left + pi), y1 - 1.0f, spanX, 1.0f);
            g.FillRectangle(&fillBrush, x0, static_cast<float>(r.top + pi), 1.0f, spanY);
            g.FillRectangle(&fillBrush, x1 - 1.0f, static_cast<float>(r.top + pi), 1.0f, spanY);

            const float ow = static_cast<float>(pi) + 0.5f;
            Gdiplus::GraphicsPath wedges;
            addCornerWedge(wedges, cs, ow, [x1, y0](apple::Point2F p) { return apple::Point2F{x1 - p.x, y0 + p.y}; });
            addCornerWedge(wedges, cs, ow, [x1, y1](apple::Point2F p) { return apple::Point2F{x1 - p.y, y1 - p.x}; });
            addCornerWedge(wedges, cs, ow, [x0, y1](apple::Point2F p) { return apple::Point2F{x0 + p.x, y1 - p.y}; });
            addCornerWedge(wedges, cs, ow, [x0, y0](apple::Point2F p) { return apple::Point2F{x0 + p.y, y0 + p.x}; });
            g.FillPath(&fillBrush, &wedges);
        } else {
            g.FillPath(&fillBrush, &cardPath);
        }

        const BYTE rimAlpha = 96;
        const COLORREF rimCol = dark ? blendColor(outline, RGB(255, 255, 255), 0.14f) : outline;
        Gdiplus::Pen rimPen(toGdip(rimCol, rimAlpha), 1.0f);
        g.DrawPath(&rimPen, &cardPath);
        return;
    }

    if (!dark) {
        ScopedGraphics sg(dc);
        Gdiplus::Graphics& g = sg.get();
        Gdiplus::GraphicsPath shadow;
        buildRoundRectPath(shadow, x0, y0 + 1.0f, w - 1.0f, h - 1.0f, cr);
        Gdiplus::Pen shadowPen(Gdiplus::Color(22, 15, 23, 42), 2.0f);
        g.DrawPath(&shadowPen, &shadow);
    }

    if (useFastCross) {
        fillSolid(dc, RECT{r.left + pi, r.top + 1, r.right - pi, r.bottom - 1}, fill);
        fillSolid(dc, RECT{r.left + 1, r.top + pi, r.left + pi, r.bottom - pi}, fill);
        fillSolid(dc, RECT{r.right - pi, r.top + pi, r.right - 1, r.bottom - pi}, fill);
    }

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    Gdiplus::GraphicsPath cardPath;
    buildRoundRectPath(cardPath, x0, y0, w - 1.0f, h - 1.0f, cr);
    Gdiplus::SolidBrush fillBrush(toGdip(fill));

    if (useFastCross) {
        const float spanX = static_cast<float>((r.right - r.left) - pi * 2);
        const float spanY = static_cast<float>((r.bottom - r.top) - pi * 2);
        g.FillRectangle(&fillBrush, static_cast<float>(r.left + pi), y0, spanX, 1.0f);
        g.FillRectangle(&fillBrush, static_cast<float>(r.left + pi), y1 - 1.0f, spanX, 1.0f);
        g.FillRectangle(&fillBrush, x0, static_cast<float>(r.top + pi), 1.0f, spanY);
        g.FillRectangle(&fillBrush, x1 - 1.0f, static_cast<float>(r.top + pi), 1.0f, spanY);

        const float ow = static_cast<float>(pi) + 0.5f;
        Gdiplus::GraphicsPath wedges;
        addCornerWedge(wedges, cs, ow, [x1, y0](apple::Point2F p) { return apple::Point2F{x1 - p.x, y0 + p.y}; });
        addCornerWedge(wedges, cs, ow, [x1, y1](apple::Point2F p) { return apple::Point2F{x1 - p.y, y1 - p.x}; });
        addCornerWedge(wedges, cs, ow, [x0, y1](apple::Point2F p) { return apple::Point2F{x0 + p.x, y1 - p.y}; });
        addCornerWedge(wedges, cs, ow, [x0, y0](apple::Point2F p) { return apple::Point2F{x0 + p.y, y0 + p.x}; });
        g.FillPath(&fillBrush, &wedges);
    } else {
        g.FillPath(&fillBrush, &cardPath);
    }

    const BYTE rimAlpha = dark ? 72 : 90;
    Gdiplus::Pen rimPen(toGdip(outline, rimAlpha), 1.0f);
    g.DrawPath(&rimPen, &cardPath);
}

void drawFloatingSurface(HDC dc, const RECT& r, float radius, COLORREF fill, COLORREF outline, bool dark, int dpi) {
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 2.0f || h <= 2.0f) return;

    const float rad = std::min(radius, std::min(w, h) * 0.5f);
    const float x = static_cast<float>(r.left);
    const float y = static_cast<float>(r.top);
    const float s = static_cast<float>(std::max(96, dpi)) / 96.0f;

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    const struct ShadowLayer {
        float offsetY;
        float spread;
        BYTE alpha;
    } layers[] = {
        {3.0f * s, 2.0f * s, static_cast<BYTE>(dark ? 28 : 9)},
        {1.5f * s, 0.8f * s, static_cast<BYTE>(dark ? 38 : 14)},
        {0.5f * s, 0.0f,     static_cast<BYTE>(dark ? 48 : 18)},
    };
    for (const auto& ly : layers) {
        Gdiplus::GraphicsPath sp;
        buildRoundRectPath(sp, x - ly.spread, y + ly.offsetY - ly.spread * 0.4f,
            w + ly.spread * 2.0f, h + ly.spread * 1.4f, rad + ly.spread);
        Gdiplus::SolidBrush sb(dark
            ? Gdiplus::Color(ly.alpha, 0, 0, 0)
            : Gdiplus::Color(ly.alpha, 15, 23, 42));
        g.FillPath(&sb, &sp);
    }

    const float cr = std::max(0.5f, rad - 0.5f);
    Gdiplus::GraphicsPath cardPath;
    buildRoundRectPath(cardPath, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, cr);
    Gdiplus::SolidBrush fillBrush(toGdip(fill));
    g.FillPath(&fillBrush, &cardPath);

    const BYTE rimAlpha = dark ? 105 : 115;
    Gdiplus::Pen rimPen(toGdip(outline, rimAlpha), 1.0f);
    g.DrawPath(&rimPen, &cardPath);
}

void trimScratchBuffers() {
    t_textScratch.reset();
    t_rotatedTextScratch.reset();
    clearCompanionCjkFonts();
}

// ----------------------------------------------------------------------------
// [SECTION:VECTOR_ICONS] Procedural 24px Vector Icon Rasterizer
// ----------------------------------------------------------------------------

namespace {

// Draws a procedural vector icon mapped from a 24x24 virtual canvas centered in a floating-point rect.
void drawIconGdipF(Gdiplus::Graphics& g, float x, float y, float w, float h, Icon icon, COLORREF color,
    float strokeWidth, BYTE alpha = 255) {
    if (icon == Icon::None || alpha == 0) return;
    const float size = std::min(w, h);
    if (size < 6.0f) return;

    const float ox = x + (w - size) * 0.5f;
    const float oy = y + (h - size) * 0.5f;
    const float s = size / 24.0f;

    auto pt = [ox, oy, s](float gx, float gy) {
        return Gdiplus::PointF(ox + gx * s, oy + gy * s);
    };

    Gdiplus::Pen pen(toGdip(color, alpha), std::max(1.1f, strokeWidth * s));
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    Gdiplus::SolidBrush brush(toGdip(color, alpha));

    // Snaps rectilinear icon edges (FolderOpen, Save, SaveAs) to half-pixel centers for odd strokes
    // and integer coordinates for even strokes so 1px toolbar icons remain sharp at 100%-200% DPI.
    auto makeCrispMetrics = [&]() {
        float crispSw = std::max(1.0f, strokeWidth * 0.835f * s);
        if (std::abs(crispSw - std::round(crispSw)) < 0.14f) {
            crispSw = std::round(crispSw);
        }
        const int corePixels = std::max(1, static_cast<int>(std::floor(crispSw + 0.25f)));
        auto snap = [corePixels](float v) -> float {
            if (corePixels % 2 == 1) return std::round(v - 0.5f) + 0.5f;
            return std::round(v);
        };
        return std::make_pair(crispSw, snap);
    };

    switch (icon) {
    case Icon::Edit: {
        Gdiplus::PointF p1[] = {pt(4.2f, 19.8f), pt(8.6f, 18.8f), pt(19.6f, 7.8f), pt(16.2f, 4.4f), pt(5.2f, 15.4f)};
        g.DrawPolygon(&pen, p1, 5);
        g.DrawLine(&pen, pt(14.2f, 6.4f), pt(17.6f, 9.8f));
        break;
    }
    case Icon::Settings: {
        constexpr float kPi = 3.14159265358979323846f;
        constexpr float kDegToRad = kPi / 180.0f;
        const float cx = ox + 12.0f * s;
        const float cy = oy + 12.0f * s;

        const float rTip = 8.9f * s;
        const float rVal = 0.665f * rTip;
        const float wFlat = 0.105f * rTip;
        const float rCorner = 0.070f * rTip;
        const float flankDeg = 6.5f;
        const float flankRad = flankDeg * kDegToRad;

        const float sinFlank = std::sin(flankRad);
        const float cosFlank = std::cos(flankRad);
        const float sinValley = std::sin((30.0f + flankDeg) * kDegToRad);
        const float cFlank = (rTip - rCorner) * sinFlank + wFlat * cosFlank + rCorner;
        const float rNotch = (rVal * sinValley - cFlank) / (1.0f - sinValley);
        const float dValley = rVal + rNotch;

        const float cornerSweep = 90.0f - flankDeg;
        const float valleySweep = -2.0f * (60.0f - flankDeg);

        Gdiplus::GraphicsPath gear;
        for (int i = 0; i < 6; ++i) {
            const float toothDeg = -90.0f + i * 60.0f;
            const float toothRad = toothDeg * kDegToRad;
            const float ct = std::cos(toothRad);
            const float st = std::sin(toothRad);

            const float ax1 = rTip - rCorner;
            const float bx1 = -wFlat;
            const float c1x = cx + ax1 * ct - bx1 * st;
            const float c1y = cy + ax1 * st + bx1 * ct;
            gear.AddArc(c1x - rCorner, c1y - rCorner, rCorner * 2.0f, rCorner * 2.0f,
                toothDeg - cornerSweep, cornerSweep);

            const float bx2 = wFlat;
            const float c2x = cx + ax1 * ct - bx2 * st;
            const float c2y = cy + ax1 * st + bx2 * ct;
            gear.AddArc(c2x - rCorner, c2y - rCorner, rCorner * 2.0f, rCorner * 2.0f,
                toothDeg, cornerSweep);

            const float valleyDeg = toothDeg + 30.0f;
            const float valleyRad = valleyDeg * kDegToRad;
            const float vcx = cx + dValley * std::cos(valleyRad);
            const float vcy = cy + dValley * std::sin(valleyRad);
            gear.AddArc(vcx - rNotch, vcy - rNotch, rNotch * 2.0f, rNotch * 2.0f,
                toothDeg + cornerSweep + 180.0f, valleySweep);
        }
        gear.CloseFigure();

        Gdiplus::Pen gearPen(toGdip(color, alpha), std::max(1.1f, strokeWidth * 0.76f * s));
        gearPen.SetLineJoin(Gdiplus::LineJoinRound);
        g.DrawPath(&gearPen, &gear);

        const float holeR = 0.258f * rTip;
        g.DrawEllipse(&gearPen, cx - holeR, cy - holeR, holeR * 2.0f, holeR * 2.0f);
        break;
    }
    case Icon::Plus: {
        g.DrawLine(&pen, pt(12, 5), pt(12, 19));
        g.DrawLine(&pen, pt(5, 12), pt(19, 12));
        break;
    }
    case Icon::Minus: {
        g.DrawLine(&pen, pt(5.5f, 12), pt(18.5f, 12));
        break;
    }
    case Icon::FolderOpen: {
        auto [crispSw, snap] = makeCrispMetrics();
        Gdiplus::Pen crispPen(toGdip(color, alpha), crispSw);
        crispPen.SetStartCap(Gdiplus::LineCapFlat);
        crispPen.SetEndCap(Gdiplus::LineCapFlat);
        crispPen.SetLineJoin(Gdiplus::LineJoinMiter);
        crispPen.SetMiterLimit(4.0f);

        const float padX = std::max(1.0f, std::floor(size * 0.03125f));
        const float fx0 = snap(ox + padX + crispSw * 0.5f);
        const float fx1 = snap(ox + size - padX - crispSw * 0.85f);
        const float fw = fx1 - fx0;
        const float fh = std::max(6.0f, std::round(fw * 0.70f));
        const float fy0 = snap(oy + (size - fh) * 0.5f);
        const float fy1 = snap(fy0 + fh);
        const float actualFh = fy1 - fy0;

        const float backY = snap(fy0 + std::max(1.0f, actualFh * 0.10f));
        const float step = std::max(1.0f, backY - fy0);
        const float tabX1 = fx0 + fw * 0.397f;
        const float tabX2 = tabX1 + step;
        const float backX = snap(fx0 + fw * 0.828f);
        const float flapY = snap(fy0 + actualFh * 0.40f);
        const float slantDx = (fy1 - flapY) * 0.5f;
        const float flapLeftX = fx0 + slantDx;
        const float botRightX = fx1 - slantDx;

        Gdiplus::PointF folder[] = {
            {backX, flapY},
            {backX, backY},
            {tabX2, backY},
            {tabX1, fy0},
            {fx0, fy0},
            {fx0, fy1},
            {botRightX, fy1},
            {fx1, flapY},
            {flapLeftX, flapY},
            {fx0, fy1},
        };
        g.DrawLines(&crispPen, folder, 10);
        break;
    }
    case Icon::Save: {
        auto [crispSw, snap] = makeCrispMetrics();
        Gdiplus::Pen crispPen(toGdip(color, alpha), crispSw);
        crispPen.SetStartCap(Gdiplus::LineCapFlat);
        crispPen.SetEndCap(Gdiplus::LineCapFlat);
        crispPen.SetLineJoin(Gdiplus::LineJoinMiter);
        crispPen.SetMiterLimit(4.0f);

        const float pad = std::floor(size * 0.0625f);
        const float x0 = snap(ox + pad + crispSw * 0.5f);
        const float x1 = snap(ox + size - pad - crispSw * 0.5f);
        const float y0 = snap(oy + pad + crispSw * 0.5f);
        const float y1 = snap(oy + size - pad - crispSw * 0.5f);
        const float span = x1 - x0;
        const float bev = std::max(1.5f, std::round(span * 0.16f));

        Gdiplus::PointF body[] = {
            {x0, y0},
            {x1, y0},
            {x1, y1},
            {x0 + bev, y1},
            {x0, y1 - bev},
        };
        g.DrawPolygon(&crispPen, body, 5);

        const float tx0 = snap(x0 + span * 0.20f);
        const float tx1 = x0 + x1 - tx0;
        const float ty1 = snap(y0 + span * 0.40f);
        Gdiplus::PointF topBox[] = {
            {tx0, y0},
            {tx0, ty1},
            {tx1, ty1},
            {tx1, y0},
        };
        g.DrawLines(&crispPen, topBox, 4);

        const float bx0 = snap(x0 + span * 0.28f);
        const float bx1 = x0 + x1 - bx0;
        const float by0 = snap(y0 + span * 0.667f);
        Gdiplus::PointF botBox[] = {
            {bx0, y1},
            {bx0, by0},
            {bx1, by0},
            {bx1, y1},
        };
        g.DrawLines(&crispPen, botBox, 4);
        break;
    }
    case Icon::SaveAs: {
        auto [crispSw, snap] = makeCrispMetrics();
        Gdiplus::Pen crispPen(toGdip(color, alpha), crispSw);
        crispPen.SetStartCap(Gdiplus::LineCapFlat);
        crispPen.SetEndCap(Gdiplus::LineCapFlat);
        crispPen.SetLineJoin(Gdiplus::LineJoinMiter);
        crispPen.SetMiterLimit(4.0f);

        const float pad = std::floor(size * 0.0625f);
        const float x0 = snap(ox + pad + crispSw * 0.5f);
        const float x1 = snap(ox + size - pad - crispSw * 0.5f);
        const float y0 = snap(oy + pad + crispSw * 0.5f);
        const float span = x1 - x0;

        const float fx1 = snap(x0 + span * (14.0f / 15.0f));
        const float fy1 = snap(y0 + span * (14.0f / 15.0f));
        const float fSpan = fx1 - x0;
        const float bev = std::max(1.5f, std::round(fSpan * 0.16f));

        const float bx0 = snap(x0 + fSpan * 0.285f);
        const float by0 = snap(y0 + fSpan * 0.643f);
        const float bxEnd = x0 + fSpan * 0.56f;
        const float rightStopY = y0 + fSpan * 0.285f;

        Gdiplus::PointF floppy[] = {
            {fx1, rightStopY},
            {fx1, y0},
            {x0, y0},
            {x0, fy1 - bev},
            {x0 + bev, fy1},
            {bx0, fy1},
            {bx0, by0},
            {bxEnd, by0},
        };
        g.DrawLines(&crispPen, floppy, 8);

        const float tx0 = snap(x0 + fSpan * 0.214f);
        const float tx1 = x0 + fx1 - tx0;
        const float ty1 = snap(y0 + fSpan * 0.428f);
        const float cut = crispSw * 0.45f;
        Gdiplus::PointF topBox[] = {
            {tx0, y0},
            {tx0, ty1},
            {tx1 - cut, ty1},
            {tx1, ty1 - cut},
            {tx1, y0},
        };
        g.DrawLines(&crispPen, topBox, 5);

        auto pu = [x0, y0, span](float u, float v) {
            return Gdiplus::PointF(x0 + u * span, y0 + v * span);
        };
        const float halfW = 0.062f;
        const float midC = 1.400f;
        const float uCollar = 0.855f;
        const float vCollar = midC - uCollar;
        const float uCap = 0.905f;
        const float vCap = midC - uCap;
        const float uNib = 0.515f;
        const float vNib = midC - uNib;

        const Gdiplus::PointF pTip = pu(0.390f, 0.995f);
        const Gdiplus::PointF pUlNib = pu(uNib - halfW, vNib - halfW);
        const Gdiplus::PointF pLrNib = pu(uNib + halfW, vNib + halfW);
        const Gdiplus::PointF pUlCollar = pu(uCollar - halfW, vCollar - halfW);
        const Gdiplus::PointF pLrCollar = pu(uCollar + halfW, vCollar + halfW);
        const Gdiplus::PointF pUlCap = pu(uCap - halfW, vCap - halfW);
        const Gdiplus::PointF pCapCenter = pu(uCap, vCap);
        const float capR = halfW * 1.41421356f * span;

        const float pencilSw = crispSw + (crispSw < 1.3f ? 0.12f : 0.0f);
        Gdiplus::Pen pencilPen(toGdip(color, alpha), pencilSw);
        pencilPen.SetStartCap(Gdiplus::LineCapFlat);
        pencilPen.SetEndCap(Gdiplus::LineCapFlat);
        pencilPen.SetLineJoin(Gdiplus::LineJoinMiter);
        pencilPen.SetMiterLimit(3.0f);

        Gdiplus::GraphicsPath pencilPath;
        pencilPath.AddLine(pTip, pUlNib);
        pencilPath.AddLine(pUlNib, pUlCap);
        pencilPath.AddArc(pCapCenter.X - capR, pCapCenter.Y - capR, capR * 2.0f, capR * 2.0f, 225.0f, 180.0f);
        pencilPath.AddLine(pLrNib, pTip);
        pencilPath.CloseFigure();
        g.DrawPath(&pencilPen, &pencilPath);

        g.DrawLine(&pencilPen, pUlCollar, pLrCollar);
        g.DrawLine(&pencilPen, pUlNib, pLrNib);
        break;
    }
    case Icon::ViewSplit: {
        Gdiplus::GraphicsPath p;
        buildRoundRectPath(p, ox + 3.5f * s, oy + 4.5f * s, 17.0f * s, 15.0f * s, 3.0f * s);
        g.DrawPath(&pen, &p);
        g.DrawLine(&pen, pt(12, 4.5f), pt(12, 19.5f));
        break;
    }
    case Icon::ViewEditor: {
        Gdiplus::GraphicsPath p;
        buildRoundRectPath(p, ox + 3.5f * s, oy + 4.5f * s, 17.0f * s, 15.0f * s, 3.0f * s);
        g.DrawPath(&pen, &p);
        g.DrawLine(&pen, pt(7, 9), pt(14, 9));
        g.DrawLine(&pen, pt(7, 12.5f), pt(17, 12.5f));
        g.DrawLine(&pen, pt(7, 16), pt(12, 16));
        break;
    }
    case Icon::ViewPreview: {
        constexpr float cx = 10.5f;
        constexpr float cy = 10.5f;
        constexpr float r = 6.0f;
        constexpr float diag = r * 0.70710678f;
        g.DrawEllipse(&pen, ox + (cx - r) * s, oy + (cy - r) * s, (r * 2.0f) * s, (r * 2.0f) * s);
        g.DrawLine(&pen, pt(cx + diag, cy + diag), pt(19.5f, 19.5f));
        break;
    }
    case Icon::Heading1: {
        g.DrawLine(&pen, pt(3.6f, 6.0f), pt(3.6f, 18.0f));
        g.DrawLine(&pen, pt(11.4f, 6.0f), pt(11.4f, 18.0f));
        g.DrawLine(&pen, pt(3.6f, 12.0f), pt(11.4f, 12.0f));
        g.DrawLine(&pen, pt(15.6f, 8.2f), pt(18.2f, 6.0f));
        g.DrawLine(&pen, pt(18.2f, 6.0f), pt(18.2f, 18.0f));
        g.DrawLine(&pen, pt(15.8f, 18.0f), pt(20.4f, 18.0f));
        break;
    }
    case Icon::Heading2: {
        g.DrawLine(&pen, pt(3.4f, 6.0f), pt(3.4f, 18.0f));
        g.DrawLine(&pen, pt(11.0f, 6.0f), pt(11.0f, 18.0f));
        g.DrawLine(&pen, pt(3.4f, 12.0f), pt(11.0f, 12.0f));
        Gdiplus::GraphicsPath digit2;
        digit2.AddArc(ox + 14.4f * s, oy + 6.0f * s, 6.0f * s, 5.8f * s, 195.0f, 200.0f);
        digit2.AddLine(pt(14.4f, 18.0f), pt(20.6f, 18.0f));
        g.DrawPath(&pen, &digit2);
        break;
    }
    case Icon::Bold: {
        Gdiplus::Pen thickPen(toGdip(color, alpha), std::max(1.35f, (strokeWidth + 0.35f) * s));
        thickPen.SetStartCap(Gdiplus::LineCapRound);
        thickPen.SetEndCap(Gdiplus::LineCapRound);
        thickPen.SetLineJoin(Gdiplus::LineJoinRound);
        g.DrawLine(&thickPen, pt(7.2f, 6.0f), pt(7.2f, 18.0f));
        g.DrawLine(&thickPen, pt(7.2f, 6.0f), pt(13.0f, 6.0f));
        g.DrawArc(&thickPen, ox + 10.1f * s, oy + 6.0f * s, 5.8f * s, 5.8f * s, 270.0f, 180.0f);
        g.DrawLine(&thickPen, pt(7.2f, 11.8f), pt(13.6f, 11.8f));
        g.DrawArc(&thickPen, ox + 10.5f * s, oy + 11.8f * s, 6.2f * s, 6.2f * s, 270.0f, 180.0f);
        g.DrawLine(&thickPen, pt(7.2f, 18.0f), pt(13.6f, 18.0f));
        break;
    }
    case Icon::Italic: {
        g.DrawLine(&pen, pt(10.2f, 6.0f), pt(16.6f, 6.0f));
        g.DrawLine(&pen, pt(7.4f, 18.0f), pt(13.8f, 18.0f));
        g.DrawLine(&pen, pt(13.4f, 6.0f), pt(10.6f, 18.0f));
        break;
    }
    case Icon::Code: {
        Gdiplus::PointF left[] = {pt(8.4f, 7.2f), pt(4.0f, 12.0f), pt(8.4f, 16.8f)};
        Gdiplus::PointF right[] = {pt(15.6f, 7.2f), pt(20.0f, 12.0f), pt(15.6f, 16.8f)};
        g.DrawLines(&pen, left, 3);
        g.DrawLines(&pen, right, 3);
        g.DrawLine(&pen, pt(13.4f, 6.2f), pt(10.6f, 17.8f));
        break;
    }
    case Icon::Quote: {
        Gdiplus::GraphicsPath q1, q2;
        buildRoundRectPath(q1, ox + 4.6f * s, oy + 6.4f * s, 5.4f * s, 5.4f * s, 1.6f * s);
        buildRoundRectPath(q2, ox + 14.0f * s, oy + 6.4f * s, 5.4f * s, 5.4f * s, 1.6f * s);
        g.DrawPath(&pen, &q1);
        g.DrawPath(&pen, &q2);
        g.DrawLine(&pen, pt(9.8f, 11.8f), pt(7.8f, 17.4f));
        g.DrawLine(&pen, pt(19.2f, 11.8f), pt(17.2f, 17.4f));
        break;
    }
    case Icon::List: {
        const float r = 1.35f * s;
        const float ys[] = {6.8f, 12.0f, 17.2f};
        for (float y : ys) {
            g.FillEllipse(&brush, ox + 5.0f * s - r, oy + y * s - r, r * 2.0f, r * 2.0f);
            g.DrawLine(&pen, pt(9.2f, y), pt(19.6f, y));
        }
        break;
    }
    case Icon::Link: {
        g.DrawArc(&pen, ox + 3.5f * s, oy + 7.2f * s, 8.0f * s, 9.6f * s, 90.0f, 180.0f);
        g.DrawLine(&pen, pt(7.5f, 7.2f), pt(10.2f, 7.2f));
        g.DrawLine(&pen, pt(7.5f, 16.8f), pt(10.2f, 16.8f));
        g.DrawArc(&pen, ox + 12.5f * s, oy + 7.2f * s, 8.0f * s, 9.6f * s, 270.0f, 180.0f);
        g.DrawLine(&pen, pt(13.8f, 7.2f), pt(16.5f, 7.2f));
        g.DrawLine(&pen, pt(13.8f, 16.8f), pt(16.5f, 16.8f));
        g.DrawLine(&pen, pt(8.6f, 12.0f), pt(15.4f, 12.0f));
        break;
    }
    case Icon::Hr: {
        const BYTE hintAlpha = static_cast<BYTE>((static_cast<int>(alpha) * 42) / 100);
        if (hintAlpha > 0) {
            Gdiplus::Pen hintPen(toGdip(color, hintAlpha), std::max(1.0f, strokeWidth * 0.78f * s));
            hintPen.SetStartCap(Gdiplus::LineCapRound);
            hintPen.SetEndCap(Gdiplus::LineCapRound);
            g.DrawLine(&hintPen, pt(7.0f, 7.2f), pt(17.0f, 7.2f));
            g.DrawLine(&hintPen, pt(7.0f, 16.8f), pt(17.0f, 16.8f));
        }
        g.DrawLine(&pen, pt(4.0f, 12.0f), pt(20.0f, 12.0f));
        break;
    }
    case Icon::Check: {
        Gdiplus::PointF chk[] = {pt(5.5f, 12.5f), pt(10.0f, 17.0f), pt(18.8f, 7.2f)};
        g.DrawLines(&pen, chk, 3);
        break;
    }
    case Icon::Close: {
        g.DrawLine(&pen, pt(6.5f, 6.5f), pt(17.5f, 17.5f));
        g.DrawLine(&pen, pt(17.5f, 6.5f), pt(6.5f, 17.5f));
        break;
    }
    case Icon::Minimize: {
        const auto [crispSw, snap] = makeCrispMetrics();
        Gdiplus::Pen crispPen(toGdip(color, alpha), crispSw);
        crispPen.SetStartCap(Gdiplus::LineCapRound);
        crispPen.SetEndCap(Gdiplus::LineCapRound);
        const float y = snap(oy + 12.0f * s);
        const float x0 = snap(ox + 6.0f * s);
        const float x1 = snap(ox + 18.0f * s);
        g.DrawLine(&crispPen, x0, y, x1, y);
        break;
    }
    case Icon::Maximize: {
        const auto [crispSw, snap] = makeCrispMetrics();
        Gdiplus::Pen crispPen(toGdip(color, alpha), crispSw);
        crispPen.SetLineJoin(Gdiplus::LineJoinRound);
        const float x0 = snap(ox + 6.0f * s);
        const float y0 = snap(oy + 6.0f * s);
        const float x1 = snap(ox + 18.0f * s);
        const float y1 = snap(oy + 18.0f * s);
        Gdiplus::GraphicsPath p;
        buildRoundRectPath(p, x0, y0, std::max(2.0f, x1 - x0), std::max(2.0f, y1 - y0), std::max(1.2f, 2.0f * s));
        g.DrawPath(&crispPen, &p);
        break;
    }
    case Icon::Restore: {
        const auto [crispSw, snap] = makeCrispMetrics();
        Gdiplus::Pen crispPen(toGdip(color, alpha), crispSw);
        crispPen.SetStartCap(Gdiplus::LineCapRound);
        crispPen.SetEndCap(Gdiplus::LineCapRound);
        crispPen.SetLineJoin(Gdiplus::LineJoinRound);
        const float fx0 = snap(ox + 5.5f * s);
        const float fy0 = snap(oy + 8.0f * s);
        const float fx1 = snap(ox + 16.0f * s);
        const float fy1 = snap(oy + 18.5f * s);
        const float rFront = std::max(1.1f, 1.8f * s);
        Gdiplus::GraphicsPath front;
        buildRoundRectPath(front, fx0, fy0, std::max(2.0f, fx1 - fx0), std::max(2.0f, fy1 - fy0), rFront);
        g.DrawPath(&crispPen, &front);

        const float bx0 = snap(ox + 8.5f * s);
        const float by0 = snap(oy + 5.5f * s);
        const float bx1 = snap(ox + 18.5f * s);
        const float by1 = snap(oy + 15.5f * s);
        const float rBack = std::min(std::max(1.1f, 1.8f * s), std::min(bx1 - bx0, by1 - by0) * 0.4f);
        Gdiplus::GraphicsPath back;
        back.AddLine(bx0, fy0, bx0, by0 + rBack);
        back.AddArc(bx0, by0, rBack * 2.0f, rBack * 2.0f, 180.0f, 90.0f);
        back.AddLine(bx0 + rBack, by0, bx1 - rBack, by0);
        back.AddArc(bx1 - rBack * 2.0f, by0, rBack * 2.0f, rBack * 2.0f, 270.0f, 90.0f);
        back.AddLine(bx1, by0 + rBack, bx1, by1 - rBack);
        back.AddArc(bx1 - rBack * 2.0f, by1 - rBack * 2.0f, rBack * 2.0f, rBack * 2.0f, 0.0f, 90.0f);
        back.AddLine(bx1 - rBack, by1, fx1, by1);
        g.DrawPath(&crispPen, &back);
        break;
    }
    case Icon::WrapText: {
        g.DrawLine(&pen, pt(4, 7), pt(20, 7));
        g.DrawLine(&pen, pt(4, 12), pt(16.5f, 12));
        g.DrawArc(&pen, ox + 13.5f * s, oy + 12.0f * s, 6.0f * s, 5.5f * s, 270.0f, 180.0f);
        g.DrawLine(&pen, pt(16.5f, 17.5f), pt(12.5f, 17.5f));
        Gdiplus::PointF arrow[] = {pt(14.5f, 15.5f), pt(12.2f, 17.5f), pt(14.5f, 19.5f)};
        g.DrawLines(&pen, arrow, 3);
        g.DrawLine(&pen, pt(4, 17.5f), pt(8.5f, 17.5f));
        break;
    }
    case Icon::SyncScroll: {
        Gdiplus::PointF up[] = {pt(8.5f, 8.5f), pt(12, 4.8f), pt(15.5f, 8.5f)};
        Gdiplus::PointF down[] = {pt(8.5f, 15.5f), pt(12, 19.2f), pt(15.5f, 15.5f)};
        g.DrawLines(&pen, up, 3);
        g.DrawLines(&pen, down, 3);
        g.DrawLine(&pen, pt(12, 5.5f), pt(12, 18.5f));
        break;
    }
    case Icon::Palette: {
        g.DrawArc(&pen, ox + 3.5f * s, oy + 3.5f * s, 17.0f * s, 17.0f * s, 90.0f, 270.0f);
        g.DrawArc(&pen, ox + 12.5f * s, oy + 12.5f * s, 8.0f * s, 8.0f * s, 180.0f, 90.0f);
        const float dr = 1.3f * s;
        g.FillEllipse(&brush, ox + 8.5f * s - dr, oy + 9.0f * s - dr, dr * 2.0f, dr * 2.0f);
        g.FillEllipse(&brush, ox + 12.5f * s - dr, oy + 7.5f * s - dr, dr * 2.0f, dr * 2.0f);
        g.FillEllipse(&brush, ox + 16.2f * s - dr, oy + 9.8f * s - dr, dr * 2.0f, dr * 2.0f);
        g.FillEllipse(&brush, ox + 7.8f * s - dr, oy + 13.5f * s - dr, dr * 2.0f, dr * 2.0f);
        break;
    }
    case Icon::DarkMode: {
        Gdiplus::GraphicsPath moon;
        moon.AddArc(ox + 4.5f * s, oy + 4.5f * s, 15.0f * s, 15.0f * s, 40.0f, 255.0f);
        g.DrawPath(&pen, &moon);
        g.DrawArc(&pen, ox + 8.5f * s, oy + 3.5f * s, 12.0f * s, 12.0f * s, 95.0f, 145.0f);
        break;
    }
    case Icon::LightMode: {
        const float cx = ox + 12.0f * s;
        const float cy = oy + 12.0f * s;
        const float r = 4.2f * s;
        g.DrawEllipse(&pen, cx - r, cy - r, r * 2.0f, r * 2.0f);
        for (int i = 0; i < 8; ++i) {
            const float ang = i * 3.14159265f / 4.0f;
            g.DrawLine(&pen, cx + std::cos(ang) * 6.8f * s, cy + std::sin(ang) * 6.8f * s,
                cx + std::cos(ang) * 9.0f * s, cy + std::sin(ang) * 9.0f * s);
        }
        break;
    }
    case Icon::TextSize: {
        g.DrawLine(&pen, pt(4.5f, 7.0f), pt(15.5f, 7.0f));
        g.DrawLine(&pen, pt(10.0f, 7.0f), pt(10.0f, 18.5f));
        g.DrawLine(&pen, pt(14.5f, 12.0f), pt(20.5f, 12.0f));
        g.DrawLine(&pen, pt(17.5f, 12.0f), pt(17.5f, 18.5f));
        break;
    }
    case Icon::Info: {
        const float cx = ox + 12.0f * s;
        const float cy = oy + 12.0f * s;
        const float r = 8.2f * s;
        g.DrawEllipse(&pen, cx - r, cy - r, r * 2.0f, r * 2.0f);
        g.DrawLine(&pen, pt(12, 11.2f), pt(12, 16.0f));
        const float dr = 1.1f * s;
        g.FillEllipse(&brush, cx - dr, oy + 8.0f * s - dr, dr * 2.0f, dr * 2.0f);
        break;
    }
    case Icon::Document: {
        Gdiplus::PointF doc[] = {pt(6, 3.8f), pt(14, 3.8f), pt(18.5f, 8.3f), pt(18.5f, 20.2f), pt(6, 20.2f)};
        g.DrawPolygon(&pen, doc, 5);
        g.DrawLine(&pen, pt(14, 3.8f), pt(14, 8.3f));
        g.DrawLine(&pen, pt(14, 8.3f), pt(18.5f, 8.3f));
        g.DrawLine(&pen, pt(9, 12.5f), pt(15.5f, 12.5f));
        g.DrawLine(&pen, pt(9, 16.0f), pt(14.0f, 16.0f));
        break;
    }
    case Icon::ChevronLeft: {
        Gdiplus::PointF chev[] = {pt(14.5f, 6.5f), pt(9.0f, 12.0f), pt(14.5f, 17.5f)};
        g.DrawLines(&pen, chev, 3);
        break;
    }
    case Icon::ChevronRight: {
        Gdiplus::PointF chev[] = {pt(9.5f, 6.5f), pt(15.0f, 12.0f), pt(9.5f, 17.5f)};
        g.DrawLines(&pen, chev, 3);
        break;
    }
    case Icon::ChevronDown: {
        Gdiplus::PointF chev[] = {pt(6.5f, 9.2f), pt(12.0f, 14.8f), pt(17.5f, 9.2f)};
        g.DrawLines(&pen, chev, 3);
        break;
    }
    case Icon::ChevronUp: {
        Gdiplus::PointF chev[] = {pt(6.5f, 14.8f), pt(12.0f, 9.2f), pt(17.5f, 14.8f)};
        g.DrawLines(&pen, chev, 3);
        break;
    }
    case Icon::MoreHoriz: {
        const float r = 1.55f * s;
        const float xs[] = {6.0f, 12.0f, 18.0f};
        for (float x : xs) {
            g.FillEllipse(&brush, ox + x * s - r, oy + 12.0f * s - r, r * 2.0f, r * 2.0f);
        }
        break;
    }
    case Icon::Reset: {
        g.DrawArc(&pen, ox + 5.2f * s, oy + 5.2f * s, 13.6f * s, 13.6f * s, -155.0f, 300.0f);
        Gdiplus::PointF head[] = {pt(5.2f, 5.8f), pt(5.4f, 10.2f), pt(9.8f, 9.6f)};
        g.DrawLines(&pen, head, 3);
        break;
    }
    default:
        break;
    }
}

void drawIconGdip(Gdiplus::Graphics& g, const RECT& bounds, Icon icon, COLORREF color, float strokeWidth,
    BYTE alpha = 255) {
    drawIconGdipF(g,
        static_cast<float>(bounds.left), static_cast<float>(bounds.top),
        static_cast<float>(bounds.right - bounds.left),
        static_cast<float>(bounds.bottom - bounds.top),
        icon, color, strokeWidth, alpha);
}

}

void drawIcon(HDC dc, const RECT& bounds, Icon icon, COLORREF color, float strokeWidth, BYTE alpha) {
    if (icon == Icon::None || alpha == 0) return;
    ScopedGraphics sg(dc);
    drawIconGdip(sg.get(), bounds, icon, color, strokeWidth, alpha);
}

void drawIconF(HDC dc, float x, float y, float w, float h, Icon icon, COLORREF color, float strokeWidth, BYTE alpha) {
    if (icon == Icon::None || alpha == 0) return;
    ScopedGraphics sg(dc);
    drawIconGdipF(sg.get(), x, y, w, h, icon, color, strokeWidth, alpha);
}

// ----------------------------------------------------------------------------
// [SECTION:TEXT_RENDERING] Alpha-Aware Text Rasterization and Mixed-Script Measurement
// ----------------------------------------------------------------------------

void drawText(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, HFONT font, UINT format, bool useUiMixedFonts) {
    drawTextAlpha(dc, r, text, color, 255, font, format, useUiMixedFonts);
}

void drawTextAlpha(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, BYTE alpha, HFONT font,
    UINT format, bool useUiMixedFonts) {
    if (text.empty() || alpha == 0) return;
    // Win32: GDI DrawTextW/ExtTextOutW clears the destination alpha byte to 0x00 on 32bpp DIBs,
    // which makes text invisible on layered/PARGB surfaces; rasterize onto a contrasting scratch DIB
    // and extract BT.601 luminance into premultiplied alpha whenever alpha < 255 or t_activeAlphaAware is true.
    if (alpha < 255 || (dc && dc == t_activeDc && t_activeAlphaAware)) {
        const int rw = static_cast<int>(r.right - r.left);
        const int rh = static_cast<int>(r.bottom - r.top);
        if (rw <= 0 || rh <= 0) return;
        RECT clipBox{};
        if (GetClipBox(dc, &clipBox) == NULLREGION) return;
        if (r.right <= clipBox.left || r.left >= clipBox.right ||
            r.bottom <= clipBox.top || r.top >= clipBox.bottom) {
            return;
        }
        if (t_textScratch.ensure(dc, rw, rh)) {
            HDC sdc = t_textScratch.dc();
            uint32_t* pixels = t_textScratch.pixels();
            const int stride = t_textScratch.stride();

            const uint32_t cr = GetRValue(color);
            const uint32_t cg = GetGValue(color);
            const uint32_t cb = GetBValue(color);
            // Match ClearType gamma polarity: dark glyphs render black-on-white; light glyphs render white-on-black.
            const bool darkText = (299u * cr + 587u * cg + 114u * cb) < 128000u;
            const uint32_t bgFill = darkText ? 0x00FFFFFFu : 0x00000000u;

            for (int row = 0; row < rh; ++row) {
                std::fill_n(pixels + static_cast<size_t>(row) * static_cast<size_t>(stride), rw, bgFill);
            }

            SetTextColor(sdc, darkText ? RGB(0, 0, 0) : RGB(255, 255, 255));
            SetBkMode(sdc, TRANSPARENT);
            RECT localRc{0, 0, rw, rh};
            drawTextInternal(sdc, localRc, text, font, format, useUiMixedFonts);
            GdiFlush();

            // Perf: Composite directly into the active CachedBuffer DIB when unclipped, skipping an extra GdiAlphaBlend pass.
            if (dc == t_activeDc && t_activeBuffer && t_activeClipDepth == 0 && t_activeBuffer->canDirectPixelWrite()) {
                t_activeBuffer->blendTextScratch(r, rw, rh, pixels, stride, color, alpha, darkText, bgFill);
                return;
            }
            for (int row = 0; row < rh; ++row) {
                uint32_t* pxRow = pixels + static_cast<size_t>(row) * static_cast<size_t>(stride);
                for (int col = 0; col < rw; ++col) {
                    const uint32_t v = pxRow[col] & 0x00FFFFFFu;
                    if (v == bgFill) {
                        pxRow[col] = 0u;
                        continue;
                    }
                    const uint32_t b = v & 0xFFu;
                    const uint32_t g = (v >> 8) & 0xFFu;
                    const uint32_t rr = (v >> 16) & 0xFFu;
                    const uint32_t luma = (77u * rr + 150u * g + 29u * b + 128u) >> 8;
                    const uint32_t a = darkText ? (255u - luma) : luma;
                    if (a == 0u) {
                        pxRow[col] = 0u;
                    } else if (a == 255u) {
                        pxRow[col] = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
                    } else {
                        const uint32_t pr = (cr * a + 127u) / 255u;
                        const uint32_t pg = (cg * a + 127u) / 255u;
                        const uint32_t pb = (cb * a + 127u) / 255u;
                        pxRow[col] = (a << 24) | (pr << 16) | (pg << 8) | pb;
                    }
                }
            }

            BLENDFUNCTION bf{};
            bf.BlendOp = AC_SRC_OVER;
            bf.BlendFlags = 0;
            bf.SourceConstantAlpha = alpha;
            bf.AlphaFormat = AC_SRC_ALPHA;
            GdiAlphaBlend(dc, r.left, r.top, rw, rh, sdc, 0, 0, rw, rh, bf);
            GdiFlush();
            return;
        }
    }
    SetTextColor(dc, color);
    SetBkMode(dc, TRANSPARENT);
    drawTextInternal(dc, r, text, font, format, useUiMixedFonts);
    if (dc && dc == t_activeDc && t_activeBuffer) {
        t_activeBuffer->markGdiDirty();
    }
}

void drawTextRotated90CWAlpha(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, BYTE alpha, HFONT font,
    UINT format, bool useUiMixedFonts) {
    if (text.empty() || alpha == 0 || !dc) return;
    const int rw = static_cast<int>(r.right - r.left);
    const int rh = static_cast<int>(r.bottom - r.top);
    if (rw <= 0 || rh <= 0) return;

    RECT clipBox{};
    if (GetClipBox(dc, &clipBox) == NULLREGION) return;
    if (r.right <= clipBox.left || r.left >= clipBox.right ||
        r.bottom <= clipBox.top || r.top >= clipBox.bottom) {
        return;
    }

    const int srcW = rh;
    const int srcH = rw;
    if (!t_textScratch.ensure(dc, srcW, srcH) || !t_rotatedTextScratch.ensure(dc, rw, rh)) return;

    HDC sdc = t_textScratch.dc();
    uint32_t* srcPixels = t_textScratch.pixels();
    const int srcStride = t_textScratch.stride();

    const uint32_t cr = GetRValue(color);
    const uint32_t cg = GetGValue(color);
    const uint32_t cb = GetBValue(color);
    const bool darkText = (299u * cr + 587u * cg + 114u * cb) < 128000u;
    const uint32_t bgFill = darkText ? 0x00FFFFFFu : 0x00000000u;

    for (int row = 0; row < srcH; ++row) {
        std::fill_n(srcPixels + static_cast<size_t>(row) * static_cast<size_t>(srcStride), srcW, bgFill);
    }

    SetTextColor(sdc, darkText ? RGB(0, 0, 0) : RGB(255, 255, 255));
    SetBkMode(sdc, TRANSPARENT);
    RECT localRc{0, 0, srcW, srcH};
    drawTextInternal(sdc, localRc, text, font, format, useUiMixedFonts);
    GdiFlush();

    uint32_t* dstPixels = t_rotatedTextScratch.pixels();
    const int dstStride = t_rotatedTextScratch.stride();
    for (int sy = 0; sy < srcH; ++sy) {
        const uint32_t* srcRow = srcPixels + static_cast<size_t>(sy) * static_cast<size_t>(srcStride);
        const int dx = srcH - 1 - sy;
        for (int sx = 0; sx < srcW; ++sx) {
            const uint32_t v = srcRow[sx] & 0x00FFFFFFu;
            uint32_t outPx = 0u;
            if (v != bgFill) {
                const uint32_t b = v & 0xFFu;
                const uint32_t g = (v >> 8) & 0xFFu;
                const uint32_t rr = (v >> 16) & 0xFFu;
                const uint32_t luma = (77u * rr + 150u * g + 29u * b + 128u) >> 8;
                const uint32_t a = darkText ? (255u - luma) : luma;
                if (a == 255u) {
                    outPx = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
                } else if (a > 0u) {
                    const uint32_t pr = (cr * a + 127u) / 255u;
                    const uint32_t pg = (cg * a + 127u) / 255u;
                    const uint32_t pb = (cb * a + 127u) / 255u;
                    outPx = (a << 24) | (pr << 16) | (pg << 8) | pb;
                }
            }
            dstPixels[static_cast<size_t>(sx) * static_cast<size_t>(dstStride) + static_cast<size_t>(dx)] = outPx;
        }
    }

    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = alpha;
    bf.AlphaFormat = AC_SRC_ALPHA;
    GdiAlphaBlend(dc, r.left, r.top, rw, rh, t_rotatedTextScratch.dc(), 0, 0, rw, rh, bf);
    GdiFlush();
    if (dc == t_activeDc && t_activeBuffer) {
        t_activeBuffer->markGdiDirty();
    }
}

int measureTextWidth(HDC dc, std::wstring_view text, HFONT font, bool useUiMixedFonts) {
    if (text.empty()) return 0;
    if (!useUiMixedFonts || !hasDistinctGlobalUiFonts()) {
        const auto old = SelectObject(dc, font);
        SIZE sz{};
        GetTextExtentPoint32W(dc, text.data(), static_cast<int>(text.size()), &sz);
        SelectObject(dc, old);
        return sz.cx;
    }
    const auto runs = splitScriptFontRuns(text);
    if (runs.empty()) return 0;
    HFONT cjkFont = getCompanionCjkFont(font);
    const auto old = SelectObject(dc, font);
    int total = 0;
    for (const auto& run : runs) {
        SelectObject(dc, run.isCjk ? cjkFont : font);
        SIZE sz{};
        GetTextExtentPoint32W(dc, text.data() + run.start, static_cast<int>(run.length), &sz);
        total += sz.cx;
    }
    SelectObject(dc, old);
    return total;
}

int computeUniformButtonWidth(HDC dc, const std::vector<std::wstring_view>& labels, HFONT font,
    int dpi, int availableWidth, int gapPx, int minWidthDp, int horizPadDp) {
    const int minW = dpiScale(minWidthDp, dpi);
    const int padW = dpiScale(horizPadDp, dpi);
    const int fallbackTextW = dpiScale(52, dpi);
    int sharedW = minW;
    int count = 0;
    for (std::wstring_view lbl : labels) {
        if (lbl.empty()) continue;
        ++count;
        const int tw = (dc && font) ? measureTextWidth(dc, lbl, font) : fallbackTextW;
        sharedW = std::max(sharedW, tw + padW);
    }
    if (count > 0 && availableWidth > 0) {
        const int maxPerBtn = std::max(dpiScale(64, dpi),
            (availableWidth - std::max(0, gapPx) * (count - 1)) / count);
        sharedW = std::min(sharedW, maxPerBtn);
    }
    return sharedW;
}

int measureTextHeight(HDC dc, std::wstring_view text, HFONT font, bool useUiMixedFonts) {
    if (text.empty()) return 0;
    if (!useUiMixedFonts || !hasDistinctGlobalUiFonts()) {
        const auto old = SelectObject(dc, font);
        SIZE sz{};
        GetTextExtentPoint32W(dc, text.data(), static_cast<int>(text.size()), &sz);
        SelectObject(dc, old);
        return sz.cy;
    }
    const auto runs = splitScriptFontRuns(text);
    if (runs.empty()) return 0;
    HFONT cjkFont = getCompanionCjkFont(font);
    const auto old = SelectObject(dc, font);
    int tallest = 0;
    for (const auto& run : runs) {
        SelectObject(dc, run.isCjk ? cjkFont : font);
        SIZE sz{};
        GetTextExtentPoint32W(dc, text.data() + run.start, static_cast<int>(run.length), &sz);
        tallest = std::max(tallest, static_cast<int>(sz.cy));
    }
    SelectObject(dc, old);
    return tallest;
}

namespace {

struct HorizontalInsets {
    float left = 0.0f;
    float right = 0.0f;
};

HorizontalInsets iconVisualHorizontalInsetsPx(Icon icon, float size, float strokeWidth) {
    if (icon == Icon::None || size <= 0.0f) return {};
    float minX = 4.0f, maxX = 20.0f, strokeScale = 1.0f;
    switch (icon) {
    case Icon::Check:       minX = 5.5f;  maxX = 18.8f; break;
    case Icon::ViewSplit:
    case Icon::ViewEditor:  minX = 3.5f;  maxX = 20.5f; break;
    case Icon::ViewPreview: minX = 4.5f;  maxX = 19.5f; break;
    case Icon::Edit:        minX = 4.2f;  maxX = 19.6f; break;
    case Icon::Settings:    minX = 3.74f; maxX = 20.26f; strokeScale = 0.76f; break;
    default: break;
    }
    const float s = size / 24.0f;
    const float halfPen = std::max(1.1f, strokeWidth * strokeScale * s) * 0.5f;
    const float maxInset = size * 0.45f;
    return {
        std::clamp(minX * s - halfPen, 0.0f, maxInset),
        std::clamp((24.0f - maxX) * s - halfPen, 0.0f, maxInset),
    };
}

bool isUtf16Surrogate(wchar_t ch) {
    return ch >= 0xD800 && ch <= 0xDFFF;
}

HFONT fontForOpticalChar(std::wstring_view label, size_t index, HFONT font, bool useUiMixedFonts) {
    if (!useUiMixedFonts || !hasDistinctGlobalUiFonts()) return font;
    const auto runs = splitScriptFontRuns(label);
    for (const auto& run : runs) {
        if (index >= run.start && index < static_cast<size_t>(run.start) + run.length) {
            return run.isCjk ? getCompanionCjkFont(font) : font;
        }
    }
    return font;
}

float queryGlyphEdgeBearing(HDC dc, wchar_t ch, HFONT font, bool leading, float maxBearing) {
    const HGDIOBJ old = SelectObject(dc, font);
    WORD gid = 0;
    const DWORD n = GetGlyphIndicesW(dc, &ch, 1, &gid, GGI_MARK_NONEXISTING_GLYPHS);
    float bearing = 0.0f;
    if (n != GDI_ERROR && gid != 0xFFFF) {
        ABC abc{};
        if (GetCharABCWidthsW(dc, static_cast<UINT>(ch), static_cast<UINT>(ch), &abc) && abc.abcB > 0) {
            bearing = static_cast<float>(leading ? abc.abcA : abc.abcC);
        }
    }
    if (old) SelectObject(dc, old);
    return std::clamp(bearing, 0.0f, maxBearing);
}

HorizontalInsets measureTextEdgeBearings(HDC dc, std::wstring_view label, HFONT font, int textWidth,
    bool useUiMixedFonts) {
    HorizontalInsets out{};
    if (!dc || !font || label.empty() || textWidth <= 0) return out;

    size_t first = 0;
    while (first < label.size() && isUtf16Surrogate(label[first])) ++first;
    if (first >= label.size()) return out;

    size_t last = label.size() - 1;
    while (last > first && isUtf16Surrogate(label[last])) --last;
    if (isUtf16Surrogate(label[last])) return out;

    const float maxBearing = 0.25f * static_cast<float>(textWidth);
    out.left = queryGlyphEdgeBearing(dc, label[first],
        fontForOpticalChar(label, first, font, useUiMixedFonts), true, maxBearing);
    out.right = queryGlyphEdgeBearing(dc, label[last],
        fontForOpticalChar(label, last, font, useUiMixedFonts), false, maxBearing);
    return out;
}

} // namespace

OpticalIconLabelLayout computeOpticalIconLabelLayout(
    HDC dc, const RECT& container, std::wstring_view label, HFONT font,
    Icon icon, float iconSize, float gap, float iconStrokeWidth,
    float iconWeight, int minEdgePadPx,
    int premeasuredTextW, bool useUiMixedFonts) {
    const float W = static_cast<float>(container.right - container.left);
    const bool hasLabel = !label.empty();
    const bool hasIcon = (icon != Icon::None);
    const float wIcon = hasIcon ? std::clamp(iconWeight, 0.0f, 1.0f) : 0.0f;
    const int textW = hasLabel
        ? (premeasuredTextW >= 0 ? premeasuredTextW : measureTextWidth(dc, label, font, useUiMixedFonts))
        : 0;

    const HorizontalInsets iconIn = hasIcon
        ? iconVisualHorizontalInsetsPx(icon, iconSize, iconStrokeWidth) : HorizontalInsets{};
    const HorizontalInsets textIn = hasLabel
        ? measureTextEdgeBearings(dc, label, font, textW, useUiMixedFonts) : HorizontalInsets{};

    const float slotW = hasIcon
        ? (hasLabel ? (iconSize + gap) * wIcon : iconSize)
        : 0.0f;
    const float totalW = slotW + static_cast<float>(textW);
    const float leftInset = hasLabel
        ? (textIn.left * (1.0f - wIcon) + iconIn.left * wIcon)
        : (iconIn.left * wIcon);
    const float rightInset = hasLabel ? textIn.right : (iconIn.right * wIcon);
    const float visualW = std::max(0.0f, totalW - leftInset - rightInset);

    float startX = static_cast<float>(container.left);
    bool needsEllipsis = false;
    if (visualW <= W) {
        const float visLeft = static_cast<float>(container.left) + (W - visualW) * 0.5f;
        startX = visLeft - leftInset;
    } else {
        const float effPad = std::min(static_cast<float>(minEdgePadPx), W * 0.1f);
        startX = static_cast<float>(container.left) + effPad - leftInset;
        needsEllipsis = hasLabel;
    }
    const float iconCenterX = hasIcon
        ? (startX + iconSize * 0.5f * (hasLabel ? wIcon : 1.0f))
        : startX;
    const int textLeft = static_cast<int>(std::lround(startX + slotW));
    const int textRight = needsEllipsis
        ? std::max(textLeft, static_cast<int>(container.right) - minEdgePadPx)
        : static_cast<int>(container.right);
    return {startX, slotW, iconCenterX, textLeft, textRight, needsEllipsis};
}

// ----------------------------------------------------------------------------
// [SECTION:MATERIAL_CONTROLS] Material You Buttons, FAB, Switch, Segmented Control, Swatch, and Snackbar
// ----------------------------------------------------------------------------

void drawPillButton(HDC dc, const RECT& r, std::wstring_view label, Icon icon, ButtonVariant variant,
    bool hovered, bool pressed, bool focused, const MaterialPalette& p, HFONT font, int dpi, float cornerRadius) {
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 1.0f || h <= 1.0f) return;
    const float hDp = h * 96.0f / static_cast<float>(std::max(96, dpi));
    const float defaultRadius = dpiScaleF(
        hDp <= 31.0f ? apple::kButtonCompactRadiusDp : apple::kButtonRadiusDp, dpi);
    const float radius = std::min((cornerRadius >= 0.0f) ? cornerRadius : defaultRadius, std::min(w, h) * 0.5f);

    COLORREF bg = p.cardBg;
    COLORREF fg = p.onSurface;
    COLORREF stroke = p.outline;
    bool hasFill = true;
    bool hasStroke = false;

    switch (variant) {
    case ButtonVariant::Filled:
        bg = p.primary;
        fg = p.onPrimary;
        break;
    case ButtonVariant::Tonal:
        bg = p.secondaryContainer;
        fg = p.onSecondaryContainer;
        break;
    case ButtonVariant::Outlined:
        hasFill = false;
        hasStroke = true;
        fg = p.onSurface;
        stroke = p.outlineVariant;
        break;
    case ButtonVariant::Text:
        hasFill = false;
        fg = p.primary;
        break;
    case ButtonVariant::Danger:
        bg = p.errorContainer;
        fg = p.onErrorContainer;
        break;
    }

    const int iconSz = dpiScale(16, dpi);
    const int gap = (!label.empty() && icon != Icon::None) ? dpiScale(6, dpi) : 0;
    const auto ly = computeOpticalIconLabelLayout(
        dc, r, label, font, icon, static_cast<float>(iconSz), static_cast<float>(gap),
        1.8f, 1.0f, dpiScale(4, dpi));
    const float cy = (static_cast<float>(r.top) + static_cast<float>(r.bottom)) * 0.5f;

    {
        ScopedGraphics sg(dc);
        Gdiplus::Graphics& g = sg.get();

        const float stateAlpha = pressed ? 0.14f : (hovered ? 0.08f : 0.0f);
        const bool drawBg = hasFill || stateAlpha > 0.0f;
        const bool drawRim = hasStroke || focused;

        if (drawBg || drawRim) {
            const float strokeW = focused ? 1.5f : 1.0f;
            const float half = drawRim ? strokeW * 0.5f : 0.0f;
            Gdiplus::GraphicsPath path;
            buildRoundRectPath(path, static_cast<float>(r.left) + half, static_cast<float>(r.top) + half,
                w - half * 2.0f, h - half * 2.0f, std::max(0.0f, radius - half));
            if (drawBg) {
                const COLORREF fill = hasFill
                    ? (stateAlpha > 0.0f ? blendColor(bg, fg, stateAlpha) : bg)
                    : blendColor(p.canvasBg, fg, stateAlpha);
                Gdiplus::SolidBrush brush(toGdip(fill));
                g.FillPath(&brush, &path);
            }
            if (drawRim) {
                const COLORREF rim = focused ? p.primary : stroke;
                Gdiplus::Pen pen(toGdip(rim), strokeW);
                g.DrawPath(&pen, &path);
            }
        }

        if (icon != Icon::None) {
            drawIconGdipF(g, ly.iconCenterX - static_cast<float>(iconSz) * 0.5f,
                cy - static_cast<float>(iconSz) * 0.5f,
                static_cast<float>(iconSz), static_cast<float>(iconSz), icon, fg, 1.8f);
        }
    }

    if (!label.empty()) {
        RECT textRect{ly.textLeft, r.top, ly.textRight, r.bottom};
        UINT fmt = DT_LEFT | DT_SINGLELINE | DT_VCENTER;
        if (ly.needsEllipsis) fmt |= DT_END_ELLIPSIS;
        drawText(dc, textRect, label, fg, font, fmt);
    }
}

void drawFab(HDC dc, const RECT& r, Icon icon, bool hovered, bool pressed, const MaterialPalette& p, int dpi,
    float cornerRadius) {
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 1.0f || h <= 1.0f) return;
    const float defaultRadius = std::round(std::min(w, h) * 0.25f);
    const float radius = std::min((cornerRadius >= 0.0f) ? cornerRadius : defaultRadius, std::min(w, h) * 0.5f);
    const bool embeddedInIsland = (cornerRadius >= 0.0f);
    const float stateAlpha = pressed ? 0.14f : (hovered ? 0.08f : 0.0f);
    const COLORREF bg = stateAlpha > 0.0f
        ? blendColor(p.primaryContainer, p.onPrimaryContainer, stateAlpha)
        : p.primaryContainer;

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    if (!p.dark && !embeddedInIsland) {
        Gdiplus::GraphicsPath sh;
        buildRoundRectPath(sh, static_cast<float>(r.left), static_cast<float>(r.top) + 2.0f, w, h, radius);
        Gdiplus::SolidBrush sb(Gdiplus::Color(hovered ? 30 : 20, 15, 23, 42));
        g.FillPath(&sb, &sh);
    }

    Gdiplus::GraphicsPath body;
    buildRoundRectPath(body, static_cast<float>(r.left), static_cast<float>(r.top), w, h, radius);
    Gdiplus::SolidBrush fillB(toGdip(bg));
    g.FillPath(&fillB, &body);

    const int iconSz = std::min(dpiScale(22, dpi), std::max(dpiScale(17, dpi), static_cast<int>(w * 0.42f)));
    const int cx = (r.left + r.right) / 2;
    const int cy = (r.top + r.bottom) / 2;
    RECT ir{cx - iconSz / 2, cy - iconSz / 2, cx + iconSz / 2, cy + iconSz / 2};
    drawIconGdip(g, ir, icon, p.onPrimaryContainer, 2.0f);
}

void drawSwitch(HDC dc, const RECT& r, bool checked, bool hovered, bool pressed, const MaterialPalette& p, int dpi,
    float animPos, float stretchFactor) {
    const int trackW = dpiScale(48, dpi);
    const int trackH = dpiScale(28, dpi);
    const int cx = (r.left + r.right) / 2;
    const int cy = (r.top + r.bottom) / 2;
    RECT track{cx - trackW / 2, cy - trackH / 2, cx - trackW / 2 + trackW, cy - trackH / 2 + trackH};
    const float trackR = trackH * 0.5f;
    const int pad = std::max(2, dpiScale(3, dpi));
    const float thumbH = static_cast<float>(std::max(8, trackH - pad * 2));
    const float thumbR = apple::concentricRadius(trackR, static_cast<float>(pad), 2.0f);

    const float rawPos = (animPos >= -0.5f) ? animPos : (checked ? 1.0f : 0.0f);
    // Allow subtle spring overshoot on thumb travel [-0.025, 1.025] while clamping color interpolation t to [0, 1].
    const float t = std::clamp(rawPos, 0.0f, 1.0f);
    const float thumbPos = std::clamp(rawPos, -0.025f, 1.025f);
    const float stretch = (stretchFactor >= 0.0f)
        ? std::clamp(stretchFactor, 0.0f, 1.0f)
        : (pressed ? 1.0f : 0.0f);
    const float thumbW = thumbH + dpiScaleF(4.5f, dpi) * stretch;

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    const float offStateAlpha = hovered ? (0.06f + 0.04f * stretch) : (0.04f * stretch);
    const COLORREF offTrackFill = (offStateAlpha > 0.001f)
        ? blendColor(p.surfaceContainerHighest, p.onSurface, offStateAlpha)
        : p.surfaceContainerHighest;
    const float onStateAlpha = hovered ? (0.05f + 0.05f * stretch) : (0.08f * stretch);
    const COLORREF onTrackFill = (onStateAlpha > 0.001f)
        ? blendColor(p.primary, p.onPrimary, onStateAlpha)
        : p.primary;
    const COLORREF trackFill = blendColor(offTrackFill, onTrackFill, t);

    const float sw = std::max(1.0f, dpiScaleF(1.0f, dpi));
    const float half = sw * 0.5f;
    const float fillInset = half * (1.0f - t);
    {
        Gdiplus::GraphicsPath fillPath;
        buildRoundRectPath(fillPath,
            static_cast<float>(track.left) + fillInset,
            static_cast<float>(track.top) + fillInset,
            static_cast<float>(trackW) - fillInset * 2.0f,
            static_cast<float>(trackH) - fillInset * 2.0f,
            std::max(0.0f, trackR - fillInset));
        Gdiplus::SolidBrush tb(toGdip(trackFill));
        g.FillPath(&tb, &fillPath);
    }

    const BYTE borderAlpha = static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(255.0f * (1.0f - t))), 0, 255));
    if (borderAlpha > 1) {
        Gdiplus::GraphicsPath strokePath;
        buildRoundRectPath(strokePath,
            static_cast<float>(track.left) + half,
            static_cast<float>(track.top) + half,
            static_cast<float>(trackW) - sw,
            static_cast<float>(trackH) - sw,
            std::max(0.0f, trackR - half));
        Gdiplus::Pen pen(toGdip(p.outlineVariant, borderAlpha), sw);
        g.DrawPath(&pen, &strokePath);
    }

    const float minLeft = static_cast<float>(track.left + pad);
    const float maxLeft = static_cast<float>(track.right - pad) - thumbW;
    const float thumbLeft = minLeft + (maxLeft - minLeft) * thumbPos;
    const float thumbTop = static_cast<float>(track.top + pad);

    {
        Gdiplus::GraphicsPath sh;
        buildRoundRectPath(sh, thumbLeft, thumbTop + 1.0f, thumbW, thumbH, thumbR);
        Gdiplus::SolidBrush sb(Gdiplus::Color(p.dark ? 64 : 34, 0, 0, 0));
        g.FillPath(&sb, &sh);
    }

    const COLORREF offThumbColor = p.dark ? p.onSurface : RGB(255, 255, 255);
    const COLORREF thumbColor = blendColor(offThumbColor, p.onPrimary, t);
    Gdiplus::GraphicsPath thumbPath;
    buildRoundRectPath(thumbPath, thumbLeft, thumbTop, thumbW, thumbH, thumbR);
    Gdiplus::SolidBrush thumbBrush(toGdip(thumbColor));
    g.FillPath(&thumbBrush, &thumbPath);

    const float checkVis = std::clamp((t - 0.35f) / 0.65f, 0.0f, 1.0f);
    const BYTE checkAlpha = static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(255.0f * checkVis)), 0, 255));
    if (checkAlpha > 2) {
        const float checkScale = 0.55f + 0.45f * checkVis;
        const float checkSz = dpiScaleF(12.0f, dpi) * checkScale;
        const float tcx = thumbLeft + thumbW * 0.5f;
        const float tcy = thumbTop + thumbH * 0.5f;
        const float ox = tcx - checkSz * 0.5f;
        const float oy = tcy - checkSz * 0.5f;
        const float s = checkSz / 24.0f;
        Gdiplus::Pen chkPen(toGdip(p.primary, checkAlpha), std::max(1.1f, 2.2f * s));
        chkPen.SetStartCap(Gdiplus::LineCapRound);
        chkPen.SetEndCap(Gdiplus::LineCapRound);
        chkPen.SetLineJoin(Gdiplus::LineJoinRound);
        Gdiplus::PointF chk[] = {
            {ox + 5.5f * s, oy + 12.5f * s},
            {ox + 10.0f * s, oy + 17.0f * s},
            {ox + 18.8f * s, oy + 7.2f * s},
        };
        g.DrawLines(&chkPen, chk, 3);
    }
}

std::vector<RECT> computeSegmentRects(const RECT& bounds, size_t count) {
    std::vector<RECT> out;
    if (count == 0) return out;
    out.reserve(count);
    const int totalW = static_cast<int>(bounds.right - bounds.left);
    for (size_t i = 0; i < count; ++i) {
        const int x0 = bounds.left + static_cast<int>(static_cast<long long>(totalW) * i / count);
        const int x1 = bounds.left + static_cast<int>(static_cast<long long>(totalW) * (i + 1) / count);
        out.push_back(RECT{x0, bounds.top, x1, bounds.bottom});
    }
    return out;
}

std::vector<RECT> computeWeightedSegmentRects(const RECT& bounds, const std::vector<int>& weights) {
    std::vector<RECT> out;
    if (weights.empty()) return out;
    out.reserve(weights.size());
    long long sumW = 0;
    for (int w : weights) sumW += std::max(1, w);
    if (sumW <= 0) return computeSegmentRects(bounds, weights.size());
    const int totalW = static_cast<int>(bounds.right - bounds.left);
    long long prefix = 0;
    for (size_t i = 0; i < weights.size(); ++i) {
        const long long w = std::max(1, weights[i]);
        const int x0 = bounds.left + static_cast<int>(static_cast<long long>(totalW) * prefix / sumW);
        prefix += w;
        const int x1 = bounds.left + static_cast<int>(static_cast<long long>(totalW) * prefix / sumW);
        out.push_back(RECT{x0, bounds.top, x1, bounds.bottom});
    }
    return out;
}

void drawSegmentedControl(HDC dc, const RECT& bounds, const std::vector<SegmentedItem>& items,
    int activeIndex, int hoveredIndex, int pressedIndex, const MaterialPalette& p, HFONT font, int dpi,
    float cornerRadius, int insetPad, float activePos, int prevActiveIndex,
    const std::vector<int>* segmentWeights) {
    if (items.empty()) return;
    const float w = static_cast<float>(bounds.right - bounds.left);
    const float h = static_cast<float>(bounds.bottom - bounds.top);
    if (w <= 4.0f || h <= 4.0f) return;

    const float hDp = h * 96.0f / static_cast<float>(std::max(96, dpi));
    const float outerR = (cornerRadius >= 0.0f)
        ? cornerRadius
        : dpiScaleF(hDp <= 31.0f ? apple::kSegmentedCompactRadiusDp : apple::kSegmentedRadiusDp, dpi);
    const int pad = (insetPad >= 0)
        ? insetPad
        : std::max(2, dpiScale(hDp <= 31.0f ? apple::kSegmentedCompactPadDp : apple::kSegmentedPadDp, dpi));
    const float minThumbR = dpiScaleF(apple::kMinNestedRadiusDp, dpi);
    const float thumbR = apple::concentricRadius(outerR, static_cast<float>(pad), minThumbR);

    const RECT innerBounds{
        bounds.left + pad,
        bounds.top + pad,
        std::max(bounds.left + pad + 1, bounds.right - pad),
        std::max(bounds.top + pad + 1, bounds.bottom - pad)
    };
    const auto segs = (segmentWeights && segmentWeights->size() == items.size())
        ? computeWeightedSegmentRects(innerBounds, *segmentWeights)
        : computeSegmentRects(innerBounds, items.size());
    const int n = static_cast<int>(items.size());
    const float maxPos = static_cast<float>(std::max(0, n - 1));
    const float clampedActive = static_cast<float>(std::clamp(activeIndex, 0, std::max(0, n - 1)));
    const float pos = (activePos >= 0.0f) ? std::clamp(activePos, 0.0f, maxPos) : clampedActive;
    const bool animating = std::abs(pos - clampedActive) > 0.005f;

    const int iconSz = dpiScale(15, dpi);
    const int gap = dpiScale(5, dpi);
    constexpr float kSegIconStrokeW = 1.9f;
    const int minEdgePad = dpiScale(3, dpi);

    std::vector<int> textWidths(items.size(), 0);
    for (size_t i = 0; i < items.size(); ++i) {
        if (!items[i].label.empty()) {
            textWidths[i] = measureTextWidth(dc, items[i].label, font);
        }
    }

    auto segActiveWeight = [pos](int idx) -> float {
        return std::clamp(1.0f - std::abs(pos - static_cast<float>(idx)), 0.0f, 1.0f);
    };
    auto segCheckWeight = [&](int idx) -> float {
        if (items[static_cast<size_t>(idx)].icon != Icon::None) return 1.0f;
        if (idx == activeIndex || (animating && idx == prevActiveIndex)) {
            return segActiveWeight(idx);
        }
        return 0.0f;
    };

    std::vector<OpticalIconLabelLayout> layouts(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const bool isAutoCheck = (items[i].icon == Icon::None);
        const Icon effIcon = isAutoCheck ? Icon::Check : items[i].icon;
        const float iconW = isAutoCheck ? segCheckWeight(static_cast<int>(i)) : 1.0f;
        layouts[i] = computeOpticalIconLabelLayout(
            dc, segs[i], items[i].label, font,
            effIcon, static_cast<float>(iconSz), static_cast<float>(gap),
            kSegIconStrokeW, iconW, minEdgePad, textWidths[i]);
    }

    // Win32: Complete all GDI+ vector passes inside a nested scope before calling GDI drawText(),
    // because a transient Gdiplus::Graphics locks the HDC until destruction.
    {
        ScopedGraphics sg(dc);
        Gdiplus::Graphics& g = sg.get();

        const COLORREF trackFill = p.dark
            ? p.surface
            : p.surfaceContainerLow;
        Gdiplus::GraphicsPath outerPath;
        buildRoundRectPath(outerPath, static_cast<float>(bounds.left) + 0.5f, static_cast<float>(bounds.top) + 0.5f,
            w - 1.0f, h - 1.0f, std::max(0.0f, outerR - 0.5f));
        Gdiplus::SolidBrush trackBrush(toGdip(trackFill));
        g.FillPath(&trackBrush, &outerPath);
        Gdiplus::Pen trackRim(toGdip(p.outlineVariant, p.dark ? 110 : 115), 1.0f);
        g.DrawPath(&trackRim, &outerPath);

        const float maxDivAlpha = p.dark ? 95.0f : 125.0f;
        for (int i = 1; i < n; ++i) {
            const bool touchesHover = (i == hoveredIndex || i - 1 == hoveredIndex);
            if (touchesHover) continue;
            const float dist = std::abs(pos - (static_cast<float>(i) - 0.5f));
            const float vis = std::clamp((dist - 0.55f) / 0.45f, 0.0f, 1.0f);
            if (vis <= 0.01f) continue;
            const float sx = static_cast<float>(segs[static_cast<size_t>(i)].left);
            const float divPad = h * 0.28f;
            const BYTE alpha = static_cast<BYTE>(std::lround(maxDivAlpha * vis));
            Gdiplus::Pen divPen(toGdip(p.outlineVariant, alpha), 1.0f);
            g.DrawLine(&divPen, sx, static_cast<float>(bounds.top) + divPad,
                sx, static_cast<float>(bounds.bottom) - divPad);
        }

        for (int i = 0; i < n; ++i) {
            const bool hovered = (i == hoveredIndex);
            const bool pressed = (i == pressedIndex);
            const float inactiveFactor = 1.0f - segActiveWeight(i);
            if ((!hovered && !pressed) || inactiveFactor <= 0.02f) continue;
            const RECT& sr = segs[static_cast<size_t>(i)];
            const float sw = static_cast<float>(sr.right - sr.left);
            const float sh = static_cast<float>(sr.bottom - sr.top);
            if (sw <= 1.0f || sh <= 1.0f) continue;
            const float a = (pressed ? 0.11f : 0.055f) * inactiveFactor;
            const COLORREF fill = blendColor(trackFill, p.onSurface, a);
            Gdiplus::GraphicsPath hovPath;
            buildRoundRectPath(hovPath, static_cast<float>(sr.left), static_cast<float>(sr.top),
                sw, sh, thumbR);
            Gdiplus::SolidBrush hb(toGdip(fill));
            g.FillPath(&hb, &hovPath);
        }

        if (activeIndex >= 0 && activeIndex < n) {
            const int lo = std::clamp(static_cast<int>(std::floor(pos)), 0, n - 1);
            const int hi = std::min(n - 1, lo + 1);
            const float frac = pos - static_cast<float>(lo);
            const RECT& rLo = segs[static_cast<size_t>(lo)];
            const RECT& rHi = segs[static_cast<size_t>(hi)];
            const float tx0 = static_cast<float>(rLo.left) * (1.0f - frac) + static_cast<float>(rHi.left) * frac;
            const float tx1 = static_cast<float>(rLo.right) * (1.0f - frac) + static_cast<float>(rHi.right) * frac;
            const float ty0 = static_cast<float>(innerBounds.top);
            const float tw = tx1 - tx0;
            const float th = static_cast<float>(innerBounds.bottom - innerBounds.top);

            if (tw > 1.0f && th > 1.0f) {
                Gdiplus::GraphicsPath shPath;
                buildRoundRectPath(shPath, tx0, ty0 + 1.0f, tw, th, thumbR);
                Gdiplus::SolidBrush shBrush(p.dark
                    ? Gdiplus::Color(60, 0, 0, 0)
                    : Gdiplus::Color(24, 15, 23, 42));
                g.FillPath(&shBrush, &shPath);

                COLORREF fill = p.secondaryContainer;
                const COLORREF fg = p.onSecondaryContainer;
                const bool activeHov = !animating && hoveredIndex == activeIndex;
                const bool activePre = !animating && pressedIndex == activeIndex;
                if (activePre) fill = blendColor(fill, fg, 0.12f);
                else if (activeHov) fill = blendColor(fill, fg, 0.06f);

                Gdiplus::GraphicsPath thumbPath;
                buildRoundRectPath(thumbPath, tx0 + 0.5f, ty0 + 0.5f,
                    tw - 1.0f, th - 1.0f, std::max(0.0f, thumbR - 0.5f));
                Gdiplus::SolidBrush tb(toGdip(fill));
                g.FillPath(&tb, &thumbPath);

                Gdiplus::Pen rim(toGdip(p.dark ? p.onSurface : p.outlineVariant, p.dark ? 28 : 95), 1.0f);
                g.DrawPath(&rim, &thumbPath);
            }
        }

        for (int i = 0; i < n; ++i) {
            const float aw = segActiveWeight(i);
            const float cw = segCheckWeight(i);
            const bool isAutoCheck = (items[static_cast<size_t>(i)].icon == Icon::None);
            const Icon effectiveIcon = isAutoCheck ? Icon::Check : items[static_cast<size_t>(i)].icon;
            if (isAutoCheck && cw <= 0.02f) continue;

            const COLORREF fg = blendColor(p.onSurface, p.onSecondaryContainer, aw);
            const RECT& sr = segs[static_cast<size_t>(i)];
            const auto& ly = layouts[static_cast<size_t>(i)];
            const float cy = (static_cast<float>(sr.top) + static_cast<float>(sr.bottom)) * 0.5f;
            const float scale = isAutoCheck ? (0.65f + 0.35f * cw) : 1.0f;
            const float drawSz = static_cast<float>(iconSz) * scale;
            const BYTE alpha = isAutoCheck
                ? static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(255.0f * cw)), 0, 255))
                : 255;
            drawIconGdipF(g, ly.iconCenterX - drawSz * 0.5f, cy - drawSz * 0.5f,
                drawSz, drawSz, effectiveIcon, fg, kSegIconStrokeW, alpha);
        }
    }

    for (int i = 0; i < n; ++i) {
        if (items[static_cast<size_t>(i)].label.empty()) continue;
        const float aw = segActiveWeight(i);
        const COLORREF fg = blendColor(p.onSurface, p.onSecondaryContainer, aw);
        const RECT& sr = segs[static_cast<size_t>(i)];
        const auto& ly = layouts[static_cast<size_t>(i)];
        RECT tr{ly.textLeft, sr.top, ly.textRight, sr.bottom};
        UINT fmt = DT_LEFT | DT_SINGLELINE | DT_VCENTER;
        if (ly.needsEllipsis) fmt |= DT_END_ELLIPSIS;
        drawText(dc, tr, items[static_cast<size_t>(i)].label, fg, font, fmt);
    }
}

void drawPixelSwatch(HDC dc, const RECT& bounds, COLORREF topHalf, COLORREF bottomLeft, COLORREF bottomRight,
    bool selected, bool hovered, const MaterialPalette& p, int dpi) {
    const float w = static_cast<float>(bounds.right - bounds.left);
    const float h = static_cast<float>(bounds.bottom - bounds.top);
    const float size = std::min(w, h);
    const float cx = bounds.left + w * 0.5f;
    const float cy = bounds.top + h * 0.5f;
    const float outerR = size * 0.5f - 1.5f;
    const float innerR = selected ? outerR - static_cast<float>(dpiScale(4, dpi)) : outerR - 1.5f;
    if (outerR <= 0.5f || innerR <= 0.5f) return;

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    if (selected) {
        Gdiplus::Pen ring(toGdip(p.primary), static_cast<float>(dpiScale(2, dpi)));
        g.DrawEllipse(&ring, cx - outerR, cy - outerR, outerR * 2.0f, outerR * 2.0f);
    } else if (hovered) {
        Gdiplus::Pen ring(toGdip(p.outline), 1.5f);
        g.DrawEllipse(&ring, cx - outerR, cy - outerR, outerR * 2.0f, outerR * 2.0f);
    }

    const Gdiplus::RectF pieRect(cx - innerR, cy - innerR, innerR * 2.0f, innerR * 2.0f);
    Gdiplus::SolidBrush topB(toGdip(topHalf));
    Gdiplus::SolidBrush blB(toGdip(bottomLeft));
    Gdiplus::SolidBrush brB(toGdip(bottomRight));
    g.FillPie(&topB, pieRect, 180.0f, 180.0f);
    g.FillPie(&blB, pieRect, 90.0f, 90.0f);
    g.FillPie(&brB, pieRect, 0.0f, 90.0f);

    if (selected) {
        const float badgeR = static_cast<float>(dpiScale(9, dpi));
        Gdiplus::SolidBrush badgeB(toGdip(p.primary));
        g.FillEllipse(&badgeB, cx - badgeR, cy - badgeR, badgeR * 2.0f, badgeR * 2.0f);
        const int cs = dpiScale(12, dpi);
        RECT chk{static_cast<int>(cx) - cs / 2, static_cast<int>(cy) - cs / 2,
            static_cast<int>(cx) + cs / 2, static_cast<int>(cy) + cs / 2};
        drawIconGdip(g, chk, Icon::Check, p.onPrimary, 2.2f);
    }
}

void drawSnackbar(HDC dc, const RECT& bounds, std::wstring_view message, const MaterialPalette& p, HFONT font, int dpi) {
    if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return;
    const float radius = dpiScaleF(apple::kWin11DwmRadiusDp, dpi);
    const int padX = dpiScale(14, dpi);
    const int iconSz = dpiScale(16, dpi);
    const int cy = (bounds.top + bounds.bottom) / 2;
    RECT ir{bounds.left + padX, cy - iconSz / 2, bounds.left + padX + iconSz, cy + iconSz / 2};

    {
        ScopedGraphics sg(dc);
        Gdiplus::Graphics& g = sg.get();
        Gdiplus::GraphicsPath sh;
        buildRoundRectPath(sh, static_cast<float>(bounds.left), static_cast<float>(bounds.top) + 3.0f,
            static_cast<float>(bounds.right - bounds.left), static_cast<float>(bounds.bottom - bounds.top), radius);
        Gdiplus::SolidBrush shadowBrush(Gdiplus::Color(48, 0, 0, 0));
        g.FillPath(&shadowBrush, &sh);

        Gdiplus::GraphicsPath bgPath;
        buildRoundRectPath(bgPath, static_cast<float>(bounds.left), static_cast<float>(bounds.top),
            static_cast<float>(bounds.right - bounds.left), static_cast<float>(bounds.bottom - bounds.top), radius);
        Gdiplus::SolidBrush bgBrush(toGdip(p.inverseSurface));
        g.FillPath(&bgBrush, &bgPath);

        drawIconGdip(g, ir, Icon::Check, p.inversePrimary, 2.1f);
    }

    RECT tr{ir.right + dpiScale(10, dpi), bounds.top, bounds.right - padX, bounds.bottom};
    drawText(dc, tr, message, p.inverseOnSurface, font, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
}

}
