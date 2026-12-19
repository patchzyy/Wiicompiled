#include "controller_mapping_rules.h"
#include "wheel_input.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <string>

namespace {

bool CheckSteering(SDL_Gamepad* gamepad, SDL_Joystick* stick) {
    if (SDL_GetNumJoystickAxes(stick) == 3) {
        wheel_ffb::WheelInput spare(gamepad);
        spare.ReadPedals(stick, {});
        if (spare.ambiguous) return false;
        spare.Calibrate(stick);
        if (!SDL_SetJoystickVirtualAxis(stick, 0, -10000)) return false;
        SDL_UpdateJoysticks();
        if (!SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        wheel_ffb::WheelInput heldAtStartup(gamepad);
        if (heldAtStartup.DetectInversion(2)) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767)) return false;
        SDL_UpdateJoysticks();
        if (heldAtStartup.ReadPedals(stick, {0, 2, false}).brake || !heldAtStartup.ambiguous) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 0)) return false;
        SDL_UpdateJoysticks();
        wheel_ffb::WheelInput partial(gamepad);
        for (int value : {-10000, -30000, 0, 32767}) {
            if (!SDL_SetJoystickVirtualAxis(stick, 0, static_cast<int16_t>(value))) return false;
            SDL_UpdateJoysticks();
            for (auto* input : {&spare, &partial}) {
                const auto unknown = input->ReadPedals(stick, {-1, -1});
                if (unknown.accelerator || unknown.brake) return false;
            }
        }
        if (spare.CalibrationAxis({-1, -1}) != 0 || partial.CalibrationAxis({-1, -1}) != 0) return false;
        const auto brake = spare.ReadPedals(stick, *wheel_ffb::CalibratedLayout(0, -32768, 0));
        return brake.brake && !brake.accelerator;
    }
    const bool separate = SDL_GetNumJoystickAxes(stick) > 2;
    wheel_ffb::WheelInput late(gamepad);
    wheel_ffb::WheelInput staggered(gamepad);
    wheel_ffb::WheelInput withClutch(gamepad);
    wheel_ffb::WheelInput saved(gamepad);
    wheel_ffb::WheelInput legacy(gamepad);
    if (separate) {
        wheel_ffb::WheelInput firstPedal(gamepad);
        wheel_ffb::WheelInput brakeFirst(gamepad);
        // Supply both initial rests for the reconnect cases below.
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767) || !SDL_SetJoystickVirtualAxis(stick, 3, -32768))
            return false;
        SDL_UpdateJoysticks();
        if (!SDL_SetJoystickVirtualAxis(stick, 3, 0)) return false;
        SDL_UpdateJoysticks();
        firstPedal.ReadPedals(stick, {-1, -1});
        if (!SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        const auto lone = firstPedal.ReadPedals(stick, {-1, -1});
        if (lone.accelerator || lone.brake || !firstPedal.ambiguous ||
            firstPedal.CalibrationAxis({-1, -1}) != 2) return false;
        firstPedal.RefreshBindings(gamepad);
        if (!SDL_SetJoystickVirtualAxis(stick, 3, 32767) || !SDL_SetJoystickVirtualAxis(stick, 5, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto active = firstPedal.ReadPedals(stick, {-1, -1});
        if (!firstPedal.ambiguous || active.accelerator || active.brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 0) || !SDL_SetJoystickVirtualAxis(stick, 5, 0)) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 3, -32768)) return false;
        SDL_UpdateJoysticks();
        // The brake may be the only axis to report until the throttle wakes up.
        brakeFirst.ReadPedals(stick, {-1, -1});
        if (!SDL_SetJoystickVirtualAxis(stick, 3, 32767)) return false;
        SDL_UpdateJoysticks();
        brakeFirst.ReadPedals(stick, {-1, -1});
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto reordered = brakeFirst.ReadPedals(stick, {-1, -1});
        if (reordered.accelerator || reordered.brake || !brakeFirst.ambiguous) return false;
        const auto guessed = brakeFirst.DetectInversion(3);
        const auto selected = brakeFirst.ReadPedals(stick, {2, 3, false, guessed});
        if (guessed || selected.brake || !brakeFirst.ambiguous) return false;
        const auto pair = brakeFirst.Calibrate(stick);
        if (pair.accelerator != 2 || pair.brake != 3 || pair.invertAccelerator != false ||
            pair.invertBrake != false) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 3, -32768)) return false;
        SDL_UpdateJoysticks();
        const auto confirmed = brakeFirst.ReadPedals(stick, pair);
        if (confirmed.accelerator || !confirmed.brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 5, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto retained = wheel_ffb::WheelInput(gamepad).ReadPedals(stick, pair);
        if (retained.accelerator || !retained.brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 0) || !SDL_SetJoystickVirtualAxis(stick, 5, 0) ||
            !SDL_SetJoystickVirtualAxis(stick, 3, -32768)) return false;
        SDL_UpdateJoysticks();
        withClutch.ReadPedals(stick, {4, -1});
        const auto early = staggered.ReadPedals(stick, {-1, -1});
        const auto manual = saved.ReadPedals(stick, {3, 2, true, false});
        if (early.accelerator || early.brake || manual.accelerator || manual.brake) return false;
        if (legacy.ReadPedals(stick, {3, 2}).accelerator) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767) || !SDL_SetJoystickVirtualAxis(stick, 3, -32768))
            return false;
        SDL_UpdateJoysticks();
    }
    wheel_ffb::WheelInput input(gamepad);
    if (input.mappedPedals) return false;
    const auto released = late.ReadPedals(stick, {-1, -1});
    if (released.accelerator || released.brake) return false;
    if (separate) {
        if (!late.ambiguous || !legacy.ambiguous) return false;
        legacy.Calibrate(stick, {3, 2});
        const auto pair = staggered.Calibrate(stick);
        if (pair.accelerator != 2 || pair.brake != 3 || pair.invertAccelerator != false ||
            pair.invertBrake != true) return false;
        late = wheel_ffb::WheelInput(gamepad);
        staggered = wheel_ffb::WheelInput(gamepad);
    }
    for (int turn : {32767, -32768, 0}) {
        if (!SDL_SetJoystickVirtualAxis(stick, 1, static_cast<int16_t>(turn))) return false;
        SDL_UpdateJoysticks();
        const auto pedals = input.ReadPedals(stick, {-1, -1});
        const auto stale = input.ReadPedals(stick, {1, -1});
        if (pedals.accelerator || pedals.brake || stale.accelerator || stale.brake) return false;
    }
    if (!separate) {
        if (input.layoutKey.empty() || input.CalibrationAxis({-1, -1}) != 0 ||
            input.CalibrationAxis({0, -1}).has_value() || input.CalibrationAxis({1, -1}) != 0) return false;
        const auto key = input.layoutKey;
        input.RefreshBindings(gamepad);
        if (key != input.layoutKey || key != wheel_ffb::WheelInput::PedalKey(stick)) return false;
        using wheel_ffb::CalibratedLayout;
        if (CalibratedLayout(0, -12000, 0) || CalibratedLayout(0, -32768, -32768) ||
            CalibratedLayout(0, 32767, 10000)) return false;
        // Neither flooring a shared pedal nor crossing a throttle midpoint identifies the layout.
        for (int value : {0, -10000, -30000, -32768, 0, 32767, 0, -12000, 0, 32767, 12000, 0, -32768}) {
            if (!SDL_SetJoystickVirtualAxis(stick, 0, static_cast<int16_t>(value))) return false;
            SDL_UpdateJoysticks();
            const auto unknown = input.ReadPedals(stick, {-1, -1});
            if (unknown.accelerator || unknown.brake || !input.ambiguous) return false;
            for (int pressed : {-32768, 32767}) {
                for (int rest : {0, pressed < 0 ? 32767 : -32768}) {
                    const auto layout = CalibratedLayout(0, pressed, rest);
                    if (!layout) return false;
                    const auto result = input.ReadPedals(stick, *layout);
                    const int direction = pressed > 0 ? value : -value;
                    if (input.ambiguous || result.accelerator != (direction > 8000) ||
                        result.brake != (rest == 0 && direction < -8000)) return false;
                }
            }
            const auto manual = input.ReadPedals(stick, {0, 0, false});
            if (manual.accelerator != (value < -8000) || manual.brake != (value > 8000)) return false;
        }
    }
    if (separate) {
        if (!SDL_SetJoystickVirtualAxis(stick, 3, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto extra = withClutch.ReadPedals(stick, {4, -1});
        if (extra.brake || !withClutch.ambiguous) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 3, -32768)) return false;
        SDL_UpdateJoysticks();
        staggered.ReadPedals(stick, {-1, -1});
        legacy.ReadPedals(stick, {3, 2});
        if (!SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        const auto ordered = staggered.ReadPedals(stick, {-1, -1});
        const auto restored = saved.ReadPedals(stick, {3, 2, true, false});
        if (!ordered.accelerator || ordered.brake || restored.accelerator || !restored.brake) return false;
        for (const bool down : {true, false, true, false}) {
            if (!SDL_SetJoystickVirtualAxis(stick, 2, down ? -32768 : 32767) ||
                !SDL_SetJoystickVirtualAxis(stick, 3, down ? 32767 : -32768)) return false;
            SDL_UpdateJoysticks();
            input.RefreshBindings(gamepad);
            const auto automatic = input.ReadPedals(stick, {-1, -1});
            const auto delayed = late.ReadPedals(stick, {-1, -1});
            if (delayed.accelerator != down || delayed.brake != down) return false;
            const auto manual = input.ReadPedals(stick, {3, 2, true, false});
            const auto afterReconnect = saved.ReadPedals(stick, {3, 2, true, false});
            const auto oldConfig = legacy.ReadPedals(stick, {3, 2});
            if (oldConfig.accelerator != down || oldConfig.brake != down) return false;
            if (afterReconnect.accelerator != down || afterReconnect.brake != down) return false;
            if (automatic.accelerator != down || automatic.brake != down ||
                manual.accelerator != down || manual.brake != down) return false;
        }
        // Choose a late-reporting pedal after automatic detection filled both slots.
        const auto unknown = input.DetectInversion(5);
        if (unknown.has_value()) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 5, -32768)) return false;
        SDL_UpdateJoysticks();
        if (!SDL_SetJoystickVirtualAxis(stick, 2, -32768) || !SDL_SetJoystickVirtualAxis(stick, 3, 32767))
            return false;
        SDL_UpdateJoysticks();
        const auto throttleOnly = staggered.ReadPedals(stick, {-1, -1});
        if (!staggered.ambiguous || !throttleOnly.accelerator || throttleOnly.brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767) || !SDL_SetJoystickVirtualAxis(stick, 3, -32768))
            return false;
        SDL_UpdateJoysticks();
        const auto extraAxis = input.ReadPedals(stick, {-1, -1});
        if (extraAxis.accelerator || extraAxis.brake || !input.ambiguous) return false;
        // Late axes must not displace pedals that already worked in this race.
        late.RefreshBindings(gamepad);
        for (const bool down : {true, false}) {
            if (!SDL_SetJoystickVirtualAxis(stick, 2, down ? -32768 : 32767) ||
                !SDL_SetJoystickVirtualAxis(stick, 3, down ? 32767 : -32768)) return false;
            SDL_UpdateJoysticks();
            const auto working = late.ReadPedals(stick, {-1, -1});
            if (!late.ambiguous || working.accelerator != down || working.brake != down) return false;
        }
        if (!SDL_SetJoystickVirtualAxis(stick, 0, 32767)) return false;
        SDL_UpdateJoysticks();
        late.ReadPedals(stick, {-1, -1});
        if (!SDL_SetJoystickVirtualAxis(stick, 0, 0) || !SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        const auto stillWorking = late.ReadPedals(stick, {-1, -1});
        if (!stillWorking.accelerator || stillWorking.brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767)) return false;
        SDL_UpdateJoysticks();
        late.Calibrate(stick);
        if (!SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        if (late.ReadPedals(stick, {-1, -1}).accelerator || !late.ambiguous) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767)) return false;
        SDL_UpdateJoysticks();
        if (input.DetectInversion(5) || input.ReadPedals(stick, {2, 5, false, unknown}).brake ||
            !input.ambiguous) return false;
        const auto direction = input.Calibrate(stick, {2, 5}).invertBrake;
        if (direction != true || input.ReadPedals(stick, {2, 5, false, direction}).brake) return false;
        if (saved.ReadPedals(stick, {2, 5, false, unknown}).brake || !saved.ambiguous) return false;
        saved.Calibrate(stick, {2, 5});
        if (!SDL_SetJoystickVirtualAxis(stick, 5, 32767)) return false;
        SDL_UpdateJoysticks();
        if (!input.ReadPedals(stick, {2, 5, false, direction}).brake ||
            !saved.ReadPedals(stick, {2, 5, false, unknown}).brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 5, 0)) return false;
        SDL_UpdateJoysticks();
        input.Calibrate(stick);
        if (!SDL_SetJoystickVirtualAxis(stick, 0, 32767)) return false;
        SDL_UpdateJoysticks();
        input.ReadPedals(stick, {-1, -1});
        if (!SDL_SetJoystickVirtualAxis(stick, 0, 0) || !SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        const auto stable = input.ReadPedals(stick, {-1, -1});
        if (!stable.accelerator || stable.brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767)) return false;
        SDL_UpdateJoysticks();
        input.Calibrate(stick);
        if (!SDL_SetJoystickVirtualAxis(stick, 4, -32768)) return false;
        SDL_UpdateJoysticks();
        const auto split = legacy.ReadPedals(stick, {4, 4});
        const auto swapped = input.ReadPedals(stick, {4, 4, true});
        if (!split.accelerator || split.brake || swapped.accelerator || !swapped.brake) return false;
        const auto full = input.ReadPedals(stick, {4, 4, false, true});
        if (!full.accelerator || full.brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 4, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto reverse = input.ReadPedals(stick, {4, 4, false, true});
        if (reverse.accelerator || !reverse.brake) return false;
        const auto neutral = input.ReadPedals(stick, {-1, -1});
        const auto inverted = input.ReadPedals(stick, {4, -1, true});
        if (neutral.accelerator || neutral.brake || !inverted.accelerator) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        wheel_ffb::WheelInput held(gamepad);
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767)) return false;
        SDL_UpdateJoysticks();
        held.Calibrate(stick);
        if (held.ReadPedals(stick, {-1, -1}).accelerator || held.CanSelect(1) || !held.ambiguous) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 4, 0)) return false;
        SDL_UpdateJoysticks();
        held.Calibrate(stick);
        if (!SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        if (!held.ReadPedals(stick, {-1, -1}).accelerator) return false;
    }
    return true;
}

