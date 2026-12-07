// Used instead of steam_input_layout.cpp when MKW_ENABLE_STEAM_INPUT_LAYOUT is OFF, for
// platforms without a Steam client.
#include "steam_input_layout.h"

namespace SteamInputLayout {

void Initialize(bool, uint32_t) {}
void HandleEvents(const AuroraEvent*) {}
void Release() noexcept {}

} // namespace SteamInputLayout
