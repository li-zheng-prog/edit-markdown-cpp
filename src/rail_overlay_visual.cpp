// ============================================================================
// @file    src/rail_overlay_visual.cpp
// @module  ui.rail_overlay_visual
// @layer   UI
// @brief   DirectComposition topmost visual host implementation for the floating navigation rail.
// @deps    rail_overlay_visual.h, Win32, Direct2D 1.1, DXGI 1.2, DirectComposition
// @exports Implements moying::RailOverlayVisual
// ============================================================================

#include "rail_overlay_visual.h"
#include <algorithm>
#include <cstdint>

namespace moying {

RailOverlayVisual::~RailOverlayVisual() {
    destroy();
}

bool RailOverlayVisual::isDeviceLostHr(HRESULT hr) noexcept {
    return hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET) ||
           hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_REMOVED) ||
           hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_RESET) ||
           hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_HUNG);
}

bool RailOverlayVisual::ensureDeviceAndTarget(HWND targetHostHwnd) {
    if (disabled || !targetHostHwnd || !IsWindow(targetHostHwnd)) return false;
    if (hostHwnd == targetHostHwnd &&
        dx.d3dDevice && dx.dxgiDevice && dx.d2dDevice && d2dCtx &&
        dcompDevice && dcompTarget && rootVisual && contentVisual) {
        return true;
    }
    discardDeviceResources();
    hostHwnd = targetHostHwnd;

    if (!createSharedDxDevice(dx, nullptr, true)) {
        return false;
    }
    if (FAILED(dx.d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d2dCtx.put())) || !d2dCtx) {
        discardDeviceResources();
        return false;
    }
    if (FAILED(createDCompositionDeviceDynamic(
            dx.dxgiDevice.get(),
            __uuidof(IDCompositionDevice),
            reinterpret_cast<void**>(dcompDevice.put()))) || !dcompDevice) {
        discardDeviceResources();
        return false;
    }
    // topmost = TRUE places this visual tree strictly above all child HWNDs (including
    // DXGI Flip-Model Scintilla/preview SwapChains) while locking movement to hostHwnd.
    if (FAILED(dcompDevice->CreateTargetForHwnd(hostHwnd, TRUE, dcompTarget.put())) || !dcompTarget) {
        discardDeviceResources();
        return false;
    }
    if (FAILED(dcompDevice->CreateVisual(rootVisual.put())) || !rootVisual) {
        discardDeviceResources();
        return false;
    }
    if (FAILED(dcompDevice->CreateVisual(contentVisual.put())) || !contentVisual) {
        discardDeviceResources();
        return false;
    }
    if (FAILED(rootVisual->AddVisual(contentVisual.get(), FALSE, nullptr))) {
        discardDeviceResources();
        return false;
    }
    if (FAILED(dcompTarget->SetRoot(rootVisual.get()))) {
        discardDeviceResources();
        return false;
    }
    return true;
}

bool RailOverlayVisual::bindSwapBackBitmap() {
    swapBackBitmap.reset();
    if (!swapChain || !d2dCtx) return false;
    ComPtr<IDXGISurface> surface;
    if (FAILED(swapChain->GetBuffer(0, __uuidof(IDXGISurface), reinterpret_cast<void**>(surface.put()))) || !surface) {
        return false;
    }
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    return SUCCEEDED(d2dCtx->CreateBitmapFromDxgiSurface(surface.get(), &props, swapBackBitmap.put())) &&
           static_cast<bool>(swapBackBitmap);
}

bool RailOverlayVisual::ensureSwapChain(HWND targetHostHwnd, int w, int h) {
    if (w <= 0 || h <= 0 || !ensureDeviceAndTarget(targetHostHwnd)) return false;
    if (swapChain && swapBackBitmap && swapW == w && swapH == h) {
        return true;
    }
    if (swapChain) {
        swapBackBitmap.reset();
        if (d2dCtx) d2dCtx->SetTarget(nullptr);
        const HRESULT rhr = swapChain->ResizeBuffers(
            0, static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        if (SUCCEEDED(rhr) && bindSwapBackBitmap()) {
            swapW = w;
            swapH = h;
            return true;
        }
        releaseSwapChain();
        if (isDeviceLostHr(rhr)) {
            discardDeviceResources();
            return false;
        }
    }

    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(dx.dxgiDevice->GetAdapter(adapter.put())) || !adapter ||
        FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(factory.put()))) || !factory) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = static_cast<UINT>(w);
    desc.Height = static_cast<UINT>(h);
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    desc.Flags = 0;

    if (FAILED(factory->CreateSwapChainForComposition(
            dx.d3dDevice.get(), &desc, nullptr, swapChain.put())) || !swapChain) {
        return false;
    }
    if (!bindSwapBackBitmap()) {
        releaseSwapChain();
        return false;
    }
    swapW = w;
    swapH = h;
    return true;
}

