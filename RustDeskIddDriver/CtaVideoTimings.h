#pragma once

#include "SignalTiming.h"
#include <map>

namespace display {
// VGA plus CTA formats that need a video code when the base EDID cannot encode their timing.
// Timing data reference: https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/drm_edid.c
struct CtaVideoTiming {
    BYTE vic;
    UINT width, height, totalWidth, totalHeight, refresh, clockKHz;
};

constexpr CtaVideoTiming CtaProgressiveTimings[] = {
    {  1,   640,  480,   800,  525,  60,   25175},
    { 98,  4096, 2160,  5500, 2250,  24,  297000},
    { 99,  4096, 2160,  5280, 2250,  25,  297000},
    {100,  4096, 2160,  4400, 2250,  30,  297000},
    {101,  4096, 2160,  5280, 2250,  50,  594000},
    {102,  4096, 2160,  4400, 2250,  60,  594000},
    {115,  4096, 2160,  5500, 2250,  48,  594000},
    {117,  3840, 2160,  5280, 2250, 100, 1188000},
    {118,  3840, 2160,  4400, 2250, 120, 1188000},
    {121,  5120, 2160,  7500, 2200,  24,  396000},
    {122,  5120, 2160,  7200, 2200,  25,  396000},
    {123,  5120, 2160,  6000, 2200,  30,  396000},
    {124,  5120, 2160,  6250, 2475,  48,  742500},
    {125,  5120, 2160,  6600, 2250,  50,  742500},
    {126,  5120, 2160,  5500, 2250,  60,  742500},
    {127,  5120, 2160,  6600, 2250, 100, 1485000},
    {193,  5120, 2160,  5500, 2250, 120, 1485000},
    {194,  7680, 4320, 11000, 4500,  24, 1188000},
    {195,  7680, 4320, 10800, 4400,  25, 1188000},
    {196,  7680, 4320,  9000, 4400,  30, 1188000},
    {197,  7680, 4320, 11000, 4500,  48, 2376000},
    {198,  7680, 4320, 10800, 4400,  50, 2376000},
    {199,  7680, 4320,  9000, 4400,  60, 2376000},
    {200,  7680, 4320, 10560, 4500, 100, 4752000},
    {201,  7680, 4320,  8800, 4500, 120, 4752000},
    {210, 10240, 4320, 12500, 4950,  24, 1485000},
    {211, 10240, 4320, 13500, 4400,  25, 1485000},
    {212, 10240, 4320, 11000, 4500,  30, 1485000},
    {213, 10240, 4320, 12500, 4950,  48, 2970000},
    {214, 10240, 4320, 13500, 4400,  50, 2970000},
    {215, 10240, 4320, 11000, 4500,  60, 2970000},
    {216, 10240, 4320, 13200, 4500, 100, 5940000},
    {217, 10240, 4320, 11000, 4500, 120, 5940000},
    {218,  4096, 2160,  5280, 2250, 100, 1188000},
    {219,  4096, 2160,  4400, 2250, 120, 1188000},
};

constexpr const CtaVideoTiming& VgaTiming = CtaProgressiveTimings[0];
static_assert(VgaTiming.vic == 1, "CTA VIC 1 supplies the VGA timing");

using NamedRasters = std::map<decltype(ModeKey(CtlDisplayMode{})), DetailedRaster>;

inline void AddNamedRaster(NamedRasters& rasters, const CtlDisplayMode& name, const DetailedRaster& raster)
{
    rasters.emplace(ModeKey(name), raster);
    const auto rate = raster.PhysicalRefresh();
    if (rate.Numerator)
        rasters.emplace(ModeKey({name.Width, name.Height, rate.Numerator, rate.Denominator}), raster);
}

inline DetailedRaster VideoRaster(const CtaVideoTiming& v, bool fractional)
{
    constexpr UINT HzPerKHz = 1000;
    const bool ntscClock = v.height == 240 || v.height == 480;
    const UINT64 base = UINT64(v.clockKHz) * HzPerKHz;
    const UINT64 integral = ntscClock ? ((UINT64(v.clockKHz) * NtscDivisor + NtscScale / 2) / NtscScale) * HzPerKHz : base;
    if (!fractional) return {v.totalWidth, v.totalHeight, integral};
    return {v.totalWidth, v.totalHeight, ntscClock ? base : base * NtscScale, ntscClock ? 1u : NtscDivisor};
}

inline void AddVideoCode(NamedRasters& rasters, const CtaVideoTiming& v)
{
    AddNamedRaster(rasters, {v.width, v.height, v.refresh, 1}, VideoRaster(v, false));
    // CTA defines both rates for formats whose nominal refresh is a multiple of six.
    if (v.refresh % DualRateMultiple == 0)
        AddNamedRaster(rasters, {v.width, v.height, v.refresh * NtscScale, NtscDivisor}, VideoRaster(v, true));
}

} // namespace display
