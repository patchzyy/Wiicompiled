#pragma once

#include "sc_serial_contract.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace RuntimeNandSettings {

using Settings = std::map<std::string, std::string>;
using Bytes = std::array<uint8_t, 256>;

inline std::filesystem::path FilePath(const std::filesystem::path& root) {
    return root / "title/00000001/00000002/data/setting.txt";
}

// Wii setting.txt is a 256-byte buffer encrypted with a rotating XOR key.
inline Settings Decode(const Bytes& bytes) {
    uint32_t key = 0x73B5DBFAu;
    std::string decoded;
    // raw zero padding can terminate the last field without a newline.
    const auto payloadEnd = std::find_if(bytes.rbegin(), bytes.rend(), [](uint8_t b) { return b != 0; }).base();
    for (auto it = bytes.begin(); it != payloadEnd; ++it) {
        const char value = static_cast<char>(*it ^ static_cast<uint8_t>(key));
        key = (key << 1) | (key >> 31);
        if (value == '\0') {
            break;
        }
        decoded += value == '\r' ? '\n' : value;
    }
    Settings settings;
    for (size_t start = 0; start < decoded.size();) {
        const size_t end = decoded.find('\n', start);
        const std::string line = decoded.substr(start, end - start);
        const size_t equals = line.find('=');
        if (equals != std::string::npos && equals != 0) {
            settings.emplace(line.substr(0, equals), line.substr(equals + 1));
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return settings;
}

// Lists the bad identity fields, or returns an empty string when all are valid.
// This ends up in crash reports: name the problem, never the value.
inline std::string IdentityProblems(const Settings& settings) {
    std::string problems;
    for (const auto& [name, maxSize] : {std::pair{"SERNO", RuntimeScSerial::kMaxDigits},
                                        {"CODE", 5u}, {"AREA", 3u}, {"GAME", 2u}}) {
        const auto field = settings.find(name);
        const bool isSerial = std::string_view(name) == "SERNO";
        const char* problem = nullptr;
        if (field == settings.end()) {
            problem = "missing";
        } else if (field->second.empty()) {
            problem = "empty";
        } else if (field->second.size() > maxSize) {
            problem = "too long";
        } else if (isSerial) {
            const auto serial = RuntimeScSerial::Parse(field->second);
            if (!serial) {
                problem = field->second.find_first_not_of("0123456789") == std::string::npos
                    ? "out of range" : "not a number";
            } else if (*serial == 0) {
                problem = "all zeros";
            }
        }
        if (problem) {
            problems += (problems.empty() ? "" : ", ") + std::string(name) + " " + problem;
        }
    }
    return problems;
}

inline bool HasIdentity(const Settings& settings) {
    return IdentityProblems(settings).empty();
}

// Same rule as IdentityProblems: never include anything read from the file.
inline std::string ContentProblem(const Bytes& bytes) {
    if (std::all_of(bytes.begin(), bytes.end(), [&](uint8_t byte) { return byte == bytes[0]; })) {
        return bytes[0] == 0 ? "file is all zeros" : "file is one repeated byte";
    }
    if (std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()).find("SERNO=") !=
        std::string_view::npos) {
        return "file is not encrypted";
    }
    return IdentityProblems(Decode(bytes));
}

inline std::optional<Settings> Read(const std::filesystem::path& nandRoot, std::string* problem = nullptr) {
    const auto path = FilePath(nandRoot);
    errno = 0;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (problem) *problem = "cannot open file, error " + std::to_string(errno);
        return std::nullopt;
    }
    Bytes bytes{};
    if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
        if (problem) {
            std::error_code ec;
            const auto size = std::filesystem::file_size(path, ec);
            *problem = "read " + std::to_string(input.gcount()) + " of 256 bytes, file size " +
                       (ec ? "unknown" : std::to_string(size));
        }
        return std::nullopt;
    }
    if (problem) *problem = ContentProblem(bytes);
    return Decode(bytes);
}

// Dolphin's normal (non-deterministic) first-boot algorithm. It is independent
// of the ES device ID. Matching another NAND requires that NAND's saved serial.
inline std::string GenerateSerial(std::time_t now) {
    if (now < 0) {
        return {};
    }
    const auto digits = std::to_string(now % 1000000000);
    return std::string(9 - digits.size(), '0') + digits;
}

// Console identity for a new setting.txt; Dolphin's boot defaults for the game's region.
struct BootDefaults {
    std::string area = "EUR";
    std::string model = "RVL-001(EUR)";
    std::string code = "LEH";
    std::string video = "PAL";
    std::string game = "EU";
};

