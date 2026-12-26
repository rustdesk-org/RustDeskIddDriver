#pragma once
#include "ProfileValidation.h"

namespace display {
// The base EDID detailed timing has 12-bit active dimensions and a 16-bit
// clock. Extended timing descriptors have 16-bit dimensions and a 24-bit clock minus one.
constexpr UINT DtdMaxActive = 0xfff;
constexpr UINT DisplayIdMaxActive = 0x10000;
constexpr UINT ClockUnitHz = 10000;
constexpr UINT TypeVIIClockHz = 1000;
constexpr BYTE TypeVIITimingTag = 0x22;
constexpr UINT DisplayIdMaxClock = 0x1000000;
constexpr UINT NtscScale = 1000, NtscDivisor = 1001, DualRateMultiple = 6;

void FixChecksum(BYTE* block);

struct EdidRaster {
    UINT hBlank = 80, vBlank = 20;
    UINT hFront = 8, hSync = 32, vFront = 3, vSync = 5;
    UINT clock = 0; // In the clock units of the selected timing descriptor.
};

inline UINT64 RoundedEdidClock(const CtlDisplayMode& mode, DISPLAYCONFIG_2DREGION total, UINT unitHz)
{
    const UINT64 line = UINT64(mode.Numerator) * total.cy;
    const UINT64 unit = UINT64(mode.Denominator) * unitHz;
    // Split before multiplying by width. The undivided product can exceed 64 bits.
    return (line / unit) * total.cx + ((line % unit) * total.cx + unit / 2) / unit;
}

} // namespace display
