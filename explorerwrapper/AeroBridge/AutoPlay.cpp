#include "AutoPlay.h"
#include "resource.h"
#include <commctrl.h>
#include <iostream>
#include <uxtheme.h>
#include <shellapi.h>
#include <vector>
#include <shlwapi.h>
#include <cwchar>
#include <gdiplus.h>
#include <cwctype>
#include <set>
#include <shlobj.h>
#include <winioctl.h>
#include <ntddcdrm.h>
#include <imapi2.h>
#include <wrl/client.h>
#include <oleauto.h>
#include "DebugLog.h"
#include "AeroModule.h"

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

#pragma comment(linker, \
    "/manifestdependency:\"type='win32' \
    name='Microsoft.Windows.Common-Controls' \
    version='6.0.0.0' \
    processorArchitecture='*' \
    publicKeyToken='6595b64144ccf1df' \
    language='*'\"")

static HWND activeAutoPlayDialog = nullptr;
static constexpr UINT_PTR AutoPlayStopTimer = 100;

static void LoadDriveInfo(HWND hDlg, const std::wstring& drivePath)
{
    SHFILEINFOW sfi = {};

    if (SHGetFileInfoW(
        drivePath.c_str(),
        0,
        &sfi,
        sizeof(sfi),
        SHGFI_ICON | SHGFI_LARGEICON | SHGFI_DISPLAYNAME))
    {
        SetDlgItemTextW(
            hDlg,
            IDC_AUTOPLAY_TITLE,
            sfi.szDisplayName);

        HWND hIconControl =
            GetDlgItem(hDlg, IDC_AUTOPLAY_ICON);

        SendMessageW(
            hIconControl,
            STM_SETICON,
            reinterpret_cast<WPARAM>(sfi.hIcon),
            0);
        // Meghajtóikon az ablak címsorában
        SendMessageW(hDlg, WM_SETICON, ICON_SMALL,
            reinterpret_cast<LPARAM>(sfi.hIcon));

        SendMessageW(hDlg, WM_SETICON, ICON_BIG,
            reinterpret_cast<LPARAM>(sfi.hIcon));
        SetPropW(hDlg, L"DriveIcon", sfi.hIcon);
    }
}

static void LoadActionIcons(HWND hDlg, HWND hList)
{
    HIMAGELIST images = ImageList_Create(
        32, 32, ILC_COLOR32 | ILC_MASK, 2, 1);

    if (!images)
        return;

    SHFILEINFOW sfi = {};

    // Mappa ikon
    if (SHGetFileInfoW(
        L"folder",
        FILE_ATTRIBUTE_DIRECTORY,
        &sfi,
        sizeof(sfi),
        SHGFI_ICON |
        SHGFI_LARGEICON |
        SHGFI_USEFILEATTRIBUTES))
    {
        ImageList_AddIcon(images, sfi.hIcon);
        DestroyIcon(sfi.hIcon);
    }
    else
    {
        ImageList_AddIcon(images,
            LoadIconW(nullptr, IDI_APPLICATION));
    }

    // Semmilyen művelet – ideiglenes ikon
   // Semmilyen művelet – shell32.dll, 338-as resource ID
    HICON hNoAction = nullptr;

    ExtractIconExW(
        L"shell32.dll",
        -338,
        &hNoAction,
        nullptr,
        1);

    if (hNoAction)
    {
        ImageList_AddIcon(images, hNoAction);
        DestroyIcon(hNoAction);
    }
    else
    {
        ImageList_AddIcon(images,
            LoadIconW(nullptr, IDI_ERROR));
    }

    ListView_SetImageList(hList, images, LVSIL_NORMAL);

    SetPropW(hDlg, L"ActionImages", images);

    // Sormagasság beállításához
    HIMAGELIST rowImages = ImageList_Create(
        32, 36, ILC_COLOR32 | ILC_MASK, 1, 1);

    if (rowImages)
    {
        ListView_SetImageList(
            hList, rowImages, LVSIL_SMALL);

        SetPropW(hDlg, L"RowImages", rowImages);
    }
    else
    {
        ListView_SetImageList(
            hList, images, LVSIL_SMALL);
    }
}
enum class AutoPlayActionType
{
    OpenFolder,
    NoAction,
    RegisteredHandler
};
struct AutoPlayHandler
{
    AutoPlayActionType type =
        AutoPlayActionType::RegisteredHandler;

    std::wstring id;
    std::wstring action;
    std::wstring provider;
    std::wstring defaultIcon;
    std::wstring invokeProgID;
    std::wstring invokeVerb;
    std::wstring progID;
    std::wstring clsid;
    std::wstring initCmdLine;
    std::wstring eventName;
};
enum class AutoPlayDiscType
{
    None,
    UnknownOptical,
    AudioCD,
    DVDMovie,
    DataDisc,
    BlankCD,
    BlankDVD
};
struct AutoPlayContentInfo
{
    unsigned int pictures = 0;
    unsigned int music = 0;
    unsigned int videos = 0;
    unsigned int scannedFiles = 0;

    UINT driveType = DRIVE_UNKNOWN;

    AutoPlayDiscType discType =
        AutoPlayDiscType::None;
};
struct AutoPlayDialogData
{
    std::wstring drivePath;
    std::vector<AutoPlayHandler> handlers;

