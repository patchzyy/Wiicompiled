#pragma once

#include "wiimote_host.h"

#include <array>
#include <atomic>

namespace Wiimote {

inline constexpr uint16_t kButtonMask = 0x1F9F;

RemoteBackend& PhysicalRemotes();
struct PhysicalPlayer {
    uint32_t connection = 0;
    bool parked = false;
};
using PhysicalPlayers = std::array<PhysicalPlayer, Bluetooth::kRemoteSlots>;
enum class PlayerAssignment { Update, Launch, LaunchNetplay };
bool AssignPhysicalPlayers(const PhysicalPlayers& players, PlayerAssignment assignment);
void ReleaseNetplayRemote();
void DisconnectPhysicalConnection(uint32_t connection);
// inGame lets a remote that is alone between games become player one
void StartPhysical(bool shared, bool (*autoPair)(), bool (*rumble)(), uint8_t (*reservedSlots)(),
                   std::atomic<bool>* inGame = nullptr, bool netplay = false);
// release only closes the hid handles so another process can take over
void StopPhysical(bool releaseOnly = false);
void ResetPhysicalSession();
void RefreshPhysicalReservation();

} // namespace Wiimote
