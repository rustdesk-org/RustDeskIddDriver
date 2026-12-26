#pragma once

#include "driver_recovery.h"

namespace display::test {
inline void CheckReleasedModeSubset() {
    Framework fx;
    TestDevice device(fx);
    auto profile = WideProfile(0, false);
    constexpr CtlDisplayMode ultraHd{3840, 2160, 60, 1};
    profile.modes[1] = ultraHd;
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    auto& monitor = *fx.monitor.instance;
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    fx.DrainModeWork(device, 1);
    CheckPublishedTargets(monitor, WideLimit, monitor.profile->modes);
    monitor.ReleaseRenderAssignment();
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_9_1, {MinimumTextureDimension});
    monitor.ReleaseRenderAssignment();
    fx.DrainModeWork(device, 1);

    // The common limit still supports 4K. Reuse the successful measurement on the next request.
    for (auto code : {IOCTL_IDD_UPDATE_PROFILE_MODES, IOCTL_IDD_APPLY_PROFILE}) {
        assert(NT_SUCCESS(profile.Send(device, code)) && fx.monitor.instance == &monitor);
        CheckPublishedTargets(monitor, CommonLimit, {ultraHd});
    }
    assert(fx.automaticProbes == 2 && !fx.modeEnqueues);
    assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckIncompatibleRelease() {
    Framework fx;
    TestDevice device(fx, WideLimit);
    const auto profile = WideProfile(0, true);
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    auto& monitor = *fx.monitor.instance;
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    assert(NT_SUCCESS(device.SelectGpu({})));
    monitor.ReleaseRenderAssignment();
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    assert(!fx.automaticProbes && !fx.modeEnqueues);

    // The smaller GPU exits before the queued withdrawal can run.
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_10_0, {CommonLimit});
    monitor.ReleaseRenderAssignment();
    fx.DrainModeWork(device, 1);
    for (auto code : {IOCTL_IDD_APPLY_PROFILE, IOCTL_IDD_UPDATE_PROFILE_MODES}) {
        assert(profile.Send(device, code) == STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED);
        assert(fx.monitor.instance == &monitor && !monitor.AssignedLimit());
        CheckPublishedTargets(monitor, WideLimit, monitor.profile->modes);
    }
    assert(fx.automaticProbes == 2 && !fx.modeEnqueues);
    fx.onAutoProbe = [](Framework&) { return STATUS_DEVICE_BUSY; };
    assert(profile.Send(device, IOCTL_IDD_APPLY_PROFILE) == STATUS_DEVICE_BUSY);

    // A successful bind during the probe supersedes its result.
    fx.onAutoProbe = [](Framework& state) {
        state.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
        return STATUS_DEVICE_BUSY;
    };
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_UPDATE_PROFILE_MODES)));
    assert(!fx.onAutoProbe && fx.monitor.instance == &monitor && monitor.AssignedLimit() == WideLimit);
    fx.DrainModeWork(device, 1);
    CheckPublishedTargets(monitor, WideLimit, monitor.profile->modes);
    assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

enum class Publication { Reduction, Expansion, Reapply };
enum class IncompatibleChain { ExitsDuringUpdate, ExitsAfterCommit, StaysAssigned };

inline void BindIncompatibleGpu(Monitor& monitor) {
    monitor.ReleaseRenderAssignment();
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_9_1, {MinimumTextureDimension});
}

