#include "ClassicPrintQueue.h"

#include <windows.h>
#include <shellapi.h>
#include <cstring>
#include <cwchar>
#include <atomic>
#include <string>
#include <vector>
using ShellExecuteExW_t =
    BOOL(WINAPI*)(SHELLEXECUTEINFOW*);

static std::atomic<ShellExecuteExW_t> g_original{ nullptr };

static HANDLE g_worker = nullptr;
static HANDLE g_stopEvent = nullptr;
static std::atomic<bool> g_debugEnabled{ false };

static void DebugLog(LPCWSTR text)
{
    if (g_debugEnabled.load())
    {
        OutputDebugStringW(text);
    }
}
static int HexValue(wchar_t c)
{
    if (c >= L'0' && c <= L'9')
        return c - L'0';

    if (c >= L'A' && c <= L'F')
        return c - L'A' + 10;

    if (c >= L'a' && c <= L'f')
        return c - L'a' + 10;

    return -1;
}

static std::wstring DecodePrinterUri(LPCWSTR uri)
{
    if (!uri)
        return L"";

    const std::wstring prefix =
        L"ms-print-queue:open?printer=";

    std::wstring value(uri);

    if (value.compare(0, prefix.size(), prefix) != 0)
        return L"";

    value.erase(0, prefix.size());

    // Multiple printers are not handled yet.
    if (value.empty() ||
        value.find(L'&') != std::wstring::npos)
    {
        return L"";
    }

    std::string utf8;

    for (size_t i = 0; i < value.size(); ++i)
    {
        wchar_t c = value[i];

        if (c == L'%')
        {
            if (i + 2 >= value.size())
                return L"";

            int high = HexValue(value[i + 1]);
            int low = HexValue(value[i + 2]);

            if (high < 0 || low < 0)
                return L"";

            utf8.push_back(
                static_cast<char>((high << 4) | low));

            i += 2;
        }
        else
        {
            if (c > 127)
                return L"";

            utf8.push_back(static_cast<char>(c));
        }
    }

    int length = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        utf8.data(),
        static_cast<int>(utf8.size()),
        nullptr,
        0);

    if (length <= 0)
        return L"";

    std::wstring result(length, L'\0');

    if (!MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        utf8.data(),
        static_cast<int>(utf8.size()),
        &result[0],
        length))
    {
        return L"";
    }

    // Reject characters that could corrupt the command line.
    for (wchar_t c : result)
    {
        if (c < 32 || c == L'"')
            return L"";
    }

    if (result.back() == L'\\')
        return L"";

    return result;
}
static std::vector<std::wstring>
DecodePrinterUris(LPCWSTR uri)
{
    std::vector<std::wstring> printers;

    if (!uri)
        return printers;

    const std::wstring prefix =
        L"ms-print-queue:open?";

    std::wstring value(uri);

    if (value.compare(0, prefix.size(), prefix) != 0)
        return printers;

    size_t position = prefix.size();

    while (position < value.size())
    {
        size_t end = value.find(L'&', position);

        std::wstring part = value.substr(
            position, end == std::wstring::npos
                ? std::wstring::npos
                : end - position);

        std::wstring singleUri = prefix + part;

        std::wstring printer =
            DecodePrinterUri(singleUri.c_str());

        if (printer.empty())
            return {};

        printers.push_back(printer);

        if (end == std::wstring::npos)
            break;

        position = end + 1;
    }

    return printers;
}
// Diagnostic hook
static BOOL WINAPI ShellExecuteExW_Hook(
    SHELLEXECUTEINFOW* info)
{
    auto original = g_original.load();

    if (info && info->lpFile)
    {
        try
        {
            auto printers =
                DecodePrinterUris(info->lpFile);

            if (!printers.empty())
            {
                // A single returned process handle cannot
                // represent multiple launched processes.
                if (printers.size() > 1 &&
                    (info->fMask & SEE_MASK_NOCLOSEPROCESS))
                {
                    return original(info);
                }

                DebugLog(L"\n===== CLASSIC PRINT QUEUE =====\n");

                WCHAR systemDirectory[MAX_PATH] = {};

                UINT length = GetSystemDirectoryW(
                    systemDirectory,
                    ARRAYSIZE(systemDirectory));

                if (length > 0 &&
                    length < ARRAYSIZE(systemDirectory))
                {
                    std::wstring rundll =
                        std::wstring(systemDirectory) +
                        L"\\rundll32.exe";

                    bool allOpened = true;

                    for (const auto& printer : printers)
                    {
                        DebugLog(L"Printer: ");
                        DebugLog(printer.c_str());
                        DebugLog(L"\n");

                        std::wstring parameters =
                            L"printui.dll,PrintUIEntry /o /n \"" +
                            printer + L"\"";

                        SHELLEXECUTEINFOW redirect = *info;

                        redirect.lpFile = rundll.c_str();
                        redirect.lpParameters =
                            parameters.c_str();

                        if (original(&redirect))
                        {
                            info->hInstApp = redirect.hInstApp;
                            info->hProcess = redirect.hProcess;

                            DebugLog(L"Classic queue opened.\n");
                        }
                        else
                        {
                            allOpened = false;

                            DebugLog(L"Classic queue launch failed.\n");
                        }
                    }

                    if (allOpened)
                    {
                        DebugLog(L"===============================\n");

                        return TRUE;
                    }
                }

                DebugLog(L"Using original behavior.\n");
            }
        }
        catch (...)
        {
            DebugLog(L"[ClassicPrintQueue] Redirect failed.\n");
        }
    }

    return original(info);
}
// Locate the named import in the loaded module.
static PVOID* FindImport(
    HMODULE module,
    const char* functionName)
{
    auto base = reinterpret_cast<BYTE*>(module);

    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);

    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return nullptr;

    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(
        base + dos->e_lfanew);

    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return nullptr;

    auto directory =
        nt->OptionalHeader.DataDirectory[
            IMAGE_DIRECTORY_ENTRY_IMPORT];

    if (!directory.VirtualAddress)
        return nullptr;

    auto imports =
        reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
            base + directory.VirtualAddress);

    for (; imports->Name; ++imports)
    {
        if (!imports->OriginalFirstThunk ||
            !imports->FirstThunk)
        {
            continue;
        }

        auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(
            base + imports->OriginalFirstThunk);

        auto functions = reinterpret_cast<IMAGE_THUNK_DATA*>(
            base + imports->FirstThunk);

        for (; names->u1.AddressOfData;
             ++names, ++functions)
        {
            if (IMAGE_SNAP_BY_ORDINAL(
                names->u1.Ordinal))
            {
                continue;
            }

            auto importName =
                reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                    base + names->u1.AddressOfData);

            if (strcmp(
                reinterpret_cast<const char*>(
                    importName->Name),
                functionName) == 0)
            {
                return reinterpret_cast<PVOID*>(
                    &functions->u1.Function);
            }
        }
    }

    return nullptr;
}

