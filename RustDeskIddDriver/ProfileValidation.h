#pragma once

#include "DisplayProfile.h"
#include <d3d11.h>
#include <algorithm>
#include <limits>
#include <set>
#include <tuple>
#include <vector>

namespace display {
constexpr size_t EdidBlock = 128;
constexpr size_t ExtensionCount = 126;
constexpr size_t EdidChecksum = 127;
constexpr BYTE CtaExtension = 0x02;
constexpr BYTE HdrStaticMetadata = 0x06;
constexpr BYTE PqEotf = 0x04;
constexpr BYTE StaticMetadataType1 = 0x01;

template<class T> inline T Gcd(T a, T b)
{
    while (b) {
        const T next = a % b;
        a = b;
        b = next;
    }
    return a;
}

inline auto ModeKey(const CtlDisplayMode& m) -> std::tuple<UINT, UINT, UINT, UINT>
{
    return std::make_tuple(m.Width, m.Height, m.Numerator, m.Denominator);
}

inline bool Normalize(CtlDisplayMode& m)
{
    if (!m.Width || !m.Height || !m.Numerator || !m.Denominator)
        return false;
    const UINT divisor = Gcd(m.Numerator, m.Denominator);
    m.Numerator /= divisor;
    m.Denominator /= divisor;
    return true;
}

enum class ModeListStatus { Valid, Invalid, TextureTooLarge };

inline ModeListStatus ValidateModes(std::vector<CtlDisplayMode>& modes, bool requireTexture = true)
{
    std::set<decltype(ModeKey(CtlDisplayMode{}))> unique;
    for (auto& mode : modes) {
        if (requireTexture && (mode.Width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
                               mode.Height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION))
            return ModeListStatus::TextureTooLarge;
        if (!Normalize(mode) || !unique.insert(ModeKey(mode)).second) return ModeListStatus::Invalid;
    }
    return modes.empty() ? ModeListStatus::Invalid : ModeListStatus::Valid;
}

inline bool PayloadFits(const CtlDisplayProfile& header, size_t bytes)
{
    if (bytes < sizeof(header) || header.Reserved)
        return false;
    const size_t modes = bytes - sizeof(header);
    return modes % sizeof(CtlDisplayMode) == 0 && modes / sizeof(CtlDisplayMode) == header.ModeCount;
}
} // namespace display
