#pragma once

#include <windows.h>
#include <string>
bool ShowAutoPlayDialog(const std::wstring& drivePath);
std::wstring ExtractAutoPlayDrive(const std::wstring& title);
void CloseAutoPlayDialog();
