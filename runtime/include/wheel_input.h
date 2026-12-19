#pragma once

#include "wheel_rules.h"

#include <SDL3/SDL_gamepad.h>
#include <string>

namespace wheel_ffb {

struct PedalState {
    bool accelerator;
    bool brake;
};

struct WheelInput {
    explicit WheelInput(SDL_Gamepad* gamepad) {
        SDL_Joystick* joystick = SDL_GetGamepadJoystick(gamepad);
        const int axes = std::min(SDL_GetNumJoystickAxes(joystick), kMaxTrackedAxes);
        for (int axis = 0; axis < axes; ++axis) {
            // The current position may already be a held pedal.
            Sint16 initial = 0;
            if (SDL_GetJoystickAxisInitialState(joystick, axis, &initial)) rest[axis] = initial;
        }
        layoutKey = PedalKey(joystick);
        RefreshBindings(gamepad);
    }

    void RefreshBindings(SDL_Gamepad* gamepad) {
        mappedPedals = false;
        auto* joystick = SDL_GetGamepadJoystick(gamepad);
        axisCount = SDL_GetNumJoystickAxes(joystick);
        bound.fill(false);
        int count = 0;
        SDL_GamepadBinding** bindings = SDL_GetGamepadBindings(gamepad, &count);
        if (!bindings) {
            activeAccelerator = activeBrake = -1;
            bound.fill(true);
            return;
        }
        for (int i = 0; i < count; ++i) {
            const auto& binding = *bindings[i];
            if (binding.input_type != SDL_GAMEPAD_BINDTYPE_AXIS) continue;
            const int axis = binding.input.axis.axis;
            if (axis >= 0 && axis < kMaxTrackedAxes) {
                bound[axis] = true;
            }
            if (binding.output_type == SDL_GAMEPAD_BINDTYPE_BUTTON &&
                (binding.output.button == SDL_GAMEPAD_BUTTON_SOUTH ||
                 binding.output.button == SDL_GAMEPAD_BUTTON_EAST)) {
                mappedPedals = true;
            }
        }
        SDL_free(bindings);
        if (mappedPedals || !CanSelect(activeAccelerator)) activeAccelerator = -1;
        if (mappedPedals || !CanSelect(activeBrake)) activeBrake = -1;
    }

    static std::string PedalKey(SDL_Joystick* joystick) {
        char guid[33]{};
        SDL_GUIDToString(SDL_GetJoystickGUID(joystick), guid, sizeof(guid));
        std::string key = guid;
        // Identical wheels can share a GUID. Prefer a serial that survives USB port changes.
        if (const char* serial = SDL_GetJoystickSerial(joystick); serial && *serial) {
            key += "_s" + std::to_string(SDL_crc32(0, serial, SDL_strlen(serial)));
        } else if (const char* path = SDL_GetJoystickPath(joystick); path && *path) {
            key += "_p" + std::to_string(SDL_crc32(0, path, SDL_strlen(path)));
        }
        return key;
    }

    // Spare axes can stay at zero indefinitely. Only count axes that have reported travel.
    std::optional<int> CalibrationAxis(PedalAxes pedals) const {
        if (mappedPedals) return std::nullopt;
        if (pedals.calibrated && CanSelect(pedals.accelerator)) return pedals.accelerator;
        if (CanSelect(pedals.accelerator) || CanSelect(pedals.brake)) return std::nullopt;
        int candidate = -1;
        int freeAxis = -1;
        int available = 0;
        for (int axis = 0; axis < std::min(axisCount, kMaxTrackedAxes); ++axis) {
            if (bound[axis]) continue;
            ++available;
            freeAxis = axis;
            if (std::abs(rest[axis]) < restZone) continue;
            if (candidate >= 0) return std::nullopt;
            candidate = axis;
        }
        if (!available) return std::nullopt;
        return available == 1 ? freeAxis : candidate;
    }

    PedalAxes SelectablePedals(PedalAxes pedals) const {
        if (!CanSelect(pedals.accelerator)) {
            pedals.accelerator = -1;
            pedals.invertAccelerator.reset();
            pedals.calibrated = false;
        }
        if (!CanSelect(pedals.brake)) {
            pedals.brake = -1;
            pedals.invertBrake.reset();
        }
        return pedals;
    }

    PedalAxes Calibrate(SDL_Joystick* joystick, PedalAxes pedals = {}) {
        const int count = std::min(SDL_GetNumJoystickAxes(joystick), kMaxTrackedAxes);
        std::array<bool, kMaxTrackedAxes> available{};
        for (int axis = 0; axis < count; ++axis) {
            rest[axis] = SDL_GetJoystickAxis(joystick, axis);
            available[axis] = !bound[axis] && std::abs(rest[axis]) >= restZone;
        }
        activeAccelerator = activeBrake = -1;
        unconfirmed.fill(false);
        restsCalibrated = CalibrationAxis({}) != -1;
        ambiguous = false;
        pedals = SelectablePedals(pedals);
        if (pedals.calibrated) return pedals;
        const auto resolved = ResolvePedals(pedals, available, count);
        if (resolved.accelerator >= 0 && resolved.brake >= 0) pedals = resolved;
        if (pedals.accelerator != pedals.brake) {
            if (auto direction = DetectInversion(pedals.accelerator)) pedals.invertAccelerator = direction;
            if (auto direction = DetectInversion(pedals.brake)) pedals.invertBrake = direction;
        }
        return pedals;
    }

