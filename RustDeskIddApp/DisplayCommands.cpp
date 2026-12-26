#include "ProfileFile.h"
#include "DisplayCommands.h"
#include "AdapterInstances.h"
#include "IddController.h"
#include <shlobj.h>
#include <iostream>
#include <stdexcept>
#include <system_error>
#include <set>
#include <tuple>

namespace commands {
static DWORD DisconnectObserved(HANDLE device, const CtlDisplayProfile& profile)
{
    CtlConnectorState current{};
    CtlProfileDisconnect expected{{profile.ConnectorIndex, profile.ContainerId}, 0};
    DWORD used = 0;
    if (DeviceIoControl(device, IOCTL_IDD_QUERY_CONNECTOR, &expected.Monitor.ConnectorIndex, sizeof(expected.Monitor.ConnectorIndex),
                        &current, sizeof(current), &used, nullptr)) {
        if (used != sizeof(current)) return ERROR_INVALID_DATA;
        if (!IsEqualGUID(current.ContainerId, profile.ContainerId)) return ERROR_ALREADY_EXISTS;
        expected.Arrival = current.Arrival;
    } else {
        const DWORD error = GetLastError();
        if (error != ERROR_NOT_FOUND) return error;
    }
    return DeviceIoControl(device, IOCTL_IDD_DISCONNECT_PROFILE, &expected, sizeof(expected),
                           nullptr, 0, &used, nullptr) ? ERROR_SUCCESS : GetLastError();
}

struct IoResult { DWORD error, used; };

static IoResult Send(HANDLE device, const DriverRequest& request, IoBuffer output = {})
{
    if (request.code == IOCTL_IDD_APPLY_PROFILE) {
        const auto& profile = *static_cast<const CtlDisplayProfile*>(request.input.data);
        if (!(profile.Flags & IDD_PROFILE_ENABLED)) return {DisconnectObserved(device, profile), 0};
    }
    DWORD used{};
    const DWORD error = request.Send([&](IoBuffer input) -> DWORD {
        return DeviceIoControl(device, request.code, input.data, input.bytes, output.data, output.bytes, &used, nullptr) ?
            ERROR_SUCCESS : GetLastError();
    });
    return {error, used};
}

template<class Operation> DWORD WithAdapter(const wchar_t* wanted, bool wait, Operation run)
{
    using profiles::RequestStage;
    std::wstring selected;
    DWORD used{};
    const auto attempt = [&]() -> profiles::RequestResult {
        profiles::OpenedAdapter device;
        try {
            device = profiles::OpenAdapter(selected.empty() ? wanted : selected.c_str());
        } catch (const std::system_error& error) {
            const profiles::RequestResult failed{static_cast<DWORD>(error.code().value()),
                selected.empty() ? RequestStage::Open : RequestStage::Reopen};
            if (profiles::WaitingForDevice(failed)) return failed;
            throw;
        }
        // Pin retries to the first interface we successfully opened.
        selected = std::move(device.id);
        const auto result = run(device.handle.Get(), selected);
        used = result.used;
        return {result.error, RequestStage::Submit};
    };
    const auto result = wait ? profiles::RequestWhenReady(attempt, GetTickCount64, Sleep) : attempt();
    if (result.error) {
        const bool submitted = result.stage == RequestStage::Submit;
        std::string operation = submitted ? "Display driver request" : "Open display interface";
        if (submitted && result.error == static_cast<DWORD>(ERROR_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED))
            operation = "No configured target mode fits the render GPU texture dimensions";
        if (submitted && result.error == ERROR_ALREADY_EXISTS)
            operation = "Connector or monitor ID is already in use on the virtual display driver";
        throw std::system_error(result.error, std::system_category(), operation + " (Win32 " + std::to_string(result.error) + ")");
    }
    return used;
}

DWORD Control(const DriverRequest& request, IoBuffer output)
{
    const bool wait = request.code == IOCTL_IDD_APPLY_PROFILE || request.code == IOCTL_IDD_SESSION_PROFILE;
    return WithAdapter(request.adapterId, wait, [&](HANDLE device, const std::wstring&) {
        return Send(device, request, output);
    });
}

UINT Index(const wchar_t* text)
{
    std::string digits;
    for (const wchar_t* p = text; *p; ++p) {
        if (*p < L'0' || *p > L'9') throw std::runtime_error("Expected a decimal index");
        digits.push_back(static_cast<char>(*p));
    }
    return profiles::Number(digits);
}
} // namespace commands

