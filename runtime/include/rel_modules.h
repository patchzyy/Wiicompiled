#pragma once

#include <cstdint>
#include <span>

// homes of modules without an address in recomp.yml start here, like RelHomes in the translator's
// MemoryLayout. the region is mapped only when the game has such modules.
inline constexpr uint32_t kRelHomes = 0x81A00000u;

struct RelCodeRange {
    uint32_t start;
    uint32_t end;
};

// the game's REL modules, in recomp.yml order. the translator links each one at an address of its
// own and its translated code always runs from there, wherever the game loads the file.
struct RelModule {
    uint32_t id;
    uint32_t home;
    uint32_t bss;
    uint32_t end;
    const uint8_t* image;  // the linked module, from home to end

    uint32_t rsoSize = 0;
    const uint8_t* original = nullptr;
    uint32_t originalSize = 0;
    const RelCodeRange* code = nullptr;
    uint32_t codeCount = 0;

    // false when recomp.yml says where the game loads it.
    constexpr bool Floating() const { return home >= kRelHomes && home < 0x90000000u; }
};

std::span<const RelModule> RelModules();
