#include "isa/big_endian.h"
#include "memory_slow_test_support.h"
#include "rel_modules.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <map>
#include <stdexcept>
#include <vector>

extern "C" uint32_t OSLink_HLE(uint32_t header, uint32_t bss);
extern "C" uint32_t OSUnlink_HLE(uint32_t header);

namespace {
constexpr uint32_t kHead = 0x800030C8u;
constexpr uint32_t kTail = 0x800030CCu;
constexpr uint32_t kStringTable = 0x800030D0u;
constexpr uint32_t kHeapA = 0x80500000u;
constexpr uint32_t kHeapB = 0x80501000u;
constexpr uint32_t kFixedHome = 0x80502000u;
constexpr uint32_t kSize = 0xC0u;
constexpr uint32_t kBss = 0xA0u;
constexpr uint32_t kSections = 0x4Cu;
constexpr uint32_t kTableEnd = kSections + 4 * 8;

using Image = std::array<uint8_t, kSize>;

// section 1 is code at 0x80, section 2 data at 0x90 and section 3 bss
Image MakeImage(uint32_t id) {
    Image image{};
    const auto put = [&](uint32_t offset, uint32_t value) { BigEndian::Write32(image.data() + offset, value); };
    put(0x00, id);
    put(0x0C, 4);
    put(0x10, kSections);
    put(0x14, 0x10);
    put(0x1C, 3);
    put(0x20, kSize - kBss);
    put(0x30, 0x01010200);
    put(0x38, 4);
    put(0x3C, 8);
    put(0x48, kBss);
    put(kSections + 0x08, 0x81);
    put(kSections + 0x0C, 0x10);
    put(kSections + 0x10, 0x90);
    put(kSections + 0x14, 0x10);
    put(kSections + 0x1C, kSize - kBss);
    std::fill(image.begin() + 0x80, image.begin() + kBss, uint8_t{0x11});
    return image;
}

const Image kImages[] = {MakeImage(7), MakeImage(9), MakeImage(11)};
const RelModule kModules[] = {
    {7, kRelHomes, kRelHomes + kBss, kRelHomes + kSize, kImages[0].data()},
    {9, kRelHomes + 0x100, kRelHomes + 0x100 + kBss, kRelHomes + 0x100 + kSize, kImages[1].data()},
    {11, kFixedHome, kFixedHome + kBss, kFixedHome + kSize, kImages[2].data()},
};

std::map<uint32_t, std::vector<uint8_t>> g_memory;

uint8_t* Host(uint32_t address, size_t length) {
    for (auto& [start, bytes] : g_memory) {
        if (address >= start && address - start + length <= bytes.size()) return bytes.data() + (address - start);
    }
    throw std::runtime_error("test touched unmapped memory");
}

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename Action>
void RequireThrows(Action action, const char* message) {
    try {
        action();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(message);
}

// what the game reads from the disc: the same header, but sections nobody relocated
void LoadFile(uint32_t address, const Image& image) {
    std::copy(image.begin(), image.end(), Host(address, kSize));
    std::fill_n(Host(address + 0x80, 0x20), 0x20, uint8_t{0xEE});
}

bool Filled(uint32_t address, size_t length, uint8_t value) {
    const uint8_t* bytes = Host(address, length);
    return std::all_of(bytes, bytes + length, [&](uint8_t byte) { return byte == value; });
}

void RequireLinked(uint32_t header, uint32_t home) {
    Require(Memory::Read32(header + 0x10) == header + kSections, "section table was not rebased");
    Require(Memory::Read32(header + kSections + 0x08) == home + 0x81, "code section is not at the home");
    Require(Memory::Read32(header + kSections + 0x10) == home + 0x90, "data section is not at the home");
    Require(Memory::Read32(header + kSections + 0x18) == home + kBss, "bss section is not at the home");
    Require(Memory::Read8(header + 0x33) == 3, "bss section was not recorded");
    Require(Memory::Read32(header + 0x34) == home + 0x80 && Memory::Read32(header + 0x38) == home + 0x84 &&
            Memory::Read32(header + 0x3C) == home + 0x98, "entry points are not at the home");
    Require(Memory::Read32(header + 0x14) == 0x80400010u, "name does not point into the string table");
    Require(Memory::Read32(header + 0x48) == header + kBss, "fix size was not rebased");
    Require(Filled(home + 0x80, 0x20, 0x11), "sections were not copied to the home");
    Require(Filled(home + kBss, kSize - kBss, 0), "bss was not cleared");
}

void TestLinkAndUnlink() {
    LoadFile(kHeapA, kImages[0]);
    LoadFile(kHeapB, kImages[1]);
    std::fill_n(Host(kRelHomes, kSize), kSize, uint8_t{0x55});
    Require(OSLink_HLE(kHeapA, kHeapA + 0x800) == 1 && OSLink_HLE(kHeapB, kHeapB + 0x800) == 1, "link failed");
    RequireLinked(kHeapA, kRelHomes);
    RequireLinked(kHeapB, kRelHomes + 0x100);
    Require(Memory::Read32(kHead) == kHeapA && Memory::Read32(kTail) == kHeapB, "module list ends are wrong");
    Require(Memory::Read32(kHeapA + 4) == kHeapB && Memory::Read32(kHeapA + 8) == 0 &&
            Memory::Read32(kHeapB + 4) == 0 && Memory::Read32(kHeapB + 8) == kHeapA, "module list links are wrong");
    RequireThrows([] { OSLink_HLE(kHeapA, 0); }, "a linked module was linked again");

    Require(OSUnlink_HLE(kHeapA) == 1, "unlink failed");
    Require(Memory::Read32(kHead) == kHeapB && Memory::Read32(kTail) == kHeapB &&
            Memory::Read32(kHeapB + 8) == 0, "module was not taken off the list");
    Require(std::equal(kImages[0].begin(), kImages[0].begin() + kTableEnd, Host(kHeapA, kTableEnd)),
            "header was not restored");

    // the game's writes are gone after the same copy is linked again
    std::fill_n(Host(kRelHomes + 0x90, 0x30), 0x30, uint8_t{0x77});
    OSLink_HLE(kHeapA, kHeapA + 0x800);
    RequireLinked(kHeapA, kRelHomes);
    Require(Memory::Read32(kHead) == kHeapB && Memory::Read32(kTail) == kHeapA, "relinked module is not last");

    OSUnlink_HLE(kHeapA);
    OSUnlink_HLE(kHeapB);
    Require(Memory::Read32(kHead) == 0 && Memory::Read32(kTail) == 0, "module list is not empty");
}

void TestFixedAddress() {
    LoadFile(kFixedHome, kImages[2]);
    RequireThrows([] { OSLink_HLE(kFixedHome, kFixedHome + 0x800); }, "bss at another address was accepted");
    OSLink_HLE(kFixedHome, kFixedHome + kBss);
    RequireLinked(kFixedHome, kFixedHome);
    OSUnlink_HLE(kFixedHome);
    LoadFile(kHeapA, kImages[2]);
    RequireThrows([] { OSLink_HLE(kHeapA, kFixedHome + kBss); }, "fixed module was accepted at another address");
}

void TestUnknownModules() {
    LoadFile(kHeapA, kImages[0]);
    Memory::Write32(kHeapA + 0x20, 0x40);
    RequireThrows([] { OSLink_HLE(kHeapA, 0); }, "another version of the module was accepted");
    Memory::Write32(kHeapA, 8);
    RequireThrows([] { OSLink_HLE(kHeapA, 0); }, "a module the translator never saw was accepted");
    Require(Memory::Read32(kHead) == 0, "a rejected module is on the list");
}
} // namespace

std::span<const RelModule> RelModules() { return kModules; }

uint8_t* Memory::GetPointer(uint32_t address, size_t length) { return Host(address, length); }
uint8_t MemoryInline::Read8Slow(uint32_t address) { return *Host(address, 1); }
uint32_t MemoryInline::Read32Slow(uint32_t address) { return BigEndian::Read32(Host(address, 4)); }
void MemoryInline::Write8Slow(uint32_t address, uint8_t value) { *Host(address, 1) = value; }
void MemoryInline::Write32Slow(uint32_t address, uint32_t value) { BigEndian::Write32(Host(address, 4), value); }

int main() {
    g_memory[0x80003000u].resize(0x1000);
    g_memory[kHeapA].resize(0x3000);
    g_memory[kRelHomes].resize(0x1000);
    try {
        Memory::Write32(kStringTable, 0x80400000u);
        TestLinkAndUnlink();
        TestFixedAddress();
        TestUnknownModules();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
