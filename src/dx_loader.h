// ============================================================================
// @file    src/dx_loader.h
// @module  platform.dx_loader
// @layer   Platform
// @brief   Runtime dynamic loader for Direct2D and DirectWrite factory creation APIs.
// @deps    Win32 (<windows.h>, <d2d1.h>, <dwrite.h>).
// @exports createD2D1FactoryDynamic, createDWriteFactoryDynamic.
// @invariants
//   - Both d2d1.dll and dwrite.dll are loaded strictly from System32 (LOAD_LIBRARY_SEARCH_SYSTEM32).
//   - Initialization is thread-safe via std::call_once; module handles remain resident for process lifetime.
//   - Output factory pointers are always nulled on entry; null outFactory returns E_INVALIDARG.
// ============================================================================

#pragma once
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

namespace moying {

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

}
