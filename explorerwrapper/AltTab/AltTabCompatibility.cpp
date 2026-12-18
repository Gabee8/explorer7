#include "AltTabCompatibility.h"
#include "AltTabDebugLog.h"
#include "AltTabIcons.h"
#include <cstring>
#include <new>
#include <atomic>
#include <dwmapi.h>
#include <uxtheme.h>
#include <strsafe.h>
#include <delayimp.h>
#include <string>
#include "../OSVersion.h"

#pragma comment(lib, "dwmapi.lib")

typedef HRESULT(WINAPI* DwmpActivateLivePreview_t)(
    BOOL,
    HWND,
    HWND,
    UINT,
    UINT_PTR);

static DwmpActivateLivePreview_t g_original = nullptr;

static void ProbeLocalTheme();
struct LocalThemeFile
{
    char header[7];
    LPVOID sharableSectionView;
    HANDLE hSharableSection;
    LPVOID nsSectionView;
    HANDLE hNsSection;
    char end[3];
};

static LocalThemeFile g_localTheme = {};
static bool g_localThemeReady = false;

using OpenThemeDataFromFile_t = HTHEME(WINAPI*)(
    LocalThemeFile*,
    HWND,
    LPCWSTR,
    DWORD);

static OpenThemeDataFromFile_t g_openThemeFromFile = nullptr;

static HRESULT WINAPI DwmpActivateLivePreview_Compat(
    BOOL fActivate,
    HWND hPeekWnd,
    HWND hTopmostWnd,
    UINT uPeekType)
{
    if (!g_original)
        return E_FAIL;

    return g_original(
        fActivate,
        hPeekWnd,
        hTopmostWnd,
        uPeekType,
        0);
}

static bool ReplaceIATEntry(
    ULONG_PTR* entry,
    ULONG_PTR value)
{
    DWORD oldProtect = 0;

    if (!VirtualProtect(
        entry,
        sizeof(ULONG_PTR),
        PAGE_READWRITE,
        &oldProtect))
    {
        return false;
    }

    InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(entry),
        reinterpret_cast<PVOID>(value));

    DWORD temp = 0;

    VirtualProtect(
        entry,
        sizeof(ULONG_PTR),
        oldProtect,
        &temp);

    return true;
}


struct ImportHook
{
    ULONG_PTR* entry = nullptr;
    ULONG_PTR original = 0;
};
static ImportHook g_dwm, g_icons, g_windowFilter;
//teszt
static ImportHook g_theme;
static HMODULE g_themeModule = nullptr;
static decltype(&OpenThemeData) g_openTheme = nullptr;

static decltype(&SendMessageCallbackW) g_send = nullptr;
static std::atomic<bool> g_enabled{ false };
static std::atomic<bool> g_stopping{ false };

static ULONG_PTR* FindImport(HMODULE module, const char* dll,
    const char* name, WORD ordinal)
{
    if (!module) return nullptr;
    auto base = reinterpret_cast<BYTE*>(module);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!rva) return nullptr;
    auto d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + rva);
    for (; d->Name; ++d)
    {
        if (_stricmp(reinterpret_cast<const char*>(base + d->Name), dll)) continue;
        if (!d->OriginalFirstThunk) return nullptr;
        auto a = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto b = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; a->u1.AddressOfData; ++a, ++b)
        {
            bool match = false;
            if (IMAGE_SNAP_BY_ORDINAL(a->u1.Ordinal))
                match = !name && IMAGE_ORDINAL(a->u1.Ordinal) == ordinal;
            else if (name)
            {
                auto n = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + a->u1.AddressOfData);
                match = strcmp(reinterpret_cast<const char*>(n->Name), name) == 0;
            }
            if (match) return &b->u1.Function;
        }
    }
    return nullptr;
}
static ULONG_PTR* FindDelayImport(
    HMODULE module,
    const char* dll,
    const char* name)
{
    if (!module)
        return nullptr;

    auto base = reinterpret_cast<BYTE*>(module);

    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);

    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return nullptr;

    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(
        base + dos->e_lfanew);

    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return nullptr;

    const auto& dir =
        nt->OptionalHeader.DataDirectory[
            IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];

    if (!dir.VirtualAddress || !dir.Size)
        return nullptr;

    auto desc = reinterpret_cast<ImgDelayDescr*>(
        base + dir.VirtualAddress);

    DWORD count = dir.Size / sizeof(ImgDelayDescr);

    for (DWORD i = 0; i < count; ++i, ++desc)
    {
        if (!desc->rvaDLLName)
            break;

        if (!(desc->grAttrs & dlattrRva))
            continue;

        const char* dllName =
            reinterpret_cast<const char*>(
                base + desc->rvaDLLName);

        if (_stricmp(dllName, dll) != 0)
            continue;

        if (!desc->rvaINT || !desc->rvaIAT)
            continue;

        auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(
            base + desc->rvaINT);

        auto iat = reinterpret_cast<IMAGE_THUNK_DATA*>(
            base + desc->rvaIAT);

        for (; names->u1.AddressOfData; ++names, ++iat)
        {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                continue;

            auto importName =
                reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                    base + names->u1.AddressOfData);

            if (strcmp(
                reinterpret_cast<const char*>(importName->Name),
                name) == 0)
            {
                return &iat->u1.Function;
            }
        }
    }

    return nullptr;
}

