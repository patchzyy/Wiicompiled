#include "discord_presence_protocol.h"

#include <cstdio>
#include <stdexcept>
#include <string>

namespace {

using namespace DiscordPresence;
using namespace DiscordPresence::Protocol;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

Activity LobbyActivity() {
    Activity activity;
    activity.details = "In a WiFi menu";
    activity.partySize = 3;
    activity.partyMax = 12;
    return activity;
}

void CheckActivityWithoutJoin() {
    const std::string json = BuildActivityPayload(LobbyActivity(), JoinInfo{}, 42);
    Require(Contains(json, "\"party\":{\"size\":[3,12]}"), "plain party keeps only its size");
    Require(!Contains(json, "secrets"), "no secrets without an invite");
    Require(Contains(json, "\"pid\":42"), "pid");
}

void CheckActivityWithJoin() {
    const JoinInfo join{"rr-froom-1", "rr1:123456789012:00abcdef"};
    const std::string json = BuildActivityPayload(LobbyActivity(), join, 7);
    Require(Contains(json, "\"party\":{\"id\":\"rr-froom-1\",\"size\":[3,12]}"), "party id beside its size");
    Require(Contains(json, "\"secrets\":{\"join\":\"rr1:123456789012:00abcdef\"}"), "join secret");
    Require(Contains(json, "\"instance\":false}}}"), "payload stays closed");
}

void CheckJoinAlwaysHasRoomInTheParty() {
    Activity justOpened = LobbyActivity();
    justOpened.partySize = 0;
    justOpened.partyMax = 0;
    const JoinInfo join{"party", "secret"};
    Require(Contains(BuildActivityPayload(justOpened, join, 1), "\"size\":[1,2]"), "empty count still invitable");
    Activity full = LobbyActivity();
    full.partySize = 12;
    Require(Contains(BuildActivityPayload(full, join, 1), "\"size\":[12,13]"), "stale full count still invitable");
    Require(!Contains(BuildActivityPayload(justOpened, JoinInfo{}, 1), "party"), "no party without count or invite");
}

void CheckIncompleteJoinIsDropped() {
    Require(!JoinInfo{"", "secret"}.IsJoinable(), "missing party id");
    Require(!JoinInfo{"party", ""}.IsJoinable(), "missing secret");
    Require(!JoinInfo{"party", std::string(kMaxJoinSecretLength + 1, 'a')}.IsJoinable(), "secret too long");
    const std::string json = BuildActivityPayload(LobbyActivity(), JoinInfo{"party", ""}, 1);
    Require(!Contains(json, "secrets") && !Contains(json, "\"id\""), "incomplete invite is not advertised");
}

void CheckJoinDispatch() {
    const std::string dispatch =
        "{\"cmd\":\"DISPATCH\",\"data\":{\"secret\":\"rr1:123456789012:00abcdef\"},\"evt\":\"ACTIVITY_JOIN\",\"nonce\":null}";
    const auto secret = ExtractActivityJoinSecret(dispatch);
    Require(secret && *secret == "rr1:123456789012:00abcdef", "join secret from dispatch");

    const std::string spaced =
        "{\"cmd\": \"DISPATCH\", \"evt\": \"ACTIVITY_JOIN\", \"data\": {\"secret\": \"a\\\\b\\\"c\"}}";
    const auto unescaped = ExtractActivityJoinSecret(spaced);
    Require(unescaped && *unescaped == "a\\b\"c", "escaped secret");
}

void CheckOtherFramesAreIgnored() {
    Require(!ExtractActivityJoinSecret("{\"cmd\":\"SET_ACTIVITY\",\"data\":{\"secret\":\"x\"},\"evt\":null}"),
            "command reply");
    Require(!ExtractActivityJoinSecret(
                "{\"cmd\":\"DISPATCH\",\"data\":{\"user\":{\"id\":\"1\"}},\"evt\":\"ACTIVITY_JOIN_REQUEST\"}"),
            "join request");
    Require(!ExtractActivityJoinSecret("{\"cmd\":\"DISPATCH\",\"evt\":\"ACTIVITY_JOIN\",\"data\":{}}"),
            "join without secret");
    Require(!ExtractActivityJoinSecret("{\"cmd\":\"DISPATCH\",\"evt\":\"ACTIVITY_JOIN\",\"data\":{\"secret\":\"\\u0041\"}}"),
            "unicode escapes are rejected");
}

void CheckSubscribe() {
    const std::string json = BuildSubscribePayload("ACTIVITY_JOIN");
    Require(Contains(json, "\"cmd\":\"SUBSCRIBE\"") && Contains(json, "\"evt\":\"ACTIVITY_JOIN\""), "subscribe");
}

} // namespace

int main() {
    try {
        CheckActivityWithoutJoin();
        CheckActivityWithJoin();
        CheckJoinAlwaysHasRoomInTheParty();
        CheckIncompleteJoinIsDropped();
        CheckJoinDispatch();
        CheckOtherFramesAreIgnored();
        CheckSubscribe();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "discord_presence_protocol_tests failed: %s\n", error.what());
        return 1;
    }
    std::puts("discord_presence_protocol_tests passed");
    return 0;
}