bool CheckPedals(SDL_Gamepad* gamepad, SDL_Joystick* stick) {
    const auto check = [&](int16_t gas, int16_t brake, bool a, bool b) {
        if (!SDL_SetJoystickVirtualAxis(stick, 4, gas) || !SDL_SetJoystickVirtualAxis(stick, 5, brake))
            return false;
        SDL_UpdateJoysticks();
        return SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_SOUTH) == a &&
               SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_EAST) == b;
    };
    if (!wheel_ffb::WheelInput(gamepad).mappedPedals) return false;
    if (!SDL_SetJoystickVirtualAxis(stick, 0, 20000)) return false;
    SDL_UpdateJoysticks();
    if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX) != 20000) return false;
    using controller_mapping_rules::PedalActivated;
    for (int value : {16382, 16383, 16384, 16385}) {
        if (!check(-value, value, PedalActivated(-value, -1), PedalActivated(value, 1))) return false;
    }
    return check(0, 0, false, false) && check(32767, -32768, false, false) &&
           check(-32768, -32768, true, false) && check(32767, 32767, false, true) &&
           SDL_SetJoystickVirtualButton(stick, 19, true) && check(-32768, 32767, true, true) &&
           SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_WEST);
}

bool CheckMapping(int axes, bool steeringOnly) {
    SDL_VirtualJoystickDesc desc{};
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_WHEEL;
    desc.vendor_id = 0x346e;
    desc.product_id = 0x0004;
    desc.naxes = static_cast<Uint16>(axes);
    desc.nbuttons = 24;
    desc.name = "Virtual racing wheel";
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    if (!id) return false;
    char guid[33] = {};
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof(guid));
    using controller_mapping_rules::PedalBinding;
    const std::string prefix = std::string(guid) + ",Wheel,";
    const std::string mapping = steeringOnly
        ? prefix + "leftx:a1~,a:b0,b:b1,"
        : controller_mapping_rules::KeepSkippedBindings(
              prefix + "a:" + PedalBinding(4, -60000) + ",b:" + PedalBinding(5, 60000) + ",",
              prefix + "leftx:a0,a:b0,b:b1,x:b19,");
    if (SDL_AddGamepadMapping(mapping.c_str()) < 0) return false;
    char* active = SDL_GetGamepadMappingForID(id);
    const bool selected = active && controller_mapping_rules::MappingFields(active) ==
                                        controller_mapping_rules::MappingFields(mapping);
    SDL_free(active);
    if (!selected) return false;
    SDL_Gamepad* gamepad = SDL_OpenGamepad(id);
    if (!gamepad) return false;
    SDL_Joystick* stick = SDL_GetGamepadJoystick(gamepad);
    bool ok = steeringOnly ? CheckSteering(gamepad, stick) : CheckPedals(gamepad, stick);
    if (ok && steeringOnly && axes == 6) {
        const auto layout = prefix + "leftx:a1~,righttrigger:a4,a:b0,b:b1,";
        if (SDL_AddGamepadMapping(layout.c_str()) < 0) return false;
        wheel_ffb::WheelInput mapped(gamepad);
        if (mapped.CanSelect(4) || !mapped.CanSelect(3)) return false;
        auto single = *wheel_ffb::CalibratedLayout(2, -32768, 0);
        single.SelectAxis(false, -1, {});
        if (!single.calibrated || single.brake >= 0) return false;
        for (int axis : {0, 2, 3, 5}) {
            if (!SDL_SetJoystickVirtualAxis(stick, axis, axis == 2 || axis == 3 ? 32767 : 0)) return false;
        }
        SDL_UpdateJoysticks();
        const auto previous = *wheel_ffb::CalibratedLayout(4, 32767, -32768);
        mapped.ReadPedals(stick, previous);
        if (!SDL_SetJoystickVirtualAxis(stick, 3, -32768)) return false;
        SDL_UpdateJoysticks();
        const auto stale = mapped.ReadPedals(stick, previous);
        if (stale.accelerator || stale.brake || !mapped.ambiguous) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 3, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto remapped = mapped.Calibrate(stick, previous);
        if (remapped.calibrated || remapped.accelerator != 2 || remapped.brake != 3) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 3, -32768)) return false;
        SDL_UpdateJoysticks();
        if (mapped.ReadPedals(stick, single).brake) return false;
        single.SelectAxis(false, 3, false);
        ok = !single.calibrated && mapped.ReadPedals(stick, single).brake && mapped.ReadPedals(stick, remapped).brake;
    }
    SDL_CloseGamepad(gamepad);
    SDL_DetachVirtualJoystick(id);
    return ok;
}

} // namespace

int main() {
    const bool ok = SDL_Init(SDL_INIT_GAMEPAD) && CheckMapping(6, false) &&
                    CheckMapping(2, true) && CheckMapping(3, true) && CheckMapping(6, true);
    if (!ok) std::fprintf(stderr, "Wheel mapping failed: %s\n", SDL_GetError());
    SDL_Quit();
    return ok ? 0 : 1;
}