static bool Patch(ImportHook& hook, ULONG_PTR* entry, ULONG_PTR replacement)
{
    if (!entry) return false;
    hook.original = *entry;
    if (!ReplaceIATEntry(entry, replacement)) return false;
    hook.entry = entry;
    return true;
}

static void Restore(ImportHook& hook)
{
    if (hook.entry && ReplaceIATEntry(hook.entry, hook.original))
        hook.entry = nullptr;
}
static HTHEME WINAPI OpenThemeData_Compat(
    HWND hwnd,
    LPCWSTR classList)
{
    if (g_localThemeReady &&
        g_openThemeFromFile &&
        classList &&
        lstrcmpiW(classList, L"AltTab") == 0)
    {
        DWORD flags = 2;

        UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0;

        if (!dpi)
            dpi = GetDpiForSystem();

        if (dpi != 96)
            flags |= 1u;

        HTHEME theme = g_openThemeFromFile(
            &g_localTheme,
            hwnd,
            classList,
            flags);

        if (theme)
        {
            AltTabDebugLog(
                L"[AltTab Theme] OpenThemeDataFromFile: OK\n");

            return theme;
        }

        AltTabDebugLog(
            L"[AltTab Theme] OpenThemeDataFromFile: FAILED\n");
    }

    AltTabDebugLog(
        L"[AltTab Theme] Using system theme.\n");

    return g_openTheme(hwnd, classList);
}

