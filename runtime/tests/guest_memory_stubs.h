#pragma once

#include "isa/big_endian.h"
#include "memory_slow_test_support.h"

#include <string>

// guest accesses for tests that bring their own Memory::GetPointer.
Memory::AccessViolation::AccessViolation(uint32_t address, size_t length, std::string_view reason)
    : std::runtime_error(std::string(reason)), address_(address), length_(length), reason_(reason) {}

namespace MemoryInline {
uint8_t Read8Slow(uint32_t address) { return *Memory::GetPointer(address, 1); }
uint16_t Read16Slow(uint32_t address) { return BigEndian::Read16(Memory::GetPointer(address, 2)); }
uint32_t Read32Slow(uint32_t address) { return BigEndian::Read32(Memory::GetPointer(address, 4)); }
uint64_t Read64Slow(uint32_t address) {
    const uint8_t* bytes = Memory::GetPointer(address, 8);
    return (uint64_t{BigEndian::Read32(bytes)} << 32) | BigEndian::Read32(bytes + 4);
}
void Write8Slow(uint32_t address, uint8_t value) { *Memory::GetPointer(address, 1) = value; }
void Write16Slow(uint32_t address, uint16_t value) { BigEndian::Write16(Memory::GetPointer(address, 2), value); }
void Write32Slow(uint32_t address, uint32_t value) { BigEndian::Write32(Memory::GetPointer(address, 4), value); }
void Write64Slow(uint32_t address, uint64_t value) { BigEndian::Write64(Memory::GetPointer(address, 8), value); }
} // namespace MemoryInline
