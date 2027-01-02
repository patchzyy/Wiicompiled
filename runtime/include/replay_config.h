#pragma once

#include "netplay_config.h"

#include <cstdlib>
#include <filesystem>
#include <optional>

namespace RuntimeConfigFile {

// a developer recording or playback. the session file is named before main reads any setting.
inline const std::optional<std::filesystem::path>& ReplaySessionFile() {
    static const auto file = []() -> std::optional<std::filesystem::path> {
#ifdef _WIN32
        const auto* path = _wgetenv(L"WIICOMPILED_REPLAY");
#else
        const auto* path = std::getenv("WIICOMPILED_REPLAY");
#endif
        return path && *path ? std::optional(std::filesystem::path(path)) : std::nullopt;
    }();
    return file;
}

// stays true for a broken session file, so it can never touch the player's own data.
inline bool ReplayRequested() {
    return ReplaySessionFile().has_value();
}

// this process owns its nand and must not hand anything to another one.
inline bool IsolatedSession() {
    return NetplayRequested() || ReplayRequested();
}

} // namespace RuntimeConfigFile
