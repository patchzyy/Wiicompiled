#include "disc_info.h"

#include "game_hooks.h"
#include "game_info.h"
#include "hle/dvd_contract.h"
#include "hle/runtime_parse_helpers.h"
#include "isa/big_endian.h"
#include "runtime_config.h"

#include <algorithm>
#include <fstream>
#include <vector>

namespace {

// empty when the file is missing or too short.
std::string ReadDiscBytes(const char* file, std::streamoff offset, size_t size) {
    std::ifstream input(RuntimeConfigFile::ResolvedDvdRoot() / file, std::ios::binary);
    std::string bytes(size, '\0');
    if (!input.seekg(offset).read(bytes.data(), static_cast<std::streamsize>(size))) {
        return {};
    }
    return bytes;
}

std::vector<uint8_t> ReadMetadata(const char* name, uint32_t minSize, uint32_t maxSize) {
    const auto root = RuntimeConfigFile::ResolvedDvdRoot();
    if (root.empty()) {
        return {};
    }
    for (const auto& path : {root / name, root / "sys" / name}) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || size < minSize || size > maxSize) {
            continue;
        }
        std::vector<uint8_t> bytes;
        DvdReadContract::HostReadFailure failure;
        if (DvdReadContract::ReadExact(path, 0, static_cast<uint32_t>(size), bytes, failure)) {
            return bytes;
        }
    }
    return {};
}

} // namespace

namespace DiscInfo {

std::string Title() {
    if (g_gameHooks.title) {
        return g_gameHooks.title;
    }
    const std::string title = ReadDiscBytes("sys/boot.bin", 0x20, 0x40).c_str();
    // japanese discs may use shift-jis here
    const bool printable = std::all_of(title.begin(), title.end(), [](char c) { return c >= 0x20 && c < 0x7F; });
    return title.empty() || !printable ? kGame.id : title;
}

std::span<const uint8_t> Tmd() {
    // a signed header followed by up to 65535 content records
    static const auto tmd = ReadMetadata("tmd.bin", 0x18c, 0x1e4 + 0xffff * 0x24);
    return tmd;
}

std::span<const uint8_t> Ticket() {
    static const auto ticket = ReadMetadata("ticket.bin", 0x2a4, 0x2a4);
    return ticket;
}

uint64_t TitleId() {
    const auto tmd = Tmd();
    if (tmd.size() >= 0x194) {
        const uint32_t high = BigEndian::Read32(tmd.data() + 0x18c);
        const uint32_t low = BigEndian::Read32(tmd.data() + 0x190);
        if (high && low) {
            return (static_cast<uint64_t>(high) << 32) | low;
        }
    }
    // keep the existing save path for installs without disc metadata
    return (0x00010004ull << 32) | RuntimeHle::CurrentGameCode(kGame.Code());
}

uint32_t IosNumber() {
    // the title id of the system the game runs on, 00000001-000000xx for an ios
    const auto tmd = Tmd();
    if (tmd.empty() || BigEndian::Read32(tmd.data() + 0x184) != 1) {
        return 36;
    }
    const uint32_t ios = BigEndian::Read32(tmd.data() + 0x188);
    return ios <= 0xff ? ios : 36;
}

} // namespace DiscInfo
