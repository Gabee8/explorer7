#include "AltTabIntegration.h"
#include "AltTabDebugLog.h"
#include "AltTabCompatibility.h"
#include <docobj.h>
#include <initguid.h>
#include <shlguid.h>
#include <strsafe.h>
#include <string>
#include <objbase.h>
#include <winver.h>
#include <vector>

#pragma comment(lib, "version.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")

namespace {
HANDLE worker = nullptr;
HANDLE stopEvent = nullptr;
LONG attempted = 0;
constexpr CLSID AltTabSSO = {0xA1607060,0x5D4C,0x467A,{0xB7,0x11,0x2B,0x59,0xA6,0xF2,0x59,0x57}};

void Log(const wchar_t* message, HRESULT hr = S_OK)
{
    wchar_t text[512];
    StringCchPrintfW(text, ARRAYSIZE(text),
        L"[Explorer7/AltTab] %ls (0x%08lX)\n", message,
        static_cast<unsigned long>(hr));
    AltTabDebugLog(text);
}

bool ShellReady()
{
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    HWND desktop = GetShellWindow();
    DWORD a = 0, b = 0;
    if (!tray || !desktop) return false;
    GetWindowThreadProcessId(tray, &a);
    GetWindowThreadProcessId(desktop, &b);
    return a == GetCurrentProcessId() && b == GetCurrentProcessId();
}

struct Handle {
    HANDLE value;
    ~Handle() { if (value) CloseHandle(value); }
};

struct Apartment {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

struct ActContext {
    HANDLE value = INVALID_HANDLE_VALUE;
    ULONG_PTR cookie = 0;
    bool active = false;
    bool Initialize()
    {
        HMODULE owner = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&Log), &owner))
            return false;
        ACTCTXW context = {};
        context.cbSize = sizeof(context);
        context.dwFlags = ACTCTX_FLAG_HMODULE_VALID |
                          ACTCTX_FLAG_RESOURCE_NAME_VALID;
        context.hModule = owner;
        context.lpResourceName = MAKEINTRESOURCEW(2);
        value = CreateActCtxW(&context);
        if (value == INVALID_HANDLE_VALUE) return false;
        active = ActivateActCtx(value, &cookie) != FALSE;
        return active;
    }
    ~ActContext()
    {
        if (active) DeactivateActCtx(0, cookie);
        if (value != INVALID_HANDLE_VALUE) ReleaseActCtx(value);
    }
};

std::wstring AltTabPath()
{
    wchar_t image[32768] = {};

    DWORD n = GetModuleFileNameW(
        nullptr, image, ARRAYSIZE(image));

    if (!n || n >= ARRAYSIZE(image))
        return {};

    std::wstring path(image, n);

    auto slash = path.find_last_of(L"\\/");

    if (slash == std::wstring::npos)
        return {};

    path.resize(slash);
    path += L"\\AltTab.dll";

    // Elsődleges: Explorer7 saját mappája
    DWORD attrs = GetFileAttributesW(path.c_str());

    if (attrs != INVALID_FILE_ATTRIBUTES)
    {
        Log(L"Using local AltTab.dll");
        return path;
    }

    DWORD error = GetLastError();

    if (error != ERROR_FILE_NOT_FOUND &&
        error != ERROR_PATH_NOT_FOUND)
        return {};

    // Másodlagos: System32
    wchar_t systemDir[MAX_PATH] = {};

    UINT length = GetSystemDirectoryW(
        systemDir, ARRAYSIZE(systemDir));

    if (!length || length >= ARRAYSIZE(systemDir))
        return {};

    path = systemDir;
    path += L"\\AltTab.dll";

    attrs = GetFileAttributesW(path.c_str());

    if (attrs != INVALID_FILE_ATTRIBUTES &&
        !(attrs & FILE_ATTRIBUTE_DIRECTORY))
    {
        Log(L"Using System32 AltTab.dll");
        return path;
    }

    return {};
}
bool IsCompatibleAltTab(const std::wstring& path)
{
    DWORD unused = 0;

    DWORD bytes = GetFileVersionInfoSizeW(
        path.c_str(), &unused);

    if (!bytes)
        return false;

    std::vector<BYTE> data(bytes);

    if (!GetFileVersionInfoW(
        path.c_str(), 0, bytes, data.data()))
        return false;

    LPVOID value = nullptr;
    UINT size = 0;

    if (!VerQueryValueW(
        data.data(), L"\\", &value, &size))
        return false;

    if (!value || size < sizeof(VS_FIXEDFILEINFO))
        return false;

    auto info = static_cast<VS_FIXEDFILEINFO*>(value);

    if (info->dwSignature != 0xFEEF04BD)
        return false;

    DWORD major = HIWORD(info->dwFileVersionMS);
    DWORD minor = LOWORD(info->dwFileVersionMS);
    DWORD build = HIWORD(info->dwFileVersionLS);
    DWORD revision = LOWORD(info->dwFileVersionLS);

    wchar_t buffer[256] = {};

    StringCchPrintfW(
        buffer,
        ARRAYSIZE(buffer),
        L"[Explorer7/AltTab] DLL version: %u.%u.%u.%u\n",
        major, minor, build, revision);

    AltTabDebugLog(buffer);

    return info->dwFileType == VFT_DLL &&
           major == 6 &&
           minor == 1 &&
           (build == 7600 || build == 7601);
}

