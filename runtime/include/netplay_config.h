#pragma once

#include <cstdlib>
#include <filesystem>
#include <optional>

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

} // namespace RuntimeConfigFile
