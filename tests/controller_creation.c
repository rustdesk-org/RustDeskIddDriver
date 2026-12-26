// Exercise the controller's real event and reference counting without creating a PnP device.
#define UNICODE
#define _UNICODE
#include "../RustDeskIddApp/IddController.h"
#include <assert.h>
#include <conio.h>
#include <stdlib.h>

enum Completion { Cancelled, DuringClose, InFlight, Completed, CallbackFailed, CreateFailed, LifetimeFailed };
static const DWORD ThreadTimeoutMs = 5000;
static struct {
    enum Completion completion;
    SW_DEVICE_CREATE_CALLBACK callback;
    void* context;
    HANDLE entered, resume, worker;
    unsigned deviceCloses, eventCloses, frees;
} creationTest;

// Pause inside the callback before it publishes the result to the waiting caller.
static BOOL SignalCompletion(HANDLE event)
{
    if (creationTest.completion == InFlight) {
        assert(SetEvent(creationTest.entered));
        assert(WaitForSingleObject(creationTest.resume, ThreadTimeoutMs) == WAIT_OBJECT_0);
    }
    const BOOL signalled = SetEvent(event);
    assert(signalled);
    return signalled;
}

static DWORD WINAPI RunCallback(void* handle)
{
    creationTest.callback((HSWDEVICE)handle, S_OK, creationTest.context, L"test-monitor");
    return 0;
}

static HRESULT StartCreation(SW_DEVICE_CREATE_CALLBACK callback, void* context, PHSWDEVICE handle)
{
    creationTest.context = context;
    if (creationTest.completion == CreateFailed) return E_FAIL;
    *handle = (HSWDEVICE)&creationTest;
    creationTest.callback = callback;
    if (creationTest.completion == Completed || creationTest.completion == LifetimeFailed) RunCallback(*handle);
    if (creationTest.completion == CallbackFailed) callback(*handle, E_FAIL, context, NULL);
    if (creationTest.completion == InFlight) {
        creationTest.entered = CreateEventW(NULL, FALSE, FALSE, NULL);
        creationTest.resume = CreateEventW(NULL, FALSE, FALSE, NULL);
        assert(creationTest.entered && creationTest.resume);
        creationTest.worker = CreateThread(NULL, 0, RunCallback, *handle, 0, NULL);
        assert(creationTest.worker);
        assert(WaitForSingleObject(creationTest.entered, ThreadTimeoutMs) == WAIT_OBJECT_0);
    }
    return S_OK;
}

static HRESULT SetLifetime(HSWDEVICE handle, SW_DEVICE_LIFETIME lifetime)
{
    assert(handle == (HSWDEVICE)&creationTest && lifetime == SWDeviceLifetimeHandle);
    assert(creationTest.completion == Completed || creationTest.completion == LifetimeFailed);
    return creationTest.completion == LifetimeFailed ? E_FAIL : S_OK;
}

static void CloseDevice(HSWDEVICE handle)
{
    assert(handle == (HSWDEVICE)&creationTest);
    ++creationTest.deviceCloses;
    if (creationTest.completion == DuringClose) {
        assert(!creationTest.frees);
        RunCallback(handle);
    }
}

static BOOL CloseEvent(HANDLE event)
{
    const BOOL closed = CloseHandle(event);
    assert(closed);
    ++creationTest.eventCloses;
    return closed;
}

static void FreeCreation(void* context)
{
    assert(context == creationTest.context && !creationTest.frees);
    ++creationTest.frees;
    free(context);
}

// A zero-duration wait distinguishes a completed callback from a pending one deterministically.
#define SwDeviceCreate(name, parent, info, count, properties, callback, context, handle) StartCreation(callback, context, handle)
#define SwDeviceClose CloseDevice
#define SwDeviceSetLifetime SetLifetime
#define WaitForSingleObject(event, timeout) WaitForSingleObject(event, 0)
#define SetEvent SignalCompletion
#define CloseHandle CloseEvent
#define free FreeCreation
#include "../RustDeskIddApp/IddController.c"
#undef free
#undef CloseHandle
#undef SetEvent
#undef WaitForSingleObject
#undef SwDeviceSetLifetime
#undef SwDeviceClose
#undef SwDeviceCreate

static void FinishCallback(void)
{
    assert(!creationTest.frees && !creationTest.eventCloses);
    assert(SetEvent(creationTest.resume));
    assert(WaitForSingleObject(creationTest.worker, ThreadTimeoutMs) == WAIT_OBJECT_0);
    assert(CloseHandle(creationTest.worker));
    assert(CloseHandle(creationTest.resume));
    assert(CloseHandle(creationTest.entered));
}

static void CheckCreation(enum Completion completion)
{
    SoftwareDevice device = {0};
    memset(&creationTest, 0, sizeof(creationTest));
    creationTest.completion = completion;
    const SW_DEVICE_LIFETIME lifetime = SWDeviceLifetimeHandle;
    const BOOL success = DeviceCreateWithLifetime(&lifetime, &device);
    assert(success == (completion == Completed));
    if (success) {
        assert(device.handle && wcscmp(device.instanceId, L"test-monitor") == 0);
        assert(!creationTest.deviceCloses);
        CloseDevice(device.handle);
    } else {
        assert(!device.handle && !device.instanceId[0]);
    }
    assert(creationTest.deviceCloses == (completion != CreateFailed));
    if (completion == InFlight) FinishCallback();
    assert(creationTest.eventCloses == 1 && creationTest.frees == 1);
}