    bool CanSelect(int axis) const {
        return axis >= 0 && axis < kMaxTrackedAxes && axis < axisCount && !bound[axis];
    }

    std::optional<bool> DetectInversion(int axis) const {
        if (!CanSelect(axis) || unconfirmed[axis] || std::abs(rest[axis]) < restZone) return std::nullopt;
        return rest[axis] < 0;
    }

    PedalState ReadPedals(SDL_Joystick* joystick, PedalAxes pedals) {
        ambiguous = false;
        // Mixing a partial A/B mapping with guesses can make a single pedal do both.
        if (mappedPedals) return {};
        constexpr int threshold = -8000;
        const int count = std::min(SDL_GetNumJoystickAxes(joystick), kMaxTrackedAxes);
        const bool needsCalibration = pedals.calibrated && !CanSelect(pedals.accelerator);
        pedals = SelectablePedals(pedals);
        if (pedals.accelerator >= 0 || pedals.brake == activeAccelerator) activeAccelerator = -1;
        if (pedals.brake >= 0 || pedals.accelerator == activeBrake) activeBrake = -1;
        if (pedals.calibrated && pedals.accelerator >= 0) {
            const int value = SDL_GetJoystickAxis(joystick, pedals.accelerator);
            const int travel = pedals.invertAccelerator.value_or(false) ? value : -value;
            return {travel > -threshold, pedals.brake == pedals.accelerator && travel < threshold};
        }
        const auto learnRest = [&](int axis) {
            if (restsCalibrated || std::abs(rest[axis]) >= restZone) return;
            const Sint16 value = SDL_GetJoystickAxis(joystick, axis);
            if (std::abs(value) >= restZone) {
                rest[axis] = value;
                unconfirmed[axis] = true;
            }
        };
        std::array<bool, kMaxTrackedAxes> available{};
        // A brake or clutch may wake up after the first two axes have reported.
        if (pedals.accelerator < 0 || pedals.brake < 0) {
            for (int axis = 0; axis < count; ++axis) {
                if (bound[axis] || axis == pedals.accelerator || axis == pedals.brake) continue;
                learnRest(axis);
                available[axis] = std::abs(rest[axis]) >= restZone;
            }
        }
        if (needsCalibration) {
            ambiguous = true;
            return {};
        }
        // A single raw axis may be a throttle or a combined accelerator and brake.
        if (const auto axis = CalibrationAxis(pedals)) {
            ambiguous = *axis >= 0;
            return {};
        }
        ambiguous = PedalSelectionAmbiguous(pedals, available, count);
        auto resolved = ResolvePedals(pedals, available, count);
        // An axis that woke up mid-press has no known released direction.
        if ((pedals.accelerator < 0 && resolved.accelerator >= 0 && unconfirmed[resolved.accelerator]) ||
            (pedals.brake < 0 && resolved.brake >= 0 && unconfirmed[resolved.brake])) {
            ambiguous = true;
        }
        if (ambiguous) {
            resolved = pedals;
            // Keep only pedals already used when an extra axis appears.
            if (activeAccelerator >= 0) resolved.accelerator = activeAccelerator;
            if (activeBrake >= 0) resolved.brake = activeBrake;
        } else {
            // A lone pedal may change roles when the second one reports.
            if (activeAccelerator != resolved.accelerator) activeAccelerator = -1;
            if (activeBrake != resolved.brake) activeBrake = -1;
        }
        const auto pressed = [&](int axis, std::optional<bool> direction) {
            if (axis < 0 || axis >= count) return false;
            if (!direction) direction = DetectInversion(axis);
            if (!direction) {
                ambiguous = true;
                return false;
            }
            const int value = SDL_GetJoystickAxis(joystick, axis);
            return *direction ? value > -threshold : value < threshold;
        };
        const bool combined = pedals.accelerator >= 0 && pedals.accelerator == pedals.brake;
        if (combined) {
            const bool positive = pedals.invertAccelerator.value_or(false);
            return {pressed(pedals.accelerator, positive), pressed(pedals.brake, !positive)};
        }
        const PedalState state{pressed(resolved.accelerator, pedals.invertAccelerator),
                               pressed(resolved.brake, pedals.invertBrake)};
        if (pedals.accelerator < 0 && state.accelerator) activeAccelerator = resolved.accelerator;
        if (pedals.brake < 0 && state.brake) activeBrake = resolved.brake;
        return state;
    }

    std::string layoutKey;
    bool mappedPedals = false;
    bool ambiguous = false;

private:
    int activeAccelerator = -1;
    int activeBrake = -1;
    static constexpr int restZone = 24000;
    bool restsCalibrated = false;
    int axisCount = 0;
    std::array<bool, kMaxTrackedAxes> bound{};
    std::array<bool, kMaxTrackedAxes> unconfirmed{};
    std::array<Sint16, kMaxTrackedAxes> rest{};
};

} // namespace wheel_ffb
