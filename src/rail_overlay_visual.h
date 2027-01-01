// ============================================================================
// @file    src/rail_overlay_visual.h
// @module  ui.rail_overlay_visual
// @layer   UI
// @brief   DirectComposition topmost visual host for the in-window floating navigation rail.
// @deps    com_ptr.h, dx_loader.h, Win32 (<windows.h>, <d2d1_1.h>, <dcomp.h>, <dxgi1_2.h>)
// @exports moying::RailOverlayVisual
// @invariants
//   - Binds a topmost IDCompositionTarget directly to the main application HWND so DWM
//     composites the navigation rail above all child HWNDs (including DXGI Flip-Model
//     Scintilla and Direct2D preview SwapChains) and moves/snaps/tiles it atomically with
//     the main window with zero detachment.
//   - Clips the root visual strictly to the main window's client bounds [0, hostW] x [0, hostH].
//   - Disables itself after 3 consecutive DirectComposition/DXGI failures so the caller
//     can fall back to a layered child HWND without user-visible errors.
// ============================================================================

#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include "com_ptr.h"
#include "dx_loader.h"

namespace moying {

struct RailOverlayVisual {
    HWND hostHwnd = nullptr;
    SharedDxDevice dx;
    ComPtr<ID2D1DeviceContext> d2dCtx;
    ComPtr<IDCompositionDevice> dcompDevice;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> rootVisual;
    ComPtr<IDCompositionVisual> contentVisual;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID2D1Bitmap1> swapBackBitmap;
    int swapW = 0;
    int swapH = 0;
    int lastOffsetX = 0;
    int lastOffsetY = 0;
    int lastClipW = 0;
    int lastClipH = 0;
    bool visible = false;
    bool hasTransform = false;
    bool disabled = false;
    int consecutiveFailures = 0;

    ~RailOverlayVisual();

    bool presentPremulBgra(
        HWND targetHostHwnd,
        const void* srcBits,
        int srcStrideBytes,
        int width,
        int height,
        int clientX,
        int clientY,
        int hostClientW,
        int hostClientH);
    bool updatePosition(int clientX, int clientY, int hostClientW, int hostClientH);
    void hide() noexcept;
    void releaseSwapChain() noexcept;
    void discardDeviceResources() noexcept;
    void resetFailureState() noexcept {
        disabled = false;
        consecutiveFailures = 0;
    }
    void destroy() noexcept;

private:
    static bool isDeviceLostHr(HRESULT hr) noexcept;
    bool ensureDeviceAndTarget(HWND targetHostHwnd);
    bool bindSwapBackBitmap();
    bool ensureSwapChain(HWND targetHostHwnd, int w, int h);
    bool applyTransformAndClip(int clientX, int clientY, int hostClientW, int hostClientH);
};

} // namespace moying
