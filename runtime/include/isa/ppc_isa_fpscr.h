#pragma once

#include <cstdint>

namespace PpcFpscr {

constexpr uint32_t kFx = 1u << 31;
constexpr uint32_t kFex = 1u << 30;
constexpr uint32_t kVx = 1u << 29;
constexpr uint32_t kReserved = 1u << 11;
constexpr uint32_t kInvalid = 0x01F80700u; // vxsnan through vxvc, vxsoft, vxsqrt and vxcvi
constexpr uint32_t kExceptions = kInvalid | 0x1E000000u; // ox, ux, zx and xx
constexpr uint32_t kEnables = 0xF8u;

constexpr uint32_t UpdateSummary(uint32_t fpscr)
{
    fpscr &= ~(kFex | kVx | kReserved);
    if (fpscr & kInvalid)
        fpscr |= kVx;
    // align vx, ox, ux, zx and xx with their respective enables.
    if ((fpscr >> 22) & fpscr & kEnables)
        fpscr |= kFex;
    return fpscr;
}

constexpr uint32_t WriteFields(uint32_t fpscr, uint32_t fields, uint32_t value)
{
    if ((fields & 0xFFu) == 0xFFu)
        return UpdateSummary(value);
    uint32_t mask = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        if (fields & (1u << i))
            mask |= 0xFu << (4 * i);
    }
    return UpdateSummary((fpscr & ~mask) | (value & mask));
}

constexpr uint32_t WriteField(uint32_t fpscr, uint32_t field, uint32_t value)
{
    const uint32_t shift = (7u - (field & 7u)) * 4u;
    return UpdateSummary((fpscr & ~(0xFu << shift)) | ((value & 0xFu) << shift));
}

constexpr uint32_t WriteBit(uint32_t fpscr, uint32_t bit, bool set)
{
    const uint32_t mask = 0x80000000u >> (bit & 31u);
    // only mtfsb1 raises fx on a new exception. field writes set fx explicitly.
    if (set && (mask & kExceptions & ~fpscr))
        fpscr |= kFx;
    return UpdateSummary(set ? fpscr | mask : fpscr & ~mask);
}

} // namespace PpcFpscr