static bool InstallThemeTrace(HMODULE module)
{
    if (g_theme.entry)
        return g_localThemeReady;

    auto entry = FindDelayImport(
        module,
        "uxtheme.dll",
        "OpenThemeData");

    if (!entry)
    {
        AltTabDebugLog(
            L"[AltTab Theme] Delay import not found.\n");

        return false;
    }

    AltTabDebugLog(
        L"[AltTab Theme] Delay import found.\n");

    g_themeModule = LoadLibraryExW(
        L"uxtheme.dll",
        nullptr,
        LOAD_LIBRARY_SEARCH_SYSTEM32);

    if (!g_themeModule)
        return false;
    ProbeLocalTheme();
    if (!g_localThemeReady)
    {
        FreeLibrary(g_themeModule);
        g_themeModule = nullptr;
        return false;
    }
    g_openTheme =
        reinterpret_cast<decltype(g_openTheme)>(
            GetProcAddress(
                g_themeModule,
                "OpenThemeData"));

    if (g_openTheme &&
        Patch(
            g_theme,
            entry,
            reinterpret_cast<ULONG_PTR>(&OpenThemeData_Compat)))
    {
        AltTabDebugLog(
            L"[AltTab Theme] Delay hook installed.\n");

        return true;
    }

    // The local theme context is retained for process lifetime.
    AltTabDebugLog(
        L"[AltTab Theme] Delay hook installation failed.\n");
    return false;
}
static void ProbeLocalTheme()
{
    // The existing shell folder provides the theme; do not copy any resources.
    wchar_t image[32768] = {};
    DWORD n = GetModuleFileNameW(nullptr, image, ARRAYSIZE(image));
    if (!n || n >= ARRAYSIZE(image))
        return;
    std::wstring fullPath(image, n);
    auto slash = fullPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return;
    fullPath.resize(slash);
    fullPath += L"\\theme\\aero.msstyles";
    const wchar_t* path = fullPath.c_str();
    AltTabDebugLog(L"[AltTab Theme] Local theme path: ");
    AltTabDebugLog(path);
    AltTabDebugLog(L"\n");

    using GetThemeDefaults_t = HRESULT(WINAPI*)(
        LPCWSTR,
        LPWSTR,
        DWORD,
        LPWSTR,
        DWORD);

    auto GetDefaults =
        reinterpret_cast<GetThemeDefaults_t>(
            GetProcAddress(
                g_themeModule,
                MAKEINTRESOURCEA(7)));

    if (!GetDefaults)
    {
        AltTabDebugLog(
            L"[AltTab Theme] GetThemeDefaults unavailable.\n");

        return;
    }

    wchar_t color[MAX_PATH] = {};
    wchar_t size[MAX_PATH] = {};

    HRESULT hr = GetDefaults(
        path,
        color,
        ARRAYSIZE(color),
        size,
        ARRAYSIZE(size));

    wchar_t buffer[512] = {};

    StringCchPrintfW(
        buffer,
        ARRAYSIZE(buffer),
        L"[AltTab Theme] GetThemeDefaults: 0x%08lX\n"
        L"Color: %ls\n"
        L"Size: %ls\n",
        static_cast<unsigned long>(hr),
        color,
        size);

    AltTabDebugLog(buffer);
    if (FAILED(hr))
    return;

using LoaderLoadTheme_t = HRESULT(WINAPI*)(
    HANDLE,
    HINSTANCE,
    LPCWSTR,
    LPCWSTR,
    LPCWSTR,
    HANDLE*,
    LPWSTR,
    int,
    HANDLE*,
    LPWSTR,
    int,
    PVOID,
    HANDLE*,
    int,
    int);
using LoaderLoadThemeWin10_t = HRESULT(WINAPI*)(
    HANDLE,
    HINSTANCE,
    LPCWSTR,
    LPCWSTR,
    LPCWSTR,
    HANDLE*,
    LPWSTR,
    int,
    HANDLE*,
    LPWSTR,
    int,
    PVOID,
    HANDLE*,
    int,
    int,
    BOOL);
auto LoadTheme =
    reinterpret_cast<LoaderLoadTheme_t>(
        GetProcAddress(
            g_themeModule,
            MAKEINTRESOURCEA(92)));

g_openThemeFromFile =
    reinterpret_cast<OpenThemeDataFromFile_t>(
        GetProcAddress(
            g_themeModule,
            MAKEINTRESOURCEA(16)));

if (!LoadTheme || !g_openThemeFromFile)
{
    AltTabDebugLog(
        L"[AltTab Theme] Theme functions unavailable.\n");

    return;
}

HANDLE shared = nullptr;
HANDLE nonShared = nullptr;

if (g_osVersion.BuildNumber() < 20000)
{
    auto LoadThemeWin10 =
        reinterpret_cast<LoaderLoadThemeWin10_t>(
            LoadTheme);

    AltTabDebugLog(
        L"[AltTab Theme] Using Windows 10 loader.\n");

    hr = LoadThemeWin10(
        nullptr,
        nullptr,
        path,
        color,
        size,
        &shared,
        nullptr,
        0,
        &nonShared,
        nullptr,
        0,
        nullptr,
        nullptr,
        0,
        0,
        FALSE);
}
else
{
    AltTabDebugLog(
        L"[AltTab Theme] Using Windows 11 loader.\n");

    hr = LoadTheme(
        nullptr,
        nullptr,
        path,
        color,
        size,
        &shared,
        nullptr,
        0,
        &nonShared,
        nullptr,
        0,
        nullptr,
        nullptr,
        0,
        0);
}

StringCchPrintfW(
    buffer,
    ARRAYSIZE(buffer),
    L"[AltTab Theme] LoaderLoadTheme: 0x%08lX\n",
    static_cast<unsigned long>(hr));

AltTabDebugLog(buffer);

if (SUCCEEDED(hr) && shared && nonShared)
{
    g_localTheme.hSharableSection = shared;
    g_localTheme.hNsSection = nonShared;

    g_localTheme.sharableSectionView =
        MapViewOfFile(shared, FILE_MAP_READ, 0, 0, 0);

    g_localTheme.nsSectionView =
        MapViewOfFile(nonShared, FILE_MAP_READ, 0, 0, 0);

    if (g_localTheme.sharableSectionView &&
        g_localTheme.nsSectionView)
    {
        memcpy(g_localTheme.header, "thmfile", 7);
        memcpy(g_localTheme.end, "end", 3);

        g_localThemeReady = true;

        AltTabDebugLog(
            L"[AltTab Theme] Local theme ready.\n");

        return;
    }
}

if (g_localTheme.sharableSectionView)
    UnmapViewOfFile(g_localTheme.sharableSectionView);

if (g_localTheme.nsSectionView)
    UnmapViewOfFile(g_localTheme.nsSectionView);

if (shared)
    CloseHandle(shared);

if (nonShared)
    CloseHandle(nonShared);

g_localTheme = {};
g_localThemeReady = false;

AltTabDebugLog(
    L"[AltTab Theme] Local theme loading failed.\n");
}
// Background-window filtering adapted from win7-alttab-loader by aubymori.
using IsShellWindow_t = BOOL(WINAPI*)(HWND);
using GhostWindowFromHungWindow_t = HWND(WINAPI*)(HWND);
static decltype(&IsWindowEnabled) g_isWindowEnabled = nullptr;
static IsShellWindow_t g_isShellFrame = nullptr;
static IsShellWindow_t g_isShellManaged = nullptr;
static GhostWindowFromHungWindow_t g_ghostWindow = nullptr;

