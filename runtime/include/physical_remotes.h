#pragma once

#include "wiimote_host.h"

namespace Wiimote {

inline constexpr uint16_t kButtonMask = 0x1F9F;

RemoteBackend& PhysicalRemotes();
void StartPhysical(bool shared, bool (*autoPair)(), bool (*rumble)(), bool (*reserveFirst)());
// release only closes the hid handles so another process can take over
void StopPhysical(bool releaseOnly = false);
void ResetPhysicalSession();
void RefreshPhysicalReservation();

} // namespace Wiimote
