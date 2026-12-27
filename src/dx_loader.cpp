// ============================================================================
// @file    src/dx_loader.cpp
// @module  platform.dx_loader
// @layer   Platform
// @brief   Thread-safe System32-pinned LoadLibraryExW wrappers for Direct2D, DirectWrite, and D3D11/DXGI.
// @deps    dx_loader.h, Win32 (LoadLibraryExW, GetProcAddress), STL (<cstring>, <iterator>, <mutex>).
// @exports Implements dx_loader.h (createD2D1FactoryDynamic, createDWriteFactoryDynamic,
//          createD3D11DeviceDynamic, createSharedDxDevice).
// @invariants
//   - Module handles are intentionally never freed with FreeLibrary to avoid COM teardown ordering races.
//   - Load failures are cached once per DLL and replayed as HRESULTs on subsequent calls.
// ============================================================================

#include "dx_loader.h"
#include <cstring>
#include <iterator>
#include <mutex>

namespace moying {
namespace {

using PfnD2D1CreateFactory = HRESULT(WINAPI*)(
    D2D1_FACTORY_TYPE,
    REFIID,
    const D2D1_FACTORY_OPTIONS*,
    void**);

using PfnDWriteCreateFactory = HRESULT(WINAPI*)(
    DWRITE_FACTORY_TYPE,
    REFIID,
    IUnknown**);

using PfnD3D11CreateDevice = HRESULT(WINAPI*)(
    IDXGIAdapter*,
    D3D_DRIVER_TYPE,
    HMODULE,
    UINT,
    const D3D_FEATURE_LEVEL*,
    UINT,
    UINT,
    ID3D11Device**,
    D3D_FEATURE_LEVEL*,
    ID3D11DeviceContext**);

using PfnDCompositionCreateDevice = HRESULT(WINAPI*)(
    IDXGIDevice*,
    REFIID,
    void**);

// Copies FARPROC bits into typed function pointer Fn via memcpy to avoid unsafe cast warnings.
template <typename Fn>
Fn loadProc(HMODULE mod, const char* name) noexcept {
    if (!mod) return nullptr;
    const FARPROC raw = GetProcAddress(mod, name);
    Fn fn = nullptr;
    if (raw) {
        std::memcpy(&fn, &raw, sizeof(fn));
    }
    return fn;
}

}

HRESULT createD2D1FactoryDynamic(
    D2D1_FACTORY_TYPE factoryType,
    REFIID riid,
    const D2D1_FACTORY_OPTIONS* options,
    void** outFactory) {
    if (!outFactory) return E_INVALIDARG;
    *outFactory = nullptr;

    static std::once_flag s_once;
    static HMODULE s_mod = nullptr;
    static PfnD2D1CreateFactory s_fn = nullptr;
    static HRESULT s_loadHr = E_FAIL;

    // Win32: Pin d2d1.dll lookup to System32 to block DLL sideloading and cache the export once.
    std::call_once(s_once, []() {
        s_mod = LoadLibraryExW(L"d2d1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!s_mod) {
            const DWORD err = GetLastError();
            s_loadHr = err ? HRESULT_FROM_WIN32(err) : E_FAIL;
            return;
        }
        s_fn = loadProc<PfnD2D1CreateFactory>(s_mod, "D2D1CreateFactory");
        if (!s_fn) {
            const DWORD err = GetLastError();
            s_loadHr = err ? HRESULT_FROM_WIN32(err) : E_FAIL;
            return;
        }
        s_loadHr = S_OK;
    });

    if (!s_fn) return FAILED(s_loadHr) ? s_loadHr : E_FAIL;
    return s_fn(factoryType, riid, options, outFactory);
}

HRESULT createDWriteFactoryDynamic(
    DWRITE_FACTORY_TYPE factoryType,
    REFIID riid,
    IUnknown** outFactory) {
    if (!outFactory) return E_INVALIDARG;
    *outFactory = nullptr;

    static std::once_flag s_once;
    static HMODULE s_mod = nullptr;
    static PfnDWriteCreateFactory s_fn = nullptr;
    static HRESULT s_loadHr = E_FAIL;

    // Win32: Pin dwrite.dll lookup to System32 to block DLL sideloading and cache the export once.
    std::call_once(s_once, []() {
        s_mod = LoadLibraryExW(L"dwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!s_mod) {
            const DWORD err = GetLastError();
            s_loadHr = err ? HRESULT_FROM_WIN32(err) : E_FAIL;
            return;
        }
        s_fn = loadProc<PfnDWriteCreateFactory>(s_mod, "DWriteCreateFactory");
        if (!s_fn) {
            const DWORD err = GetLastError();
            s_loadHr = err ? HRESULT_FROM_WIN32(err) : E_FAIL;
            return;
        }
        s_loadHr = S_OK;
    });

    if (!s_fn) return FAILED(s_loadHr) ? s_loadHr : E_FAIL;
    return s_fn(factoryType, riid, outFactory);
}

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
    ID3D11DeviceContext** outImmediateContext) {
    if (outDevice) *outDevice = nullptr;
    if (outImmediateContext) *outImmediateContext = nullptr;
    if (!outDevice) return E_INVALIDARG;

    static std::once_flag s_once;
    static HMODULE s_mod = nullptr;
    static PfnD3D11CreateDevice s_fn = nullptr;
    static HRESULT s_loadHr = E_FAIL;

    // Win32: Pin d3d11.dll lookup to System32 to block DLL sideloading and cache the export once.
    std::call_once(s_once, []() {
        s_mod = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!s_mod) {
            const DWORD err = GetLastError();
            s_loadHr = err ? HRESULT_FROM_WIN32(err) : E_FAIL;
            return;
        }
        s_fn = loadProc<PfnD3D11CreateDevice>(s_mod, "D3D11CreateDevice");
        if (!s_fn) {
            const DWORD err = GetLastError();
            s_loadHr = err ? HRESULT_FROM_WIN32(err) : E_FAIL;
            return;
        }
        s_loadHr = S_OK;
    });

    if (!s_fn) return FAILED(s_loadHr) ? s_loadHr : E_FAIL;
    return s_fn(
        adapter, driverType, software, flags,
        featureLevels, featureLevelCount, sdkVersion,
        outDevice, outFeatureLevel, outImmediateContext);
}