static bool ReplaceImport(
    PVOID* slot,
    PVOID expected,
    PVOID replacement)
{
    DWORD oldProtect = 0;

    if (!VirtualProtect(
        slot,
        sizeof(PVOID),
        PAGE_READWRITE,
        &oldProtect))
    {
        return false;
    }

    PVOID previous = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(slot),
        replacement,
        expected);

    DWORD unused = 0;

    VirtualProtect(
        slot,
        sizeof(PVOID),
        oldProtect,
        &unused);

    return previous == expected;
}

static DWORD WINAPI PrintQueueWorker(LPVOID parameter)
{
    HANDLE stopEvent = static_cast<HANDLE>(parameter);

    HMODULE module = nullptr;

    DebugLog(L"[ClassicPrintQueue] Waiting for prnntfy.dll\n");

    // Wait until Windows loads the printer notification DLL.
    while (WaitForSingleObject(stopEvent, 250) == WAIT_TIMEOUT)
    {
        if (GetModuleHandleExW(
            0, L"prnntfy.dll", &module))
        {
            break;
        }
    }

    if (!module)
        return 0;

    DebugLog(L"[ClassicPrintQueue] prnntfy.dll found.\n");

    PVOID* slot = FindImport(
        module,
        "ShellExecuteExW");

    if (!slot)
    {
        DebugLog(L"[ClassicPrintQueue] Import not found.\n");

        FreeLibrary(module);
        return 0;
    }

    PVOID original = *slot;

    HMODULE shell32 = GetModuleHandleW(L"shell32.dll");

    if (!shell32 ||
        original != reinterpret_cast<PVOID>(
            GetProcAddress(shell32, "ShellExecuteExW")))
    {
        DebugLog(L"[ClassicPrintQueue] Import verification failed.\n");

        FreeLibrary(module);
        return 0;
    }

    g_original.store(
        reinterpret_cast<ShellExecuteExW_t>(original));

    PVOID hook =
        reinterpret_cast<PVOID>(ShellExecuteExW_Hook);

    if (!ReplaceImport(slot, original, hook))
    {
        DebugLog(L"[ClassicPrintQueue] Hook failed.\n");

        FreeLibrary(module);
        return 0;
    }

    DebugLog(L"[ClassicPrintQueue] Hook installed.\n");

    WaitForSingleObject(stopEvent, INFINITE);

    if (ReplaceImport(slot, hook, original))
        DebugLog(L"[ClassicPrintQueue] Hook removed.\n");

    FreeLibrary(module);

    return 0;
}

bool StartClassicPrintQueue(bool debugEnabled)
{
    g_debugEnabled.store(debugEnabled);

    if (g_worker)
        return true;

    g_stopEvent = CreateEventW(
        nullptr, TRUE, FALSE, nullptr);

    if (!g_stopEvent)
        return false;

    g_worker = CreateThread(
        nullptr,
        0,
        PrintQueueWorker,
        g_stopEvent,
        0,
        nullptr);

    if (!g_worker)
    {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;

        return false;
    }

    return true;
}

void StopClassicPrintQueue()
{
    if (!g_worker)
        return;

    SetEvent(g_stopEvent);

    WaitForSingleObject(g_worker, INFINITE);

    CloseHandle(g_worker);
    CloseHandle(g_stopEvent);

    g_worker = nullptr;
    g_stopEvent = nullptr;
}