#pragma once

#include "game_info.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace RuntimeSc {

// pal60 is a pal console option. ntsc games already run at 60 hz.
constexpr uint32_t EuRgb60Mode(char region) {
    return ConsoleRegionOf(region).tvFormat == 1 ? 1u : 0u;
}

template <std::size_t N>
struct ProductRegionTable {
    uint32_t stride;
    uint32_t maxEntries;
    std::string_view commonNames[N];

    // a matched caller can name the getter without identifying its table.
    // only use codes shared by the different sdk versions in that case.
    constexpr uint32_t WithoutTable(std::string_view value) const {
        if (value == "ROC") value = "TWN";
        for (uint32_t code = 0; code < N; ++code) {
            if (commonNames[code] == value) return code;
        }
        return 0xffffffffu;
    }

    template <typename ReadEntry>
    uint32_t Lookup(uint32_t table, const std::string& value, ReadEntry&& readEntry) const {
        for (uint32_t index = 0; index < maxEntries; ++index) {
            const auto* bytes = readEntry(table + index * stride, stride);
            if (!bytes || bytes[0] == 0xff) {
                break;
            }
            if (value.size() < stride - 1 &&
                std::memcmp(bytes + 1, value.c_str(), value.size() + 1) == 0) {
                return bytes[0];
            }
        }
        return 0xffffffffu;
    }
};

// older sdk tables end early. the longest ones include chn and cn.
inline constexpr ProductRegionTable<11> kProductArea{
    5, 13, {"JPN", "USA", "EUR", "AUS", "BRA", "TWN", "KOR", "HKG", "ASI", "LTN", "SAF"}};
inline constexpr ProductRegionTable<3> kProductGameRegion{4, 5, {"JP", "US", "EU"}};

// the install check reports shortages of blocks, inodes and free channel slots.
template <typename WriteWord>
int32_t ReportInstallSpace(uint32_t answer, WriteWord writeWord) {
    if (answer != 0) {
        writeWord(answer, 0);
    }
    return 0;
}

} // namespace RuntimeSc
