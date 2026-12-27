#pragma once

#include "isa/big_endian.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace EsMetadata {

struct TmdView {
    const uint8_t* data;
    uint32_t count;

    static std::optional<TmdView> Parse(const uint8_t* data, size_t size) {
        if (!data || size < 0x1e4 || size >= 0x400000) return std::nullopt;
        const uint32_t type = BigEndian::Read32(data);
        if (type != 0x10001 && type != 0x10002 && !(type == 0x10000 && size >= 0x280)) return std::nullopt;
        const uint32_t count = BigEndian::Read16(data + 0x1de);
        if (0x1e4 + count * 0x24 > size) return std::nullopt;
        return TmdView{data, count};
    }

    uint32_t Size() const { return 0x5c + count * 0x10; }
    const uint8_t* Content(uint32_t index) const { return data + 0x1e4 + index * 0x24; }

    std::optional<uint32_t> ContentIdsToWrite(uint32_t capacity, uint32_t outputSize) const {
        if (uint64_t{capacity} * 4 != outputSize) return std::nullopt;
        return std::min(count, capacity);
    }

    std::vector<uint8_t> Bytes() const {
        // the view skips the issuer, access rights, boot index and content hashes.
        std::vector<uint8_t> view(Size());
        std::copy_n(data + 0x180, 0x58, view.data());
        std::copy_n(data + 0x1dc, 4, view.data() + 0x58);
        for (uint32_t i = 0; i < count; ++i) {
            std::copy_n(Content(i), 0x10, view.data() + 0x5c + i * 0x10);
        }
        return view;
    }
};

inline std::array<uint8_t, 0xd8> TicketView(const uint8_t* ticket) {
    std::array<uint8_t, 0xd8> view{};
    view[0] = ticket[0x1bc];
    std::copy_n(ticket + 0x1d0, view.size() - 4, view.data() + 4);
    return view;
}

} // namespace EsMetadata
