#pragma once

#include <cstdint>

// HW_GPIOB_OUT, the GPIO outputs the PPC owns. WPAD sets bit 8 to power the
// sensor bar; there is nothing behind it on a PC, so the register only latches.
inline constexpr uint32_t kHollywoodGpioBOut = 0xCD0000C0u;

inline constexpr uint32_t kViDisplayControlWord = 0xCC002000u;

constexpr uint32_t HollywoodGpio_InitialValue(uint32_t address, char region, uint32_t bootFormat) {
    if (address == kViDisplayControlWord) {
        // viinit resets the boot format to ntsc if the display is disabled.
        // eurgb60 uses the ntsc register format and a separate boot word.
        const uint32_t format = bootFormat <= 3 ? bootFormat : 0;
        return (format << 8) | 1u;
    }
    // osgetfontencode checks the ntsc-j bit in the low halfword at 0xcc00206e.
    return address == 0xCC00206Cu && region == 'J' ? 2u : 0u;
}

// what was last written to an aligned hardware register. false when nothing stands for that register,
// though its value is still kept.
bool HollywoodGpio_Read32(uint32_t address, uint32_t& value);
bool HollywoodGpio_Write32(uint32_t address, uint32_t value);
