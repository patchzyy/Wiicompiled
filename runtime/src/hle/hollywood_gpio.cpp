#include "hle/hollywood_gpio.h"

#include "game_info.h"
#include "memory.h"
#include "runtime_log.h"
#include "sc_settings.h"

#include <map>

namespace {

constexpr uint32_t kSensorBarPower = 0x100;
constexpr uint32_t kIpcControl = 0xCD000004u;
constexpr uint32_t kDiscConfig = 0xCD006024u;
// enough for every register there is, but not for a game that runs wild through the window
constexpr size_t kMaxRegisters = 4096;

// only the game's guest threads get here, and those share one host thread
std::map<uint32_t, uint32_t> g_registers;

constexpr bool InRange(uint32_t address, uint32_t begin, uint32_t end) {
    return address >= begin && address < end;
}

// setup registers that only have to remember their value, so sdk code that has no native can run.
constexpr bool IsLatched(uint32_t address) {
    return address == kIpcControl ||
           InRange(address, 0xCC002000u, 0xCC002080u) || // video interface
           InRange(address, 0xCC003000u, 0xCC003040u) || // processor interface
           InRange(address, 0xCC004000u, 0xCC004080u) || // memory interface
           InRange(address, 0xCD000030u, 0xCD000200u) || // hollywood interrupts, gpio and clocks
           InRange(address, 0xCD006400u, 0xCD006500u) || // serial interface
           InRange(address, 0xCD006800u, 0xCD00683Cu) || // external interface
           InRange(address, 0xCD006C00u, 0xCD006C10u);   // audio interface
}

} // namespace

bool HollywoodGpio_Read32(uint32_t address, uint32_t& value) {
    // exi sync checks the drive configuration even when no device answered
    if (address == kDiscConfig) {
        value = 0;
        return true;
    }
    if (const auto it = g_registers.find(address); it != g_registers.end()) {
        value = it->second;
    } else {
        uint32_t bootFormat = address == kViDisplayControlWord ? Memory::Read32(0x800000CCu) : 0;
        if (bootFormat == 1 && RuntimeSc::EuRgb60Mode(kGame.RegionLetter())) {
            bootFormat = 0;
        }
        value = HollywoodGpio_InitialValue(address, kGame.RegionLetter(), bootFormat);
    }
    return IsLatched(address);
}

bool HollywoodGpio_Write32(uint32_t address, uint32_t value) {
    const bool known = IsLatched(address);
    if (!known && g_registers.size() >= kMaxRegisters) {
        return false;
    }
    const auto [it, first] = g_registers.try_emplace(address, 0);
    const uint32_t previous = it->second;
    it->second = value;
    if (address == kHollywoodGpioBOut) {
        if ((previous ^ value) & kSensorBarPower) {
            RT_LOG(RT_TAG_HLE) << "Sensor bar power " << ((value & kSensorBarPower) ? "on" : "off") << std::endl;
        }
    } else if (first && known) {
        RT_LOG(RT_TAG_HLE) << "hardware register 0x" << std::hex << address << " only remembers its value (0x"
                           << value << ")" << std::dec << std::endl;
    }
    return known;
}
