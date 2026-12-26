#pragma once

#include "driver_framework.h"

namespace display::test {
struct CursorChain : Framework {
    enum class Exit { DuringSetup, DuringQuery, Unassign };
    static constexpr DWORD TimeoutMs = 3000;
    Microsoft::WRL::Wrappers::Event surface, ready, cursorCall, losing, deleted;
    Exit exitAt = Exit::DuringSetup;
    PFN_IDD_CX saved[IddFunctionTableNumEntries]{};

    static HRESULT Acquire(IDDCX_SWAPCHAIN handle) {
        auto& chain = *reinterpret_cast<CursorChain*>(handle);
        assert(SetEvent(chain.ready.Get()));
        if (chain.exitAt == Exit::Unassign) return E_PENDING;
        assert(WaitForSingleObject(chain.cursorCall.Get(), TimeoutMs) == WAIT_OBJECT_0);
        assert(SetEvent(chain.losing.Get()));
        return DXGI_ERROR_ACCESS_LOST;
    }

    void CheckCursorCall(Exit point) {
        if (exitAt != point) return;
        assert(SetEvent(cursorCall.Get()));
        assert(WaitForSingleObject(losing.Get(), TimeoutMs) == WAIT_OBJECT_0);
        // The worker must wait for this cursor callback before deleting the chain.
        constexpr DWORD observationMs = 200;
        assert(WaitForSingleObject(deleted.Get(), observationMs) == WAIT_TIMEOUT);
    }

    template<class Cursor>
    static LONG NTAPI Query(PIDD_DRIVER_GLOBALS id, IDDCX_MONITOR, const IDARG_IN_QUERY_HWCURSOR*, Cursor* out) {
        static_cast<CursorChain&>(Get(id)).CheckCursorCall(Exit::DuringQuery);
        *out = {};
        return S_OK;
    }

    CursorChain() {
        for (auto event : {&surface, &ready, &cursorCall, &losing, &deleted}) {
            event->Attach(CreateEvent(nullptr, TRUE, FALSE, nullptr));
            assert(event->IsValid());
        }
        std::copy_n(IddFunctions, IddFunctionTableNumEntries, saved);
        wdf[WdfObjectDeleteTableIndex] = reinterpret_cast<WDFFUNC>(+[](PWDF_DRIVER_GLOBALS, WDFOBJECT object) {
            assert(SetEvent(reinterpret_cast<CursorChain*>(object)->deleted.Get()));
        });
        IddFunctions[IddCxSwapChainSetDeviceTableIndex] = reinterpret_cast<PFN_IDD_CX>(
            +[](PIDD_DRIVER_GLOBALS, IDDCX_SWAPCHAIN, const IDARG_IN_SWAPCHAINSETDEVICE* in) {
                return in->pDevice ? S_OK : E_INVALIDARG;
            });
        IddFunctions[IddCxMonitorSetupHardwareCursorTableIndex] = reinterpret_cast<PFN_IDD_CX>(
            +[](PIDD_DRIVER_GLOBALS id, IDDCX_MONITOR, const IDARG_IN_SETUP_HWCURSOR* in) {
                static_cast<CursorChain&>(Get(id)).CheckCursorCall(Exit::DuringSetup);
                return in->hNewCursorDataAvailable ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
            });
#if IDDCX_VERSION_MINOR >= 10
        IddFunctions[IddCxMonitorQueryHardwareCursor3TableIndex] = reinterpret_cast<PFN_IDD_CX>(Query<IDARG_OUT_QUERY_HWCURSOR3>);
        IddFunctions[IddCxSwapChainReleaseAndAcquireBuffer2TableIndex] = reinterpret_cast<PFN_IDD_CX>(
            +[](PIDD_DRIVER_GLOBALS, IDDCX_SWAPCHAIN h, const IDARG_IN_RELEASEANDACQUIREBUFFER2*,
                IDARG_OUT_RELEASEANDACQUIREBUFFER2*) { return Acquire(h); });
#else
        IddFunctions[IddCxMonitorQueryHardwareCursorTableIndex] = reinterpret_cast<PFN_IDD_CX>(Query<IDARG_OUT_QUERY_HWCURSOR>);
        IddFunctions[IddCxSwapChainReleaseAndAcquireBufferTableIndex] = reinterpret_cast<PFN_IDD_CX>(
            +[](PIDD_DRIVER_GLOBALS, IDDCX_SWAPCHAIN h, IDARG_OUT_RELEASEANDACQUIREBUFFER*) { return Acquire(h); });
#endif
    }

    ~CursorChain() { std::copy_n(saved, IddFunctionTableNumEntries, IddFunctions); }
};

inline void CheckCursorTeardown() {
    CursorChain chain;
    TestDevice device(chain);
    Packet profile(1);
    profile.header.Profile.Flags |= IDD_PROFILE_CURSOR;
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter> warp;
    DXGI_ADAPTER_DESC desc{};
    assert(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    assert(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))));
    assert(SUCCEEDED(warp->GetDesc(&desc)));
    IDARG_IN_SETSWAPCHAIN input{};
    input.RenderAdapterLuid = desc.AdapterLuid;
    input.hSwapChain = reinterpret_cast<IDDCX_SWAPCHAIN>(&chain);
    input.hNextSurfaceAvailable = chain.surface.Get();
    auto& monitor = *chain.monitor.instance;
    const CtlCursorQuery query{};
    CtlCursorState state{};
    OutputBuffer out{reinterpret_cast<BYTE*>(&state), sizeof(state)};
    const auto read = [&] { return device.Control(IOCTL_IDD_QUERY_CURSOR, {&query, sizeof(query)}, out); };
    using Exit = CursorChain::Exit;
    for (auto point : {Exit::DuringSetup, Exit::DuringQuery, Exit::Unassign}) {
        chain.exitAt = point;
        assert(NT_SUCCESS(monitor.Assign(input)));
        assert(WaitForSingleObject(chain.ready.Get(), chain.TimeoutMs) == WAIT_OBJECT_0);
        if (point == Exit::DuringQuery) assert(NT_SUCCESS(read()) && out.used == sizeof(state));
        if (point != Exit::Unassign) {
            assert(WaitForSingleObject(chain.deleted.Get(), chain.TimeoutMs) == WAIT_OBJECT_0);
            assert(read() == STATUS_DEVICE_NOT_READY);
        }
        // Unassign joins the worker under pathLock before the next assignment.
        monitor.Unassign();
        assert(WaitForSingleObject(chain.deleted.Get(), 0) == WAIT_OBJECT_0);
        assert(read() == STATUS_DEVICE_NOT_READY);
        for (auto event : {&chain.ready, &chain.cursorCall, &chain.losing, &chain.deleted})
            assert(ResetEvent(event->Get()));
    }
    assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}
} // namespace display::test
