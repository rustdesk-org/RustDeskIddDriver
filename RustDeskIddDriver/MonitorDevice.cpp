#include "Driver.h"
#include <array>
#include "MonitorDevice.tmh"

namespace display {
Device::~Device()
{
    ReleaseAdapter();
}

static NTSTATUS CreateMonitor(IDDCX_ADAPTER adapter, const Profile& profile, IDDCX_MONITOR& handle)
{
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MonitorContext);
    attr.EvtCleanupCallback = [](WDFOBJECT object) { delete GetMonitorContext(object)->instance; };
    IDDCX_MONITOR_INFO info = {};
    info.Size = sizeof(info);
    info.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
    info.MonitorContainerId = profile.header.ContainerId;
    info.ConnectorIndex = profile.header.ConnectorIndex;
    auto& desc = info.MonitorDescription;
    desc.Size = sizeof(desc);
    desc.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    desc.DataSize = static_cast<UINT>(profile.edid.size());
    desc.pData = const_cast<BYTE*>(profile.edid.data());
    IDARG_IN_MONITORCREATE input = {};
    input.ObjectAttributes = &attr;
    input.pMonitorInfo = &info;
    IDARG_OUT_MONITORCREATE result = {};
    NTSTATUS status = IddCxMonitorCreate(adapter, &input, &result);
    if (NT_SUCCESS(status)) handle = result.MonitorObject;
    return status;
}

static TargetModes ProfileTargets(const ProfilePtr& profile)
{
    UINT minimum = UINT_MAX;
    for (const auto& mode : profile->modes) minimum = (std::min)(minimum, (std::max)(mode.Width, mode.Height));
    return {{profile, &profile->modes}, minimum};
}

NTSTATUS Device::Attach(ProfilePtr profile)
{
    for (const auto& slot : slots)
        if (slot.profile && IsEqualGUID(slot.profile->header.ContainerId, profile->header.ContainerId))
            return STATUS_OBJECT_NAME_COLLISION;
    InitialTargets initial{0, ProfileTargets(profile), preferredGpu};
    NTSTATUS status = InitialLimit(initial);
    if (!NT_SUCCESS(status)) return status;
    auto& directory = Descriptors();
    status = directory.Add(profile);
    if (!NT_SUCCESS(status)) return status;
    status = Arrive(profile, GUID_NULL, std::move(initial));
    if (!NT_SUCCESS(status)) directory.Remove(profile);
    return status;
}

NTSTATUS Device::Arrive(const ProfilePtr& profile, const GUID& attachment, InitialTargets initial)
{
    const UINT index = profile->header.ConnectorIndex;
    const UINT limit = initial.limit;
    if (!initial.requested.Fits(limit)) {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "Connector %u has no monitor-compatible target within %u pixels", index, limit);
        return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    }
    std::unique_ptr<Monitor> monitor;
    try {
        monitor = std::make_unique<Monitor>(profile, std::move(initial), GetDeviceContext(device)->modeWork);
    } catch (const std::bad_alloc&) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (monitor->Targets()->size() != monitor->RequestedTargets().modes->size())
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "Connector %u target modes limited to %u pixels per axis", index, limit);
    IDDCX_MONITOR handle{};
    NTSTATUS status = CreateMonitor(adapter, *profile, handle);
    if (NT_SUCCESS(status)) {
        monitor->handle = handle;
        GetMonitorContext(handle)->instance = monitor.release();
        IDARG_OUT_MONITORARRIVAL arrival = {};
        status = IddCxMonitorArrival(handle, &arrival);
        if (NT_SUCCESS(status)) {
            ++arrivals[index];
            slots[index] = {handle, profile, attachment, {arrival.OsAdapterLuid, arrival.OsTargetId}};
            return status;
        }
        WdfObjectDelete(handle);
    }
    return status;
}

NTSTATUS Device::Detach(UINT index)
{
    auto& slot = slots[index];
    if (!slot.handle) return STATUS_NOT_FOUND;
    NTSTATUS status = IddCxMonitorDeparture(slot.handle);
    if (NT_SUCCESS(status)) {
        Descriptors().Remove(slot.profile);
        slot = {};
    }
    return status;
}

