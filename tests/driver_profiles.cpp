// Offline driver contracts. Build with the Windows SDK and WDK via run-driver-tests.ps1.
#include "../RustDeskIddDriver/Driver.h"
#include "../RustDeskIddApp/ProfileFile.h"
#include "../RustDeskIddApp/ProfileReady.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <sstream>
#include <stdexcept>
extern "C" void CheckControllerCreation();
using namespace display;
void CheckDriverDevice();
static const GUID ScreenId = {0xc26c0a51, 0xa356, 0x4d96, {0xac, 0xd5, 0xdd, 0x62, 0x4a, 0x0a, 0x2b, 0xe9}};
static std::vector<BYTE> Packet(UINT flags, const Modes& modes, UINT connector = 0) {
    return profiles::Packet({{IDD_PROFILE_VERSION, connector, ScreenId, flags}, modes});
}
static NTSTATUS Decode(const std::vector<BYTE>& data, Profile& out) {
    return DecodeProfile(*reinterpret_cast<const CtlDisplayProfile*>(data.data()), data.size(), out);
}

static bool ValidEdid(const std::vector<BYTE>& bytes) {
    constexpr BYTE header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    if (bytes.size() < EdidBlock || !std::equal(std::begin(header), std::end(header), bytes.begin()) ||
        bytes.size() != EdidBlock * (1u + bytes[ExtensionCount])) return false;
    for (size_t offset = 0; offset < bytes.size(); offset += EdidBlock) {
        BYTE sum = 0;
        for (size_t i = 0; i < EdidBlock; ++i) sum += bytes[offset + i];
        if (sum) return false;
    }
    return bytes[18] == 1;
}

static bool HasHdr10(const std::vector<BYTE>& edid) {
    if (edid.size() < 2 * EdidBlock) return false;
    const BYTE* cta = edid.data() + EdidBlock;
    if (cta[0] != CtaExtension || cta[2] > EdidChecksum) return false;
    for (size_t pos = 4; pos < cta[2];) {
        const size_t end = pos + 1 + (cta[pos] & 31);
        if (end > cta[2]) return false;
        if (cta[pos] == 0xe3 && cta[pos + 1] == HdrStaticMetadata)
            return (cta[pos + 2] & PqEotf) && (cta[pos + 3] & StaticMetadataType1);
        pos = end;
    }
    return false;
}

static UINT EdidWord(const BYTE* data) { return data[0] | (UINT(data[1]) << 8); }

static void CheckProfiles() {
    const Modes modes{{3840, 2160, 120, 1}, {1920, 1080, 120000, 2002}};
    auto data = Packet(IDD_PROFILE_ENABLED | IDD_PROFILE_HDR, modes);
    Profile first, second;
    assert(NT_SUCCESS(Decode(data, first)) && ValidEdid(first.edid) && HasHdr10(first.edid));
    assert(SameModes(first.modes, {{3840, 2160, 120, 1}, {1920, 1080, 60000, 1001}}));
    assert(NT_SUCCESS(Decode(data, second)) && SameProfile(first, second));
    auto external = data;
    reinterpret_cast<CtlDisplayProfile*>(external.data())->Reserved = static_cast<UINT>(first.edid.size());
    external.insert(external.end(), first.edid.begin(), first.edid.end());
    assert(Decode(external, second) == STATUS_INVALID_PARAMETER);
    second.modes.pop_back();
    assert(!SameProfile(first, second));
    data.pop_back();
    assert(Decode(data, second) == STATUS_INVALID_PARAMETER);
    assert(Decode(Packet(IDD_PROFILE_ENABLED, {{1, 1, 1, 0}}), second) == STATUS_INVALID_PARAMETER);
    assert(Decode(Packet(IDD_PROFILE_ENABLED, {{1, 1, 1, 1}, {1, 1, 2, 2}}), second) == STATUS_INVALID_PARAMETER);
    constexpr UINT ExpectedConnectors = 4;
    assert(NT_SUCCESS(Decode(Packet(IDD_PROFILE_ENABLED, modes, ExpectedConnectors - 1), second)));
    assert(Decode(Packet(IDD_PROFILE_ENABLED, modes, ExpectedConnectors), second) == STATUS_INVALID_PARAMETER);
    assert(NT_SUCCESS(Decode(Packet(0, {}), second)));
}

