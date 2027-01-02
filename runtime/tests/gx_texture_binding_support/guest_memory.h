#pragma once

#include "../guest_memory_stubs.h"

#include <array>
#include <cstring>
#include <utility>
#include <vector>

namespace TextureBindingTest {
std::array<uint8_t, 4 * 1024 * 1024> memory{};
uint32_t unreadableObject = 0;
uint32_t unreadableObjectAccesses = 0;
uint64_t rangeChecks = 0;
std::vector<std::pair<uint32_t, uint32_t>> retiredRanges;

uint8_t* Pointer(uint32_t address, size_t length) {
    const uint32_t offset = CanonicalizeGxMainRamAddress(address);
    if (unreadableObject != 0 && offset >= unreadableObject && offset < unreadableObject + 32) {
        ++unreadableObjectAccesses;
        throw Memory::AccessViolation(address, length, "test unmapped range");
    }
    if (offset > memory.size() || length > memory.size() - offset) {
        throw Memory::AccessViolation(address, length, "test unmapped range");
    }
    return memory.data() + offset;
}
} // namespace TextureBindingTest

bool Memory::Contains(uint32_t address, size_t length) {
    ++TextureBindingTest::rangeChecks;
    try {
        TextureBindingTest::Pointer(address, length);
        return true;
    } catch (const Memory::AccessViolation&) {
        return false;
    }
}
uint8_t* Memory::GetPointer(uint32_t address) { return TextureBindingTest::Pointer(address, 1); }
uint8_t* Memory::GetPointer(uint32_t address, size_t length) { return TextureBindingTest::Pointer(address, length); }

void MemoryInline::WriteFloat32Slow(uint32_t address, double value) {
    const float narrowed = static_cast<float>(value);
    uint32_t bits;
    std::memcpy(&bits, &narrowed, sizeof(bits));
    Write32Slow(address, bits);
}
