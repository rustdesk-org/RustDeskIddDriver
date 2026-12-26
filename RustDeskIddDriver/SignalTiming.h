#pragma once

#include "EdidTiming.h"

namespace display {
inline DISPLAYCONFIG_RATIONAL SignalRate(UINT64 numerator, UINT64 denominator)
{
    if (!denominator) return {};
    const auto divisor = Gcd(numerator, denominator);
    const auto n = numerator / divisor, d = denominator / divisor;
    if (n > UINT_MAX || d > UINT_MAX) return {};
    return {static_cast<UINT>(n), static_cast<UINT>(d)};
}

inline DISPLAYCONFIG_RATIONAL OtherBroadcastRate(DISPLAYCONFIG_RATIONAL rate)
{
    if (!rate.Denominator) return {};
    const bool integral = rate.Numerator % rate.Denominator == 0;
    const auto nominal = integral ? SignalRate(rate.Numerator, rate.Denominator) :
        SignalRate(UINT64(rate.Numerator) * NtscDivisor, UINT64(rate.Denominator) * NtscScale);
    if (nominal.Denominator != 1 || nominal.Numerator % DualRateMultiple) return {};
    return integral ? SignalRate(UINT64(nominal.Numerator) * NtscScale, NtscDivisor) : nominal;
}

inline bool HasValidFrequencies(const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& signal)
{
    return signal.pixelRate && signal.hSyncFreq.Numerator && signal.vSyncFreq.Numerator;
}

struct DetailedRaster {
    UINT totalWidth, totalHeight;
    UINT64 clockNumerator;
    UINT clockDenominator = 1;

    UINT64 PixelRate() const { return (clockNumerator + clockDenominator / 2) / clockDenominator; }
    DISPLAYCONFIG_RATIONAL PhysicalRefresh() const {
        return SignalRate(clockNumerator, UINT64(totalWidth) * totalHeight * clockDenominator);
    }
    DISPLAYCONFIG_VIDEO_SIGNAL_INFO Signal(const CtlDisplayMode& mode) const {
        DISPLAYCONFIG_VIDEO_SIGNAL_INFO signal{};
        signal.activeSize = {mode.Width, mode.Height};
        signal.totalSize = {totalWidth, totalHeight};
        signal.pixelRate = PixelRate();
        signal.hSyncFreq = SignalRate(clockNumerator, UINT64(totalWidth) * clockDenominator);
        signal.vSyncFreq = PhysicalRefresh();
        return signal;
    }
};

inline auto SignalKey(const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& s)
{
    // For progressive scan the line frequency and totals determine the physical refresh.
    return std::make_tuple(s.activeSize.cx, s.activeSize.cy, s.totalSize.cx, s.totalSize.cy,
                           s.hSyncFreq.Numerator, s.hSyncFreq.Denominator);
}

inline DISPLAYCONFIG_VIDEO_SIGNAL_INFO GeneratedDriverSignal(const CtlDisplayMode& mode, DISPLAYCONFIG_2DREGION total)
{
    DISPLAYCONFIG_VIDEO_SIGNAL_INFO signal{};
    signal.activeSize = {mode.Width, mode.Height};
    signal.totalSize = UINT64(mode.Numerator) * total.cy <= UINT64(UINT_MAX) * mode.Denominator ? total : signal.activeSize;
    const UINT64 line = UINT64(mode.Numerator) * signal.totalSize.cy;
    signal.hSyncFreq = SignalRate(line, mode.Denominator);
    if (!signal.hSyncFreq.Numerator && line && mode.Denominator) {
        // Windows stores each line-rate field in a DWORD. Retain the requested vertical
        // rate and round the line rate at the finest fixed precision that fits.
        const UINT64 scale = UINT64(UINT_MAX) * mode.Denominator / line;
        if (scale) {
            const UINT64 fraction = ((line % mode.Denominator) * scale + mode.Denominator / 2) / mode.Denominator;
            signal.hSyncFreq = SignalRate((line / mode.Denominator) * scale + fraction, scale);
        }
    }
    signal.vSyncFreq = SignalRate(mode.Numerator, mode.Denominator);
    signal.pixelRate = mode.Denominator ? RoundedEdidClock(mode, signal.totalSize, 1) : 0;
    return signal;
}
} // namespace display
