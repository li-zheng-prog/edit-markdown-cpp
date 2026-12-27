// ============================================================================
// @file    src/split_drag_overlay.h
// @module  ui.split_drag_overlay
// @layer   UI
// @brief   DirectComposition + DXGI Flip-Model child overlay presenting atomic split-drag frames.
// @deps    Win32, Direct2D 1.1, DXGI 1.2, DirectComposition, com_ptr.h, dx_loader.h
// @exports moying::SplitDragOverlay
// @invariants
//   - Owned exclusively by the UI thread; destroy() must run before parent HWND teardown.
//   - Consecutive failures (3x) disable the overlay gracefully until resetFailureState() on WM_DISPLAYCHANGE.
// ============================================================================

#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include "com_ptr.h"
#include "dx_loader.h"

namespace moying {

struct SplitDragOverlay {
    static constexpr const wchar_t* kClassName = L"EditMarkdownSplitDragOverlay";

    HWND hwnd = nullptr;
    SharedDxDevice dx;
    ComPtr<ID2D1DeviceContext> d2dCtx;
    ComPtr<IDCompositionDevice> dcompDevice;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompVisual;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID2D1Bitmap1> swapBackBitmap;
    int swapW = 0;
    int swapH = 0;
    RECT bounds{};
    bool disabled = false;
    int consecutiveFailures = 0;

    ~SplitDragOverlay();

    static bool isDeviceLostHr(HRESULT hr) noexcept;
    void resetFailureState() noexcept {
        disabled = false;
        consecutiveFailures = 0;
    }

    bool ensureWindow(HWND parent, HINSTANCE instance, const RECT& rect);
    bool ensureDeviceAndTarget();
    bool bindSwapBackBitmap();
    bool ensureSwapChain(int w, int h);
    bool presentPremulBgra(const void* srcBits, int srcStrideBytes, int srcX, int srcY, int w, int h);
    void releaseSwapChain() noexcept;
    void discardDeviceResources() noexcept;
    void destroy() noexcept;
};

} // namespace moying
