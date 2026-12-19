#pragma once

#include "wheel_rules.h"

#include <SDL3/SDL_gamepad.h>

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
            // A driver can initially report zero until the first update.
            Sint16 initial = 0;
            if (!SDL_GetJoystickAxisInitialState(joystick, axis, &initial) || initial == 0)
                initial = SDL_GetJoystickAxis(joystick, axis);
            rest[axis] = initial;
        }
        RefreshBindings(gamepad);
    }

    void RefreshBindings(SDL_Gamepad* gamepad) {
        mappedPedals = false;
        bound.fill(false);
        steering.fill(false);
        int count = 0;
        SDL_GamepadBinding** bindings = SDL_GetGamepadBindings(gamepad, &count);
        if (!bindings) {
            bound.fill(true);
            return;
        }
        for (int i = 0; i < count; ++i) {
            const auto& binding = *bindings[i];
            if (binding.input_type != SDL_GAMEPAD_BINDTYPE_AXIS) continue;
            const int axis = binding.input.axis.axis;
            if (axis >= 0 && axis < kMaxTrackedAxes) {
                bound[axis] = true;
                if (binding.output_type == SDL_GAMEPAD_BINDTYPE_AXIS &&
                    binding.output.axis.axis == SDL_GAMEPAD_AXIS_LEFTX) steering[axis] = true;
            }
            if (binding.output_type == SDL_GAMEPAD_BINDTYPE_BUTTON &&
                (binding.output.button == SDL_GAMEPAD_BUTTON_SOUTH ||
                 binding.output.button == SDL_GAMEPAD_BUTTON_EAST)) {
                mappedPedals = true;
            }
        }
        SDL_free(bindings);
    }

    void Calibrate(SDL_Joystick* joystick) {
        const int count = std::min(SDL_GetNumJoystickAxes(joystick), kMaxTrackedAxes);
        for (int axis = 0; axis < count; ++axis) rest[axis] = SDL_GetJoystickAxis(joystick, axis);
        calibrated = true;
    }

    bool CanSelect(int axis) const {
        return axis >= 0 && axis < kMaxTrackedAxes && !steering[axis];
    }

    std::optional<bool> DetectInversion(SDL_Joystick* joystick, int axis) const {
        if (!CanSelect(axis)) return std::nullopt;
        const auto value = rest[axis] || calibrated ? rest[axis] : SDL_GetJoystickAxis(joystick, axis);
        if (std::abs(value) < restZone) return std::nullopt;
        return value < 0;
    }

    PedalState ReadPedals(SDL_Joystick* joystick, PedalAxes pedals) {
        // Mixing a partial A/B mapping with guesses can make a single pedal do both.
        if (mappedPedals) return {};
        constexpr int threshold = -8000;
        const int count = std::min(SDL_GetNumJoystickAxes(joystick), kMaxTrackedAxes);
        if (!CanSelect(pedals.accelerator) || pedals.accelerator >= count) {
            pedals.accelerator = -1;
        }
        if (!CanSelect(pedals.brake) || pedals.brake >= count) pedals.brake = -1;
        if (count == 2 && pedals.accelerator < 0 && pedals.brake < 0) {
            const int axis = steering[1] ? 0 : 1;
            if (!bound[axis] && std::abs(rest[axis]) < restZone) {
                const int value = SDL_GetJoystickAxis(joystick, axis);
                return {value < threshold, value > -threshold};
            }
        }
        std::array<bool, kMaxTrackedAxes> available{};
        for (int axis = 0; axis < count; ++axis) {
            available[axis] = !bound[axis] && std::abs(rest[axis]) >= restZone;
        }
        auto resolved = ResolvePedals(pedals, available, count);
        const auto learnRest = [&](int axis) {
            if (calibrated || rest[axis] != 0) return;
            const Sint16 value = SDL_GetJoystickAxis(joystick, axis);
            if (std::abs(value) >= restZone) rest[axis] = value;
        };
        // Stop learning once both pedals are known. Order the pair by axis number.
        if (!calibrated && (resolved.accelerator < 0 || resolved.brake < 0)) {
            for (int axis = 0; axis < count; ++axis) {
                if (rest[axis] || bound[axis] || axis == pedals.accelerator || axis == pedals.brake) continue;
                learnRest(axis);
                if (!rest[axis]) continue;
                available[axis] = true;
                resolved = ResolvePedals(pedals, available, count);
                if (resolved.accelerator >= 0 && resolved.brake >= 0) break;
            }
        }
        const auto direction = [&](int axis, std::optional<bool> saved) {
            if (axis < 0) return false;
            if (saved) return *saved;
            learnRest(axis);
            return rest[axis] <= -restZone;
        };
        const bool combined = pedals.accelerator >= 0 && pedals.accelerator == pedals.brake;
        const bool gasPositive = combined ? pedals.invertAccelerator.value_or(false)
            : direction(resolved.accelerator, pedals.accelerator >= 0 ? pedals.invertAccelerator : std::nullopt);
        const bool brakePositive = combined ? !gasPositive
            : direction(resolved.brake, pedals.brake >= 0 ? pedals.invertBrake : std::nullopt);
        const auto pressed = [&](int axis, bool positive) {
            if (axis < 0 || axis >= count) return false;
            const int value = SDL_GetJoystickAxis(joystick, axis);
            return positive ? value > -threshold : value < threshold;
        };
        return {pressed(resolved.accelerator, gasPositive), pressed(resolved.brake, brakePositive)};
    }

    bool mappedPedals = false;

private:
    static constexpr int restZone = 24000;
    bool calibrated = false;
    std::array<bool, kMaxTrackedAxes> steering{};
    std::array<bool, kMaxTrackedAxes> bound{};
    std::array<Sint16, kMaxTrackedAxes> rest{};
};

} // namespace wheel_ffb