static BOOL WINAPI IsWindowEnabled_Compat(HWND hwnd)
{
    if (!g_isWindowEnabled(hwnd))
        return FALSE;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED,
        &cloaked, sizeof(cloaked))) && cloaked != 0)
        return FALSE;

    // Preserve visible shell frames, except hung-window ghosts.
    if (g_isShellFrame && g_isShellManaged && g_ghostWindow)
    {
        if (g_isShellFrame(hwnd) && !g_ghostWindow(hwnd))
            return TRUE;

        if (g_isShellManaged(hwnd) && !GetPropW(hwnd,
            L"Microsoft.Windows.ShellManagedWindowAsNormalWindow"))
            return FALSE;
    }
    return TRUE;
}

static void InstallWindowFilter(HMODULE module)
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return;
    g_isShellFrame = reinterpret_cast<IsShellWindow_t>(GetProcAddress(
        user32, MAKEINTRESOURCEA(2573)));
    g_isShellManaged = reinterpret_cast<IsShellWindow_t>(GetProcAddress(
        user32, MAKEINTRESOURCEA(2574)));
    g_ghostWindow = reinterpret_cast<GhostWindowFromHungWindow_t>(GetProcAddress(
        user32, "GhostWindowFromHungWindow"));

    auto entry = FindImport(module, "user32.dll", "IsWindowEnabled", 0);
    if (entry)
    {
        g_isWindowEnabled = reinterpret_cast<decltype(g_isWindowEnabled)>(*entry);
        if (Patch(g_windowFilter, entry,
            reinterpret_cast<ULONG_PTR>(&IsWindowEnabled_Compat)))
        {
            AltTabDebugLog(L"[AltTabCompatibility] IsWindowEnabled patched.\n");
            if (!g_isShellFrame || !g_isShellManaged || !g_ghostWindow)
                AltTabDebugLog(L"[AltTabCompatibility] Shell helpers unavailable; cloak filter only.\n");
            return;
        }
    }
    AltTabDebugLog(L"[AltTabCompatibility] Optional window filter unavailable.\n");
}

