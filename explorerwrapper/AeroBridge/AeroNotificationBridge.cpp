// Aero Notification Bridge 0.6 - Automatic notification forwarding with app icons and click handling
// VS2026, C++17, x64, Console, Unicode
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <shcore.h>
#include <wincodec.h>
#include <memory>
#include <type_traits>
#include <winrt/Windows.Storage.Streams.h>
#include <iostream>
#include <string>
#include <utility>
#include <deque>
#include <unordered_set>
#include <io.h>
#include <fcntl.h>
#include <conio.h>
#include <cwchar>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.UI.Notifications.h>
#include <winrt/Windows.UI.Notifications.Management.h>
#include "sqlite3.h"
#include <winrt/Windows.Data.Xml.Dom.h>
#include <roapi.h>
#include <winstring.h>
#include <inspectable.h>
#include <windows.foundation.h>
#include <windows.foundation.collections.h>
#include "AutoPlay.h"
#include <dbt.h>
#include <vector>
#include <cstring>
#include "DebugLog.h"
#include <streambuf>
#include "AeroModule.h"
#include "AeroLifecycle.h"
#include <thread>
#include <functional>
#include <atomic>
#include <process.h>
#include <mutex>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "windowsapp.lib")
using namespace winrt;
using namespace winrt::Windows::UI::Notifications;
using namespace winrt::Windows::UI::Notifications::Management;

static std::atomic_bool bridgeCanUnload{ true };
static constexpr UINT TrayId = 1;
static constexpr UINT TrayMessage = WM_APP + 1;
static constexpr UINT_PTR PollTimer = 1, QueueTimer = 2;
static UserNotificationListener listener{ nullptr };
static std::unordered_set<uint32_t> knownIds;
// Own custom icons until the balloon finishes. Shared system icons are not owned.
struct IconDeleter { void operator()(std::remove_pointer_t<HICON>* h) const noexcept { if (h) DestroyIcon(h); } };
using OwnedIcon = std::unique_ptr<std::remove_pointer_t<HICON>, IconDeleter>;
struct Balloon
{
    std::wstring title, body;
    OwnedIcon icon{};
    std::wstring appId{};
    std::wstring launchArgs{};
    std::wstring activationType{};
    bool useAppTrayIcon = false;
};
static OwnedIcon activeIcon;
static std::wstring activeAppId;
static std::wstring activeTitle;
static std::wstring activeLaunchArgs;
static std::wstring activeActivationType;
struct AeroSettings
{
    bool enableNotifications = true;
    bool enableAutoPlay = true;
    bool enableDebugLog = false;
};

static AeroSettings aeroSettings;
static bool consoleMode = false;
static std::atomic_bool stopRequested{ false };
static HANDLE bridgeThread = nullptr;
static std::mutex bridgeThreadMutex;
static bool autoPlayDialogOpen = false;
class NullLogBuffer : public std::wstreambuf
{
protected:

    int_type overflow(int_type ch) override
    {
        return traits_type::not_eof(ch);
    }

    std::streamsize xsputn(
        const wchar_t*,
        std::streamsize count) override
    {
        return count;
    }
};

static NullLogBuffer nullLogBuffer;
static std::wostream nullLog(&nullLogBuffer);

// The monitor thread owns these streams. No host CRT stream redirection.
class DebuggerLogBuffer : public std::wstreambuf
{
    static constexpr size_t BufferSize = 2048;
    wchar_t buffer[BufferSize]{};
    size_t length = 0;

    void FlushLine()
    {
        if (length == 0)
            return;

        buffer[length] = L'\0';

        DWORD error = GetLastError();
        OutputDebugStringW(buffer);
        SetLastError(error);

        length = 0;
    }

    void Append(wchar_t ch)
    {
        // Keep UTF-16 surrogate pairs together at the chunk boundary.
        if (length == BufferSize - 2 &&
            ch >= 0xD800 && ch <= 0xDBFF)
        {
            FlushLine();
        }

        buffer[length++] = ch;

        if (ch == L'\n' || length == BufferSize - 1)
            FlushLine();
    }

protected:
    int_type overflow(int_type ch) override
    {
        if (traits_type::eq_int_type(ch, traits_type::eof()))
            FlushLine();
        else
            Append(traits_type::to_char_type(ch));

        return traits_type::not_eof(ch);
    }

    std::streamsize xsputn(
        const wchar_t* text,
        std::streamsize count) override
    {
        for (std::streamsize i = 0; i < count; ++i)
            Append(text[i]);

        return count;
    }

    int sync() override
    {
        FlushLine();
        return 0;
    }
};

static DebuggerLogBuffer debuggerLogBuffer;
static std::wostream debuggerLog(&debuggerLogBuffer);

std::wostream& BridgeLog()
{
#ifdef AERO_BRIDGE_DLL
    return debuggerLog;
#else
    return consoleMode ? std::wcout : debuggerLog;
#endif
}

std::wostream& DebugLog()
{
    if (aeroSettings.enableDebugLog)
        return BridgeLog();

    return nullLog;
}
static constexpr wchar_t AeroRegistryPath[] =  L"Software\\Microsoft\\Windows\\CurrentVersion\\"  L"Explorer\\Advanced";

