// OSLink and OSUnlink for modules the translator already linked. the game loads a .rel wherever it
// likes and keeps its header there, but the code, data and bss live at the module's home.

#include <cstdint>
#include <cstring>
#include <sstream>
#include <stdexcept>

#include "hle_stubs.h"
#include "isa/big_endian.h"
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
constexpr uint32_t kRelocations = 0x24u;
constexpr uint32_t kImports = 0x28u;
constexpr uint32_t kImportSize = 0x2Cu;
constexpr uint32_t kEntrySections = 0x30u;  // prolog, epilog and unresolved, a byte each
constexpr uint32_t kBssSection = 0x33u;
constexpr uint32_t kEntryPoints = 0x34u;
constexpr uint32_t kAlign = 0x40u;
constexpr uint32_t kBssAlign = 0x44u;
constexpr uint32_t kFixSize = 0x48u;

void Rebase(uint32_t address, uint32_t base) { Memory::Write32(address, base + Memory::Read32(address)); }

[[noreturn]] void Fail(uint32_t header, const char* why) {
    std::ostringstream message;
    message << "The game loaded REL module " << Memory::Read32(header) << " at 0x" << std::hex << std::uppercase
            << header << ", " << why;
    throw std::runtime_error(message.str());
}

uint8_t* ModuleRange(uint32_t base, uint32_t offset, uint32_t size) {
    if (!base || offset > UINT32_MAX - base || size > UINT32_MAX - (base + offset) ||
        !Memory::Contains(base + offset, size)) {
        throw std::runtime_error("Module range outside guest memory.");
    }
    return Memory::GetPointer(base + offset, size);
}

uint32_t SectionTableEnd(const RelModule& module) {
    const uint32_t table = BigEndian::Read32(module.image + kSectionTable);
    const uint32_t count = BigEndian::Read32(module.image + kSectionCount);
    const uint32_t size = module.bss - module.home;
    if (table < kAlign || table > size || count > (size - table) / 8)
        throw std::runtime_error("Invalid REL section table.");
    return table + count * 8;
}

// ids can repeat, so the header and section table say which file this is
bool Matches(const RelModule& module, uint32_t header) {
    const uint32_t end = SectionTableEnd(module);
    const auto same = [&](uint32_t address, uint32_t from, uint32_t to) {
        return std::memcmp(ModuleRange(address, from, to - from), module.image + from, to - from) == 0;
    };
    const auto moved = [&](uint32_t field) {
        return Memory::Read32(header + field) - BigEndian::Read32(module.image + field);
    };
    if (!Memory::Contains(header, end) || !same(header, kSectionCount, kRelocations) ||
        !same(header, kImportSize, end)) return false;
    // a game can copy only the part it keeps and point these two back into the file it read
    const uint32_t file = header + moved(kImports);
    return moved(kRelocations) == moved(kImports) && Memory::Contains(file, end) &&
           Memory::Read32(file) == module.id && same(file, kSectionCount, end);
}

const RelModule& FindModule(uint32_t header) {
    const uint32_t id = Memory::Read32(header);
    bool listed = false;
    for (const RelModule& module : RelModules()) {
        if (module.rsoSize || module.id != id) continue;
        listed = true;
        if (Matches(module, header)) return module;
    }
    Fail(header, listed ? "but it is not a file recomp.yml names, or it is already linked."
                        : "which is not listed under rels in recomp.yml.");
}

// linking changes the header, but the section table then points at the module's home
const RelModule& FindLinkedModule(uint32_t header) {
    const uint32_t id = Memory::Read32(header);
    for (const RelModule& module : RelModules()) {
        if (module.rsoSize || module.id != id) continue;
        const uint32_t end = SectionTableEnd(module);
        const uint32_t table = BigEndian::Read32(module.image + kSectionTable);
        if (Memory::Read32(header + kSectionTable) != header + table || !Memory::Contains(header, end)) continue;
        bool linked = true;
        for (uint32_t entry = table + 8; entry < end && linked; entry += 8) {
            const uint32_t offset = BigEndian::Read32(module.image + entry);
            const uint32_t size = BigEndian::Read32(module.image + entry + 4);
            const uint32_t home = offset & ~1u ? module.home + offset : size ? module.bss : offset;
            linked = Memory::Read32(header + entry) == home && Memory::Read32(header + entry + 4) == size;
        }
        if (linked) return module;
    }
    Fail(header, "but it is not linked.");
}