struct IconRequest
{
    SENDASYNCPROC callback;
    ULONG_PTR data;
};

static void CALLBACK IconCallback(HWND hwnd, UINT msg, ULONG_PTR data, LRESULT result)
{
    auto request = reinterpret_cast<IconRequest*>(data);
    auto callback = request->callback;
    auto originalData = request->data;
    delete request;
    if (g_stopping.load()) return;
    if (g_enabled.load() && msg == WM_GETICON && !result)
    {
        // Match the original mod's shell-frame restriction.
        using IsShellFrameWindow_t = BOOL(WINAPI*)(HWND);
        auto isFrame = reinterpret_cast<IsShellFrameWindow_t>(GetProcAddress(
            GetModuleHandleW(L"user32.dll"), MAKEINTRESOURCEA(2573)));
        if (isFrame && isFrame(hwnd))
        {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE)
                result = reinterpret_cast<LRESULT>(AltTabIcons_GetUWPIcon(hwnd));
            if (SUCCEEDED(hr)) CoUninitialize();
        }
    }
    // The legacy callback receives ownership of a generated icon, as in the original mod.
    if (!g_stopping.load())
        callback(hwnd, msg, originalData, result);
}

static BOOL WINAPI SendMessageCallback_Compat(HWND hwnd, UINT msg, WPARAM wp,
    LPARAM lp, SENDASYNCPROC callback, ULONG_PTR data)
{
    if (g_stopping.load()) return FALSE;
    if (!g_enabled.load() || msg != WM_GETICON || !callback)
        return g_send(hwnd, msg, wp, lp, callback, data);
    auto request = new (std::nothrow) IconRequest{ callback, data };
    if (!request) return g_send(hwnd, msg, wp, lp, callback, data);
    BOOL ok = g_send(hwnd, msg, wp, lp, IconCallback, reinterpret_cast<ULONG_PTR>(request));
    if (!ok) delete request;
    return ok;
}

bool AltTabCompatibility_Install(HMODULE module)
{
    if (g_dwm.entry) return true;
    auto dwm = FindImport(module, "dwmapi.dll", nullptr, 113);
    if (!dwm) return false;
    g_original = reinterpret_cast<DwmpActivateLivePreview_t>(*dwm);
    if (!Patch(g_dwm, dwm, reinterpret_cast<ULONG_PTR>(&DwmpActivateLivePreview_Compat)))
        return false;
    AltTabDebugLog(L"[AltTabCompatibility] DWM ordinal 113 patched.\n");
    InstallWindowFilter(module);
    //teszt
    if (!InstallThemeTrace(module))
    {
        AltTabCompatibility_Uninstall();
        return false;
    }

    auto icons = FindImport(module, "user32.dll", "SendMessageCallbackW", 0);
    if (icons)
    {
        g_send = reinterpret_cast<decltype(g_send)>(*icons);
        if (Patch(g_icons, icons, reinterpret_cast<ULONG_PTR>(&SendMessageCallback_Compat)))
        {
            // Keep callback code mapped until this dedicated host process exits.
            HMODULE pinned = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&IconCallback), &pinned);
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(module), &pinned);
            g_enabled.store(true);
            AltTabDebugLog(L"[AltTabCompatibility] Icon callback patched.\n");
            return true;
        }
    }
    AltTabDebugLog(L"[AltTabCompatibility] Optional icon hook unavailable.\n");
    return true;
}

void AltTabCompatibility_BeginShutdown()
{
    g_stopping.store(true);
    g_enabled.store(false);
}

void AltTabCompatibility_Uninstall()
{
    AltTabCompatibility_BeginShutdown();

    Restore(g_theme);
   if (!g_theme.entry &&
    g_themeModule &&
    !g_localThemeReady)
{
    FreeLibrary(g_themeModule);
    g_themeModule = nullptr;
    g_openTheme = nullptr;
}
    Restore(g_windowFilter);
    Restore(g_icons);
    Restore(g_dwm);

    AltTabDebugLog(
        L"[AltTabCompatibility] Uninstall requested.\n");
}
