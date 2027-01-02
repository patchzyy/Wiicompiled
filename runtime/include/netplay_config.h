#pragma once

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace RuntimeConfigFile {

inline std::optional<std::filesystem::path> ParseNetplayDirectory(
    const std::filesystem::path::value_type* token, const std::filesystem::path::value_type* path) {
    if (!token && !path) return std::nullopt;
    // a partial launch must never fall back to an offline profile.
    if (!token || !*token || !path) return std::filesystem::path{};
    return std::filesystem::path(path);
}

// config is read before main. remember the launch mode even after the session
// consumes its token, without keeping a copy of the token here.
inline const std::optional<std::filesystem::path>& NetplayDirectory() {
    static const auto directory = []() -> std::optional<std::filesystem::path> {
#ifdef _WIN32
        const auto* token = _wgetenv(L"WIICOMPILED_NETPLAY_V1");
        const auto* path = _wgetenv(L"WIICOMPILED_NETPLAY_NAND");
#else
        const auto* token = std::getenv("WIICOMPILED_NETPLAY_V1");
        const auto* path = std::getenv("WIICOMPILED_NETPLAY_NAND");
#endif
        return ParseNetplayDirectory(token, path);
    }();
    return directory;
}

inline bool NetplayRequested() {
    return NetplayDirectory().has_value();
}

// the description of the mod every player in the room agreed on, and the hash of that file.
struct NetplayMod {
    std::filesystem::path path;
    std::string sha256;
};

inline std::optional<NetplayMod> ParseNetplayMod(const std::filesystem::path::value_type* path, const char* sha256) {
    const bool hasPath = path && *path;
    const bool hasHash = sha256 && *sha256;
    if (!hasPath && !hasHash) return std::nullopt;
    // half a description can't be trusted. an empty path fails when it is opened.
    if (!hasPath || !hasHash) return NetplayMod{};
    return NetplayMod{path, sha256};
}

inline const std::optional<NetplayMod>& SessionMod() {
    static const auto mod = [] {
#ifdef _WIN32
        const auto* path = _wgetenv(L"WIICOMPILED_NETPLAY_MOD");
#else
        const auto* path = std::getenv("WIICOMPILED_NETPLAY_MOD");
#endif
        return ParseNetplayMod(path, std::getenv("WIICOMPILED_NETPLAY_MOD_SHA256"));
    }();
    return mod;
}

// the player went back to an older build, whose code files may be gone from the pack. the launcher
// sets this for a single start, in a room as well.
inline bool ParseModSnapshot(const char* value) {
    return value && std::string_view(value) == "1";
}

inline bool ModSnapshotRequested() {
    static const bool requested = ParseModSnapshot(std::getenv("WIICOMPILED_MOD_SNAPSHOT"));
    return requested;
}

} // namespace RuntimeConfigFile
