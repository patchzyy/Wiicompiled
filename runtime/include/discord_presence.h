#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// Host implementation of Dolphin's /dev/dolphin Discord contract. The guest
// sends only strings and big-endian integer fields; the IPC wire protocol is
// owned here so translated game code never needs host SDK headers.
namespace DiscordPresence {

// Discord rejects party ids and secrets longer than this.
inline constexpr size_t kMaxJoinSecretLength = 128;

struct Activity {
    std::string details;
    std::string state;
    std::string largeImageKey;
    std::string largeImageText;
    std::string smallImageKey;
    std::string smallImageText;
    int64_t startTimestamp = 0;
    int64_t endTimestamp = 0;
    uint32_t partySize = 0;
    uint32_t partyMax = 0;
};

// What the game offers through Discord's "Invite to play" / "Ask to Join". It is a WiiCompiled
// extension of the Dolphin contract: real Dolphin has no way to carry it.
struct JoinInfo {
    std::string partyId;
    std::string secret;

    bool IsJoinable() const {
        return !partyId.empty() && !secret.empty() && partyId.size() <= kMaxJoinSecretLength &&
               secret.size() <= kMaxJoinSecretLength;
    }
    bool operator==(const JoinInfo& other) const {
        return partyId == other.partyId && secret == other.secret;
    }
};

void Initialize(const std::string& basicClientId, const std::string& basicTitle);
void SetClient(const std::string& clientId);
void SetActivity(Activity activity);
// An empty secret withdraws the invite.
void SetJoin(JoinInfo join);
// The secret of an invite the local user accepted in Discord, or empty. A non-zero wait only
// applies when Wheel Wizard launched the game for such an invite, since Discord delivers it
// shortly after the game connects.
std::string TakeJoinSecret(uint32_t waitMilliseconds);
void Reset();
void Shutdown();

} // namespace DiscordPresence