static void CheckInteractiveModes() {
    const auto rejects = [](std::istream& stream) {
        try { profiles::ReadInteractiveModes(stream); }
        catch (const std::runtime_error&) { return true; }
        return false;
    };
    std::istringstream input("1280,720,60\n");
    assert(rejects(input) && input.eof());
    input.str("1920, 1080, 60000/1001\r\n1280,720,60\ne\n");
    assert(SameModes(profiles::ReadInteractiveModes(input), {{1920,1080,60000,1001}, {1280,720,60,1}}));
    input.str("1280,720,60\ne\n");
    input.setstate(std::ios::eofbit | std::ios::badbit);
    assert(rejects(input) && input.bad());
    for (const char* tail : {"1920,1080,59.94\ne\n", "1920,1080,60junk\ne\n",
                             "1920,1080,60/0\ne\n", "extra\ne\n"}) {
        std::istringstream invalid(std::string("1280,720,60\n") + tail);
        assert(rejects(invalid));
        assert(invalid.peek() == std::char_traits<char>::eof());
    }
}

static void CheckAdapterRetry() {
    using profiles::RequestResult;
    using profiles::RequestStage;
    const std::array<RequestResult, 3> attempts{{{ERROR_NOT_READY, RequestStage::Submit},
        {ERROR_NOT_FOUND, RequestStage::Reopen}, {ERROR_SUCCESS, RequestStage::Submit}}};
    size_t next = 0;
    ULONGLONG elapsed = 0;
    const auto result = profiles::RequestWhenReady([&] { return attempts.at(next++); },
        [&] { return elapsed; }, [&](DWORD ms) { elapsed += ms; });
    assert(result.error == ERROR_SUCCESS && next == attempts.size());
    assert(elapsed == 2 * profiles::ProfilePollMs);
    assert(!profiles::WaitingForDevice({ERROR_NOT_FOUND, RequestStage::Open}));
    assert(!profiles::WaitingForDevice({ERROR_NOT_FOUND, RequestStage::Submit}));
}

static void CheckRenderLimits() {
    std::array<AdapterMeasurement, 5> gpus{{{S_OK,DXGI_ERROR_DEVICE_REMOVED}, {S_OK,S_FALSE,8192},
        {S_OK,S_OK,4096}, {S_OK,DXGI_ERROR_DEVICE_RESET}, {DXGI_ERROR_NOT_FOUND}}};
    const auto next = [&](UINT index) { return gpus.at(index); };
    UINT limit{};
    assert(CommonRenderLimit(next, limit) == S_OK && limit == 4096);
    gpus[1].status = gpus[2].status = DXGI_ERROR_UNSUPPORTED;
    assert(CommonRenderLimit(next, limit) == DXGI_ERROR_DEVICE_REMOVED);
}