namespace {
using commands::Control;
using commands::Index;

commands::IoResult SendProfile(HANDLE device, const profiles::File& file, const GUID* attachment)
{
    const DWORD code = attachment ? IOCTL_IDD_SESSION_PROFILE : IOCTL_IDD_APPLY_PROFILE;
    auto packet = profiles::Packet(file, attachment);
    commands::DriverRequest request{code, {packet.data(), static_cast<DWORD>(packet.size())}};
    constexpr UINT enabledHdr = IDD_PROFILE_ENABLED | IDD_PROFILE_HDR;
    std::vector<BYTE> sdr;
    if (file.automaticHdr && (file.header.Flags & enabledHdr) == enabledHdr) {
        sdr = profiles::Packet(file, attachment, true);
        request.sdrInput = {sdr.data(), static_cast<DWORD>(sdr.size())};
    }
    return commands::Send(device, request);
}

void ProfileCommand(int argc, wchar_t** argv, const wchar_t* adapter)
{
    const std::wstring action = argv[2];
    if (adapter && action != L"apply") throw std::runtime_error("--adapter applies to profile apply");
    if (argc == 5 && action == L"init") {
        profiles::Create(argv[3], Index(argv[4]));
        return;
    }
    if (argc != 4 || (action != L"validate" && action != L"apply"))
        throw std::runtime_error("Use profile init FILE CONNECTOR, profile validate FILE or profile apply FILE [--adapter INSTANCE_ID]");
    const auto file = profiles::Load(argv[3]);
    if (action == L"apply") {
        commands::WithAdapter(adapter, true, [&](HANDLE device, const std::wstring&) { return SendProfile(device, file, nullptr); });
    } else profiles::ValidateTimings(file);
    const bool enabled = (file.header.Flags & IDD_PROFILE_ENABLED) != 0;
    std::cout << "Connector " << file.header.ConnectorIndex << "  " << (enabled ? "enabled" : "disabled");
    if (action == L"validate" && enabled) {
        const auto hdr = file.automaticHdr ? "auto" : (file.header.Flags & IDD_PROFILE_HDR ? "1" : "0");
        std::cout << "  hdr=" << hdr << " cursor=" << bool(file.header.Flags & IDD_PROFILE_CURSOR);
    }
    std::cout << "\n";
    if (action == L"apply" && enabled)
        std::cout << "Configured modes (available Windows modes depend on the render GPU)\n";
    for (const auto& m : file.modes)
        std::cout << m.Width << "x" << m.Height << "@" << m.Numerator << "/" << m.Denominator << "\n";
}

std::vector<DISPLAYCONFIG_PATH_INFO> ActivePaths()
{
    constexpr UINT32 flags = QDC_ONLY_ACTIVE_PATHS;
    for (;;) {
        UINT32 pathCount{}, modeCount{};
        LONG status = GetDisplayConfigBufferSizes(flags, &pathCount, &modeCount);
        if (status != ERROR_SUCCESS) throw std::system_error(status, std::system_category(), "Measure active display paths");
        if (!pathCount) return {};
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        status = QueryDisplayConfig(flags, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (status == ERROR_INSUFFICIENT_BUFFER) continue;
        if (status != ERROR_SUCCESS) throw std::system_error(status, std::system_category(), "Read active display paths");
        paths.resize(pathCount);
        return paths;
    }
}
bool SameAdapter(LUID a, LUID b)
{
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

DISPLAYCONFIG_SOURCE_DEVICE_NAME ProfileSource(CtlMonitorIdentity identity, const wchar_t* adapter)
{
    CtlCaptureColor state{};
    if (Control({IOCTL_IDD_QUERY_COLOR, {&identity, sizeof(identity)}, adapter}, {&state, sizeof(state)}) != sizeof(state))
        throw std::runtime_error("Incomplete display target response");
    for (const auto& path : ActivePaths()) {
        if (!SameAdapter(path.targetInfo.adapterId, state.Target.AdapterLuid) || path.targetInfo.id != state.Target.TargetId) continue;
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name), path.sourceInfo.adapterId, path.sourceInfo.id};
        const LONG status = DisplayConfigGetDeviceInfo(&name.header);
        if (status != ERROR_SUCCESS) throw std::system_error(status, std::system_category(), "Read Windows display source name");
        return name;
    }
    throw std::runtime_error("The Windows display target has no active desktop monitor");
}

void ModeCommand(const wchar_t* path, const wchar_t* adapter)
{
    const auto identity = profiles::LoadIdentity(path);
    const auto source = ProfileSource(identity, adapter);
    std::set<std::tuple<DWORD, DWORD, DWORD>> modes;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    for (DWORD i = 0; EnumDisplaySettingsExW(source.viewGdiDeviceName, i, &mode, 0); ++i)
        modes.emplace(mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency);
    if (modes.empty()) throw std::runtime_error("Windows returned no display modes for the named monitor");
    const auto current = ProfileSource(identity, adapter);
    if (source.header.id != current.header.id || !SameAdapter(source.header.adapterId, current.header.adapterId) ||
        _wcsicmp(source.viewGdiDeviceName, current.viewGdiDeviceName))
        throw std::runtime_error("The Windows display source changed during mode enumeration");
    for (const auto& [width, height, hz] : modes)
        std::cout << width << "x" << height << "@" << hz << "\n";
}

profiles::File InteractiveProfile(const std::wstring& adapter, UINT connector, WCHAR* created)
{
    if (created && CompareStringOrdinal(created, -1, adapter.c_str(), -1, TRUE) != CSTR_EQUAL) {
        DEVINST node;
        const CONFIGRET status = CM_Locate_DevNodeW(&node, created, CM_LOCATE_DEVNODE_NORMAL);
        if (status == CR_SUCCESS) throw std::runtime_error("Only a different adapter is ready. If 'adapter list' shows "
            "both adapters, select the new one in another window with --adapter INSTANCE_ID.");
        if (status != CR_NO_SUCH_DEVNODE)
            throw std::runtime_error("Cannot check the new adapter (CONFIGRET " + std::to_string(status) + ")");
    }
    PWSTR raw{};
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw);
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(raw, CoTaskMemFree);
    if (FAILED(hr)) throw std::system_error(hr, std::system_category(), "Locate profile directory");
    const auto path = std::filesystem::path(owned.get()) / L"RustDeskIddApp" / profiles::ConnectorFile(adapter, connector);
    std::filesystem::create_directories(path.parent_path());
    if (!std::filesystem::exists(path)) profiles::Create(path, connector);
    commands::PrintProfilePath(path);
    auto file = profiles::Load(path);
    if (file.header.ConnectorIndex != connector) throw std::runtime_error("Profile connector does not match its slot");
    if (!(file.header.Flags & IDD_PROFILE_ENABLED)) throw std::runtime_error("Profile is disabled");
    return file;
}
} // namespace

