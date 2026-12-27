// ============================================================================
// @file    src/font_preview_surface.cpp
// @module  ui.font_preview_surface
// @layer   UI
// @brief   Software Direct2D/DirectWrite live font preview surface for Settings -> Font.
// @deps    font_preview_surface.h, apple_corners.h, dx_loader.h, fonts.h, math_render.h, pixel_draw.h
// @exports Implements moying::FontPreviewSurface
// ============================================================================

#include "font_preview_surface.h"
#include "apple_corners.h"
#include "dx_loader.h"
#include "fonts.h"
#include "math_render.h"
#include "pixel_draw.h"
#include <algorithm>
#include <cstdint>
#include <string>

namespace moying {

FontPreviewSurface::~FontPreviewSurface() {
    resetAll();
}

void FontPreviewSurface::resetBitmap() noexcept {
    if (memDc) {
        if (oldBmp) {
            SelectObject(memDc, oldBmp);
            oldBmp = nullptr;
        }
        DeleteDC(memDc);
        memDc = nullptr;
    }
    if (bmp) {
        DeleteObject(bmp);
        bmp = nullptr;
    }
    bits = nullptr;
    capW = 0;
    capH = 0;
    valid = false;
}

void FontPreviewSurface::resetAll() noexcept {
    resetBitmap();
    brush.reset();
    dcTarget.reset();
    dwriteFactory.reset();
    d2dFactory.reset();
}

bool FontPreviewSurface::ensureResources(HDC refDc, int w, int h) {
    if (!d2dFactory) {
        if (FAILED(createD2D1FactoryDynamic(
                D2D1_FACTORY_TYPE_SINGLE_THREADED,
                __uuidof(ID2D1Factory),
                nullptr,
                reinterpret_cast<void**>(d2dFactory.put()))) || !d2dFactory) {
            return false;
        }
    }
    if (!dwriteFactory) {
        if (FAILED(createDWriteFactoryDynamic(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwriteFactory.put()))) || !dwriteFactory) {
            return false;
        }
    }
    if (!dcTarget) {
        D2D1_RENDER_TARGET_PROPERTIES props{};
        props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
        props.pixelFormat = D2D1_PIXEL_FORMAT{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
        props.dpiX = 96.0f;
        props.dpiY = 96.0f;
        props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
        props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;
        if (FAILED(d2dFactory->CreateDCRenderTarget(&props, dcTarget.put())) || !dcTarget) {
            return false;
        }
        dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    }
    if (!brush) {
        const D2D1_COLOR_F black{0.0f, 0.0f, 0.0f, 1.0f};
        if (FAILED(dcTarget->CreateSolidColorBrush(black, brush.put())) || !brush) {
            return false;
        }
    }
    if (!memDc || !bmp || !bits || w > capW || h > capH) {
        resetBitmap();
        memDc = CreateCompatibleDC(refDc);
        if (!memDc) return false;
        const int allocW = ((std::max(1, w) + 63) / 64) * 64;
        const int allocH = ((std::max(1, h) + 31) / 32) * 32;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = allocW;
        bmi.bmiHeader.biHeight = -allocH;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) {
            resetBitmap();
            return false;
        }
        oldBmp = static_cast<HBITMAP>(SelectObject(memDc, bmp));
        capW = allocW;
        capH = allocH;
    }
    return true;
}

