#pragma once
#include <windows.h>

// Called only by the actual shell's desktop loop, never inside DllMain.
void StartEmbeddedAltTab();
void StopEmbeddedAltTab();
