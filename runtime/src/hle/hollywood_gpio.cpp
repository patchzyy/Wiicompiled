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
constexpr uint32_t kSerialControl = 0xCD006434u;
constexpr uint32_t kSerialStatus = 0xCD006438u;
constexpr uint32_t kAudioControl = 0xCD006C00u;
constexpr uint32_t kExiBase = 0xCD006800u;
constexpr uint32_t kExiChannelSize = 0x14u;
constexpr uint32_t kExiEnd = kExiBase + 3 * kExiChannelSize;

// only the game's guest threads get here, and those share one host thread
std::map<uint32_t, uint32_t> g_registers;

constexpr bool InRange(uint32_t address, uint32_t begin, uint32_t end) {
    return address >= begin && address < end;
}

// setup registers that only have to remember their value, so SDK init code that has no native can
// run. anything that needs a device behind it (IOS messages, DSP, DI) stays an error.
constexpr bool IsLatched(uint32_t address) {
    return address == kIpcControl ||
           InRange(address, 0xCC002000u, 0xCC002080u) || // video interface
           InRange(address, 0xCC003000u, 0xCC003040u) || // processor interface
           InRange(address, 0xCC004000u, 0xCC004080u) || // memory interface
           InRange(address, 0xCD000030u, 0xCD000200u) || // hollywood interrupts, gpio and clocks
           InRange(address, 0xCD006400u, 0xCD006500u) || // serial interface
           InRange(address, kExiBase, kExiEnd) ||
           InRange(address, kAudioControl, kAudioControl + 8); // streamed disc audio and its volume
}

// bits that never read back as written: transfers finish at once and no device answers them.
constexpr uint32_t SelfClearingBits(uint32_t address) {
    if (address == kSerialControl) {
        return 1u;
    }
    if (address == kSerialStatus) {
        return 0x80000000u;
    }
    if (address == kAudioControl) {
        return 0x28u; // interrupt acknowledge and sample counter reset
    }
    if (InRange(address, kExiBase, kExiEnd)) {
        switch ((address - kExiBase) % kExiChannelSize) {
        case 0x0C: return 1u;
        case 0x10: return 0xFFFFFFFFu;
        }
    }
    return 0;
}

} // namespace

bool HollywoodGpio_Read32(uint32_t address, uint32_t& value) {
    // exi sync checks the drive configuration even when no device answered
    if (address == kDiscConfig) {
        value = 0;
        return true;
    }
    if (!IsLatched(address)) {
        return false;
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
    return true;
}

bool HollywoodGpio_Write32(uint32_t address, uint32_t value) {
    if (!IsLatched(address)) {
        return false;
    }
    value &= ~SelfClearingBits(address);
    const auto [it, first] = g_registers.try_emplace(address, 0);
    const uint32_t previous = it->second;
    it->second = value;
    if (address == kHollywoodGpioBOut) {
        if ((previous ^ value) & kSensorBarPower) {
            RT_LOG(RT_TAG_HLE) << "Sensor bar power " << ((value & kSensorBarPower) ? "on" : "off") << std::endl;
        }
    } else if (first) {
        RT_LOG(RT_TAG_HLE) << "hardware register 0x" << std::hex << address << " only remembers its value (0x"
                           << value << ")" << std::dec << std::endl;
    }
    return true;
}
