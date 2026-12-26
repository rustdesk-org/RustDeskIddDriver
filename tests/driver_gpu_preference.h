#pragma once

#include "driver_peer_recovery.h"

namespace display::test {
inline void CheckPendingGpuUpgrade() {
    constexpr UINT connector = 0;
    const auto original = WideProfile(connector, false);
    const auto wideOnly = WideProfile(connector, true);
    for (auto code : {IOCTL_IDD_APPLY_PROFILE, IOCTL_IDD_UPDATE_PROFILE_MODES}) {
        Framework fx;
        TestDevice device(fx, CommonLimit);
        assert(NT_SUCCESS(original.Send(device, IOCTL_IDD_APPLY_PROFILE)));
        fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_10_0, {CommonLimit});
        const auto before = ReadConnectorState(device, connector);

        // Requesting a more capable GPU does not change the current assignment.
        assert(NT_SUCCESS(device.SelectGpu({WideLimit})));
        assert(SameAdapter(fx.preferredGpu, {WideLimit}));
        assert(wideOnly.Send(device, code) == STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED);
        const auto retained = ReadConnectorState(device, connector);
        assert(retained.Arrival == before.Arrival && IsEqualGUID(retained.ContainerId, before.ContainerId));
        assert(fx.monitor.instance->AssignedLimit() == CommonLimit);
        CheckPublishedTargets(*fx.monitor.instance, CommonLimit, {original.modes[1]});

        fx.monitor.instance->ReleaseRenderAssignment();
        fx.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, {WideLimit});
        fx.DrainModeWork(device, fx.modeEnqueues.load());
        assert(fx.monitor.instance->AssignedLimit() == WideLimit);
        assert(NT_SUCCESS(wideOnly.Send(device, code)));
        assert(ReadConnectorState(device, connector).Arrival == before.Arrival + 1);
        CheckPublishedTargets(*fx.monitor.instance, WideLimit, {WideMode});
        assert(NT_SUCCESS(wideOnly.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
    }
}
} // namespace display::test
