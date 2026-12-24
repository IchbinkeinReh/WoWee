#pragma once

#include <cmath>

namespace wowee::addons::threat_text {

/// The number THREAT_TOOLTIP is given: the percentage less a half, stored to
/// an integer by the FPU, which takes a half to the even number
/// - 0 % gives 0, 1 % gives 0 and 3 % gives 2. lround took halves away from
/// zero and wrote "-1%" at no threat.
inline long tooltipPercent(float scaledPercent) {
    const float x = scaledPercent - 0.5f;
    const float down = std::floor(x);
    const float frac = x - down;
    if (frac > 0.5f) return static_cast<long>(down) + 1;
    if (frac < 0.5f) return static_cast<long>(down);
    const long d = static_cast<long>(down);
    return (d % 2 == 0) ? d : d + 1;
}

}  // namespace wowee::addons::threat_text
