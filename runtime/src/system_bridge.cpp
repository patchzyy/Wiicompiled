#include "system_bridge.h"
#include "game_info.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif


#include "abi_bridge.h"
#include "disc_info.h"
#include "game_data.h"
#include "guest_flat_memory.h"
#include "memory.h"
#include "os_exit.h"
#include "ppc_runtime.h"
#include "recomp_mod_loader.h"
#include "rel_modules.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "runtime_product.h"
#include "timebase_contract.h"

namespace {
std::string Hex32(uint32_t value) {
    std::ostringstream oss;
    oss << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << value;
    return oss.str();
}

std::optional<std::string> PrintableU32(uint32_t value) {
    std::string out;
    out.reserve(4);
    for (int shift = 24; shift >= 0; shift -= 8) {
        const auto ch = static_cast<unsigned char>((value >> shift) & 0xFFu);
        if (!std::isprint(ch)) {
            return std::nullopt;
        }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::optional<TranslatedFunctionInfo> FindNearbyTranslatedFunction(uint32_t address) {
    auto best = FindNearestTranslatedFunction(address);

    // Crash-only heuristic: large gaps are usually data/FourCC values, not code offsets.
    if (best && address - best->address < 0x10000u) {
        return best;
    }
    return std::nullopt;
}

std::optional<uint32_t> ReadGuest32NoThrow(uint32_t address) {
    uint32_t value = 0;
    if (MemoryInline::TryReadMappedScalar(address, value)) {
        return value;
    }
    return std::nullopt;
}

std::optional<uint8_t> ReadGuest8NoThrow(uint32_t address) {
    uint8_t value = 0;
    if (MemoryInline::TryReadMappedScalar(address, value)) {
        return value;
    }
    return std::nullopt;
}

std::optional<std::string> GuestCStringPreview(uint32_t address) {
    std::string out;
    out.reserve(48);
    for (uint32_t i = 0; i < 48; ++i) {
        const auto byte = ReadGuest8NoThrow(address + i);
        if (!byte) {
            return std::nullopt;
        }
        if (*byte == 0) {
            return out.size() >= 3 ? std::optional<std::string>(out) : std::nullopt;
        }
        if (!std::isprint(*byte)) {
            return std::nullopt;
        }
        out.push_back(static_cast<char>(*byte));
    }
    out += "...";
    return out;
}

void PrintGuestValue(std::ostream& os, std::string_view label, uint32_t value) {
    os << " ";
    if (!label.empty()) {
        os << label << "=";
    }
    os << "0x" << Hex32(value);
    // Prefer the function-map name (human symbol) over the registry's
    // func_XXXXXXXX label; when both resolve, the closer floor wins so a map
    // symbol from a preceding function cannot shadow an exact registry hit.
    uint32_t mapStart = 0;
    const char* mapName = GuestMapSymbolFloor(value, &mapStart);
    if (const auto* exact = TranslatedFunctionRegistry::FindByAddressPtr(value)) {
        if (mapName && mapStart >= exact->address) {
            os << "<" << mapName;
            if (value != mapStart) {
                os << "+0x" << std::hex << std::uppercase << (value - mapStart) << std::dec;
            }
            os << ">";
        } else {
            os << "<" << exact->name << ">";
        }
    } else if (auto nearest = FindNearbyTranslatedFunction(value)) {
        if (mapName && mapStart >= nearest->address) {
            os << "<" << mapName;
            if (value != mapStart) {
                os << "+0x" << std::hex << std::uppercase << (value - mapStart) << std::dec;
            }
            os << ">";
        } else {
            os << "<" << nearest->name << "+0x" << std::hex << std::uppercase
               << (value - nearest->address) << std::dec << ">";
        }
    } else if (mapName) {
        os << "<" << mapName << "+0x" << std::hex << std::uppercase
           << (value - mapStart) << std::dec << ">";
    }
    if (auto text = PrintableU32(value)) {
        os << "('" << *text << "')";
    } else if (auto guestString = GuestCStringPreview(value)) {
        os << "(\"" << *guestString << "\")";
    }
}

void PrintFrameTailWords(std::ostream& os, uint32_t previousSp) {
    os << " tail:";
    for (int32_t offset = -0x40; offset <= 0x04; offset += 4) {
        const uint32_t address = previousSp + static_cast<uint32_t>(offset);
        const auto value = ReadGuest32NoThrow(address);
        if (!value) {
            continue;
        }
        os << " " << (offset < 0 ? "-" : "+")
           << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
           << static_cast<uint32_t>(std::abs(offset)) << "=0x" << Hex32(*value);
    }
    os << std::dec << std::setfill(' ');
}

void DumpGuestBackchain(std::ostream& os, const CpuContext* cpu) {
    uint32_t sp = cpu->gpr[1];
    if (sp == 0) {
        return;
    }

    os << "[runtime] Stack backchain:" << std::endl;
    for (int frame = 0; frame < 12; ++frame) {
        const auto previousSp = ReadGuest32NoThrow(sp);
        if (!previousSp || *previousSp == 0) {
            os << "[runtime]   #" << frame << " sp=0x" << Hex32(sp) << " prev=(unmapped)" << std::endl;
            break;
        }

        const uint32_t frameSize = *previousSp - sp;
        os << "[runtime]   #" << frame << " sp=0x" << Hex32(sp)
           << " prev=0x" << Hex32(*previousSp)
           << " size=0x" << std::hex << std::uppercase << frameSize << std::dec;

        if (frameSize <= 0x20000u) {
            if (const auto savedLr = ReadGuest32NoThrow(*previousSp + 4u)) {
                PrintGuestValue(os, "savedLR", *savedLr);
            }
            PrintFrameTailWords(os, *previousSp);
        }
        os << std::endl;

        if (*previousSp <= sp || frameSize > 0x20000u) {
            break;
        }
        sp = *previousSp;
    }
}

void DumpGuestStackHints(std::ostream& os, const CpuContext* cpu) {
    const uint32_t sp = cpu->gpr[1];
    if (sp == 0) {
        return;
    }

    os << "[runtime] Stack words:";
    for (uint32_t offset = 0; offset < 0x40; offset += 4) {
        const auto value = ReadGuest32NoThrow(sp + offset);
        if (!value) {
            break;
        }
        os << " +" << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
           << offset << "=0x" << Hex32(*value);
    }
    os << std::dec << std::setfill(' ') << std::endl;

    int printed = 0;
    for (uint32_t offset = 0; offset < 0x800 && printed < 32; offset += 4) {
        const auto value = ReadGuest32NoThrow(sp + offset);
        if (!value) {
            continue;
        }
        if (!TranslatedFunctionRegistry::FindByAddressPtr(*value) && !FindNearbyTranslatedFunction(*value)) {
            continue;
        }
        if (printed == 0) {
            os << "[runtime] Stack code refs:";
        }
        os << " +" << std::hex << std::uppercase << offset << std::dec << ":";
        PrintGuestValue(os, "", *value);
        ++printed;
    }
    if (printed != 0) {
        os << std::endl;
    }
}

void DumpGuestCrashHints(std::ostream& os, const CpuContext* cpu) {
    if (!cpu) {
        return;
    }

    const uint32_t active = RecompMod::CurrentTranslatedExecutionAddress();
    if (active != 0) {
        os << "[runtime] Active translated target: ";
        PrintGuestValue(os, "guest", active);
        os << std::endl;
    }

    os << "[runtime] Guest refs:";
    PrintGuestValue(os, "pc", cpu->pc);
    PrintGuestValue(os, "lr", cpu->lr);
    PrintGuestValue(os, "ctr", cpu->ctr);
    PrintGuestValue(os, "r12", cpu->gpr[12]);
    PrintGuestValue(os, "r3", cpu->gpr[3]);
    PrintGuestValue(os, "r4", cpu->gpr[4]);
    PrintGuestValue(os, "r5", cpu->gpr[5]);
    PrintGuestValue(os, "r15", cpu->gpr[15]);
    PrintGuestValue(os, "r16", cpu->gpr[16]);
    PrintGuestValue(os, "r18", cpu->gpr[18]);
    PrintGuestValue(os, "r26", cpu->gpr[26]);
    PrintGuestValue(os, "r27", cpu->gpr[27]);
    os << std::endl;

    if (active != 0 && active != cpu->pc) {
        os << "[runtime] Note: active translated target differs from ctx->pc; ctx->pc may be stale "
              "without PC tracing."
           << std::endl;
    }

    DumpGuestStackHints(os, cpu);
    DumpGuestBackchain(os, cpu);
}

// Crash uploads are capped at 250 KiB of gzip and the full MEM1/MEM2 snapshots stay on the
// player's disk, so crash_memory.txt keeps only the memory a fault usually hinges on: the stack,
// the objects the registers and stack point at, and one level of pointers out of those objects.
constexpr uint32_t kExcerptStackBytes = 0x400u;
constexpr uint32_t kExcerptBefore = 0x20u;
constexpr uint32_t kExcerptAfter = 0x60u;
constexpr uint32_t kExcerptFollowBytes = 0x40u;
constexpr size_t kExcerptMaxWindows = 64;
// Stack pointers add no window once this many exist (register windows included), so the
// pointers followed out of register objects keep some room.
constexpr size_t kExcerptStackWindowLimit = 44;
constexpr size_t kExcerptMaxRefs = 8;
constexpr size_t kExcerptMaxThreads = 24;

// SDK OSThread layout and the low-memory thread globals.
constexpr uint32_t kActiveThreadQueueHead = 0x800000DCu;
constexpr uint32_t kCurrentThreadPointer = 0x800000E4u;
constexpr uint32_t kThreadContextSp = 0x004u;
constexpr uint32_t kThreadContextLr = 0x084u;
constexpr uint32_t kThreadContextSrr0 = 0x198u;
constexpr uint32_t kThreadState = 0x2C8u;
constexpr uint32_t kThreadSuspend = 0x2CCu;
constexpr uint32_t kThreadPriority = 0x2D0u;
constexpr uint32_t kThreadActiveNext = 0x2FCu;
constexpr uint32_t kThreadStackBase = 0x304u;
constexpr uint32_t kThreadStackEnd = 0x308u;
constexpr uint32_t kThreadStackGuard = 0xDEADBABEu;

std::string HexOffset(uint32_t value) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << value;
    return oss.str();
}

bool IsGuestDataPointer(uint32_t value) {
    const uint32_t segment = value >> 28;
    if ((value & 3u) != 0 || (segment != 0x8u && segment != 0x9u) || !ReadGuest32NoThrow(value)) {
        return false;
    }
    return !TranslatedFunctionRegistry::FindByAddressPtr(value) && !FindNearbyTranslatedFunction(value);
}

struct ExcerptWindow {
    uint32_t start;
    uint32_t end;
    std::vector<std::string> refs;
};

class ExcerptWindows {
public:
    ExcerptWindows(uint32_t skipStart, uint32_t skipEnd) : skipStart_(skipStart), skipEnd_(skipEnd) {}

    // Records the bytes around `pointer`; false once `limit` windows exist.
    bool Add(uint32_t pointer, std::string ref, size_t limit) {
        if (pointer >= skipStart_ && pointer < skipEnd_) {
            return false;
        }
        const uint32_t start = (pointer - kExcerptBefore) & ~0xFu;
        const uint32_t end = (pointer + kExcerptAfter + 0xFu) & ~0xFu;
        // Share a window only when it already holds every byte this pointer would get.
        for (auto& window : windows_) {
            if (window.start <= start && end <= window.end) {
                if (window.refs.size() < kExcerptMaxRefs) {
                    window.refs.push_back(std::move(ref));
                }
                return true;
            }
        }
        if (windows_.size() >= limit) {
            return false;
        }
        windows_.push_back({start, end, {std::move(ref)}});
        return true;
    }

    size_t Count() const { return windows_.size(); }

    // Sorted by address, with overlapping windows merged.
    std::vector<ExcerptWindow> Merged() const {
        std::vector<ExcerptWindow> sorted = windows_;
        std::sort(sorted.begin(), sorted.end(),
                  [](const ExcerptWindow& a, const ExcerptWindow& b) { return a.start < b.start; });
        std::vector<ExcerptWindow> merged;
        for (auto& window : sorted) {
            if (!merged.empty() && window.start <= merged.back().end) {
                auto& last = merged.back();
                last.end = std::max(last.end, window.end);
                for (auto& ref : window.refs) {
                    if (last.refs.size() < kExcerptMaxRefs) {
                        last.refs.push_back(std::move(ref));
                    }
                }
            } else {
                merged.push_back(std::move(window));
            }
        }
        return merged;
    }

private:
    uint32_t skipStart_;
    uint32_t skipEnd_;
    std::vector<ExcerptWindow> windows_;
};

void WriteGuestHexLines(std::ostream& os, uint32_t start, uint32_t end) {
    for (uint32_t line = start; line < end; line += 16) {
        os << Hex32(line) << ":";
        std::string ascii;
        for (uint32_t word = 0; word < 16; word += 4) {
            const auto value = ReadGuest32NoThrow(line + word);
            os << ' ' << (value ? Hex32(*value) : std::string("????????"));
            for (int shift = 24; shift >= 0; shift -= 8) {
                const auto ch = value ? static_cast<unsigned char>((*value >> shift) & 0xFFu) : 0u;
                ascii.push_back(value && std::isprint(ch) ? static_cast<char>(ch) : '.');
            }
        }
        os << "  " << ascii << '\n';
    }
}

// A failed read stays distinct from a word that reads as zero.
std::string GuestWordText(std::optional<uint32_t> value) {
    return value ? "0x" + Hex32(*value) : std::string("unreadable");
}

std::string GuestDecimalText(std::optional<uint32_t> value) {
    return value ? std::to_string(static_cast<int32_t>(*value)) : std::string("unreadable");
}

void PrintGuestField(std::ostream& os, std::string_view label, std::optional<uint32_t> value) {
    if (value) {
        PrintGuestValue(os, label, *value);
    } else {
        os << ' ' << label << "=unreadable";
    }
}

void WriteGuestThreads(std::ostream& os) {
    const auto current = ReadGuest32NoThrow(kCurrentThreadPointer);
    os << "== guest threads (current " << GuestWordText(current) << ")\n";
    auto thread = ReadGuest32NoThrow(kActiveThreadQueueHead);
    if (!thread) {
        os << "  thread list unreadable\n";
        return;
    }
    if (*thread == 0) {
        os << "  thread list empty\n";
        return;
    }
    std::vector<uint32_t> seen;
    while (*thread != 0) {
        if (std::find(seen.begin(), seen.end(), *thread) != seen.end()) {
            os << "  thread list loops back to 0x" << Hex32(*thread) << '\n';
            return;
        }
        if (seen.size() == kExcerptMaxThreads) {
            os << "  more threads not listed\n";
            return;
        }
        const uint32_t base = *thread;
        seen.push_back(base);
        const auto field = [base](uint32_t offset) { return ReadGuest32NoThrow(base + offset); };
        const auto stackEnd = field(kThreadStackEnd);
        const auto guard = stackEnd && *stackEnd != 0 ? ReadGuest32NoThrow(*stackEnd) : std::nullopt;
        // state is the u16 in the high half of its word.
        const auto state = field(kThreadState);
        os << "  0x" << Hex32(base) << (current && base == *current ? " (current)" : "")
           << " state=" << GuestDecimalText(state ? std::optional<uint32_t>(*state >> 16) : std::nullopt)
           << " prio=" << GuestDecimalText(field(kThreadPriority))
           << " suspend=" << GuestDecimalText(field(kThreadSuspend))
           << " stack=" << GuestWordText(stackEnd) << "-" << GuestWordText(field(kThreadStackBase))
           << " guard=" << (guard ? Hex32(*guard) : std::string("????????"))
           << (guard && *guard == kThreadStackGuard ? "" : " (overwritten or unset)");
        PrintGuestField(os, "sp", field(kThreadContextSp));
        PrintGuestField(os, "lr", field(kThreadContextLr));
        PrintGuestField(os, "srr0", field(kThreadContextSrr0));
        os << '\n';
        thread = ReadGuest32NoThrow(base + kThreadActiveNext);
        if (!thread) {
            os << "  next thread link unreadable\n";
            return;
        }
    }
}

} // namespace

void SystemBridge::Initialize() {
    auto memoryConfig = Memory::Config::WiiDefaults();
    uint32_t relHomesEnd = kRelHomes;
    for (const RelModule& module : RelModules()) {
        if (module.Floating()) {
            relHomesEnd = std::max(relHomesEnd, module.end);
        }
    }
    if (relHomesEnd != kRelHomes) {
        // whole pages plus the start of the next one, so all of it gets the fast memory path
        constexpr uint32_t pageMask = MemoryInline::kPageSize - 1u;
        memoryConfig.regions.push_back(Memory::RegionConfig{
            .name = "REL_MODULES",
            .baseAddress = kRelHomes,
            .sizeBytes = ((relHomesEnd - kRelHomes + pageMask) & ~pageMask) + 4096u,
        });
    }
    Memory::Init(memoryConfig);
    GuestFlat::ArmNullGuard();

    SeedLowMemDefaults(memoryConfig);

    // Initialize from the embedded DOL/REL data sections. This provides the
    // initial memory state for .data, .rodata, .sdata, etc.
    RT_LOG(RT_TAG_RUNTIME) << "Initializing data sections from embedded DOL/REL data" << std::endl;
    InitializeDataSections();
    RestoreProgramState();
    RecompMod::PrepareCodeValidation();
    ApplyStartupModData();
}

void SystemBridge::WriteGuestMemorySnapshot(std::ostream& os, const std::filesystem::path& mem1Path) {
    auto writeRegion = [&](const char* label, uint32_t base, uint32_t size,
                           const std::filesystem::path& path) {
        std::ofstream dump(path, std::ios::binary | std::ios::trunc);
        dump.write(reinterpret_cast<const char*>(Memory::GetPointer(base, size)), size);
        os << "[runtime] " << label << " snapshot written to " << RuntimeConfigFile::PathToUtf8(path.filename())
           << (dump.good() ? "" : " (write failed)") << std::endl;
    };

    constexpr uint32_t kMem1Base = 0x80000000u;
    constexpr uint32_t kMem1Size = 0x01800000u;
    if (Memory::Contains(kMem1Base, kMem1Size)) {
        writeRegion("MEM1", kMem1Base, kMem1Size, mem1Path);
    }
    constexpr uint32_t kMem2Base = 0x90000000u;
    for (uint32_t mem2Size : {0x08000000u, 0x04000000u}) {
        if (!Memory::Contains(kMem2Base, mem2Size)) {
            continue;
        }
        std::filesystem::path mem2Path = mem1Path;
        mem2Path += ".mem2";
        writeRegion("MEM2", kMem2Base, mem2Size, mem2Path);
        break;
    }
    constexpr uint32_t kKamekBase = 0x81800000u;
    constexpr uint32_t kKamekSize = 0x00200000u;
    if (Memory::Contains(kKamekBase, kKamekSize)) {
        std::filesystem::path kamekPath = mem1Path;
        kamekPath += ".kamek";
        writeRegion("Kamek overlay", kKamekBase, kKamekSize, kamekPath);
    }
}

void SystemBridge::WriteGuestMemoryExcerpts(std::ostream& os, const CpuContext* cpu) {
    if (!cpu) {
        return;
    }
    os << "[memory] guest memory excerpts: big-endian words, 16 bytes a line, ???????? = unmapped.\n"
       << "[memory] Each block lists what pointed into it: a register, a stack slot (sp+N), or a\n"
       << "[memory] field of a register's object ([rN+off]).\n";

    const uint32_t sp = cpu->gpr[1];
    const bool stackMapped = sp != 0 && ReadGuest32NoThrow(sp).has_value();
    const uint32_t stackStart = sp & ~0xFu;
    const uint32_t stackEnd = stackMapped ? stackStart + kExcerptStackBytes : stackStart;
    ExcerptWindows windows(stackStart, stackEnd);

    std::vector<std::pair<std::string, uint32_t>> registerObjects;
    for (int reg = 0; reg < 32; ++reg) {
        // r1 is dumped as the stack block; r2 and r13 are the small-data bases.
        if (reg == 1 || reg == 2 || reg == 13 || !IsGuestDataPointer(cpu->gpr[reg])) {
            continue;
        }
        // A register into the stack block gets no window of its own, but its object is still followed.
        std::string label = "r" + std::to_string(reg);
        windows.Add(cpu->gpr[reg], label, kExcerptMaxWindows);
        registerObjects.emplace_back(std::move(label), cpu->gpr[reg]);
    }
    if (stackMapped) {
        for (uint32_t offset = 0; offset < kExcerptStackBytes - (sp - stackStart); offset += 4) {
            const auto value = ReadGuest32NoThrow(sp + offset);
            if (value && IsGuestDataPointer(*value)) {
                windows.Add(*value, "sp+" + HexOffset(offset), kExcerptStackWindowLimit);
            }
        }
    }
    for (const auto& [label, object] : registerObjects) {
        for (uint32_t offset = 0; offset < kExcerptFollowBytes; offset += 4) {
            const auto value = ReadGuest32NoThrow(object + offset);
            if (value && IsGuestDataPointer(*value)) {
                windows.Add(*value, "[" + label + "+" + HexOffset(offset) + "]", kExcerptMaxWindows);
            }
        }
    }

    if (stackMapped) {
        os << "== stack r1=0x" << Hex32(sp) << '\n';
        WriteGuestHexLines(os, stackStart, stackEnd);
    } else {
        os << "== stack r1=0x" << Hex32(sp) << " is unmapped\n";
    }
    for (const auto& window : windows.Merged()) {
        os << "== 0x" << Hex32(window.start) << "-0x" << Hex32(window.end) << " from";
        for (const auto& ref : window.refs) {
            os << ' ' << ref;
        }
        os << '\n';
        WriteGuestHexLines(os, window.start, window.end);
    }
    WriteGuestThreads(os);
    os << "[memory] " << windows.Count() << " windows (limit " << kExcerptMaxWindows << ")" << std::endl;
}

std::string SystemBridge::NullDereferenceNote() {
    GuestFlat::NullDereference access;
    if (!GuestFlat::FirstNullDereference(access)) {
        return {};
    }
    std::ostringstream note;
    note << "Earlier in this session the game " << (access.isWrite ? "wrote" : "read")
         << " through a NULL pointer (guest address 0x" << std::hex << std::uppercase
         << access.address << " in function 0x" << access.activeFunction << ", LR 0x" << access.lr
         << "). Real hardware stops there. It may be unrelated, but a missing object, usually from "
            "a failed heap allocation or a missing file, is a common cause of crashes like this.";
    return note.str();
}

void SystemBridge::DumpCrashHeuristics(std::ostream& os, const CpuContext* cpu,
                                       const uint32_t* missingGuestTarget) {
    if (const std::string note = NullDereferenceNote(); !note.empty()) {
        os << "[runtime] " << note << std::endl;
    }
    if (!cpu) {
        return;
    }

    if (missingGuestTarget && *missingGuestTarget == 0) {
        os << "[runtime] The guest jumped to address 0 - almost always a virtual call "
              "through a bad object, or a callback pointer that was never set."
           << std::endl;
        if (cpu->gpr[3] == 0) {
            os << "[runtime] r3 (the C++ 'this' pointer) is NULL at the call. A very common "
                  "cause is an unchecked guest heap allocation failure: every "
                  "\"heap (...)->alloc(size(...))\" OSReport line above is a FAILED "
                  "allocation (the number after 'free' is the bytes actually left in "
                  "that heap). If those lines are present, the heap was exhausted "
                  "before this crash." << std::endl;
        }
    } else if (missingGuestTarget) {
        os << "[runtime] The guest jumped to 0x" << std::hex << std::uppercase
           << *missingGuestTarget << std::dec
           << ", which is not a translated function entry. If the value looks like "
              "readable text or a data pointer, a function pointer or vtable was "
              "overwritten (guest memory stomp)." << std::endl;
    }
}

// MEM2 space reserved at startup for the runtime FST.
extern "C" uint32_t g_dvdFstReservedBase = 0;
extern "C" uint32_t g_dvdFstReservedSize = 0;

void SystemBridge::SeedLowMemDefaults(const Memory::Config& config) {

    const auto* mem1Region = FindRegionConfig(config, "MEM1");
    const auto* mem2Region = FindRegionConfig(config, "MEM2");
    const uint32_t mem1Size = mem1Region ? static_cast<uint32_t>(mem1Region->sizeBytes) : 0;
    // the mapping always has the extra memory; a game only uses what low memory tells it about
    constexpr uint32_t kRetailMem2Size = 64u * 1024u * 1024u;
    uint32_t mem2Size = mem2Region ? static_cast<uint32_t>(mem2Region->sizeBytes) : 0;
    if (!RuntimeConfigFile::ExtraMemory()) mem2Size = std::min(mem2Size, kRetailMem2Size);

    struct SeedEntry {
        uint32_t address;
        uint32_t value;
        const char* label;
        bool force = false;
        uint32_t mask = 0xFFFFFFFFu;
    };

    std::vector<SeedEntry> entries;
    const uint32_t kMem1ArenaLoDefault = kGame.stackTop;
    uint32_t mem1ArenaHiDefault = 0x817f0520u;
    constexpr uint32_t kBusClockHz =
        static_cast<uint32_t>(TimeBaseContract::kBusClockHz);
    constexpr uint32_t kCpuClockHz = kBusClockHz * 3u;
    // IOS writes its own version, the apploader the one the disc asks for, and newer games refuse
    // to boot when they differ. the revision and date are IOS36's; nothing compares them to a
    // real IOS.
    const uint32_t iosVersion = DiscInfo::IosNumber() << 16 | 0x0E18u;
    constexpr uint32_t kIosDate = 0x00030110u;

    constexpr uint32_t kMem2LoFloor = 0x90000800u;
    // Reserve enough guest memory for the runtime-built DVD FST.
    constexpr uint32_t kDvdFstReserveSize = 0x200000u;
    // IOS reserves 128 KiB for IPC immediately below a 128 KiB IOS-owned
    // block. Dolphin's RAM override preserves both sizes and moves them to the
    // top of the expanded MEM2 mapping.
    constexpr uint32_t kIPCArenaSize = 0x20000u;
    constexpr uint32_t kIosReservedSize = 0x20000u;

    // the disc id is available before dvd init. the data partition type at
    // 0x80003194 stays zero, so osgetappgamename reads the code at 0x80003180.
    entries.push_back({0x80000000u, kGame.Code(), "Disc game code"});
    entries.push_back({0x80000004u, kGame.MakerCode() << 16 | 0x0100u, "Disc maker/id"});  // disc 1
    entries.push_back({0x80000018u, 0x5D1C9EA3u, "Wii disc magic"});
    entries.push_back({0x80000020u, 0x0D15EA5Eu, "Booted from disc"});
    entries.push_back({0x80000024u, 0x00000001u, "Boot info version"});
    entries.push_back({0x8000002Cu, 0x00000001u, "Console type"});
    entries.push_back({0x800000CCu, ConsoleRegionOf(kGame.RegionLetter()).tvFormat, "Boot TV format"});
    entries.push_back({0x80003180u, kGame.Code(), "OS app game code"});
    entries.push_back({0x80003184u, 0x80000000u, "Disc application type", false, 0xFF000000u});
    if (RuntimeProduct::IsRetroRewind()) {
        entries.push_back({0x800017D8u, 0x00000001u, "Retro Rewind recomp runtime marker", true});
    }

    for (const auto& reservation : RecompMod::MemoryReservations()) {
        if (reservation.start >= kMem1ArenaLoDefault &&
            reservation.start < mem1ArenaHiDefault &&
            reservation.end <= 0x81800000u) {
            mem1ArenaHiDefault = reservation.start;
            RT_LOG(RT_TAG_MOD) << "Reserved MEM1 range 0x" << std::hex << std::uppercase
                      << reservation.start << "-0x" << reservation.end
                      << " for " << reservation.name
                      << "; MEM1 arena hi now 0x" << mem1ArenaHiDefault
                      << std::dec << std::nouppercase << std::endl;
        }
    }

    // Seed OS clock values used by SDK timing helpers (OSBusClock/OSClock).
    entries.push_back({0x800000F8u, kBusClockHz, "__OSBusClock"});
    entries.push_back({0x800000FCu, kCpuClockHz, "__OSClock"});
    entries.push_back({0x80003140u, iosVersion, "IOS version"});
    entries.push_back({0x80003144u, kIosDate, "IOS date"});
    entries.push_back({0x80003188u, iosVersion, "Expected IOS version"});

    if (mem1Size != 0) {
        const uint32_t mem1End = Memory::kMem1CachedBase + mem1Size;
        entries.push_back({0x80000028u, mem1Size, "Legacy MEM1 size", true});
        entries.push_back({0x80000030u, kMem1ArenaLoDefault, "Legacy MEM1 arena lo", true});
        entries.push_back({0x80000034u, mem1ArenaHiDefault, "Legacy MEM1 arena hi", true});
        entries.push_back({0x800000F0u, mem1Size, "Legacy simulated MEM1 size", true});
        entries.push_back({0x80003100u, mem1Size, "Physical MEM1 size", true});
        entries.push_back({0x80003104u, mem1Size, "Simulated MEM1 size", true});
        entries.push_back({0x80003108u, mem1End, "MEM1 end", true});
        entries.push_back({0x8000310Cu, kMem1ArenaLoDefault, "MEM1 arena lo", true});
        entries.push_back({0x80003110u, mem1ArenaHiDefault, "MEM1 arena hi", true});
    }

    if (mem2Size != 0) {
        const uint32_t physicalMem2End = Memory::kMem2CachedBase + mem2Size;
        const uint32_t iosReservedLo = physicalMem2End - kIosReservedSize;
        const uint32_t mem2End = iosReservedLo;
        const uint32_t ipcBufHi = mem2End;
        const uint32_t ipcBufLo = ipcBufHi - kIPCArenaSize;
        // Reserve FST memory before guest code can use this part of the arena.
        g_dvdFstReservedSize = kDvdFstReserveSize;
        g_dvdFstReservedBase = ipcBufLo - kDvdFstReserveSize;
        const uint32_t mem2ArenaHi = g_dvdFstReservedBase;

        entries.push_back({0x80003118u, mem2Size, "Physical MEM2 size", true});
        entries.push_back({0x8000311Cu, mem2Size, "Simulated MEM2 size", true});
        entries.push_back({0x80003120u, mem2End, "MEM2 end", true});
        entries.push_back({0x80003124u, kMem2LoFloor, "MEM2 arena lo", true});
        entries.push_back({0x80003128u, mem2ArenaHi, "MEM2 arena hi", true});
        entries.push_back({0x80003130u, ipcBufLo, "IPC Buffer lo", true});
        entries.push_back({0x80003134u, ipcBufHi, "IPC Buffer hi", true});
        entries.push_back({0x80003138u, 0x00000002u, "Hollywood revision", true});
        entries.push_back({0x80003148u, iosReservedLo, "IOS reserved lo", true});
        entries.push_back({0x8000314Cu, physicalMem2End, "IOS reserved hi", true});
    }

    bool patchedAny = false;
    size_t seededCount = 0;
    for (const auto& entry : entries) {
        if (entry.value == 0) continue;
        
        // Only patch if the address is mapped
        if (!Memory::Contains(entry.address, sizeof(uint32_t))) continue;

        // preserve initialized fields and unrelated bytes in the same word.
        const uint32_t previous = entry.force ? 0 : Memory::Read32(entry.address);
        if (previous & entry.mask) continue;
        Memory::Write32(entry.address, previous | entry.value);
        patchedAny = true;
        ++seededCount;
    }

    if (seededCount != 0) {
        RT_LOG(RT_TAG_RUNTIME) << "Seeded " << seededCount << " low-memory default(s)" << std::endl;
    }

    if (patchedAny && mem2Size != 0) {
        const uint32_t patchedLo = Memory::Read32(0x80003124u);
        const uint32_t patchedHi = Memory::Read32(0x80003128u);
        const uint32_t patchedSize = Memory::Read32(0x8000311Cu);
        RT_LOG(RT_TAG_RUNTIME) << "MEM2 defaults active -> size=" << (patchedSize / (1024 * 1024))
                  << " MB, arena 0x" << std::hex << std::uppercase << patchedLo
                  << " - 0x" << patchedHi << std::dec << std::nouppercase << std::endl;
    }
}

const Memory::RegionConfig* SystemBridge::FindRegionConfig(const Memory::Config& config, std::string_view name) {
    for (const auto& region : config.regions) {
        if (region.name == name) {
            return &region;
        }
    }
    return nullptr;
}

std::string SystemBridge::LayoutPanicControl(const CpuContext* cpu) {
    if (!cpu) return {};
    uint32_t sp = cpu->gpr[1];
    bool buildingLayout = false;
    for (int frame = 0; frame < 12 && sp; ++frame) {
        const auto caller = ReadGuest32NoThrow(sp);
        if (!caller || *caller <= sp || *caller - sp > 0x20000u) break;
        sp = *caller;
        const auto lr = ReadGuest32NoThrow(sp + 4);
        if (!lr) break;
        const char* name = GuestMapSymbolFloor(*lr, nullptr);
        if (buildingLayout && name && std::string_view(name) == "ControlLoader::Load") {
            // ControlLoader keeps the formatted controller filename at r1 + 8.
            const auto file = GuestCStringPreview(sp + 8);
            if (file && file->size() > 6 && file->compare(file->size() - 6, 6, ".brctr") == 0)
                return *file;
            break;
        }
        buildingLayout = name && std::string_view(name) == "MainLayout::Build";
    }
    return {};
}

void SystemBridge::DumpCpuState(const CpuContext* cpu) {
    DumpCpuState(std::cerr, cpu);
}

void SystemBridge::DumpCpuState(std::ostream& os, const CpuContext* cpu) {
    if (!cpu) {
        os << "[runtime] CPU context unavailable; registers could not be dumped." << std::endl;
        return;
    }

    DumpGuestCrashHints(os, cpu);

    os << "[runtime] PC=0x" << Hex32(cpu->pc)
       << " LR=0x" << Hex32(cpu->lr)
       << " CTR=0x" << Hex32(cpu->ctr)
       << " CR=0x" << Hex32(cpu->cr)
       << " XER=0x" << Hex32(cpu->xer) << std::endl;
    os << "[runtime] SRR0=0x" << Hex32(cpu->srr0)
       << " SRR1=0x" << Hex32(cpu->srr1) << std::endl;
    os << "[runtime] SP(r1)=0x" << Hex32(cpu->gpr[1])
       << " R2=0x" << Hex32(cpu->gpr[2])
       << " R13=0x" << Hex32(cpu->gpr[13]) << std::endl;

    for (int base = 0; base < 32; base += 8) {
        os << "[runtime] GPR" << std::setw(2) << std::setfill('0') << base
           << "-" << std::setw(2) << std::setfill('0') << (base + 7) << ": ";
        for (int i = 0; i < 8; ++i) {
            const int reg = base + i;
            os << "r" << std::setw(2) << std::setfill('0') << reg << "=0x"
               << Hex32(cpu->gpr[reg]) << (i == 7 ? "" : " ");
        }
        os << std::setfill(' ') << std::endl;
    }
    os << std::setfill(' ');
}