static void CheckPreferredEdid() {
    Profile generated;
    const CtlDisplayMode fractional{1920, 1080, 60000, 1001};
    assert(NT_SUCCESS(Decode(Packet(IDD_PROFILE_ENABLED, {fractional}), generated)));
    const BYTE* dtd = generated.edid.data() + 54;
    const UINT width = dtd[2] | ((dtd[4] & 0xf0) << 4);
    const UINT height = dtd[5] | ((dtd[7] & 0xf0) << 4);
    assert(width == fractional.Width && height == fractional.Height);
    const UINT htotal = width + dtd[3] + ((dtd[4] & 15) << 8);
    const UINT vtotal = height + dtd[6] + ((dtd[7] & 15) << 8);
    const auto signal = Timing(fractional, true, generated);
    assert(signal.AdditionalSignalInfo.vSyncFreqDivider == 0);
    assert(Timing(fractional, false, generated).AdditionalSignalInfo.vSyncFreqDivider == 1);
    assert(signal.totalSize.cx == htotal && signal.totalSize.cy == vtotal);
    assert(!HasHdr10(generated.edid) && signal.pixelRate == UINT64(EdidWord(dtd)) * 10000);
    assert(signal.pixelRate * signal.hSyncFreq.Denominator == UINT64(signal.hSyncFreq.Numerator) * htotal);
    assert(signal.pixelRate * fractional.Denominator == UINT64(htotal) * vtotal * fractional.Numerator);
    const auto firstEdid = generated.edid;
    const CtlDisplayMode high{3840, 2160, 120, 1};
    assert(NT_SUCCESS(Decode(Packet(IDD_PROFILE_ENABLED | IDD_PROFILE_HDR, {high}), generated)));
    assert(ValidEdid(generated.edid) && HasHdr10(generated.edid) && generated.edid != firstEdid);
    const BYTE* cta = generated.edid.data() + EdidBlock;
    assert(cta[0] == CtaExtension && cta[4] == 0x42 && cta[5] == 118 && cta[6] == 1);
    const CtlDisplayMode vga{640,480,60000,1001};
    const CtlDisplayMode driverOnly{2560,1440,144,1};
    const Modes configured{high, vga, fractional, driverOnly};
    assert(NT_SUCCESS(Decode(Packet(IDD_PROFILE_ENABLED, configured), generated)));
    assert(!HasHdr10(generated.edid) && generated.timings.Find(high) && generated.timings.Find(vga));
    assert(generated.timings.Find(fractional) && !generated.timings.Find(driverOnly) && SameModes(generated.modes, configured));
    const BYTE* fallback = generated.edid.data() + 54;
    assert((fallback[2] | ((fallback[4] & 0xf0) << 4)) == fractional.Width);
    for (const auto& mode : Modes{{5120,1440,240,1}, {320,240,1001,1000}, {160,90,1,10}, {1,1,1,1}}) {
        assert(NT_SUCCESS(Decode(Packet(IDD_PROFILE_ENABLED, {mode}), generated)));
        assert(ValidEdid(generated.edid) && generated.edid[ExtensionCount] == (mode.Width > DtdMaxActive));
        const auto signal = Timing(mode, false, generated);
        assert(signal.vSyncFreq.Numerator == mode.Numerator && signal.vSyncFreq.Denominator == mode.Denominator);
        assert(signal.pixelRate * mode.Denominator == UINT64(signal.totalSize.cx) * signal.totalSize.cy * mode.Numerator);
        assert(EdidWord(generated.edid.data() + 54) >= 1000 && bool(generated.timings.Find(mode)) == (mode.Width != 160));
        if (mode.Width == 5120) assert(signal.totalSize.cx == 5200 && signal.totalSize.cy == 1460);
    }
}

static void CheckCursorSetup()
{
    NTSTATUS cursor = STATUS_DEVICE_NOT_READY;
    bool videoStarted = false;
    const auto start = [&] { videoStarted = true; return S_OK; };
    assert(SUCCEEDED(StartMonitorPath(start, [] { return STATUS_NOT_SUPPORTED; }, cursor)));
    assert(videoStarted && cursor == STATUS_NOT_SUPPORTED);
    assert(SUCCEEDED(StartMonitorPath(start, []() -> NTSTATUS { throw std::bad_alloc(); }, cursor)));
    assert(cursor == STATUS_INSUFFICIENT_RESOURCES);
    bool configured = false;
    const auto enable = [&] { configured = true; return STATUS_SUCCESS; };
    assert(FAILED(StartMonitorPath([] { return E_FAIL; }, enable, cursor)) && !configured);
    assert(SUCCEEDED(StartMonitorPath(start, enable, cursor)) && configured && NT_SUCCESS(cursor));
}

