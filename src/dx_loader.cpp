// 按需动态加载 System32 下的 Direct2D / DirectWrite 工厂入口。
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

} // namespace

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

} // namespace moying
