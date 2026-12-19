#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>

namespace wheel_ffb {

constexpr int kMaxTrackedAxes = 8;

struct PedalAxes {
    int accelerator = -1;
    int brake = -1;
    std::optional<bool> invertAccelerator = {};
    std::optional<bool> invertBrake = {};
    bool calibrated = false;

    void SelectAxis(bool gas, int axis, std::optional<bool> inverted) {
        if (gas && calibrated && accelerator == brake) {
            brake = -1;
            invertBrake.reset();
        }
        (gas ? accelerator : brake) = axis;
        (gas ? invertAccelerator : invertBrake) = inverted;
        calibrated = calibrated && !gas && axis < 0;
    }
};

inline std::optional<PedalAxes> CalibratedLayout(int axis, int pressed, int released) {
    if (axis < 0 || axis >= kMaxTrackedAxes || std::abs(pressed) < 24000) return std::nullopt;
    const bool combined = std::abs(released) <= 4000;
    if (!combined && (pressed > 0 ? -released : released) < 24000) return std::nullopt;
    return PedalAxes{axis, combined ? axis : -1, pressed > 0, {}, true};
}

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
