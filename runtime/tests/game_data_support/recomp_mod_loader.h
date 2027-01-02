#pragma once

#include <cstdint>
#include <string>

namespace RecompMod {
using InitializerFn = void (*)();
void EnableCodeValidation(std::string name);
void RegisterMemoryInitializer(InitializerFn fn);
void RunMemoryInitializers();
void RegisterPostRelInitializer(InitializerFn fn);
void RegisterExecutableRange(uint32_t start, uint32_t end, std::string name, uint32_t owner = 0);
void RegisterMemoryReservation(uint32_t start, uint32_t end, std::string name);
} // namespace RecompMod