extern "C" BOOL PlugInProfile(UINT connector, AdapterSelection adapter, SessionMonitor* added)
{
    try {
        SessionMonitor monitor{};
        const HRESULT hr = CoCreateGuid(&monitor.AttachmentId);
        if (FAILED(hr)) throw std::system_error(hr, std::system_category(), "Create attachment ID");
        profiles::File file;
        commands::WithAdapter(adapter.requested, true, [&](HANDLE device, const std::wstring& id) {
            if (!monitor.AdapterId[0]) {
                file = InteractiveProfile(id, connector, adapter.created);
                monitor.Display = {connector, file.header.ContainerId};
                wcscpy_s(monitor.AdapterId, id.c_str());
            }
            return SendProfile(device, file, &monitor.AttachmentId);
        });
        *added = monitor;
        return TRUE;
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n";
        return FALSE;
    }
}

extern "C" DWORD DisconnectProfile(const SessionMonitor* monitor)
{
    try {
        CtlSessionProfile request{monitor->AttachmentId,
            {IDD_PROFILE_VERSION, monitor->Display.ConnectorIndex, monitor->Display.ContainerId}};
        Control({IOCTL_IDD_SESSION_PROFILE, {&request, sizeof(request)}, monitor->AdapterId});
        return ERROR_SUCCESS;
    } catch (const std::system_error& error) {
        return static_cast<DWORD>(error.code().value());
    } catch (const std::bad_alloc&) {
        return ERROR_OUTOFMEMORY;
    }
}

extern "C" BOOL UpdateProfileModes(const SessionMonitor* monitor)
{
    try {
        std::cout << "Enter WIDTH,HEIGHT,HZ, for example 1920,1080,60 or 1920,1080,60000/1001.\n"
                  << "Enter e to finish or enter " << profiles::MaxInteractiveModes << " modes.\n";
        profiles::File file;
        file.header.ConnectorIndex = monitor->Display.ConnectorIndex;
        file.header.ContainerId = monitor->Display.ContainerId;
        file.modes = profiles::ReadInteractiveModes(std::cin);
        auto packet = profiles::Packet(file, &monitor->AttachmentId);
        Control({IOCTL_IDD_SESSION_MODES, {packet.data(), static_cast<DWORD>(packet.size())}, monitor->AdapterId});
        return TRUE;
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n";
        return FALSE;
    }
}

extern "C" int RunDisplayCommand(int argc, wchar_t** argv, const wchar_t* adapter)
{
    try {
        const std::wstring group = argv[1];
        if (group == L"profile" && argc >= 4) ProfileCommand(argc, argv, adapter);
        else if (group == L"modes" && argc == 3) ModeCommand(argv[2], adapter);
        else if (group == L"gpu" && argc >= 3) commands::GpuCommand(argc, argv, adapter);
        else if (group == L"adapter" && argc == 3 && std::wstring(argv[2]) == L"list" && !adapter)
            profiles::VisitAdapterInstances(profiles::DisplayInterfaces().get(), [](DWORD, const wchar_t* id) {
                std::wcout << id << L"\n";
                return true;
            });
        else if (group == L"cursor" || group == L"color") commands::OutputCommand(argc, argv, adapter);
        else throw std::runtime_error("Use profile init|validate|apply, modes PROFILE, adapter list, gpu list|set, cursor or color CONNECTOR|--profile FILE");
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n";
        return EXIT_FAILURE;
    }
}