static struct MenuTest {
    const char* keys;
    int deviceKey;
    unsigned monitors, warnings;
} menu;

static int NextMenuKey(void)
{
    assert(*menu.keys);
    return *menu.keys++;
}

static BOOL CreateMenuDevice(SW_DEVICE_LIFETIME mode, SoftwareDevice* device)
{
    menu.deviceKey = mode == SWDeviceLifetimeHandle ? 'c' : 'C';
    device->handle = (HSWDEVICE)&menu;
    wcscpy_s(device->instanceId, ARRAYSIZE(device->instanceId), L"adapter-A");
    return TRUE;
}

static BOOL CloseMenuDevice(SoftwareDevice* device)
{
    menu.deviceKey = 'd';
    device->handle = NULL;
    return TRUE;
}

void CheckProfileStartup(AdapterSelection adapter);

static BOOL AddTestMonitor(AdapterSelection adapter, SessionMonitor* added)
{
    if (menu.deviceKey == 'c' || menu.deviceKey == 'C') {
        assert(!adapter.requested && adapter.created && wcscmp(adapter.created, L"adapter-A") == 0);
        CheckProfileStartup(adapter);
    } else {
        assert(!adapter.created);
        if (menu.deviceKey == 'd') assert(!adapter.requested);
        else assert(adapter.requested && wcscmp(adapter.requested, L"adapter-B") == 0);
    }
    *added = (SessionMonitor){0};
    wcscpy_s(added->AdapterId, ARRAYSIZE(added->AdapterId), adapter.created ? adapter.created : L"adapter-B");
    ++menu.monitors;
    return TRUE;
}

static void CheckMenuWarning(const char* message)
{
    assert(strstr(message, "--adapter"));
    ++menu.warnings;
}

// Drive the real menu without invoking installation, PnP or monitor IOCTLs.
#define wmain RunTestMenu
#define _getch NextMenuKey
#define printf(...) ((void)0)
#define puts(...) ((void)0)
#define fputs(message, stream) CheckMenuWarning(message)
#define InstallUpdate(...) (menu.deviceKey = 'i', TRUE)
#define Uninstall(...) (menu.deviceKey = 'u', TRUE)
#define DeviceCreateWithLifetime(mode, device) CreateMenuDevice(*(mode), device)
#define DeviceClose CloseMenuDevice
#define SwDeviceClose(handle) assert((handle) == (HSWDEVICE)&menu)
#define RunDisplayCommand(...) (assert(0), EXIT_FAILURE)
#define PlugInProfile(connector, adapter, added) AddTestMonitor(adapter, added)
#define DisconnectProfile(...) (assert(0), ERROR_INVALID_FUNCTION)
#define UpdateProfileModes(...) assert(0)
#include "../RustDeskIddApp/main.c"
#undef UpdateProfileModes
#undef DisconnectProfile
#undef PlugInProfile
#undef RunDisplayCommand
#undef SwDeviceClose
#undef DeviceClose
#undef DeviceCreateWithLifetime
#undef Uninstall
#undef InstallUpdate
#undef fputs
#undef puts
#undef printf
#undef _getch
#undef wmain

static void CheckMenuSelection(char key)
{
    WCHAR* args[] = {L"RustDeskIddApp.exe", L"--adapter", L"adapter-B"};
    const char selected[] = {'a', key, 'q', '\0'};
    const char unselected[] = {key, 'q', '\0'};
    menu = (struct MenuTest){selected};
    assert(RunTestMenu(ARRAYSIZE(args), args) == EXIT_SUCCESS);
    assert(!menu.deviceKey && menu.monitors == 1 && menu.warnings == 1 && !*menu.keys);

    menu = (struct MenuTest){unselected};
    assert(RunTestMenu(1, args) == EXIT_SUCCESS);
    assert(menu.deviceKey == key && !menu.warnings && !*menu.keys);
}

static void CheckMenuStartup(char create)
{
    WCHAR* args[] = {L"RustDeskIddApp.exe"};
    const char keys[] = {create, 'a', 'd', 'a', 'q', '\0'};
    menu = (struct MenuTest){keys};
    assert(RunTestMenu(ARRAYSIZE(args), args) == EXIT_SUCCESS);
    assert(menu.monitors == 2 && menu.deviceKey == 'd' && !*menu.keys);
}

void CheckControllerCreation(void)
{
    CheckMenuSelection('c');
    CheckMenuSelection('C');
    CheckMenuSelection('d');
    CheckMenuSelection('i');
    CheckMenuSelection('u');
    CheckMenuStartup('c');
    CheckMenuStartup('C');
    CheckCreation(Completed);
    CheckCreation(CallbackFailed);
    CheckCreation(CreateFailed);
    CheckCreation(LifetimeFailed);
    CheckCreation(DuringClose);
    CheckCreation(InFlight);
    CheckCreation(Cancelled);
}
