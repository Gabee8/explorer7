#pragma once
#include <windows.h>

// Internal entry points, linked into wrp64.dll.
extern "C" DWORD WINAPI StartAeroBridge();
extern "C" DWORD WINAPI StopAeroBridge(DWORD timeoutMs);