    AutoPlayContentInfo content;
};
static std::wstring ReadRegistryString(
    HKEY hKey, const wchar_t* name)
{
    DWORD size = 0;

    if (RegGetValueW(
        hKey, nullptr, name,
        RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
        nullptr, nullptr, &size) != ERROR_SUCCESS)
    {
        return L"";
    }

    std::vector<wchar_t> buffer(
        size / sizeof(wchar_t) + 1, 0);

    if (RegGetValueW(
        hKey, nullptr, name,
        RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
        nullptr, buffer.data(), &size) != ERROR_SUCCESS)
    {
        return L"";
    }

    return std::wstring(buffer.data());
}
static std::wstring ResolveIndirectString(
    const std::wstring& value)
{
    if (value.empty())
        return L"";

    // Közvetlen szöveg
    if (value[0] != L'@')
        return value;

    wchar_t expanded[4096] = {};
    wchar_t resolved[4096] = {};

    // Környezeti változók feloldása
    DWORD length = ExpandEnvironmentStringsW(
        value.c_str(),
        expanded,
        _countof(expanded));

    const wchar_t* source = value.c_str();

    if (length > 0 && length <= _countof(expanded))
        source = expanded;

    HRESULT hr = SHLoadIndirectString(
        source,
        resolved,
        _countof(resolved),
        nullptr);

    if (SUCCEEDED(hr))
        return std::wstring(resolved);

    DebugLog() << L"Resource resolve failed: "
        << value << L"\n";

    return L"";
}
static HMODULE LoadExplorerMui()
{
    wchar_t exePath[32768] = {};

    DWORD length = GetModuleFileNameW(
        nullptr, exePath, _countof(exePath));

    if (length == 0 || length >= _countof(exePath))
        return nullptr;

    std::wstring directory = exePath;

    size_t pos = directory.find_last_of(L"\\/");

    if (pos == std::wstring::npos)
        return nullptr;

    directory.resize(pos + 1);

    // A Windows megjelenítési nyelve
    wchar_t language[LOCALE_NAME_MAX_LENGTH] = {};

    if (!LCIDToLocaleName(
        MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT),
        language,
        _countof(language),
        0))
    {
        return nullptr;
    }

    std::wstring muiPath =
        directory +
        language +
        L"\\shell32.dll.mui";

    DebugLog()
        << L"Explorer7 MUI: "
        << muiPath << L"\n";

    HMODULE module = LoadLibraryExW(
        muiPath.c_str(),
        nullptr,
        LOAD_LIBRARY_AS_DATAFILE |
        LOAD_LIBRARY_AS_IMAGE_RESOURCE);

    DebugLog()
        << L"MUI loaded: "
        << (module ? L"OK" : L"FAILED")
        << L"\n";

    return module;
}
static std::wstring ReadDialogControlText(
    HMODULE module,
    UINT dialogId,
    UINT controlId)
{
    if (!module)
        return L"";

    HRSRC resource = FindResourceW(
        module,
        MAKEINTRESOURCEW(dialogId),
        RT_DIALOG);

    if (!resource)
        return L"";

    HGLOBAL loaded = LoadResource(module, resource);

    if (!loaded)
        return L"";

    const BYTE* bytes =
        static_cast<const BYTE*>(LockResource(loaded));

    size_t size = SizeofResource(module, resource);
    size_t offset = 0;

    if (!bytes || size == 0)
        return L"";

    auto skip = [&](size_t count) -> bool
        {
            if (count > size - offset)
                return false;

            offset += count;
            return true;
        };

    auto readWord = [&](WORD& value) -> bool
        {
            if (size - offset < 2)
                return false;

            value = static_cast<WORD>(
                bytes[offset] |
                (bytes[offset + 1] << 8));

            offset += 2;
            return true;
        };

    auto readDword = [&](DWORD& value) -> bool
        {
            WORD low = 0;
            WORD high = 0;

            if (!readWord(low) || !readWord(high))
                return false;

            value = static_cast<DWORD>(low) |
                (static_cast<DWORD>(high) << 16);

            return true;
        };

    // Unicode szöveg vagy erőforrás-azonosító
    auto readField = [&](std::wstring* result) -> bool
        {
            if (result)
                result->clear();

            WORD value = 0;

            if (!readWord(value))
                return false;

            if (value == 0)
                return true;

            if (value == 0xFFFF)
                return readWord(value);

            while (value != 0)
            {
                if (result)
                    result->push_back(
                        static_cast<wchar_t>(value));

                if (!readWord(value))
                    return false;
            }

            return true;
        };

    // DIALOGEX fejléc
    WORD version = 0;
    WORD signature = 0;
    WORD itemCount = 0;
    DWORD style = 0;

    if (!readWord(version) ||
        !readWord(signature) ||
        version != 1 ||
        signature != 0xFFFF)
    {
        return L"";
    }

    if (!skip(8) ||
        !readDword(style) ||
        !readWord(itemCount) ||
        !skip(8))
    {
        return L"";
    }

    // Menü, ablakosztály, ablakfelirat
    if (!readField(nullptr) ||
        !readField(nullptr) ||
        !readField(nullptr))
    {
        return L"";
    }

    // Betűtípus-adatok
    if (style & DS_SETFONT)
    {
        if (!skip(6) || !readField(nullptr))
            return L"";
    }

    for (WORD i = 0; i < itemCount; ++i)
    {
        // DWORD igazítás
        if (!skip((4 - offset % 4) % 4))
            return L"";

        DWORD id = 0;

        if (!skip(20) || !readDword(id))
            return L"";

        // Vezérlőosztály
        if (!readField(nullptr))
            return L"";

        // Vezérlőfelirat
        std::wstring title;

        if (!readField(&title))
            return L"";

        WORD extraCount = 0;

        if (!readWord(extraCount) ||
            !skip(extraCount))
        {
            return L"";
        }

        if (id == controlId)
            return title;
    }

    return L"";
}
static std::wstring AutoPlayText(
    UINT resourceId,
    const wchar_t* fallback)
{
    std::wstring reference =
        L"@%SystemRoot%\\System32\\shell32.dll,-";

    reference += std::to_wstring(resourceId);

    std::wstring text =
        ResolveIndirectString(reference);

    if (text.empty() || text.front() == L'@')
        return fallback;

    return text;
}
static HICON LoadPngAsIcon(const std::wstring& path)
{
    if (path.empty())
        return nullptr;

    Gdiplus::GdiplusStartupInput startupInput;
    ULONG_PTR token = 0;

    if (Gdiplus::GdiplusStartup(
        &token, &startupInput, nullptr) != Gdiplus::Ok)
    {
        return nullptr;
    }

    HICON hIcon = nullptr;

    {
        Gdiplus::Bitmap bitmap(path.c_str());

        if (bitmap.GetLastStatus() == Gdiplus::Ok)
        {
            Gdiplus::Bitmap resized(
                32, 32, PixelFormat32bppARGB);

            {
                Gdiplus::Graphics graphics(&resized);

                graphics.Clear(Gdiplus::Color(0, 0, 0, 0));

                graphics.SetInterpolationMode(
                    Gdiplus::InterpolationModeHighQualityBicubic);

                graphics.DrawImage(
                    &bitmap, 0, 0, 32, 32);
            }

            if (resized.GetHICON(&hIcon) != Gdiplus::Ok)
                hIcon = nullptr;
        }
    }

    Gdiplus::GdiplusShutdown(token);

    return hIcon;
}
static HICON LoadHandlerIcon(
    const std::wstring& iconLocation)
{
    if (iconLocation.empty())
        return nullptr;
    // AppX ikon betöltése
    if (iconLocation.rfind(L"@{", 0) == 0)
    {
        std::wstring iconPath =
            ResolveIndirectString(iconLocation);

        if (iconPath.empty())
            return nullptr;

        DebugLog() << L"    AppX icon path: "
            << iconPath << L"\n";

        return LoadPngAsIcon(iconPath);
    }

    wchar_t expanded[4096] = {};

    DWORD length = ExpandEnvironmentStringsW(
        iconLocation.c_str(),
        expanded,
        _countof(expanded));

    if (length == 0 || length > _countof(expanded))
        return nullptr;

    std::wstring path = expanded;
    int iconIndex = 0;

    // Ikonazonosító leválasztása
    size_t pos = path.rfind(L',');

    if (pos != std::wstring::npos)
    {
        iconIndex = static_cast<int>(
            std::wcstol(
                path.substr(pos + 1).c_str(),
                nullptr, 10));

        path = path.substr(0, pos);
    }

    // Idézőjelek eltávolítása
    if (path.size() >= 2 &&
        path.front() == L'"' &&
        path.back() == L'"')
    {
        path = path.substr(1, path.size() - 2);
    }

    HICON hIcon = nullptr;

    HRESULT hr = SHDefExtractIconW(
        path.c_str(),
        iconIndex,
        0,
        &hIcon,
        nullptr,
        MAKELONG(32, 16));

    if (hr == S_OK && hIcon)
    {
        DebugLog()
            << L"SHDefExtractIcon: OK "
            << path << L"\n";

        return hIcon;
    }

    if (hIcon)
    {
        DestroyIcon(hIcon);
        hIcon = nullptr;
    }

    // Korábbi ikonkinyerési módszer
    ExtractIconExW(
        path.c_str(),
        iconIndex,
        &hIcon,
        nullptr,
        1);

    return hIcon;
}
static HICON LoadHandlerComIcon(
    const AutoPlayHandler& handler)
{
    if (handler.invokeProgID.empty())
        return nullptr;

    wchar_t clsid[128] = {};
    DWORD length = _countof(clsid);

    // DropTarget CLSID lekérdezése
    HRESULT hr = AssocQueryStringW(
        ASSOCF_NONE,
        ASSOCSTR_DROPTARGET,
        handler.invokeProgID.c_str(),
        handler.invokeVerb.empty()
        ? nullptr
        : handler.invokeVerb.c_str(),
        clsid,
        &length);

    if (FAILED(hr) || !clsid[0])
        return nullptr;

    std::wstring path = L"CLSID\\";
    path += clsid;
    path += L"\\InprocServer32";

    HKEY hKey = nullptr;

    if (RegOpenKeyExW(
        HKEY_CLASSES_ROOT,
        path.c_str(),
        0,
        KEY_READ,
        &hKey) != ERROR_SUCCESS)
    {
        return nullptr;
    }

    std::wstring serverPath =
        ReadRegistryString(hKey, nullptr);

    RegCloseKey(hKey);

    if (serverPath.empty())
        return nullptr;

    DebugLog()
        << L"COM server: "
        << serverPath << L"\n";

    return LoadHandlerIcon(
        serverPath + L",0");
}
static HICON LoadHandlerApplicationIcon(
    const AutoPlayHandler& handler)
{
    if (handler.invokeProgID.empty())
        return nullptr;
    wchar_t iconPath[4096] = {};
    DWORD iconLength = _countof(iconPath);

    HRESULT iconHr = AssocQueryStringW(
        ASSOCF_NONE,
        ASSOCSTR_DEFAULTICON,
        handler.invokeProgID.c_str(),
        nullptr,
        iconPath,
        &iconLength);

    if (SUCCEEDED(iconHr) && iconPath[0])
    {
        DebugLog()
            << L"ProgID DefaultIcon: "
            << iconPath << L"\n";

        HICON hIcon = LoadHandlerIcon(iconPath);

        if (hIcon)
            return hIcon;
    }
    wchar_t exePath[4096] = {};
    DWORD length = _countof(exePath);

    HRESULT hr = AssocQueryStringW(
        ASSOCF_NONE,
        ASSOCSTR_EXECUTABLE,
        handler.invokeProgID.c_str(),
        handler.invokeVerb.empty()
        ? nullptr
        : handler.invokeVerb.c_str(),
        exePath,
        &length);

    if (FAILED(hr) || !exePath[0])
    {
        DebugLog()
            << L"Application path not found: "
            << handler.id << L"\n";

        return nullptr;
    }

    DebugLog()
        << L"Fallback application: "
        << exePath << L"\n";

    return LoadHandlerIcon(
        std::wstring(exePath) + L",0");
}
static HICON LoadKnownHandlerIcon(
    const AutoPlayHandler& handler)
{
    if (handler.id == L"MSLiveShowPicturesOnArrival")
    {
        return LoadHandlerIcon(
            L"%ProgramFiles(x86)%\\Windows Live\\"
            L"Photo Gallery\\WLXPhotoGallery.exe,0");
    }

    return nullptr;
}
static bool LoadAutoPlayHandler(
    HKEY root,
    const std::wstring& id,
    AutoPlayHandler& handler)
{
    std::wstring path =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\"
        L"Explorer\\AutoplayHandlers\\Handlers\\";

    path += id;

    HKEY hKey = nullptr;

    if (RegOpenKeyExW(
        root, path.c_str(), 0,
        KEY_READ, &hKey) != ERROR_SUCCESS)
    {
        return false;
    }

    handler.id = id;

    handler.action = ResolveIndirectString(
        ReadRegistryString(hKey, L"Action"));

    handler.provider = ResolveIndirectString(
        ReadRegistryString(hKey, L"Provider"));

    handler.defaultIcon =
        ReadRegistryString(hKey, L"DefaultIcon");

    handler.invokeProgID =
        ReadRegistryString(hKey, L"InvokeProgID");

    handler.invokeVerb =
        ReadRegistryString(hKey, L"InvokeVerb");

    handler.progID =
        ReadRegistryString(hKey, L"ProgID");

    handler.clsid =
        ReadRegistryString(hKey, L"CLSID");

    handler.initCmdLine =
        ReadRegistryString(hKey, L"InitCmdLine");

    RegCloseKey(hKey);

    return true;
}
static LRESULT CALLBACK AutoPlayListProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR subclassId,
    DWORD_PTR refData)
{
    if (msg == WM_NCCALCSIZE)
    {
        LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);

        if (style & WS_HSCROLL)
        {
            SetWindowLongPtrW(
                hwnd,
                GWL_STYLE,
                style & ~WS_HSCROLL);
        }
    }

    if (msg == WM_NCDESTROY)
    {
        RemoveWindowSubclass(
            hwnd, AutoPlayListProc, subclassId);
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}
static void ReadAutoPlayEventHandlers(
    HKEY root,
    const std::wstring& eventName,
    std::vector<std::wstring>& handlers)
{
    std::wstring path =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\"
        L"Explorer\\AutoplayHandlers\\EventHandlers\\";

    path += eventName;

    HKEY hKey = nullptr;

    LONG result = RegOpenKeyExW(
        root,
        path.c_str(),
        0,
        KEY_READ,
        &hKey);

    if (result != ERROR_SUCCESS)
        return;

    DWORD index = 0;

    while (true)
    {
        wchar_t valueName[16384] = {};
        DWORD length = _countof(valueName);

        result = RegEnumValueW(
            hKey,
            index,
            valueName,
            &length,
            nullptr,
            nullptr,
            nullptr,
            nullptr);

        if (result != ERROR_SUCCESS)
            break;

        if (length > 0)
            handlers.emplace_back(valueName);

        ++index;
    }

    RegCloseKey(hKey);
}
static void DumpAutoPlayHandlers()
{
    const wchar_t* events[] =
    {
        L"StorageOnArrival",
        L"UnknownContentOnArrival",
        L"MixedContentOnArrival",
        L"ShowPicturesOnArrival",
        L"PlayMusicFilesOnArrival",
        L"PlayVideoFilesOnArrival",
        L"PlayCDAudioOnArrival",
        L"PlayDVDMovieOnArrival",
        L"HandleCDBurningOnArrival",
        L"HandleDVDBurningOnArrival"
    };

    DebugLog() << L"\n===== AUTOPLAY HANDLERS =====\n";

    for (const auto& eventName : events)
    {
        std::vector<std::wstring> handlers;

        ReadAutoPlayEventHandlers(
            HKEY_LOCAL_MACHINE,
            eventName,
            handlers);

        ReadAutoPlayEventHandlers(
            HKEY_CURRENT_USER,
            eventName,
            handlers);

        DebugLog() << L"\nEvent: "
            << eventName << L"\n";

        for (const auto& id : handlers)
        {
            AutoPlayHandler handler;

            if (!LoadAutoPlayHandler(
                HKEY_CURRENT_USER, id, handler))
            {
                if (!LoadAutoPlayHandler(
                    HKEY_LOCAL_MACHINE, id, handler))
                {
                    continue;
                }
            }

            DebugLog()
                << L"\n    Handler: " << handler.id
                << L"\n    Action: " << handler.action
                << L"\n    Provider: " << handler.provider
                << L"\n    DefaultIcon: " << handler.defaultIcon
                << L"\n    InvokeProgID: " << handler.invokeProgID
                << L"\n    InvokeVerb: " << handler.invokeVerb
                << L"\n    ProgID: " << handler.progID
                << L"\n    CLSID: " << handler.clsid
                << L"\n    InitCmdLine: " << handler.initCmdLine
                << L"\n";

            HICON hIcon = LoadHandlerIcon(
                handler.defaultIcon);

            DebugLog()
                << L"Icon handler: " << handler.id
                << L"\nDefaultIcon: " << handler.defaultIcon
                << L"\nInvokeProgID: " << handler.invokeProgID
                << L"\nOriginal icon: "
                << (hIcon ? L"OK" : L"FAILED")
                << L"\n";

            if (!hIcon)
            {
                DebugLog() << L"Trying application icon...\n";

                hIcon = LoadHandlerApplicationIcon(handler);

                DebugLog()
                    << L"Application icon: "
                    << (hIcon ? L"OK" : L"FAILED")
                    << L"\n";
            }
            if (hIcon)
            {
                DebugLog() << L"    Icon: OK\n";

                DestroyIcon(hIcon);
            }
            else
            {
                DebugLog() << L"    Icon: FAILED\n";
            }
        }

        DebugLog() << L"    Total: "
            << handlers.size() << L"\n";
    }

    DebugLog() << L"=============================\n";
}
static int AddAutoPlayHandlerItem(
    HWND hList,
    AutoPlayDialogData* data,
    const AutoPlayHandler& handler,
    int groupId) 
{
    if (handler.action.empty())
        return -1;

    HIMAGELIST images =
        ListView_GetImageList(hList, LVSIL_NORMAL);

    int imageIndex = -1;

    if (images)
    {
        HICON hIcon = LoadHandlerIcon(
            handler.defaultIcon);

        DebugLog()
            << L"Icon handler: " << handler.id
            << L"\nOriginal icon: "
            << (hIcon ? L"OK" : L"FAILED")
            << L"\n";

        // Alkalmazás saját ikonja
        if (!hIcon)
        {
            DebugLog()
                << L"Trying application icon...\n";

            hIcon = LoadHandlerApplicationIcon(handler);
        }
        // COM-alapú handler ikonja
        if (!hIcon)
        {
            DebugLog() << L"Trying COM icon...\n";

            hIcon = LoadHandlerComIcon(handler);

            DebugLog()
                << L"COM icon: "
                << (hIcon ? L"OK" : L"FAILED")
                << L"\n";
        }
        // Ismert alkalmazások tartalékikonja
        if (!hIcon)
        {
            hIcon = LoadKnownHandlerIcon(handler);

            if (hIcon)
            {
                DebugLog()
                    << L"Known application icon: "
                    << handler.id << L"\n";
            }
        }
        if (hIcon)
        {
            imageIndex = ImageList_AddIcon(
                images, hIcon);

            DestroyIcon(hIcon);
        }
        else
        {
            imageIndex = ImageList_AddIcon(
                images,
                LoadIconW(nullptr, IDI_APPLICATION));
        }
    }

    LVITEMW item = {};
    item.mask = LVIF_TEXT |
        LVIF_IMAGE |
        LVIF_GROUPID |
        LVIF_PARAM;

    item.lParam = static_cast<LPARAM>(
        data->handlers.size());
    item.iItem = ListView_GetItemCount(hList);
    item.iImage = imageIndex;
    item.iGroupId = groupId;
    item.pszText = const_cast<LPWSTR>(L"");

    int index = ListView_InsertItem(hList, &item);

    if (index == -1)
        return -1;

    data->handlers.push_back(handler);

    if (!handler.provider.empty())
    {
        ListView_SetItemText(hList, index, 1,
            const_cast<LPWSTR>(
                handler.provider.c_str()));

        UINT columns[] = { 1 };

        LVTILEINFO tileInfo = {};
        tileInfo.cbSize = sizeof(tileInfo);
        tileInfo.iItem = index;
        tileInfo.cColumns = 1;
        tileInfo.puColumns = columns;

        ListView_SetTileInfo(hList, &tileInfo);
    }

    return index;
}
static bool InvokeAudioCDCommand(
    const AutoPlayHandler& handler,
    const std::wstring& drivePath)
{
    std::wstring keyPath =
        handler.invokeProgID +
        L"\\shell\\" +
        handler.invokeVerb +
        L"\\command";

    HKEY hKey = nullptr;

    if (RegOpenKeyExW(
        HKEY_CLASSES_ROOT,
        keyPath.c_str(),
        0,
        KEY_READ,
        &hKey) != ERROR_SUCCESS)
    {
        return false;
    }

    std::wstring command =
        ReadRegistryString(hKey, nullptr);

    RegCloseKey(hKey);

    if (command.empty())
        return false;

    // Meghajtóbetűjel záró perjel nélkül: F:
    std::wstring drive = drivePath.substr(0, 2);

    const wchar_t* tokens[] =
    {
        L"%1",
        L"%L",
        L"%l"
    };

    for (const wchar_t* token : tokens)
    {
        size_t pos = 0;

        while ((pos = command.find(token, pos)) !=
            std::wstring::npos)
        {
            command.replace(pos, 2, drive);
            pos += drive.length();
        }
    }

    // Környezeti változók feloldása
    DWORD size = ExpandEnvironmentStringsW(
        command.c_str(), nullptr, 0);

    if (size == 0)
        return false;

    std::vector<wchar_t> buffer(size);

    DWORD length = ExpandEnvironmentStringsW(
        command.c_str(), buffer.data(), size);

    if (length == 0 || length > size)
        return false;

    command = buffer.data();

    // Az idézőjelek közötti EXE útvonal kinyerése
    if (command.empty() || command.front() != L'"')
        return false;

    size_t exeEnd = command.find(L'"', 1);

    if (exeEnd == std::wstring::npos)
        return false;

    std::wstring executable =
        command.substr(1, exeEnd - 1);

    DebugLog()
        << L"\n===== DIRECT AUDIO CD ACTIVATION ====="
        << L"\nHandler: " << handler.id
        << L"\nExecutable: " << executable
        << L"\nCommand: " << command
        << L"\n======================================\n";

    std::vector<wchar_t> commandLine(
        command.begin(), command.end());

    commandLine.push_back(L'\0');

    STARTUPINFOW si = {};
    si.cb = sizeof(si);

    PROCESS_INFORMATION pi = {};

    BOOL result = CreateProcessW(
        executable.c_str(),
        commandLine.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        nullptr,
        &si,
        &pi);

    if (!result)
    {
        BridgeLog()
            << L"CreateProcess failed: "
            << GetLastError() << L"\n";

        return false;
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    DebugLog()
        << L"Direct Audio CD activation succeeded.\n";

    return true;
}
static bool InvokeAutoPlayHandler(
    HWND hDlg,
    const AutoPlayHandler& handler,
    const std::wstring& drivePath)
{
    if (handler.eventName == L"PlayCDAudioOnArrival")
    {
        if (_wcsicmp(handler.invokeProgID.c_str(),
            L"WMP.AudioCD") == 0 ||
            _wcsicmp(handler.invokeProgID.c_str(),
                L"VLC.CDAudio") == 0)
        {
            return InvokeAudioCDCommand(
                handler, drivePath);
        }
    }

    if (handler.id == L"MSStorageSense")
    {
        SHELLEXECUTEINFOW sei = {};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_FLAG_NO_UI;
        sei.hwnd = hDlg;
        sei.lpVerb = L"open";
        sei.lpFile = L"ms-settings:storagesense";
        sei.lpParameters = nullptr;
        sei.lpDirectory = nullptr;
        sei.nShow = SW_SHOWNORMAL;

        if (!ShellExecuteExW(&sei))
        {
            DWORD error = GetLastError();

            BridgeLog()
                << L"Storage Sense activation failed: "
                << error << L"\n";

            return false;
        }

        DebugLog() << L"Storage Sense activation: OK\n";

        return true;
    }
    if (handler.invokeProgID.empty() ||
        handler.invokeVerb.empty())
    {
        return false;
    }

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);

    sei.fMask = SEE_MASK_CLASSNAME |
        SEE_MASK_FLAG_NO_UI;

    sei.hwnd = hDlg;
    sei.lpFile = drivePath.c_str();
    sei.lpClass = handler.invokeProgID.c_str();
    sei.lpVerb = handler.invokeVerb.c_str();
    sei.nShow = SW_SHOWNORMAL;

    DebugLog()
        << L"Invoking handler: " << handler.id
        << L"\nProgID: " << handler.invokeProgID
        << L"\nVerb: " << handler.invokeVerb
        << L"\nDrive: " << drivePath << L"\n";

    if (!ShellExecuteExW(&sei))
    {
        DWORD error = GetLastError();

        BridgeLog() << L"Handler activation failed: "
            << error << L"\n";

        return false;
    }

    DebugLog() << L"Handler activation succeeded.\n";

    return true;
}
static void DetectFileContent(
    const std::wstring& fileName,
    AutoPlayContentInfo& content)
{
    size_t pos = fileName.rfind(L'.');

    if (pos == std::wstring::npos)
        return;

    std::wstring ext = fileName.substr(pos);

    for (auto& ch : ext)
        ch = static_cast<wchar_t>(std::towlower(ch));

    // Képek
    if (ext == L".jpg" || ext == L".jpeg" ||
        ext == L".png" || ext == L".bmp" ||
        ext == L".gif" || ext == L".tif" ||
        ext == L".tiff" || ext == L".webp" ||
        ext == L".heic")
    {
        ++content.pictures;
    }

    // Zenék
    else if (ext == L".mp3" || ext == L".wav" ||
        ext == L".wma" || ext == L".flac" ||
        ext == L".aac" || ext == L".ogg" ||
        ext == L".m4a" || ext == L".opus")
    {
        ++content.music;
    }

    // Videók
    else if (ext == L".mp4" || ext == L".avi" ||
        ext == L".mkv" || ext == L".wmv" ||
        ext == L".mov" || ext == L".mpeg" ||
        ext == L".mpg" || ext == L".mts" ||
        ext == L".m2ts" || ext == L".webm" ||
        ext == L".vob")
    {
        ++content.videos;
    }
}
//Tartalomszűrés
static bool AutoPlayFileExists(const std::wstring& path)
{
    DWORD attributes = GetFileAttributesW(path.c_str());

    return attributes != INVALID_FILE_ATTRIBUTES &&
        !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static bool IsWindowsInstallationMedia(
    const std::wstring& drivePath)
{
    if (!AutoPlayFileExists(drivePath + L"setup.exe"))
        return false;

    if (!AutoPlayFileExists(drivePath + L"sources\\boot.wim"))
        return false;

    return
        AutoPlayFileExists(drivePath + L"sources\\install.wim") ||
        AutoPlayFileExists(drivePath + L"sources\\install.esd") ||
        AutoPlayFileExists(drivePath + L"sources\\install.swm");
}
static void ScanAutoPlayContent(
    const std::wstring& folder,
    AutoPlayContentInfo& content,
    int depth = 0)
{
    // Korlátozott keresés
    if (depth > 4 || content.scannedFiles >= 2000)
        return;

    WIN32_FIND_DATAW fd = {};

    HANDLE hFind = FindFirstFileW(
        (folder + L"*").c_str(), &fd);

    if (hFind == INVALID_HANDLE_VALUE)
        return;

    do
    {
        std::wstring name = fd.cFileName;

        if (name == L"." || name == L"..")
            continue;

        // Rejtett, rendszer- és átirányított elemek kihagyása
        if (fd.dwFileAttributes &
            (FILE_ATTRIBUTE_HIDDEN |
                FILE_ATTRIBUTE_SYSTEM |
                FILE_ATTRIBUTE_REPARSE_POINT))
        {
            continue;
        }

        ++content.scannedFiles;

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            ScanAutoPlayContent(
                folder + name + L"\\",
                content,
                depth + 1);
        }
        else
        {
            DetectFileContent(name, content);
        }

        if (content.scannedFiles >= 2000)
            break;

    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
}
static bool RecorderMatchesDrive(
    IDiscRecorder2* recorder,
    const std::wstring& drivePath)
{
    SAFEARRAY* paths = nullptr;

    if (FAILED(recorder->get_VolumePathNames(&paths)) ||
        !paths)
    {
        return false;
    }

    LONG lower = 0;
    LONG upper = -1;

    bool found = false;

    if (SUCCEEDED(SafeArrayGetLBound(paths, 1, &lower)) &&
        SUCCEEDED(SafeArrayGetUBound(paths, 1, &upper)))
    {
        for (LONG i = lower; i <= upper; ++i)
        {
            VARIANT value;
            VariantInit(&value);

            if (SUCCEEDED(
                SafeArrayGetElement(paths, &i, &value)))
            {
                if (value.vt == VT_BSTR &&
                    value.bstrVal &&
                    _wcsicmp(
                        value.bstrVal,
                        drivePath.c_str()) == 0)
                {
                    found = true;
                }
            }

            VariantClear(&value);

            if (found)
                break;
        }
    }

    SafeArrayDestroy(paths);

    return found;
}
static AutoPlayDiscType DetectBlankOpticalDisc(
    const std::wstring& drivePath)
{
    using Microsoft::WRL::ComPtr;

    ComPtr<IDiscMaster2> master;

    HRESULT hr = CoCreateInstance(
        __uuidof(MsftDiscMaster2),
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(master.GetAddressOf()));

    if (FAILED(hr))
    {
        DebugLog()
            << L"IMAPI2 initialization failed: "
            << std::hex << hr << std::dec << L"\n";

        return AutoPlayDiscType::UnknownOptical;
    }

    LONG count = 0;

    if (FAILED(master->get_Count(&count)))
        return AutoPlayDiscType::UnknownOptical;

    for (LONG i = 0; i < count; ++i)
    {
        BSTR recorderId = nullptr;

        if (FAILED(master->get_Item(i, &recorderId)))
            continue;

        ComPtr<IDiscRecorder2> recorder;

        hr = CoCreateInstance(
            __uuidof(MsftDiscRecorder2),
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(recorder.GetAddressOf()));

        if (SUCCEEDED(hr))
        {
            hr = recorder->InitializeDiscRecorder(
                recorderId);
        }

        SysFreeString(recorderId);

        if (FAILED(hr))
            continue;

        if (!RecorderMatchesDrive(
            recorder.Get(), drivePath))
        {
            continue;
        }

        ComPtr<IDiscFormat2Data> format;

        hr = CoCreateInstance(
            __uuidof(MsftDiscFormat2Data),
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(format.GetAddressOf()));

        if (FAILED(hr))
            continue;

        if (FAILED(format->put_Recorder(
            recorder.Get())))
        {
            continue;
        }

        IMAPI_MEDIA_PHYSICAL_TYPE mediaType =
            IMAPI_MEDIA_TYPE_UNKNOWN;

        VARIANT_BOOL physicalBlank = VARIANT_FALSE;
        VARIANT_BOOL heuristicBlank = VARIANT_FALSE;

        HRESULT typeHr =
            format->get_CurrentPhysicalMediaType(
                &mediaType);

        HRESULT physicalHr =
            format->get_MediaPhysicallyBlank(
                &physicalBlank);

        HRESULT heuristicHr =
            format->get_MediaHeuristicallyBlank(
                &heuristicBlank);

        bool isBlank =
            (SUCCEEDED(physicalHr) &&
                physicalBlank == VARIANT_TRUE) ||
            (SUCCEEDED(heuristicHr) &&
                heuristicBlank == VARIANT_TRUE);

        DebugLog()
            << L"\n===== IMAPI2 MEDIA ====="
            << L"\nPhysical type: " << (int)mediaType
            << L"\nPhysically blank: "
            << (physicalBlank == VARIANT_TRUE)
            << L"\nHeuristically blank: "
            << (heuristicBlank == VARIANT_TRUE)
            << L"\nBlank media: " << isBlank
            << L"\n========================\n";

        if (FAILED(typeHr) || !isBlank)
            return AutoPlayDiscType::UnknownOptical;

        switch (mediaType)
        {
        case IMAPI_MEDIA_TYPE_CDR:
        case IMAPI_MEDIA_TYPE_CDRW:
            return AutoPlayDiscType::BlankCD;

        case IMAPI_MEDIA_TYPE_DVDPLUSR:
        case IMAPI_MEDIA_TYPE_DVDPLUSRW:
        case IMAPI_MEDIA_TYPE_DVDPLUSR_DUALLAYER:
        case IMAPI_MEDIA_TYPE_DVDPLUSRW_DUALLAYER:
        case IMAPI_MEDIA_TYPE_DVDDASHR:
        case IMAPI_MEDIA_TYPE_DVDDASHRW:
        case IMAPI_MEDIA_TYPE_DVDDASHR_DUALLAYER:
        case IMAPI_MEDIA_TYPE_DVDRAM:
            return AutoPlayDiscType::BlankDVD;

        default:
            return AutoPlayDiscType::UnknownOptical;
        }
    }

    return AutoPlayDiscType::UnknownOptical;
}
static bool DetectAudioCD(
    const std::wstring& drivePath)
{
    if (drivePath.size() < 2)
        return false;

    std::wstring devicePath = L"\\\\.\\";
    devicePath += drivePath.substr(0, 2);

    HANDLE hDrive = CreateFileW(
        devicePath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);

    if (hDrive == INVALID_HANDLE_VALUE)
    {
        DebugLog()
            << L"Optical drive open failed: "
            << GetLastError() << L"\n";

        return false;
    }

    CDROM_READ_TOC_EX request = {};
    request.Format = CDROM_READ_TOC_EX_FORMAT_TOC;

    CDROM_TOC toc = {};
    DWORD bytesReturned = 0;

    BOOL result = DeviceIoControl(
        hDrive,
        IOCTL_CDROM_READ_TOC_EX,
        &request,
        sizeof(request),
        &toc,
        sizeof(toc),
        &bytesReturned,
        nullptr);

    DWORD error = result ? ERROR_SUCCESS : GetLastError();

    CloseHandle(hDrive);

    if (!result)
    {
        DebugLog()
            << L"TOC read failed: "
            << error << L"\n";

        return false;
    }

    if (bytesReturned < 4 ||
        toc.FirstTrack == 0 ||
        toc.LastTrack < toc.FirstTrack)
    {
        return false;
    }

    unsigned int trackCount =
        toc.LastTrack - toc.FirstTrack + 1;

    if (trackCount > 99 ||
        bytesReturned < 4 + trackCount * sizeof(TRACK_DATA))
    {
        return false;
    }

    unsigned int audioTracks = 0;
    unsigned int dataTracks = 0;

    for (unsigned int i = 0; i < trackCount; ++i)
    {
        const TRACK_DATA& track = toc.TrackData[i];

        if (track.Control & 0x04)
            ++dataTracks;
        else
            ++audioTracks;
    }

    DebugLog()
        << L"\n===== OPTICAL TOC ====="
        << L"\nFirst track: " << (int)toc.FirstTrack
        << L"\nLast track: " << (int)toc.LastTrack
        << L"\nAudio tracks: " << audioTracks
        << L"\nData tracks: " << dataTracks
        << L"\n=======================\n";

    return audioTracks > 0;
}
static AutoPlayDiscType DetectOpticalDisc(
    const std::wstring& drivePath)
{
    if (GetDriveTypeW(drivePath.c_str()) != DRIVE_CDROM)
        return AutoPlayDiscType::None;

    // DVD-Video felismerése
    std::wstring dvdPath =
        drivePath + L"VIDEO_TS\\VIDEO_TS.IFO";

    DWORD attributes =
        GetFileAttributesW(dvdPath.c_str());

    if (attributes != INVALID_FILE_ATTRIBUTES &&
        !(attributes & FILE_ATTRIBUTE_DIRECTORY))
    {
        return AutoPlayDiscType::DVDMovie;
    }
    // Zenei CD felismerése közvetlenül a meghajtóból
    if (DetectAudioCD(drivePath))
    {
        return AutoPlayDiscType::AudioCD;
    }
    // Zenei CD felismerése
    WIN32_FIND_DATAW fd = {};

    HANDLE hFind = FindFirstFileW(
        (drivePath + L"*.cda").c_str(),
        &fd);

    if (hFind != INVALID_HANDLE_VALUE)
    {
        FindClose(hFind);

        return AutoPlayDiscType::AudioCD;
    }

    // Adatlemez felismerése
    hFind = FindFirstFileW(
        (drivePath + L"*").c_str(),
        &fd);

    if (hFind != INVALID_HANDLE_VALUE)
    {
        FindClose(hFind);

        return AutoPlayDiscType::DataDisc;
    }

    // Üres írható adathordozó vizsgálata
    return DetectBlankOpticalDisc(drivePath);
}
static const wchar_t* GetDiscTypeName(
    AutoPlayDiscType type)
{
    switch (type)
    {
    case AutoPlayDiscType::AudioCD:
        return L"Audio CD";

    case AutoPlayDiscType::DVDMovie:
        return L"DVD Video";

    case AutoPlayDiscType::DataDisc:
        return L"Data CD/DVD";

    case AutoPlayDiscType::BlankCD:
        return L"Blank CD";

    case AutoPlayDiscType::BlankDVD:
        return L"Blank DVD";

    case AutoPlayDiscType::UnknownOptical:
        return L"Unknown optical media";

    default:
        return L"Not optical media";
    }
}
static std::vector<std::wstring> GetAutoPlayEvents(
    const AutoPlayContentInfo& content)
{
    std::vector<std::wstring> events;

    // Optikai adathordozók
    if (content.driveType == DRIVE_CDROM)
    {
        switch (content.discType)
        {
        case AutoPlayDiscType::AudioCD:
            events.push_back(L"PlayCDAudioOnArrival");
            return events;

        case AutoPlayDiscType::DVDMovie:
            events.push_back(L"PlayDVDMovieOnArrival");
            return events;

        case AutoPlayDiscType::BlankCD:
            events.push_back(L"HandleCDBurningOnArrival");
            return events;

        case AutoPlayDiscType::BlankDVD:
            events.push_back(L"HandleDVDBurningOnArrival");
            return events;
        }
    }
    else
    {
        events.push_back(L"StorageOnArrival");
    }

    int contentTypes = 0;

    if (content.pictures > 0)
    {
        events.push_back(L"ShowPicturesOnArrival");
        ++contentTypes;
    }

    if (content.music > 0)
    {
        events.push_back(L"PlayMusicFilesOnArrival");
        ++contentTypes;
    }

    if (content.videos > 0)
    {
        events.push_back(L"PlayVideoFilesOnArrival");
        ++contentTypes;
    }

    if (contentTypes > 1)
    {
        events.push_back(L"MixedContentOnArrival");
    }

    if (contentTypes == 0)
    {
        events.push_back(L"UnknownContentOnArrival");
    }

    return events;
}
static std::wstring GetPrimaryAutoPlayEvent(const std::vector<std::wstring>& events)
{
    // Cserélhető tárolóeszköz
    for (const auto& eventName : events)
    {
        if (eventName == L"StorageOnArrival")
            return eventName;
    }

    // Vegyes tartalom
    for (const auto& eventName : events)
    {
        if (eventName == L"MixedContentOnArrival")
            return eventName;
    }

    // Optikai és egyéb események
    if (!events.empty())
        return events.front();

    return L"";
}
static std::wstring GetAutoPlayGroupName(const std::wstring& eventName)
{
    if (eventName == L"ShowPicturesOnArrival")
        return AutoPlayText(17451, L"Képek");

    if (eventName == L"PlayMusicFilesOnArrival")
        return AutoPlayText(17450, L"Zene");

    if (eventName == L"PlayVideoFilesOnArrival")
        return AutoPlayText(17452, L"Videók");

    if (eventName == L"MixedContentOnArrival")
        return AutoPlayText(17449, L"Vegyes tartalom");

    if (eventName == L"PlayCDAudioOnArrival")
        return AutoPlayText(17441, L"Hang CD");

    if (eventName == L"PlayDVDMovieOnArrival")
        return AutoPlayText(17442, L"DVD-film");

    if (eventName == L"HandleCDBurningOnArrival")
        return AutoPlayText(17444, L"Üres CD");

    if (eventName == L"HandleDVDBurningOnArrival")
        return AutoPlayText(17445, L"Üres DVD");

    return AutoPlayText(17448, L"Általános");
}
static bool AddAutoPlayGroup(
    HWND hList,
    int groupId,
    const std::wstring& title)
{
    LVGROUP group = {};

    group.cbSize = sizeof(group);
    group.mask = LVGF_HEADER |
        LVGF_GROUPID |
        LVGF_ALIGN;

    group.iGroupId = groupId;
    group.pszHeader =
        const_cast<LPWSTR>(title.c_str());

    group.uAlign = LVGA_HEADER_LEFT;

    return ListView_InsertGroup(
        hList, -1, &group) != -1;
}
static void LoadAutoPlayEventGroup(
    HWND hList,
    AutoPlayDialogData* data,
    const std::wstring& eventName,
    int groupId,
    std::set<std::wstring>& addedHandlers,
    bool existingGroup = false) 
{
    std::vector<std::wstring> handlerIds;

    ReadAutoPlayEventHandlers(
        HKEY_CURRENT_USER, eventName, handlerIds);

    ReadAutoPlayEventHandlers(
        HKEY_LOCAL_MACHINE, eventName, handlerIds);

    bool groupCreated = existingGroup || (groupId == 1);

    for (const auto& handlerId : handlerIds)
    {
        // Ismétlődő műveletek kihagyása
        if (addedHandlers.count(handlerId) != 0)
            continue;

        // A saját alapműveleteinket külön kezeljük
        if (handlerId == L"MSOpenFolder" ||
            handlerId == L"MSTakeNoAction")
        {
            continue;
        }

        AutoPlayHandler handler;

        if (!LoadAutoPlayHandler(
            HKEY_CURRENT_USER, handlerId, handler) &&
            !LoadAutoPlayHandler(
                HKEY_LOCAL_MACHINE, handlerId, handler))
        {
            continue;
        }

        if (handler.action.empty())
            continue;

        // Csoport létrehozása csak szükség esetén
        if (!groupCreated)
        {
            if (!AddAutoPlayGroup(
                hList,
                groupId,
                GetAutoPlayGroupName(eventName)))
            {
                return;
            }

            groupCreated = true;
        }
        handler.eventName = eventName;
        int index = AddAutoPlayHandlerItem(
            hList, data, handler, groupId);

        if (index >= 0)
        {
            addedHandlers.insert(handlerId);

            DebugLog()
                << L"Added handler: "
                << handlerId
                << L" | Group: "
                << groupId << L"\n";
        }
    }

    
}
//Dinamikus sormagasság
static void AutoResizeAutoPlayDialog(HWND hDlg)
{
    HWND hList = GetDlgItem(
        hDlg, IDC_AUTOPLAY_LIST);

    HWND hLink = GetDlgItem(
        hDlg, IDC_AUTOPLAY_CPLLINK);

    if (!hList || !hLink)
        return;

    UINT dpi = GetDpiForWindow(hDlg);

    // Minimális és maximális ablakmagasság
    const int minHeight = MulDiv(260, dpi, 96);
    const int maxHeight = MulDiv(520, dpi, 96);
    const int padding = MulDiv(8, dpi, 96);

    RECT dlgRect = {};
    RECT listRect = {};
    RECT linkRect = {};

    GetWindowRect(hDlg, &dlgRect);
    GetWindowRect(hList, &listRect);
    GetWindowRect(hLink, &linkRect);

    MapWindowPoints(
        nullptr, hDlg,
        reinterpret_cast<POINT*>(&listRect), 2);

    MapWindowPoints(
        nullptr, hDlg,
        reinterpret_cast<POINT*>(&linkRect), 2);

    int oldHeight = dlgRect.bottom - dlgRect.top;
    int oldListHeight = listRect.bottom - listRect.top;

    int contentHeight = 0;

    // Csoportok tényleges magasságának meghatározása
    int groupCount = ListView_GetGroupCount(hList);

    for (int i = 0; i < groupCount; ++i)
    {
        LVGROUP group = {};
        group.cbSize = sizeof(group);
        group.mask = LVGF_GROUPID;

        if (ListView_GetGroupInfoByIndex(
            hList, i, &group))
        {
            RECT groupRect = {};

            if (ListView_GetGroupRect(
                hList,
                group.iGroupId,
                LVGGR_GROUP,
                &groupRect))
            {
                if (groupRect.bottom > contentHeight)
                    contentHeight = groupRect.bottom;
            }
        }
    }

    if (contentHeight <= 0)
        return;

    int newHeight =
        oldHeight - oldListHeight +
        contentHeight + padding;

    if (newHeight < minHeight)
        newHeight = minHeight;

    if (newHeight > maxHeight)
        newHeight = maxHeight;

    int delta = newHeight - oldHeight;

    // Párbeszédablak átméretezése
    SetWindowPos(
        hDlg, nullptr,
        0, 0,
        dlgRect.right - dlgRect.left,
        newHeight,
        SWP_NOMOVE | SWP_NOZORDER |
        SWP_NOACTIVATE);

    // ListView átméretezése
    SetWindowPos(
        hList, nullptr,
        0, 0,
        listRect.right - listRect.left,
        oldListHeight + delta,
        SWP_NOMOVE | SWP_NOZORDER |
        SWP_NOACTIVATE);

    // Alsó hivatkozás áthelyezése
    SetWindowPos(
        hLink, nullptr,
        linkRect.left,
        linkRect.top + delta,
        0, 0,
        SWP_NOSIZE | SWP_NOZORDER |
        SWP_NOACTIVATE);

    DebugLog()
        << L"AutoPlay content height: "
        << contentHeight << L"\n"
        << L"AutoPlay window height: "
        << newHeight << L"\n";
}
//művelet megjegyzése
static bool SaveAutoPlaySelection(
    const std::wstring& eventName,
    const std::wstring& handlerId)
{
    if (eventName.empty() || handlerId.empty())
        return false;

    std::wstring keyPath =
        L"Software\\Microsoft\\Windows\\"
        L"CurrentVersion\\Explorer\\AutoplayHandlers\\"
        L"UserChosenExecuteHandlers\\";

    keyPath += eventName;

    HKEY hKey = nullptr;

    LONG result = RegCreateKeyExW(
        HKEY_CURRENT_USER,
        keyPath.c_str(),
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE,
        nullptr,
        &hKey,
        nullptr);

    if (result != ERROR_SUCCESS)
    {
        BridgeLog()
            << L"AutoPlay registry open failed: "
            << result << L"\n";

        return false;
    }

    result = RegSetValueExW(
        hKey,
        nullptr,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(
            handlerId.c_str()),
        static_cast<DWORD>(
            (handlerId.size() + 1) * sizeof(wchar_t)));

    RegCloseKey(hKey);

    if (result != ERROR_SUCCESS)
    {
        BridgeLog()
            << L"AutoPlay selection save failed: "
            << result << L"\n";

        return false;
    }

    DebugLog()
        << L"\n===== AUTOPLAY SELECTION SAVED ====="
        << L"\nEvent: " << eventName
        << L"\nHandler: " << handlerId
        << L"\n====================================\n";

    return true;
}
static bool CanRememberAutoPlayAction(
    const AutoPlayHandler& handler)
{
    if (handler.eventName.empty())
        return false;

    if (handler.type == AutoPlayActionType::OpenFolder ||
        handler.type == AutoPlayActionType::NoAction)
    {
        return true;
    }

    return
        handler.eventName == L"StorageOnArrival" ||
        handler.eventName == L"PlayCDAudioOnArrival" ||
        handler.eventName == L"PlayDVDMovieOnArrival" ||
        handler.eventName == L"HandleCDBurningOnArrival" ||
        handler.eventName == L"HandleDVDBurningOnArrival";
}
static std::wstring LoadAutoPlaySelection(
    const std::wstring& eventName)
{
    if (eventName.empty())
        return L"";

    std::wstring keyPath =
        L"Software\\Microsoft\\Windows\\"
        L"CurrentVersion\\Explorer\\AutoplayHandlers\\"
        L"UserChosenExecuteHandlers\\";

    keyPath += eventName;

    HKEY hKey = nullptr;

    if (RegOpenKeyExW(
        HKEY_CURRENT_USER,
        keyPath.c_str(),
        0,
        KEY_READ,
        &hKey) != ERROR_SUCCESS)
    {
        return L"";
    }

    std::wstring handlerId =
        ReadRegistryString(hKey, nullptr);

    RegCloseKey(hKey);

    return handlerId;
}
static INT_PTR AutoPlayDlgProcImpl(
    HWND hDlg, UINT message,
    WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_INITDIALOG:
    {
        activeAutoPlayDialog = hDlg;
        HMODULE mui = LoadExplorerMui();

        if (mui)
        {
            std::wstring remember =
                ReadDialogControlText(mui, 1121, 1005);

            std::wstring settings =
                ReadDialogControlText(mui, 1121, 1009);

            DebugLog()
                << L"MUI remember text: "
                << remember << L"\n";

            DebugLog()
                << L"MUI settings text: "
                << settings << L"\n";

            if (!remember.empty())
            {
                SetDlgItemTextW(
                    hDlg,
                    IDC_AUTOPLAY_ALWAYSDO,
                    remember.c_str());
            }

            if (!settings.empty())
            {
                SetDlgItemTextW(
                    hDlg,
                    IDC_AUTOPLAY_CPLLINK,
                    settings.c_str());
            }

            FreeLibrary(mui);
        }

        DebugLog() << L"AutoPlay WM_INITDIALOG received.\n";

        auto data =
            reinterpret_cast<AutoPlayDialogData*>(lParam);
        SetWindowTextW(
            hDlg,
            AutoPlayText(
                31384,
                L"Automatikus lejátszás").c_str());
        SetWindowLongPtrW(hDlg, DWLP_USER, lParam);

        auto drivePath = &data->drivePath;
        SetDlgItemTextW(hDlg,
            IDC_AUTOPLAY_TITLE,
            drivePath->c_str());

        LoadDriveInfo(hDlg, *drivePath);
        data->content.driveType =
            GetDriveTypeW(data->drivePath.c_str());

        data->content.discType =
            DetectOpticalDisc(data->drivePath);

        DebugLog()
            << L"\n===== MEDIA DETECTION ====="
            << L"\nDrive type: "
            << data->content.driveType
            << L"\nDisc type: "
            << GetDiscTypeName(data->content.discType)
            << L"\n===========================\n";
        if (IsWindowsInstallationMedia(*drivePath))
        {
            DebugLog()
                << L"Windows installation media detected.\n"
                << L"Content scanning skipped.\n";
        }
        else
        {
            ScanAutoPlayContent(*drivePath, data->content);
        }

        DebugLog()
            << L"\n===== CONTENT DETECTION ====="
            << L"\nPictures: " << data->content.pictures
            << L"\nMusic: " << data->content.music
            << L"\nVideos: " << data->content.videos
            << L"\nScanned entries: " << data->content.scannedFiles
            << L"\n=============================\n";
        //DumpAutoPlayHandlers();
        auto events = GetAutoPlayEvents(data->content);
        DebugLog()
            << L"\n===== AUTOPLAY PREFERENCES =====\n";

        for (const auto& eventName : events)
        {
            std::wstring handlerId =
                LoadAutoPlaySelection(eventName);

            DebugLog() << L"Event: "
                << eventName << L"\n";

            if (handlerId.empty())
            {
                DebugLog()
                    << L"Preference: Not configured\n";
            }
            else if (handlerId == L"MSPromptEachTime")
            {
                DebugLog()
                    << L"Preference: Ask every time\n";
            }
            else if (handlerId == L"MSTakeNoAction")
            {
                DebugLog()
                    << L"Preference: No action\n";
            }
            else
            {
                DebugLog()
                    << L"Preferred handler: "
                    << handlerId << L"\n";
            }
        }

        DebugLog()
            << L"================================\n";
        DebugLog() << L"\n===== DETECTED EVENTS =====\n";

        for (const auto& eventName : events)
        {
            DebugLog() << L"Event: "
                << eventName << L"\n";
        }

        DebugLog() << L"===========================\n";
        HFONT hTitleFont = CreateFontW(
            -MulDiv(12, GetDpiForWindow(hDlg), 72),
            0, 0, 0,
            FW_NORMAL,
            FALSE, FALSE, FALSE,
            DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE,
            L"Segoe UI");

        if (hTitleFont)
        {
            SendDlgItemMessageW(hDlg,
                IDC_AUTOPLAY_TITLE,
                WM_SETFONT,
                reinterpret_cast<WPARAM>(hTitleFont),
                TRUE);

            SetPropW(hDlg, L"TitleFont", hTitleFont);
        }

        HWND hList = GetDlgItem(hDlg, IDC_AUTOPLAY_LIST);
        //SetWindowSubclass(hList, AutoPlayListProc, 1, 0);
        wchar_t className[256] = {};

        GetClassNameW(hList, className, 256);

        DebugLog() << L"ListView HWND: "
            << hList << L"\n";

        DebugLog() << L"ListView class: "
            << className << L"\n";
        // ListView nézet beállítása
        LONG_PTR style = GetWindowLongPtrW(hList, GWL_STYLE);

        style &= ~LVS_TYPEMASK;
        style |= LVS_REPORT | LVS_SINGLESEL | LVS_NOCOLUMNHEADER |
            LVS_SHAREIMAGELISTS;

        SetWindowLongPtrW(hList, GWL_STYLE, style);

        SendMessageW(hList, LVM_SETVIEW, LV_VIEW_DETAILS, 0);
       

        


        // Windows Intéző megjelenés
        SetWindowTheme(hList, L"Explorer", nullptr);

        ListView_SetExtendedListViewStyle(
            hList,
            LVS_EX_FULLROWSELECT |
            LVS_EX_DOUBLEBUFFER |
            LVS_EX_ONECLICKACTIVATE);

        // Oszlop létrehozása
        LVCOLUMNW column = {};
        column.mask = LVCF_WIDTH;
        LoadActionIcons(hDlg, hList);
        ListView_EnableGroupView(hList, TRUE);

        
        RECT rc = {};
        GetClientRect(hList, &rc);
        column.cx = (rc.right - rc.left) - 48;

        int colResult = ListView_InsertColumn(hList, 0, &column);

        column.cx = 0;
        ListView_InsertColumn(hList, 1, &column);
        RECT tileRect = {};
        GetClientRect(hList, &tileRect);

        LVTILEVIEWINFO tvi = {};
        tvi.cbSize = sizeof(tvi);
        tvi.dwMask = LVTVIM_TILESIZE | LVTVIM_COLUMNS;
        tvi.dwFlags = LVTVIF_FIXEDSIZE;

        tvi.sizeTile.cx =
            tileRect.right - tileRect.left -
            GetSystemMetrics(SM_CXVSCROLL) - 24;

        tvi.sizeTile.cy = 48;
        tvi.cLines = 1;

        //ListView_SetTileViewInfo(hList, &tvi);
        SendMessageW(hList, WM_SETREDRAW, FALSE, 0);
        std::set<std::wstring> addedHandlers;

        int groupId = 2;

        // Tartalomfüggő műveletcsoportok
        bool mixedContent =
            (data->content.pictures > 0 ? 1 : 0) +
            (data->content.music > 0 ? 1 : 0) +
            (data->content.videos > 0 ? 1 : 0) > 1;

        if (mixedContent)
        {
            AddAutoPlayGroup(
                hList,
                groupId,
                AutoPlayText(17449, L"Vegyes tartalom"));
        }

        for (const auto& eventName : events)
        {
            if (eventName == L"StorageOnArrival" ||
                eventName == L"UnknownContentOnArrival")
            {
                continue;
            }

            LoadAutoPlayEventGroup(
                hList,
                data,
                eventName,
                groupId,
                addedHandlers,
                mixedContent);

            if (!mixedContent)
                ++groupId;
        }

        // Általános műveletek csoportja
        AddAutoPlayGroup(
            hList,
            1,
            AutoPlayText(17448, L"Általános"));
        // Mappa megnyitása
        AutoPlayHandler openFolder;

        openFolder.type = AutoPlayActionType::OpenFolder;
        openFolder.id = L"MSOpenFolder";
        openFolder.eventName = GetPrimaryAutoPlayEvent(events);
        openFolder.action = AutoPlayText(
            17410,
            L"Mappa megnyitása a fájlok megtekintéséhez");
        openFolder.provider = AutoPlayText(
            17411,
            L"Fájlkezelő");
        openFolder.defaultIcon = L"shell32.dll,3";

        AddAutoPlayHandlerItem(
            hList, data, openFolder, 1);

        // Semmilyen művelet
        AutoPlayHandler noAction;

        noAction.type = AutoPlayActionType::NoAction;
        noAction.id = L"MSTakeNoAction";
        noAction.eventName = GetPrimaryAutoPlayEvent(events);
        noAction.action = AutoPlayText(
            17408,
            L"Semmilyen művelet");
        noAction.defaultIcon = L"shell32.dll,-338";

        AddAutoPlayHandlerItem(
            hList, data, noAction, 1);

        // Registryből betöltött művelet
       // Általános tárolóeszköz-műveletek
        if (data->content.driveType != DRIVE_CDROM)
        {
            LoadAutoPlayEventGroup(
                hList,
                data,
                L"StorageOnArrival",
                1,
                addedHandlers);
        }
        DebugLog() << L"Registered dialog actions: "
            << data->handlers.size() << L"\n";

        for (size_t i = 0; i < data->handlers.size(); ++i)
        {
            DebugLog()
                << L"Action [" << i << L"]: "
                << data->handlers[i].id << L"\n";
        }
        SendMessageW(hList, WM_SETREDRAW, TRUE, 0);
        //Sormagasság
        AutoResizeAutoPlayDialog(hDlg);
        RECT listRect = {};
        GetClientRect(hList, &listRect);

        ListView_SetColumnWidth(
            hList,
            0,
            listRect.right - listRect.left - 4);
        RedrawWindow(
            hList,
            nullptr,
            nullptr,
            RDW_INVALIDATE |
            RDW_ERASE |
            RDW_FRAME |
            RDW_UPDATENOW);
        SetTimer(hDlg, AutoPlayStopTimer, 250, nullptr);
        return TRUE;
    }
  case WM_TIMER:
{
    if (wParam == AutoPlayStopTimer)
    {
        if (IsBridgeStopRequested() &&
            IsWindowEnabled(hDlg))
        {
            DebugLog() << L"AutoPlay stop requested.\n";

            EndDialog(hDlg, IDCANCEL);
        }

        return TRUE;
    }

    break;
}
    case WM_NOTIFY:
    {
        auto hdr = reinterpret_cast<NMHDR*>(lParam);
        if (hdr->idFrom == IDC_AUTOPLAY_LIST &&
            hdr->code == NM_CUSTOMDRAW)
        {
            auto cd =
                reinterpret_cast<NMLVCUSTOMDRAW*>(lParam);

            switch (cd->nmcd.dwDrawStage)
            {
            case CDDS_PREPAINT:

                SetWindowLongPtrW(
                    hDlg,
                    DWLP_MSGRESULT,
                    CDRF_NOTIFYITEMDRAW);

                return TRUE;

            case CDDS_ITEMPREPAINT:

                

                SetWindowLongPtrW(
                    hDlg,
                    DWLP_MSGRESULT,
                    CDRF_NOTIFYPOSTPAINT);

                return TRUE;

            case CDDS_ITEMPOSTPAINT:
            {
                if (cd->dwItemType == LVCDI_ITEM)
                {

                    HWND hList = hdr->hwndFrom;

                    int index = static_cast<int>(
                        cd->nmcd.dwItemSpec);

                    LVITEMW item = {};
                    item.mask = LVIF_IMAGE;
                    item.iItem = index;

                    if (ListView_GetItem(hList, &item))
                    {
                        HIMAGELIST images =
                            ListView_GetImageList(
                                hList, LVSIL_NORMAL);

                        RECT rc = {};

                        if (images && item.iImage >= 0 &&
                            ListView_GetItemRect(
                                hList, index, &rc, LVIR_ICON))
                        {
                            int x = rc.left;

                            int y = rc.top +
                                ((rc.bottom - rc.top) - 32) / 2;

                            ImageList_Draw(
                                images,
                                item.iImage,
                                cd->nmcd.hdc,
                                x,
                                y,
                                ILD_TRANSPARENT);
                        }
                    }
                    auto data =
                        reinterpret_cast<AutoPlayDialogData*>(
                            GetWindowLongPtrW(hDlg, DWLP_USER));

                    LVITEMW textItem = {};
                    textItem.mask = LVIF_PARAM;
                    textItem.iItem = index;

                    if (data &&
                        ListView_GetItem(hList, &textItem) &&
                        static_cast<size_t>(textItem.lParam) <
                        data->handlers.size())
                    {
                        const auto& handler =
                            data->handlers[
                                static_cast<size_t>(textItem.lParam)];

                        RECT textRect = {};

                        if (ListView_GetItemRect(
                            hList, index, &textRect, LVIR_BOUNDS))
                        {
                            HDC hdc = cd->nmcd.hdc;

                            int savedDC = SaveDC(hdc);

                            HFONT font = reinterpret_cast<HFONT>(
                                SendMessageW(hList, WM_GETFONT, 0, 0));

                            if (font)
                                SelectObject(hdc, font);

                            SetBkMode(hdc, TRANSPARENT);
                            SetTextColor(hdc, RGB(0, 0, 0));

                            textRect.left += 40;
                            textRect.right -= 4;

                            if (handler.provider.empty())
                            {
                                DrawTextW(
                                    hdc,
                                    handler.action.c_str(),
                                    -1,
                                    &textRect,
                                    DT_SINGLELINE |
                                    DT_VCENTER |
                                    DT_END_ELLIPSIS |
                                    DT_NOPREFIX);
                            }
                            else
                            {
                                int centerY =
                                    (textRect.top + textRect.bottom) / 2;

                                RECT actionRect = textRect;
                                actionRect.bottom = centerY;

                                DrawTextW(
                                    hdc,
                                    handler.action.c_str(),
                                    -1,
                                    &actionRect,
                                    DT_SINGLELINE |
                                    DT_BOTTOM |
                                    DT_END_ELLIPSIS |
                                    DT_NOPREFIX);

                                RECT providerRect = textRect;
                                providerRect.top = centerY;

                                SetTextColor(hdc, RGB(128, 128, 128));

                                DrawTextW(
                                    hdc,
                                    handler.provider.c_str(),
                                    -1,
                                    &providerRect,
                                    DT_SINGLELINE |
                                    DT_TOP |
                                    DT_END_ELLIPSIS |
                                    DT_NOPREFIX);
                            }

                            RestoreDC(hdc, savedDC);
                        }
                    }
                }

                SetWindowLongPtrW(
                    hDlg,
                    DWLP_MSGRESULT,
                    CDRF_DODEFAULT);

                return TRUE;
            }
            }

            SetWindowLongPtrW(
                hDlg,
                DWLP_MSGRESULT,
                CDRF_DODEFAULT);

            return TRUE;
        }
        // AutoPlay műveletek
        if (hdr->idFrom == IDC_AUTOPLAY_LIST &&
            hdr->code == LVN_ITEMACTIVATE)
        {
            auto action =
                reinterpret_cast<NMITEMACTIVATE*>(lParam);

            auto data =
                reinterpret_cast<AutoPlayDialogData*>(
                    GetWindowLongPtrW(hDlg, DWLP_USER));

            if (!data)
                return TRUE;

            auto drivePath = &data->drivePath;
            if (action->iItem < 0)
                return TRUE;

            HWND hList = GetDlgItem(hDlg, IDC_AUTOPLAY_LIST);

            LVITEMW item = {};
            item.mask = LVIF_PARAM;
            item.iItem = action->iItem;

            if (!ListView_GetItem(hList, &item))
                return TRUE;

            size_t handlerIndex = static_cast<size_t>(item.lParam);

            if (handlerIndex >= data->handlers.size())
                return TRUE;

            const AutoPlayHandler& handler =
                data->handlers[handlerIndex];

            bool rememberSelection =
                IsDlgButtonChecked(
                    hDlg,
                    IDC_AUTOPLAY_ALWAYSDO) == BST_CHECKED;
            if (rememberSelection &&
                !CanRememberAutoPlayAction(handler))
            {
                rememberSelection = false;

                DebugLog()
                    << L"AutoPlay: This action cannot be remembered.\n";

                MessageBoxW(
                    hDlg,
                    L"Ez a tartalomfüggő művelet nem jegyezhető meg.\n"
                    L"A kiválasztott művelet egyszeri alkalommal "
                    L"kerül végrehajtásra.",
                    L"Automatikus lejátszás",
                    MB_OK | MB_ICONINFORMATION);
            }
            DebugLog() << L"Selected handler: "
                << handler.id << L"\n";
            DebugLog()
                << L"\n===== AUTOPLAY SELECTION DEBUG ====="
                << L"\nRemember: " << rememberSelection
                << L"\nEvent: " << handler.eventName
                << L"\nHandler: " << handler.id
                << L"\n====================================\n";
            switch (handler.type)
            {
            case AutoPlayActionType::OpenFolder:
            {
                HINSTANCE result = ShellExecuteW(
                    hDlg,
                    L"open",
                    drivePath->c_str(),
                    nullptr,
                    nullptr,
                    SW_SHOWNORMAL);

                if (reinterpret_cast<INT_PTR>(result) <= 32)
                {
                    MessageBoxW(
                        hDlg,
                        L"A meghajtó nem nyitható meg.",
                        L"Automatikus lejátszás",
                        MB_OK | MB_ICONERROR);

                    return TRUE;
                }

                DebugLog() << L"AutoPlay: Open folder "
                    << *drivePath << L"\n";
                if (rememberSelection &&
                    !handler.eventName.empty())
                {
                    if (!SaveAutoPlaySelection(
                        handler.eventName,
                        handler.id))
                    {
                        MessageBoxW(
                            hDlg,
                            L"Az automatikus lejátszási beállítás "
                            L"mentése nem sikerült.",
                            L"Automatikus lejátszás",
                            MB_OK | MB_ICONWARNING);
                    }
                }
                EndDialog(hDlg, IDOK);
                return TRUE;
            }

            case AutoPlayActionType::NoAction:
            {
                DebugLog() << L"AutoPlay: No action\n";

                if (rememberSelection &&
                    !handler.eventName.empty())
                {
                    if (!SaveAutoPlaySelection(
                        handler.eventName,
                        handler.id))
                    {
                        MessageBoxW(
                            hDlg,
                            L"Az automatikus lejátszási beállítás "
                            L"mentése nem sikerült.",
                            L"Automatikus lejátszás",
                            MB_OK | MB_ICONWARNING);
                    }
                }

                EndDialog(hDlg, IDOK);
                return TRUE;
            }

            case AutoPlayActionType::RegisteredHandler:
            {
                if (InvokeAutoPlayHandler(
                    hDlg, handler, data->drivePath))
                {
                    if (rememberSelection &&
                        !handler.eventName.empty())
                    {
                        SaveAutoPlaySelection(
                            handler.eventName,
                            handler.id);
                    }

                    EndDialog(hDlg, IDOK);
                    return TRUE; // EZ HIÁNYZOTT!
                }

                MessageBoxW(
                    hDlg,
                    L"A művelet nem hajtható végre.",
                    L"Automatikus lejátszás",
                    MB_OK | MB_ICONERROR);

                return TRUE;
            }
            }

        }

        // Vezérlőpult hivatkozás
        if (hdr->idFrom == IDC_AUTOPLAY_CPLLINK &&
            (hdr->code == NM_CLICK ||
                hdr->code == NM_RETURN))
        {
            HINSTANCE result = ShellExecuteW(
                hDlg,
                L"open",
                L"control.exe",
                L"/name Microsoft.AutoPlay",
                nullptr,
                SW_SHOWNORMAL);

            if (reinterpret_cast<INT_PTR>(result) > 32)
            {
                EndDialog(hDlg, IDOK);
            }
            else
            {
                MessageBoxW(
                    hDlg,
                    L"A Vezérlőpult nem nyitható meg.",
                    L"Automatikus lejátszás",
                    MB_OK | MB_ICONERROR);
            }

            return TRUE;
        }

        break;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDCANCEL)
        {
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        break;
    case WM_DESTROY:
    {
        KillTimer(hDlg, AutoPlayStopTimer);
        if (activeAutoPlayDialog == hDlg)
    activeAutoPlayDialog = nullptr;
        HICON hIcon = reinterpret_cast<HICON>(
            RemovePropW(hDlg, L"DriveIcon"));
        if (hIcon)
        {
            SendMessageW(hDlg, WM_SETICON, ICON_SMALL, 0);
            SendMessageW(hDlg, WM_SETICON, ICON_BIG, 0);

            SendDlgItemMessageW(hDlg,
                IDC_AUTOPLAY_ICON, STM_SETICON, 0, 0);

            DestroyIcon(hIcon);
        }
      

        HWND hList = GetDlgItem(
            hDlg, IDC_AUTOPLAY_LIST);

        HIMAGELIST images =
            reinterpret_cast<HIMAGELIST>(
                RemovePropW(hDlg, L"ActionImages"));

        HIMAGELIST rowImages =
            reinterpret_cast<HIMAGELIST>(
                RemovePropW(hDlg, L"RowImages"));

        ListView_SetImageList(
            hList, nullptr, LVSIL_NORMAL);

        ListView_SetImageList(
            hList, nullptr, LVSIL_SMALL);

        if (images)
            ImageList_Destroy(images);

        if (rowImages)
            ImageList_Destroy(rowImages);
        HFONT hTitleFont = reinterpret_cast<HFONT>(
            RemovePropW(hDlg, L"TitleFont"));

        if (hTitleFont)
        {
            SendDlgItemMessageW(hDlg,
                IDC_AUTOPLAY_TITLE,
                WM_SETFONT,
                reinterpret_cast<WPARAM>(
                    GetStockObject(DEFAULT_GUI_FONT)),
                FALSE);

            DeleteObject(hTitleFont);
        }

        return TRUE;
    }
    case WM_CTLCOLORDLG:
        return reinterpret_cast<INT_PTR>(
            GetStockObject(WHITE_BRUSH));

    case WM_CTLCOLORSTATIC:
    {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND hControl = reinterpret_cast<HWND>(lParam);

        SetBkColor(hdc, RGB(255, 255, 255));
        SetBkMode(hdc, TRANSPARENT);

        if (GetDlgCtrlID(hControl) == IDC_AUTOPLAY_TITLE)
        {
            SetTextColor(hdc, RGB(0, 51, 153));
        }

        return reinterpret_cast<INT_PTR>(
            GetStockObject(WHITE_BRUSH));
    }
    case WM_CLOSE:
        EndDialog(hDlg, IDCANCEL);
        return TRUE;
    }

    return FALSE;
}
static INT_PTR CALLBACK AutoPlayDlgProc(
    HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
    try
    {
        return AutoPlayDlgProcImpl(hDlg, message, wParam, lParam);
    }
    catch (...)
    {
        OutputDebugStringW(L"[AeroBridge] C++ exception in AutoPlay dialog.\n");
        if (message == WM_DESTROY || message == WM_NCDESTROY)
        {
            if (activeAutoPlayDialog == hDlg)
                activeAutoPlayDialog = nullptr;
            return FALSE;
        }
        EndDialog(hDlg, IDCANCEL);
        return TRUE;
    }
}

void CloseAutoPlayDialog()
{
    if (activeAutoPlayDialog &&
        IsWindow(activeAutoPlayDialog) &&
        IsWindowEnabled(activeAutoPlayDialog))
    {
        EndDialog(activeAutoPlayDialog, IDCANCEL);
    }
}
bool ShowAutoPlayDialog(const std::wstring& drivePath)
{
    HMODULE module = GetAeroModuleHandle();

#ifdef AERO_BRIDGE_DLL

    // A DLL saját aktiválási környezete.
    struct ScopedActivationContext
    {
        HANDLE handle = INVALID_HANDLE_VALUE;
        ULONG_PTR cookie = 0;
        bool active = false;

        ~ScopedActivationContext()
        {
            if (active)
                DeactivateActCtx(0, cookie);

            if (handle != INVALID_HANDLE_VALUE)
                ReleaseActCtx(handle);
        }
    } context;

    ACTCTXW act = {};
    act.cbSize = sizeof(act);

    act.dwFlags =
        ACTCTX_FLAG_HMODULE_VALID |
        ACTCTX_FLAG_RESOURCE_NAME_VALID;

    act.hModule = module;
    act.lpResourceName = MAKEINTRESOURCEW(2);

    context.handle = CreateActCtxW(&act);

    if (context.handle == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();

        BridgeLog() << L"CreateActCtx failed: "
            << error << L"\n";

        return false;
    }

    context.active =
        ActivateActCtx(
            context.handle,
            &context.cookie) != FALSE;

    if (!context.active)
    {
        DWORD error = GetLastError();

        BridgeLog() << L"ActivateActCtx failed: "
            << error << L"\n";

        return false;
    }

    DebugLog() << L"DLL activation context: OK\n";

#endif

    INITCOMMONCONTROLSEX icc = {};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_LINK_CLASS;

    BOOL initialized = InitCommonControlsEx(&icc);

    DebugLog() << L"Common Controls: "
        << (initialized ? L"OK" : L"FAILED")
        << L"\n";

    DebugLog() << L"Opening AutoPlay dialog...\n";

    AutoPlayDialogData data;
    data.drivePath = drivePath;

    SetLastError(ERROR_SUCCESS);

    INT_PTR result = DialogBoxParamW(
        module,
        MAKEINTRESOURCEW(IDD_AUTOPLAY),
        nullptr,
        AutoPlayDlgProc,
        reinterpret_cast<LPARAM>(&data));

    if (result == -1)
    {
        DWORD error = GetLastError();

        BridgeLog() << L"DialogBoxParamW failed. Error: "
            << error << L"\n";

        return false;
    }

    return true;
}
std::wstring ExtractAutoPlayDrive(const std::wstring& title)
{
    size_t pos = title.rfind(L" (");

    if (pos == std::wstring::npos || pos + 4 >= title.size())
        return L"";

    wchar_t letter = title[pos + 2];

    if (letter >= L'a' && letter <= L'z')
        letter -= L'a' - L'A';

    if (letter >= L'A' && letter <= L'Z' &&
        title[pos + 3] == L':' &&
        title[pos + 4] == L')')
    {
        std::wstring drivePath;
        drivePath += letter;
        drivePath += L":\\";

        return drivePath;
    }

    return L"";
}