void FontPreviewSurface::paint(
    HDC dc,
    const RECT& bounds,
    int dpi,
    const MaterialPalette& palette,
    const ResolvedFonts& rf,
    int fontSizePt,
    bool eng) {
    const int w = static_cast<int>(bounds.right - bounds.left);
    const int h = static_cast<int>(bounds.bottom - bounds.top);
    if (w <= 4 || h <= 4) return;

    const COLORREF subBg = blendColor(palette.cardBg, palette.surfaceContainer, palette.dark ? 0.42f : 0.38f);
    const COLORREF borderCol = blendColor(palette.cardBg, palette.outlineVariant, 0.72f);
    const COLORREF fgCol = palette.onSurface;
    const COLORREF codeBg = palette.codeSurface;
    const COLORREF codeFg = palette.syntaxCode;

    const bool cacheHit = valid &&
        cachedW == w && cachedH == h && cachedDpi == dpi &&
        cachedDark == palette.dark && cachedEng == eng &&
        cachedFontSizePt == fontSizePt &&
        cachedCardBg == palette.cardBg && cachedSubBg == subBg &&
        cachedBorder == borderCol && cachedFg == fgCol &&
        cachedCodeBg == codeBg && cachedCodeFg == codeFg &&
        cachedFonts == rf;

    if (!cacheHit) {
        if (!ensureResources(dc, w, h)) return;
        const RECT localRc{0, 0, w, h};
        if (FAILED(dcTarget->BindDC(memDc, &localRc))) return;

        auto toD2d = [](COLORREF c, float a = 1.0f) {
            return D2D1_COLOR_F{GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a};
        };

        const float s = std::max(96, dpi) / 96.0f;
        const float r = std::max(6.0f * s, px::dpiScaleF(apple::kSettingsCardRadiusDp - apple::kSettingsRowInsetDp, dpi));
        const float padX = 14.0f * s;
        const float contentW = std::max(40.0f, static_cast<float>(w) - padX * 2.0f);

        dcTarget->BeginDraw();
        dcTarget->Clear(toD2d(palette.cardBg));

        const D2D1_ROUNDED_RECT bgRr{D2D1_RECT_F{0.5f, 0.5f, static_cast<float>(w) - 0.5f, static_cast<float>(h) - 0.5f}, r, r};
        brush->SetColor(toD2d(subBg));
        dcTarget->FillRoundedRectangle(&bgRr, brush.get());
        brush->SetColor(toD2d(borderCol, palette.dark ? 0.55f : 0.70f));
        dcTarget->DrawRoundedRectangle(&bgRr, brush.get(), 1.0f);

        dcTarget->PushAxisAlignedClip(
            D2D1_RECT_F{padX * 0.5f, 4.0f * s, static_cast<float>(w) - padX * 0.5f, static_cast<float>(h) - 4.0f * s},
            D2D1_ANTIALIAS_MODE_ALIASED);

        const float bodyPx = std::clamp(fontSizePt, 11, 15) * (std::max(96, dpi) / 72.0f) * 0.96f;
        const float codePx = bodyPx * 0.88f;
        const float mathPx = bodyPx * 1.04f;

        const std::wstring proseSample = eng
            ? L"Preview: Hello Markdown 2026, \u6625\u98CE\u62C2\u9762\u3002"
            : L"\u9884\u89C8\uFF1A\u6625\u98CE\u62C2\u9762\uFF0CHello Markdown 2026.";
        {
            ComPtr<IDWriteTextFormat> fmt;
            if (SUCCEEDED(dwriteFactory->CreateTextFormat(
                    rf.en.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL, bodyPx, px::systemDefaultLocaleName(), fmt.put())) && fmt) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                applyFontFallback(dwriteFactory.get(), fmt.get(), rf.zh);
                ComPtr<IDWriteTextLayout> tl;
                if (SUCCEEDED(dwriteFactory->CreateTextLayout(
                        proseSample.c_str(), static_cast<UINT32>(proseSample.size()), fmt.get(), contentW, 40.0f * s, tl.put())) && tl) {
                    applyMixedScriptFonts(tl.get(), proseSample, 0, rf.en, rf.zh);
                    brush->SetColor(toD2d(fgCol));
                    dcTarget->DrawTextLayout(D2D1_POINT_2F{padX, 11.0f * s}, tl.get(), brush.get());
                }
            }
        }

        const std::wstring codeSample = eng
            ? L"const auto sum = compute(n); // Code & \u4E2D\u6587\u6CE8\u91CA"
            : L"const auto sum = compute(n); // \u4EE3\u7801\u4E0E\u4E2D\u6587\u6CE8\u91CA";
        {
            const float stripTop = 41.0f * s;
            const float stripH = 26.0f * s;
            const float pillR = 6.0f * s;
            const D2D1_ROUNDED_RECT codeRr{
                D2D1_RECT_F{padX, stripTop, static_cast<float>(w) - padX, stripTop + stripH}, pillR, pillR};
            brush->SetColor(toD2d(codeBg));
            dcTarget->FillRoundedRectangle(&codeRr, brush.get());

            ComPtr<IDWriteTextFormat> fmt;
            if (SUCCEEDED(dwriteFactory->CreateTextFormat(
                    rf.code.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL, codePx, px::systemDefaultLocaleName(), fmt.put())) && fmt) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                applyFontFallback(dwriteFactory.get(), fmt.get(), rf.zh);
                ComPtr<IDWriteTextLayout> tl;
                if (SUCCEEDED(dwriteFactory->CreateTextLayout(
                        codeSample.c_str(), static_cast<UINT32>(codeSample.size()), fmt.get(),
                        std::max(20.0f, contentW - 16.0f * s), stripH, tl.put())) && tl) {
                    applyMixedScriptFonts(tl.get(), codeSample, 0, rf.code, rf.zh);
                    brush->SetColor(toD2d(codeFg));
                    dcTarget->DrawTextLayout(D2D1_POINT_2F{padX + 8.0f * s, stripTop}, tl.get(), brush.get());
                }
            }
        }

        {
            const auto mathBox = layoutLatexMath(
                L"f(x) = \\sum_{k=1}^{n} \\frac{\\alpha_k x^k}{k!} + \\int_{0}^{\\pi} \\sin(t)\\,dt",
                dwriteFactory.get(), mathPx, false, s, &rf);
            if (mathBox) {
                const float bandTop = 73.0f * s;
                const float bandBot = static_cast<float>(h) - 8.0f * s;
                const float bandH = std::max(10.0f, bandBot - bandTop);
                const float originY = bandTop + (bandH - mathBox->height()) * 0.5f + mathBox->ascent;
                mathBox->draw(dcTarget.get(), brush.get(), padX, originY, toD2d(fgCol));
            }
        }

        dcTarget->PopAxisAlignedClip();
        const HRESULT endHr = dcTarget->EndDraw();
        if (FAILED(endHr)) {
            valid = false;
            if (endHr == D2DERR_RECREATE_TARGET) {
                brush.reset();
                dcTarget.reset();
            }
            return;
        }

        // Win32: Direct2D DCRenderTarget software rasterization can leave alpha=0 in the DIB;
        // force alpha=0xFF so blitting into an Acrylic-enabled settings surface stays opaque.
        GdiFlush();
        auto* pixels = static_cast<uint32_t*>(bits);
        for (int row = 0; row < h; ++row) {
            uint32_t* pxRow = pixels + static_cast<size_t>(row) * static_cast<size_t>(capW);
            for (int col = 0; col < w; ++col) {
                pxRow[col] |= 0xFF000000u;
            }
        }

        valid = true;
        cachedW = w;
        cachedH = h;
        cachedDpi = dpi;
        cachedDark = palette.dark;
        cachedEng = eng;
        cachedFontSizePt = fontSizePt;
        cachedCardBg = palette.cardBg;
        cachedSubBg = subBg;
        cachedBorder = borderCol;
        cachedFg = fgCol;
        cachedCodeBg = codeBg;
        cachedCodeFg = codeFg;
        cachedFonts = rf;
    }

    if (valid && memDc) {
        BitBlt(dc, bounds.left, bounds.top, w, h, memDc, 0, 0, SRCCOPY);
    }
}

} // namespace moying
