#include "Driver.h"
#include "EdidTiming.h"

namespace display {
DISPLAYCONFIG_VIDEO_SIGNAL_INFO Timing(const CtlDisplayMode& mode, bool monitor, const Profile& profile)
{
    auto signal = profile.timings.Signal(mode);
    signal.AdditionalSignalInfo.vSyncFreqDivider = monitor ? 0 : 1;
    signal.AdditionalSignalInfo.videoStandard = 255; // Unspecified video standard.
    signal.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    return signal;
}

IDDCX_MONITOR_MODE Profile::DescribeMode(const CtlDisplayMode& mode) const
{
    IDDCX_MONITOR_MODE result{};
    result.Size = sizeof(result);
    result.Origin = timings.Find(mode) ? IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR : IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    result.MonitorVideoSignalInfo = Timing(mode, true, *this);
    return result;
}

static auto ScanTimingKey(const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& signal)
{
    return std::make_tuple(SignalKey(signal), signal.pixelRate, signal.vSyncFreq.Numerator, signal.vSyncFreq.Denominator);
}

static auto MonitorModeKey(const Profile& profile, const CtlDisplayMode& mode)
{
    const auto description = profile.DescribeMode(mode);
    const auto& signal = description.MonitorVideoSignalInfo;
    return std::make_tuple(description.Origin, ScanTimingKey(signal), signal.videoStandard, signal.scanLineOrdering);
}

static bool SameMonitorDescription(const Profile& a, const Profile& b)
{
    return a.Hdr() == b.Hdr() && std::equal(a.modes.begin(), a.modes.end(), b.modes.begin(), b.modes.end(),
        [&](const auto& x, const auto& y) { return MonitorModeKey(a, x) == MonitorModeKey(b, y); });
}

static void IdentifyEdid(Profile& profile)
{
    // The Windows parser has no connector handle. Give the description a stable serial per monitor.
    UINT serial = 2166136261u;
    const auto* id = reinterpret_cast<const BYTE*>(&profile.header.ContainerId);
    for (size_t i = 0; i < sizeof(GUID); ++i) serial = (serial ^ id[i]) * 16777619u;
    memcpy(profile.edid.data() + 12, &serial, sizeof(serial));
    FixChecksum(profile.edid.data());
}

NTSTATUS GenerateEdid(Profile& p)
{
    p.edid = p.timings.Generate(p.modes, p.Hdr());
    if (p.edid.empty()) return STATUS_NOT_SUPPORTED;
    IdentifyEdid(p);
    const auto status = p.timings.Validate(p.modes);
    if (status == SignalListStatus::Duplicate) return STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET;
    return status == SignalListStatus::Valid ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

NTSTATUS DecodeProfile(const CtlDisplayProfile& request, size_t bytes, Profile& p)
{
    constexpr UINT flags = IDD_PROFILE_ENABLED | IDD_PROFILE_HDR | IDD_PROFILE_CURSOR;
    if (request.Version != IDD_PROFILE_VERSION) return STATUS_REVISION_MISMATCH;
    if (request.ConnectorIndex >= IDD_MAX_CONNECTORS || (request.Flags & ~flags) ||
        IsEqualGUID(request.ContainerId, GUID_NULL) || !PayloadFits(request, bytes))
        return STATUS_INVALID_PARAMETER;
    p.header = request;
    if (!(request.Flags & IDD_PROFILE_ENABLED))
        return request.ModeCount ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
    const auto* modes = reinterpret_cast<const CtlDisplayMode*>(&request + 1);
    p.modes.assign(modes, modes + request.ModeCount);
    if (ValidateModes(p.modes) != ModeListStatus::Valid) return STATUS_INVALID_PARAMETER;
    return GenerateEdid(p);
}

NTSTATUS ValidateModeRequest(const CtlDisplayProfile& request, size_t bytes, const ProfilePtr& current)
{
    if (request.Version != IDD_PROFILE_VERSION) return STATUS_REVISION_MISMATCH;
    if (request.Flags != IDD_PROFILE_ENABLED || !request.ModeCount ||
        IsEqualGUID(request.ContainerId, GUID_NULL) || !PayloadFits(request, bytes)) return STATUS_INVALID_PARAMETER;
    if (!current) return STATUS_NOT_FOUND;
    return IsEqualGUID(current->header.ContainerId, request.ContainerId) ? STATUS_SUCCESS : STATUS_OBJECT_NAME_COLLISION;
}

bool SameModes(const Modes& a, const Modes& b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const CtlDisplayMode& x, const CtlDisplayMode& y) { return ModeKey(x) == ModeKey(y); });
}

bool SameProfile(const Profile& a, const Profile& b)
{
    return a.header.Flags == b.header.Flags && a.edid == b.edid && SameModes(a.modes, b.modes);
}

NTSTATUS DescriptorDirectory::Add(const ProfilePtr& profile, const ProfilePtr& replacing)
{
    std::lock_guard<std::mutex> guard(lock);
    for (const auto& entry : entries) {
        const auto& other = entry.profile;
        if (other == replacing) continue;
        if (IsEqualGUID(other->header.ContainerId, profile->header.ContainerId)) return STATUS_OBJECT_NAME_COLLISION;
        if (other->edid != profile->edid) continue;
        if (!SameMonitorDescription(*other, *profile)) return STATUS_OBJECT_NAME_COLLISION;
    }
    entries.push_back({profile, !replacing});
    return STATUS_SUCCESS;
}

void DescriptorDirectory::SwitchActive(const ProfilePtr& from, const ProfilePtr& to)
{
    std::lock_guard<std::mutex> guard(lock);
    for (auto& entry : entries) {
        if (entry.profile == from) entry.active = false;
        if (entry.profile == to) entry.active = true;
    }
}

void DescriptorDirectory::Remove(const ProfilePtr& profile)
{
    std::lock_guard<std::mutex> guard(lock);
    entries.erase(std::remove_if(entries.begin(), entries.end(),
        [&](const Entry& entry) { return entry.profile == profile; }), entries.end());
}

ProfilePtr DescriptorDirectory::Find(const IDDCX_MONITOR_DESCRIPTION& desc)
{
    if (desc.Type != IDDCX_MONITOR_DESCRIPTION_TYPE_EDID || !desc.DataSize || !desc.pData) return {};
    std::lock_guard<std::mutex> guard(lock);
    for (const auto& entry : entries) {
        const auto& p = entry.profile;
        if (entry.active && p->edid.size() == desc.DataSize && !memcmp(p->edid.data(), desc.pData, desc.DataSize))
            return p;
    }
    return {};
}
} // namespace display