void RebaseImports(const RelModule& module, uint32_t header, uint32_t table, uint32_t size, uint32_t delta, bool fixed) {
    if (!size) return;
    if (size % 8) Fail(header, "with a partial import entry.");
    auto* imports = ModuleRange(table, 0, size);
    for (uint32_t pos = 0; pos < size; pos += 8) {
        const uint32_t id = BigEndian::Read32(imports + pos);
        if (fixed && (id == 0 || id == module.id)) {
            Memory::Write32(header + kImportSize, pos);
            fixed = false;
        }
        auto* offset = imports + pos + 4;
        BigEndian::Write32(offset, BigEndian::Read32(offset) + delta);
    }
}

constexpr uint32_t kRsoHeader = 0x58;

const RelModule& FindRso(uint32_t header) {
    const auto* raw = ModuleRange(header, 0, kRsoHeader);
    const uint32_t count = BigEndian::Read32(raw + 8);
    const uint32_t table = BigEndian::Read32(raw + 0x0C);
    const RelModule* match = nullptr;
    for (const RelModule& module : RelModules()) {
        // the first two words are list links. rsos have no numeric module id.
        if (!module.rsoSize || module.home > module.bss || module.bss > module.end) continue;
        const uint32_t size = module.bss - module.home;
        if (table < kRsoHeader || table > size || !count || count > (size - table) / 8 ||
            std::memcmp(raw + 8, module.image + 8, kRsoHeader - 8) != 0 ||
            std::memcmp(ModuleRange(header, table, count * 8), module.image + table, count * 8) != 0) continue;
        if (module.rsoSize < kRsoHeader) continue;
        const auto* file = ModuleRange(header, 0, module.rsoSize);
        uint32_t id = 2166136261u;
        for (uint32_t i = 8; i < module.rsoSize; ++i) id = (id ^ file[i]) * 16777619u;
        if (id != module.id) continue;
        if (match) throw std::runtime_error("Ambiguous RSO header and section table.");
        match = &module;
    }
    if (!match) throw std::runtime_error("Unknown or already linked RSO.");
    return *match;
}

} // namespace

