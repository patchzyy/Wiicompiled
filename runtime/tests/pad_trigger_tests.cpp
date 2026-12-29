#include "pad_trigger_support/hle_stubs.h"
#include <SDL3/SDL_gamepad.h>
#include <dolphin/pad.h>

#include <algorithm>
#include <array>
#include <cstdio>

namespace {
std::array<PADStatus, PAD_CHANMAX> g_hostPads{};
u32 g_rumble = PAD_CHAN0_BIT | PAD_CHAN1_BIT;
bool g_initialized = false;

// raw buttons can stay held while aurora has captured their input.
[[maybe_unused]] bool TestGamepadButton(SDL_Gamepad*, SDL_GamepadButton button) {
    return button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER || button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
}
}

#define SDL_GetGamepadButton TestGamepadButton
#include "../src/hle/input/pad.cpp"
#undef SDL_GetGamepadButton

namespace Wiimote {
bool OwnsGamepad(uint32_t port) { return port == 1; }
}

namespace InputBindings {
bool InputBlocked() noexcept { return false; }
void Apply(PADStatus*) noexcept {}
}

BOOL PADInit() { g_initialized = true; return TRUE; }
BOOL PADReset(u32) { return TRUE; }
BOOL PADRecalibrate(u32) { return TRUE; }
void PADControlMotor(u32, u32) {}
u32 PADRead(PADStatus* pads) {
    if (!g_initialized) return 0;
    std::copy(g_hostPads.begin(), g_hostPads.end(), pads);
    return g_rumble;
}
s32 PADGetIndexForPort(u32 port) { return port == 0 ? 0 : -1; }
SDL_Gamepad* PADGetSDLGamepadForIndex(u32) {
    return reinterpret_cast<SDL_Gamepad*>(&g_hostPads[0]);
}
PADButtonMapping* PADGetButtonMappings(u32, u32* count) {
    static PADButtonMapping left{SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, PAD_TRIGGER_L};
    *count = 1;
    return &left;
}
PADButtonMapping* PADGetAltButtonMappings(u32, u32* count) {
    static PADButtonMapping right{SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PAD_TRIGGER_R};
    *count = 1;
    return &right;
}
uint8_t* Memory::GetPointer(uint32_t address, size_t) {
    static std::array<uint8_t, PAD_CHANMAX * PadStatusContract::kGuestStatusSize> bytes{};
    return bytes.data() + (address - 1);
}

namespace {
int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++g_failures;
    }
}

bool ClearedWithError(const uint8_t* pad, uint8_t error) {
    return std::all_of(pad, pad + 10, [](uint8_t byte) { return byte == 0; }) && pad[10] == error;
}
}

int main() {
    auto& host = g_hostPads[0];
    host.button = g_hostPads[1].button = PAD_BUTTON_A;
    Check(PAD__Read_HLE(0) == 0 && !g_initialized, "null reads leave the host pad alone");
    Check(PAD__Read_HLE(1) == PAD_CHAN0_BIT && g_initialized, "first read initializes the host pad without a guest init hook");
    Check(PAD__Init_HLE() == 1, "explicit init still succeeds after a read");
    Check(PAD__Read_HLE(1) == PAD_CHAN0_BIT, "remote input does not advertise gamecube rumble");
    auto* pads = Memory::GetPointer(1, PAD_CHANMAX * PadStatusContract::kGuestStatusSize);
    Check(pads[0] == 1 && pads[10] == 0, "unrelated gamecube pad remains active");
    auto* hidden = pads + PadStatusContract::kGuestStatusSize;
    Check(ClearedWithError(hidden, 0xff), "virtual remote does not also submit gamecube input");
    Check(pads[6] == 0 && pads[7] == 0, "captured raw buttons do not leak through a second poll");

    host.button = PAD_TRIGGER_L | PAD_TRIGGER_R;
    host.triggerLeft = 196;
    host.triggerRight = 219;
    host.stickX = -127;
    host.stickY = 127;
    host.substickX = -63;
    host.substickY = 64;
    PAD__Read_HLE(1);
    Check(pads[1] == (PAD_TRIGGER_L | PAD_TRIGGER_R) && pads[6] == 196 && pads[7] == 219,
          "native trigger clicks preserve independent analog travel");
    Check(pads[2] == 0x81 && pads[3] == 127 && pads[4] == 0xc1 && pads[5] == 64,
          "signed stick samples reach the guest unchanged");

    host.triggerLeft = host.triggerRight = 255;
    PAD__Read_HLE(1);
    Check(pads[6] == 255 && pads[7] == 255, "mapped full pulls reach the guest");

    g_rumble |= PAD_CHAN2_BIT;
    g_hostPads[2].button = PAD_BUTTON_B;
    host.err = PAD_ERR_NO_CONTROLLER;
    Check(PAD__Read_HLE(1) == PAD_CHAN2_BIT && ClearedWithError(pads, 0xff),
          "disconnect clears stale input and device rumble");
    auto* other = pads + 2 * PadStatusContract::kGuestStatusSize;
    Check(other[0] == 2 && other[10] == 0, "disconnect leaves other pads intact");
    host.err = PAD_ERR_NOT_READY;
    Check(PAD__Read_HLE(1) == PAD_CHAN2_BIT && ClearedWithError(pads, 0xfe),
          "pending reset withholds input and rumble");
    host.err = PAD_ERR_TRANSFER;
    Check(PAD__Read_HLE(1) == (PAD_CHAN0_BIT | PAD_CHAN2_BIT) && ClearedWithError(pads, 0xfd),
          "transfer failure clears input but preserves reported rumble support");
    host.err = PAD_ERR_NONE;
    Check(PAD__Read_HLE(1) == (PAD_CHAN0_BIT | PAD_CHAN2_BIT) && pads[6] == 255 && pads[10] == 0,
          "reconnection restores input and rumble");
    return g_failures == 0 ? 0 : 1;
}
