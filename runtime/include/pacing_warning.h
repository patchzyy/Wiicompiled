#pragma once

#include <chrono>
#include <cmath>
#include <cstdint>

namespace settings_overlay {

class PacingWarning {
    using Clock = std::chrono::steady_clock;
    Clock::time_point expires{};
    uint32_t target = 0;
    double refresh = 0;

public:
    bool Visible(uint32_t fps, double hz, bool vsync, bool interpolationInactive, Clock::time_point now) {
        if (vsync || interpolationInactive || !(hz > 0 && fps > hz + 1.0)) {
            target = 0;
            return false;
        }
        if (target != fps || refresh != std::round(hz)) {
            target = fps;
            refresh = std::round(hz);
            expires = now + std::chrono::minutes(1);
        }
        return now < expires;
    }
};

} // namespace settings_overlay
