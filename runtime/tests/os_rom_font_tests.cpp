#include "guest_abi/memory.h"
#include "hle/hollywood_gpio.h"

#include <array>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

extern "C" int32_t OS____ReadROM_HLE(uint32_t buffer, uint32_t length, uint32_t offset);

namespace {
static_assert(HollywoodGpio_InitialValue(0xCC002000u, 'E', 0) == 1u);
static_assert(HollywoodGpio_InitialValue(0xCC002000u, 'P', 1) == 0x101u);
static_assert(HollywoodGpio_InitialValue(0xCC002000u, 'E', 2) == 0x201u);
static_assert(HollywoodGpio_InitialValue(0xCC002000u, 'P', 5) == 1u);
static_assert(HollywoodGpio_InitialValue(0xCC00206Cu, 'J', 0) == 2u);
static_assert(HollywoodGpio_InitialValue(0xCC00206Cu, 'E', 0) == 0u);
static_assert(HollywoodGpio_InitialValue(0xCC00206Cu, 'K', 0) == 0u);
static_assert(HollywoodGpio_InitialValue(0xCC00206Cu, 'P', 1) == 0u);
static_assert(HollywoodGpio_InitialValue(0xCC002068u, 'J', 0) == 0u);

constexpr uint32_t kBuffer = 0x80004000u;
using Bytes = std::array<uint8_t, 256>;
Bytes g_output;

void CheckRead(uint32_t offset, const Bytes& expected) {
    g_output.fill(0xCC);
    if (OS____ReadROM_HLE(kBuffer, g_output.size(), offset) != 1 || g_output != expected) {
        throw std::runtime_error("unexpected ROM read at offset " + std::to_string(offset));
    }
}

void CheckFont(const char* path, uint32_t offset, uint32_t length) {
    std::ifstream file(path, std::ios::binary);
    Bytes expected{};
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.read(reinterpret_cast<char*>(expected.data() + 4), expected.size() - 4);
    CheckRead(offset - 4, expected);
    file.read(reinterpret_cast<char*>(expected.data()), expected.size());
    CheckRead(offset + expected.size() - 4, expected);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(expected.data()), expected.size());
    CheckRead(0x80000000u | offset, expected);
    CheckRead(0xFC000000u | offset, expected);

    // the sdk reads the entire slot in 256-byte chunks, including the padding.
    file.seekg(0);
    file.exceptions(std::ios::badbit);
    for (uint32_t pos = 0; pos < length; pos += expected.size()) {
        expected.fill(0);
        if (!file.eof()) file.read(reinterpret_cast<char*>(expected.data()), expected.size());
        CheckRead(offset + pos, expected);
    }
    if (file.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error(std::string(path) + " exceeds its ROM slot");
    }
}
} // namespace

uint8_t* Memory::GetPointer(uint32_t address, size_t length) {
    if (address != kBuffer || length > g_output.size()) throw std::runtime_error("invalid ROM buffer");
    return g_output.data();
}

int main() {
    try {
        CheckFont("fonts/font_japanese.bin", 0x1AFF00u, 0x4D000u);
        CheckFont("fonts/font_western.bin", 0x1FCF00u, 0x3000u);
        CheckRead(0x1000u, {});
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
