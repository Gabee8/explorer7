#pragma once

#include <windows.h>
#pragma comment(lib, "advapi32.lib")

// Same registry setting and default as Aero Notification Bridge.
// Loaded once per process; changing it requires an Explorer restart.
inline bool AltTabDebugLogEnabled()
{
    static const bool enabled = []() -> bool
    {
        DWORD value = 0;
        DWORD size = sizeof(value);
        return RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
            L"AeroEnableDebugLog",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &size) == ERROR_SUCCESS && value != 0;
    }();
    return enabled;
}

inline void AltTabDebugLog(const wchar_t* message)
{
    const DWORD lastError = GetLastError();
    if (AltTabDebugLogEnabled())
        OutputDebugStringW(message);
    SetLastError(lastError);
}