static std::wstring ReadNotificationXml(uint32_t id)
{
    wchar_t path[32768]{};

    DWORD len = ExpandEnvironmentStringsW(
        L"%LOCALAPPDATA%\\Microsoft\\Windows\\Notifications\\wpndatabase.db",
        path,
        _countof(path));

    if (len == 0 || len > _countof(path))
        return {};

    std::string utf8Path = winrt::to_string(path);

    sqlite3* db = nullptr;

    int rc = sqlite3_open_v2(
        utf8Path.c_str(),
        &db,
        SQLITE_OPEN_READONLY,
        nullptr);

    if (rc != SQLITE_OK)
    {
        BridgeLog() << L"SQLite open error: "
            << rc << L"\n";

        if (db)
            sqlite3_close(db);

        return {};
    }

    sqlite3_busy_timeout(db, 500);

    sqlite3_stmt* stmt = nullptr;
    std::wstring xml;

    const char* sql =
        "SELECT CAST(Payload AS TEXT) "
        "FROM Notification "
        "WHERE Id = ?1 AND Type = 'toast';";

    rc = sqlite3_prepare_v2(
        db, sql, -1, &stmt, nullptr);

    if (rc == SQLITE_OK)
    {
        sqlite3_bind_int64(
            stmt, 1, static_cast<sqlite3_int64>(id));

        rc = sqlite3_step(stmt);

        if (rc == SQLITE_ROW)
        {
            const wchar_t* text =
                static_cast<const wchar_t*>(
                    sqlite3_column_text16(stmt, 0));

            if (text)
                xml.assign(text);
        }
        else
        {
            DebugLog() << L"SQLite step result: "
                << rc << L"\n";
        }
    }
    else
    {
        BridgeLog() << L"SQLite prepare error: "
            << rc << L"\n";
    }

    if (stmt)
        sqlite3_finalize(stmt);

    sqlite3_close(db);

    return xml;
}
static bool ParseToastXml(
    std::wstring const& xml,
    std::wstring& launchArgs,
    std::wstring& activationType)
{
    launchArgs.clear();
    activationType.clear();

    if (xml.empty())
        return false;

    try
    {
        using namespace winrt::Windows::Data::Xml::Dom;

        XmlDocument doc;
        XmlLoadSettings settings;

        settings.ProhibitDtd(true);
        settings.ResolveExternals(false);

        doc.LoadXml(winrt::hstring(xml), settings);

        auto root = doc.DocumentElement();

        if (!root || root.TagName() != L"toast")
            return false;

        launchArgs = root.GetAttribute(L"launch").c_str();

        activationType =
            root.GetAttribute(L"activationType").c_str();

        if (activationType.empty())
            activationType = L"foreground";

        return true;
    }
    catch (winrt::hresult_error const& ex)
    {
        DebugLog() << L"XML parse error: "
            << ex.message().c_str() << L"\n";

        launchArgs.clear();
        activationType.clear();

        return false;
    }
}
MIDL_INTERFACE("6152E266-8805-4B1E-9FC9-4DF263E44E8B")
IToastActivatorSwitch : public ::IInspectable
{
public:

    // VTable +0x30
    virtual HRESULT STDMETHODCALLTYPE Initialize(
        UINT32 arg1,
        UINT64 arg2,
        UINT64 arg3
    ) = 0;

    // VTable +0x38
    virtual HRESULT STDMETHODCALLTYPE Activate(
        HSTRING appId,
        HSTRING arguments,
        HSTRING activationType,
        ABI::Windows::Foundation::Collections::IPropertySet* properties,
        IUnknown* userInput
    ) = 0;

    // VTable +0x40
    virtual HRESULT STDMETHODCALLTYPE CanActivate(
        HSTRING appId,
        HSTRING activationType,
        ABI::Windows::Foundation::Collections::IPropertySet* properties,
        boolean* result
    ) = 0;
};
static bool ActivateOriginalToast(
    std::wstring const& appId,
    std::wstring const& launchArgs,
    std::wstring const& activationType)
{
    if (appId.empty() || activationType.empty())
        return false;

    // Only supported activation types.
    if (activationType != L"foreground" &&
        activationType != L"protocol")
    {
        return false;
    }

    if (activationType == L"protocol" &&
        launchArgs.empty())
    {
        return false;
    }

    try
    {
        using ABIPropertySet =
            ABI::Windows::Foundation::Collections::IPropertySet;

        winrt::hstring className =
            L"Windows.Internal.Notifications.ToastActivatorSwitch";

        winrt::com_ptr<::IInspectable> instance;

        winrt::check_hresult(
            RoActivateInstance(
                reinterpret_cast<HSTRING>(
                    winrt::get_abi(className)),
                instance.put()));

        auto activator =
            instance.as<IToastActivatorSwitch>();

        winrt::Windows::Foundation::Collections::PropertySet
            properties;

        auto inputVector =
            winrt::single_threaded_vector<winrt::hstring>();

        auto inputView = inputVector.GetView();

        winrt::hstring hAppId(appId);
        winrt::hstring hArguments(launchArgs);
        winrt::hstring hType(activationType);

        auto propertyAbi =
            reinterpret_cast<ABIPropertySet*>(
                winrt::get_abi(properties));

        boolean canActivate = false;

        HRESULT hr = activator->CanActivate(
            reinterpret_cast<HSTRING>(
                winrt::get_abi(hAppId)),
            reinterpret_cast<HSTRING>(
                winrt::get_abi(hType)),
            propertyAbi,
            &canActivate);

        DebugLog() << L"CanActivate HRESULT: 0x"
            << std::hex
            << static_cast<unsigned>(hr)
            << std::dec << L"\n";

        DebugLog() << L"CanActivate result: "
            << (canActivate ? L"TRUE" : L"FALSE")
            << L"\n";

        if (FAILED(hr) || !canActivate)
            return false;

        hr = activator->Activate(
            reinterpret_cast<HSTRING>(
                winrt::get_abi(hAppId)),
            reinterpret_cast<HSTRING>(
                winrt::get_abi(hArguments)),
            reinterpret_cast<HSTRING>(
                winrt::get_abi(hType)),
            propertyAbi,
            reinterpret_cast<IUnknown*>(
                winrt::get_abi(inputView)));

        DebugLog() << L"Activate HRESULT: 0x"
            << std::hex
            << static_cast<unsigned>(hr)
            << std::dec << L"\n";

        return SUCCEEDED(hr);
    }
    catch (winrt::hresult_error const& ex)
    {
        DebugLog() << L"Toast activation error: "
            << ex.message().c_str()
            << L"\n";

        return false;
    }
}
static void OpenNotificationApp(std::wstring const& appId)
{
    if (appId.empty()) {
        DebugLog() << L"No application ID (test or unavailable).\n";
        return;
    }
    DebugLog() << L"Opening app: " << appId << L"\n";
    try {
        auto manager = create_instance<IApplicationActivationManager>(
            CLSID_ApplicationActivationManager, CLSCTX_LOCAL_SERVER);
        CoAllowSetForegroundWindow(manager.get(), nullptr);
        DWORD pid = 0;
        HRESULT hr = manager->ActivateApplication(appId.c_str(), nullptr, AO_NONE, &pid);
        DebugLog() << L"ActivateApplication: 0x" << std::hex
            << static_cast<unsigned>(hr) << std::dec << L" PID: " << pid << L"\n";
        if (SUCCEEDED(hr)) return;
    }
    catch (hresult_error const& ex) {
        DebugLog() << L"Activation error: " << ex.message().c_str() << L"\n";
    }
    // Resolve only the registered application in AppsFolder, not a command line.
    std::wstring path = L"shell:AppsFolder\\" + appId;
    PIDLIST_ABSOLUTE pidl = nullptr;
    HRESULT hr = SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr);
    if (SUCCEEDED(hr) && pidl) {
        SHELLEXECUTEINFOW se{};
        se.cbSize = sizeof(se);
        se.fMask = SEE_MASK_IDLIST | SEE_MASK_FLAG_NO_UI;
        se.lpIDList = pidl;
        se.nShow = SW_SHOWNORMAL;
        BOOL ok = ShellExecuteExW(&se);
        DWORD error = ok ? 0 : GetLastError();
        CoTaskMemFree(pidl);
        (ok ? DebugLog() : BridgeLog()) << L"AppsFolder launch: " << (ok ? L"OK" : L"FAILED")
            << L" error=" << error << L"\n";
    }
    else {
        if (pidl) CoTaskMemFree(pidl);
        BridgeLog() << L"App not available in AppsFolder: 0x" << std::hex
            << static_cast<unsigned>(hr) << std::dec << L"\n";
    }
}


