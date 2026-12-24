#include "./IddController.h"
#include <stdio.h>
#include <stdlib.h>
#include <initguid.h>
#include <devpkey.h>
#include <devquery.h>
#include <newdev.h>

#pragma comment(lib, "onecore.lib")

// Only the controller's default software device advertises this compatible ID.
static const WCHAR controllerCompatibleIds[] = L"RustDeskIddApp\\DefaultAdapter\0";

typedef struct {
    HANDLE ready;
    LONG references;
    HRESULT result;
    WCHAR instanceId[MAX_DEVICE_ID_LEN];
} DeviceCreation;

const GUID GUID_DEVINTERFACE_IDD_DRIVER_DEVICE = \
{ 0x781EF630, 0x72B2, 0x11d2, { 0xB8, 0x52,  0x00,  0xC0,  0x4E,  0xAF,  0x52,  0x72 } };
//{781EF630-72B2-11d2-B852-00C04EAF5272}

static char g_lastMsg[1024];
static const char g_msgHeader[] = "RustDeskIdd: ";

static LPSTR formatErrorString(DWORD error);

static void SetLastMsg(const char* format, ...)
{
    memset(g_lastMsg, 0, sizeof(g_lastMsg));
    memcpy_s(g_lastMsg, sizeof(g_lastMsg), g_msgHeader, strlen(g_msgHeader));

    va_list args;
    va_start(args, format);
    vsnprintf_s(
        g_lastMsg + strlen(g_msgHeader),
        sizeof(g_lastMsg) - strlen(g_msgHeader),
        _TRUNCATE,
        format,
        args);
    va_end(args);
}

const char* GetLastMsg(void)
{
    return g_lastMsg;
}

BOOL InstallUpdate(LPCTSTR fullInfPath, PBOOL rebootRequired)
{
    SetLastMsg("Success");

    // UpdateDriverForPlugAndPlayDevices may return FALSE while driver was successfully installed...
    if (FALSE == UpdateDriverForPlugAndPlayDevices(
        NULL,
        _T("RustDeskIddDriver"),    // match hardware id in the inf file
        fullInfPath,
        INSTALLFLAG_FORCE
            // | INSTALLFLAG_NONINTERACTIVE  // INSTALLFLAG_NONINTERACTIVE may cause error 0xe0000247
        ,
        rebootRequired
    ))
    {
        DWORD error = GetLastError();
        if (error != 0)
        {
            LPSTR errorString = formatErrorString(error);
            switch (error)
            {
            case 0x109:
                SetLastMsg("Failed InstallUpdate UpdateDriverForPlugAndPlayDevicesW, error: 0x%x, %s  Please try: Install the cert.\n", error, errorString == NULL ? "(NULL)\n" : errorString);
                break;
            case 0xe0000247:
                SetLastMsg("Failed InstallUpdate UpdateDriverForPlugAndPlayDevicesW, error: 0x%x, %s  Please try: \n1. Check the device manager and event viewer.\n2. Uninstall the driver, install the cert, then try again.\n", error, errorString == NULL ? "(NULL)\n" : errorString);
                break;
            default:
                SetLastMsg("Failed InstallUpdate UpdateDriverForPlugAndPlayDevicesW, error: 0x%x, %s  Please try: Check the device manager and event viewer.\n", error, errorString == NULL ? "(NULL)\n" : errorString);
                break;
            }
            if (errorString != NULL)
            {
                LocalFree(errorString);
            }
            return FALSE;
        }
    }

    return TRUE;
}

BOOL Uninstall(LPCTSTR fullInfPath, PBOOL rebootRequired)
{
    SetLastMsg("Success");

    if (FALSE == DiUninstallDriver(
        NULL,
        fullInfPath,
        0,
        rebootRequired
    ))
    {
        DWORD error = GetLastError();
        if (error != 0)
        {
            LPSTR errorString = formatErrorString(error);
            SetLastMsg("Failed Uninstall DiUninstallDriverW, error: 0x%x, %s", error, errorString == NULL ? "(NULL)\n" : errorString);
            if (errorString != NULL)
            {
                LocalFree(errorString);
            }
            return FALSE;
        }
    }

    return TRUE;
}

static BOOL FindSoftwareDevice(BOOL* present)
{
    DEVPROP_BOOLEAN yes = DEVPROP_TRUE;
    const DEVPROP_FILTER_EXPRESSION filter[] = {
        {DEVPROP_OPERATOR_AND_OPEN},
        {DEVPROP_OPERATOR_EQUALS, {{DEVPKEY_Device_IsPresent}, DEVPROP_TYPE_BOOLEAN, sizeof(yes), &yes}},
        {DEVPROP_OPERATOR_LIST_CONTAINS_IGNORE_CASE, {{DEVPKEY_Device_CompatibleIds}, DEVPROP_TYPE_STRING,
            sizeof(controllerCompatibleIds) - sizeof(WCHAR), (PVOID)controllerCompatibleIds}},
        {DEVPROP_OPERATOR_AND_CLOSE}
    };
    ULONG count = 0;
    const DEV_OBJECT* devices = NULL;
    HRESULT hr = DevGetObjects(DevObjectTypeDevice, DevQueryFlagNone, 0, NULL, ARRAYSIZE(filter), filter, &count, &devices);
    if (FAILED(hr)) {
        SetLastMsg("Find controller software device failed (HRESULT 0x%08lx)", hr);
        return FALSE;
    }
    DevFreeObjects(count, devices);
    *present = count != 0;
    return TRUE;
}