DWORD Run(HANDLE stop)
{
    ULONGLONG start = GetTickCount64();
    while (!ShellReady())
    {
        if (WaitForSingleObject(stop, 250) != WAIT_TIMEOUT)
            return ERROR_CANCELLED;
        if (GetTickCount64() - start >= 30000)
        {
            Log(L"Shell readiness timeout");
            return ERROR_TIMEOUT;
        }
    }

    auto path = AltTabPath();
    DWORD attrs = path.empty() ? INVALID_FILE_ATTRIBUTES :
        GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY))
    {
        Log(L"AltTab.dll missing; no component started");
        return ERROR_FILE_NOT_FOUND;
    }
if (!IsCompatibleAltTab(path))
{
    Log(L"Incompatible AltTab.dll version");
    return ERROR_REVISION_MISMATCH;
}
    // Same name used by the standalone loader. Never run both.
    Handle instance{CreateMutexW(nullptr, FALSE, L"Local\\AltTabLoader")};
    DWORD mutexError = GetLastError();
    if (!instance.value) return mutexError;
    if (mutexError == ERROR_ALREADY_EXISTS)
    {
        Log(L"Standalone loader already running; skipped");
        return ERROR_ALREADY_EXISTS;
    }
    if (GetModuleHandleW(L"AltTab.dll"))
    {
        Log(L"AltTab.dll already present in Explorer; skipped");
        return ERROR_ALREADY_EXISTS;
    }

    Apartment apartment;
    if (FAILED(apartment.hr))
    {
        Log(L"COM initialization failed", apartment.hr);
        return ERROR_GEN_FAILURE;
    }
    ActContext act;
    if (!act.Initialize())
    {
        Log(L"Common Controls activation failed", HRESULT_FROM_WIN32(GetLastError()));
        return ERROR_GEN_FAILURE;
    }
    if (WaitForSingleObject(stop, 0) != WAIT_TIMEOUT)
        return ERROR_CANCELLED;
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
    {
        Log(L"AltTab.dll load failed", HRESULT_FROM_WIN32(GetLastError()));
        return ERROR_MOD_NOT_FOUND;
    }
    wchar_t actual[32768] = {};
    DWORD n = GetModuleFileNameW(module, actual, ARRAYSIZE(actual));
    if (!n || n >= ARRAYSIZE(actual) || lstrcmpiW(actual, path.c_str()) != 0)
    {
        Log(L"Unexpected module path; skipped");
        FreeLibrary(module);
        return ERROR_INVALID_DATA;
    }
    // A single attempt per Explorer lifetime: callbacks cannot safely be hot-unloaded.
    Log(L"AltTab.dll loaded");
    if (!AltTabCompatibility_Install(module))
    {
        Log(L"Compatibility/local theme initialization failed; baseline shell retained");
        // Even a partially patched module must stay mapped until process exit.
        return ERROR_GEN_FAILURE;
    }
    using ClassObject = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    auto getClass = reinterpret_cast<ClassObject>(GetProcAddress(module, "DllGetClassObject"));
    IClassFactory* factory = nullptr;
    IOleCommandTarget* object = nullptr;
    HRESULT hr = getClass ? getClass(AltTabSSO, IID_PPV_ARGS(&factory)) : E_NOINTERFACE;
    Log(L"DllGetClassObject", hr);
    if (SUCCEEDED(hr) && factory)
    {
        hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&object));
        factory->Release();
        Log(L"CreateInstance", hr);
        if (SUCCEEDED(hr) && object)
        {
            hr = object->Exec(&CGID_ShellServiceObject, 2, 0, nullptr, nullptr);
            Log(L"Exec", hr);
            if (SUCCEEDED(hr))
            {
                Log(L"AltTab initialized");
                bool running = true;
                MSG msg = {};
                while (running)
                {
                    DWORD result = MsgWaitForMultipleObjectsEx(
                        1, &stop, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                    if (result != WAIT_OBJECT_0 + 1) break;
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                    {
                        if (msg.message == WM_QUIT) { running = false; break; }
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0)
                        { running = false; break; }
                    }
                }
            }
        }
    }
    AltTabCompatibility_BeginShutdown();
    if (object) object->Release();
    // In-flight callbacks and theme handles may outlive Release. Do not unload
    // the legacy module, unmap theme sections or restore patched imports here.
    Log(L"Worker stopped; module and context retained until process exits", hr);
    return SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_GEN_FAILURE;
}

DWORD WINAPI Worker(LPVOID argument)
{
    Handle event{static_cast<HANDLE>(argument)};
    try { return Run(event.value); }
    catch (...) { AltTabCompatibility_BeginShutdown(); Log(L"Worker C++ exception"); return ERROR_GEN_FAILURE; }
}
}

void StartEmbeddedAltTab()
{
    if (InterlockedCompareExchange(&attempted, 1, 0) != 0) return;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&Worker), &self)) return;
    stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent) return;
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), stopEvent, GetCurrentProcess(),
        &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
    {
        CloseHandle(stopEvent); stopEvent = nullptr; return;
    }
    worker = CreateThread(nullptr, 0, &Worker, copy, 0, nullptr);
    if (!worker)
    {
        CloseHandle(copy); CloseHandle(stopEvent); stopEvent = nullptr;
    }
}

void StopEmbeddedAltTab()
{
    if (!worker) return;
    SetEvent(stopEvent);
    if (WaitForSingleObject(worker, 3500) != WAIT_OBJECT_0)
        Log(L"Worker pending; no forced termination");
    CloseHandle(worker); worker = nullptr;
    CloseHandle(stopEvent); stopEvent = nullptr;
}
