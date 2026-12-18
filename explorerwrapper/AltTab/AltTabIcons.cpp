#include "AltTabIcons.h"
#include "AltTabDebugLog.h"

#include <shobjidl.h>
#include <shlobj.h>
#include <propkey.h>
#include <propvarutil.h>
#include <commctrl.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "uuid.lib")

HICON AltTabIcons_GetUWPIcon(HWND hWnd)
{
    if (!IsWindow(hWnd))
        return NULL;

    HICON result = NULL;

    IPropertyStore* propertyStore = nullptr;

    HRESULT hr = SHGetPropertyStoreForWindow(
        hWnd,
        IID_PPV_ARGS(&propertyStore));

    if (FAILED(hr) || !propertyStore)
        return NULL;

    PROPVARIANT prop;
    PropVariantInit(&prop);

    hr = propertyStore->GetValue(
        PKEY_AppUserModel_ID,
        &prop);

    propertyStore->Release();

    if (FAILED(hr))
    {
        PropVariantClear(&prop);
        return NULL;
    }

    PWSTR appId = nullptr;

    hr = PropVariantToStringAlloc(
        prop,
        &appId);

    PropVariantClear(&prop);

    if (FAILED(hr) || !appId)
        return NULL;

    IShellItemImageFactory* imageFactory = nullptr;

    hr = SHCreateItemInKnownFolder(
        FOLDERID_AppsFolder,
        KF_FLAG_DONT_VERIFY,
        appId,
        IID_PPV_ARGS(&imageFactory));

    CoTaskMemFree(appId);

    if (FAILED(hr) || !imageFactory)
        return NULL;

    SIZE size = {};

    size.cx = GetSystemMetrics(SM_CXICON);
    size.cy = GetSystemMetrics(SM_CYICON);

    HBITMAP hBitmap = NULL;

    hr = imageFactory->GetImage(
        size,
        SIIGBF_RESIZETOFIT |
        SIIGBF_ICONBACKGROUND |
        SIIGBF_ICONONLY,
        &hBitmap);

    imageFactory->Release();

    if (SUCCEEDED(hr) && hBitmap)
    {
        HIMAGELIST hImageList = ImageList_Create(
            size.cx,
            size.cy,
            ILC_COLOR32,
            1,
            0);

        if (hImageList)
        {
            int index = ImageList_Add(
                hImageList,
                hBitmap,
                NULL);

            if (index != -1)
            {
                result = ImageList_GetIcon(
                    hImageList,
                    index,
                    ILD_NORMAL);
            }

            ImageList_Destroy(hImageList);
        }

        DeleteObject(hBitmap);
    }

    if (result)
    {
        AltTabDebugLog(
            L"[AltTabIcons] UWP icon retrieved.\n");
    }

    return result;
}