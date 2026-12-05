// ============================================================================
// pixel_draw.cpp —— UI 像素与矢量混合绘制基础库（GDI / GDI+）
// ----------------------------------------------------------------------------
// 职责概览：
// 1. 管理 GDI+ 会话生命周期、临时双缓冲（DoubleBuffer）与可复用 32bpp 离屏
//    DIB 缓冲（CachedBuffer，支持预乘 Alpha 以便与 Acrylic 亚克力窗口合成）。
// 2. 封装连续曲率圆角（Apple Squircle）路径生成、卡片/浮层柔和投影与基础几何绘制。
// 3. 提供全局中英混排 UI 字体管理、Alpha 感知文本光栅化与文本宽度测量。
// 4. 提供应用内统一风格的矢量图标与自绘控件（按钮、FAB、开关、分段控制、色盘等）。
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

namespace Gdiplus {
using std::max;
using std::min;
}
#include <gdiplus.h>

namespace moying::px {
namespace {

Gdiplus::Color toGdip(COLORREF c, BYTE alpha = 255) {
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}

// 将连续曲率圆角矩形（Apple Squircle）的直线与三次贝塞尔段写入 GDI+ 路径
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

// 支持独立四角半径的 Apple 连续曲率圆角矩形路径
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

// 仅生成单个连续曲率圆角对应的楔形填充区域，用于配合大卡片内部 GDI 快速十字填充，
// 避免对整张卡片执行昂贵的 GDI+ 全区域扫描转换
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

// 线程局部活跃缓冲上下文：CachedBuffer::begin 期间记录当前绑定的 DC、复用 Graphics、预乘 Alpha 标志及缓冲指针
thread_local HDC t_activeDc = nullptr;
thread_local Gdiplus::Graphics* t_activeGraphics = nullptr;
thread_local bool t_activeAlphaAware = false;
thread_local CachedBuffer* t_activeBuffer = nullptr;
thread_local int t_activeClipDepth = 0;

// 精确 32bpp B8G8R8A8 预乘 Alpha 缩放与 Porter-Duff SRC_OVER 像素合成辅助（纯用户态 SWAR，零溢出）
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
// 16-bit 无符号精确 round(v * a / 255)，在 0..255 范围内无溢出：max = 255*255+128+254 = 65407 <= 65535
inline __m128i sse2MulDiv255(__m128i v16, __m128i a16) {
    const __m128i bias = _mm_set1_epi16(128);
    const __m128i t = _mm_add_epi16(_mm_mullo_epi16(v16, a16), bias);
    return _mm_srli_epi16(_mm_add_epi16(t, _mm_srli_epi16(t, 8)), 8);
}
#endif

// 线程局部 32bpp DIB 文字暂存区：
// GDI DrawTextW 会清零像素高 8 位 Alpha，在亚克力等 Alpha 感知表面绘制文字时，
// 先在此暂存区以纯黑/白底光栅化字形，再将灰度亮度转为预乘 Alpha 后用 GdiAlphaBlend 叠加
class TextAlphaScratch {
public:
    ~TextAlphaScratch() { reset(); }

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

// RAII 封装：若传入 DC 与当前活跃 CachedBuffer 一致则直接复用其零拷贝 Graphics，
// 否则按需创建并初始化临时的 Gdiplus::Graphics，析构时自动释放
class ScopedGraphics {
public:
    explicit ScopedGraphics(HDC dc) {
        if (dc && dc == t_activeDc && t_activeGraphics) {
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

// ----------------------------------------------------------------------------
// 全局 UI 中英混排字体缓存与分段文本绘制辅助
// ----------------------------------------------------------------------------

wchar_t g_systemFontFace[LF_FACESIZE] = {};
wchar_t g_systemLocale[LOCALE_NAME_MAX_LENGTH] = {};
bool g_systemFontLoaded = false;
std::wstring g_globalUiZhFace;
std::wstring g_globalUiEnFace;

// 配套中文字体缓存键（按字号、字重、斜体区分）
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

// 基于基础英文字体属性派生并缓存同字号/字重的配套中文字体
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

// 统一文本绘制核心：支持中英文字体混排、基线对齐及代理对安全的单行尾部省略号（DT_END_ELLIPSIS）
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

    if ((format & DT_SINGLELINE) == 0) {
        // Multi-line wrapped text (e.g. dialog body): use the user's CJK font for clean wrapping.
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
                // Fit longest prefix of this run within remaining budget (surrogate-pair safe)
                const int rem = budget - usedW;
                size_t bestLen = 0;
                int bestW = 0;
                size_t k = 0;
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
    const std::wstring face = readSystemDefaultFontFamily();
    wcsncpy_s(g_systemFontFace, LF_FACESIZE, face.c_str(), _TRUNCATE);
    const std::wstring locale = readSystemDefaultLocaleName();
    wcsncpy_s(g_systemLocale, LOCALE_NAME_MAX_LENGTH, locale.c_str(), _TRUNCATE);
    g_systemFontLoaded = true;
}

} // namespace

// ----------------------------------------------------------------------------
// GDI+ 会话、双缓冲（DoubleBuffer / CachedBuffer）与嵌套裁剪（ScopedClip）
// ----------------------------------------------------------------------------

// RAII 管理 GDI+ 初始化与退出，析构时同步回收全局配套中文字体缓存
GraphicsSession::GraphicsSession() {
    Gdiplus::GdiplusStartupInput input{};
    initialized_ = (Gdiplus::GdiplusStartup(&token_, &input, nullptr) == Gdiplus::Ok);
}

GraphicsSession::~GraphicsSession() {
    clearCompanionCjkFonts();
    if (initialized_) {
        Gdiplus::GdiplusShutdown(token_);
    }
}

// 轻量一次性双缓冲：构造时创建与目标区域同尺寸的内存位图并平移视口原点，析构时自动 BitBlt 上屏
DoubleBuffer::DoubleBuffer(HDC targetDc, const RECT& rect) : targetDc_(targetDc), rect_(rect) {
    const int w = std::max(1, static_cast<int>(rect.right - rect.left));
    const int h = std::max(1, static_cast<int>(rect.bottom - rect.top));
    memDc_ = CreateCompatibleDC(targetDc);
    if (memDc_) {
        bitmap_ = CreateCompatibleBitmap(targetDc, w, h);
        if (bitmap_) {
            oldBitmap_ = static_cast<HBITMAP>(SelectObject(memDc_, bitmap_));
            SetViewportOrgEx(memDc_, -rect.left, -rect.top, nullptr);
        } else {
            DeleteDC(memDc_);
            memDc_ = nullptr;
        }
    }
}

DoubleBuffer::~DoubleBuffer() {
    if (memDc_ && bitmap_) {
        SetViewportOrgEx(memDc_, 0, 0, nullptr);
        const int w = std::max(1, static_cast<int>(rect_.right - rect_.left));
        const int h = std::max(1, static_cast<int>(rect_.bottom - rect_.top));
        BitBlt(targetDc_, rect_.left, rect_.top, w, h, memDc_, 0, 0, SRCCOPY);
        SelectObject(memDc_, oldBitmap_);
        DeleteObject(bitmap_);
        DeleteDC(memDc_);
    }
}

// 可复用离屏帧缓冲：底层为 32bpp Top-Down DIB，零拷贝共享给 Gdiplus::Bitmap/Graphics，
// 避免每帧重复分配位图；支持预乘 Alpha 模式用于半透明浮层与 Acrylic 窗口合成
CachedBuffer::~CachedBuffer() {
    reset();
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
    alphaAware_ = false;
    activeDirtyRect_ = RECT{0, 0, 0, 0};
}

// 开始一帧离屏绘制：按 128px 步进按需扩容/缩容 DIB，并同步设置 GDI 与 GDI+ 的脏区裁剪
HDC CachedBuffer::begin(HDC targetDc, int width, int height, const RECT& dirtyRect, bool alphaAware, HRGN updateRgn) {
    const int reqW = std::max(1, width);
    const int reqH = std::max(1, height);
    const bool needAlloc = !memDc_ || !bitmap_ || alphaAware != alphaAware_ || reqW > capW_ || reqH > capH_ ||
        (capW_ > 1024 && reqW * 2 < capW_) || (capH_ > 1024 && reqH * 2 < capH_);
    if (needAlloc) {
        reset();
        memDc_ = CreateCompatibleDC(targetDc);
        if (memDc_) {
            const int allocW = ((reqW + 127) / 128) * 128;
            const int allocH = ((reqH + 127) / 128) * 128;
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = allocW;
            bmi.bmiHeader.biHeight = -allocH; // top-down 32bpp DIB for direct zero-copy GDI+ binding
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
                auto* grp = new Gdiplus::Graphics(bmp);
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
    if (!memDc_) return targetDc;
    SelectClipRgn(memDc_, updateRgn);
    IntersectClipRect(memDc_, dirtyRect.left, dirtyRect.top, dirtyRect.right, dirtyRect.bottom);
    activeDirtyRect_ = RECT{
        std::clamp(static_cast<int>(dirtyRect.left), 0, capW_),
        std::clamp(static_cast<int>(dirtyRect.top), 0, capH_),
        std::clamp(static_cast<int>(dirtyRect.right), 0, capW_),
        std::clamp(static_cast<int>(dirtyRect.bottom), 0, capH_)
    };
    fastPixelDirect_ = (bits_ != nullptr && updateRgn == nullptr);
    if (auto* grp = static_cast<Gdiplus::Graphics*>(gdipGraphics_)) {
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

void CachedBuffer::clearTransparentFast(const RECT& r) {
    if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
    const int x0 = std::max(static_cast<int>(activeDirtyRect_.left), std::clamp(static_cast<int>(r.left), 0, capW_));
    const int y0 = std::max(static_cast<int>(activeDirtyRect_.top), std::clamp(static_cast<int>(r.top), 0, capH_));
    const int x1 = std::min(static_cast<int>(activeDirtyRect_.right), std::clamp(static_cast<int>(r.right), 0, capW_));
    const int y1 = std::min(static_cast<int>(activeDirtyRect_.bottom), std::clamp(static_cast<int>(r.bottom), 0, capH_));
    if (x1 <= x0 || y1 <= y0) return;
    GdiFlush();
    auto* pixels = static_cast<uint32_t*>(bits_);
    const size_t rowBytes = static_cast<size_t>(x1 - x0) * sizeof(uint32_t);
    for (int y = y0; y < y1; ++y) {
        std::memset(pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_) + x0, 0, rowBytes);
    }
}

// 强制将指定矩形内像素的 Alpha 通道置为 255（修正被 GDI 绘制清零透明度的区域）
void CachedBuffer::makeRectOpaque(const RECT& r) {
    if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
    const int x0 = std::clamp(static_cast<int>(r.left), 0, capW_);
    const int y0 = std::clamp(static_cast<int>(r.top), 0, capH_);
    const int x1 = std::clamp(static_cast<int>(r.right), 0, capW_);
    const int y1 = std::clamp(static_cast<int>(r.bottom), 0, capH_);
    if (x1 <= x0 || y1 <= y0) return;
    GdiFlush();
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

void CachedBuffer::finish() {
    deactivateContext();
    if (memDc_ && bitmap_) {
        GdiFlush();
    }
}

// 将离屏缓冲的指定子矩形按整体不透明度（及可选每像素预乘 Alpha）合成到目标 DC；
// 当目标为活跃 CachedBuffer 且无复杂裁剪时走纯用户态 SWAR 合成，避免每帧多次 GdiFlush 与内核态 GdiAlphaBlend 阻塞。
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

    if (destDc == t_activeDc && t_activeBuffer && t_activeClipDepth == 0 &&
        t_activeBuffer->canDirectPixelWrite() && bits_ && t_activeBuffer != this) {
        dstX0 = std::max(dstX0, static_cast<int>(t_activeBuffer->activeDirtyRect_.left));
        dstY0 = std::max(dstY0, static_cast<int>(t_activeBuffer->activeDirtyRect_.top));
        dstX1 = std::min(dstX1, static_cast<int>(t_activeBuffer->activeDirtyRect_.right));
        dstY1 = std::min(dstY1, static_cast<int>(t_activeBuffer->activeDirtyRect_.bottom));
        const int copyW = dstX1 - dstX0;
        const int copyH = dstY1 - dstY0;
        if (copyW <= 0 || copyH <= 0) return;
        const int adjSrcX = srcX + (dstX0 - destX);
        const int adjSrcY = srcY + (dstY0 - destY);
        if (adjSrcX < 0 || adjSrcY < 0 || adjSrcX + copyW > capW_ || adjSrcY + copyH > capH_) return;

        // Flush any queued GDI draw calls (e.g. non-Acrylic fillSolid) before direct DIB writes;
        // no-op in user-mode gdi32 when the GDI batch queue is empty.
        GdiFlush();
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
    g->SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
    g->SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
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

// 3-pass 分离滑动窗口均值滤波逼近精确二维高斯模糊（O(W*H) 与半径无关，边缘钳位无黑边），
// 可选叠加轻度毛玻璃饱和度提亮（vibrancy > 1）以还原 Apple 风格通透毛玻璃质感。
void CachedBuffer::applyGaussianBlur(int w, int h, float sigma, float vibrancy) {
    if (!bits_ || capW_ <= 0 || capH_ <= 0) return;
    const int bw = std::min(w, capW_);
    const int bh = std::min(h, capH_);
    if (bw <= 0 || bh <= 0) return;
    GdiFlush();

    auto* pixels = static_cast<uint32_t*>(bits_);
    if (bw <= 1 || bh <= 1 || sigma < 0.3f) {
        for (int y = 0; y < bh; ++y) {
            uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
            for (int x = 0; x < bw; ++x) row[x] |= 0xFF000000u;
        }
        return;
    }

    const double s2 = static_cast<double>(sigma) * static_cast<double>(sigma);
    const double wIdeal = std::sqrt((12.0 * s2 / 3.0) + 1.0);
    int wl = static_cast<int>(std::floor(wIdeal));
    if ((wl & 1) == 0) --wl;
    if (wl < 1) wl = 1;
    const int wu = wl + 2;
    const double mIdeal = (12.0 * s2 - 3.0 * wl * wl - 12.0 * wl - 9.0) / (-4.0 * wl - 4.0);
    const int m = std::clamp(static_cast<int>(std::lround(mIdeal)), 0, 3);
    const int radii[3] = {
        (m >= 1 ? wl : wu) / 2,
        (m >= 2 ? wl : wu) / 2,
        (m >= 3 ? wl : wu) / 2,
    };

    const size_t total = static_cast<size_t>(bw) * static_cast<size_t>(bh);
    if (blurScratchA_.size() < total) blurScratchA_.resize(total);
    if (blurScratchB_.size() < total) blurScratchB_.resize(total);
    std::vector<uint32_t>& bufA = blurScratchA_;
    std::vector<uint32_t>& bufB = blurScratchB_;
    for (int y = 0; y < bh; ++y) {
        const uint32_t* srcRow = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
        uint32_t* dstRow = bufA.data() + static_cast<size_t>(y) * static_cast<size_t>(bw);
        for (int x = 0; x < bw; ++x) {
            dstRow[x] = srcRow[x] | 0xFF000000u;
        }
    }

    for (int pass = 0; pass < 3; ++pass) {
        const int r = radii[pass];
        if (r <= 0) continue;
        const int diam = r * 2 + 1;
        const int half = diam / 2;

        // Horizontal pass: bufA -> bufB
        for (int y = 0; y < bh; ++y) {
            const uint32_t* srcRow = bufA.data() + static_cast<size_t>(y) * static_cast<size_t>(bw);
            uint32_t* dstRow = bufB.data() + static_cast<size_t>(y) * static_cast<size_t>(bw);
            const uint32_t first = srcRow[0];
            int sumB = static_cast<int>(first & 0xFFu) * (r + 1);
            int sumG = static_cast<int>((first >> 8) & 0xFFu) * (r + 1);
            int sumR = static_cast<int>((first >> 16) & 0xFFu) * (r + 1);
            for (int i = 1; i <= r; ++i) {
                const uint32_t px = srcRow[std::min(i, bw - 1)];
                sumB += static_cast<int>(px & 0xFFu);
                sumG += static_cast<int>((px >> 8) & 0xFFu);
                sumR += static_cast<int>((px >> 16) & 0xFFu);
            }
            for (int x = 0; x < bw; ++x) {
                const uint32_t b = static_cast<uint32_t>((sumB + half) / diam);
                const uint32_t g = static_cast<uint32_t>((sumG + half) / diam);
                const uint32_t rv = static_cast<uint32_t>((sumR + half) / diam);
                dstRow[x] = 0xFF000000u | (rv << 16) | (g << 8) | b;

                const uint32_t outPx = srcRow[std::clamp(x - r, 0, bw - 1)];
                const uint32_t inPx = srcRow[std::clamp(x + 1 + r, 0, bw - 1)];
                sumB += static_cast<int>(inPx & 0xFFu) - static_cast<int>(outPx & 0xFFu);
                sumG += static_cast<int>((inPx >> 8) & 0xFFu) - static_cast<int>((outPx >> 8) & 0xFFu);
                sumR += static_cast<int>((inPx >> 16) & 0xFFu) - static_cast<int>((outPx >> 16) & 0xFFu);
            }
        }

        // Vertical pass: bufB -> bufA
        for (int x = 0; x < bw; ++x) {
            const uint32_t first = bufB[static_cast<size_t>(x)];
            int sumB = static_cast<int>(first & 0xFFu) * (r + 1);
            int sumG = static_cast<int>((first >> 8) & 0xFFu) * (r + 1);
            int sumR = static_cast<int>((first >> 16) & 0xFFu) * (r + 1);
            for (int i = 1; i <= r; ++i) {
                const uint32_t px = bufB[static_cast<size_t>(std::min(i, bh - 1)) * static_cast<size_t>(bw) + static_cast<size_t>(x)];
                sumB += static_cast<int>(px & 0xFFu);
                sumG += static_cast<int>((px >> 8) & 0xFFu);
                sumR += static_cast<int>((px >> 16) & 0xFFu);
            }
            for (int y = 0; y < bh; ++y) {
                const uint32_t b = static_cast<uint32_t>((sumB + half) / diam);
                const uint32_t g = static_cast<uint32_t>((sumG + half) / diam);
                const uint32_t rv = static_cast<uint32_t>((sumR + half) / diam);
                bufA[static_cast<size_t>(y) * static_cast<size_t>(bw) + static_cast<size_t>(x)] =
                    0xFF000000u | (rv << 16) | (g << 8) | b;

                const uint32_t outPx = bufB[static_cast<size_t>(std::clamp(y - r, 0, bh - 1)) * static_cast<size_t>(bw) + static_cast<size_t>(x)];
                const uint32_t inPx = bufB[static_cast<size_t>(std::clamp(y + 1 + r, 0, bh - 1)) * static_cast<size_t>(bw) + static_cast<size_t>(x)];
                sumB += static_cast<int>(inPx & 0xFFu) - static_cast<int>(outPx & 0xFFu);
                sumG += static_cast<int>((inPx >> 8) & 0xFFu) - static_cast<int>((outPx >> 8) & 0xFFu);
                sumR += static_cast<int>((inPx >> 16) & 0xFFu) - static_cast<int>((outPx >> 16) & 0xFFu);
            }
        }
    }

    const bool boostSat = std::abs(vibrancy - 1.0f) > 0.01f;
    for (int y = 0; y < bh; ++y) {
        const uint32_t* srcRow = bufA.data() + static_cast<size_t>(y) * static_cast<size_t>(bw);
        uint32_t* dstRow = pixels + static_cast<size_t>(y) * static_cast<size_t>(capW_);
        if (!boostSat) {
            for (int x = 0; x < bw; ++x) dstRow[x] = srcRow[x];
        } else {
            for (int x = 0; x < bw; ++x) {
                const uint32_t px = srcRow[x];
                const float b = static_cast<float>(px & 0xFFu);
                const float g = static_cast<float>((px >> 8) & 0xFFu);
                const float r = static_cast<float>((px >> 16) & 0xFFu);
                const float luma = 0.299f * r + 0.587f * g + 0.114f * b;
                const uint32_t nr = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(luma + (r - luma) * vibrancy)), 0, 255));
                const uint32_t ng = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(luma + (g - luma) * vibrancy)), 0, 255));
                const uint32_t nb = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(luma + (b - luma) * vibrancy)), 0, 255));
                dstRow[x] = 0xFF000000u | (nr << 16) | (ng << 8) | nb;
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

// 结束离屏绘制并将脏矩形 BitBlt 上屏；forceOpaqueTopRow 用于修复 DWM 顶部 1px 透明边缘
void CachedBuffer::present(HDC targetDc, const RECT& dirtyRect, bool forceOpaqueTopRow) {
    deactivateContext();
    if (!memDc_ || !bitmap_) return;
    const int x = std::max(0, static_cast<int>(dirtyRect.left));
    const int y = std::max(0, static_cast<int>(dirtyRect.top));
    const int w = std::max(0, static_cast<int>(dirtyRect.right) - x);
    const int h = std::max(0, static_cast<int>(dirtyRect.bottom) - y);
    if (w <= 0 || h <= 0) return;

    if (alphaAware_) {
        GdiFlush();
    }
    if (forceOpaqueTopRow && bits_ && y == 0 && capW_ > 0) {
        auto* row = static_cast<DWORD*>(bits_);
        const int endX = std::min(capW_, x + w);
        for (int px = x; px < endX; ++px) {
            row[px] |= 0xFF000000u;
        }
    }
    SelectClipRgn(memDc_, nullptr);
    BitBlt(targetDc, x, y, w, h, memDc_, x, y, SRCCOPY);
}

// RAII 作用域裁剪：同时对 GDI DC 与当前活跃 GDI+ Graphics 叠加矩形裁剪，析构时恢复
ScopedClip::ScopedClip(HDC dc, const RECT& rect) : dc_(dc) {
    if (dc_) {
        savedDc_ = SaveDC(dc_);
        IntersectClipRect(dc_, rect.left, rect.top, rect.right, rect.bottom);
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

// ----------------------------------------------------------------------------
// 全局 UI 字体配置、字体创建与 DPI 缩放工具
// ----------------------------------------------------------------------------

void refreshSystemDefaultFont() {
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
// 基础几何填充/描边与卡片/浮层表面绘制
// ----------------------------------------------------------------------------

// 在 Alpha 感知表面上将区域清零为全透明 (0,0,0,0)；无复杂裁剪时走直接内存清零快路径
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

// 实心矩形填充：Alpha 感知模式下走 GDI+ SourceCopy 保留满不透明度，常规模式走高速 ExtTextOutW
void fillSolid(HDC dc, const RECT& r, COLORREF color) {
    if (r.right <= r.left || r.bottom <= r.top) return;
    if (dc && dc == t_activeDc && t_activeGraphics && t_activeAlphaAware) {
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

// 绘制现代浏览器贴底标签页（Apple 连续曲率顶部凸圆角 + 底部左右外扩连续曲率凹弧角，
// 可选向下延伸以无缝衔接工作区顶边，支持透明度淡入淡出）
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
    // When bridging into a workspace card whose top rim sits at r.bottom + 0.5f,
    // align the concave foot baseline to that exact Y so the card rim flows seamlessly up the tab.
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

        // Left bottom concave Apple continuous curve: (x0 - footReach, y1) -> (x0, y1 - footReach)
        emitCorner(footCs, [x0, y1](apple::Point2F pt) { return apple::Point2F{x0 - pt.x, y1 - pt.y}; });

        // Left vertical edge -> top-left convex Apple continuous corner
        emitLine(Gdiplus::PointF(x0, y0 + topReach));
        emitCorner(topCs, [x0, y0](apple::Point2F pt) { return apple::Point2F{x0 + pt.y, y0 + pt.x}; });

        // Top edge -> top-right convex Apple continuous corner
        emitLine(Gdiplus::PointF(x1 - topReach, y0));
        emitCorner(topCs, [x1, y0](apple::Point2F pt) { return apple::Point2F{x1 - pt.x, y0 + pt.y}; });

        // Right vertical edge -> right bottom concave Apple continuous curve
        emitLine(Gdiplus::PointF(x1, y1 - footReach));
        emitCorner(footCs, [x1, y1](apple::Point2F pt) { return apple::Point2F{x1 + pt.y, y1 - pt.x}; });
    };

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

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

// 绘制主界面连续曲率圆角卡片：内部十字区使用高速 GDI 填充，仅四个圆角楔形走 GDI+ 抗锯齿，
// 并区分 Acrylic 透明表面（先画投影再填充实体）与普通不透明表面两种合成路径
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
    const bool useFastCross = cs.active && (r.right - r.left > pi * 2 + 2) && (r.bottom - r.top > pi * 2 + 2);
    const bool alphaMode = (dc && dc == t_activeDc && t_activeGraphics && t_activeAlphaAware);

    if (alphaMode) {
        ScopedGraphics sg(dc);
        Gdiplus::Graphics& g = sg.get();

        // Draw outer ambient elevation shadow strictly before filling the opaque card body
        // so the card interior stays 100% pure opaque while the shadow blends cleanly over Acrylic.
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

            // Match cardPath's exact half-pixel outer edge coverage along the 4 straight sides
            // so straight edges and anti-aliased squircle corners join seamlessly over Acrylic.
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

        const BYTE rimAlpha = dark ? 96 : 96;
        const COLORREF rimCol = dark ? blendColor(outline, RGB(255, 255, 255), 0.14f) : outline;
        Gdiplus::Pen rimPen(toGdip(rimCol, rimAlpha), 1.0f);
        g.DrawPath(&rimPen, &cardPath);
        return;
    }

    // Fast GDI fill for the interior cross (skips millions of pixels in GDI+ scan conversion while
    // respecting ExcludeClipRect for child windows)
    if (useFastCross) {
        fillSolid(dc, RECT{r.left + pi, r.top + 1, r.right - pi, r.bottom - 1}, fill);
        fillSolid(dc, RECT{r.left + 1, r.top + pi, r.left + pi, r.bottom - pi}, fill);
        fillSolid(dc, RECT{r.right - pi, r.top + pi, r.right - 1, r.bottom - pi}, fill);
    }

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    // Subtle soft ambient elevation shadow along outer rim in light mode
    if (!dark) {
        Gdiplus::GraphicsPath shadow;
        buildRoundRectPath(shadow, x0, y0 + 1.0f, w - 1.0f, h - 1.0f, cr);
        Gdiplus::Pen shadowPen(Gdiplus::Color(22, 15, 23, 42), 2.0f);
        g.DrawPath(&shadowPen, &shadow);
    }

    Gdiplus::GraphicsPath cardPath;
    buildRoundRectPath(cardPath, x0, y0, w - 1.0f, h - 1.0f, cr);
    Gdiplus::SolidBrush fillBrush(toGdip(fill));

    if (useFastCross) {
        // Anti-aliased GDI+ fills strictly for the 4 small Apple continuous-corner wedges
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

    // Whisper-soft tonal rim (perimeter-only stroke, negligible CPU cost)
    const BYTE rimAlpha = dark ? 72 : 90;
    Gdiplus::Pen rimPen(toGdip(outline, rimAlpha), 1.0f);
    g.DrawPath(&rimPen, &cardPath);
}

// 绘制悬浮面板/弹出菜单表面：叠加三层同心柔和投影，再绘制连续圆角主体与细描边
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

    // Multi-layered soft macOS floating drop shadow (strictly concentric spread: R_shadow = rad + spread)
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

    // Main continuous-corner elevated card fill + crisp hairline rim
    const float cr = std::max(0.5f, rad - 0.5f);
    Gdiplus::GraphicsPath cardPath;
    buildRoundRectPath(cardPath, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, cr);
    Gdiplus::SolidBrush fillBrush(toGdip(fill));
    g.FillPath(&fillBrush, &cardPath);

    const BYTE rimAlpha = dark ? 105 : 115;
    Gdiplus::Pen rimPen(toGdip(outline, rimAlpha), 1.0f);
    g.DrawPath(&rimPen, &cardPath);
}

// 绘制应用内实时高斯模糊毛玻璃浮层：先绘多层柔和环境投影，再以 TextureBrush 按连续曲率圆角抗锯齿裁切模糊背板，
// 叠加半透明毛玻璃色调、顶部镜面高光渐变、内圈亮边与外圈细描边；
// glassMix 在收起态主色竖线（0）与展开态通透毛玻璃（1）之间平滑插值阴影、高光与内描边。
void drawFrostedGlassSurface(HDC dc, const RECT& r, float radius,
    const CachedBuffer* blurredBackdrop, float backdropOriginX, float backdropOriginY,
    COLORREF tintColor, BYTE tintAlpha, COLORREF outline, bool dark, int dpi,
    float glassMix, COLORREF shadowTint) {
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w <= 2.0f || h <= 2.0f) return;

    const float gMix = std::clamp(glassMix, 0.0f, 1.0f);
    const float rad = std::min(radius, std::min(w, h) * 0.5f);
    const float x = static_cast<float>(r.left);
    const float y = static_cast<float>(r.top);
    const float s = static_cast<float>(std::max(96, dpi)) / 96.0f;

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    // Multi-layered soft floating drop shadow (blends from primary-tinted pill shadow to neutral glass ambient shadow)
    const COLORREF baseShadow = dark ? RGB(0, 0, 0) : RGB(15, 23, 42);
    const COLORREF effShadow = blendColor(shadowTint, baseShadow, gMix);
    const float spreadScale = 0.55f + 0.45f * gMix;
    const float offsetScale = 0.60f + 0.40f * gMix;
    const struct ShadowLayer {
        float offsetY;
        float spread;
        BYTE alpha;
    } layers[] = {
        {3.5f * s * offsetScale, 3.0f * s * spreadScale, static_cast<BYTE>(dark ? 26 : 12)},
        {1.8f * s * offsetScale, 1.2f * s * spreadScale, static_cast<BYTE>(dark ? 36 : 18)},
        {0.6f * s * offsetScale, 0.0f,                   static_cast<BYTE>(dark ? 44 : 22)},
    };
    for (const auto& ly : layers) {
        Gdiplus::GraphicsPath sp;
        buildRoundRectPath(sp, x - ly.spread, y + ly.offsetY - ly.spread * 0.4f,
            w + ly.spread * 2.0f, h + ly.spread * 1.4f, rad + ly.spread);
        Gdiplus::SolidBrush sb(toGdip(effShadow, ly.alpha));
        g.FillPath(&sb, &sp);
    }

    const float cr = std::max(0.5f, rad - 0.5f);
    Gdiplus::GraphicsPath cardPath;
    buildRoundRectPath(cardPath, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, cr);

    // 1. Clipped Gaussian-blurred underlying app content via anti-aliased TextureBrush
    if (tintAlpha < 255 && blurredBackdrop) {
        if (auto* bmp = static_cast<Gdiplus::Bitmap*>(blurredBackdrop->gdipBitmap())) {
            Gdiplus::TextureBrush texBrush(bmp, Gdiplus::WrapModeClamp);
            texBrush.TranslateTransform(backdropOriginX, backdropOriginY);
            g.FillPath(&texBrush, &cardPath);
        }
    }

    // 2. Translucent frosted glass tint (or rich solid primary fill when collapsed)
    if (tintAlpha > 0) {
        Gdiplus::SolidBrush tintBrush(toGdip(tintColor, tintAlpha));
        g.FillPath(&tintBrush, &cardPath);
    }

    // 3. Subtle vertical top-down sheen highlight
    {
        const BYTE sheenTopA = static_cast<BYTE>(std::lround(
            (dark ? (18.0f + 12.0f * gMix) : (32.0f + 32.0f * gMix))));
        const BYTE sheenBotA = static_cast<BYTE>(std::lround(dark ? 0.0f : (4.0f * gMix)));
        Gdiplus::LinearGradientBrush sheen(
            Gdiplus::PointF(x, y),
            Gdiplus::PointF(x, y + h),
            Gdiplus::Color(sheenTopA, 255, 255, 255),
            Gdiplus::Color(sheenBotA, 255, 255, 255));
        g.FillPath(&sheen, &cardPath);
    }

    // 4. Inner luminous glass specular bevel (fades in as pill expands into frosted glass island)
    if (w > 8.0f && h > 8.0f && gMix > 0.04f) {
        const BYTE innerAlpha = static_cast<BYTE>(std::lround((dark ? 42.0f : 156.0f) * gMix));
        if (innerAlpha > 0) {
            Gdiplus::GraphicsPath innerRim;
            buildRoundRectPath(innerRim, x + 1.5f, y + 1.5f, w - 3.0f, h - 3.0f, std::max(0.5f, cr - 1.0f));
            Gdiplus::Pen innerPen(Gdiplus::Color(innerAlpha, 255, 255, 255), 1.0f);
            g.DrawPath(&innerPen, &innerRim);
        }
    }

    // 5. Crisp hairline outer border (harmonized with primary color when collapsed, frosted rim when expanded)
    const BYTE rimAlpha = static_cast<BYTE>(std::lround((dark ? 118.0f : 128.0f) * (0.76f + 0.24f * gMix)));
    const COLORREF rimCol = (dark && gMix > 0.01f) ? blendColor(outline, RGB(255, 255, 255), 0.24f * gMix) : outline;
    Gdiplus::Pen rimPen(toGdip(rimCol, rimAlpha), 1.0f);
    g.DrawPath(&rimPen, &cardPath);
}

// ----------------------------------------------------------------------------
// 矢量图标绘制（基于 24x24 逻辑网格缩放）与文本渲染/测量
// ----------------------------------------------------------------------------

namespace {

// 矢量图标绘制实现：常规图标使用圆角线帽平滑抗锯齿，文件操作类图标（打开/保存/另存为）
// 通过 makeCrispMetrics 对齐像素网格以获得锐利轮廓
void drawIconGdip(Gdiplus::Graphics& g, const RECT& bounds, Icon icon, COLORREF color, float strokeWidth,
    BYTE alpha = 255) {
    if (icon == Icon::None || alpha == 0) return;
    const float w = static_cast<float>(bounds.right - bounds.left);
    const float h = static_cast<float>(bounds.bottom - bounds.top);
    const float size = std::min(w, h);
    if (size < 6.0f) return;

    const float ox = bounds.left + (w - size) * 0.5f;
    const float oy = bounds.top + (h - size) * 0.5f;
    const float s = size / 24.0f;

    auto pt = [ox, oy, s](float x, float y) {
        return Gdiplus::PointF(ox + x * s, oy + y * s);
    };

    Gdiplus::Pen pen(toGdip(color, alpha), std::max(1.1f, strokeWidth * s));
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    Gdiplus::SolidBrush brush(toGdip(color, alpha));

    // Crisp sharp-cornered outline metrics for file action icons (matches Fluent / Segoe icon style)
    auto makeCrispMetrics = [&]() {
        float crispSw = std::max(1.0f, strokeWidth * 0.835f * s);
        if (std::abs(crispSw - std::round(crispSw)) < 0.14f) {
            crispSw = std::round(crispSw);
        }
        // Align axis-aligned strokes to guarantee solid opaque core pixel(s) with symmetric AA
        // (1..1.75px -> half-integer center; 1.75..2.5px -> integer center; etc.)
        const int corePixels = std::max(1, static_cast<int>(std::floor(crispSw + 0.25f)));
        auto snap = [corePixels](float v) -> float {
            if (corePixels % 2 == 1) return std::round(v - 0.5f) + 0.5f;
            return std::round(v);
        };
        return std::make_pair(crispSw, snap);
    };

    switch (icon) {
    case Icon::Edit: {
        // Material pencil centered optically at (12, 12) to match Settings & global 16dp icons
        Gdiplus::PointF p1[] = {pt(4.2f, 19.8f), pt(8.6f, 18.8f), pt(19.6f, 7.8f), pt(16.2f, 4.4f), pt(5.2f, 15.4f)};
        g.DrawPolygon(&pen, p1, 5);
        g.DrawLine(&pen, pt(14.2f, 6.4f), pt(17.6f, 9.8f));
        break;
    }
    case Icon::Settings: {
        // Fluent-style 6-tooth continuous outline gear with concave valleys & hollow center ring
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

            // CCW tip corner (turns from left flank onto flat tooth tip)
            const float ax1 = rTip - rCorner;
            const float bx1 = -wFlat;
            const float c1x = cx + ax1 * ct - bx1 * st;
            const float c1y = cy + ax1 * st + bx1 * ct;
            gear.AddArc(c1x - rCorner, c1y - rCorner, rCorner * 2.0f, rCorner * 2.0f,
                toothDeg - cornerSweep, cornerSweep);

            // CW tip corner (turns from flat tooth tip onto right flank)
            const float bx2 = wFlat;
            const float c2x = cx + ax1 * ct - bx2 * st;
            const float c2y = cy + ax1 * st + bx2 * ct;
            gear.AddArc(c2x - rCorner, c2y - rCorner, rCorner * 2.0f, rCorner * 2.0f,
                toothDeg, cornerSweep);

            // Concave circular valley tangent to adjacent flanks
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

        // Outer floppy body with sharp corners and 45-degree bottom-left chamfer
        Gdiplus::PointF body[] = {
            {x0, y0},
            {x1, y0},
            {x1, y1},
            {x0 + bev, y1},
            {x0, y1 - bev},
        };
        g.DrawPolygon(&crispPen, body, 5);

        // Top shutter rectangle attached to top edge (symmetric)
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

        // Bottom label rectangle attached to bottom edge (symmetric)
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

        // Floppy disk occupies top-left 14/15 of the icon box, leaving room for the pencil at bottom-right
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

        // Top shutter rectangle with subtle bottom-right clearance near the pencil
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

        // Diagonal outlined pencil at bottom-right (pointing down-left at 45 degrees)
        auto pu = [x0, y0, span](float u, float v) {
            return Gdiplus::PointF(x0 + u * span, y0 + v * span);
        };
        const float halfW = 0.062f; // diagonal shaft half-projection along (1, 1)
        const float midC = 1.400f;  // (u + v) along pencil centerline
        const float uCollar = 0.855f;
        const float vCollar = midC - uCollar; // 0.545
        const float uCap = 0.905f;
        const float vCap = midC - uCap;       // 0.495
        const float uNib = 0.515f;
        const float vNib = midC - uNib;       // 0.885

        const Gdiplus::PointF pTip = pu(0.390f, 0.995f);
        const Gdiplus::PointF pUlNib = pu(uNib - halfW, vNib - halfW);
        const Gdiplus::PointF pLrNib = pu(uNib + halfW, vNib + halfW);
        const Gdiplus::PointF pUlCollar = pu(uCollar - halfW, vCollar - halfW);
        const Gdiplus::PointF pLrCollar = pu(uCollar + halfW, vCollar + halfW);
        const Gdiplus::PointF pUlCap = pu(uCap - halfW, vCap - halfW);
        const Gdiplus::PointF pCapCenter = pu(uCap, vCap);
        const float capR = halfW * 1.41421356f * span;

        // Slight optical boost for 45-degree thin lines at 100% DPI so pencil matches floppy contrast
        const float pencilSw = crispSw + (crispSw < 1.3f ? 0.12f : 0.0f);
        Gdiplus::Pen pencilPen(toGdip(color), pencilSw);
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

        // Eraser collar line and nib wood-line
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
        // Magnifying glass (Material Symbols Rounded style)
        constexpr float cx = 10.5f;
        constexpr float cy = 10.5f;
        constexpr float r = 6.0f;
        constexpr float diag = r * 0.70710678f;
        g.DrawEllipse(&pen, ox + (cx - r) * s, oy + (cy - r) * s, (r * 2.0f) * s, (r * 2.0f) * s);
        g.DrawLine(&pen, pt(cx + diag, cy + diag), pt(19.5f, 19.5f));
        break;
    }
    case Icon::Heading1: {
        // Optically calibrated H1 vector glyph (y=6.0..18.0, centered at 12,12)
        g.DrawLine(&pen, pt(3.6f, 6.0f), pt(3.6f, 18.0f));
        g.DrawLine(&pen, pt(11.4f, 6.0f), pt(11.4f, 18.0f));
        g.DrawLine(&pen, pt(3.6f, 12.0f), pt(11.4f, 12.0f));
        g.DrawLine(&pen, pt(15.6f, 8.2f), pt(18.2f, 6.0f));
        g.DrawLine(&pen, pt(18.2f, 6.0f), pt(18.2f, 18.0f));
        g.DrawLine(&pen, pt(15.8f, 18.0f), pt(20.4f, 18.0f));
        break;
    }
    case Icon::Heading2: {
        // Optically calibrated H2 vector glyph (y=6.0..18.0, centered at 12,12)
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
        // Horizontal rule framed by subtle paragraph lines so optical height matches sibling syntax icons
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
        g.DrawLine(&pen, pt(6.0f, 12.5f), pt(18.0f, 12.5f));
        break;
    }
    case Icon::Maximize: {
        Gdiplus::GraphicsPath p;
        buildRoundRectPath(p, ox + 6.0f * s, oy + 6.0f * s, 12.0f * s, 12.0f * s, 2.2f * s);
        g.DrawPath(&pen, &p);
        break;
    }
    case Icon::Restore: {
        Gdiplus::GraphicsPath p;
        buildRoundRectPath(p, ox + 5.5f * s, oy + 8.0f * s, 10.5f * s, 10.5f * s, 2.0f * s);
        g.DrawPath(&pen, &p);
        Gdiplus::PointF top[] = {pt(8.5f, 8.0f), pt(8.5f, 5.5f), pt(18.5f, 5.5f), pt(18.5f, 15.5f), pt(16.0f, 15.5f)};
        g.DrawLines(&pen, top, 5);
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
        // Counterclockwise circular reset arrow (Material Symbols Rounded)
        g.DrawArc(&pen, ox + 5.2f * s, oy + 5.2f * s, 13.6f * s, 13.6f * s, -155.0f, 300.0f);
        Gdiplus::PointF head[] = {pt(5.2f, 5.8f), pt(5.4f, 10.2f), pt(9.8f, 9.6f)};
        g.DrawLines(&pen, head, 3);
        break;
    }
    default:
        break;
    }
}

} // namespace

void drawIcon(HDC dc, const RECT& bounds, Icon icon, COLORREF color, float strokeWidth, BYTE alpha) {
    if (icon == Icon::None || alpha == 0) return;
    ScopedGraphics sg(dc);
    drawIconGdip(sg.get(), bounds, icon, color, strokeWidth, alpha);
}

// 绘制 UI 文本：在 Alpha 感知缓冲上借由 TextAlphaScratch 提取灰度作为预乘 Alpha 进行 GdiAlphaBlend，
// 防止 GDI 渲染破坏目标像素 Alpha 通道；普通不透明 DC 则直接调用 drawTextInternal
void drawText(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, HFONT font, UINT format, bool useUiMixedFonts) {
    drawTextAlpha(dc, r, text, color, 255, font, format, useUiMixedFonts);
}

void drawTextAlpha(HDC dc, const RECT& r, std::wstring_view text, COLORREF color, BYTE alpha, HFONT font,
    UINT format, bool useUiMixedFonts) {
    if (text.empty() || alpha == 0) return;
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
}

// 测量文本像素宽度：开启中英混排时与 drawTextInternal 保持一致的分段字体测量逻辑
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

// 测量单行文本像素高度：混排时取各分段字体的较大行高，供竖排逐字堆叠计算行距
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

// ----------------------------------------------------------------------------
// 自绘高级 UI 控件（按钮、FAB、开关、分段控制器、主题色盘、Snackbar）
// ----------------------------------------------------------------------------

// 绘制胶囊/圆角按钮：支持 Filled / Tonal / Outlined / Text / Danger 五种样式及悬停、按下、聚焦态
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
    const int textW = label.empty() ? 0 : measureTextWidth(dc, label, font);
    const int totalW = (icon != Icon::None ? iconSz : 0) + gap + textW;
    const int startX = r.left + std::max(0, (static_cast<int>(r.right - r.left) - totalW) / 2);
    const int cy = (r.top + r.bottom) / 2;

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
            RECT iconRect{startX, cy - iconSz / 2, startX + iconSz, cy - iconSz / 2 + iconSz};
            drawIconGdip(g, iconRect, icon, fg, 1.8f);
        }
    }

    if (!label.empty()) {
        RECT textRect{startX + (icon != Icon::None ? iconSz + gap : 0), r.top, r.right, r.bottom};
        drawText(dc, textRect, label, fg, font, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    }
}

// 绘制悬浮操作按钮（FAB）：独立模式附带柔和底阴影，嵌入浮岛时省略阴影以贴合容器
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

// 绘制同心圆角开关：支持连续动画进度 animPos、按压/滑动拉伸 stretchFactor 及开启态勾号渐显
void drawSwitch(HDC dc, const RECT& r, bool checked, bool hovered, bool pressed, const MaterialPalette& p, int dpi,
    float animPos, float stretchFactor) {
    // Apple concentric pill toggle: uniform inset `pad` so R_thumb = R_track - pad in all states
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
    const float t = std::clamp(rawPos, 0.0f, 1.0f);
    const float thumbPos = std::clamp(rawPos, -0.025f, 1.025f);
    const float stretch = (stretchFactor >= 0.0f)
        ? std::clamp(stretchFactor, 0.0f, 1.0f)
        : (pressed ? 1.0f : 0.0f);
    const float thumbW = thumbH + dpiScaleF(4.5f, dpi) * stretch;

    ScopedGraphics sg(dc);
    Gdiplus::Graphics& g = sg.get();

    // 1. Smoothly crossfaded pill track fill & fading OFF outline rim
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

    // 2. Smoothly gliding & stretching concentric thumb
    const float minLeft = static_cast<float>(track.left + pad);
    const float maxLeft = static_cast<float>(track.right - pad) - thumbW;
    const float thumbLeft = minLeft + (maxLeft - minLeft) * thumbPos;
    const float thumbTop = static_cast<float>(track.top + pad);

    // Subtle Apple knob elevation shadow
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

    // 3. Subpixel-centered checkmark that blooms smoothly as thumb approaches ON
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

// 将分段控制器内部矩形按等宽切分为 count 个子段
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

// 绘制分段控制器：支持等宽或按权重划分各段、同心圆角滑块平滑过渡、动态淡隐分隔线及自动勾号动画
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

    // Measure text BEFORE creating Gdiplus::Graphics so GDI and GDI+ never overlap on the same HDC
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
        // Animate checkmark only on the destination segment and (while departing) the source segment,
        // so jumping 0 -> 2 never flashes a checkmark on bypassed middle segments.
        if (idx == activeIndex || (animating && idx == prevActiveIndex)) {
            return segActiveWeight(idx);
        }
        return 0.0f;
    };

    {
        ScopedGraphics sg(dc);
        Gdiplus::Graphics& g = sg.get();

        // 1. Recessed Apple segmented track with continuous corners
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

        // 2. Subtle macOS inter-segment vertical separators with smooth fade as thumb glides past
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

        // 3. Inactive hover/press highlights (scaled down smoothly when covered by the sliding thumb)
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

        // 4. Smoothly sliding floating concentric active thumb (R_thumb = R_outer - pad)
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

        // 5. Segment icons & animated checkmarks
        for (int i = 0; i < n; ++i) {
            const float aw = segActiveWeight(i);
            const float cw = segCheckWeight(i);
            const bool isAutoCheck = (items[static_cast<size_t>(i)].icon == Icon::None);
            const Icon effectiveIcon = isAutoCheck ? Icon::Check : items[static_cast<size_t>(i)].icon;
            if (isAutoCheck && cw <= 0.02f) continue;

            const COLORREF fg = blendColor(p.onSurface, p.onSecondaryContainer, aw);
            const RECT& sr = segs[static_cast<size_t>(i)];
            const bool hasLabel = !items[static_cast<size_t>(i)].label.empty();

            const float slotW = hasLabel
                ? (static_cast<float>(iconSz + gap) * (isAutoCheck ? cw : 1.0f))
                : static_cast<float>(iconSz);
            const float totalW = slotW + static_cast<float>(textWidths[static_cast<size_t>(i)]);
            const float startX = static_cast<float>(sr.left) +
                std::max(0.0f, (static_cast<float>(sr.right - sr.left) - totalW) * 0.5f);
            const float cy = (static_cast<float>(sr.top) + static_cast<float>(sr.bottom)) * 0.5f;
            const float scale = isAutoCheck ? (0.65f + 0.35f * cw) : 1.0f;
            const float drawSz = static_cast<float>(iconSz) * scale;
            const float icx = startX + static_cast<float>(iconSz) * 0.5f * (isAutoCheck ? cw : 1.0f);
            RECT ir{
                static_cast<int>(std::lround(icx - drawSz * 0.5f)),
                static_cast<int>(std::lround(cy - drawSz * 0.5f)),
                static_cast<int>(std::lround(icx + drawSz * 0.5f)),
                static_cast<int>(std::lround(cy + drawSz * 0.5f))
            };
            const BYTE alpha = isAutoCheck
                ? static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(255.0f * cw)), 0, 255))
                : 255;
            drawIconGdip(g, ir, effectiveIcon, fg, 1.9f, alpha);
        }
    }

