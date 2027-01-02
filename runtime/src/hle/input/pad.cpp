#include "recomp_mod_loader.h"
#include "hle_stubs.h"
#include "memory.h"
#include "hle/controller_status_contract.h"
#include "game_hooks.h"
#include "input_bindings.h"
#include "netplay_input.h"
#include "netplay_session.h"
#include "replay.h"
#include "wiimote_host.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

#include <dolphin/pad.h>

namespace {

std::atomic<bool> g_rumbleEnabled{true};

PadStatusContract::GuestStatus EncodePadStatus(const PADStatus& status) {
    return PadStatusContract::Encode({
        status.button,
        status.stickX,
        status.stickY,
        status.substickX,
        status.substickY,
        status.triggerL,
        status.triggerR,
        status.analogA,
        status.analogB,
        status.err,
    });
}

void WritePadStatus(uint32_t base, const PadStatusContract::GuestStatus& guestStatus) {
    uint8_t* dst = Memory::GetPointer(base, guestStatus.size());
    std::memcpy(dst, guestStatus.data(), guestStatus.size());
    RecompMod::ValidateExecutableRange(base, guestStatus.size());
}

uint32_t ReadLocalPads(PADStatus* statuses) {
    const uint32_t mask = PADRead(statuses);
    InputBindings::Apply(statuses);
    if (g_gameHooks.adjustPads) g_gameHooks.adjustPads(statuses);
    return mask;
}

// every port as an offline game sees it.
uint32_t ReadOfflinePads(PADStatus* statuses) {
    uint32_t rumbleMask = ReadLocalPads(statuses);
    for (uint32_t i = 0; i < PAD_CHANMAX; ++i) {
        const s8 error = Wiimote::OwnsGamepad(i) ? PAD_ERR_NO_CONTROLLER : statuses[i].err;
        if (error == PAD_ERR_NONE) continue;
        statuses[i] = {};
        statuses[i].err = error;
        // a failed transfer can still come from a rumble-capable pad.
        if (error == PAD_ERR_NO_CONTROLLER || error == PAD_ERR_NOT_READY) rumbleMask &= ~(PAD_CHAN0_BIT >> i);
    }
    return rumbleMask;
}

} // namespace

Netplay::InputDetail::Pad Netplay::InputDetail::CapturePad() {
    if (!LocalPadConnected() || !PADInit()) return {};
    // aurora loads the saved keyboard mode on first init. leave its bindings intact.
    PADSetKeyboardActive(0, FALSE);
    PADStatus statuses[PAD_CHANMAX]{};
    const uint32_t mask = ReadLocalPads(statuses);
    if (statuses[0].err != PAD_ERR_NONE) return {};
    return {EncodePadStatus(statuses[0]), (mask & PAD_CHAN0_BIT) != 0};
}

std::array<Netplay::InputDetail::Pad, 4> Netplay::InputDetail::CaptureLocalPads() {
    std::array<Pad, 4> pads;
    if (!PADInit()) return pads;
    PADStatus statuses[PAD_CHANMAX]{};
    const uint32_t mask = ReadOfflinePads(statuses);
    for (uint32_t i = 0; i < pads.size(); ++i) pads[i] = {EncodePadStatus(statuses[i]), (mask & (PAD_CHAN0_BIT >> i)) != 0};
    return pads;
}

extern "C" bool PAD_HLE_RumbleEnabled()
{
    return g_rumbleEnabled.load(std::memory_order_relaxed);
}

extern "C" void PAD_HLE_SetRumbleEnabled(bool enabled)
{
    g_rumbleEnabled.store(enabled, std::memory_order_relaxed);
}

extern "C" uint32_t PAD__Init_HLE()
{
    return PADInit() ? 1u : 0u;
}
PPC_NATIVE_OVERRIDE(PADInit, PAD__Init_HLE, uint32_t, (), ());

// PADRead: gathers every GameCube pad source for the frame and writes the statuses to guest memory.
extern "C" uint32_t PAD__Read_HLE(uint32_t statusPtr)
{
    // the guest can run its own init even when we handle reads. aurora's init is idempotent.
    if (statusPtr == 0 || !PADInit()) {
        return 0;
    }

    // aurora resolves button pulls while preserving native trigger travel and input capture.
    PADStatus statuses[PAD_CHANMAX]{};
    const bool synchronized = Netplay::Active() || Replay::Active();
    uint32_t rumbleMask = synchronized ? 0 : ReadOfflinePads(statuses);

    try {
        for (uint32_t i = 0; i < PAD_CHANMAX; ++i) {
            const auto address = statusPtr + static_cast<uint32_t>(i * PadStatusContract::kGuestStatusSize);
            if (synchronized) {
                const auto& pad = Netplay::InputDetail::PadForSlot(i);
                if (pad.rumble) rumbleMask |= PAD_CHAN0_BIT >> i;
                WritePadStatus(address, pad.status);
                continue;
            }
            WritePadStatus(address, EncodePadStatus(statuses[i]));
        }
    } catch (const Memory::AccessViolation&) {
        return 0;
    }

    return rumbleMask;
}
PPC_NATIVE_OVERRIDE(PADRead, PAD__Read_HLE, uint32_t, (uint32_t statusPtr), (statusPtr));

extern "C" uint32_t PAD__Reset_HLE(uint32_t mask)
{
    return PADReset(mask) ? 1u : 0u;
}
PPC_NATIVE_OVERRIDE(PADReset, PAD__Reset_HLE, uint32_t, (uint32_t mask), (mask));

extern "C" uint32_t PAD__Recalibrate_HLE(uint32_t mask)
{
    return PADRecalibrate(mask) ? 1u : 0u;
}
PPC_NATIVE_OVERRIDE(PADRecalibrate, PAD__Recalibrate_HLE, uint32_t, (uint32_t mask), (mask));

extern "C" void PAD__ControlMotor_HLE(int32_t chan, uint32_t command)
{
    if (Replay::Playing()) return;
    if (Netplay::Active()) {
        if (chan < 0 || chan >= PAD_CHANMAX || static_cast<unsigned>(chan) != Netplay::LocalSlot() ||
            !Netplay::InputDetail::LocalPadConnected()) return;
        if (command == PAD_MOTOR_RUMBLE && !Netplay::InputDetail::PadForSlot(chan).rumble) return;
        chan = 0;
    }
    if (command == PAD_MOTOR_RUMBLE && !g_rumbleEnabled.load(std::memory_order_relaxed)) {
        command = PAD_MOTOR_STOP;
    }
    PADControlMotor(chan, command);
}
PPC_NATIVE_OVERRIDE_VOID(PADControlMotor, PAD__ControlMotor_HLE, (int32_t chan, uint32_t command), (chan, command));