extern "C" uint32_t RSOLocateObject_HLE(uint32_t header, uint32_t bss, uint32_t mode) {
    if (mode > 2) return 0;
    const RelModule& module = FindRso(header);
    const auto word = [&](uint32_t field) { return BigEndian::Read32(module.image + field); };
    const uint32_t count = word(8);
    const uint32_t table = word(0x0C);
    const uint32_t imageSize = module.bss - module.home;
    const uint32_t bssSize = word(0x1C);
    if (bssSize != module.end - module.bss) throw std::runtime_error("Invalid RSO bss size.");
    auto* home = ModuleRange(module.home, 0, module.end - module.home);
    auto* guestBss = mode < 2 && bssSize ? ModuleRange(bss, 0, bssSize) : nullptr;

    // metadata stays in the original allocation for the guest's cross-module linker.
    const auto records = [&](uint32_t field, uint32_t stride) -> std::span<uint8_t> {
        const uint32_t offset = word(field);
        const uint32_t size = word(field + 4);
        if (!size) return {};
        if (offset < table + count * 8 || size % stride || offset > module.rsoSize || size > module.rsoSize - offset)
            throw std::runtime_error("Invalid RSO table.");
        return {ModuleRange(header, offset, size), size};
    };
    records(0x10, 1);
    records(0x40, 16);
    const auto internal = records(0x30, 12);
    const auto external = records(0x38, 12);
    const auto imports = records(0x4C, 12);
    constexpr uint32_t pointers[] = {0x0C, 0x10, 0x30, 0x38, 0x40, 0x48, 0x4C, 0x54};
    for (uint32_t field : pointers) {
        // an empty table can start exactly at the end of the mapped file.
        if (word(field) > module.rsoSize) throw std::runtime_error("Invalid RSO table offset.");
    }
    for (uint32_t i = 1; i < count; ++i) {
        const uint32_t offset = word(table + i * 8);
        const uint32_t size = word(table + i * 8 + 4);
        if (offset > imageSize || size > (offset ? imageSize - offset : bssSize))
            throw std::runtime_error("Invalid RSO section.");
    }
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t index = module.image[0x20 + i];
        if (index && (index >= count || word(0x24 + i * 4) >= word(table + index * 8 + 4)))
            throw std::runtime_error("Invalid RSO entry point.");
    }
    const auto inSection = [&](uint32_t offset, uint32_t width) {
        for (uint32_t i = 1; i < count; ++i) {
            const uint32_t start = word(table + i * 8);
            if (start && offset >= start && uint64_t(offset) + width <= start + word(table + i * 8 + 4))
                return true;
        }
        return false;
    };
    for (auto relocations : {internal, external}) {
        for (size_t pos = 0; pos < relocations.size(); pos += 12) {
            const uint32_t offset = BigEndian::Read32(relocations.data() + pos);
            const uint8_t type = relocations[pos + 7];
            if (!type) continue;  // r_ppc_none has no patch target
            // sda21 can point to any byte in the instruction.
            const uint32_t patch = type == 109 ? offset & ~3u : offset;
            if (!inSection(patch, type >= 3 && type <= 6 ? 2 : 4))
                throw std::runtime_error("Invalid RSO relocation target.");
        }
    }
    for (size_t pos = 0; pos < imports.size(); pos += 12) {
        const uint32_t first = BigEndian::Read32(imports.data() + pos + 8);
        if (first > external.size() || first % 12) throw std::runtime_error("Invalid RSO import list.");
    }

    for (uint32_t field : pointers) Rebase(header + field, header);
    Memory::Write8(header + 0x23, 0);
    for (uint32_t i = 1; i < count; ++i) {
        const uint32_t entry = table + i * 8;
        const uint32_t offset = word(entry);
        const uint32_t size = word(entry + 4);
        if (offset) {
            std::memcpy(home + offset, module.image + offset, size);
            Memory::Write32(header + entry, module.home + offset);
        } else if (size) {
            Memory::Write8(header + 0x23, static_cast<uint8_t>(i));
            Memory::Write32(header + entry, module.bss);
        }
    }
    for (uint32_t i = 0; i < 3; ++i) {
        if (const uint8_t index = module.image[0x20 + i])
            Rebase(header + 0x24 + i * 4, Memory::Read32(header + table + index * 8));
    }
    for (auto relocations : {internal, external}) {
        for (size_t pos = 0; pos < relocations.size(); pos += 12) {
            auto* target = relocations.data() + pos;
            BigEndian::Write32(target, BigEndian::Read32(target) + module.home);
        }
    }
    if (mode >= 1) Memory::Write32(header + 0x34, 0);
    const uint32_t unresolved = Memory::Read32(header + 0x2C);
    for (size_t pos = 0; pos < imports.size(); pos += 12)
        BigEndian::Write32(imports.data() + pos + 4, unresolved);

    // the guest may reuse the internal relocations for bss. mode 2 clears it after linking.
    std::memset(home + imageSize, 0, bssSize);
    if (guestBss) std::memset(guestBss, 0, bssSize);
    RT_LOG(RT_TAG_OS) << "Located RSO at 0x" << std::hex << header << " in translated memory at 0x"
                      << module.home << std::dec << std::endl;
    return 1;
}
PPC_NATIVE_OVERRIDE(RSOLocateObject, RSOLocateObject_HLE, uint32_t, (uint32_t header, uint32_t bss, uint32_t mode),
                    (header, bss, mode));

