#pragma once

#include <cstdint>
#include <span>

#include "game_info.h"

// everything that differs per game and mod besides the translated functions. the translator writes
// both files (GameDataFile.cs, ModData.cs), the build puts them in the executable unchanged and the
// runtime, which is compiled ahead, reads them here. little-endian, offsets count from the start
// of the file.
namespace RuntimeData {

template <typename T>
struct Table {
    uint32_t offset;
    uint32_t count;

    std::span<const T> In(const void* file) const {
        return {reinterpret_cast<const T*>(static_cast<const uint8_t*>(file) + offset), count};
    }
};

// utf-8 with a zero at the end
struct Text {
    uint32_t offset;

    const char* In(const void* file) const { return static_cast<const char*>(file) + offset; }
};

struct Blob {
    uint32_t offset;
    uint32_t size;

    std::span<const uint8_t> In(const void* file) const {
        return {static_cast<const uint8_t*>(file) + offset, size};
    }
};

// bytes that are in guest memory before the game starts
struct Section {
    Text name;
    uint32_t address;
    Blob bytes;
};

struct Range {
    uint32_t start;
    uint32_t end;
};

struct NamedRange {
    uint32_t start;
    uint32_t end;
    Text name;
};

struct Module {
    uint32_t id;
    uint32_t home;
    uint32_t bss;
    uint32_t end;
    uint32_t rsoSize;  // zero for a rel
    uint32_t image;    // offset of the linked bytes, from home to end
    Table<Range> code;
};

struct Symbol {
    Text name;
    uint32_t address;
};

} // namespace RuntimeData

inline constexpr uint32_t kGameDataFormat = 1;
inline constexpr uint32_t kModDataFormat = 1;

struct GameData {
    GameInfo info;
    uint32_t format;
    uint32_t size;
    RuntimeData::Table<RuntimeData::Section> sections;
    RuntimeData::Table<RuntimeData::Module> modules;
    RuntimeData::Table<RuntimeData::Symbol> missingSymbols;  // by address
    RuntimeData::Table<RuntimeData::Symbol> symbolCopies;
    RuntimeData::Table<RuntimeData::Symbol> mapSymbols;      // by address, for crash reports
    RuntimeData::Table<uint32_t> disabledNatives;            // by address, a pack changed these functions
};
static_assert(sizeof(GameData) == 80);

struct ModData {
    // a 16 or 32 bit write holds the value in the low bits
    struct Patch {
        uint32_t address;
        uint32_t width;
        uint32_t value;
        uint32_t mask;         // the bits to replace
        uint32_t conditional;  // only when memory holds expected
        uint32_t expected;
    };
    struct InitCall {
        uint32_t address;
        uint32_t argument;
        uint32_t expected;
        RuntimeData::Text name;
    };
    // a module as it is on the disc, before linking
    struct Original {
        uint32_t home;
        RuntimeData::Blob bytes;
    };

    uint32_t format;  // zero without a mod, and then nothing follows
    uint32_t size;
    uint32_t product;  // RuntimeProduct::Kind
    RuntimeData::Text displayName;
    RuntimeData::Text name;  // of the mod, for messages
    uint32_t afterModules;   // apply once the game linked its modules instead of before its entry point
    RuntimeData::Table<RuntimeData::Text> requiredDiscFiles;
    RuntimeData::Table<RuntimeData::Section> writes;
    RuntimeData::Table<RuntimeData::Range> zeros;
    RuntimeData::Table<Patch> patches;
    RuntimeData::Table<RuntimeData::NamedRange> executableRanges;
    RuntimeData::Table<RuntimeData::NamedRange> reservations;
    RuntimeData::Table<RuntimeData::Range> constructors;  // tables of guest function pointers
    RuntimeData::Table<InitCall> initCalls;
    RuntimeData::Table<Original> originals;
};
static_assert(sizeof(ModData) == 96);

extern "C" {
extern const GameData kGameData;  // kGame is the start of it
extern const ModData kModData;
extern const char kMkwSetupVersion[];
}

inline bool HasModData() { return kModData.format != 0; }

// copies the dol and its linked modules into guest memory
void InitializeDataSections();

// call this right before the entry point, it does nothing when the mod waits for the modules
void ApplyStartupModData();

// the closest named function or object at or below address, or null
const char* GuestMapSymbolFloor(uint32_t address, uint32_t* symbolStart);
