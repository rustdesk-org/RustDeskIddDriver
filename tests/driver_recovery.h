#pragma once

#include "driver_framework.h"

namespace display::test {
// The fixture accepts this selection, but DXGI cannot bind it to a real swap chain.
constexpr LUID MissingGpu{WideLimit, LONG_MAX};

struct RecoveryTest : Framework {
    TestDevice device{*this};
    const Packet profile = WideProfile(0, false);
    HRESULT result = DXGI_ERROR_NOT_FOUND;
    UINT checks = 0;

    RecoveryTest() {
        assert(NT_SUCCESS(device.SelectGpu(MissingGpu)));
        assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
        assert(SameAdapter(preferredGpu, MissingGpu) && !modeEnqueues);
    }
    ~RecoveryTest() {
        assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
    }
    void FailAssignment(const MonitorContext& target) {
        IDARG_IN_SETSWAPCHAIN input{};
        input.RenderAdapterLuid = MissingGpu;
        assert(AssignSwapChain(target.instance->handle, &input) == STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN);
        assert(!target.instance->AssignedLimit());
    }
    void FailAssignment() { FailAssignment(monitor); }
    void Recheck() {
        DrainModeWork(device, 1, [](LUID gpu) {
            auto& fx = static_cast<RecoveryTest&>(Get(IddDriverGlobals));
            assert(SameAdapter(gpu, MissingGpu));
            ++fx.checks;
            return fx.result;
        });
    }
};

inline void CheckFailedPreference(HRESULT failure) {
    RecoveryTest fx;
    fx.result = failure;
    fx.FailAssignment();
    assert(SameAdapter(fx.preferredGpu, MissingGpu) && !fx.checks);
#ifdef RUSTDESK_IDD_DISABLE_GPU_RECOVERY
    fx.DrainModeWork(fx.device, 0);
    assert(!fx.automaticProbes && SameAdapter(fx.preferredGpu, MissingGpu));
#else
    fx.Recheck();
    assert(fx.checks == 1 && fx.automaticProbes == 1);
    assert(SameAdapter(fx.preferredGpu, {}));
    assert(fx.monitor.instance->QueryTargets().limit == CommonLimit);
    assert(fx.monitor.instance->Targets()->size() == 1);
    assert(NT_SUCCESS(fx.device.SelectGpu(MissingGpu)));
    assert(SameAdapter(fx.preferredGpu, MissingGpu));
    fx.DrainModeWork(fx.device, 1);
    assert(SameModes(*fx.monitor.instance->Targets(), fx.monitor.instance->profile->modes));
#endif
}

inline void CheckRecoveryCancelled() {
    RecoveryTest fx;
    fx.onAutoProbe = [](Framework& state) {
        state.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, MissingGpu);
        return STATUS_SUCCESS;
    };
    fx.FailAssignment();
    fx.DrainModeWork(fx.device, 1);
    assert(fx.automaticProbes == 1 && SameAdapter(fx.preferredGpu, MissingGpu));
    assert(fx.monitor.instance->AssignedLimit() == WideLimit);
}

