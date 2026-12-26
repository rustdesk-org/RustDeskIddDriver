#include "driver_framework.h"
#include <cassert>
#include <cstring>

using namespace display;

namespace {
struct IdleChain {
    Microsoft::WRL::Wrappers::Event released;
    UINT attempts = 0;

    static HRESULT Acquire(IDDCX_SWAPCHAIN handle) {
        auto& chain = *reinterpret_cast<IdleChain*>(handle);
        // No surface event arrives between an empty queue and loss of the chain.
        return ++chain.attempts == 1 ? E_PENDING : DXGI_ERROR_ACCESS_LOST;
    }
};
} // namespace

void CheckIdleSwapChain() {
    test::Framework fx;
    test::TestDevice device(fx);
    const test::Packet profile(1);
    assert(NT_SUCCESS(profile.Send(device, IOCTL_IDD_APPLY_PROFILE)));
    auto render = std::make_shared<Microsoft::IndirectDisp::Direct3DDevice>(LUID{});
    assert(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                     D3D11_SDK_VERSION, &render->Device, nullptr, nullptr)));
    IdleChain chain;
    Microsoft::WRL::Wrappers::Event surface;
    surface.Attach(CreateEvent(nullptr, FALSE, FALSE, nullptr));
    chain.released.Attach(CreateEvent(nullptr, TRUE, FALSE, nullptr));
    assert(surface.IsValid() && chain.released.IsValid());
    auto& bind = IddFunctions[IddCxSwapChainSetDeviceTableIndex];
    const auto oldBind = std::exchange(bind, reinterpret_cast<PFN_IDD_CX>(
        +[](PIDD_DRIVER_GLOBALS, IDDCX_SWAPCHAIN, const IDARG_IN_SWAPCHAINSETDEVICE* in) {
            return in->pDevice ? S_OK : E_INVALIDARG;
        }));
#if IDDCX_VERSION_MINOR >= 10
    auto& acquire = IddFunctions[IddCxSwapChainReleaseAndAcquireBuffer2TableIndex];
    const auto oldAcquire = std::exchange(acquire, reinterpret_cast<PFN_IDD_CX>(
        +[](PIDD_DRIVER_GLOBALS, IDDCX_SWAPCHAIN h, const IDARG_IN_RELEASEANDACQUIREBUFFER2*,
            IDARG_OUT_RELEASEANDACQUIREBUFFER2*) { return IdleChain::Acquire(h); }));
#else
    auto& acquire = IddFunctions[IddCxSwapChainReleaseAndAcquireBufferTableIndex];
    const auto oldAcquire = std::exchange(acquire, reinterpret_cast<PFN_IDD_CX>(
        +[](PIDD_DRIVER_GLOBALS, IDDCX_SWAPCHAIN h, IDARG_OUT_RELEASEANDACQUIREBUFFER*) { return IdleChain::Acquire(h); }));
#endif
    fx.wdf[WdfObjectDeleteTableIndex] = reinterpret_cast<WDFFUNC>(+[](PWDF_DRIVER_GLOBALS, WDFOBJECT object) {
        assert(SetEvent(reinterpret_cast<IdleChain*>(object)->released.Get()));
    });
    IDARG_IN_SETSWAPCHAIN input{};
    input.hSwapChain = reinterpret_cast<IDDCX_SWAPCHAIN>(&chain);
    input.hNextSurfaceAvailable = surface.Get();
    {
        SwapChainProcessor worker(input, render, *fx.monitor.instance);
        assert(SUCCEEDED(worker.Start()));
        constexpr DWORD releaseTimeoutMs = 3000;
        assert(WaitForSingleObject(chain.released.Get(), releaseTimeoutMs) == WAIT_OBJECT_0);
    }
    assert(chain.attempts == 2 && !fx.monitor.instance->AssignedLimit());
    bind = oldBind;
    acquire = oldAcquire;
    assert(NT_SUCCESS(profile.Disabled().Send(device, IOCTL_IDD_APPLY_PROFILE)));
}

void CheckSdrFrames() {
    assert(!AdvancedColorAvailable());
    static constexpr UINT frameNumber = 42;
    auto& acquire = IddFunctions[IddCxSwapChainReleaseAndAcquireBufferTableIndex];
    const auto previous = acquire;
    acquire = reinterpret_cast<PFN_IDD_CX>(
        +[](PIDD_DRIVER_GLOBALS, IDDCX_SWAPCHAIN, IDARG_OUT_RELEASEANDACQUIREBUFFER* out) {
            out->MetaData.PresentationFrameNumber = frameNumber;
            return S_OK;
        });
    ColorOutput color;
    const auto available = [&] {
        AcquiredFrame frame;
        assert(color.Acquire(reinterpret_cast<IDDCX_SWAPCHAIN>(&color), frame) == S_OK);
        assert(frame.presentationFrameNumber == frameNumber);
        CtlColorState state{};
        OutputBuffer buffer{reinterpret_cast<BYTE*>(&state), sizeof(state)};
        assert(NT_SUCCESS(color.Read(buffer)));
        return state.FrameAvailable;
    };
    color.Commit(IDD_WIRE_SDR, IDD_WIRE_8BPC);
    assert(available());
    color.Commit(0, 0);
    assert(!available());
    color.Commit(IDD_WIRE_SDR, IDD_WIRE_8BPC);
    assert(available());
    acquire = previous;
}

