// applies what the translator resolved for the mod this executable was built with.
#include "game_data.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

#include "abi_bridge.h"
#include "guest_abi/guest_symbols.h"
#include "isa/big_endian.h"
#include "memory.h"
#include "recomp_mod_loader.h"

namespace {

template <typename T>
std::span<const T> Rows(const RuntimeData::Table<T>& table) {
    return table.In(&kModData);
}

const char* String(RuntimeData::Text text) { return text.In(&kModData); }

uint32_t ReadScalar(const uint8_t* source, uint32_t width) {
    return width == 4 ? BigEndian::Read32(source) : width == 2 ? BigEndian::Read16(source) : *source;
}

void WriteScalar(uint8_t* target, uint32_t width, uint32_t value) {
    if (width == 4) BigEndian::Write32(target, value);
    else if (width == 2) BigEndian::Write16(target, static_cast<uint16_t>(value));
    else *target = static_cast<uint8_t>(value);
}

void Apply(const ModData::Patch& patch) {
    uint8_t* target = Memory::GetPointer(patch.address, patch.width);
    const uint32_t current = ReadScalar(target, patch.width);
    if (patch.conditional && current != patch.expected) {
        std::cerr << "[mod] Skipped conditional write at 0x" << std::hex << patch.address << std::dec << std::endl;
        return;
    }
    WriteScalar(target, patch.width, (current & ~patch.mask) | (patch.value & patch.mask));
}

// the order is part of the format: later entries may overwrite earlier ones, and the ranges are
// guarded only after all of them are in place.
void ApplyMemory() {
    for (const auto& write : Rows(kModData.writes)) {
        const auto bytes = write.bytes.In(&kModData);
        std::memcpy(Memory::GetPointer(write.address, bytes.size()), bytes.data(), bytes.size());
    }
    for (const auto& zero : Rows(kModData.zeros)) {
        std::memset(Memory::GetPointer(zero.start, zero.end - zero.start), 0, zero.end - zero.start);
    }
    for (const auto& patch : Rows(kModData.patches)) {
        Apply(patch);
    }
    for (const auto& range : Rows(kModData.executableRanges)) {
        RecompMod::RegisterExecutableRange(range.start, range.end, String(range.name));
    }
}

void RunGuestInitializers() {
    InitializePersistentCpuContext();
    CpuContext& cpu = GetPersistentCpuContext();
    for (const auto& table : Rows(kModData.constructors)) {
        for (uint32_t entry = table.start; entry + 4 <= table.end; entry += 4) {
            if (const uint32_t constructor = Memory::Read32(entry)) {
                InvokeIndirectCpu(constructor, &cpu);
            }
        }
    }
    for (const auto& call : Rows(kModData.initCalls)) {
        InitializePersistentCpuContext();
        cpu.gpr[3] = call.argument;
        InvokeIndirectCpu(call.address, &cpu);
        if (cpu.gpr[3] != call.expected) {
            std::cerr << "[mod] FATAL " << String(call.name) << " failed: result=0x" << std::hex << cpu.gpr[3]
                      << " expected=0x" << call.expected << std::dec << std::endl;
            std::abort();
        }
    }
}

struct RegisterModData {
    RegisterModData() {
        if (!HasModData()) {
            return;
        }
        if (kModData.format != kModDataFormat) {
            std::cerr << "[mod] FATAL the embedded mod data has format " << kModData.format << ", expected "
                      << kModDataFormat << std::endl;
            std::abort();
        }
        RecompMod::EnableCodeValidation(String(kModData.name));
        for (const auto& range : Rows(kModData.reservations)) {
            RecompMod::RegisterMemoryReservation(range.start, range.end, String(range.name));
        }
        RecompMod::RegisterMemoryInitializer(&ApplyMemory);
        if (kModData.constructors.count || kModData.initCalls.count) {
            RecompMod::RegisterPostRelInitializer(&RunGuestInitializers);
        }
    }
};

const RegisterModData g_registerModData;

} // namespace

void ApplyStartupModData() {
    if (!HasModData()) {
        return;
    }
    if (!kModData.afterModules) {
        RecompMod::RunMemoryInitializers();
        return;
    }
    // the prolog of the game's main module starts these, see games/RMC/static_rel.cpp
    if (!IsGuestSymbolKnown(GUEST_ADDRESS(RelProlog))) {
        throw std::runtime_error(std::string(String(kModData.name)) +
                                 " adds code that starts with the game's main module, but this game has none.");
    }
}
