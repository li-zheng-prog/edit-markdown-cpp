#pragma once
// 按需从 System32 动态加载 d2d1.dll 与 dwrite.dll，消除进程启动时的静态导入表依赖。
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

namespace moying {

HRESULT createD2D1FactoryDynamic(
    D2D1_FACTORY_TYPE factoryType,
    REFIID riid,
    const D2D1_FACTORY_OPTIONS* options,
    void** outFactory);

HRESULT createDWriteFactoryDynamic(
    DWRITE_FACTORY_TYPE factoryType,
    REFIID riid,
    IUnknown** outFactory);

} // namespace moying