static void ReleaseCreation(DeviceCreation* creation)
{
    if (InterlockedDecrement(&creation->references) == 0) {
        CloseHandle(creation->ready);
        free(creation);
    }
}

static VOID WINAPI CreationCallback(HSWDEVICE handle, HRESULT result, PVOID context, PCWSTR id)
{
    UNREFERENCED_PARAMETER(handle);
    DeviceCreation* creation = (DeviceCreation*)context;
    // Only a callback that actually starts needs a reference past the caller's wait.
    InterlockedIncrement(&creation->references);
    if (SUCCEEDED(result)) {
        if (!id || !*id || wcsnlen_s(id, MAX_DEVICE_ID_LEN) >= MAX_DEVICE_ID_LEN)
            result = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        else wcscpy_s(creation->instanceId, MAX_DEVICE_ID_LEN, id);
    }
    creation->result = result;
    SetEvent(creation->ready);
    ReleaseCreation(creation);
}

static HRESULT CreateSoftwareDevice(SoftwareDevice* device, DeviceCreation* creation)
{
    static const WCHAR name[] = L"RustDeskIddDriver";
    static const WCHAR hardwareIds[] = L"RustDeskIddDriver\0";
    SW_DEVICE_CREATE_INFO info = {sizeof(info)};
    info.pszInstanceId = name;
    info.pszzHardwareIds = hardwareIds;
    info.pszzCompatibleIds = controllerCompatibleIds;
    info.pszDeviceDescription = L"RustDesk Idd Driver";
    info.CapabilityFlags = SWDeviceCapabilitiesRemovable | SWDeviceCapabilitiesSilentInstall | SWDeviceCapabilitiesDriverRequired;

    HRESULT hr = SwDeviceCreate(name, L"HTREE\\ROOT\\0", &info, 0, NULL, CreationCallback, creation, &device->handle);
    if (FAILED(hr)) return hr;
    static const DWORD creationTimeoutMs = 10000;
    DWORD wait = WaitForSingleObject(creation->ready, creationTimeoutMs);
    if (wait != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
    if (SUCCEEDED(creation->result)) wcscpy_s(device->instanceId, MAX_DEVICE_ID_LEN, creation->instanceId);
    return creation->result;
}

BOOL DeviceCreateWithLifetime(const SW_DEVICE_LIFETIME* lifetime, SoftwareDevice* device)
{
    if (device->handle) {
        SetLastMsg("Software device is already open");
        return FALSE;
    }
    device->instanceId[0] = L'\0';
    DeviceCreation* creation = (DeviceCreation*)calloc(1, sizeof(*creation));
    if (!creation) {
        SetLastMsg("Allocate software device creation context failed");
        return FALSE;
    }
    creation->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!creation->ready) {
        SetLastMsg("Create software device notification event failed (Win32 %lu)", GetLastError());
        free(creation);
        return FALSE;
    }
    creation->references = 1;
    SoftwareDevice opened = {0};
    HRESULT hr = CreateSoftwareDevice(&opened, creation);
    if (SUCCEEDED(hr) && lifetime) hr = SwDeviceSetLifetime(opened.handle, *lifetime);
    if (SUCCEEDED(hr)) {
        *device = opened;
    } else {
        SetLastMsg("Open software device or set its lifetime failed (HRESULT 0x%08lx)", hr);
        // Keep the context alive until SwDeviceClose prevents any new callback.
        if (opened.handle) SwDeviceClose(opened.handle);
    }
    ReleaseCreation(creation);
    return SUCCEEDED(hr);
}

BOOL DeviceClose(SoftwareDevice* device)
{
    const SW_DEVICE_LIFETIME handleLifetime = SWDeviceLifetimeHandle;
    if (!device->handle) {
        device->instanceId[0] = L'\0';
        BOOL present;
        if (!FindSoftwareDevice(&present)) return FALSE;
        if (!present) return TRUE;
        if (!DeviceCreateWithLifetime(&handleLifetime, device)) return FALSE;
    } else {
        HRESULT hr = SwDeviceSetLifetime(device->handle, handleLifetime);
        if (FAILED(hr)) {
            SetLastMsg("Set software device lifetime for removal failed (HRESULT 0x%08lx)", hr);
            return FALSE;
        }
    }
    SwDeviceClose(device->handle);
    device->handle = NULL;
    return TRUE;
}

DWORD OpenDisplayInterface(HDEVINFO devices, SP_DEVICE_INTERFACE_DATA* entry, HANDLE* handle)
{
    DWORD size = 0;
    if (!SetupDiGetDeviceInterfaceDetail(devices, entry, NULL, 0, &size, NULL)) {
        const DWORD error = GetLastError();
        if (error != ERROR_INSUFFICIENT_BUFFER) return error;
    }
    PSP_DEVICE_INTERFACE_DETAIL_DATA detail = malloc(size);
    if (!detail) return ERROR_OUTOFMEMORY;
    detail->cbSize = sizeof(*detail);
    DWORD error = ERROR_SUCCESS;
    if (SetupDiGetDeviceInterfaceDetail(devices, entry, detail, size, NULL, NULL)) {
        *handle = CreateFile(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, 0, NULL);
        if (*handle == INVALID_HANDLE_VALUE) error = GetLastError();
    } else {
        error = GetLastError();
    }
    free(detail);
    return error;
}



// Use en-us for simple, or we may need to handle wide string.
static LPSTR formatErrorString(DWORD error)
{
    LPSTR errorString = NULL;
    FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL,
        error,
        MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US),
        (LPSTR)&errorString,
        0,
        NULL
    );
    return errorString;
}