#if IDDCX_VERSION_MINOR >= 10
namespace {
constexpr USHORT InitialDefault = 1000;
constexpr USHORT UpdatedDefault = 2000;
constexpr USHORT LatestDefault = 3000;
const IDDCX_PATH2 HdrPath{sizeof(IDDCX_PATH2), nullptr, IDDCX_PATH_FLAGS_ACTIVE, {},
                           {IDDCX_COLOR_SPACE_G2084_P2020, {IDDCX_BITS_PER_COMPONENT_10}}};
const IDDCX_PATH2 SdrPath{sizeof(IDDCX_PATH2), nullptr, IDDCX_PATH_FLAGS_ACTIVE, {},
                           {IDDCX_COLOR_SPACE_G22_P709, {IDDCX_BITS_PER_COMPONENT_8}}};

CtlCaptureColor ReadColor(ColorOutput& color) {
    CtlCaptureColor capture{};
    const CtlDisplayTarget target{};
    OutputBuffer buffer{reinterpret_cast<BYTE*>(&capture), sizeof(capture)};
    assert(NT_SUCCESS(color.Read(buffer, &target)) && buffer.used == sizeof(capture));
    CtlColorState direct{};
    OutputBuffer plain{reinterpret_cast<BYTE*>(&direct), sizeof(direct)};
    assert(NT_SUCCESS(color.Read(plain)) && plain.used == sizeof(direct));
    assert(!memcmp(&direct, &capture.Color, sizeof(direct)));
    if (!direct.HasHdr10Metadata) {
        const IDDCX_HDR10_METADATA empty{};
        assert(!memcmp(direct.Hdr10Metadata, &empty, sizeof(empty)));
    }
    return capture;
}

IDDCX_METADATA2 NewHdrFrame() {
    constexpr USHORT ContentLightLevel = 400;
    constexpr UINT SdrWhiteNits = 203;
    IDDCX_METADATA2 frame{};
    frame.ValidFlags = IDDCX_METADATA2_VALID_FLAGS_HDR10METADATA;
    frame.SdrWhiteLevel = SdrWhiteNits;
    frame.SurfaceColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    frame.Hdr10FrameMetaData.Type = IDDCX_HDR10_FRAME_METADATA_TYPE_NEW;
    frame.Hdr10FrameMetaData.NewMetaData.MaxContentLightLevel = ContentLightLevel;
    return frame;
}

void CheckFormatChange() {
    ColorOutput color;
    color.Commit(HdrPath);
    const auto frame = NewHdrFrame();
    color.Frame(frame);
    const auto before = ReadColor(color);
    assert(before.Color.FrameAvailable && before.Color.HasHdr10Metadata);
    assert(before.Color.WireColorSpace == IDD_WIRE_HDR10 && before.Color.WireRgbBits == IDD_WIRE_10BPC);

    color.Commit(SdrPath);
    const auto pending = ReadColor(color);
    assert(pending.Generation > before.Generation);
    assert(pending.Color.WireColorSpace == IDD_WIRE_SDR && pending.Color.WireRgbBits == IDD_WIRE_8BPC);
    assert(!pending.Color.FrameAvailable && !pending.Color.HasHdr10Metadata);

    // Keep the same swap chain. UNCHANGED carries no replacement metadata.
    IDDCX_METADATA2 unchanged{};
    unchanged.ValidFlags = IDDCX_METADATA2_VALID_FLAGS_HDR10METADATA;
    unchanged.Hdr10FrameMetaData.Type = IDDCX_HDR10_FRAME_METADATA_TYPE_UNCHANGED;
    unchanged.SurfaceColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    color.Frame(unchanged);
    const auto next = ReadColor(color);
    assert(next.Generation > pending.Generation && next.Color.FrameAvailable);
    assert(next.Color.ColorSpace == unchanged.SurfaceColorSpace);
    assert(next.Color.HasHdr10Metadata);
    assert(!memcmp(next.Color.Hdr10Metadata, &frame.Hdr10FrameMetaData.NewMetaData, sizeof(next.Color.Hdr10Metadata)));

    color.ResetFrames();
    color.Frame(unchanged);
    const auto restarted = ReadColor(color);
    assert(restarted.Color.FrameAvailable && !restarted.Color.HasHdr10Metadata);

    color.Commit(HdrPath);
    color.Frame(frame);
    const auto active = ReadColor(color);
    const IDDCX_PATH2 inactive{sizeof(IDDCX_PATH2)};
    color.Commit(inactive);
    const auto stopped = ReadColor(color);
    assert(stopped.Generation > active.Generation);
    assert(!stopped.Color.FrameAvailable && !stopped.Color.HasHdr10Metadata);
    color.Commit(inactive);
    assert(ReadColor(color).Generation == stopped.Generation);
    color.Commit(SdrPath);
    assert(ReadColor(color).Generation > stopped.Generation);
    color.Frame(unchanged);
    assert(!ReadColor(color).Color.HasHdr10Metadata);
}

void CheckInactiveFrames() {
    ColorOutput color;
    auto frame = NewHdrFrame();
    const IDDCX_PATH2 inactive{sizeof(IDDCX_PATH2)};
    color.Frame(frame);
    assert(ReadColor(color).Color.HasHdr10Metadata);
    color.Commit(HdrPath);
    color.Frame(frame);
    color.Commit(inactive);
    const auto stopped = ReadColor(color);
    color.Frame(frame);
    const auto late = ReadColor(color);
    assert(!late.Color.FrameAvailable && !late.Color.HasHdr10Metadata);
    assert(late.Generation == stopped.Generation);

    // Reactivate without a second inactive commit or a swap-chain reset.
    color.Commit(SdrPath);
    frame.Hdr10FrameMetaData.Type = IDDCX_HDR10_FRAME_METADATA_TYPE_UNCHANGED;
    frame.SurfaceColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    color.Frame(frame);
    const auto resumed = ReadColor(color);
    assert(resumed.Color.FrameAvailable && !resumed.Color.HasHdr10Metadata);
    color.Commit(inactive);
    color.Frame(NewHdrFrame());
    const auto before = ReadColor(color);
    color.Commit(inactive);
    assert(ReadColor(color).Generation == before.Generation);

    ColorOutput initiallyInactive;
    initiallyInactive.Commit(inactive);
    initiallyInactive.Frame(NewHdrFrame());
    assert(!ReadColor(initiallyInactive).Color.FrameAvailable);
}
} // namespace

