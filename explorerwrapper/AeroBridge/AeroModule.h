#pragma once

#include <windows.h>

inline HMODULE GetAeroModuleHandle()
{
    static int moduleAnchor = 0;

    HMODULE module = nullptr;

    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&moduleAnchor),
        &module);

    return module;
}
bool IsBridgeStopRequested() noexcept;