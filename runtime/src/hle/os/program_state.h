#pragma once

// what one program of a disc leaves for the next, or a restart for itself: its arguments, reset code
// and the memory region the sdk keeps

#include "guest_abi/memory.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct ProgramState {
    // what OSExec boots with, and OSGetResetCode reports afterwards
    static constexpr uint32_t kResetCode = 0xC0000000u;

    std::vector<std::string> arguments;
    uint32_t regionStart = 0;
    std::vector<uint8_t> region;
    uint32_t resetCode = kResetCode;

    static bool IsStateFile(std::string_view name) {
        constexpr std::string_view prefix = "program-state-", suffix = ".bin";
        if (!name.starts_with(prefix) || !name.ends_with(suffix)) return false;
        name.remove_prefix(prefix.size());
        name.remove_suffix(suffix.size());
        return !name.empty() && name.find_first_not_of("0123456789") == std::string_view::npos;
    }

    static std::string ReadGuestText(uint32_t address, size_t limit) {
        std::string text;
        while (text.size() < limit && Memory::Contains(address, 1)) {
            const char c = static_cast<char>(*Memory::GetPointer(address++, 1));
            if (!c) break;
            text += c;
        }
        return text;
    }

    static std::vector<std::string> ReadArguments(auto addressAt) {
        // the sdk packs all pointers and strings into one 8 kib buffer
        size_t remaining = 0x2000;
        std::vector<std::string> result;
        for (uint32_t i = 0; remaining >= 5; ++i) {
            const uint32_t address = addressAt(i);
            if (!address) break;
            remaining -= 5; // pointer and trailing nul
            result.push_back(ReadGuestText(address, remaining));
            remaining -= result.back().size();
        }
        return result;
    }

    static bool PrepareExecArguments(const std::string& path, std::vector<std::string>& arguments, auto lookup) {
        const auto words = path.empty() ? std::optional<uint32_t>{0} : lookup(path);
        if (!words) return false;
        // __OSExec formats DVDFileInfo.startAddr with %d.
        arguments.insert(arguments.begin(), std::to_string(static_cast<int32_t>(*words)));
        return true;
    }

    bool Save(const std::filesystem::path& path) const {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << kMagic << ' ' << resetCode << ' ' << regionStart << ' ' << region.size() << ' ' << arguments.size() << '\n';
        for (const auto& argument : arguments) out.write(argument.c_str(), argument.size() + 1);
        out.write(reinterpret_cast<const char*>(region.data()), region.size());
        out.close();
        return static_cast<bool>(out);
    }

    static std::optional<ProgramState> Load(const std::filesystem::path& path) {
        std::ifstream in(path, std::ios::binary);
        ProgramState state;
        std::string magic;
        size_t regionSize = 0, count = 0;
        if (!(in >> magic >> state.resetCode >> state.regionStart >> regionSize >> count) || magic != kMagic || in.get() != '\n')
            return std::nullopt;
        for (std::string argument; count > 0; --count) {
            if (!std::getline(in, argument, '\0') || in.eof()) return std::nullopt;
            state.arguments.push_back(argument);
        }
        state.region.assign(std::istreambuf_iterator<char>(in), {});
        if (state.region.size() != regionSize) return std::nullopt;
        return state;
    }

    // lays everything out the way the apploader leaves it for the sdk's startup code
    bool Place(uint32_t arenaHi) const {
        constexpr uint32_t kBootInfo = 0x800000F4u;
        constexpr uint32_t kExecParams = 0x800030F0u;
        constexpr uint32_t kInfoSize = 0x60, kParamsOffset = 0x40, kParamsSize = 0x1C;

        const auto count = static_cast<uint32_t>(arguments.size());
        const uint32_t tableSize = 4 + (count + 1) * 4;
        uint32_t size = tableSize;
        for (const auto& argument : arguments) size += static_cast<uint32_t>(argument.size()) + 1;
        // the startup code ends the arena at the arguments, so the rest has to sit above them
        const uint32_t info = (arenaHi - kInfoSize) & ~31u;
        const uint32_t list = (info - size) & ~31u;
        const auto regionSize = static_cast<uint32_t>(region.size());
        if (!Memory::Contains(list, arenaHi - list)) return false;
        // the physical and uncached views share the same memory as the argument list
        const uint32_t cachedStart = (regionStart & 0x3FFFFFFFu) | Memory::kMem1CachedBase;
        if (regionSize != 0 && (!Memory::Contains(regionStart, regionSize) ||
                                (cachedStart < arenaHi && list < cachedStart + regionSize))) return false;

        std::fill_n(Memory::GetPointer(info, kInfoSize), kInfoSize, uint8_t{0});
        Memory::Write32(info + 8, list - info);
        Memory::Write32(list, count);
        Memory::Write32(list + tableSize - 4, 0);
        uint32_t text = list + tableSize;
        for (uint32_t i = 0; i < count; ++i) {
            const auto length = static_cast<uint32_t>(arguments[i].size()) + 1;
            Memory::Write32(list + 4 + i * 4, text - info);
            std::copy_n(arguments[i].c_str(), length, Memory::GetPointer(text, length));
            text += length;
        }

        const uint32_t params = info + kParamsOffset;
        static_assert(kParamsOffset + kParamsSize <= kInfoSize);
        Memory::Write32(params, 1);
        Memory::Write32(params + 0x04, resetCode);
        if (regionSize != 0) {
            Memory::Write32(params + 0x0C, regionStart);
            Memory::Write32(params + 0x10, regionStart + regionSize);
            std::copy(region.begin(), region.end(), Memory::GetPointer(regionStart, regionSize));
        }
        Memory::Write32(params + 0x18, list);
        Memory::Write32(kBootInfo, info);
        Memory::Write32(kExecParams, params);
        return true;
    }

private:
    static constexpr char kMagic[] = "program-state-2";
};