static void CheckCursor()
{
    CursorSnapshot cursor;
    cursor.Prepare();
    CursorUpdate update;
    auto input = cursor.Input();
    assert(input.LastShapeId == 0 && input.ShapeBufferSizeInBytes == IDD_CURSOR_BYTES);
    const BYTE shape[] = {0x10, 0x20, 0x30, 0xff};
    memcpy(input.pShapeBuffer, shape, sizeof(shape));
    update.basic.IsCursorVisible = update.basic.IsCursorShapeUpdated = TRUE;
    auto& info = update.basic.CursorShapeInfo;
    info.ShapeId = 3;
    info.Width = info.Height = 1;
    info.Pitch = sizeof(shape);
    info.CursorType = IDDCX_CURSOR_SHAPE_TYPE_MASKED_COLOR;
    update.basic.X = -4;
    update.basic.Y = 7;
    update.positionId = 9;
    update.white = 203;
    assert(NT_SUCCESS(cursor.Accept(update)));
    std::vector<BYTE> bytes(sizeof(CtlCursorState) + sizeof(shape));
    OutputBuffer output{bytes.data(), bytes.size()};
    assert(NT_SUCCESS(cursor.Write({0, 0}, output)) && output.used == bytes.size());
    CtlCursorState header{};
    memcpy(&header, bytes.data(), sizeof(header));
    assert(header.Visible && header.PositionValid && header.PositionId == 9 && header.X == -4 && header.Y == 7);
    assert(header.ShapeUpdated && header.ShapeId == 3 && header.SdrWhiteNits == 203);
    assert(!memcmp(bytes.data() + sizeof(header), shape, sizeof(shape)));
    assert(NT_SUCCESS(cursor.Write({0, 3}, output)) && output.used == sizeof(header));
    output.size = sizeof(header);
    assert(cursor.Write({0, 0}, output) == STATUS_BUFFER_TOO_SMALL);
    update.basic.IsCursorVisible = update.basic.IsCursorShapeUpdated = FALSE;
    assert(NT_SUCCESS(cursor.Accept(update)) && NT_SUCCESS(cursor.Write({0, 0}, output)));
    memcpy(&header, bytes.data(), sizeof(header));
    assert(!header.Visible && !header.ShapeUpdated && !header.PositionValid);
    update.basic.IsCursorVisible = update.basic.IsCursorShapeUpdated = TRUE;
    info.Pitch = 1;
    assert(cursor.Accept(update) == STATUS_DATA_ERROR);
    cursor.Reset();
    assert(cursor.Input().LastShapeId == 0);
}

#if IDDCX_VERSION_MINOR >= 10
static void CheckVersionGate() {
    size_t sizes[IDD_STRUCTURE_TABLE_NUM_ENTRIES]{};
    IddStructures = sizes;
    IddClientVersionHigherThanFramework = TRUE;
    IddFunctionCount = IddCxAdapterDisplayConfigUpdateTableIndex + 1;
    IddStructureCount = INDEX_IDDCX_DISPLAYCONFIGPATH + 1;
    sizes[INDEX_IDD_CX_CLIENT_CONFIG] = offsetof(IDD_CX_CLIENT_CONFIG, EvtIddCxParseMonitorDescription2);
    IDD_CX_CLIENT_CONFIG config;
    IDD_CX_CLIENT_CONFIG_INIT(&config);
    assert(config.Size == sizes[INDEX_IDD_CX_CLIENT_CONFIG] && config.Size < sizeof(config));
    assert(IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorSetupHardwareCursor) && !AdvancedColorAvailable());
    CheckDriverDevice();
    IddFunctionCount = IddFunctionTableNumEntries;
    assert(!AdvancedColorAvailable()); // The old callback structure still excludes advanced color.
    sizes[INDEX_IDD_CX_CLIENT_CONFIG] = sizeof(config);
    assert(AdvancedColorAvailable());
    IddClientVersionHigherThanFramework = FALSE;
    IddStructures = nullptr;
}

