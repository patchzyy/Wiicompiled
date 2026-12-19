#include "controller_mapping_rules.h"
#include "wheel_input.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <string>

namespace {

bool CheckSteering(SDL_Gamepad* gamepad, SDL_Joystick* stick) {
    const bool separate = SDL_GetNumJoystickAxes(stick) > 2;
    wheel_ffb::WheelInput late(gamepad);
    wheel_ffb::WheelInput staggered(gamepad);
    wheel_ffb::WheelInput withClutch(gamepad);
    wheel_ffb::WheelInput saved(gamepad);
    wheel_ffb::WheelInput legacy(gamepad);
    if (separate) {
        wheel_ffb::WheelInput firstPedal(gamepad);
        wheel_ffb::WheelInput brakeFirst(gamepad);
        if (!SDL_SetJoystickVirtualAxis(stick, 2, 32767)) return false;
        SDL_UpdateJoysticks();
        firstPedal.ReadPedals(stick, {-1, -1});
        if (!SDL_SetJoystickVirtualAxis(stick, 2, -32768)) return false;
        SDL_UpdateJoysticks();
        if (!firstPedal.ReadPedals(stick, {-1, -1}).accelerator) return false;
        firstPedal.RefreshBindings(gamepad);
        if (!SDL_SetJoystickVirtualAxis(stick, 3, 32767) || !SDL_SetJoystickVirtualAxis(stick, 5, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto active = firstPedal.ReadPedals(stick, {-1, -1});
        if (!firstPedal.ambiguous || !active.accelerator || active.brake) return false;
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
        if (reordered.accelerator || !reordered.brake) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 5, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto retained = brakeFirst.ReadPedals(stick, {-1, -1});
        if (!brakeFirst.ambiguous || retained.accelerator || !retained.brake) return false;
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
    for (int turn : {32767, -32768, 0}) {
        if (!SDL_SetJoystickVirtualAxis(stick, 1, static_cast<int16_t>(turn))) return false;
        SDL_UpdateJoysticks();
        const auto pedals = input.ReadPedals(stick, {-1, -1});
        const auto stale = input.ReadPedals(stick, {1, -1});
        if (pedals.accelerator || pedals.brake || stale.accelerator || stale.brake) return false;
    }
    if (!separate) {
        for (int end : {-32768, 32767}) {
            if (!SDL_SetJoystickVirtualAxis(stick, 0, 0)) return false;
            SDL_UpdateJoysticks();
            wheel_ffb::WheelInput delayed(gamepad);
            delayed.ReadPedals(stick, {-1, -1});
            if (!SDL_SetJoystickVirtualAxis(stick, 0, static_cast<int16_t>(end))) return false;
            SDL_UpdateJoysticks();
            wheel_ffb::WheelInput calibrated(gamepad);
            calibrated.Calibrate(stick);
            const auto idle = delayed.ReadPedals(stick, {-1, -1});
            if (idle.accelerator || idle.brake) return false;
            auto early = delayed;
            if (!SDL_SetJoystickVirtualAxis(stick, 0, end < 0 ? 32767 : -32768)) return false;
            SDL_UpdateJoysticks();
            const auto pressed = delayed.ReadPedals(stick, {-1, -1});
            if (!pressed.accelerator || pressed.brake) return false;

            // Returning to center instead of crossing to the opposite extreme.
            if (!SDL_SetJoystickVirtualAxis(stick, 0, 0)) return false;
            SDL_UpdateJoysticks();
            early.ReadPedals(stick, {-1, -1});
            calibrated.ReadPedals(stick, {-1, -1});
            SDL_Delay(200);
            early.ReadPedals(stick, {-1, -1});
            calibrated.ReadPedals(stick, {-1, -1});
            if (!SDL_SetJoystickVirtualAxis(stick, 0, static_cast<int16_t>(end))) return false;
            SDL_UpdateJoysticks();
            const auto recovered = early.ReadPedals(stick, {-1, -1});
            if (recovered.accelerator != (end < 0) || recovered.brake != (end > 0)) return false;
            const auto atRest = calibrated.ReadPedals(stick, {-1, -1});
            if (atRest.accelerator || atRest.brake) return false;
        }
        if (!SDL_SetJoystickVirtualAxis(stick, 0, -32768)) return false;
        SDL_UpdateJoysticks();
        wheel_ffb::WheelInput invertedSingle(gamepad);
        invertedSingle.ReadPedals(stick, {-1, -1});
        SDL_Delay(200);
        invertedSingle.ReadPedals(stick, {-1, -1});
        wheel_ffb::WheelInput held(gamepad);
        held.ReadPedals(stick, {-1, -1});
        if (!SDL_SetJoystickVirtualAxis(stick, 0, 0)) return false;
        SDL_UpdateJoysticks();
        held.ReadPedals(stick, {-1, -1});
        invertedSingle.ReadPedals(stick, {-1, -1});
        SDL_Delay(200);
        held.ReadPedals(stick, {-1, -1});
        invertedSingle.ReadPedals(stick, {-1, -1});
        for (int value : {-32768, 32767, 0}) {
            if (!SDL_SetJoystickVirtualAxis(stick, 0, static_cast<int16_t>(value))) return false;
            SDL_UpdateJoysticks();
            const auto combined = input.ReadPedals(stick, {-1, -1});
            const auto released = held.ReadPedals(stick, {-1, -1});
            const auto inverted = invertedSingle.ReadPedals(stick, {-1, -1});
            if (inverted.accelerator != (value > 0) || inverted.brake) return false;
            if (released.accelerator != (value < 0) || released.brake != (value > 0)) return false;
            if (combined.accelerator != (value < 0) || combined.brake != (value > 0)) return false;
        }
        // Switching one side of a centered pedal to manual must not change its rest.
        input.ReadPedals(stick, {0, -1});
        if (!SDL_SetJoystickVirtualAxis(stick, 0, -32768)) return false;
        SDL_UpdateJoysticks();
        if (!input.ReadPedals(stick, {0, -1}).accelerator || input.DetectInversion(stick, 0)) return false;
        if (!SDL_SetJoystickVirtualAxis(stick, 0, 32767)) return false;
        SDL_UpdateJoysticks();
        const auto backToAuto = input.ReadPedals(stick, {-1, -1});
        if (!backToAuto.brake || backToAuto.accelerator) return false;
        wheel_ffb::WheelInput single(gamepad);
        for (int value : {32767, 0, 32767, -32768, 0, 32767}) {
            if (!SDL_SetJoystickVirtualAxis(stick, 0, static_cast<int16_t>(value))) return false;
            SDL_UpdateJoysticks();
            if (value == 0) {
                single.ReadPedals(stick, {-1, -1});
                SDL_Delay(200);
            }
            const auto pedals = single.ReadPedals(stick, {-1, -1});
            if (pedals.accelerator != (value < 0) || pedals.brake) return false;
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
        const auto unknown = input.DetectInversion(stick, 5);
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
        const auto direction = input.DetectInversion(stick, 5);
        if (direction != true || input.ReadPedals(stick, {2, 5, false, direction}).brake) return false;
        if (saved.ReadPedals(stick, {2, 5, false, unknown}).brake) return false;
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
        ok = !mapped.CanSelect(4) && mapped.CanSelect(3);
    }
    SDL_CloseGamepad(gamepad);
    SDL_DetachVirtualJoystick(id);
    return ok;
}

} // namespace

int main() {
    const bool ok = SDL_Init(SDL_INIT_GAMEPAD) && CheckMapping(6, false) &&
                    CheckMapping(2, true) && CheckMapping(6, true);
    if (!ok) std::fprintf(stderr, "Wheel mapping failed: %s\n", SDL_GetError());
    SDL_Quit();
    return ok ? 0 : 1;
}
