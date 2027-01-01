#pragma once

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace RuntimeNandGuestPath {

inline bool Aliases(const std::filesystem::path& path, const std::filesystem::path& candidate) {
    std::error_code ec;
    return !candidate.empty() && std::filesystem::equivalent(path, candidate, ec);
}

inline bool Includes(const std::filesystem::path& path, const std::filesystem::path& candidate) {
    if (path.empty() || candidate.empty()) return false;
    if (std::mismatch(path.begin(), path.end(), candidate.begin(), candidate.end()).first == path.end() ||
        Aliases(path, candidate)) return true;
    // a directory may have another spelling on a case-insensitive host.
    std::error_code ec;
    if (!std::filesystem::is_directory(path, ec)) return false;
    for (auto parent = candidate.parent_path(); !parent.empty(); parent = parent.parent_path()) {
        if (Aliases(path, parent)) return true;
        if (parent == parent.root_path()) break;
    }
    return false;
}

inline std::string_view WorkingDirectory(std::string_view buffer) {
    const auto end = buffer.find('\0');
    if (end == std::string_view::npos || !end || buffer.front() != '/') return {};
    return buffer.substr(0, end);
}

// A guest path component may only ever name an entry directly inside the directory it is
// appended to. ':' is refused on every host so a profile behaves the same everywhere: on
// Windows it forms a drive prefix ("C:"), which std::filesystem appends by *replacing* the
// path built so far, and an NTFS stream name ("file:stream").
inline bool IsSafeComponent(std::string_view component) {
    if (component.empty() || component == "." || component == "..") {
        return false;
    }
    if (component.find_first_of(":/\\") != std::string_view::npos ||
        component.find('\0') != std::string_view::npos) {
        return false;
    }
    // Belt and braces for any other host spelling of a root.
    const std::filesystem::path part{std::string(component)};
    return !part.has_root_name() && !part.has_root_directory();
}

// Appends a '/'-separated guest path below `root`, one component at a time. Empty
// components (leading, trailing or doubled slashes) are skipped; nullopt when any
// component could leave `root`.
inline std::optional<std::filesystem::path> AppendBelowRoot(const std::filesystem::path& root,
                                                            std::string_view guestPath) {
    std::filesystem::path hostPath = root;
    size_t cursor = 0;
    while (cursor < guestPath.size()) {
        const size_t slash = guestPath.find('/', cursor);
        const size_t end = slash == std::string_view::npos ? guestPath.size() : slash;
        if (end != cursor) {
            const std::string_view component = guestPath.substr(cursor, end - cursor);
            if (!IsSafeComponent(component)) {
                return std::nullopt;
            }
            hostPath /= std::filesystem::path{std::string(component)};
        }
        cursor = end + 1;
    }
    return hostPath;
}

} // namespace RuntimeNandGuestPath
