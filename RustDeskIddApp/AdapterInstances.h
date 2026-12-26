#pragma once

#include "IddController.h"
#include "ProfileReady.h"
#include <wrl/wrappers/corewrappers.h>
#include <memory>
#include <string>
#include <utility>
#include <system_error>

namespace profiles {
using InterfaceSet = std::unique_ptr<void, decltype(&SetupDiDestroyDeviceInfoList)>;

inline InterfaceSet DisplayInterfaces()
{
    const auto set = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_IDD_DRIVER_DEVICE, nullptr, nullptr,
                                          DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        throw std::system_error(GetLastError(), std::system_category(), "Enumerate display interfaces");
    return {set, SetupDiDestroyDeviceInfoList};
}

inline DWORD ReadAdapterInstance(HDEVINFO set, DWORD index, WCHAR (&id)[MAX_DEVICE_ID_LEN])
{
    SP_DEVICE_INTERFACE_DATA entry{sizeof(entry)};
    if (!SetupDiEnumDeviceInterfaces(set, nullptr, &GUID_DEVINTERFACE_IDD_DRIVER_DEVICE, index, &entry))
        return GetLastError();
    SP_DEVINFO_DATA device{sizeof(device)};
    DWORD required{};
    // The sizing call also returns the devnode that owns this exact interface.
    if (!SetupDiGetDeviceInterfaceDetailW(set, &entry, nullptr, 0, &required, &device)) {
        const DWORD error = GetLastError();
        if (error != ERROR_INSUFFICIENT_BUFFER) return error;
    }
    return SetupDiGetDeviceInstanceIdW(set, &device, id, ARRAYSIZE(id), nullptr) ? ERROR_SUCCESS : GetLastError();
}

template<class Visit> void VisitAdapterInstances(HDEVINFO set, Visit visit)
{
    for (DWORD index = 0;; ++index) {
        WCHAR id[MAX_DEVICE_ID_LEN]{};
        const DWORD error = ReadAdapterInstance(set, index, id);
        if (error == ERROR_NO_MORE_ITEMS) return;
        if (InterfaceWasRemoved(error)) continue;
        if (error) throw std::system_error(error, std::system_category(), "Read virtual adapter instance ID");
        if (!visit(index, id)) return;
    }
}

struct AdapterInstance {
    DWORD index{};
    std::wstring id;
};

template<class Enumerate> AdapterInstance SelectAdapter(const wchar_t* wanted, Enumerate enumerate)
{
    AdapterInstance selected;
    enumerate([&](DWORD index, const wchar_t* id) {
        if (wanted && CompareStringOrdinal(wanted, -1, id, -1, TRUE) != CSTR_EQUAL) return true;
        if (!selected.id.empty()) throw std::system_error(ERROR_DUP_NAME, std::system_category(),
            "Multiple virtual adapters. Use adapter list and specify --adapter INSTANCE_ID");
        selected = {index, id};
        return wanted == nullptr;
    });
    if (selected.id.empty()) throw std::system_error(wanted ? ERROR_NOT_FOUND : ERROR_NO_MORE_ITEMS,
        std::system_category(), "Find virtual adapter instance");
    return selected;
}

struct OpenedAdapter {
    Microsoft::WRL::Wrappers::FileHandle handle;
    std::wstring id;
};

inline OpenedAdapter OpenAdapter(const wchar_t* wanted)
{
    const auto set = DisplayInterfaces();
    auto selected = SelectAdapter(wanted, [&](auto visit) { VisitAdapterInstances(set.get(), visit); });
    SP_DEVICE_INTERFACE_DATA entry{sizeof(entry)};
    if (!SetupDiEnumDeviceInterfaces(set.get(), nullptr, &GUID_DEVINTERFACE_IDD_DRIVER_DEVICE, selected.index, &entry))
        throw std::system_error(GetLastError(), std::system_category(), "Find selected display interface");
    HANDLE handle = INVALID_HANDLE_VALUE;
    const DWORD error = OpenDisplayInterface(set.get(), &entry, &handle);
    if (error) throw std::system_error(error, std::system_category(), "Open selected display interface");
    return {Microsoft::WRL::Wrappers::FileHandle(handle), std::move(selected.id)};
}
} // namespace profiles
