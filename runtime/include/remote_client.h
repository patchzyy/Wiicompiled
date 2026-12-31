#pragma once

#include "wiimote_host.h"

namespace Wiimote {

RemoteBackend* ConnectRemoteService(bool (*rumble)(), bool (*autoPair)());
void ReserveRemoteSlots(uint8_t mask);
void DisconnectRemoteService();

} // namespace Wiimote