static OwnedIcon NormalizeAppIcon(
    IWICImagingFactory* factory, IWICBitmapDecoder* decoder)
{
    int w = GetSystemMetrics(SM_CXICON);
    int h = GetSystemMetrics(SM_CYICON);

    if (w <= 0 || h <= 0 || w > 256 || h > 256)
        return {};

    com_ptr<IWICBitmapFrameDecode> frame;

    check_hresult(decoder->GetFrame(0, frame.put()));

    UINT sourceW = 0;
    UINT sourceH = 0;

    check_hresult(frame->GetSize(&sourceW, &sourceH));

    if (!sourceW || !sourceH ||
        sourceW > 2048 || sourceH > 2048)
        return {};

    // Forráskép átalakítása 32 bites formátumba
    com_ptr<IWICFormatConverter> converter;

    check_hresult(factory->CreateFormatConverter(
        converter.put()));

    check_hresult(converter->Initialize(
        frame.get(),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeCustom));

    UINT sourceStride = sourceW * 4;

    std::vector<BYTE> source(sourceStride * sourceH);

    check_hresult(converter->CopyPixels(
        nullptr,
        sourceStride,
        static_cast<UINT>(source.size()),
        source.data()));

    // Látható képpontok határainak meghatározása
    int left = sourceW;
    int top = sourceH;
    int right = -1;
    int bottom = -1;

    for (UINT y = 0; y < sourceH; ++y)
    {
        for (UINT x = 0; x < sourceW; ++x)
        {
            BYTE alpha =
                source[y * sourceStride + x * 4 + 3];

            if (alpha > 8)
            {
                if (static_cast<int>(x) < left) left = x;
                if (static_cast<int>(x) > right) right = x;
                if (static_cast<int>(y) < top) top = y;
                if (static_cast<int>(y) > bottom) bottom = y;
            }
        }
    }

    if (right < left || bottom < top)
        return {};

    int cropW = right - left + 1;
    int cropH = bottom - top + 1;

    // Átlátszó margó levágása
    WICRect cropRect =
    {
        left,
        top,
        cropW,
        cropH
    };

    com_ptr<IWICBitmapClipper> clipper;

    check_hresult(factory->CreateBitmapClipper(
        clipper.put()));

    check_hresult(clipper->Initialize(
        converter.get(),
        &cropRect));

    // Aránytartó átméretezés, 1 pixeles margóval
    int availableW = w > 2 ? w - 2 : w;
    int availableH = h > 2 ? h - 2 : h;

    int targetW = availableW;
    int targetH = availableH;

    if (cropW * availableH > cropH * availableW)
        targetH = availableW * cropH / cropW;
    else
        targetW = availableH * cropW / cropH;

    if (targetW < 1) targetW = 1;
    if (targetH < 1) targetH = 1;

    com_ptr<IWICBitmapScaler> scaler;

    check_hresult(factory->CreateBitmapScaler(
        scaler.put()));

    check_hresult(scaler->Initialize(
        clipper.get(),
        targetW,
        targetH,
        WICBitmapInterpolationModeFant));

    UINT targetStride = targetW * 4;

    std::vector<BYTE> scaled(targetStride * targetH);

    check_hresult(scaler->CopyPixels(
        nullptr,
        targetStride,
        static_cast<UINT>(scaled.size()),
        scaled.data()));

    // Végleges ikon bitmap
    BITMAPINFO bi{};

    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* pixels = nullptr;

    HBITMAP color = CreateDIBSection(
        nullptr,
        &bi,
        DIB_RGB_COLORS,
        &pixels,
        nullptr,
        0);

    if (!color)
        return {};

    std::memset(pixels, 0, w * h * 4);

    // Kép középre igazítása
    int offsetX = (w - targetW) / 2;
    int offsetY = (h - targetH) / 2;

    BYTE* destination =
        static_cast<BYTE*>(pixels);

    for (int y = 0; y < targetH; ++y)
    {
        std::memcpy(
            destination +
                ((y + offsetY) * w + offsetX) * 4,
            scaled.data() + y * targetStride,
            targetStride);
    }

    BYTE maskBits[8192]{};

    HBITMAP mask = CreateBitmap(
        w, h, 1, 1, maskBits);

    if (!mask)
    {
        DeleteObject(color);
        return {};
    }

    ICONINFO ii{};

    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = mask;

    OwnedIcon result(CreateIconIndirect(&ii));

    DeleteObject(mask);
    DeleteObject(color);

    DebugLog() << L"\n===== APP ICON NORMALIZATION =====\n";

    DebugLog() << L"Source: "
        << sourceW << L"x" << sourceH << L"\n";

    DebugLog() << L"Cropped: "
        << cropW << L"x" << cropH << L"\n";

    DebugLog() << L"Scaled: "
        << targetW << L"x" << targetH << L"\n";

    DebugLog() << L"Final icon: "
        << w << L"x" << h << L"\n";

    DebugLog() << L"==================================\n";

    return result;
}

