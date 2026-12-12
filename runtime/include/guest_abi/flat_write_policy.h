#pragma once

#include <cstdint>

namespace GuestFlat {
inline constexpr int32_t kFlatMinDisplacement = -32768;
inline constexpr int32_t kFlatMaxDisplacement = 32767;
}

namespace MemoryInline {
// True when [address, address + length) wraps past 4 GiB or has a byte in the MMIO window, for
// 1 <= length <= kPageSize. Testing the last byte against the window widened by length - 1 equals
// testing both endpoints, since a span shorter than the 32 MiB window can't straddle it, and in
// the wrap case the last byte is below length - 1. One add, two compares and one branch.
inline constexpr bool FlatWriteSpanNeedsPolicy(uint32_t address, uint32_t length) {
    const uint32_t last = address + (length - 1u);
    return ((last - 0xCC000000u) < 0x02000000u + (length - 1u)) | (last < length - 1u);
}

template <int32_t D>
inline constexpr bool PsqPairWindowNeedsPolicy(uint32_t base) {
    constexpr int32_t first = GuestFlat::kFlatMinDisplacement;
    constexpr int32_t last = GuestFlat::kFlatMaxDisplacement;
    static_assert(D >= first && D <= last - 7);
    return FlatWriteSpanNeedsPolicy(base + static_cast<uint32_t>(first), last - first + 1);
}
}
