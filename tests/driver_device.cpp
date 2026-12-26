#include "driver_framework.h"
#include "../RustDeskIddApp/AdapterInstances.h"
#include "../RustDeskIddApp/ProfileFile.h"
#include <cassert>
#include <type_traits>

using namespace display;
using namespace display::test;

PFN_IDD_CX IddFunctions[IddFunctionTableNumEntries]{};
decltype(IddDriverGlobals) IddDriverGlobals{};
decltype(IddFrameworkExtensionName) IddFrameworkExtensionName{};
decltype(WdfDriverGlobals) WdfDriverGlobals{};
decltype(WdfFunctions) WdfFunctions{};
BOOLEAN IddClientVersionHigherThanFramework{}, WdfClientVersionHigherThanFramework{};
ULONG IddFunctionCount{}, IddStructureCount{}, WdfStructureCount{};
WDF_STRUCT_INFO IddStructures{}, WdfStructures{};

namespace {
void CheckAutoGpu(bool wideOnly) {
    Framework fx;
    TestDevice device(fx, WideLimit);
    const auto profile = WideProfile(0, wideOnly);
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    auto& monitor = *fx.monitor.instance;
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    assert(NT_SUCCESS(device.SelectGpu({})));
    assert(SameAdapter(fx.preferredGpu, {}) && monitor.QueryTargets().limit == WideLimit);
    fx.DrainModeWork(device, 0);
    assert(SameModes(*monitor.Targets(), monitor.profile->modes));
    assert(!fx.automaticProbes);

    // Only an actual move to the smaller GPU should drop the wide mode.
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_10_0, {CommonLimit});
    fx.DrainModeWork(device, 1);
    if (wideOnly) {
        assert(!fx.monitor.instance);
        return;
    }
    assert(monitor.Targets()->size() == 1 && monitor.Targets()->front().Width == profile.modes[1].Width);
    assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

void CheckMixedAutoGpu() {
    Framework fx;
    TestDevice device(fx, WideLimit);
    const auto assigned = WideProfile(0, false);
    auto waiting = WideProfile(1, true);
    assert(NT_SUCCESS(assigned.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(waiting.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    auto& active = *fx.monitor.instance;
    active.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    assert(device.SelectGpu({}) == STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED);
    fx.DrainModeWork(device, 0);
    assert(fx.preferredGpu.LowPart == WideLimit && active.QueryTargets().limit == WideLimit);
    assert(fx.secondMonitor.instance->QueryTargets().limit == WideLimit);
    waiting.header.Profile.ModeCount = ARRAYSIZE(waiting.modes);
    assert(NT_SUCCESS(waiting.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(device.SelectGpu({CommonLimit})));
    fx.DrainModeWork(device, 1);
    assert(active.Targets()->size() == 1);
    assert(NT_SUCCESS(device.SelectGpu({})));
    fx.DrainModeWork(device, 1);
    auto& pending = *fx.secondMonitor.instance;
    assert(SameModes(*active.Targets(), active.profile->modes));
    assert(pending.QueryTargets().limit == CommonLimit && pending.Targets()->size() == 1);
    // The assignment may have started before the preference was cleared.
    pending.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    fx.DrainModeWork(device, 1);
    assert(SameModes(*pending.Targets(), pending.profile->modes));
    assert(NT_SUCCESS(waiting.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(assigned.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

void CheckAutoDuringProbe() {
    Framework fx;
    TestDevice device(fx, WideLimit);
    const auto profile = WideProfile(0, true);
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    fx.onAutoProbe = [](Framework&) { return STATUS_DEVICE_BUSY; };
    assert(device.SelectGpu({}) == STATUS_DEVICE_BUSY && fx.preferredGpu.LowPart == WideLimit && !fx.modeEnqueues);
    fx.onAutoProbe = [](Framework& state) {
        state.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
        return STATUS_DEVICE_BUSY;
    };
    assert(NT_SUCCESS(device.SelectGpu({})));
    assert(SameAdapter(fx.preferredGpu, {}) && fx.monitor.instance->AssignedLimit() == WideLimit);
    assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

void CheckAutoHandoff(bool wideOnly) {
    Framework fx;
    TestDevice device(fx, WideLimit);
    const auto first = WideProfile(0, wideOnly);
    const auto second = WideProfile(1, true);
    assert(NT_SUCCESS(first.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(second.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    fx.onAutoProbe = [](Framework& state) {
        // At least one monitor is unassigned throughout the handoff.
        state.monitor.instance->ReleaseRenderAssignment();
        state.secondMonitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
        return STATUS_SUCCESS;
    };
    const NTSTATUS expected = wideOnly ? STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED : STATUS_SUCCESS;
    assert(device.SelectGpu({}) == expected);
    assert(fx.automaticProbes == 1 && fx.preferredGpu.LowPart == (wideOnly ? WideLimit : 0));
    fx.DrainModeWork(device, wideOnly ? 0 : 1);
    assert(fx.monitor.instance->QueryTargets().limit == (wideOnly ? WideLimit : CommonLimit));
    assert(fx.monitor.instance->Targets()->size() == 1);
    assert(fx.monitor.instance->Targets()->front().Width == first.modes[wideOnly ? 0 : 1].Width);
    assert(fx.secondMonitor.instance->QueryTargets().limit == WideLimit);
    assert(NT_SUCCESS(second.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(NT_SUCCESS(first.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

void CheckReplacementRollback(UINT preferred, UINT busyGpu) {
    Framework fx;
    TestDevice device(fx, preferred);
    Packet original(1), replacement(2);
    original.modes[0] = {8193,1080,60,1};
    assert(NT_SUCCESS(original.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(fx.arrivalModes->size() == 1 && fx.arrivalModes->front().Width == 1280);
    assert(fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {16384}));
    fx.DrainModeWork(device, 1);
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
    fx.DrainModeWork(device, 1);
    profile.header.Profile.ModeCount = 1;
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_UPDATE_PROFILE_MODES)));
    fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {16384});
    fx.busyGpu = busy ? 16384 : 0;
    if (!busy) fx.preferredFailure = STATUS_NOT_FOUND;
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
    const UINT queued = fx.modeEnqueues.load();
    assert(device.SelectGpu(smaller) == STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED);
    assert(monitor.QueryTargets().limit == preferred.LowPart && fx.modeEnqueues == queued);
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
    fx.DrainModeWork(device, 1);
    assert(!fx.onUpdate);
    fx.DrainModeWork(device, 1);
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
    CheckAdapterRemoval();
    CheckSessionOwner();
    CheckOutputQuerySizes();
    for (UINT preferred : {0u, 8192u})
        for (UINT busy : {0u, 8192u, 16384u}) CheckReplacementRollback(preferred, busy);
    CheckWideOnlyRollback(false);
    CheckWideOnlyRollback(true);
    CheckRejectedGpuChange();
    CheckAutoGpu(true);
    CheckAutoGpu(false);
    CheckMixedAutoGpu();
    CheckAutoDuringProbe();
    CheckAutoHandoff(false);
    CheckAutoHandoff(true);
    CheckGpuChangeDuringQuery();
    CheckAdapterSelection();
}
