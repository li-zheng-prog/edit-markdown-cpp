// ============================================================================
// @file    src/dx_loader.cpp
// @module  platform.dx_loader
// @layer   Platform
// @brief   Thread-safe System32-pinned LoadLibraryExW wrappers for Direct2D and DirectWrite factories.
// @deps    dx_loader.h, Win32 (LoadLibraryExW, GetProcAddress), STL (<cstring>, <mutex>).
// @exports Implements dx_loader.h (createD2D1FactoryDynamic, createDWriteFactoryDynamic).
// @invariants
//   - Module handles are intentionally never freed with FreeLibrary to avoid COM teardown ordering races.
//   - Load failures are cached once per DLL and replayed as HRESULTs on subsequent calls.
// ============================================================================

#include "dx_loader.h"
#include <cstring>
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

}