bool RailOverlayVisual::applyTransformAndClip(int clientX, int clientY, int hostClientW, int hostClientH) {
    if (!rootVisual || !contentVisual) return false;
    const int safeClipW = std::max(0, hostClientW);
    const int safeClipH = std::max(0, hostClientH);
    const D2D_RECT_F clipRect{0.0f, 0.0f, static_cast<float>(safeClipW), static_cast<float>(safeClipH)};
    if (FAILED(rootVisual->SetClip(clipRect))) {
        return false;
    }
    if (FAILED(contentVisual->SetOffsetX(static_cast<float>(clientX))) ||
        FAILED(contentVisual->SetOffsetY(static_cast<float>(clientY)))) {
        return false;
    }
    lastOffsetX = clientX;
    lastOffsetY = clientY;
    lastClipW = safeClipW;
    lastClipH = safeClipH;
    hasTransform = true;
    return true;
}

bool RailOverlayVisual::presentPremulBgra(
    HWND targetHostHwnd,
    const void* srcBits,
    int srcStrideBytes,
    int width,
    int height,
    int clientX,
    int clientY,
    int hostClientW,
    int hostClientH) {
    if (disabled || !srcBits || srcStrideBytes <= 0 || width <= 0 || height <= 0 ||
        hostClientW <= 0 || hostClientH <= 0) {
        return false;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!ensureSwapChain(targetHostHwnd, width, height)) {
            if (attempt == 0) {
                discardDeviceResources();
                continue;
            }
            break;
        }
        const D2D1_RECT_U dstRect{0u, 0u, static_cast<UINT32>(width), static_cast<UINT32>(height)};
        const HRESULT copyHr = swapBackBitmap->CopyFromMemory(
            &dstRect, srcBits, static_cast<UINT32>(srcStrideBytes));
        if (FAILED(copyHr)) {
            discardDeviceResources();
            if (attempt == 0) continue;
            break;
        }
        DXGI_PRESENT_PARAMETERS params{};
        const HRESULT presentHr = swapChain->Present1(0u, 0u, &params);
        if (FAILED(presentHr)) {
            discardDeviceResources();
            if (isDeviceLostHr(presentHr) && attempt == 0) continue;
            break;
        }
        if (FAILED(contentVisual->SetContent(swapChain.get())) ||
            !applyTransformAndClip(clientX, clientY, hostClientW, hostClientH)) {
            discardDeviceResources();
            if (attempt == 0) continue;
            break;
        }
        const HRESULT commitHr = dcompDevice->Commit();
        if (FAILED(commitHr)) {
            discardDeviceResources();
            if (attempt == 0) continue;
            break;
        }
        visible = true;
        consecutiveFailures = 0;
        return true;
    }

    if (++consecutiveFailures >= 3) {
        disabled = true;
        discardDeviceResources();
    }
    return false;
}

bool RailOverlayVisual::updatePosition(int clientX, int clientY, int hostClientW, int hostClientH) {
    if (disabled || !visible || !dcompDevice || !rootVisual || !contentVisual || !swapChain ||
        hostClientW <= 0 || hostClientH <= 0) {
        return false;
    }
    if (hasTransform &&
        lastOffsetX == clientX && lastOffsetY == clientY &&
        lastClipW == hostClientW && lastClipH == hostClientH) {
        return true;
    }
    if (!applyTransformAndClip(clientX, clientY, hostClientW, hostClientH)) {
        return false;
    }
    const HRESULT commitHr = dcompDevice->Commit();
    if (FAILED(commitHr)) {
        if (isDeviceLostHr(commitHr)) {
            discardDeviceResources();
        }
        return false;
    }
    return true;
}

void RailOverlayVisual::hide() noexcept {
    if (!visible) return;
    visible = false;
    if (contentVisual) {
        contentVisual->SetContent(nullptr);
        if (dcompDevice) {
            dcompDevice->Commit();
        }
    }
}

void RailOverlayVisual::releaseSwapChain() noexcept {
    visible = false;
    hasTransform = false;
    if (contentVisual) {
        contentVisual->SetContent(nullptr);
        if (dcompDevice) {
            dcompDevice->Commit();
        }
    }
    swapBackBitmap.reset();
    swapChain.reset();
    swapW = 0;
    swapH = 0;
}

void RailOverlayVisual::discardDeviceResources() noexcept {
    visible = false;
    hasTransform = false;
    swapBackBitmap.reset();
    swapChain.reset();
    swapW = 0;
    swapH = 0;
    contentVisual.reset();
    rootVisual.reset();
    dcompTarget.reset();
    dcompDevice.reset();
    d2dCtx.reset();
    dx.reset();
    hostHwnd = nullptr;
}

void RailOverlayVisual::destroy() noexcept {
    discardDeviceResources();
    disabled = false;
    consecutiveFailures = 0;
}

} // namespace moying
