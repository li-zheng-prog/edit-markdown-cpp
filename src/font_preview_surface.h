// ============================================================================
// @file    src/font_preview_surface.h
// @module  ui.font_preview_surface
// @layer   UI
// @brief   Software Direct2D/DirectWrite cached live font preview card for Settings -> Font.
// @deps    Win32, Direct2D, DirectWrite, com_ptr.h, theme.h
// @exports moying::FontPreviewSurface
// ============================================================================

#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include "com_ptr.h"
#include "theme.h"

namespace moying {

struct FontPreviewSurface {
    ComPtr<ID2D1Factory> d2dFactory;
    ComPtr<IDWriteFactory> dwriteFactory;
    ComPtr<ID2D1DCRenderTarget> dcTarget;
    ComPtr<ID2D1SolidColorBrush> brush;

    HDC memDc = nullptr;
    HBITMAP bmp = nullptr;
    HBITMAP oldBmp = nullptr;
    void* bits = nullptr;
    int capW = 0;
    int capH = 0;

    bool valid = false;
    int cachedW = 0;
    int cachedH = 0;
    int cachedDpi = 0;
    bool cachedDark = false;
    bool cachedEng = false;
    int cachedFontSizePt = 0;
    COLORREF cachedCardBg = 0;
    COLORREF cachedSubBg = 0;
    COLORREF cachedBorder = 0;
    COLORREF cachedFg = 0;
    COLORREF cachedCodeBg = 0;
    COLORREF cachedCodeFg = 0;
    ResolvedFonts cachedFonts{};

    ~FontPreviewSurface();

    void invalidate() noexcept { valid = false; }
    void resetBitmap() noexcept;
    void resetAll() noexcept;
    bool ensureResources(HDC refDc, int w, int h);
    void paint(
        HDC dc,
        const RECT& bounds,
        int dpi,
        const MaterialPalette& palette,
        const ResolvedFonts& fonts,
        int fontSizePt,
        bool englishUi);
};

} // namespace moying