static OwnedIcon ReadAppIcon(
    winrt::Windows::ApplicationModel::AppDisplayInfo const& display)
{
    // Nagyobb felbontású forráskép lekérése
    auto ref = display.GetLogo(
        winrt::Windows::Foundation::Size{ 128.0f, 128.0f });

    if (!ref)
        return {};

    auto stream = ref.OpenReadAsync().get();

    if (!stream || stream.Size() == 0 ||
        stream.Size() > 16ULL * 1024 * 1024)
        return {};

    com_ptr<IStream> input;

    check_hresult(CreateStreamOverRandomAccessStream(
        get_unknown(stream),
        __uuidof(IStream),
        input.put_void()));

    auto factory = create_instance<IWICImagingFactory>(
        CLSID_WICImagingFactory,
        CLSCTX_INPROC_SERVER);

    com_ptr<IWICBitmapDecoder> decoder;

    check_hresult(factory->CreateDecoderFromStream(
        input.get(),
        nullptr,
        WICDecodeMetadataCacheOnLoad,
        decoder.put()));

    return NormalizeAppIcon(factory.get(), decoder.get());
}

// Registry icon metadata is read-only. Paths must refer to local files.
static std::wstring ReadAppRegistrationValue(
    std::wstring const& appId, LPCWSTR valueName)
{
    if (appId.empty() || appId.find_first_of(L"\\/") != std::wstring::npos)
        return {};

    std::wstring key = L"AppUserModelId\\" + appId;
    wchar_t buffer[32768]{};
    DWORD size = sizeof(buffer);
    if (RegGetValueW(HKEY_CLASSES_ROOT, key.c_str(), valueName,
        RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buffer, &size)
        != ERROR_SUCCESS)
        return {};

    return buffer;
}

static std::wstring TrimIconLocation(std::wstring text)
{
    auto first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos)
        return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}

// Accept a direct path or a shell resource location: @file.dll,-123.
// For DisplayName the numeric suffix identifies a STRING, not an icon.
static bool ParseIconLocation(std::wstring location, bool displayName,
    std::wstring& path, int& iconIndex)
{
    location = TrimIconLocation(std::move(location));
    if (location.empty())
        return false;

    bool indirect = location.front() == L'@';
    if (displayName && !indirect)
        return false;
    if (indirect)
        location.erase(0, 1);

    iconIndex = 0;
    bool hasIndex = false;
    auto comma = location.rfind(L',');
    if (comma != std::wstring::npos) {
        auto suffix = TrimIconLocation(location.substr(comma + 1));
        wchar_t* end = nullptr;
        errno = 0;
        long value = std::wcstol(suffix.c_str(), &end, 10);
        if (!suffix.empty() && end != suffix.c_str() && *end == L'\0' &&
            errno != ERANGE && value >= INT_MIN && value <= INT_MAX) {
            iconIndex = static_cast<int>(value);
            location.resize(comma);
            hasIndex = true;
        }
    }
    if (displayName) {
        if (!hasIndex)
            return false;
        iconIndex = 0; // Never use the DisplayName string's resource ID.
    }
    else if (indirect && !hasIndex)
        return false;

    path = TrimIconLocation(std::move(location));
    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"')
        path = path.substr(1, path.size() - 2);

    return !path.empty() && path.find(L'"') == std::wstring::npos;
}

static OwnedIcon ReadLocalRegisteredIcon(std::wstring const& path,
    int iconIndex, bool allowResource)
{
    if (path.size() < 7 || path[1] != L':' || path[2] != L'\\')
        return {};

    wchar_t root[] = { path[0], L':', L'\\', L'\0' };
    if (GetDriveTypeW(root) != DRIVE_FIXED)
        return {};

    auto extension = path.c_str() + path.size() - 4;
    bool isPng = _wcsicmp(extension, L".png") == 0;
    bool isResource = _wcsicmp(extension, L".exe") == 0 ||
                      _wcsicmp(extension, L".dll") == 0 ||
                      _wcsicmp(extension, L".ico") == 0;
    if (!isPng && (!allowResource || !isResource))
        return {};

    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs) ||
        (attrs.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        attrs.nFileSizeHigh || !attrs.nFileSizeLow ||
        (isPng && attrs.nFileSizeLow > 16 * 1024 * 1024))
        return {};

    if (isResource) {
        HICON rawIcon = nullptr;
        UINT count = ExtractIconExW(path.c_str(), iconIndex,
            &rawIcon, nullptr, 1);
        OwnedIcon icon(rawIcon);
        if (count != 1 || !icon)
            return {};
        return icon;
    }

    try {
        auto factory = create_instance<IWICImagingFactory>(
            CLSID_WICImagingFactory, CLSCTX_INPROC_SERVER);
        com_ptr<IWICBitmapDecoder> decoder;
        check_hresult(factory->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnLoad, decoder.put()));

        return NormalizeAppIcon(factory.get(), decoder.get());
    }
    catch (hresult_error const& ex) {
        DebugLog() << L"[AppIcon] IconUri error: " << ex.message().c_str() << L"\n";
        return {};
    }
}

