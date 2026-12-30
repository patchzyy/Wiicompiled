#pragma once

#include <array>
#include <cstdint>
#include <utility>

// the efb copy registers as the game's own fifo writes left them. the write to the last one starts
// the copy, no matter who made it. recording thread only.
struct GxCopyRegs {
    static constexpr uint8_t kPixelControl = 0x43;
    static constexpr uint8_t kSource = 0x49;
    static constexpr uint8_t kSourceSize = 0x4a;
    static constexpr uint8_t kDestination = 0x4b;
    static constexpr uint8_t kStride = 0x4d;
    static constexpr uint8_t kYScale = 0x4e;
    static constexpr uint8_t kTrigger = 0x52;
    static constexpr uint32_t kAllBits = 0x00ffffffu;

    static constexpr bool Contains(uint8_t reg) {
        return reg == kPixelControl || reg == kSource || reg == kSourceSize || reg == kDestination ||
               reg == kStride || reg == kYScale || reg == kTrigger;
    }

    // one bp load, register and value. true when it starts a copy.
    bool Load(uint32_t word) {
        const auto reg = static_cast<uint8_t>(word >> 24);
        if (reg == 0xfe) {
            mask = word & kAllBits;
            return false;
        }
        const uint32_t bits = std::exchange(mask, kAllBits);
        if (!Contains(reg)) return false;
        // only the pixel format matters to a copy
        if (reg == kPixelControl && (bits & 7u) == 0) return false;
        uint32_t& value = values[reg - kPixelControl];
        value = (value & ~bits) | (word & bits);
        seen |= 1u << (reg - kPixelControl);
        ++loads;
        return reg == kTrigger;
    }

    // the sdk's setter does not go through the fifo
    void SetPixelFormat(uint32_t format) {
        uint32_t& value = values[0];
        value = (value & ~7u) | format;
    }

    uint32_t operator[](uint8_t reg) const { return values[reg - kPixelControl]; }
    bool Masked() const { return mask != kAllBits; }
    bool Seen(uint8_t reg) const { return (seen >> (reg - kPixelControl)) & 1u; }

    std::array<uint32_t, kTrigger - kPixelControl + 1> values{};
    uint32_t seen = 0;
    uint32_t mask = kAllBits;
    uint32_t loads = 0;
};

inline GxCopyRegs g_copyRegs;

// runs the copy the registers describe, like GXCopyDisp or GXCopyTex would.
void GxCopyFromRegisters(const GxCopyRegs& regs);