NTSTATUS Device::Replace(UINT index, ProfilePtr next)
{
    auto old = slots[index].profile;
    const GUID attachment = slots[index].attachment;
    const auto& monitor = GetMonitor(slots[index].handle);
    auto targets = monitor.PrepareReplacement(ProfileTargets(next), preferredGpu);
    if (!targets.next.limit) {
        const NTSTATUS probe = InitialLimit(targets.next);
        if (!NT_SUCCESS(probe)) return probe;
    }
    if (!targets.next.requested.Fits(targets.next.limit)) return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    auto& directory = Descriptors();
    NTSTATUS status = directory.Add(next, old);
    if (!NT_SUCCESS(status)) return status;
    status = IddCxMonitorDeparture(slots[index].handle);
    if (!NT_SUCCESS(status)) {
        directory.Remove(next);
        return status;
    }
    slots[index] = {};
    directory.SwitchActive(old, next);
    status = Arrive(next, attachment, std::move(targets.next));
    if (NT_SUCCESS(status)) {
        directory.Remove(old);
        return status;
    }
    directory.SwitchActive(next, old);
    directory.Remove(next);
    NTSTATUS rollback = RestoreRenderLimit(targets.previous);
    if (NT_SUCCESS(rollback)) rollback = Arrive(old, attachment, std::move(targets.previous));
    if (!NT_SUCCESS(rollback)) {
        directory.Remove(old);
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "Replace failed %!STATUS!, restoring profile failed %!STATUS!", status, rollback);
        return rollback;
    }
    return status;
}

NTSTATUS Device::Apply(ProfilePtr profile)
{
    const UINT index = profile->header.ConnectorIndex;
    const bool enabled = (profile->header.Flags & IDD_PROFILE_ENABLED) != 0;
    const auto& current = slots[index].profile;
    if (enabled && profile->Hdr() && !AdvancedColorAvailable()) return STATUS_NOT_SUPPORTED;
    if (current && !IsEqualGUID(current->header.ContainerId, profile->header.ContainerId))
        return STATUS_OBJECT_NAME_COLLISION;
    if (!enabled) return current ? Detach(index) : STATUS_SUCCESS;
    if (!current) return Attach(std::move(profile));
    if (SameProfile(*current, *profile))
        return GetMonitor(slots[index].handle).PublishTargets(preferredGpu, probeLimit);
    return Replace(index, std::move(profile));
}

NTSTATUS Device::ChangeModes(UINT index, Modes modes)
{
    const auto& slot = slots[index];
    if (ValidateModes(modes) != ModeListStatus::Valid) return STATUS_INVALID_PARAMETER;
    if (SameModes(slot.profile->modes, modes))
        return GetMonitor(slot.handle).PublishTargets(preferredGpu, probeLimit);

    auto next = std::make_shared<Profile>();
    next->header = slot.profile->header;
    next->header.ModeCount = static_cast<UINT>(modes.size());
    next->modes = std::move(modes);
    const NTSTATUS status = GenerateEdid(*next);
    if (!NT_SUCCESS(status)) return status;
    return Replace(index, std::move(next));
}

struct RenderPreference {
    Monitor* monitors[IDD_MAX_CONNECTORS]{};
    struct Result {
        NTSTATUS status;
        bool changed = false;
    };

    Result Apply(LUID previous, LUID preferred, RenderLimitProbe probe) const {
        const bool automatic = SameAdapter(preferred, {});
        if (automatic) {
            const auto locks = LockAll();
            if (AllAssigned()) return Commit(previous, automatic, 0);
        }
        // A probe can span assignment changes on any connector. Recheck the whole set.
        UINT limit{};
        const NTSTATUS status = probe(preferred, limit);
        const auto locks = LockAll();
        if (!NT_SUCCESS(status) && (!automatic || !AllAssigned())) return {status};
        return Commit(previous, automatic, limit);
    }

private:
    using Locks = std::array<std::unique_lock<std::mutex>, IDD_MAX_CONNECTORS>;
    Locks LockAll() const {
        // Device::controls keeps the slots stable. Take render locks in connector order.
        Locks locks;
        for (UINT i = 0; i < IDD_MAX_CONNECTORS; ++i)
            if (monitors[i]) locks[i] = std::unique_lock<std::mutex>(monitors[i]->renderLock);
        return locks;
    }

    bool AllAssigned() const {
        for (const auto* monitor : monitors)
            if (monitor && !monitor->assigned) return false;
        return true;
    }