static OwnedIcon ReadRegisteredAppIcon(std::wstring const& appId,
    bool allowResource, bool displayName = false)
{
    LPCWSTR valueName = displayName ? L"DisplayName" : L"IconUri";
    auto location = ReadAppRegistrationValue(appId, valueName);
    std::wstring path;
    int iconIndex = 0;
    if (!ParseIconLocation(std::move(location), displayName, path, iconIndex))
        return {};

    // REG_EXPAND_SZ is expanded by RegGetValueW; handle REG_SZ with variables too.
    if (path.find(L'%') != std::wstring::npos) {
        wchar_t expanded[32768]{};
        DWORD length = ExpandEnvironmentStringsW(path.c_str(), expanded,
            ARRAYSIZE(expanded));
        if (!length || length > ARRAYSIZE(expanded))
            return {};
        path = expanded;
    }

    auto icon = ReadLocalRegisteredIcon(path, iconIndex, allowResource);
    if (icon)
        DebugLog() << L"[AppIcon] Registry " << valueName
                   << (displayName ? L" module fallback: " : L": ")
                   << path << L" (index " << iconIndex << L")\n";
    return icon;
}

// Desktop applications may not provide a WinRT logo.
static OwnedIcon ReadAppsFolderIcon(std::wstring const& appId)
{
    if (appId.empty())
        return {};

    std::wstring path = L"shell:AppsFolder\\" + appId;
    PIDLIST_ABSOLUTE pidl = nullptr;
    HRESULT hr = SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr);
    if (FAILED(hr) || !pidl) {
        if (pidl) CoTaskMemFree(pidl);
        DebugLog() << L"[AppIcon] AppsFolder resolve failed: " << appId
                   << L" (0x" << std::hex << static_cast<unsigned>(hr)
                   << std::dec << L")\n";
        return {};
    }

    SHFILEINFOW info{};
    auto result = SHGetFileInfoW(reinterpret_cast<LPCWSTR>(pidl), 0,
        &info, sizeof(info), SHGFI_PIDL | SHGFI_ICON | SHGFI_LARGEICON);
    CoTaskMemFree(pidl);

    OwnedIcon icon(info.hIcon);
    if (!result || !icon)
        return {};

    DebugLog() << L"[AppIcon] AppsFolder icon: " << appId << L"\n";
    return icon;
}

static std::deque<Balloon> pending;
static bool iconAdded = false, busy = false, polling = false;
static ULONGLONG sentAt = 0;
static ULONGLONG retryAt = 0;
static unsigned failures = 0;
static UINT taskbarCreated = 0;