inline void CheckRecoveryCompatibility(bool assigned) {
    RecoveryTest fx;
    const auto second = WideProfile(1, true);
    assert(NT_SUCCESS(second.Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
    if (assigned) fx.secondMonitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, MissingGpu);
    fx.FailAssignment();
    fx.DrainModeWork(fx.device, 1);
    assert(fx.automaticProbes == 1 && SameAdapter(fx.preferredGpu, MissingGpu));
    assert(fx.monitor.instance->QueryTargets().limit == WideLimit);
    assert(fx.secondMonitor.instance->QueryTargets().limit == WideLimit);
    assert(!fx.modeEnqueues);
    assert(NT_SUCCESS(second.Disabled().Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckChangedPreference() {
    RecoveryTest fx;
    fx.FailAssignment();
    const LUID other{WideLimit, MissingGpu.HighPart - 1};
    assert(NT_SUCCESS(fx.device.SelectGpu(other)));
    fx.Recheck();
    assert(!fx.checks && !fx.automaticProbes && SameAdapter(fx.preferredGpu, other));
    fx.FailAssignment();
    fx.Recheck();
    assert(!fx.checks && !fx.automaticProbes && SameAdapter(fx.preferredGpu, other));
}

inline void CheckRejectedRecovery() {
    RecoveryTest fx;
    fx.onAutoProbe = [](Framework&) { return STATUS_DEVICE_BUSY; };
    fx.FailAssignment();
    fx.DrainModeWork(fx.device, 1);
    assert(fx.automaticProbes == 1 && SameAdapter(fx.preferredGpu, MissingGpu));
    fx.device.RefreshRenderModes();
    assert(fx.automaticProbes == 1 && !fx.modeEnqueues);
    fx.FailAssignment();
    fx.DrainModeWork(fx.device, 1);
    assert(fx.automaticProbes == 2 && SameAdapter(fx.preferredGpu, {}));
}

inline void CheckRepeatedFailures() {
    RecoveryTest fx;
    // A limit lookup can succeed even when creating the actual D3D device still fails.
    fx.FailAssignment();
    fx.FailAssignment();
    fx.DrainModeWork(fx.device, 1);
    assert(fx.automaticProbes == 1 && SameAdapter(fx.preferredGpu, {}));
    fx.FailAssignment();
    fx.DrainModeWork(fx.device, 1);
    assert(fx.automaticProbes == 1 && SameAdapter(fx.preferredGpu, {}));
}

inline void CheckUnassignedBeforeRecovery() {
    RecoveryTest fx;
    fx.FailAssignment();
    assert(NT_SUCCESS(UnassignSwapChain(fx.monitor.instance->handle)));
    fx.Recheck();
    assert(!fx.checks && !fx.automaticProbes && SameAdapter(fx.preferredGpu, MissingGpu));
}

inline void CheckIndependentFailures() {
    RecoveryTest fx;
    const auto second = WideProfile(1, false);
    assert(NT_SUCCESS(second.Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
    fx.FailAssignment();
    fx.result = S_OK;
    fx.Recheck();
    assert(fx.checks == 1 && !fx.automaticProbes);

    // The first report was consumed. Only the second monitor can still justify a switch.
    fx.FailAssignment(fx.secondMonitor);
    fx.onAutoProbe = [](Framework& state) {
        state.secondMonitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, MissingGpu);
        return STATUS_SUCCESS;
    };
    fx.DrainModeWork(fx.device, 1);
    assert(fx.automaticProbes == 1 && SameAdapter(fx.preferredGpu, MissingGpu));
    assert(NT_SUCCESS(second.Disabled().Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckNewFailureDuringProbe(bool anotherMonitor, HRESULT nextResult) {
    RecoveryTest fx;
    const auto second = WideProfile(1, false);
    if (anotherMonitor) assert(NT_SUCCESS(second.Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
    fx.FailAssignment();
    fx.onAutoProbe = [](Framework& state) {
        // The original failure ends before a new assignment fails on the same GPU.
        state.monitor.instance->ObserveRenderLevel(D3D_FEATURE_LEVEL_11_0, MissingGpu);
        auto& test = static_cast<RecoveryTest&>(state);
        test.FailAssignment(state.secondMonitor.instance ? state.secondMonitor : state.monitor);
        return STATUS_SUCCESS;
    };
    fx.Recheck();
    assert(fx.checks == 1 && fx.automaticProbes == 1 && SameAdapter(fx.preferredGpu, MissingGpu));
    assert(fx.monitor.instance->QueryTargets().limit == WideLimit);
    fx.result = nextResult;
    fx.Recheck();
    assert(fx.checks == 2 && !fx.modeEnqueues);
    assert(SameAdapter(fx.preferredGpu, SUCCEEDED(nextResult) ? MissingGpu : LUID{}));
    if (anotherMonitor) assert(NT_SUCCESS(second.Disabled().Send(fx.device, IOCTL_IDD_APPLY_PROFILE)));
}

inline void CheckContinuousFailureDuringProbe() {
    RecoveryTest fx;
    fx.FailAssignment();
    fx.onAutoProbe = [](Framework& state) {
        auto& test = static_cast<RecoveryTest&>(state);
        test.FailAssignment();
        test.FailAssignment();
        return STATUS_SUCCESS;
    };
    fx.Recheck();
    assert(fx.checks == 1 && SameAdapter(fx.preferredGpu, {}));
    fx.Recheck();
    assert(fx.checks == 1 && fx.automaticProbes == 1 && !fx.modeEnqueues);
}

inline void CheckGpuRecovery() {
    for (HRESULT failure : {DXGI_ERROR_NOT_FOUND, DXGI_ERROR_UNSUPPORTED, DXGI_ERROR_DEVICE_REMOVED,
                            DXGI_ERROR_DEVICE_RESET, DXGI_ERROR_DEVICE_HUNG, DXGI_ERROR_DRIVER_INTERNAL_ERROR})
        CheckFailedPreference(failure);
#ifndef RUSTDESK_IDD_DISABLE_GPU_RECOVERY
    for (HRESULT status : {S_OK, DXGI_ERROR_WAS_STILL_DRAWING, E_OUTOFMEMORY, E_FAIL}) {
        RecoveryTest fx;
        fx.result = status;
        fx.FailAssignment();
        fx.Recheck();
        assert(fx.checks == 1 && !fx.automaticProbes && SameAdapter(fx.preferredGpu, MissingGpu));
    }
    CheckRecoveryCancelled();
    CheckChangedPreference();
    CheckRejectedRecovery();
    CheckRepeatedFailures();
    CheckUnassignedBeforeRecovery();
    CheckIndependentFailures();
    CheckContinuousFailureDuringProbe();
    for (bool anotherMonitor : {true, false}) {
        CheckNewFailureDuringProbe(anotherMonitor, S_OK);
        CheckNewFailureDuringProbe(anotherMonitor, DXGI_ERROR_DEVICE_REMOVED);
    }
    CheckRecoveryCompatibility(true);
    CheckRecoveryCompatibility(false);
#endif
}
} // namespace display::test
