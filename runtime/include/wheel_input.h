#pragma once

#include "wheel_rules.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_timer.h>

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
        // An initial positive rest is the normal full-range throttle layout.
        if (axes == 2) restConfirmed = rest[steering[1] ? 0 : 1] >= restZone;
    }

    void RefreshBindings(SDL_Gamepad* gamepad) {
        mappedPedals = false;
        bound.fill(false);
        steering.fill(false);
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
        if (mappedPedals || !CanSelect(activeAccelerator)) activeAccelerator = -1;
        if (mappedPedals || !CanSelect(activeBrake)) activeBrake = -1;
    }

    void Calibrate(SDL_Joystick* joystick) {
        const int count = std::min(SDL_GetNumJoystickAxes(joystick), kMaxTrackedAxes);
        for (int axis = 0; axis < count; ++axis) rest[axis] = SDL_GetJoystickAxis(joystick, axis);
        activeAccelerator = activeBrake = -1;
        calibrated = true;
    }

    bool CanSelect(int axis) const {
        return axis >= 0 && axis < kMaxTrackedAxes && !bound[axis];
    }

    std::optional<bool> DetectInversion(SDL_Joystick* joystick, int axis) const {
        if (!CanSelect(axis)) return std::nullopt;
        const auto value = rest[axis] || calibrated || restConfirmed ? rest[axis] : SDL_GetJoystickAxis(joystick, axis);
        if (std::abs(value) < restZone) return std::nullopt;
        return value < 0;
    }

    PedalState ReadPedals(SDL_Joystick* joystick, PedalAxes pedals) {
        ambiguous = false;
        // Mixing a partial A/B mapping with guesses can make a single pedal do both.
        if (mappedPedals) return {};
        constexpr int threshold = -8000;
        const int count = std::min(SDL_GetNumJoystickAxes(joystick), kMaxTrackedAxes);
        if (!CanSelect(pedals.accelerator) || pedals.accelerator >= count) {
            pedals.accelerator = -1;
        }
        if (!CanSelect(pedals.brake) || pedals.brake >= count) pedals.brake = -1;
        if (pedals.accelerator >= 0 || pedals.brake == activeAccelerator) activeAccelerator = -1;
        if (pedals.brake >= 0 || pedals.accelerator == activeBrake) activeBrake = -1;
        if (count == 2 && pedals.accelerator < 0 && pedals.brake < 0) {
            const int axis = steering[1] ? 0 : 1;
            const int value = SDL_GetJoystickAxis(joystick, axis);
            // Zero can be a placeholder while a full-range pedal initializes.
            if (!calibrated && !bound[axis] && !restConfirmed && rest[axis] == 0) {
                const auto now = SDL_GetTicks();
                if (!stableSince) stableSince = now;
                if (now - *stableSince >= 150 || (value != 0 && std::abs(value) < restZone)) {
                    restConfirmed = true;
                } else if (std::abs(value) >= restZone) {
                    rest[axis] = static_cast<Sint16>(value);
                    stableSince.reset();
                }
            }
            // An early extreme may be either side of a combined pedal.
            // Once the rest is established, moving halfway must never change it.
            if (!calibrated && !bound[axis] && !restConfirmed && std::abs(rest[axis]) >= restZone) {
                const int travel = rest[axis] < 0 ? value : -value;
                const bool centered = std::abs(value) < 2000;
                if (travel >= restZone) {
                    restConfirmed = true;
                } else if (!centered && travel > -restZone) {
                    stableSince.reset();
                } else {
                    const auto now = SDL_GetTicks();
                    if (!stableSince || centered != wasCentered) {
                        stableSince = now;
                        wasCentered = centered;
                    } else if (now - *stableSince >= 150) {
                        if (centered) rest[axis] = 0;
                        restConfirmed = true;
                    }
                }
            }
            if (!bound[axis] && std::abs(rest[axis]) < restZone) {
                return {value < threshold, value > -threshold};
            }
        }
        const auto learnRest = [&](int axis) {
            if (calibrated || restConfirmed || rest[axis] != 0) return;
            const Sint16 value = SDL_GetJoystickAxis(joystick, axis);
            if (std::abs(value) >= restZone) rest[axis] = value;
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
        ambiguous = PedalSelectionAmbiguous(pedals, available, count);
        auto resolved = ResolvePedals(pedals, available, count);
        if (ambiguous) {
            // Keep only pedals already used when an extra axis appears.
            if (activeAccelerator >= 0) resolved.accelerator = activeAccelerator;
            if (activeBrake >= 0) resolved.brake = activeBrake;
        } else {
            // A lone pedal may change roles when the second one reports.
            if (activeAccelerator != resolved.accelerator) activeAccelerator = -1;
            if (activeBrake != resolved.brake) activeBrake = -1;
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
        const PedalState state{pressed(resolved.accelerator, gasPositive), pressed(resolved.brake, brakePositive)};
        if (pedals.accelerator < 0 && state.accelerator) activeAccelerator = resolved.accelerator;
        if (pedals.brake < 0 && state.brake) activeBrake = resolved.brake;
        return state;
    }

    bool mappedPedals = false;
    bool ambiguous = false;

private:
    int activeAccelerator = -1;
    int activeBrake = -1;
    static constexpr int restZone = 24000;
    bool calibrated = false;
    bool restConfirmed = false;
    bool wasCentered = false;
    std::optional<Uint64> stableSince;
    std::array<bool, kMaxTrackedAxes> steering{};
    std::array<bool, kMaxTrackedAxes> bound{};
    std::array<Sint16, kMaxTrackedAxes> rest{};
};

} // namespace wheel_ffb