static NOTIFYICONDATAW MakeIconData(HWND hwnd)
{
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = TrayId;
    return nid;
}
static bool AddIcon(HWND hwnd)
{
    auto nid = MakeIconData(hwnd);
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = TrayMessage;
    nid.hIcon = LoadIconW(nullptr, IDI_INFORMATION);
    wcscpy_s(nid.szTip, L"Aero Notification Bridge");
    iconAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (iconAdded) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
    (iconAdded ? DebugLog() : BridgeLog()) << L"NIM_ADD: " << (iconAdded ? L"OK" : L"FAILED") << L"\n";
    return iconAdded;
}
// Do not split UTF-16 surrogate pairs at the balloon length limit.
template<size_t N> static void CopyText(wchar_t(&dest)[N], std::wstring const& text)
{
    size_t count = text.size() < N - 1 ? text.size() : N - 1;
    if (count && count < text.size() && text[count - 1] >= 0xD800 && text[count - 1] <= 0xDBFF)
        --count;
    wmemcpy(dest, text.data(), count);
    dest[count] = 0;
}
static void SendNext(HWND hwnd)
{
    
    if (busy || pending.empty() || GetTickCount64() < retryAt) return;
    auto& item = pending.front();
    if (!iconAdded) AddIcon(hwnd);
    bool sent = false;
    if (iconAdded) {
        auto nid = MakeIconData(hwnd);
        // Packaged applications retain their own temporary tray icon.
        // Desktop and system notifications keep the bridge information icon.
        nid.uFlags = NIF_INFO;
        if (item.useAppTrayIcon && item.icon) {
            nid.uFlags |= NIF_ICON;
            nid.hIcon = item.icon.get();
        }
        nid.dwInfoFlags = item.icon
            ? (NIIF_USER | NIIF_LARGE_ICON)
            : (NIIF_INFO | NIIF_LARGE_ICON);
        nid.hBalloonIcon = item.icon.get();

        CopyText(nid.szInfoTitle, item.title);
        CopyText(nid.szInfo, item.body);
        sent = Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
        if (!sent) {
            DebugLog() << L"Balloon modify failed; trying standard balloon.\n";
            nid.uFlags = NIF_INFO;
            nid.hIcon = nullptr;
            nid.hBalloonIcon = nullptr;
            nid.dwInfoFlags = NIIF_INFO;
            sent = Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
        }
    }
    if (sent) {
        DebugLog() << L"Balloon sent: " << item.title << L"\n";

        activeIcon = std::move(item.icon);
        activeAppId = std::move(item.appId);
        activeLaunchArgs = std::move(item.launchArgs);
        activeActivationType = std::move(item.activationType);

        activeTitle = std::move(item.title); // ÚJ

        pending.pop_front();
        busy = true;
        sentAt = GetTickCount64();
        failures = 0;
        retryAt = 0;
        return;
    }
    ++failures;
    BridgeLog() << L"NIM_MODIFY failed (" << failures << L"/3).\n";
    // Recover a stale tray registration before the next attempt.
    auto old = MakeIconData(hwnd);
    Shell_NotifyIconW(NIM_DELETE, &old);
    iconAdded = false;
    if (failures >= 3) {
        BridgeLog() << L"Balloon skipped after 3 failures: " << item.title << L"\n";
        pending.pop_front();
        failures = 0;
    }
    retryAt = GetTickCount64() + 2000;
}
static void ResetTrayIcon(HWND hwnd)
{
    if (iconAdded)
    {
        auto nid = MakeIconData(hwnd);

        BOOL removed =
            Shell_NotifyIconW(NIM_DELETE, &nid);

        (removed ? DebugLog() : BridgeLog()) << L"NIM_DELETE: "
            << (removed ? L"OK" : L"FAILED")
            << L"\n";

        iconAdded = false;
    }

    activeIcon.reset();
    activeAppId.clear();
    activeLaunchArgs.clear();
    activeActivationType.clear();
    activeTitle.clear();

    // Rövid várakozás a következő értesítés előtt.
    retryAt = GetTickCount64() + 500;
}
static void PollNotifications()
{
    if (polling) return;
    polling = true;
    try {
        auto current = listener.GetNotificationsAsync(NotificationKinds::Toast).get();
        std::unordered_set<uint32_t> currentIds;

        for (auto const& n : current) {
            auto id = n.Id();
            currentIds.insert(id);
            if (knownIds.count(id)) continue;

            std::wstring xml = ReadNotificationXml(id);

            // Teljes eredeti XML naplózása
            DebugLog() << L"\n----- RAW TOAST XML (ID: "
                << id << L") -----\n"
                << xml
                << L"\n-------------------------\n";

            std::wstring launchArgs;
            std::wstring activationType;

            if (ParseToastXml(xml, launchArgs, activationType))
            {
                DebugLog() << L"Activation type: "
                    << activationType << L"\n";

                DebugLog() << L"Launch arguments: "
                    << launchArgs << L"\n";
            }
            else
            {
                DebugLog() << L"Toast activation data unavailable: "
                    << id << L"\n";
            }
            try {
                auto appInfo = n.AppInfo();
                auto display = appInfo.DisplayInfo();
                std::wstring appId;
                try { appId = appInfo.AppUserModelId().c_str(); }
                catch (hresult_error const&) {}
                DebugLog() << L"App ID: " << appId << L"\n";

const bool isAutoPlay =
    (appId == L"Windows.SystemToast.AutoPlay");

if (isAutoPlay)
{
    if (!aeroSettings.enableAutoPlay)
        continue;
}
else
{
    if (!aeroSettings.enableNotifications)
        continue;
}

std::wstring app = display.DisplayName().c_str();
                std::wstring title, body;
                auto binding = n.Notification().Visual().GetBinding(KnownNotificationBindings::ToastGeneric());
                if (binding) {
                    bool first = true;
                    for (auto const& element : binding.GetTextElements()) {
                        if (first) { title = element.Text().c_str(); first = false; }
                        else { if (!body.empty()) body += L"\n"; body += element.Text().c_str(); }
                    }
                }
                if (title.empty()) title = app;
                if (body.empty()) body = title;
                if (title != app && !app.empty()) title = app + L": " + title;
                if (title.empty()) title = L"New notification";
                if (body.empty()) body = L"New notification";
                DebugLog() << L"\nNEW NOTIFICATION: " << id << L"\n" << title << L"\n" << body << L"\n";
                OwnedIcon icon;
                try {
                    icon = ReadAppIcon(display);
                }
                catch (hresult_error const& ex) {
                    DebugLog() << L"App icon error: " << ex.message().c_str() << L"\n";
                }
                bool useAppTrayIcon = false;
                try {
                    useAppTrayIcon = appId.find(L'!') != std::wstring::npos &&
                                     !appInfo.PackageFamilyName().empty();
                }
                catch (hresult_error const&) {}

                // Do not change packaged-app icon resolution.
                const bool allowResource = appId.find(L'!') == std::wstring::npos;
                if (!icon)
                    icon = ReadRegisteredAppIcon(appId, allowResource);
                if (!icon)
                    icon = ReadAppsFolderIcon(appId);
                if (!icon && allowResource)
                    icon = ReadRegisteredAppIcon(appId, true, true);

                DebugLog() << L"[AppIcon] Tray icon: "
                           << (useAppTrayIcon && icon ? L"application" : L"information")
                           << L"\n";
                DebugLog() << L"App icon: " << (icon ? L"OK" : L"fallback") << L"\n";
                pending.push_back({
    std::move(title),
    std::move(body),
    std::move(icon),
    std::move(appId),
    std::move(launchArgs),
    std::move(activationType),
    useAppTrayIcon
                    });
            }
            catch (hresult_error const& ex) {
                BridgeLog() << L"Notification read error: " << ex.message().c_str() << L"\n";
                currentIds.erase(id); // retry unread notification next poll
            }
        }
        knownIds.swap(currentIds);
    }
    catch (hresult_error const& ex) {
        BridgeLog() << L"Poll error: 0x" << std::hex << static_cast<unsigned>(ex.code().value)
            << std::dec << L" " << ex.message().c_str() << L"\n";
    }
    polling = false;
}
static void HandleAutoPlayDeviceChange(
    WPARAM wParam,
    LPARAM lParam)
{
    if (wParam != DBT_DEVICEARRIVAL &&
        wParam != DBT_DEVICEREMOVECOMPLETE)
    {
        return;
    }

    if (!lParam)
        return;

    const DEV_BROADCAST_HDR* header =
        reinterpret_cast<const DEV_BROADCAST_HDR*>(
            lParam);

    if (header->dbch_devicetype != DBT_DEVTYP_VOLUME ||
        header->dbch_size < sizeof(DEV_BROADCAST_VOLUME))
    {
        return;
    }

    const DEV_BROADCAST_VOLUME* volume =
        reinterpret_cast<const DEV_BROADCAST_VOLUME*>(
            lParam);

    if (volume->dbcv_flags & DBTF_NET)
        return;

    bool arrival = wParam == DBT_DEVICEARRIVAL;

    for (int i = 0; i < 26; ++i)
    {
        if (!(volume->dbcv_unitmask & (1UL << i)))
            continue;

        std::wstring drivePath = L"A:\\";
        drivePath[0] = static_cast<wchar_t>(L'A' + i);

        DebugLog()
            << L"\n===== AUTOPLAY DEVICE EVENT ====="
            << L"\nEvent: "
            << (arrival ? L"Arrival" : L"Removal")
            << L"\nDrive: " << drivePath
            << L"\nMedia change: "
            << ((volume->dbcv_flags & DBTF_MEDIA)
                ? L"Yes" : L"No");

        if (arrival)
        {
            DebugLog()
                << L"\nDrive type: "
                << GetDriveTypeW(drivePath.c_str());
        }

        DebugLog()
            << L"\n=================================\n";
    }
}
static void RequestBridgeStop()
{
    stopRequested.store(true);
}
bool IsBridgeStopRequested() noexcept
{
    return stopRequested.load();
}
static LRESULT WindowProcImpl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (taskbarCreated && msg == taskbarCreated)
{
    iconAdded = false;
    busy = false;

    ResetTrayIcon(hwnd);

    return 0;
}
    switch (msg) {
    
    case WM_TIMER:

  if (stopRequested.load())
{
    if (autoPlayDialogOpen)
    {
        CloseAutoPlayDialog();
    }
    else
    {
        DestroyWindow(hwnd);
    }

    return 0;
}

    if (autoPlayDialogOpen)
        return 0;
        if (wp == PollTimer) {
            PollNotifications();
        }
        else if (wp == QueueTimer) {
            if (consoleMode && _kbhit()) {
                int key = _getch();
               if (key == 'q' || key == 'Q')
                    {
                    RequestBridgeStop();
                        return 0;
                    }
                // B sends an optional local test balloon without a new toast.
                if ((key == 'b' || key == 'B') &&
    aeroSettings.enableNotifications)
{
    pending.push_back({
        L"Gabee & Cila",
        L"Aero Notification Bridge - test balloon"
    });
}
            }
            if (busy && GetTickCount64() - sentAt >= 30000) { busy = false; ResetTrayIcon(hwnd); }
           
            SendNext(hwnd);
        }
        return 0;
    case TrayMessage:
        switch (LOWORD(lp)) {
        case NIN_BALLOONSHOW: DebugLog() << L"NIN_BALLOONSHOW\n"; break;
        case NIN_BALLOONUSERCLICK:
            if (busy)
            {
                auto appId = activeAppId;
                auto launchArgs = activeLaunchArgs;
                auto activationType = activeActivationType;
                auto title = activeTitle;

                busy = false;

                ResetTrayIcon(hwnd);

                DebugLog() << L"Balloon clicked\n";

                bool handled = false;

                // AutoPlay speciális kezelése
                if (appId == L"Windows.SystemToast.AutoPlay")
                {
                    std::wstring drivePath =
                        ExtractAutoPlayDrive(title);

                    DebugLog() << L"AutoPlay drive: "
                        << drivePath << L"\n";

                    if (!drivePath.empty())
                    {
                        struct DialogStateGuard
                        {
                            DialogStateGuard() { autoPlayDialogOpen = true; }
                            ~DialogStateGuard() { autoPlayDialogOpen = false; }
                        } dialogState;
                        handled = ShowAutoPlayDialog(drivePath);
                    }
                }

                // Eredeti értesítés aktiválása
                if (!handled)
                {
                    if (ActivateOriginalToast(
                        appId,
                        launchArgs,
                        activationType))
                    {
                        DebugLog()
                            << L"Original toast activation succeeded.\n";
                    }
                    else
                    {
                        DebugLog()
                            << L"Using fallback application activation.\n";

                        OpenNotificationApp(appId);
                    }
                }
            }
            break;
        case NIN_BALLOONHIDE:
        case NIN_BALLOONTIMEOUT:
    if (busy)
    {
        DebugLog() << L"Balloon finished\n";

        busy = false;
        ResetTrayIcon(hwnd);
    }
    break;
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, PollTimer);
        KillTimer(hwnd, QueueTimer);
        if (iconAdded) {
            auto nid = MakeIconData(hwnd);
            Shell_NotifyIconW(NIM_DELETE, &nid);
            iconAdded = false;
        }
        activeIcon.reset();
        activeAppId.clear();
        pending.clear();
        PostQuitMessage(0);
        return 0;

   case WM_DEVICECHANGE:
{
    if (aeroSettings.enableAutoPlay)
        HandleAutoPlayDeviceChange(wp, lp);

    return TRUE;
}
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    try
    {
        return WindowProcImpl(hwnd, msg, wp, lp);
    }
    catch (...)
    {
        OutputDebugStringW(L"[AeroBridge] C++ exception in window callback.\n");
        RequestBridgeStop();
        if (msg == WM_DESTROY)
            PostQuitMessage(1);
        return 0;
    }
}

