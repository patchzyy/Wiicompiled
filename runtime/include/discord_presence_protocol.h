#pragma once

#include "discord_presence.h"

#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

// Discord IPC JSON for the activity and join contracts, kept free of pipe I/O so it is testable.
namespace DiscordPresence::Protocol {

inline std::string EscapeJson(std::string_view value) {
    std::string escaped;
    escaped.reserve(value.size());
    for (const unsigned char ch : value) {
        switch (ch) {
        case '\\': escaped += "\\\\"; break;
        case '\"': escaped += "\\\""; break;
        case '\b': escaped += "\\b"; break;
        case '\f': escaped += "\\f"; break;
        case '\n': escaped += "\\n"; break;
        case '\r': escaped += "\\r"; break;
        case '\t': escaped += "\\t"; break;
        default:
            if (ch < 0x20) {
                static constexpr char kHex[] = "0123456789abcdef";
                escaped += "\\u00";
                escaped += kHex[ch >> 4];
                escaped += kHex[ch & 0x0f];
            } else {
                escaped += static_cast<char>(ch);
            }
        }
    }
    return escaped;
}

inline void AppendJsonString(std::ostringstream& output, bool& hasValue, std::string_view key, std::string_view value) {
    if (value.empty()) {
        return;
    }
    if (hasValue) {
        output << ',';
    }
    output << '\"' << key << "\":\"" << EscapeJson(value) << '\"';
    hasValue = true;
}

// Discord only offers "Invite to play" / "Ask to Join" when the activity carries a party id, a
// party size that still has room, and a join secret.
inline std::string BuildActivityPayload(const Activity& activity, const JoinInfo& join, long pid) {
    std::ostringstream json;
    json << "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"wiicompiled\",\"args\":{\"pid\":" << pid << ",\"activity\":{";
    bool hasActivityField = false;
    AppendJsonString(json, hasActivityField, "details", activity.details);
    AppendJsonString(json, hasActivityField, "state", activity.state);
    const auto appendSection = [&](std::string_view name, const auto& append) {
        if (hasActivityField) {
            json << ',';
        }
        json << '\"' << name << "\":{";
        append();
        json << '}';
        hasActivityField = true;
    };
    const bool hasAssets = !activity.largeImageKey.empty() || !activity.largeImageText.empty() ||
                           !activity.smallImageKey.empty() || !activity.smallImageText.empty();
    if (hasAssets) {
        appendSection("assets", [&] {
            bool hasAsset = false;
            AppendJsonString(json, hasAsset, "large_image", activity.largeImageKey);
            AppendJsonString(json, hasAsset, "large_text", activity.largeImageText);
            AppendJsonString(json, hasAsset, "small_image", activity.smallImageKey);
            AppendJsonString(json, hasAsset, "small_text", activity.smallImageText);
        });
    }
    if (activity.startTimestamp > 0 || activity.endTimestamp > 0) {
        appendSection("timestamps", [&] {
            if (activity.startTimestamp > 0) {
                json << "\"start\":" << activity.startTimestamp;
            }
            if (activity.endTimestamp > 0) {
                if (activity.startTimestamp > 0) {
                    json << ',';
                }
                json << "\"end\":" << activity.endTimestamp;
            }
        });
    }
    const bool joinable = join.IsJoinable();
    uint32_t partySize = activity.partySize;
    uint32_t partyMax = activity.partyMax;
    if (joinable) {
        // An invite needs a party with room left; presence refreshes its counts less often than the
        // invite, so a lobby the host just opened can still report none.
        partySize = partySize == 0 ? 1 : partySize;
        partyMax = partyMax > partySize ? partyMax : partySize + 1;
    }
    const bool hasPartySize = partySize > 0 && partyMax > 0;
    if (hasPartySize || joinable) {
        appendSection("party", [&] {
            bool hasPartyField = false;
            if (joinable) {
                AppendJsonString(json, hasPartyField, "id", join.partyId);
            }
            if (hasPartySize) {
                if (hasPartyField) {
                    json << ',';
                }
                json << "\"size\":[" << partySize << ',' << partyMax << ']';
            }
        });
    }
    if (joinable) {
        appendSection("secrets", [&] {
            bool hasSecret = false;
            AppendJsonString(json, hasSecret, "join", join.secret);
        });
    }
    if (hasActivityField) {
        json << ',';
    }
    json << "\"instance\":false}}}";
    return json.str();
}

inline std::string BuildSubscribePayload(std::string_view event) {
    return std::string("{\"cmd\":\"SUBSCRIBE\",\"evt\":\"") + std::string(event) +
           "\",\"nonce\":\"wiicompiled-" + std::string(event) + "\",\"args\":{}}";
}

// Reads the JSON string value that starts right after `key` ("key":"value"), undoing escapes.
inline std::optional<std::string> ReadJsonStringField(std::string_view json, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    size_t position = json.find(needle);
    if (position == std::string_view::npos) {
        return std::nullopt;
    }
    position += needle.size();
    while (position < json.size() && (json[position] == ' ' || json[position] == '\t' || json[position] == ':')) {
        ++position;
    }
    if (position >= json.size() || json[position] != '\"') {
        return std::nullopt;
    }
    std::string value;
    for (++position; position < json.size(); ++position) {
        const char ch = json[position];
        if (ch == '\"') {
            return value;
        }
        if (ch != '\\') {
            value += ch;
            continue;
        }
        if (++position >= json.size()) {
            return std::nullopt;
        }
        switch (json[position]) {
        case 'n': value += '\n'; break;
        case 'r': value += '\r'; break;
        case 't': value += '\t'; break;
        case 'b': value += '\b'; break;
        case 'f': value += '\f'; break;
        case 'u':
            // Secrets this runtime hands out are ASCII; anything else is not ours to accept.
            return std::nullopt;
        default: value += json[position]; break;
        }
    }
    return std::nullopt;
}

// The secret from an ACTIVITY_JOIN dispatch, sent when the local user accepts an invite.
inline std::optional<std::string> ExtractActivityJoinSecret(std::string_view json) {
    const auto command = ReadJsonStringField(json, "cmd");
    const auto event = ReadJsonStringField(json, "evt");
    if (!command || *command != "DISPATCH" || !event || *event != "ACTIVITY_JOIN") {
        return std::nullopt;
    }
    const size_t data = json.find("\"data\"");
    if (data == std::string_view::npos) {
        return std::nullopt;
    }
    auto secret = ReadJsonStringField(json.substr(data), "secret");
    if (!secret || secret->empty() || secret->size() > kMaxJoinSecretLength) {
        return std::nullopt;
    }
    return secret;
}

} // namespace DiscordPresence::Protocol
