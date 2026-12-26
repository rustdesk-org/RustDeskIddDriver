#pragma once

#include "../RustDeskIddDriver/Driver.h"
#include <atomic>
#include <cassert>
#include <utility>

namespace display::test {
constexpr UINT CommonLimit = 8192;
constexpr UINT WideLimit = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
constexpr CtlDisplayMode WideMode{10240,4320,60,1};

struct Packet {
    CtlSessionProfile header;
    CtlDisplayMode modes[2] = {{1920,1080,60,1}, {1280,720,50,1}};
    explicit Packet(UINT attachment) : header{{attachment}, {IDD_PROFILE_VERSION, 0, {42}, IDD_PROFILE_ENABLED, 2, 0}} {}
    NTSTATUS Send(Device& dev, ULONG code) const {
        const size_t size = sizeof(CtlDisplayProfile) + header.Profile.ModeCount * sizeof(modes[0]);
        OutputBuffer out{};
        if (code == IOCTL_IDD_APPLY_PROFILE || code == IOCTL_IDD_UPDATE_PROFILE_MODES) return dev.Control(code, {&header.Profile, size}, out);
        return dev.Control(code, {&header, offsetof(CtlSessionProfile, Profile) + size}, out);
    }
    Packet Disabled() const {
        Packet result = *this;
        result.header.Profile.Flags = result.header.Profile.ModeCount = 0;
        return result;
    }
};

inline Packet WideProfile(UINT connector, bool wideOnly) {
    Packet profile(connector + 1);
    profile.header.Profile.ConnectorIndex = connector;
    profile.header.Profile.ContainerId.Data1 += connector;
    profile.modes[0] = WideMode;
    if (wideOnly) profile.header.Profile.ModeCount = 1;
    return profile;
}

// Use the production IOCTL dispatcher and replace only the WDF/IddCx callbacks.
struct Framework {
    AdapterContext adapter{TRUE, STATUS_SUCCESS};
    DeviceContext deviceContext{};
    MonitorContext monitor{}, secondMonitor{};
    DescriptorDirectory directory;
    DriverContext driver{&directory};
    WDF_DRIVER_GLOBALS globals{reinterpret_cast<WDFDRIVER>(&driver)};
    WDFFUNC wdf[WdfFunctionTableNumEntries]{};
    bool rejectArrival = false;
    NTSTATUS preferredFailure = STATUS_SUCCESS;
    void (*onUpdate)(Monitor&) = nullptr;
    UINT busyGpu = 0;
    LUID preferredGpu{};
    UINT automaticProbes = 0, preferenceRequests = 0;
    std::atomic<UINT> modeEnqueues{0};
    NTSTATUS (*onAutoProbe)(Framework&) = nullptr;
    std::shared_ptr<const Modes> arrivalModes;
    Framework();
    ~Framework() {
        assert(!monitor.instance && !secondMonitor.instance);
        WdfDriverGlobals = nullptr;
        WdfFunctions = nullptr;
        IddDriverGlobals = nullptr;
    }
    void DrainModeWork(Device& device, UINT expectedEnqueues, GpuCheck check = CheckRenderGpu) {
        // An update can queue another pass while the current one runs.
        const UINT count = modeEnqueues.exchange(0);
        assert(count == expectedEnqueues);
        if (count) device.RefreshRenderModes(check);
    }
    void ReleaseWithPendingRetry(Device& device) {
        deviceContext.instance = &device;
        deviceContext.modeRetry = reinterpret_cast<WDFTIMER>(this);
        WdfWorkItemEnqueue(deviceContext.modeWork);
        wdf[WdfTimerStopTableIndex] = reinterpret_cast<WDFFUNC>(
            +[](PWDF_DRIVER_GLOBALS, WDFTIMER timer, BOOLEAN wait) -> BOOLEAN {
                auto& fx = Get(IddDriverGlobals);
                assert(wait && timer == fx.deviceContext.modeRetry);
                // An already running retry finishes before the synchronous stop returns.
                WdfWorkItemEnqueue(fx.deviceContext.modeWork);
                return FALSE;
            });
        wdf[WdfWorkItemFlushTableIndex] = reinterpret_cast<WDFFUNC>(
            +[](PWDF_DRIVER_GLOBALS, WDFWORKITEM work) {
                auto& fx = Get(IddDriverGlobals);
                assert(work == fx.deviceContext.modeWork);
                fx.DrainModeWork(*fx.deviceContext.instance, 2);
            });
        assert(NT_SUCCESS(ReleaseHardware(reinterpret_cast<WDFDEVICE>(&deviceContext), nullptr)));
        assert(!modeEnqueues);
    }
    static Framework& Get(PIDD_DRIVER_GLOBALS id) { return *reinterpret_cast<Framework*>(id); }
    static void* FASTCALL Context(PWDF_DRIVER_GLOBALS, WDFOBJECT object, PCWDF_OBJECT_CONTEXT_TYPE_INFO) { return object; }
    static void Delete(PWDF_DRIVER_GLOBALS, WDFOBJECT object) {
        delete std::exchange(reinterpret_cast<MonitorContext*>(object)->instance, nullptr);
    }
    static void EnqueueModeWork(PWDF_DRIVER_GLOBALS globals, WDFWORKITEM work) {
        auto* fx = reinterpret_cast<Framework*>(work);
        assert(fx && globals == &fx->globals);
        ++fx->modeEnqueues;
    }
    static NTSTATUS NTAPI Init(PIDD_DRIVER_GLOBALS id, const IDARG_IN_ADAPTER_INIT*, IDARG_OUT_ADAPTER_INIT* out) {
        out->AdapterObject = reinterpret_cast<IDDCX_ADAPTER>(&Get(id).adapter);
        return STATUS_SUCCESS;
    }
    static NTSTATUS NTAPI Create(PIDD_DRIVER_GLOBALS id, IDDCX_ADAPTER, const IDARG_IN_MONITORCREATE* in, IDARG_OUT_MONITORCREATE* out) {
        auto& fx = Get(id);
        MonitorContext* const monitors[] = {&fx.monitor, &fx.secondMonitor};
        const UINT index = in->pMonitorInfo->ConnectorIndex;
        assert(index < ARRAYSIZE(monitors) && !monitors[index]->instance);
        out->MonitorObject = reinterpret_cast<IDDCX_MONITOR>(monitors[index]);
        return STATUS_SUCCESS;
    }
    static NTSTATUS NTAPI Arrive(PIDD_DRIVER_GLOBALS id, IDDCX_MONITOR monitor, IDARG_OUT_MONITORARRIVAL* out) {
        auto& fx = Get(id);
        if (std::exchange(fx.rejectArrival, false)) return STATUS_UNSUCCESSFUL;
        fx.arrivalModes = GetMonitor(monitor).Targets();
        assert(!fx.arrivalModes->empty());
        *out = {};
        return STATUS_SUCCESS;
    }
    static NTSTATUS NTAPI Depart(PIDD_DRIVER_GLOBALS, IDDCX_MONITOR monitor) {
        Delete(nullptr, reinterpret_cast<WDFOBJECT>(monitor));
        return STATUS_SUCCESS;
    }
    template<class T> static NTSTATUS NTAPI Updated(PIDD_DRIVER_GLOBALS id, IDDCX_MONITOR monitor, const T*) {
        if (auto action = std::exchange(Get(id).onUpdate, nullptr)) action(GetMonitor(monitor));
        return STATUS_SUCCESS;
    }
};

inline Framework::Framework() {
    WdfDriverGlobals = &globals;
    WdfFunctions = wdf;
    IddDriverGlobals = reinterpret_cast<PIDD_DRIVER_GLOBALS>(this);
    wdf[WdfObjectGetTypedContextWorkerTableIndex] = reinterpret_cast<WDFFUNC>(Context);
    wdf[WdfObjectDeleteTableIndex] = reinterpret_cast<WDFFUNC>(Delete);
    deviceContext.modeWork = reinterpret_cast<WDFWORKITEM>(this);
    wdf[WdfWorkItemEnqueueTableIndex] = reinterpret_cast<WDFFUNC>(EnqueueModeWork);
    IddFunctions[IddCxAdapterInitAsyncTableIndex] = reinterpret_cast<PFN_IDD_CX>(Init);
    IddFunctions[IddCxAdapterSetRenderAdapterTableIndex] = reinterpret_cast<PFN_IDD_CX>(
        +[](PIDD_DRIVER_GLOBALS id, IDDCX_ADAPTER, const IDARG_IN_ADAPTERSETRENDERADAPTER* in) {
            auto& fx = Get(id);
            ++fx.preferenceRequests;
            fx.preferredGpu = in->PreferredRenderAdapter;
        });
    IddFunctions[IddCxMonitorCreateTableIndex] = reinterpret_cast<PFN_IDD_CX>(Create);
    IddFunctions[IddCxMonitorArrivalTableIndex] = reinterpret_cast<PFN_IDD_CX>(Arrive);
    IddFunctions[IddCxMonitorDepartureTableIndex] = reinterpret_cast<PFN_IDD_CX>(Depart);
    IddFunctions[IddCxMonitorUpdateModesTableIndex] = reinterpret_cast<PFN_IDD_CX>(Updated<IDARG_IN_UPDATEMODES>);
#if IDDCX_VERSION_MINOR >= 10
    IddFunctions[IddCxMonitorUpdateModes2TableIndex] = reinterpret_cast<PFN_IDD_CX>(Updated<IDARG_IN_UPDATEMODES2>);
#endif
}

inline NTSTATUS TestRenderLimit(LUID gpu, UINT& limit) {
    auto& fx = Framework::Get(IddDriverGlobals);
    if (SameAdapter(gpu, {})) {
        ++fx.automaticProbes;
        if (auto action = std::exchange(fx.onAutoProbe, nullptr)) {
            const NTSTATUS status = action(fx);
            if (!NT_SUCCESS(status)) return status;
        }
    }
    if (gpu.LowPart && fx.busyGpu == gpu.LowPart) return STATUS_DEVICE_BUSY;
    if (gpu.LowPart && !NT_SUCCESS(fx.preferredFailure)) return fx.preferredFailure;
    limit = gpu.LowPart ? gpu.LowPart : CommonLimit;
    return STATUS_SUCCESS;
}

struct TestDevice : Device {
    OutputBuffer out{};
    explicit TestDevice(Framework& fx, UINT preferred = 0) : Device(reinterpret_cast<WDFDEVICE>(&fx.deviceContext), TestRenderLimit) {
        assert(IddMinimumVersionRequired == 4 && NT_SUCCESS(InitAdapter()));
        assert(NT_SUCCESS(SelectGpu({preferred})));
    }
    NTSTATUS SelectGpu(LUID gpu) {
        return Control(IOCTL_IDD_SET_RENDER_ADAPTER, {&gpu, sizeof(gpu)}, out);
    }
};

inline void CheckInitialGpuProbe() {
    const auto profile = WideProfile(0, false);
    for (NTSTATUS status : {STATUS_NOT_FOUND, STATUS_NOT_SUPPORTED, STATUS_DEVICE_HARDWARE_ERROR}) {
        Framework fx;
        TestDevice device(fx, WideLimit);
        fx.preferredFailure = status;
        assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
        assert(fx.automaticProbes == 1 && SameModes(*fx.arrivalModes, {profile.modes[1]}));
        assert(fx.preferenceRequests == 1 && fx.preferredGpu.LowPart == WideLimit);
        assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
    }
    for (NTSTATUS status : {STATUS_DEVICE_BUSY, STATUS_INSUFFICIENT_RESOURCES, STATUS_UNSUCCESSFUL}) {
        Framework fx;
        TestDevice device(fx, WideLimit);
        fx.preferredFailure = status;
        assert(profile.Send(device, IOCTL_IDD_APPLY_PROFILE) == status);
        assert(!fx.automaticProbes && !fx.monitor.instance);
    }
    Framework fx;
    TestDevice device(fx, WideLimit);
    fx.preferredFailure = STATUS_NOT_SUPPORTED;
    fx.onAutoProbe = [](Framework&) { return STATUS_DEVICE_BUSY; };
    assert(profile.Send(device, IOCTL_IDD_APPLY_PROFILE) == STATUS_DEVICE_BUSY);
    assert(fx.automaticProbes == 1 && !fx.monitor.instance);
}

inline void CheckPreferredGpuRollback() {
    const auto check = [](NTSTATUS failure, UINT modeCount, bool recoverable) {
        Framework fx;
        TestDevice device(fx, WideLimit);
        Packet original(1), replacement(2);
        original.modes[0] = {3840,2160,60,1};
        original.header.Profile.ModeCount = modeCount;
        assert(NT_SUCCESS(original.Send(device, IOCTL_IDD_APPLY_PROFILE)));
        fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
        const auto previous = fx.arrivalModes;
        fx.preferredFailure = failure;
        fx.rejectArrival = true;
        const NTSTATUS result = replacement.Send(device, IOCTL_IDD_APPLY_PROFILE);
        assert(!fx.rejectArrival && fx.preferenceRequests == 1 && fx.preferredGpu.LowPart == WideLimit);
        if (!recoverable) {
            assert(result == failure && !fx.automaticProbes && !fx.monitor.instance);
            return;
        }
        // Report the rejected replacement even when the original monitor was restored.
        assert(result == STATUS_UNSUCCESSFUL && fx.automaticProbes == 1);
        assert(fx.monitor.instance && fx.monitor.instance->QueryTargets().limit == CommonLimit);
        assert(SameModes(*fx.arrivalModes, *previous));
        assert(NT_SUCCESS(original.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
    };
    for (NTSTATUS failure : {STATUS_NOT_FOUND, STATUS_NOT_SUPPORTED, STATUS_DEVICE_HARDWARE_ERROR}) {
        check(failure, 1, true);
        check(failure, 2, true);
    }
    for (NTSTATUS failure : {STATUS_DEVICE_BUSY, STATUS_INSUFFICIENT_RESOURCES, STATUS_UNSUCCESSFUL})
        check(failure, 1, false);
}

inline void CheckGpuReselection() {
    Framework fx;
    TestDevice device(fx, WideLimit);
    const auto first = WideProfile(0, false), second = WideProfile(1, false);
    assert(NT_SUCCESS(first.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(second.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    assert(NT_SUCCESS(device.SelectGpu({WideLimit})) && fx.preferenceRequests == 1);
    fx.secondMonitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_10_0, {CommonLimit});
    assert(NT_SUCCESS(device.SelectGpu({WideLimit})) && fx.preferenceRequests == 2);
    assert(fx.preferredGpu.LowPart == WideLimit && fx.secondMonitor.instance->QueryTargets().limit == CommonLimit);
    fx.secondMonitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    assert(NT_SUCCESS(device.SelectGpu({WideLimit})) && fx.preferenceRequests == 2);
    assert(NT_SUCCESS(device.SelectGpu({})) && fx.preferenceRequests == 3);
    assert(NT_SUCCESS(device.SelectGpu({})) && fx.preferenceRequests == 3);
    assert(NT_SUCCESS(second.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(first.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckAdapterRemoval() {
    Framework fx;
    TestDevice device(fx, CommonLimit);
    const auto profile = WideProfile(0, false);
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_10_0, {CommonLimit});
    assert(NT_SUCCESS(device.SelectGpu({WideLimit})));
    fx.DrainModeWork(device, 0);

    // Delay monitor cleanup to exercise both worker callbacks after hardware release.
    fx.ReleaseWithPendingRetry(device);
    std::unique_ptr<Monitor> old(std::exchange(fx.monitor.instance, nullptr));
    old->ReleaseRenderAssignment();
    assert(!fx.modeEnqueues);
    old->ObserveRenderLevel(D3D_FEATURE_LEVEL_10_0, {CommonLimit});
    assert(!fx.modeEnqueues);

    // The fixture reuses both WDF handles. Only the new monitor may schedule work.
    assert(NT_SUCCESS(device.InitAdapter()));
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    old->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    assert(!fx.modeEnqueues);
    fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    fx.DrainModeWork(device, 1);
    assert(fx.monitor.instance->Targets()->size() == profile.header.Profile.ModeCount);
    assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}
} // namespace display::test
