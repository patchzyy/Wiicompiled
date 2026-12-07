// Used instead of discord_presence.cpp when MKW_ENABLE_DISCORD_PRESENCE is OFF, for
// platforms without a Discord client. The guest's /dev/dolphin Discord requests are
// accepted and dropped, so game code needs no changes.
#include "discord_presence.h"

namespace DiscordPresence {

void Initialize(const std::string&, const std::string&) {}
void SetClient(const std::string&) {}
void SetActivity(Activity) {}
void SetJoin(JoinInfo) {}
std::string TakeJoinSecret(uint32_t) { return {}; }
void Reset() {}
void Shutdown() {}

} // namespace DiscordPresence