void CheckHdrMetadata() {
    CheckFormatChange();
    CheckInactiveFrames();
    ColorOutput color;
    color.Commit(HdrPath);
    IDDCX_HDR10_METADATA hdr{};
    hdr.MaxContentLightLevel = InitialDefault;
    IDARG_IN_MONITOR_SET_DEFAULT_HDR_METADATA input{IDDCX_HDRMETADATA_TYPE_HDR10, sizeof(hdr), {&hdr}};
    assert(NT_SUCCESS(color.SetDefault(input)));
    auto frame = NewHdrFrame();
    for (auto type : {IDDCX_HDR10_FRAME_METADATA_TYPE_DEFAULT, IDDCX_HDR10_FRAME_METADATA_TYPE_NEW,
                      IDDCX_HDR10_FRAME_METADATA_TYPE_UNCHANGED, IDDCX_HDR10_FRAME_METADATA_TYPE_DEFAULT}) {
        frame.Hdr10FrameMetaData.Type = type;
        color.Frame(frame);
        const auto capture = ReadColor(color);
        const auto& expected = type == IDDCX_HDR10_FRAME_METADATA_TYPE_DEFAULT ? hdr : frame.Hdr10FrameMetaData.NewMetaData;
        assert(capture.Color.FrameAvailable && capture.Color.HasHdr10Metadata && capture.Color.SdrWhiteNits == frame.SdrWhiteLevel);
        assert(!memcmp(capture.Color.Hdr10Metadata, &expected, sizeof(expected)));
        if (type == IDDCX_HDR10_FRAME_METADATA_TYPE_NEW) {
            color.Commit(HdrPath);
            hdr.MaxContentLightLevel = UpdatedDefault;
            assert(NT_SUCCESS(color.SetDefault(input)) && ReadColor(color).Generation == capture.Generation);
        }
    }
    const auto previous = ReadColor(color);
    hdr.MaxContentLightLevel = LatestDefault;
    assert(NT_SUCCESS(color.SetDefault(input)));
    frame.Hdr10FrameMetaData.Type = IDDCX_HDR10_FRAME_METADATA_TYPE_UNCHANGED;
    color.Frame(frame);
    const auto unchanged = ReadColor(color);
    assert(unchanged.Generation == previous.Generation);
    assert(!memcmp(unchanged.Color.Hdr10Metadata, previous.Color.Hdr10Metadata, sizeof(hdr)));
    color.Commit(SdrPath);
    color.Frame(frame);
    assert(!memcmp(ReadColor(color).Color.Hdr10Metadata, previous.Color.Hdr10Metadata, sizeof(hdr)));
    frame.Hdr10FrameMetaData.Type = IDDCX_HDR10_FRAME_METADATA_TYPE_DEFAULT;
    color.Frame(frame);
    assert(!memcmp(ReadColor(color).Color.Hdr10Metadata, &hdr, sizeof(hdr)));
    frame.ValidFlags = IDDCX_METADATA2_VALID_FLAGS_NONE;
    color.Frame(frame);
    assert(!ReadColor(color).Color.HasHdr10Metadata);
    frame.ValidFlags = IDDCX_METADATA2_VALID_FLAGS_HDR10METADATA;
    frame.Hdr10FrameMetaData.Type = IDDCX_HDR10_FRAME_METADATA_TYPE_UNCHANGED;
    color.Frame(frame);
    assert(!ReadColor(color).Color.HasHdr10Metadata);
    color.ResetFrames();
    assert(!ReadColor(color).Color.FrameAvailable);
}
#endif