static void CheckHdrMetadata() {
    ColorOutput color;
    const CtlDisplayTarget target{};
    const auto read = [&] {
        CtlCaptureColor capture{};
        OutputBuffer buffer{reinterpret_cast<BYTE*>(&capture), sizeof(capture)};
        assert(NT_SUCCESS(color.Read(buffer, &target)) && buffer.used == sizeof(capture));
        return capture;
    };
    const IDDCX_PATH2 path{sizeof(IDDCX_PATH2), nullptr, IDDCX_PATH_FLAGS_ACTIVE, {},
                           {IDDCX_COLOR_SPACE_G2084_P2020, {IDDCX_BITS_PER_COMPONENT_10}}};
    color.Commit(path);
    IDDCX_HDR10_METADATA hdr{};
    hdr.MaxContentLightLevel = 1000;
    IDARG_IN_MONITOR_SET_DEFAULT_HDR_METADATA input{IDDCX_HDRMETADATA_TYPE_HDR10, sizeof(hdr), {&hdr}};
    assert(NT_SUCCESS(color.SetDefault(input)));
    IDDCX_METADATA2 frame{};
    frame.ValidFlags = IDDCX_METADATA2_VALID_FLAGS_HDR10METADATA;
    frame.SdrWhiteLevel = 203;
    frame.SurfaceColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    frame.Hdr10FrameMetaData.NewMetaData.MaxContentLightLevel = 400;
    for (auto type : {IDDCX_HDR10_FRAME_METADATA_TYPE_DEFAULT, IDDCX_HDR10_FRAME_METADATA_TYPE_NEW,
                      IDDCX_HDR10_FRAME_METADATA_TYPE_UNCHANGED, IDDCX_HDR10_FRAME_METADATA_TYPE_DEFAULT}) {
        frame.Hdr10FrameMetaData.Type = type;
        color.Frame(frame);
        const auto capture = read();
        const auto& expected = type == IDDCX_HDR10_FRAME_METADATA_TYPE_DEFAULT ? hdr : frame.Hdr10FrameMetaData.NewMetaData;
        assert(capture.Color.FrameAvailable && capture.Color.HasHdr10Metadata && capture.Color.SdrWhiteNits == 203);
        assert(!memcmp(capture.Color.Hdr10Metadata, &expected, sizeof(expected)));
        if (type == IDDCX_HDR10_FRAME_METADATA_TYPE_NEW) {
            color.Commit(path);
            hdr.MaxContentLightLevel = 2000;
            assert(NT_SUCCESS(color.SetDefault(input)) && read().Generation == capture.Generation);
        }
    }
    const auto previous = read();
    hdr.MaxContentLightLevel = 3000;
    assert(NT_SUCCESS(color.SetDefault(input)));
    frame.Hdr10FrameMetaData.Type = IDDCX_HDR10_FRAME_METADATA_TYPE_UNCHANGED;
    color.Frame(frame);
    const auto unchanged = read();
    assert(unchanged.Generation == previous.Generation);
    assert(!memcmp(unchanged.Color.Hdr10Metadata, previous.Color.Hdr10Metadata, sizeof(hdr)));
    frame.Hdr10FrameMetaData.Type = IDDCX_HDR10_FRAME_METADATA_TYPE_DEFAULT;
    color.Frame(frame);
    assert(!memcmp(read().Color.Hdr10Metadata, &hdr, sizeof(hdr)));
    frame.ValidFlags = IDDCX_METADATA2_VALID_FLAGS_NONE;
    color.Frame(frame);
    assert(!read().Color.HasHdr10Metadata);
    color.ResetFrames();
    assert(!read().Color.FrameAvailable);
}
#endif

int main() {
    for (auto check : {CheckProfiles, CheckInteractiveModes, CheckAdapterRetry, CheckPreferredEdid,
                       CheckControllerCreation, CheckRenderLimits, CheckCursorSetup, CheckCursor,
#if IDDCX_VERSION_MINOR >= 10
                       CheckVersionGate, CheckHdrMetadata,
#endif
                       CheckDriverDevice}) check();
    puts("Driver profile tests passed");
}
