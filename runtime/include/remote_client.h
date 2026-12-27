#pragma once

#include "wiimote_host.h"

namespace Wiimote {

RemoteBackend* ConnectRemoteService(bool (*rumble)(), bool (*autoPair)());
void ReserveRemoteSlot(bool reserved);
void DisconnectRemoteService();

} // namespace Wiimote