inline void CheckInterruptedChange(Publication change, IncompatibleChain chain) {
    constexpr CtlDisplayMode ultraHd{3840, 2160, 60, 1};
    const auto shortAssignment = +[](Monitor& monitor) {
        BindIncompatibleGpu(monitor);
        monitor.ReleaseRenderAssignment();
    };
    Framework fx;
    TestDevice device(fx);
    auto profile = WideProfile(0, false);
    profile.modes[1] = ultraHd;
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    auto& monitor = *fx.monitor.instance;
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    const bool early = chain == IncompatibleChain::ExitsDuringUpdate;
    if (change != Publication::Expansion) {
        fx.DrainModeWork(device, 1);
        CheckPublishedTargets(monitor, WideLimit, monitor.profile->modes);
        if (change == Publication::Reapply) {
            shortAssignment(monitor);
            fx.DrainModeWork(device, 1);
        } else {
            monitor.ReleaseRenderAssignment();
            monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_10_0, {CommonLimit});
        }
    }
    fx.onUpdate = early ? shortAssignment : BindIncompatibleGpu;
    if (change == Publication::Reapply) {
        const auto status = profile.Send(device, IOCTL_IDD_UPDATE_PROFILE_MODES);
        assert(status == (early ? STATUS_SUCCESS : STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED));
    } else fx.DrainModeWork(device, 1);
    assert(!fx.onUpdate && fx.modeEnqueues);
    if (!early) assert(monitor.AssignedLimit() == MinimumTextureDimension);
    if (chain == IncompatibleChain::ExitsAfterCommit) monitor.ReleaseRenderAssignment();
    fx.DrainModeWork(device, fx.modeEnqueues.load());
    if (chain == IncompatibleChain::StaysAssigned) {
        assert(!fx.monitor.instance && !fx.modeEnqueues);
        return;
    }
    assert(fx.monitor.instance == &monitor && !monitor.AssignedLimit());
    CheckPublishedTargets(monitor, CommonLimit, {ultraHd});

    // An identical request must still probe after an incompatible assignment exits.
    fx.onAutoProbe = [](Framework&) { return STATUS_DEVICE_BUSY; };
    assert(profile.Send(device, IOCTL_IDD_APPLY_PROFILE) == STATUS_DEVICE_BUSY);
    assert(!fx.onAutoProbe && fx.monitor.instance == &monitor);
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_UPDATE_PROFILE_MODES)));
    CheckPublishedTargets(monitor, CommonLimit, {ultraHd});
    assert(!fx.modeEnqueues && NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckInterruptedPublication() {
    for (auto change : {Publication::Reduction, Publication::Expansion, Publication::Reapply})
        for (auto chain : {IncompatibleChain::ExitsDuringUpdate, IncompatibleChain::ExitsAfterCommit,
                           IncompatibleChain::StaysAssigned})
            CheckInterruptedChange(change, chain);
}

enum class ReplacementChange { Modes, Profile, Cursor, Rollback };
enum class ReportTiming { BeforeProbe, DuringProbe, ExitBeforeProbe, ExitDuringProbe };

inline CtlConnectorState ReadConnectorState(Device& device, UINT index) {
    CtlConnectorState state{};
    OutputBuffer out{reinterpret_cast<BYTE*>(&state), sizeof(state)};
    assert(NT_SUCCESS(device.Control(IOCTL_IDD_QUERY_CONNECTOR, {&index, sizeof(index)}, out)));
    assert(out.used == sizeof(state));
    return state;
}

inline void ReportSmallGpu(Monitor& monitor, bool released) {
    monitor.ObserveRenderLevel(D3D_FEATURE_LEVEL_9_1, {MinimumTextureDimension});
    if (released) monitor.ReleaseRenderAssignment();
}

template<ReportTiming timing>
inline void CheckReplacementReport(ReplacementChange change) {
    Framework fx;
    static constexpr bool released = timing == ReportTiming::ExitBeforeProbe || timing == ReportTiming::ExitDuringProbe;
    static constexpr bool duringProbe = timing == ReportTiming::DuringProbe || timing == ReportTiming::ExitDuringProbe;
    // Windows can bind the current chain to a smaller GPU while the preferred GPU is being measured.
    Device device(reinterpret_cast<WDFDEVICE>(&fx.deviceContext), [](LUID gpu, UINT& limit) {
        const auto status = TestRenderLimit(gpu, limit);
        auto* monitor = Framework::Get(IddDriverGlobals).monitor.instance;
        if (duringProbe && monitor && !monitor->AssignedLimit()) ReportSmallGpu(*monitor, released);
        return status;
    });
    assert(NT_SUCCESS(device.InitAdapter()));
    LUID preferred{WideLimit};
    OutputBuffer unused{};
    assert(NT_SUCCESS(device.Control(IOCTL_IDD_SET_RENDER_ADAPTER, {&preferred, sizeof(preferred)}, unused)));
    Packet original(1);
    original.modes[1] = original.modes[0];
    original.modes[0] = {3840, 2160, 60, 1};
    assert(NT_SUCCESS(original.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    const auto before = ReadConnectorState(device, original.header.Profile.ConnectorIndex);
    if (!duringProbe) ReportSmallGpu(*fx.monitor.instance, released);

    auto next = original;
    const bool removeFallback = change == ReplacementChange::Modes || change == ReplacementChange::Profile;
    if (removeFallback) next.header.Profile.ModeCount = 1;
    else next.header.Profile.Flags |= IDD_PROFILE_CURSOR;
    fx.rejectArrival = change == ReplacementChange::Rollback;
    const auto code = change == ReplacementChange::Modes ? IOCTL_IDD_UPDATE_PROFILE_MODES : IOCTL_IDD_APPLY_PROFILE;
    const auto status = next.Send(device, code);
    const auto after = ReadConnectorState(device, next.header.Profile.ConnectorIndex);
    assert(IsEqualGUID(before.ContainerId, after.ContainerId));
    if (removeFallback) {
        assert(status == STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED);
        assert(after.Arrival == before.Arrival);
        assert(fx.monitor.instance->AssignedLimit() == (released ? 0u : MinimumTextureDimension));
    } else {
        assert(status == (change == ReplacementChange::Rollback ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS));
        assert(after.Arrival == before.Arrival + 1);
        assert(fx.monitor.instance->profile->Cursor() == (change == ReplacementChange::Cursor));
        assert(SameModes(*fx.arrivalModes, {original.modes[1]}));
    }
    fx.DrainModeWork(device, released ? 2 : 1);
    if constexpr (released) {
        BindIncompatibleGpu(*fx.monitor.instance);
        assert(!fx.modeEnqueues && fx.monitor.instance->AssignedLimit() == MinimumTextureDimension);
    }
    CheckPublishedTargets(*fx.monitor.instance, MinimumTextureDimension, {original.modes[1]});
    assert(NT_SUCCESS(original.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckReplacementProbe() {
    for (auto change : {ReplacementChange::Modes, ReplacementChange::Profile,
                        ReplacementChange::Cursor, ReplacementChange::Rollback}) {
        CheckReplacementReport<ReportTiming::BeforeProbe>(change);
        CheckReplacementReport<ReportTiming::DuringProbe>(change);
        CheckReplacementReport<ReportTiming::ExitDuringProbe>(change);
        CheckReplacementReport<ReportTiming::ExitBeforeProbe>(change);
    }
}

enum class PeerUpdate { Cursor, Rollback, WideOnly };

inline void CheckPeerUpdate(PeerUpdate update) {
    RecoveryTest fx;
    const auto peer = WideProfile(1, false);
    assert(NT_SUCCESS(peer.Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
    fx.secondMonitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    fx.FailAssignment();
    fx.Recheck();
    CheckPublishedTargets(*fx.secondMonitor.instance, WideLimit, fx.secondMonitor.instance->profile->modes);

    auto request = peer;
    if (update == PeerUpdate::WideOnly) {
        request.header.Profile.ModeCount = 1;
        assert(request.Send(fx.device, IOCTL_IDD_UPDATE_PROFILE_MODES) == STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED);
        assert(fx.secondMonitor.instance && fx.secondMonitor.instance->AssignedLimit() == WideLimit);
        auto& active = *fx.secondMonitor.instance;
        CheckPublishedTargets(active, WideLimit, active.profile->modes);
        active.ReleaseRenderAssignment();
        fx.DrainModeWork(fx.device, 1);
    } else {
        const bool rollback = update == PeerUpdate::Rollback;
        request.header.Profile.Flags |= IDD_PROFILE_CURSOR;
        fx.rejectArrival = rollback;
        const auto status = request.Send(fx.device, IOCTL_IDD_APPLY_PROFILE);
        assert(status == (rollback ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS));
        assert(fx.secondMonitor.instance && fx.secondMonitor.instance->profile->Cursor() == !rollback);
        assert(SameModes(*fx.arrivalModes, {peer.modes[1]}));
    }
    auto& current = *fx.secondMonitor.instance;
    assert(!current.AssignedLimit());
    CheckPublishedTargets(current, CommonLimit, {peer.modes[1]});
    if (update != PeerUpdate::WideOnly) {
        assert(current.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit}));
        fx.DrainModeWork(fx.device, 1);
        CheckPublishedTargets(current, WideLimit, current.profile->modes);
    }
    assert(NT_SUCCESS(peer.Disabled().Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckPeerWorkerReport(bool early) {
    RecoveryTest fx;
    const auto peer = WideProfile(1, false);
    assert(NT_SUCCESS(peer.Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
    auto& current = *fx.secondMonitor.instance;
    // One assignment spans recovery. Only the timing of its worker report changes.
    if (early) current.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
    fx.onUpdate = [](Monitor&) {
        auto& active = *Framework::Get(IddDriverGlobals).secondMonitor.instance;
        if (!active.AssignedLimit()) active.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
        assert(active.QueryTargets().limit == WideLimit);
        active.ReleaseRenderAssignment();
    };
    fx.FailAssignment();
    fx.Recheck();
    assert(!fx.onUpdate && !current.AssignedLimit());
    if (fx.modeEnqueues) fx.DrainModeWork(fx.device, fx.modeEnqueues.load());
    CheckPublishedTargets(current, CommonLimit, {peer.modes[1]});
    assert(NT_SUCCESS(peer.Disabled().Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckLateFailedGpuReport() {
    RecoveryTest fx;
    const auto peer = WideProfile(1, false);
    assert(NT_SUCCESS(peer.Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
    fx.FailAssignment();
    fx.Recheck();
    auto& current = *fx.secondMonitor.instance;
    // A late report from the failed GPU must stay limited until a new assignment starts.
    current.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, MissingGpu);
    CheckPublishedTargets(current, CommonLimit, {peer.modes[1]});
    fx.FailAssignment(fx.secondMonitor);
    assert(current.ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, MissingGpu));
    fx.DrainModeWork(fx.device, 2);
    CheckPublishedTargets(current, WideLimit, current.profile->modes);
    assert(NT_SUCCESS(peer.Disabled().Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckPeerRecovery() {
    for (auto update : {PeerUpdate::Cursor, PeerUpdate::Rollback, PeerUpdate::WideOnly}) CheckPeerUpdate(update);
    CheckPeerWorkerReport(true);
    CheckPeerWorkerReport(false);
    CheckLateFailedGpuReport();
}
} // namespace display::test
