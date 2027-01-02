#pragma once

#include "game_info.h"
#include "isa/big_endian.h"
#include "nand_guest_path.h"
#include "nand_settings.h"
#include "sc_settings.h"

#include <array>
#include <cstring>
#include <ctime>
#include <fstream>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

namespace RuntimeNetplayNand {

// the normal first-boot seed is wall time. this gives all peers serial 000000001
// and the same virtual mac address.
inline constexpr std::time_t kSerialSeed = 1;

// the launcher owns the empty parent. creating a fixed child claims it for
// exactly one process, even if two launches race through the emptiness check.
inline std::optional<std::filesystem::path> ClaimRoot(const std::filesystem::path& directory,
                                                      const std::filesystem::path& managed,
                                                      const std::filesystem::path& configured) {
    namespace fs = std::filesystem;
    if (!directory.is_absolute() || directory == directory.root_path()) return std::nullopt;
    for (const auto& part : directory) {
        if (part == "." || part == "..") return std::nullopt;
    }
    const auto path = directory.has_filename() ? directory : directory.parent_path();
#ifdef _WIN32
    if (path.root_name().native().size() != 2 ||
        (GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return std::nullopt;
#endif
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(path, ec)) || !fs::is_empty(path, ec) || ec) return std::nullopt;
    const auto parent = fs::canonical(path, ec);
    if (ec) return std::nullopt;
    for (const auto* offline : {&managed, &configured}) {
        if (offline->empty()) continue;
        const auto other = fs::weakly_canonical(*offline, ec);
        if (ec || RuntimeNandGuestPath::Includes(other, parent) ||
            RuntimeNandGuestPath::Includes(parent, other)) return std::nullopt;
    }
    const auto root = parent / "NAND";
    if (!fs::create_directory(root, ec)) return std::nullopt;
    return root;
}

// why a network recording can't start from this nand, or null when it can. it goes online, so it has
// to be a throwaway console of its own.
inline const char* CaptureProblem(const std::filesystem::path& nand, const std::filesystem::path& managed,
                                  const std::filesystem::path& configured) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto path = fs::canonical(nand, ec);
    if (ec) return "it can't be opened";
    for (const auto* own : {&managed, &configured}) {
        if (own->empty()) continue;
        const auto other = fs::weakly_canonical(*own, ec);
        if (ec || RuntimeNandGuestPath::Includes(other, path) || RuntimeNandGuestPath::Includes(path, other))
            return "it is the player's own";
    }
    if (fs::exists(path.parent_path() / "recording.toml", ec) || ec) return "it belongs to another recording";
    const auto settings = RuntimeNandSettings::Read(path);
    if (!settings || !RuntimeNandSettings::HasIdentity(*settings)) return "it has no console identity (setting.txt)";
    if (settings->at("SERNO") == RuntimeNandSettings::GenerateSerial(kSerialSeed))
        return "it has the serial number that all offline recordings and rooms share";
    return nullptr;
}

// seed the guest sdk's own settings reader as well as the hle accessors.
inline bool WriteSysconf(const std::filesystem::path& root, char region) {
    const uint8_t language = region == 'J' ? 0 : region == 'K' ? 9 : 1;
    const std::array<std::pair<std::string_view, uint8_t>, 3> settings{{
        {"IPL.LNG", language}, {"IPL.AR", 1}, {"IPL.E60", static_cast<uint8_t>(RuntimeSc::EuRgb60Mode(region))},
    }};
    std::array<uint8_t, 0x4000> bytes{'S', 'C', 'v', '0'};
    BigEndian::Write16(bytes.data() + 4, static_cast<uint16_t>(settings.size()));
    size_t index = 6;
    uint16_t offset = static_cast<uint16_t>(6 + 2 * (settings.size() + 1));
    for (const auto& [name, value] : settings) {
        BigEndian::Append16(bytes.data(), index, offset);
        // type 3 is a byte. the low five bits encode name length minus one.
        bytes[offset++] = static_cast<uint8_t>((3 << 5) | (name.size() - 1));
        for (const auto c : name) bytes[offset++] = static_cast<uint8_t>(c);
        bytes[offset++] = value;
    }
    BigEndian::Write16(bytes.data() + index, offset);
    std::memcpy(bytes.data() + bytes.size() - 4, "SCed", 4);

    std::error_code ec;
    const auto directory = root / "shared2/sys";
    std::filesystem::create_directories(directory, ec);
    if (ec) return false;
    std::ofstream output(directory / "SYSCONF", std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    output.close();
    return static_cast<bool>(output);
}

} // namespace RuntimeNetplayNand
