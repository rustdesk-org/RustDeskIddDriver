// Exercise the controller's real event and reference counting without creating a PnP device.
#define UNICODE
#define _UNICODE
#include "../RustDeskIddApp/IddController.h"
#include <assert.h>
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

void CheckControllerCreation(void)
{
    CheckCreation(Completed);
    CheckCreation(CallbackFailed);
    CheckCreation(CreateFailed);
    CheckCreation(LifetimeFailed);
    CheckCreation(DuringClose);
    CheckCreation(InFlight);
    CheckCreation(Cancelled);
}
