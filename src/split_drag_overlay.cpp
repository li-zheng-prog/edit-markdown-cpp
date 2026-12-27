// ============================================================================
// @file    src/split_drag_overlay.cpp
// @module  ui.split_drag_overlay
// @layer   UI
// @brief   DirectComposition + DXGI Flip-Model overlay implementation for tear-free split-pane dragging.
// @deps    split_drag_overlay.h, Win32, Direct2D 1.1, DXGI 1.2, DirectComposition
// @exports Implements moying::SplitDragOverlay
// ============================================================================

#include "split_drag_overlay.h"
#include <cstddef>
#include <cstdint>

namespace moying {
namespace {

LRESULT CALLBACK overlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hWnd, &ps);
        EndPaint(hWnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace

SplitDragOverlay::~SplitDragOverlay() {
    destroy();
}

bool SplitDragOverlay::isDeviceLostHr(HRESULT hr) noexcept {
    return hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET) ||
           hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_REMOVED) ||
           hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_RESET) ||
           hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_HUNG);
}

bool SplitDragOverlay::ensureWindow(HWND parent, HINSTANCE instance, const RECT& rect) {
    if (disabled || !parent || !IsWindow(parent)) return false;
    const int w = static_cast<int>(rect.right - rect.left);
    const int h = static_cast<int>(rect.bottom - rect.top);
    if (w <= 0 || h <= 0) return false;

    if (!hwnd || !IsWindow(hwnd)) {
        static bool classRegistered = false;
        if (!classRegistered) {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = overlayWndProc;
            wc.hInstance = instance;
            wc.lpszClassName = kClassName;
            SetLastError(0);
            if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
                disabled = true;
                return false;
            }
            classRegistered = true;
        }
        hwnd = CreateWindowExW(
            WS_EX_NOPARENTNOTIFY,
            kClassName,
            nullptr,
            WS_CHILD | WS_CLIPSIBLINGS,
            rect.left, rect.top, w, h,
            parent,
            nullptr,
            instance,
            nullptr);
        if (!hwnd) {
            disabled = true;
            return false;
        }
        bounds = rect;
        return true;
    }

    if (bounds.left != rect.left || bounds.top != rect.top ||
        bounds.right != rect.right || bounds.bottom != rect.bottom) {
        SetWindowPos(hwnd, HWND_TOP, rect.left, rect.top, w, h,
            SWP_NOACTIVATE | SWP_NOREDRAW);
        bounds = rect;
    }
    return true;
}

bool SplitDragOverlay::ensureDeviceAndTarget() {
    if (disabled || !hwnd || !IsWindow(hwnd)) return false;
    if (dx.d3dDevice && dx.dxgiDevice && dx.d2dDevice && d2dCtx &&
        dcompDevice && dcompTarget && dcompVisual) {
        return true;
    }
    discardDeviceResources();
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
    if (FAILED(dcompDevice->CreateTargetForHwnd(hwnd, TRUE, dcompTarget.put())) || !dcompTarget) {
        discardDeviceResources();
        return false;
    }
    if (FAILED(dcompDevice->CreateVisual(dcompVisual.put())) || !dcompVisual) {
        discardDeviceResources();
        return false;
    }
    if (FAILED(dcompTarget->SetRoot(dcompVisual.get()))) {
        discardDeviceResources();
        return false;
    }
    return true;
}

bool SplitDragOverlay::bindSwapBackBitmap() {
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

bool SplitDragOverlay::ensureSwapChain(int w, int h) {
    if (w <= 0 || h <= 0 || !ensureDeviceAndTarget()) return false;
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
    if (FAILED(dcompVisual->SetContent(swapChain.get()))) {
        releaseSwapChain();
        return false;
    }
    swapW = w;
    swapH = h;
    return true;
}

// Uploads top-down premultiplied BGRA pixels directly into the Flip-Model SwapChain backbuffer
// and commits atomically via DirectComposition so DWM never tears the moving vertical splitter.
bool SplitDragOverlay::presentPremulBgra(const void* srcBits, int srcStrideBytes, int srcX, int srcY, int w, int h) {
    if (disabled || !srcBits || srcStrideBytes <= 0 || w <= 0 || h <= 0 || srcX < 0 || srcY < 0) {
        return false;
    }
    const auto* baseBytes = static_cast<const uint8_t*>(srcBits);
    const uint8_t* startPtr = baseBytes +
        static_cast<size_t>(srcY) * static_cast<size_t>(srcStrideBytes) +
        static_cast<size_t>(srcX) * 4u;

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!ensureSwapChain(w, h)) {
            if (attempt == 0) {
                discardDeviceResources();
                continue;
            }
            break;
        }
        const D2D1_RECT_U dstRect{0u, 0u, static_cast<UINT32>(w), static_cast<UINT32>(h)};
        const HRESULT copyHr = swapBackBitmap->CopyFromMemory(
            &dstRect, startPtr, static_cast<UINT32>(srcStrideBytes));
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
        const HRESULT commitHr = dcompDevice->Commit();
        if (FAILED(commitHr)) {
            discardDeviceResources();
            if (attempt == 0) continue;
            break;
        }
        consecutiveFailures = 0;
        return true;
    }
    if (++consecutiveFailures >= 3) {
        disabled = true;
        discardDeviceResources();
    }
    return false;
}

void SplitDragOverlay::releaseSwapChain() noexcept {
    if (dcompVisual) {
        dcompVisual->SetContent(nullptr);
        if (dcompDevice) {
            dcompDevice->Commit();
        }
    }
    swapBackBitmap.reset();
    swapChain.reset();
    swapW = 0;
    swapH = 0;
}

void SplitDragOverlay::discardDeviceResources() noexcept {
    swapBackBitmap.reset();
    swapChain.reset();
    swapW = 0;
    swapH = 0;
    dcompVisual.reset();
    dcompTarget.reset();
    dcompDevice.reset();
    d2dCtx.reset();
    dx.reset();
}

void SplitDragOverlay::destroy() noexcept {
    discardDeviceResources();
    if (hwnd && IsWindow(hwnd)) {
        DestroyWindow(hwnd);
    }
    hwnd = nullptr;
    bounds = RECT{};
}

} // namespace moying
