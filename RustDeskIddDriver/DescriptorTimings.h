#pragma once

#include "SignalTiming.h"
#include <map>

namespace display {
enum class SignalListStatus { Valid, InvalidFrequency, Duplicate };

class DescriptorTimings {
public:
    std::vector<BYTE> Generate(const std::vector<CtlDisplayMode>& modes, bool hdr);

    const DetailedRaster* Find(const CtlDisplayMode& mode) const { return FindNamed(videoModes, mode); }

    DISPLAYCONFIG_VIDEO_SIGNAL_INFO Signal(const CtlDisplayMode& mode) const
    {
        if (const auto* prepared = FindNamed(driverModes, mode)) return *prepared;
        if (const auto* described = Find(mode)) return described->Signal(mode);
        return {};
    }

    SignalListStatus Validate(const std::vector<CtlDisplayMode>& modes) const
    {
        std::set<decltype(SignalKey({}))> unique;
        for (const auto& mode : modes) {
            const auto signal = Signal(mode);
            if (!HasValidFrequencies(signal)) return SignalListStatus::InvalidFrequency;
            if (!unique.insert(SignalKey(signal)).second) return SignalListStatus::Duplicate;
        }
        return SignalListStatus::Valid;
    }

private:
    template<class Map> static const typename Map::mapped_type* FindNamed(const Map& rasters, CtlDisplayMode mode)
    {
        if (rasters.empty() || !Normalize(mode)) return nullptr;
        const auto it = rasters.find(ModeKey(mode));
        return it == rasters.end() ? nullptr : &it->second;
    }

    using Key = decltype(ModeKey(CtlDisplayMode{}));
    std::map<Key, DetailedRaster> videoModes;
    std::map<Key, DISPLAYCONFIG_VIDEO_SIGNAL_INFO> driverModes;
};
} // namespace display
