#include "../src/hle/storage/sdio_slot.h"
#include "guest_memory_stubs.h"
#include "test_check.h"

#include <array>
#include <iostream>
#include <stdexcept>

namespace {
constexpr uint32_t kBase = 0x80004000;
constexpr uint32_t kIn = kBase;
constexpr uint32_t kOut = kBase + 0x40;
constexpr uint32_t kVectors = kBase + 0x80;
std::array<uint8_t, 0x100> memory;

int32_t Send(uint32_t command) {
    memory.fill(0xA5);
    Memory::Write32(kIn, command);
    return EmptySdSlot::Ioctl(EmptySdSlot::kSendCommand, kIn, 0x24, kOut, 0x10);
}
}

bool Memory::Contains(uint32_t address, size_t length) {
    return address >= kBase && static_cast<uint64_t>(address - kBase) + length <= memory.size();
}
uint8_t* Memory::GetPointer(uint32_t address, size_t length) {
    if (!Contains(address, length)) throw AccessViolation(address, length, "test mapping");
    return memory.data() + (address - kBase);
}

int main() {
    try {
        memory.fill(0xA5);
        Require(EmptySdSlot::Ioctl(EmptySdSlot::kGetStatus, 0, 0, kOut, 4) == 0 && Memory::Read32(kOut) == 0,
                "status did not say the slot is empty");
        Require(Memory::Read8(kOut + 4) == 0xA5, "status wrote past its output");
        Require(EmptySdSlot::Ioctl(EmptySdSlot::kResetCard, 0, 0, kOut, 4) < 0 && Memory::Read32(kOut) == 0,
                "reset found a card");
        Require(EmptySdSlot::Ioctl(EmptySdSlot::kGetStatus, 0, 0, 0, 4) == 0, "missing output was not ignored");

        Require(Send(0x07) < 0 && Memory::Read32(kOut) == 0 && Memory::Read32(kOut + 12) == 0,
                "a card command was answered");
        Require(static_cast<uint32_t>(Send(EmptySdSlot::kRegisterEvent)) == 0xC2100000u, "a card event fired");
        Require(Send(EmptySdSlot::kUnregisterEvent) == 0, "the event could not be removed");

        memory.fill(0xA5);
        Memory::Write32(kIn, 0x12); // read blocks
        const uint32_t vectors[] = {kIn, 0x24, kIn + 0x24, 4, kOut, 0x10};
        for (uint32_t i = 0; i < 6; ++i) Memory::Write32(kVectors + 4 * i, vectors[i]);
        Require(EmptySdSlot::Ioctlv(EmptySdSlot::kSendCommand, 0x20000002, 1, kVectors) < 0 &&
                Memory::Read8(kOut) == 0xA5, "a wrapped vector count cleared an unrelated buffer");
        Require(EmptySdSlot::Ioctlv(EmptySdSlot::kSendCommand, 2, 1, kVectors) < 0, "a read found a card");
        Require(Memory::Read32(kOut + 12) == 0 && Memory::Read8(kIn + 0x24) == 0xA5, "wrong vector cleared");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
