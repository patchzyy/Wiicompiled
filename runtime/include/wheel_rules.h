#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>

namespace wheel_ffb {

constexpr int kMaxTrackedAxes = 8;

struct PedalAxes {
    int accelerator;
    int brake;
    std::optional<bool> invertAccelerator = {};
    std::optional<bool> invertBrake = {};
};

inline bool PedalSelectionAmbiguous(PedalAxes axes, const std::array<bool, kMaxTrackedAxes>& available, int count) {
    const int missing = (axes.accelerator < 0) + (axes.brake < 0);
    if (!missing) return false;
    int candidates = 0;
    for (int axis = 0; axis < count; ++axis) {
        if (available[axis] && axis != axes.accelerator && axis != axes.brake) ++candidates;
    }
    return candidates > missing;
}

inline PedalAxes ResolvePedals(PedalAxes axes, const std::array<bool, kMaxTrackedAxes>& available, int count) {
    if (PedalSelectionAmbiguous(axes, available, count)) return axes;
    for (int axis = 0; axis < count; ++axis) {
        if (!available[axis] || axis == axes.accelerator || axis == axes.brake) continue;
        if (axes.accelerator < 0) axes.accelerator = axis;
        else if (axes.brake < 0) axes.brake = axis;
    }
    return axes;
}

inline bool UpdateMagnitude(int current, int target) {
    const int threshold = std::clamp(target / 10, 1, 655);
    return std::abs(target - current) >= threshold;
}

} // namespace wheel_ffb
