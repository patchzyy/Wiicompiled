#include "disc_info.h"

#include "game_hooks.h"
#include "game_info.h"
#include "hle/dvd_contract.h"
#include "hle/runtime_parse_helpers.h"
#include "hle/storage/es_view.h"
#include "isa/big_endian.h"
#include "runtime_config.h"

#include <algorithm>
#include <fstream>
#include <vector>

namespace {

std::string ReadDiscTitle() {
    const auto root = RuntimeConfigFile::ResolvedDvdRoot();
    if (root.empty()) {
        return {};
    }
    std::ifstream input(root / "sys/boot.bin", std::ios::binary);
    char title[0x60 + 1]{};
    input.seekg(0x20).read(title, sizeof(title) - 1);
    if (input.bad() || input.gcount() == 0) {
        return {};
    }
    return title;
}

template <typename Validate>
std::vector<uint8_t> ReadMetadata(const char* name, uint32_t minSize, uint32_t maxSize, Validate validate) {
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
        if (DvdReadContract::ReadExact(path, 0, static_cast<uint32_t>(size), bytes, failure) && validate(bytes)) {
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
    const std::string title = ReadDiscTitle();
    // japanese discs may use shift-jis here
    const bool printable = std::all_of(title.begin(), title.end(), [](char c) { return c >= 0x20 && c < 0x7F; });
    return title.empty() || !printable ? kGame.id : title;
}

std::span<const uint8_t> Tmd() {
    // a signed header followed by up to 65535 content records
    static const auto tmd = ReadMetadata("tmd.bin", 0x1e4, 0x1e4 + 0xffff * 0x24, [](const auto& bytes) {
        return EsMetadata::TmdView::Parse(bytes.data(), bytes.size()).has_value();
    });
    return tmd;
}

std::span<const uint8_t> Ticket() {
    static const auto ticket = ReadMetadata("ticket.bin", 0x2a4, 0x2a4, [](const auto& bytes) {
        // the fixed-size disc ticket has no room for a version 1 extension
        const auto type = BigEndian::Read32(bytes.data());
        return type >= 0x10000 && type <= 0x10002 && bytes[0x1bc] == 0;
    });
    return ticket;
}

uint64_t TitleId() {
    const auto tmd = Tmd();
    if (!tmd.empty()) {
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
