// ============================================================================
// @file    src/dx_loader.h
// @module  platform.dx_loader
// @layer   Platform
// @brief   Runtime dynamic loader for Direct2D, DirectWrite, and D3D11/DXGI APIs.
// @deps    com_ptr.h, Win32 (<windows.h>, <d2d1_1.h>, <d3d11.h>, <dwrite.h>, <dxgi1_2.h>).
// @exports createD2D1FactoryDynamic, createDWriteFactoryDynamic, createD3D11DeviceDynamic,
//          createDCompositionDeviceDynamic, SharedDxDevice, createSharedDxDevice.
// @invariants
//   - All DirectX DLLs (d2d1.dll, dwrite.dll, d3d11.dll, dcomp.dll) are loaded strictly from System32
//     (LOAD_LIBRARY_SEARCH_SYSTEM32) without static import library linkage.
//   - Initialization is thread-safe via std::call_once; module handles remain resident for process lifetime.
//   - Output factory/device pointers are always nulled on entry; null out params return E_INVALIDARG.
// ============================================================================

#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include "com_ptr.h"

namespace moying {

// Holds a coordinated D3D11 + DXGI + Direct2D 1.1 device bundle for GPU rendering.
struct SharedDxDevice {
    ComPtr<ID2D1Factory1> d2dFactory1;
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<ID2D1Device> d2dDevice;
    bool isWarp = false;

    void reset() noexcept {
        d2dDevice.reset();
        dxgiDevice.reset();
        d3dDevice.reset();
        d2dFactory1.reset();
        isWarp = false;
    }
};

// Dynamically resolves and calls D2D1CreateFactory from System32\d2d1.dll; returns E_INVALIDARG on null
// outFactory, a Win32-derived HRESULT if the DLL/export is unavailable, or the D2D1 factory HRESULT.
HRESULT createD2D1FactoryDynamic(
    D2D1_FACTORY_TYPE factoryType,
    REFIID riid,
    const D2D1_FACTORY_OPTIONS* options,
    void** outFactory);

// Dynamically resolves and calls DWriteCreateFactory from System32\dwrite.dll; returns E_INVALIDARG on
// null outFactory, a Win32-derived HRESULT if the DLL/export is unavailable, or the DWrite factory HRESULT.
HRESULT createDWriteFactoryDynamic(
    DWRITE_FACTORY_TYPE factoryType,
    REFIID riid,
    IUnknown** outFactory);

// Dynamically resolves and calls D3D11CreateDevice from System32\d3d11.dll.
HRESULT createD3D11DeviceDynamic(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driverType,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount,
    UINT sdkVersion,
    ID3D11Device** outDevice,
    D3D_FEATURE_LEVEL* outFeatureLevel,
    ID3D11DeviceContext** outImmediateContext);

// Dynamically resolves and calls DCompositionCreateDevice from System32\dcomp.dll.
HRESULT createDCompositionDeviceDynamic(
    IDXGIDevice* dxgiDevice,
    REFIID riid,
    void** outDevice);

// Creates a D3D11 (Hardware, falling back to WARP) + IDXGIDevice + ID2D1Device bundle, reusing
// existingFactory1 when provided or creating a single/multi-threaded ID2D1Factory1 dynamically.
bool createSharedDxDevice(
    SharedDxDevice& out,
    ID2D1Factory1* existingFactory1 = nullptr,
    bool singleThreaded = true);

}