static bool ReadAeroSetting(
    const wchar_t* name,
    bool defaultValue)
{
    DWORD value = 0;
    DWORD size = sizeof(value);

    LSTATUS result = RegGetValueW(
        HKEY_CURRENT_USER,
        AeroRegistryPath,
        name,
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size);

    if (result != ERROR_SUCCESS)
        return defaultValue;

    return value != 0;
}

static void LoadAeroSettings()
{
    aeroSettings.enableNotifications =
        ReadAeroSetting(
            L"AeroEnableNotificationBridge", true);

    aeroSettings.enableAutoPlay =
        ReadAeroSetting(
            L"AeroEnableAutoPlay", true);

    aeroSettings.enableDebugLog =
        ReadAeroSetting(
            L"AeroEnableDebugLog", false);

    BridgeLog() << L"\n===== AERO SETTINGS =====\n";

    BridgeLog() << L"Notification Bridge: "
        << (aeroSettings.enableNotifications
            ? L"Enabled" : L"Disabled") << L"\n";

    BridgeLog() << L"AutoPlay: "
        << (aeroSettings.enableAutoPlay
            ? L"Enabled" : L"Disabled") << L"\n";

    BridgeLog() << L"Debug log: "
        << (aeroSettings.enableDebugLog
            ? L"Enabled" : L"Disabled") << L"\n";

    BridgeLog() << L"=========================\n\n";
}
static int RunBridge(bool enableConsole)
{
    consoleMode = enableConsole;
knownIds.clear();
pending.clear();

busy = false;
polling = false;
iconAdded = false;
autoPlayDialogOpen = false;

failures = 0;
retryAt = 0;
sentAt = 0;

activeIcon.reset();
activeAppId.clear();
activeTitle.clear();
activeLaunchArgs.clear();
activeActivationType.clear();

    try {
        init_apartment(apartment_type::multi_threaded);
    }
    catch (hresult_error const& ex) {
        BridgeLog() << L"WinRT init error: " << ex.message().c_str() << L"\n";
        return 1;
    }
    int exitCode = 0;
HWND hwnd = nullptr;
HINSTANCE instance = GetAeroModuleHandle();
bool classRegistered = false;
    try {
        LoadAeroSettings();
        listener = UserNotificationListener::Current();
        if (listener.GetAccessStatus() != UserNotificationListenerAccessStatus::Allowed)
            throw hresult_error(E_ACCESSDENIED);
        auto existing = listener.GetNotificationsAsync(NotificationKinds::Toast).get();
        for (auto const& n : existing) knownIds.insert(n.Id());
        BridgeLog() << L"Access: Allowed\nExisting notifications skipped: " << knownIds.size() << L"\n";
        if (!instance)
        throw_last_error();
        WNDCLASSW wc{};
        wc.lpfnWndProc = WindowProc;
        wc.hInstance = instance;
        wc.lpszClassName = L"AeroNotificationBridgeMonitor";
        if (!RegisterClassW(&wc)) throw_last_error();
        classRegistered = true;
        taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED,
            0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
        if (!hwnd) throw_last_error();
       
        if (!SetTimer(hwnd, PollTimer, 2000, nullptr) || !SetTimer(hwnd, QueueTimer, 500, nullptr))
            throw_last_error();
        BridgeLog() << L"Monitoring notifications...\n";

        if (consoleMode)
            BridgeLog() << L"Q = quit, B = test balloon (no app)\n";
        MSG msg{};
        BOOL result;
        while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (result == -1) exitCode = 1;
    }
    catch (hresult_error const& ex) {
        BridgeLog() << L"HRESULT: 0x" << std::hex << static_cast<unsigned>(ex.code().value)
            << std::dec << L"\n" << ex.message().c_str() << L"\n";
        exitCode = 1;
    }
    catch (...)
    {
        OutputDebugStringW(L"[AeroBridge] C++ exception in monitor.\n");
        exitCode = 1;
    }
    if (hwnd && IsWindow(hwnd)) DestroyWindow(hwnd);
    listener = nullptr;
    if (classRegistered)
{
    BOOL removed = UnregisterClassW(
        L"AeroNotificationBridgeMonitor",
        instance);

    if (!removed)
    {
        bridgeCanUnload.store(false);

        BridgeLog()
            << L"UnregisterClass failed: "
            << GetLastError() << L"\n";

        exitCode = 1;
    }
}
    uninit_apartment();
    BridgeLog() << L"Monitoring stopped.\n";
    BridgeLog().flush();
  
    return exitCode;
}
static unsigned __stdcall BridgeModuleWorker(void*)
{
    try
    {
        return static_cast<unsigned>(RunBridge(false));
    }
    catch (...)
    {
        OutputDebugStringW(L"[AeroBridge] Unhandled C++ exception in worker.\n");
        return ERROR_GEN_FAILURE;
    }
}
extern "C"
DWORD WINAPI StartAeroBridge()
{
    std::lock_guard<std::mutex> lock(
        bridgeThreadMutex);

    if (bridgeThread)
        return ERROR_ALREADY_EXISTS;

    stopRequested.store(false);

    uintptr_t handle = _beginthreadex(
        nullptr,
        0,
        BridgeModuleWorker,
        nullptr,
        0,
        nullptr);

    if (!handle)
        return ERROR_GEN_FAILURE;

    bridgeThread = reinterpret_cast<HANDLE>(handle);

    return ERROR_SUCCESS;
}
extern "C"
DWORD WINAPI StopAeroBridge(DWORD timeoutMs)
{
    std::lock_guard<std::mutex> lock(
        bridgeThreadMutex);

    if (!bridgeThread)
        return ERROR_SUCCESS;

    if (GetThreadId(bridgeThread) ==
        GetCurrentThreadId())
    {
        return ERROR_BUSY;
    }

    RequestBridgeStop();

    DWORD result = WaitForSingleObject(
        bridgeThread,
        timeoutMs);

    if (result == WAIT_TIMEOUT)
        return ERROR_TIMEOUT;

    if (result == WAIT_FAILED)
        return GetLastError();

    if (result != WAIT_OBJECT_0)
        return ERROR_GEN_FAILURE;
if (!bridgeCanUnload.load())
    return ERROR_BUSY;
    CloseHandle(bridgeThread);
    bridgeThread = nullptr;

    return ERROR_SUCCESS;
}
#ifndef AERO_BRIDGE_DLL
static void BridgeWorker(int& exitCode)
{
    exitCode = RunBridge(true);
}
static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT ||
        ctrlType == CTRL_BREAK_EVENT)
    {
        RequestBridgeStop();
        return TRUE;
    }

    return FALSE;
}
int main()
{
    _setmode(_fileno(stdout), _O_U16TEXT);
    _setmode(_fileno(stdin), _O_U16TEXT);

    SetConsoleTitleW(
        L"Aero Notification Bridge 0.9.0j");

    std::wcout
        << L"SQLite version: "
        << winrt::to_hstring(sqlite3_libversion()).c_str()
        << L"\n";

    std::wcout
        << L"Aero Notification Bridge 0.9.0j\n"
        << L"Automatic notification forwarding "
        << L"with original toast activation\n\n";

   int exitCode = 0;

stopRequested.store(false);

SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

std::thread worker(BridgeWorker, std::ref(exitCode));

worker.join();

SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE);

    if (exitCode)
    {
        std::wcout << L"Press ENTER to exit...\n";
        std::wcin.get();
    }

    return exitCode;
}
#endif