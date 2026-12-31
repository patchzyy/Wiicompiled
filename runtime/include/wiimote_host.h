#pragma once

// Physical Wii Remotes on the PC. Each one is attached to one of the four
// virtual remotes of the emulated Bluetooth controller and its HID reports are
// passed through unchanged, so the game's own WPAD/KPAD drive it (IR, speaker,
// rumble, extensions, battery).

#include "bluetooth/bt_controller.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace Wiimote {

struct SlotInfo {
    bool attached = false;
    // The game disconnected it and the platform could not power it off; any
    // button wakes it up again.
    bool asleep = false;
    Bluetooth::LinkState link = Bluetooth::LinkState::Down;
    std::string model;     // "Wii Remote" / "Wii Remote Plus"
    std::string extension; // empty when none
    int battery = -1;      // 0..4 like the game's battery bars, -1 unknown
    uint32_t connection = 0; // new every time a remote connects to the pc
    bool parked = false; // launcher keeps this remote connected without giving it to the game
};

struct PairingInfo {
    bool supported = false; // this platform can discover and pair remotes itself
    bool searching = false;
    std::string status;     // last pairing outcome, for the overlay
};

// lifecycle and overlay controls shared by local and launcher-managed remotes
class RemoteBackend : public Bluetooth::RemoteHost {
public:
    virtual SlotInfo Slot(size_t slot) = 0;
    virtual PairingInfo Pairing() = 0;
    virtual void StartPairing() = 0;
    virtual void Disconnect(size_t slot) = 0;
    virtual size_t Waiting() = 0;
    virtual std::string Notice() = 0;
};

// Must run before SDL's joystick subsystem starts (aurora_initialize).
void ConfigureSdlHints(bool enabled);
// Starts device scanning when Wii Remotes are enabled.
void Initialize();
void SampleGamepad();
bool OwnsGamepad(uint32_t port);
// release the service connection or power off locally owned remotes
void Shutdown();

Bluetooth::RemoteHost& Host();

SlotInfo Slot(size_t slot);
PairingInfo Pairing();
// The console's SYNC button: look for remotes in pairing mode for a while.
void StartPairing();
// Ends the game's connection to the remote on `slot` and powers it off.
void Disconnect(size_t slot);
// Setup problems worth showing (kernel driver, missing permissions), else empty.
std::string PlatformNotice();
// Connected remotes waiting for a free player slot.
size_t WaitingRemotes();

} // namespace Wiimote