    // Draw labels after GDI+ scope exits, gliding smoothly as checkmark appears/disappears
    for (int i = 0; i < n; ++i) {
        if (items[static_cast<size_t>(i)].label.empty()) continue;
        const float aw = segActiveWeight(i);
        const float cw = segCheckWeight(i);
        const bool isAutoCheck = (items[static_cast<size_t>(i)].icon == Icon::None);
        const COLORREF fg = blendColor(p.onSurface, p.onSecondaryContainer, aw);
        const RECT& sr = segs[static_cast<size_t>(i)];

        const float slotW = static_cast<float>(iconSz + gap) * (isAutoCheck ? cw : 1.0f);
        const float totalW = slotW + static_cast<float>(textWidths[static_cast<size_t>(i)]);
        const float startX = static_cast<float>(sr.left) +
            std::max(0.0f, (static_cast<float>(sr.right - sr.left) - totalW) * 0.5f);
        RECT tr{static_cast<int>(std::lround(startX + slotW)), sr.top, sr.right, sr.bottom};
        UINT fmt = DT_LEFT | DT_SINGLELINE | DT_VCENTER;
        if (tr.right - tr.left < textWidths[static_cast<size_t>(i)]) {
            tr.right = std::max(static_cast<int>(tr.left), static_cast<int>(sr.right) - dpiScale(3, dpi));
            fmt |= DT_END_ELLIPSIS;
        }
        drawText(dc, tr, items[static_cast<size_t>(i)].label, fg, font, fmt);
    }
}

// 绘制三色扇区主题色盘（上半主色 + 左下/右下辅助色），选中时绘制外环与中心勾号徽章
void drawPixelSwatch(HDC dc, const RECT& bounds, COLORREF topHalf, COLORREF bottomLeft, COLORREF bottomRight,
    bool selected, bool hovered, const MaterialPalette& p, int dpi) {
    const float w = static_cast<float>(bounds.right - bounds.left);
    const float h = static_cast<float>(bounds.bottom - bounds.top);
    const float size = std::min(w, h);
    const float cx = bounds.left + w * 0.5f;
    const float cy = bounds.top + h * 0.5f;
    const float outerR = size * 0.5f - 1.5f;
    const float innerR = selected ? outerR - static_cast<float>(dpiScale(4, dpi)) : outerR - 1.5f;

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

// 绘制底部反色轻提示条（Snackbar）：柔和投影 + 连续圆角底板 + 左侧勾号与提示文本
void drawSnackbar(HDC dc, const RECT& bounds, std::wstring_view message, const MaterialPalette& p, HFONT font, int dpi) {
    const float radius = dpiScaleF(apple::kWin11DwmRadiusDp, dpi);
    const int padX = dpiScale(14, dpi);
    const int iconSz = dpiScale(16, dpi);
    const int cy = (bounds.top + bounds.bottom) / 2;
    RECT ir{bounds.left + padX, cy - iconSz / 2, bounds.left + padX + iconSz, cy + iconSz / 2};

    {
        Gdiplus::Graphics g(dc);
        setupQuality(g);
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

} // namespace moying::px