    bool AllFit(bool automatic, UINT probedLimit) const {
        for (const auto* monitor : monitors) {
            if (!monitor) continue;
            const UINT limit = automatic && monitor->assigned ? monitor->lastAdapterLimit : probedLimit;
            if (!monitor->RequestedTargets().Fits(limit)) return false;
        }
        return true;
    }

    Result Commit(LUID previous, bool automatic, UINT probedLimit) const {
        if (!AllFit(automatic, probedLimit)) return {STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED};
        // Saving the previous preference for rollback can allocate. Do it before changing limits.
        for (auto* monitor : monitors)
            if (monitor) monitor->RememberAdapter(previous);
        bool changed = false;
        for (auto* monitor : monitors) {
            if (!monitor) continue;
            // A common limit only applies until Windows supplies the actual adapter.
            monitor->pendingPreference = automatic ? 0 : probedLimit;
            const UINT limit = monitor->assigned ? monitor->EffectiveAdapterLimit() : probedLimit;
            if (monitor->ChangeLimit(limit)) changed = true;
        }
        return {STATUS_SUCCESS, changed};
    }
};

NTSTATUS Device::SetGpu(LUID luid)
{
    if (!IDD_IS_FUNCTION_AVAILABLE(IddCxAdapterSetRenderAdapter)) return STATUS_NOT_SUPPORTED;
    if (SameAdapter(luid, preferredGpu)) return STATUS_SUCCESS;
    RenderPreference preference;
    for (UINT i = 0; i < IDD_MAX_CONNECTORS; ++i)
        if (slots[i].handle) preference.monitors[i] = &GetMonitor(slots[i].handle);
    const auto result = preference.Apply(preferredGpu, luid, probeLimit);
    if (!NT_SUCCESS(result.status)) return result.status;
    IDARG_IN_ADAPTERSETRENDERADAPTER input = {};
    input.PreferredRenderAdapter = luid;
    preferredGpu = luid;
    IddCxAdapterSetRenderAdapter(adapter, &input);
    if (result.changed) WdfWorkItemEnqueue(GetDeviceContext(device)->modeWork);
    return STATUS_SUCCESS;
}

static bool RetryRenderUpdate(NTSTATUS status)
{
    return status == STATUS_INSUFFICIENT_RESOURCES || status == STATUS_NO_MEMORY || status == STATUS_DEVICE_BUSY ||
           status == STATUS_DEVICE_NOT_READY || status == STATUS_RETRY || status == STATUS_GRAPHICS_TRY_AGAIN_LATER ||
           status == STATUS_GRAPHICS_TRY_AGAIN_NOW;
}

NTSTATUS Device::RefreshRenderLimit(UINT index)
{
    auto& monitor = GetMonitor(slots[index].handle);
    RenderChange change{};
    if (!monitor.PendingRenderChange(change)) return STATUS_SUCCESS;
    if (monitor.RequestedTargets().Fits(change.limit)) {
        const auto previous = monitor.Targets();
        const NTSTATUS status = monitor.RefreshTargets(change);
        if (NT_SUCCESS(status) && previous != monitor.Targets())
            TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "Connector %u has %u usable targets at %u pixels per axis",
                        index, static_cast<UINT>(monitor.Targets()->size()), change.limit);
        return status;
    }
    // IddCx cannot publish an empty target mode list.
    if (!monitor.BeginWithdrawal(change)) return STATUS_SUCCESS;
    TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "Withdrawing connector %u: no configured mode fits the assigned GPU (%u pixels)", index, change.limit);
    const NTSTATUS status = Detach(index);
    if (!NT_SUCCESS(status)) monitor.CancelWithdrawal();
    return status;
}

void Device::RefreshRenderModes()
{
    std::lock_guard<std::mutex> guard(controls);
    bool retry = false;
    for (UINT i = 0; i < IDD_MAX_CONNECTORS; ++i) {
        if (!slots[i].handle) continue;
        const NTSTATUS status = RefreshRenderLimit(i);
        if (NT_SUCCESS(status)) continue;
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "Updating connector %u render limits failed %!STATUS!", i, status);
        retry = retry || RetryRenderUpdate(status);
    }
    if (retry) {
        constexpr ULONG RetryIntervalMs = 1000;
        WdfTimerStart(GetDeviceContext(device)->modeRetry, WDF_REL_TIMEOUT_IN_MS(RetryIntervalMs));
    }
}
} // namespace display
