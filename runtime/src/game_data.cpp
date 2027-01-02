#include "game_data.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include "guest_abi/guest_symbols.h"
#include "memory.h"
#include "rel_modules.h"
#include "runtime_log.h"

static_assert(sizeof(RelCodeRange) == sizeof(RuntimeData::Range));

namespace {

std::vector<RelModule> ReadModules() {
    std::vector<RelModule> modules;
    const auto* file = reinterpret_cast<const uint8_t*>(&kGameData);
    for (const auto& module : kGameData.modules.In(file)) {
        RelModule entry{module.id, module.home, module.bss, module.end, file + module.image, module.rsoSize};
        entry.code = reinterpret_cast<const RelCodeRange*>(file + module.code.offset);
        entry.codeCount = module.code.count;
        modules.push_back(entry);
    }
    if (HasModData()) {
        for (const auto& original : kModData.originals.In(&kModData)) {
            for (RelModule& module : modules) {
                if (module.home != original.home) continue;
                const auto bytes = original.bytes.In(&kModData);
                module.original = bytes.data();
                module.originalSize = static_cast<uint32_t>(bytes.size());
            }
        }
    }
    return modules;
}

std::vector<GuestSymbolCopy> ReadSymbolCopies() {
    std::vector<GuestSymbolCopy> copies;
    for (const auto& symbol : kGameData.symbolCopies.In(&kGameData)) {
        copies.push_back({symbol.name.In(&kGameData), symbol.address});
    }
    return copies;
}

// the last entry at or below address in a table sorted by address
const RuntimeData::Symbol* Floor(std::span<const RuntimeData::Symbol> symbols, uint32_t address) {
    const auto next = std::ranges::upper_bound(symbols, address, {}, &RuntimeData::Symbol::address);
    return next == symbols.begin() ? nullptr : &*std::prev(next);
}

} // namespace

std::span<const RelModule> RelModules() {
    static const std::vector<RelModule> modules = ReadModules();
    return modules;
}

// natives register from static constructors and already ask for these
std::span<const GuestSymbolCopy> GuestSymbolCopies() {
    static const std::vector<GuestSymbolCopy> copies = ReadSymbolCopies();
    return copies;
}

const char* MissingGuestSymbolName(uint32_t address) {
    if (IsGuestSymbolKnown(address)) {
        return nullptr;
    }
    // data symbols are read through offsets, so the nearest one below is the one meant
    const auto* symbol = Floor(kGameData.missingSymbols.In(&kGameData), address);
    return symbol ? symbol->name.In(&kGameData) : nullptr;
}

bool IsNativeDisabled(uint32_t address) {
    return std::ranges::binary_search(kGameData.disabledNatives.In(&kGameData), address);
}

const char* GuestMapSymbolFloor(uint32_t address, uint32_t* symbolStart) {
    const auto* symbol = Floor(kGameData.mapSymbols.In(&kGameData), address);
    // a large gap is usually data or a fourcc, not an offset into the symbol
    if (!symbol || address - symbol->address >= 0x10000u) {
        return nullptr;
    }
    if (symbolStart) {
        *symbolStart = symbol->address;
    }
    return symbol->name.In(&kGameData);
}

void InitializeDataSections() {
    if (kGameData.format != kGameDataFormat) {
        std::cerr << "[runtime] FATAL the embedded game data has format " << kGameData.format << ", expected "
                  << kGameDataFormat << std::endl;
        std::abort();
    }
    for (const auto& section : kGameData.sections.In(&kGameData)) {
        const auto bytes = section.bytes.In(&kGameData);
        if (!Memory::Contains(section.address, bytes.size())) {
            continue;
        }
        std::memcpy(Memory::GetPointer(section.address, bytes.size()), bytes.data(), bytes.size());
        RT_LOG(RT_TAG_RUNTIME) << "  Loaded " << section.name.In(&kGameData) << " (" << bytes.size() << " bytes) @ 0x"
                               << std::hex << section.address << std::dec << std::endl;
    }
}
