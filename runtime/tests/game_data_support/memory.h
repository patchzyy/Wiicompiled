#pragma once

#include <cstddef>
#include <cstdint>

namespace Memory {
bool Contains(uint32_t address, size_t length);
uint8_t* GetPointer(uint32_t address, size_t length);
uint32_t Read32(uint32_t address);
} // namespace Memory
