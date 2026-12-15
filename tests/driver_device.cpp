#include "../RustDeskIddDriver/Driver.h"
#include "../RustDeskIddApp/AdapterInstances.h"
#include "../RustDeskIddApp/ProfileFile.h"
#include <cassert>
#include <type_traits>
#include <utility>

using namespace display;

PFN_IDD_CX IddFunctions[IddFunctionTableNumEntries]{};
decltype(IddDriverGlobals) IddDriverGlobals{};
decltype(IddFrameworkExtensionName) IddFrameworkExtensionName{};
decltype(WdfDriverGlobals) WdfDriverGlobals{};
decltype(WdfFunctions) WdfFunctions{};
BOOLEAN IddClientVersionHigherThanFramework{}, WdfClientVersionHigherThanFramework{};
ULONG IddFunctionCount{}, IddStructureCount{}, WdfStructureCount{};
WDF_STRUCT_INFO IddStructures{}, WdfStructures{};

namespace {
// Use the production IOCTL dispatcher and replace only the WDF/IddCx callbacks.
struct Framework {
    AdapterContext adapter{TRUE, STATUS_SUCCESS};
    DeviceContext deviceContext{};
    MonitorContext monitor{}, secondMonitor{};
    DescriptorDirectory directory;
    DriverContext driver{&directory};
    WDF_DRIVER_GLOBALS globals{reinterpret_cast<WDFDRIVER>(&driver)};
    WDFFUNC wdf[WdfFunctionTableNumEntries]{};
    bool rejectArrival = false, preferredRemoved = false;
    void (*onUpdate)(Monitor&) = nullptr;
    UINT busyGpu = 0;
    std::shared_ptr<const Modes> arrivalModes;
    Framework();
    ~Framework() {
        assert(!monitor.instance && !secondMonitor.instance);
        WdfDriverGlobals = nullptr;
        WdfFunctions = nullptr;
        IddDriverGlobals = nullptr;
    }
    static Framework& Get(PIDD_DRIVER_GLOBALS id) { return *reinterpret_cast<Framework*>(id); }
    static void* FASTCALL Context(PWDF_DRIVER_GLOBALS, WDFOBJECT object, PCWDF_OBJECT_CONTEXT_TYPE_INFO) { return object; }
    static void Delete(PWDF_DRIVER_GLOBALS, WDFOBJECT object) {
        delete std::exchange(reinterpret_cast<MonitorContext*>(object)->instance, nullptr);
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

Framework::Framework() {
    WdfDriverGlobals = &globals;
    WdfFunctions = wdf;
    IddDriverGlobals = reinterpret_cast<PIDD_DRIVER_GLOBALS>(this);
    wdf[WdfObjectGetTypedContextWorkerTableIndex] = reinterpret_cast<WDFFUNC>(Context);
    wdf[WdfObjectDeleteTableIndex] = reinterpret_cast<WDFFUNC>(Delete);
    wdf[WdfWorkItemEnqueueTableIndex] = reinterpret_cast<WDFFUNC>(+[](PWDF_DRIVER_GLOBALS, WDFWORKITEM) {});
    IddFunctions[IddCxAdapterInitAsyncTableIndex] = reinterpret_cast<PFN_IDD_CX>(Init);
    IddFunctions[IddCxAdapterSetRenderAdapterTableIndex] = reinterpret_cast<PFN_IDD_CX>(
        +[](PIDD_DRIVER_GLOBALS, IDDCX_ADAPTER, const IDARG_IN_ADAPTERSETRENDERADAPTER*) {});
    IddFunctions[IddCxMonitorCreateTableIndex] = reinterpret_cast<PFN_IDD_CX>(Create);
    IddFunctions[IddCxMonitorArrivalTableIndex] = reinterpret_cast<PFN_IDD_CX>(Arrive);
    IddFunctions[IddCxMonitorDepartureTableIndex] = reinterpret_cast<PFN_IDD_CX>(Depart);
    IddFunctions[IddCxMonitorUpdateModesTableIndex] = reinterpret_cast<PFN_IDD_CX>(Updated<IDARG_IN_UPDATEMODES>);
#if IDDCX_VERSION_MINOR >= 10
    IddFunctions[IddCxMonitorUpdateModes2TableIndex] = reinterpret_cast<PFN_IDD_CX>(Updated<IDARG_IN_UPDATEMODES2>);
#endif
}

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

static NTSTATUS TestRenderLimit(LUID gpu, UINT& limit) {
    const auto& fx = Framework::Get(IddDriverGlobals);
    if (gpu.LowPart && fx.busyGpu == gpu.LowPart) return STATUS_DEVICE_BUSY;
    if (gpu.LowPart && fx.preferredRemoved) return STATUS_NOT_FOUND;
    limit = gpu.LowPart ? gpu.LowPart : 8192;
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

void CheckReplacementRollback(UINT preferred, UINT busyGpu) {
    Framework fx;
    TestDevice device(fx, preferred);
    Packet original(1), replacement(2);
    original.modes[0] = {8193,1080,60,1};
    assert(NT_SUCCESS(original.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(fx.arrivalModes->size() == 1 && fx.arrivalModes->front().Width == 1280);
    assert(fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {16384}));
    device.RefreshRenderModes();
    assert(fx.monitor.instance->Targets()->size() == 2);
    fx.busyGpu = busyGpu;
    for (int attempt = 0; attempt < 2; ++attempt) {
        fx.rejectArrival = true;
        assert(replacement.Send(device, IOCTL_IDD_APPLY_PROFILE) == STATUS_UNSUCCESSFUL);
        const bool wide = busyGpu != 16384;
        assert(fx.monitor.instance && fx.arrivalModes->size() == (wide ? 2u : 1u));
        assert(fx.arrivalModes->front().Width == (wide ? 8193u : 1280u));
    }
    assert(NT_SUCCESS(original.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

void CheckWideOnlyRollback(bool busy) {
    Framework fx;
    TestDevice device(fx);
    Packet profile(1), replacement(2);
    profile.modes[0] = {8193,1080,60,1};
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {16384});
    device.RefreshRenderModes();
    profile.header.Profile.ModeCount = 1;
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_UPDATE_PROFILE_MODES)));
    fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {16384});
    fx.busyGpu = busy ? 16384 : 0;
    fx.preferredRemoved = !busy;
    fx.rejectArrival = true;
    const NTSTATUS expected = busy ? STATUS_DEVICE_BUSY : STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    assert(replacement.Send(device, IOCTL_IDD_APPLY_PROFILE) == expected && !fx.monitor.instance);
}

void CheckRejectedGpuChange() {
    Framework fx;
    TestDevice device(fx);
    Packet first(1), second(2);
    second.header.Profile.ConnectorIndex = 1;
    second.header.Profile.ContainerId = {43};
    second.header.Profile.ModeCount = 1;
    second.modes[0] = {3840,2160,60,1};
    assert(NT_SUCCESS(first.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(second.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    const LUID preferred{8192}, smaller{MinimumTextureDimension};
    assert(NT_SUCCESS(device.SelectGpu(preferred)));
    const Monitor& monitor = *fx.monitor.instance;
    const auto rollbackAdapters = [&](LUID gpu) { return monitor.PrepareReplacement(monitor.RequestedTargets(), gpu).previous.adapters; };
    assert(rollbackAdapters(preferred).empty());
    assert(device.SelectGpu(smaller) == STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED);
    assert(monitor.QueryTargets().limit == preferred.LowPart);
    assert(rollbackAdapters(preferred).empty());
    assert(NT_SUCCESS(second.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(device.SelectGpu(smaller)));
    const auto retained = rollbackAdapters(smaller);
    assert(retained.size() == 1 && SameAdapter(retained.front(), preferred));
    assert(NT_SUCCESS(first.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

void CheckGpuChangeDuringQuery() {
    Framework fx;
    TestDevice device(fx);
    Packet profile(1);
    profile.modes[0] = {8193,1080,60,1};
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {16384}));
    fx.onUpdate = [](Monitor& m) {
        m.ObserveRenderLevel(D3D_FEATURE_LEVEL_9_1, {MinimumTextureDimension});
        IDD_CX_CLIENT_CONFIG config{};
        IDD_CX_CLIENT_CONFIG_INIT(&config);
        ConfigureModes(config);
        const auto check = [&](auto query, auto input) {
            IDARG_OUT_QUERYTARGETMODES out{};
            assert(query && NT_SUCCESS(query(m.handle, &input, &out)) && out.TargetModeBufferOutputCount == 1);
            std::remove_pointer_t<decltype(input.pTargetModes)> target{};
            input = {{}, 1, &target};
            assert(NT_SUCCESS(query(m.handle, &input, &out)) && out.TargetModeBufferOutputCount == 1);
#if IDDCX_VERSION_MINOR >= 10
            if constexpr (std::is_same_v<decltype(target), IDDCX_TARGET_MODE2>) {
                assert(!m.profile->Hdr());
                assert(target.BitsPerComponent.Rgb == (IDDCX_BITS_PER_COMPONENT_8 | IDDCX_BITS_PER_COMPONENT_10));
            }
#endif
            const auto expected = m.profile->DescribeMode({1280,720,50,1});
            assert(SignalKey(target.TargetVideoSignalInfo.targetVideoSignalInfo) == SignalKey(expected.MonitorVideoSignalInfo));
        };
#if IDDCX_VERSION_MINOR >= 10
        if (AdvancedColorAvailable()) return check(config.EvtIddCxMonitorQueryTargetModes2, IDARG_IN_QUERYTARGETMODES2{});
#endif
        check(config.EvtIddCxMonitorQueryTargetModes, IDARG_IN_QUERYTARGETMODES{});
    };
    device.RefreshRenderModes();
    assert(!fx.onUpdate);
    device.RefreshRenderModes();
    assert(fx.monitor.instance->Targets()->size() == 1 && fx.monitor.instance->Targets()->front().Width == 1280);
    assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

void CheckSessionOwner() {
    Framework fx;
    TestDevice device(fx), second(fx);
    Packet owner(1), other(2);
    const UINT flags = IDD_PROFILE_ENABLED | IDD_PROFILE_CURSOR | (AdvancedColorAvailable() ? IDD_PROFILE_HDR : 0);
    owner.header.Profile.Flags = flags;
    assert(NT_SUCCESS(owner.Send(device, IOCTL_IDD_SESSION_PROFILE)));
    assert(other.Send(second, IOCTL_IDD_SESSION_PROFILE) == STATUS_OBJECT_NAME_COLLISION);
    assert(other.Send(device, IOCTL_IDD_SESSION_PROFILE) == STATUS_OBJECT_NAME_COLLISION);
    assert(other.Disabled().Send(device, IOCTL_IDD_SESSION_PROFILE) == STATUS_OBJECT_NAME_COLLISION);
    assert(other.Send(device, IOCTL_IDD_SESSION_MODES) == STATUS_OBJECT_NAME_COLLISION);
    CtlProfileDisconnect observed{{0, owner.header.Profile.ContainerId}, 1};
    const auto disconnect = [&] { return device.Control(IOCTL_IDD_DISCONNECT_PROFILE, {&observed, sizeof(observed)}, device.out); };
    owner.header.Profile.Flags = IDD_PROFILE_ENABLED;
    owner.modes[0] = {2560,1440,60,1};
    assert(NT_SUCCESS(owner.Send(device, IOCTL_IDD_SESSION_MODES)) && fx.arrivalModes->front().Width == 2560);
    assert(fx.monitor.instance->profile->header.Flags == flags);
    assert(disconnect() == STATUS_RETRY);
    assert(NT_SUCCESS(owner.Disabled().Send(device, IOCTL_IDD_SESSION_PROFILE)) && disconnect() == STATUS_RETRY);
    assert(NT_SUCCESS(other.Send(device, IOCTL_IDD_SESSION_PROFILE)) && disconnect() == STATUS_RETRY);
    assert(owner.Disabled().Send(device, IOCTL_IDD_SESSION_PROFILE) == STATUS_OBJECT_NAME_COLLISION);
    CtlConnectorState current{};
    OutputBuffer out{reinterpret_cast<BYTE*>(&current), sizeof(current)};
    assert(NT_SUCCESS(device.Control(IOCTL_IDD_QUERY_CONNECTOR, {&observed.Monitor.ConnectorIndex, sizeof(UINT)}, out)));
    observed.Arrival = current.Arrival;
    assert(NT_SUCCESS(disconnect()) && !fx.monitor.instance);
}

void CheckOutputQuerySizes() {
    Framework fx;
    TestDevice device(fx);
    CtlNamedCursorQuery query{};
    for (ULONG code : {IOCTL_IDD_QUERY_COLOR, IOCTL_IDD_QUERY_CURSOR}) {
        const size_t minimum = code == IOCTL_IDD_QUERY_COLOR ? sizeof(UINT) : sizeof(CtlCursorQuery);
        for (size_t bytes = 1; bytes < minimum; ++bytes)
            assert(device.Control(code, {&query, bytes}, device.out) == STATUS_BUFFER_TOO_SMALL);
        assert(device.Control(code, {&query, minimum}, device.out) == STATUS_NOT_FOUND);
        assert(device.Control(code, {&query, minimum + 1}, device.out) == STATUS_INVALID_PARAMETER);
    }
}

static void CheckAdapterSelection() {
    const auto select = [](const wchar_t* wanted, std::initializer_list<const wchar_t*> ids) {
        return profiles::SelectAdapter(wanted, [&](auto visit) {
            DWORD index = 0;
            for (auto id : ids) if (!visit(index++, id)) break;
        });
    };
    const auto automatic = select(nullptr, {L"A"});
    const auto named = select(L"b", {L"A", L"B"});
    assert(automatic.index == 0 && automatic.id == L"A" && named.index == 1 && named.id == L"B");
    const auto path = profiles::ConnectorFile(automatic.id, 0);
    assert(path != profiles::ConnectorFile(named.id, 0) && path != profiles::ConnectorFile(automatic.id, 1));
    assert(path == profiles::ConnectorFile(L"a", 0));
    try { select(nullptr, {L"A", L"B"}); assert(false); }
    catch (const std::system_error& error) { assert(error.code().value() == ERROR_DUP_NAME); }
    try { select(L"C", {L"A", L"B"}); assert(false); }
    catch (const std::system_error& error) { assert(error.code().value() == ERROR_NOT_FOUND); }
    try { select(nullptr, {}); assert(false); }
    catch (const std::system_error& error) { assert(error.code().value() == ERROR_NO_MORE_ITEMS); }
}
} // namespace

void CheckDriverDevice() {
    CheckSessionOwner();
    CheckOutputQuerySizes();
    for (UINT preferred : {0u, 8192u})
        for (UINT busy : {0u, 8192u, 16384u}) CheckReplacementRollback(preferred, busy);
    CheckWideOnlyRollback(false);
    CheckWideOnlyRollback(true);
    CheckRejectedGpuChange();
    CheckGpuChangeDuringQuery();
    CheckAdapterSelection();
}