HRESULT createDCompositionDeviceDynamic(
    IDXGIDevice* dxgiDevice,
    REFIID riid,
    void** outDevice) {
    if (!outDevice) return E_INVALIDARG;
    *outDevice = nullptr;

    static std::once_flag s_once;
    static HMODULE s_mod = nullptr;
    static PfnDCompositionCreateDevice s_fn = nullptr;
    static HRESULT s_loadHr = E_FAIL;

    // Win32: Pin dcomp.dll lookup to System32 to block DLL sideloading and cache the export once.
    std::call_once(s_once, []() {
        s_mod = LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!s_mod) {
            const DWORD err = GetLastError();
            s_loadHr = err ? HRESULT_FROM_WIN32(err) : E_FAIL;
            return;
        }
        s_fn = loadProc<PfnDCompositionCreateDevice>(s_mod, "DCompositionCreateDevice");
        if (!s_fn) {
            const DWORD err = GetLastError();
            s_loadHr = err ? HRESULT_FROM_WIN32(err) : E_FAIL;
            return;
        }
        s_loadHr = S_OK;
    });

    if (!s_fn) return FAILED(s_loadHr) ? s_loadHr : E_FAIL;
    return s_fn(dxgiDevice, riid, outDevice);
}

bool createSharedDxDevice(
    SharedDxDevice& out,
    ID2D1Factory1* existingFactory1,
    bool singleThreaded) {
    out.reset();

    if (existingFactory1) {
        existingFactory1->AddRef();
        out.d2dFactory1.reset(existingFactory1);
    } else {
        const D2D1_FACTORY_TYPE fType = singleThreaded
            ? D2D1_FACTORY_TYPE_SINGLE_THREADED
            : D2D1_FACTORY_TYPE_MULTI_THREADED;
        const HRESULT fHr = createD2D1FactoryDynamic(
            fType,
            __uuidof(ID2D1Factory1),
            nullptr,
            reinterpret_cast<void**>(out.d2dFactory1.put()));
        if (FAILED(fHr) || !out.d2dFactory1) {
            out.reset();
            return false;
        }
    }

    static constexpr D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1,
    };

    const D3D_DRIVER_TYPE driverTypes[] = {
        D3D_DRIVER_TYPE_HARDWARE,
        D3D_DRIVER_TYPE_WARP,
    };

    for (const D3D_DRIVER_TYPE drv : driverTypes) {
        ComPtr<ID3D11Device> dev;
        const HRESULT hr = createD3D11DeviceDynamic(
            nullptr,
            drv,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            dev.put(),
            nullptr,
            nullptr);
        if (SUCCEEDED(hr) && dev) {
            out.d3dDevice = std::move(dev);
            out.isWarp = (drv == D3D_DRIVER_TYPE_WARP);
            break;
        }
    }

    if (!out.d3dDevice) {
        out.reset();
        return false;
    }

    if (FAILED(out.d3dDevice->QueryInterface(
            __uuidof(IDXGIDevice),
            reinterpret_cast<void**>(out.dxgiDevice.put()))) || !out.dxgiDevice) {
        out.reset();
        return false;
    }

    if (FAILED(out.d2dFactory1->CreateDevice(out.dxgiDevice.get(), out.d2dDevice.put())) || !out.d2dDevice) {
        out.reset();
        return false;
    }

    return true;
}

}