// An existing setting.txt always takes precedence, in every region.
inline std::optional<std::array<uint8_t, 256>> EncodeNew(
    const std::string& serial,
    const BootDefaults& defaults = BootDefaults{}) {
    const Settings identity{{"SERNO", serial}, {"CODE", defaults.code}, {"AREA", defaults.area}, {"GAME", defaults.game}};
    if (!HasIdentity(identity)) {
        return std::nullopt;
    }
    std::array<uint8_t, 256> bytes{};
    size_t position = 0;
    uint32_t key = 0x73B5DBFAu;
    const auto writeByte = [&](char value) {
        bytes[position++] = static_cast<uint8_t>(value) ^ static_cast<uint8_t>(key);
        key = (key << 1) | (key >> 31);
    };
    for (const std::string& line : {
             "AREA=" + defaults.area + "\r\n",
             "MODEL=" + defaults.model + "\r\n",
             std::string("DVD=0\r\n"),
             std::string("MPCH=0x7FFE\r\n"),
             "CODE=" + defaults.code + "\r\n",
             "SERNO=" + serial + "\r\n",
             "VIDEO=" + defaults.video + "\r\n",
             "GAME=" + defaults.game + "\r\n"}) {
        for (;;) {
            if (position + line.size() > bytes.size()) {
                return std::nullopt;
            }
            const auto start = position;
            const auto savedKey = key;
            bool hasNull = false;
            for (const char value : line) {
                writeByte(value);
                hasNull |= bytes[position - 1] == 0;
            }
            if (!hasNull) {
                break;
            }
            // Nintendo stops at an encoded NUL. Dolphin inserts an extra LF
            // before this line and retries with the shifted encryption key.
            position = start;
            key = savedKey;
            writeByte('\n');
        }
    }
    return bytes; // The unused tail stays raw zero, as in Dolphin.
}

// Atomically claim our own scratch directory. A collision belongs to another
// launch (or a previous crashed launch); leave it untouched and try another name.
inline std::optional<std::filesystem::path> CreateScratchDirectory(
    const std::filesystem::path& parent, const std::string& token, std::error_code& ec,
    const char* prefix = ".setting-init-") {
    for (unsigned attempt = 0; attempt < 128; ++attempt) {
        const auto candidate = parent / (prefix + token + "-" + std::to_string(attempt));
        ec.clear();
        if (std::filesystem::create_directory(candidate, ec)) return candidate;
        if (ec && ec != std::errc::file_exists) return std::nullopt;
    }
    ec = std::make_error_code(std::errc::file_exists);
    return std::nullopt;
}

// Never replace an existing file, including an unreadable or damaged one.
// Publish a complete file atomically so simultaneous launches use one identity.
inline bool Ensure(const std::filesystem::path& root, std::string& error,
                   const BootDefaults& defaults,
                   std::time_t now = std::time(nullptr)) {
    const auto path = FilePath(root);
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        error = "Cannot inspect NAND setting.txt: " + ec.message();
        return false;
    }
    if (std::filesystem::exists(status)) {
        std::string problem;
        const auto existing = Read(root, &problem);
        if (existing && HasIdentity(*existing)) {
            return true;
        }
        error = "Existing NAND setting.txt is unreadable or invalid (" + problem +
                "); restore it from this console's backup";
        return false;
    }

    const auto bytes = EncodeNew(GenerateSerial(now), defaults);
    if (!bytes) {
        error = "Cannot initialize NAND settings: invalid system clock";
        return false;
    }
    ec.clear();
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        error = "Cannot create NAND settings directory: " + ec.message();
        return false;
    }
    static std::atomic<unsigned> sequence{0};
#ifdef _WIN32
    const auto processId = GetCurrentProcessId();
#else
    const auto processId = getpid();
#endif
    const auto scratch = CreateScratchDirectory(path.parent_path(),
        std::to_string(processId) + "-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
            std::to_string(sequence++), ec);
    if (!scratch) {
        error = "Cannot create temporary NAND settings directory: " + ec.message();
        return false;
    }
    const auto temporary = *scratch / "setting.txt";
    bool written = false;
    {
        std::ofstream output(temporary, std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        output.close();
        written = static_cast<bool>(output);
    }
    bool published = false;
    if (written) {
#ifdef _WIN32
        published = MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
#else
        published = ::link(temporary.c_str(), path.c_str()) == 0;
#endif
    }
    std::filesystem::remove(temporary, ec);
    std::filesystem::remove(*scratch, ec);
    // A competing launcher may have published its settings first. Always read
    // the winner from NAND rather than using our unpersisted candidate serial.
    const auto persisted = Read(root);
    if (persisted && HasIdentity(*persisted)) {
        return true;
    }
    error = published ? "Cannot read newly initialized NAND setting.txt" :
                        "Cannot persist NAND setting.txt; check NAND directory permissions";
    return false;
}

} // namespace RuntimeNandSettings
