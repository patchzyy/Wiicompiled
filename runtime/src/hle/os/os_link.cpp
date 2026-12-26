// OSLink and OSUnlink for modules the translator already linked. the game loads a .rel wherever it
// likes and keeps its header there, but the code, data and bss live at the module's home.

#include <cstdint>
#include <cstring>
#include <sstream>
#include <stdexcept>

#include "hle_stubs.h"
#include "memory.h"
#include "rel_modules.h"
#include "runtime_log.h"

namespace {

constexpr uint32_t kModuleListHead = 0x800030C8u;
constexpr uint32_t kModuleListTail = 0x800030CCu;
constexpr uint32_t kStringTable = 0x800030D0u;  // OSSetStringTable

// OSModuleHeader
constexpr uint32_t kNext = 0x04u;
constexpr uint32_t kPrev = 0x08u;
constexpr uint32_t kSectionCount = 0x0Cu;
constexpr uint32_t kSectionTable = 0x10u;
constexpr uint32_t kName = 0x14u;
constexpr uint32_t kVersion = 0x1Cu;
constexpr uint32_t kBssSize = 0x20u;
constexpr uint32_t kEntrySections = 0x30u;  // prolog, epilog and unresolved, a byte each
constexpr uint32_t kBssSection = 0x33u;
constexpr uint32_t kEntryPoints = 0x34u;
constexpr uint32_t kAlign = 0x40u;
constexpr uint32_t kFixSize = 0x48u;

void Rebase(uint32_t address, uint32_t base) { Memory::Write32(address, base + Memory::Read32(address)); }

[[noreturn]] void Fail(uint32_t header, const char* why) {
    std::ostringstream message;
    message << "The game loaded REL module " << Memory::Read32(header) << " at 0x" << std::hex << std::uppercase
            << header << ", " << why;
    throw std::runtime_error(message.str());
}

const RelModule& FindModule(uint32_t header) {
    const uint32_t id = Memory::Read32(header);
    for (const RelModule& module : RelModules()) {
        if (module.id == id) {
            return module;
        }
    }
    Fail(header, "which is not listed under rels in recomp.yml.");
}

} // namespace

extern "C" uint32_t OSLink_HLE(uint32_t header, uint32_t bss, uint32_t /*fixed*/) {
    const RelModule& module = FindModule(header);
    if (std::memcmp(Memory::GetPointer(header + kSectionCount, kAlign - kSectionCount),
                    module.image + kSectionCount, kAlign - kSectionCount) != 0) {
        Fail(header, "but it is not the file recomp.yml names, or it is already linked.");
    }
    if (!module.Floating() &&
        (header != module.home || (Memory::Read32(header + kBssSize) != 0 && bss != module.bss))) {
        Fail(header, "not where recomp.yml says. Remove the module's address there and translate again.");
    }

    const uint32_t last = Memory::Read32(kModuleListTail);
    Memory::Write32(last != 0 ? last + kNext : kModuleListHead, header);
    Memory::Write32(kModuleListTail, header);
    Memory::Write32(header + kNext, 0);
    Memory::Write32(header + kPrev, last);

    Rebase(header + kSectionTable, header);
    const uint32_t sections = Memory::Read32(header + kSectionTable);
    for (uint32_t i = 1; i < Memory::Read32(header + kSectionCount); ++i) {
        const uint32_t section = sections + i * 8;
        const uint32_t offset = Memory::Read32(section) & ~1u;  // the low bit marks code
        const uint32_t size = Memory::Read32(section + 4);
        if (offset != 0) {
            std::memcpy(Memory::GetPointer(module.home + offset, size), module.image + offset, size);
            Rebase(section, module.home);
        } else if (size != 0) {
            Memory::Write8(header + kBssSection, static_cast<uint8_t>(i));
            Memory::Write32(section, module.bss);
        }
    }
    if (module.end != module.bss) {
        std::memset(Memory::GetPointer(module.bss, module.end - module.bss), 0, module.end - module.bss);
    }

    for (uint32_t i = 0; i < 3; ++i) {
        if (const uint8_t section = Memory::Read8(header + kEntrySections + i)) {
            Rebase(header + kEntryPoints + i * 4, Memory::Read32(sections + section * 8) & ~1u);
        }
    }
    if (const uint32_t names = Memory::Read32(kStringTable)) {
        Rebase(header + kName, names);
    }
    // OSLinkFixed callers free everything after this address. the relocation tables keep their
    // file offsets, only the sdk's own linker reads them.
    if (Memory::Read32(header + kVersion) >= 3) {
        Rebase(header + kFixSize, header);
    }

    RT_LOG(RT_TAG_OS) << "Linked REL module " << module.id << " from 0x" << std::hex << header << " at 0x"
                      << module.home << std::dec << std::endl;
    return 1;
}
// what both OSLink and OSLinkFixed call
PPC_NATIVE_OVERRIDE(OS::__Link, OSLink_HLE, uint32_t, (uint32_t header, uint32_t bss, uint32_t fixed), (header, bss, fixed));

// other modules keep pointing at this one's home, so there is nothing to undo in them.
extern "C" uint32_t OSUnlink_HLE(uint32_t header) {
    const RelModule& module = FindModule(header);
    const uint32_t next = Memory::Read32(header + kNext);
    const uint32_t prev = Memory::Read32(header + kPrev);
    Memory::Write32(prev != 0 ? prev + kNext : kModuleListHead, next);
    Memory::Write32(next != 0 ? next + kPrev : kModuleListTail, prev);

    // back to file offsets, so the game can link the same copy again
    const uint32_t tableEnd =
        Memory::Read32(header + kSectionTable) - header + Memory::Read32(header + kSectionCount) * 8;
    std::memcpy(Memory::GetPointer(header, tableEnd), module.image, tableEnd);
    return 1;
}
PPC_NATIVE_OVERRIDE(OS::Unlink, OSUnlink_HLE, uint32_t, (uint32_t header), (header));
