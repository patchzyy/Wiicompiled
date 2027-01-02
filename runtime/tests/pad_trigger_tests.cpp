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
bool g_netplay = false;
bool g_keyboard = false;
uint32_t g_selected = 7, g_assigned = 7;
u32 g_motorPort = PAD_CHANMAX;

// raw buttons can stay held while aurora has captured their input.
[[maybe_unused]] bool TestGamepadButton(SDL_Gamepad*, SDL_GamepadButton button) {
    return button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER || button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
}
}

#define SDL_GetGamepadButton TestGamepadButton
#include "../src/hle/input/pad.cpp"
#undef SDL_GetGamepadButton

namespace Netplay {
InputDetail::LocalController controller;
std::array<InputDetail::Pad, 4> replayPads{};
bool Active() noexcept { return g_netplay; }
unsigned LocalSlot() noexcept { return 3; }
bool InputDetail::LocalPadConnected() { return controller.UsesPad(g_selected, g_assigned); }
const InputDetail::Pad& InputDetail::PadForSlot(size_t slot) { return replayPads.at(slot); }
}

namespace Wiimote {
bool OwnsGamepad(uint32_t port) { return port == 1; }
}

namespace InputBindings {
bool InputBlocked() noexcept { return false; }
void Apply(PADStatus*) noexcept {}
}

BOOL PADInit() { g_initialized = true; return TRUE; }
void PADSetKeyboardActive(u32 port, BOOL active) { if (port == 0) g_keyboard = active != FALSE; }
BOOL PADReset(u32) { return TRUE; }
BOOL PADRecalibrate(u32) { return TRUE; }
void PADControlMotor(u32 port, u32) { g_motorPort = port; }
u32 PADRead(PADStatus* pads) {
    if (!g_initialized) return 0;
    std::copy(g_hostPads.begin(), g_hostPads.end(), pads);
    if (g_keyboard) pads[0] = {};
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

    using Netplay::InputDetail::LocalController;
    using Netplay::InputDetail::CapturePad;
    g_keyboard = true;
    Check(PAD__Read_HLE(1) == (PAD_CHAN0_BIT | PAD_CHAN2_BIT) && g_keyboard && pads[6] == 0,
          "offline reads leave the saved keyboard mode active");
    g_netplay = true;
    Check(PAD__Read_HLE(1) == 0 && ClearedWithError(pads, 0xff), "netplay waits for the first synchronized sample");
    for (auto selector : {"", "mapped:", "gamecube:", "invalid:pad", "physical", "mapped:pad:2"}) {
        Netplay::controller = LocalController::Parse(selector);
        const auto sample = CapturePad();
        Check(ClearedWithError(sample.status.data(), 0xff) && !sample.rumble && g_keyboard,
              "headless and remote sessions never submit an extra gamecube pad");
    }
    Check(Netplay::controller.source == LocalController::Source::Mapped && Netplay::controller.deviceId == "pad:2",
          "mapped remotes keep the selected gamepad ordinal");
    Check(LocalController::Parse("physical").source == LocalController::Source::Physical,
          "physical input stays on the launcher's remote slot");
    Netplay::controller = LocalController::Parse("gamecube:pad:2");
    g_assigned = 8;
    Check(ClearedWithError(CapturePad().status.data(), 0xff) && g_keyboard,
          "an unrelated pad on port zero cannot take over");
    g_selected = g_assigned = 0;
    Check(ClearedWithError(CapturePad().status.data(), 0xff), "no controller stays disconnected in keyboard mode");
    g_selected = g_assigned = 12;
    Netplay::replayPads[3] = CapturePad();
    Check(!g_keyboard && Netplay::controller.deviceId == "pad:2" && Netplay::replayPads[3].status[6] == 255,
          "the selected gamepad reconnects with its mapping despite saved keyboard mode");
    Netplay::replayPads[1] = Netplay::replayPads[3];
    host.triggerLeft = 0;
    Check(PAD__Read_HLE(1) == (PAD_CHAN1_BIT | PAD_CHAN3_BIT) && ClearedWithError(pads, 0xff) &&
          hidden[6] == 255 && pads[3 * PadStatusContract::kGuestStatusSize + 6] == 255,
          "the local mapping cannot override synchronized slots between retraces");
    PAD__ControlMotor_HLE(1, PAD_MOTOR_RUMBLE);
    Check(g_motorPort == PAD_CHANMAX, "a remote player's rumble stays off local hardware");
    g_assigned = 13;
    PAD__ControlMotor_HLE(3, PAD_MOTOR_RUMBLE);
    Check(g_motorPort == PAD_CHANMAX, "delayed rumble cannot reach a replacement gamepad");
    g_assigned = g_selected;
    PAD__ControlMotor_HLE(3, PAD_MOTOR_RUMBLE);
    Check(g_motorPort == 0, "netplay routes local rumble to the source controller");

    g_netplay = false;
    PADSetKeyboardActive(0, FALSE);
    host.triggerLeft = 77;
    Netplay::replayPads = {};
    PAD__Read_HLE(1);
    const std::array<uint8_t, PAD_CHANMAX * PadStatusContract::kGuestStatusSize> offline = [&] {
        std::array<uint8_t, PAD_CHANMAX * PadStatusContract::kGuestStatusSize> copy{};
        std::copy_n(pads, copy.size(), copy.begin());
        return copy;
    }();
    const auto captured = Netplay::InputDetail::CaptureLocalPads();
    for (size_t i = 0; i < captured.size(); ++i) {
        Check(std::equal(captured[i].status.begin(), captured[i].status.end(),
                         offline.begin() + i * PadStatusContract::kGuestStatusSize),
              "a recording keeps every port as an offline game sees it");
    }
    Check(captured[0].status[6] == 77 && captured[2].rumble && !captured[1].rumble, "a recording keeps the connected pads");

    for (const auto mode : {Replay::Mode::Record, Replay::Mode::Play}) {
        Replay::mode = mode;
        Netplay::replayPads = captured;
        host.triggerLeft = 5;
        PAD__Read_HLE(1);
        Check(pads[6] == 77, "a replay only shows the inputs of this frame");
        g_motorPort = PAD_CHANMAX;
        PAD__ControlMotor_HLE(0, PAD_MOTOR_RUMBLE);
        Check((g_motorPort == 0) == (mode == Replay::Mode::Record), "a playback leaves the real controllers alone");
    }
    Replay::mode = Replay::Mode::Off;
    return g_failures == 0 ? 0 : 1;
}