extern "C" uint32_t OSLink_HLE(uint32_t header, uint32_t bss, uint32_t fixed) {
    const uint32_t version = Memory::Read32(header + kVersion);
    if (version > 3 || (fixed && version < 3)) return 0;
    if (version >= 2) {
        const uint32_t align = Memory::Read32(header + kAlign);
        const uint32_t bssAlign = Memory::Read32(header + kBssAlign);
        if ((align && header % align) || (bssAlign && bss % bssAlign)) return 0;
    }

    const RelModule& module = FindModule(header);
    const uint32_t bssSize = Memory::Read32(header + kBssSize);
    if (!module.Floating() && (header != module.home || (bssSize && bss != module.bss))) {
        Fail(header, "not where recomp.yml says. Remove the module's address there and translate again.");
    }
    auto* guestBss = bssSize && bss != module.bss ? ModuleRange(bss, 0, bssSize) : nullptr;
    RebaseImports(module, header, header + Memory::Read32(header + kImports), Memory::Read32(header + kImportSize),
                  header, fixed != 0);

    const uint32_t last = Memory::Read32(kModuleListTail);
    Memory::Write32(last != 0 ? last + kNext : kModuleListHead, header);
    Memory::Write32(kModuleListTail, header);
    Memory::Write32(header + kNext, 0);
    Memory::Write32(header + kPrev, last);

    Rebase(header + kSectionTable, header);
    Rebase(header + kRelocations, header);
    Rebase(header + kImports, header);
    Memory::Write8(header + kBssSection, 0);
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

    for (uint32_t i = 0; i < 3; ++i) {
        if (const uint8_t section = Memory::Read8(header + kEntrySections + i)) {
            Rebase(header + kEntryPoints + i * 4, Memory::Read32(sections + section * 8) & ~1u);
        }
    }
    if (const uint32_t names = Memory::Read32(kStringTable)) {
        Rebase(header + kName, names);
    }
    if (version >= 3) {
        Rebase(header + kFixSize, header);
    }
    // fixed links can reuse the discarded relocation streams for bss.
    if (bssSize) std::memset(Memory::GetPointer(module.bss, bssSize), 0, bssSize);
    if (guestBss) std::memset(guestBss, 0, bssSize);

    RT_LOG(RT_TAG_OS) << "Linked REL module " << module.id << " from 0x" << std::hex << header << " at 0x"
                      << module.home << std::dec << std::endl;
    return 1;
}
// what both OSLink and OSLinkFixed call
PPC_NATIVE_OVERRIDE(Link, OSLink_HLE, uint32_t, (uint32_t header, uint32_t bss, uint32_t fixed), (header, bss, fixed));

// other modules keep pointing at this one's home, so there is nothing to undo in them.
extern "C" uint32_t OSUnlink_HLE(uint32_t header) {
    const RelModule& module = FindLinkedModule(header);
    const uint32_t imports = Memory::Read32(header + kImports);
    const uint32_t moved = imports - header - BigEndian::Read32(module.image + kImports);
    // the whole import table survives a fixed link next to its header, even when the last streams do not.
    // elsewhere the game may have freed what the link dropped.
    const uint32_t size = moved ? Memory::Read32(header + kImportSize) : BigEndian::Read32(module.image + kImportSize);
    RebaseImports(module, header, imports, size, 0u - header, false);
    const uint32_t next = Memory::Read32(header + kNext);
    const uint32_t prev = Memory::Read32(header + kPrev);
    Memory::Write32(prev != 0 ? prev + kNext : kModuleListHead, next);
    Memory::Write32(next != 0 ? next + kPrev : kModuleListTail, prev);

    // back to file offsets, so the game can link the same copy again
    const uint32_t tableEnd = SectionTableEnd(module);
    std::memcpy(Memory::GetPointer(header, tableEnd), module.image, tableEnd);
    Rebase(header + kRelocations, moved);
    Rebase(header + kImports, moved);
    return 1;
}
PPC_NATIVE_OVERRIDE(OSUnlink, OSUnlink_HLE, uint32_t, (uint32_t header), (header));
