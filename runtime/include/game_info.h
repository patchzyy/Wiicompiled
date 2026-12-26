#pragma once

#include <cstdint>
#include <string_view>

// What the runtime knows about the translated game. The translator reads all of it from the disc's
// own files; runtime/game defines it per game, so the runtime itself stays game-independent.
struct GameInfo {
    char id[7];          // six-letter disc id
    uint32_t entryPoint;
    uint32_t stackTop;   // initial r1; the MEM1 arena starts right after the stack
    uint32_t sdaBase;    // _SDA_BASE_, loaded into r13
    uint32_t sda2Base;   // _SDA2_BASE_, loaded into r2

    constexpr char RegionLetter() const { return id[3]; }

    // The first four letters as the big-endian word the SDK keeps in low memory.
    constexpr uint32_t Code() const {
        uint32_t code = 0;
        for (const char letter : std::string_view(id, 4)) {
            code = code << 8 | static_cast<uint8_t>(letter);
        }
        return code;
    }
    constexpr uint32_t MakerCode() const {
        return static_cast<uint32_t>(static_cast<uint8_t>(id[4]) << 8 | static_cast<uint8_t>(id[5]));
    }
};

extern const GameInfo kGame;

// The console a game's region belongs to: its TV format and the setting.txt of a new NAND.
struct ConsoleRegion {
    uint32_t tvFormat; // VITVFormat
    const char* area;
    const char* model;
    const char* productCode;
    const char* video;
    const char* gameRegion;
};

constexpr ConsoleRegion ConsoleRegionOf(char letter) {
    switch (letter) {
    case 'E': return {0, "USA", "RVL-001(USA)", "LU", "NTSC", "US"};
    case 'J': return {0, "JPN", "RVL-001(JPN)", "LJ", "NTSC", "JP"};
    case 'K': return {0, "KOR", "RVL-001(KOR)", "LKM", "NTSC", "KR"};
    default: return {1, "EUR", "RVL-001(EUR)", "LEH", "PAL", "EU"};
    }
}
