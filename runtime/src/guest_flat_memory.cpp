#include "guest_flat_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "memory.h"
#include "ppc_runtime.h"
#include "recomp_mod_loader.h"
#include "runtime_log.h"
#include "system_bridge.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace GuestFlat {
#if !defined(MKW_GUEST_FLAT_FIXED_PAGE_SIZE)
bool g_requiresCheckedAccess = false;
#endif
namespace {

#if defined(_WIN32)
// Placeholder / view constants. Declared here so the build does not depend on
// the exact Windows SDK version that first shipped them.
constexpr DWORD kMemReplacePlaceholder = 0x00004000;
constexpr DWORD kMemReservePlaceholder = 0x00040000;
constexpr DWORD kMemPreservePlaceholder = 0x00000002;
#endif
constexpr size_t kAllocationGranularity = 0x10000;  // 64 KiB
constexpr size_t kHostPageSize = 0x1000;

// an unaligned access can straddle 4 GiB. the upper view shares guest page zero and
// its protections. only displacement folding can address below the reservation.
constexpr uint64_t kWrapGuard = kFlatWrapsAccess ? kFlatWrapGuardSize : 0;
constexpr uint64_t kLowerWrap = kFlatFoldsDisplacement ? kFlatWrapGuardSize : 0;
static_assert(kWrapGuard == 0 || kWrapGuard == kAllocationGranularity,
              "a wrap alias is exactly one placeholder granule");

// Only hosts that can expose a page larger than 4 KiB need to discover their
// size at runtime; see RequiresCheckedAccess() in guest_flat_memory.h.
#if !defined(MKW_GUEST_FLAT_FIXED_PAGE_SIZE)
size_t HostPageSize()
{
    const long size = sysconf(_SC_PAGESIZE);
    return size > 0 ? static_cast<size_t>(size) : kGuestPageSize;
}
#endif

// Named, platform-neutral protection modes so every fault-interception call site below (the
// MMIO window, the executable-write guard, held pages, the on-demand
// unmapped-block commit) can stay identical text on both platforms; only ProtectRange() and
// CommitPlaceholder() below branch on VirtualProtect vs. mprotect.
#if defined(_WIN32)
using ProtectionFlags = DWORD;
constexpr ProtectionFlags kProtNone = PAGE_NOACCESS;
constexpr ProtectionFlags kProtRead = PAGE_READONLY;
constexpr ProtectionFlags kProtReadWrite = PAGE_READWRITE;
#else
using ProtectionFlags = int;
constexpr ProtectionFlags kProtNone = PROT_NONE;
constexpr ProtectionFlags kProtRead = PROT_READ;
constexpr ProtectionFlags kProtReadWrite = PROT_READ | PROT_WRITE;
#endif

#if defined(_WIN32)
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

VirtualAlloc2Fn g_virtualAlloc2 = nullptr;
MapViewOfFile3Fn g_mapViewOfFile3 = nullptr;
UnmapViewOfFile2Fn g_unmapViewOfFile2 = nullptr;
#endif

uint8_t* g_base = nullptr;
bool g_initialized = false;
std::vector<RegionRequest> g_activeRegions;
#if defined(_WIN32)
PVOID g_vectoredHandle = nullptr;
#endif

std::mutex& StateMutex() {
    static std::mutex mutex;
    return mutex;
}

struct SectionKey {
    Backing backing = Backing::Owned;
    uint32_t ownedBase = 0;

    bool operator==(const SectionKey& other) const {
        return backing == other.backing && ownedBase == other.ownedBase;
    }
};

struct SectionKeyHash {
    size_t operator()(const SectionKey& key) const {
        return (static_cast<size_t>(key.ownedBase) << 3) ^ static_cast<size_t>(key.backing);
    }
};

struct Section {
#if defined(_WIN32)
    HANDLE handle = nullptr;
#else
    int fd = -1;
#endif
    uint64_t size = 0;
    uint8_t* hostView = nullptr;
};

std::unordered_map<SectionKey, Section, SectionKeyHash>& Sections() {
    static std::unordered_map<SectionKey, Section, SectionKeyHash> sections;
    return sections;
}

struct MappedRegion {
    SectionKey key;
    uint32_t guestBase = 0;
    uint64_t guestSize = 0;      // requested size (page-table authority)
    uint64_t mappedSize = 0;     // rounded to allocation granularity
    uint64_t sectionOffset = 0;
    uint8_t* hostView = nullptr; // section host view base
};

std::vector<MappedRegion>& MappedRegions() {
    static std::vector<MappedRegion> regions;
    return regions;
}

using GuardedRange = std::pair<uint32_t, uint32_t>;

std::set<GuardedRange>& ExecutableRanges() {
    static std::set<GuardedRange> ranges;
    return ranges;
}

// 4 KiB guest pages currently PAGE_READONLY for the executable-write guard.
std::vector<uint8_t>& ExecutableProtectedPages() {
    static std::vector<uint8_t> pages(1u << 20, 0);  // 2^32 / 4 KiB
    return pages;
}

std::atomic<uint32_t> g_countMmio{0};
std::atomic<uint32_t> g_countEfb{0};
std::atomic<uint32_t> g_countXGuard{0};
std::atomic<uint32_t> g_countUnmapped{0};
std::atomic<uint32_t> g_countUnmappedRegions{0};
std::atomic<uint32_t> g_countNullDereferences{0};

// State of each 4 KiB page of [0, kNullGuardSize) in the guest view. A trapping page is opened on
// its first fault so the access behaves as before; the first fault overall is kept for crash reports.
enum class NullGuard : uint8_t { Off, Trapping, Opened };
std::array<NullGuard, kNullGuardSize / kGuestPageSize> g_nullGuardPages{};
bool g_nullGuardArmed = false;
std::atomic<bool> g_haveNullDereference{false};
NullDereference g_firstNullDereference;

// Full register dumps for the first few committed regions. The one-line record
// below is emitted for every region regardless; the dump is what the historical
// checked path produced for an unmapped access, and it stays useful only while
// the log is still readable - a pointer that walks a large stride would
// otherwise bury the run in 65536 dumps.
constexpr uint32_t kUnmappedCpuDumpLimit = 16;

uint64_t RoundUp(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

std::string LastErrorText(const char* what) {
    std::ostringstream oss;
#if defined(_WIN32)
    oss << what << " failed (GetLastError=" << GetLastError() << ")";
#else
    oss << what << " failed (" << std::strerror(errno) << ")";
#endif
    return oss.str();
}

// Protects [address, address+size) with `protection`, bridging VirtualProtect (Windows) and
// mprotect (POSIX) so every fault-interception call site below can stay platform-neutral.
bool ProtectRange(uint8_t* address, uint64_t size, ProtectionFlags protection) {
#if defined(_WIN32)
    DWORD previous = 0;
    return VirtualProtect(address, static_cast<SIZE_T>(size), protection, &previous) != FALSE;
#else
    return mprotect(address, static_cast<size_t>(size), protection) == 0;
#endif
}

#if defined(_WIN32)
void ResolvePlacementApi() {
    if (g_virtualAlloc2 != nullptr && g_mapViewOfFile3 != nullptr && g_unmapViewOfFile2 != nullptr) return;
    HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    if (kernelBase == nullptr) kernelBase = LoadLibraryW(L"kernelbase.dll");
    if (kernelBase != nullptr) {
        g_virtualAlloc2 =
            reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kernelBase, "VirtualAlloc2"));
        g_mapViewOfFile3 =
            reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kernelBase, "MapViewOfFile3"));
        g_unmapViewOfFile2 =
            reinterpret_cast<UnmapViewOfFile2Fn>(GetProcAddress(kernelBase, "UnmapViewOfFile2"));
    }
    if (g_virtualAlloc2 == nullptr || g_mapViewOfFile3 == nullptr || g_unmapViewOfFile2 == nullptr) {
        throw std::runtime_error(
            "Flat guest memory requires Windows 10 1803 or newer (VirtualAlloc2/MapViewOfFile3 "
            "are unavailable on this system).");
    }
}
#endif

void EnsureReservation() {
    if (g_base != nullptr) return;
#if defined(_WIN32)
    ResolvePlacementApi();

    // The wrap alias below the base (kWrapGuard) is part of the same placeholder.
    void* requested = reinterpret_cast<void*>(kFixedFlatGuestBase - kWrapGuard);

    // One extra granule past 4 GiB stays a placeholder so an access that straddles
    // 0xFFFFFFFF faults instead of corrupting whatever the allocator happened to
    // place directly after the reservation. Where accesses fold their displacement
    // it doubles as the wrap alias of guest [0, kWrapGuard).
    void* reserved = g_virtualAlloc2(GetCurrentProcess(), requested,
                                     static_cast<SIZE_T>(kWrapGuard + kGuestSpaceSize + kAllocationGranularity),
                                     MEM_RESERVE | kMemReservePlaceholder, PAGE_NOACCESS,
                                     nullptr, 0);
    if (reserved == nullptr) {
        std::ostringstream oss;
        oss << "Unable to reserve the 4 GiB flat guest address space at 0x" << std::hex
            << reinterpret_cast<uintptr_t>(requested) << std::dec
            << " (GetLastError=" << GetLastError()
            << "). The translated code addresses guest memory through this fixed base, so it "
               "cannot fall back to another one. Something else in this process reserved the "
               "16 TiB region first - an injected DLL, an overlay or a debugging tool is the "
               "usual cause.";
        throw std::runtime_error(oss.str());
    }
    if (reserved != requested) {
        throw std::runtime_error(
            "The flat guest reservation did not land on the fixed base the translated code was "
            "compiled against.");
    }
#else
    void* requested = reinterpret_cast<void*>(kFixedFlatGuestBase);

    // No MAP_FIXED here (and deliberately no MAP_FIXED_NOREPLACE, which needs Linux 4.17+ -
    // this must work on kernels as old as 4.9): `requested` is only a hint. The kernel's
    // get_unmapped_area honors a page-aligned hint when the whole range is free, so this lands
    // on the fixed base in the normal case; if anything already occupies part of the range, the
    // kernel silently picks a different address instead of clobbering it, which the check below
    // catches - same "something got there first" contract as the Windows path, without needing
    // a specific kernel version.
    void* reserved = mmap(requested, kGuestSpaceSize + kAllocationGranularity, kProtNone,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reserved == MAP_FAILED) {
        std::ostringstream oss;
        oss << "Unable to reserve the 4 GiB flat guest address space at 0x" << std::hex
            << reinterpret_cast<uintptr_t>(requested) << std::dec
            << " (" << std::strerror(errno)
            << "). The translated code addresses guest memory through this fixed base, so it "
               "cannot fall back to another one.";
        throw std::runtime_error(oss.str());
    }
    if (reserved != requested) {
        munmap(reserved, kGuestSpaceSize + kAllocationGranularity);
        std::ostringstream oss;
        oss << "Unable to reserve the 4 GiB flat guest address space at 0x" << std::hex
            << reinterpret_cast<uintptr_t>(requested) << std::dec
            << ". Either something else in this process already occupies that address (an "
               "injected library, an overlay or a debugging tool is the usual cause), or this "
               "kernel's virtual address space does not reach that high (common on some 32-bit-"
               "userspace-compatible or older AArch64 configurations, e.g. a kernel built for "
               "39-bit virtual addresses) - in the latter case mmap() silently substitutes an "
               "address near the top of the space it does have instead of honoring the request.";
        throw std::runtime_error(oss.str());
    }
#endif

    g_base = static_cast<uint8_t*>(reserved) + kLowerWrap;
}

#if defined(_WIN32)
// Carves `size` bytes out of the enclosing placeholder so a view or a private
// commit can replace it. Splitting an exact-size placeholder is a no-op that
// reports ERROR_INVALID_PARAMETER; the caller validates the replacement.
void SplitPlaceholder(uint8_t* address, uint64_t size) {
    VirtualFree(address, static_cast<SIZE_T>(size), MEM_RELEASE | kMemPreservePlaceholder);
}
#endif

void MapSectionView(const Section& section, uint64_t sectionOffset, uint8_t* target,
                    uint64_t mappedSize) {
    const uint64_t guestBase = static_cast<uint64_t>(target - g_base);
#if defined(_WIN32)
    SplitPlaceholder(target, mappedSize);
    void* view = g_mapViewOfFile3(section.handle, GetCurrentProcess(), target, sectionOffset,
                                  static_cast<SIZE_T>(mappedSize), kMemReplacePlaceholder,
                                  PAGE_READWRITE, nullptr, 0);
    if (view == nullptr) {
        std::ostringstream oss;
        oss << "Unable to map guest region 0x" << std::hex << static_cast<int64_t>(guestBase)
            << " (+0x" << mappedSize << ") into the flat reservation" << std::dec
            << " (GetLastError=" << GetLastError() << ")";
        throw std::runtime_error(oss.str());
    }
#else
    // MAP_FIXED is safe (and needs no particular kernel version) here specifically because we're
    // deliberately overwriting a sub-range of the PROT_NONE reservation this module already owns
    // exclusively (see EnsureReservation) - unlike the initial reservation itself, there's no
    // "something else might already be there" concern to guard against.
    void* view = mmap(target, static_cast<size_t>(mappedSize), kProtReadWrite,
                      MAP_SHARED | MAP_FIXED, section.fd, static_cast<off_t>(sectionOffset));
    if (view == MAP_FAILED) {
        std::ostringstream oss;
        oss << "Unable to map guest region 0x" << std::hex << static_cast<int64_t>(guestBase)
            << " (+0x" << mappedSize << ") into the flat reservation" << std::dec << " ("
            << std::strerror(errno) << ")";
        throw std::runtime_error(oss.str());
    }
#endif
}

void MapGuestView(const Section& section, uint64_t sectionOffset, uint32_t guestBase,
                  uint64_t mappedSize) {
    MapSectionView(section, sectionOffset, g_base + guestBase, mappedSize);
}

// Replaces a placeholder with private committed memory. Used for the MMIO
// window (read-only zeros) and for on-demand commits of stray guest pages.
bool CommitPlaceholder(uint8_t* address, uint64_t size, ProtectionFlags protection) {
#if defined(_WIN32)
    SplitPlaceholder(address, size);
    void* result = g_virtualAlloc2(GetCurrentProcess(), address, static_cast<SIZE_T>(size),
                                   MEM_RESERVE | MEM_COMMIT | kMemReplacePlaceholder, protection,
                                   nullptr, 0);
    return result != nullptr;
#else
    // No separate reserve-vs-commit step is needed: the anonymous PROT_NONE reservation this
    // range came from is already demand-zero backed, so mprotect() alone both "commits" and
    // protects it.
    return ProtectRange(address, size, protection);
#endif
}

// One definition of the two windows lives in memory_access.h; these are the
// names the fault handler below reads.
bool IsMmio(uint32_t address) { return MemoryInline::IsMmioAddress(address); }
bool IsGpuFifo(uint32_t address) { return MemoryInline::IsGpuFifoAddress(address); }

// Host base of the wrap alias of the 64 KiB guest block at blockBase, or null if it has none.
uint8_t* WrapAliasFor(uint64_t blockBase) {
    if constexpr (kWrapGuard == 0) {
        (void)blockBase;
        return nullptr;
    } else {
        if (blockBase == 0) return g_base + kGuestSpaceSize;
        if (kLowerWrap && blockBase == kGuestSpaceSize - kLowerWrap) return g_base - kLowerWrap;
        return nullptr;
    }
}

// Whether each alias (index 0: guest block 0, index 1: the top guest block) currently maps its
// block's storage. Until then it is a no-access placeholder, like the unmapped block itself.
bool g_wrapAliasMapped[2] = {false, false};

bool& WrapAliasMapped(uint64_t blockBase) {
    return g_wrapAliasMapped[blockBase == 0 ? 0 : 1];
}

// Section objects created on demand for wrap blocks no region maps; kept for the process lifetime.
std::vector<Section>& WrapSections() {
    static std::vector<Section> sections;
    return sections;
}

// ProtectRange for a guest address range, applied to the wrap aliases of any block it covers, so an
// alias always faults exactly where its guest block does. Caller holds StateMutex().
bool ProtectGuestRange(uint64_t guestFirst, uint64_t size, ProtectionFlags protection) {
    // A failed guest change leaves the aliases alone, or an alias could trap a range the
    // caller never records and nothing would ever lift that trap.
    if (!ProtectRange(g_base + guestFirst, size, protection)) {
        return false;
    }
    if constexpr (kWrapGuard != 0) {
        for (const uint64_t blockBase : {uint64_t{0}, kGuestSpaceSize - kWrapGuard}) {
            if (!WrapAliasMapped(blockBase)) continue;
            const uint64_t first = std::max(guestFirst, blockBase);
            const uint64_t last = std::min(guestFirst + size, blockBase + kWrapGuard);
            if (first >= last) continue;
            ProtectRange(WrapAliasFor(blockBase) + (first - blockBase), last - first, protection);
        }
    }
    return true;
}

// Maps the alias of each wrap block a region already covers onto that region's storage.
void MapWrapAliasesLocked() {
    if constexpr (kWrapGuard != 0) {
        for (const uint64_t blockBase : {uint64_t{0}, kGuestSpaceSize - kWrapGuard}) {
            auto* const alias = WrapAliasFor(blockBase);
            if (!alias) continue;
            for (const auto& region : MappedRegions()) {
                if (blockBase < region.guestBase ||
                    blockBase + kWrapGuard > region.guestBase + region.mappedSize) {
                    continue;
                }
                const auto& section = Sections()[region.key];
                MapSectionView(section, region.sectionOffset + (blockBase - region.guestBase), alias, kWrapGuard);
                WrapAliasMapped(blockBase) = true;
                break;
            }
        }
    }
}

// Commits an unmapped wrap block as shared storage mapped both at the block and at its alias, so
// the two views stay one memory. Caller holds StateMutex().
bool CommitWrapBlockLocked(uint64_t blockBase) {
    Section section;
    section.size = kWrapGuard;
#if defined(_WIN32)
    section.handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(kWrapGuard), nullptr);
    if (section.handle == nullptr) return false;
#else
    section.fd = memfd_create("wiicompiled-guest-wrap", MFD_CLOEXEC);
    if (section.fd < 0) return false;
    if (ftruncate(section.fd, static_cast<off_t>(kWrapGuard)) != 0) {
        close(section.fd);
        return false;
    }
#endif
    try {
        MapSectionView(section, 0, g_base + blockBase, kWrapGuard);
        MapSectionView(section, 0, WrapAliasFor(blockBase), kWrapGuard);
    } catch (const std::exception&) {
#if defined(_WIN32)
        CloseHandle(section.handle);
#else
        close(section.fd);
#endif
        return false;
    }
    WrapSections().push_back(section);
    WrapAliasMapped(blockBase) = true;
    return true;
}

// Pages the game maps itself, with the memory they show. Grouped the way tlbie clears them.
constexpr uint32_t kTlbSets = 64;
std::array<std::unordered_map<uint32_t, uint32_t>, kTlbSets> g_gamePages;
uint8_t g_gamePageMapped[1u << 20]{};
bool g_gameMapsPages = false;
std::map<uint32_t, uint32_t> g_codeAliases;
std::atomic<bool> g_haveCodeAliases{false};

void UpdateCodeAliasLocked(uint32_t page, uint32_t physical) {
    const auto index = page / kGuestPageSize;
    const auto source = physical / kGuestPageSize;
    auto& guarded = RecompMod::g_executableWriteGuardPages[index];
    if (RecompMod::g_executableWriteGuardPages[source].load(std::memory_order_acquire)) {
        g_codeAliases[page] = physical;
        g_haveCodeAliases.store(true, std::memory_order_release);
        RecompMod::g_executableWriteGuardCoarsePages[page >> RecompMod::kExecutableWriteGuardCoarsePageShift].store(1);
        RecompMod::g_executableWriteGuardMidPages[page >> RecompMod::kExecutableWriteGuardMidPageShift].store(1);
        guarded.store(1, std::memory_order_release);
    } else {
        if (!guarded.load(std::memory_order_relaxed)) return;
        g_codeAliases.erase(page);
        g_haveCodeAliases.store(!g_codeAliases.empty(), std::memory_order_release);
        guarded.store(0, std::memory_order_release);
    }
    auto& pages = ExecutableProtectedPages();
    if (pages[index] != pages[source]) {
        if (!ProtectGuestRange(page, kGuestPageSize, pages[source] ? kProtRead : kProtReadWrite))
            throw std::runtime_error("Cannot update a mapped executable guest page.");
        pages[index] = pages[source];
    }
}

void RefreshCodeAliasesLocked(uint32_t start, uint32_t end) {
    if (!g_gameMapsPages || start >= Memory::kMem2PhysicalEnd) return;
    for (const auto& set : g_gamePages)
        for (const auto& [page, physical] : set)
            if (physical < end && physical + kGuestPageSize > start) UpdateCodeAliasLocked(page, physical);
}

// Pages a stray access committed. The game can still map them later.
std::array<std::unordered_set<uint32_t>, kTlbSets> g_strayPages;

// Makes a page fault again. Caller holds StateMutex().
void ReleasePageLocked(uint32_t page) {
#if defined(_WIN32)
    if (g_gamePageMapped[page / kGuestPageSize] != 0) {
        g_unmapViewOfFile2(GetCurrentProcess(), g_base + page, kMemPreservePlaceholder);
    } else {
        VirtualFree(g_base + page, kGuestPageSize, MEM_RELEASE | kMemPreservePlaceholder);
    }
#else
    mmap(g_base + page, kGuestPageSize, kProtNone, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
#endif
    if (g_codeAliases.erase(page)) {
        g_haveCodeAliases.store(!g_codeAliases.empty(), std::memory_order_release);
        RecompMod::g_executableWriteGuardPages[page / kGuestPageSize].store(0);
        ExecutableProtectedPages()[page / kGuestPageSize] = 0;
    }
    g_gamePageMapped[page / kGuestPageSize] = 0;
}

// Shows one page the way the game maps it. Caller holds StateMutex().
bool MapGamePageLocked(uint32_t address) {
    const uint32_t page = address & ~(kGuestPageSize - 1u);
    uint32_t physical = 0;
    if (WrapAliasFor(page & ~(kAllocationGranularity - 1u)) != nullptr || !PPC_FindMappedAddress(page, physical)) return false;
    // the fixed views stay as they are
    for (const auto& region : MappedRegions()) {
        if (page >= region.guestBase && page - region.guestBase < region.mappedSize) return false;
    }
    if (g_strayPages[(page / kGuestPageSize) % kTlbSets].erase(page) != 0) ReleasePageLocked(page);
    for (const auto& region : MappedRegions()) {
        const uint32_t start = region.guestBase & 0x1FFFFFFFu;
        if (region.key.backing == Backing::Owned || physical < start ||
            uint64_t{physical} - start + kGuestPageSize > region.mappedSize) continue;
        try {
            MapSectionView(Sections()[region.key], region.sectionOffset + (physical - start), g_base + page, kGuestPageSize);
        } catch (const std::exception&) {
            return false;
        }
        g_gamePages[(page / kGuestPageSize) % kTlbSets][page] = physical;
        g_gamePageMapped[page / kGuestPageSize] = 1;
        g_gameMapsPages = true;
        UpdateCodeAliasLocked(page, physical);
        return true;
    }
    return false;
}

// Forgets the pages of one tlb set that show something else now. Caller holds StateMutex().
void DropChangedPagesLocked(uint32_t set) {
    uint32_t physical = 0;
    std::erase_if(g_gamePages[set], [&](const auto& entry) {
        if (PPC_FindMappedAddress(entry.first, physical) && physical == entry.second) return false;
        ReleasePageLocked(entry.first);
        return true;
    });
    std::erase_if(g_strayPages[set], [&](uint32_t page) {
        if (!PPC_FindMappedAddress(page, physical)) return false;
        ReleasePageLocked(page);
        return true;
    });
}

void ProtectExecutableRangeLocked(uint32_t start, uint32_t end) {
    if (g_base == nullptr || RequiresCheckedAccess()) return;
    auto& protectedPages = ExecutableProtectedPages();
    // partial pages can also contain writable data. the retrace checks those.
    for (uint64_t page = RoundUp(start, kHostPageSize); page + kHostPageSize <= end; page += kHostPageSize) {
        const size_t index = page / kHostPageSize;
        if (protectedPages[index]) continue;
        if (MemoryInline::g_heldPages[index] ||
            (page < kNullGuardSize && g_nullGuardPages[index] == NullGuard::Trapping) ||
            ProtectGuestRange(page, kHostPageSize, kProtRead))
            protectedPages[index] = 1;
    }
}

void ApplyExecutableProtectionLocked() {
    for (const auto& [first, last] : ExecutableRanges()) ProtectExecutableRangeLocked(first, last);
}

// Traps the guest view of the low physical MEM1 pages. Translated code only reaches them through
// a NULL pointer; native code reads physical memory through the host view, which stays open.
void ApplyNullGuardLocked() {
    if (!g_nullGuardArmed || g_base == nullptr || RequiresCheckedAccess()) return;
    const bool mapped = std::any_of(MappedRegions().begin(), MappedRegions().end(),
                                    [](const MappedRegion& region) {
                                        return region.guestBase == 0 &&
                                               region.mappedSize >= kNullGuardSize;
                                    });
    if (!mapped) return;
    for (size_t page = 0; page < g_nullGuardPages.size(); ++page) {
        if (g_nullGuardPages[page] == NullGuard::Trapping) continue;
        if (ProtectGuestRange(page * kHostPageSize, kHostPageSize, kProtNone)) {
            g_nullGuardPages[page] = NullGuard::Trapping;
        }
    }
}

bool SameLayout(const std::vector<RegionRequest>& lhs, const std::vector<RegionRequest>& rhs) {
    if (lhs.size() != rhs.size()) return false;
    for (size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index].base != rhs[index].base || lhs[index].size != rhs[index].size ||
            lhs[index].backing != rhs[index].backing) {
            return false;
        }
    }
    return true;
}

uint64_t SectionOffsetFor(const RegionRequest& region) {
    switch (region.backing) {
    case Backing::Mem1:
        return region.base & 0x01FFFFFFu;  // 32 MiB MEM1 window
    case Backing::Mem2:
        return region.base & 0x0FFFFFFFu;  // 256 MiB MEM2 window
    case Backing::Owned:
    default:
        return 0;
    }
}

SectionKey KeyFor(const RegionRequest& region) {
    SectionKey key;
    key.backing = region.backing;
    key.ownedBase = region.backing == Backing::Owned ? region.base : 0;
    return key;
}

void ZeroMappedStorage() {
    for (auto& [key, section] : Sections()) {
        (void)key;
        if (section.hostView != nullptr && section.size != 0) {
            std::memset(section.hostView, 0, static_cast<size_t>(section.size));
        }
    }
}

#if defined(_WIN32)
LONG CALLBACK FlatGuestVectoredHandler(EXCEPTION_POINTERS* info) {
    const auto* record = info->ExceptionRecord;
    if (record == nullptr || record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        record->NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    void* faultAddress = reinterpret_cast<void*>(record->ExceptionInformation[1]);
    const bool isWrite = record->ExceptionInformation[0] != 0;
    if (HandleAccessViolation(faultAddress, isWrite)) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void InstallVectoredHandler() {
    if (g_vectoredHandle != nullptr) return;
    g_vectoredHandle = AddVectoredExceptionHandler(1, FlatGuestVectoredHandler);
    if (g_vectoredHandle == nullptr) {
        throw std::runtime_error(LastErrorText("AddVectoredExceptionHandler"));
    }
}
#endif

void ReportFatalGuestFault(const char* category, uint32_t guestAddress, bool isWrite,
                           const char* detail) {
    RT_LOG(RT_TAG_MEMORY) << "FATAL " << category << std::endl;
    std::cerr << "  guest address: 0x" << std::hex << std::uppercase << std::setw(8)
              << std::setfill('0') << guestAddress << std::dec << std::setfill(' ') << std::endl;
    std::cerr << "  access:        " << (isWrite ? "write" : "read") << std::endl;
    // The fault record carries the faulting address but not the width of the
    // access, so the size is genuinely unavailable on this path. The checked
    // path (runtime/src/memory.cpp) reports the exact length instead.
    std::cerr << "  access size:   unknown (not recoverable from the fault record)" << std::endl;
    std::cerr << "  active func:   0x" << std::hex << std::uppercase
              << RecompMod::CurrentTranslatedExecutionAddress() << std::dec << std::nouppercase
              << std::endl;
    std::cerr << "  detail:        " << detail << std::endl;
    if (auto* cpu = TryGetCpuContext()) {
        std::cerr << "  guest pc:      0x" << std::hex << cpu->pc << " lr=0x" << cpu->lr << std::dec
                  << std::endl;
        SystemBridge::DumpCpuState(cpu);
    }
    std::cerr.flush();
    std::ostringstream message;
    message << "The game stopped because translated code performed a forbidden guest memory "
               "access at 0x"
            << std::hex << std::uppercase << guestAddress << ".\n\n"
            << detail;
    ShowRuntimeFatalPopup(category, message.str());
    std::abort();
}

void ReportNullDereference(uint32_t guestAddress, bool isWrite, bool first) {
    RT_LOG(RT_TAG_MEMORY) << "WARNING guest NULL pointer dereference: " << (isWrite ? "write" : "read")
              << " at 0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
              << guestAddress << std::setfill(' ') << " active=0x"
              << RecompMod::CurrentTranslatedExecutionAddress();
    if (auto* cpu = TryGetCpuContext()) {
        std::cerr << " pc=0x" << cpu->pc << " lr=0x" << cpu->lr << " r1=0x" << cpu->gpr[1];
    }
    std::cerr << std::dec << std::nouppercase
              << ". Real hardware stops here; the access was allowed so the game behaves as before."
              << std::endl;
    if (first) {
        if (auto* cpu = TryGetCpuContext()) {
            RT_LOG(RT_TAG_MEMORY) << "===== DUMPING CPU STATE (NULL dereference) =====" << std::endl;
            SystemBridge::DumpCpuState(cpu);
        }
    }
    std::cerr.flush();
}

// Logged once per newly committed block since a silent commit would hide a wild guest pointer bug.
// Called with StateMutex() released so the register dump (which reads guest memory) can't deadlock against it.
void ReportUnmappedCommit(uint32_t guestAddress, uint64_t blockBase, uint64_t blockSize, bool isWrite,
                          uint32_t regionOrdinal) {
    RT_LOG(RT_TAG_MEMORY) << "WARNING unmapped guest touch: no mapped region for 0x" << std::hex
              << std::uppercase << std::setw(8) << std::setfill('0') << guestAddress
              << std::setfill(' ') << " (" << (isWrite ? "write" : "read")
              << "); committed zero-filled block 0x" << blockBase << "-0x"
              << (blockBase + blockSize) << " active=0x"
              << RecompMod::CurrentTranslatedExecutionAddress();
    if (auto* cpu = TryGetCpuContext()) {
        std::cerr << " pc=0x" << cpu->pc << " lr=0x" << cpu->lr << " r1=0x" << cpu->gpr[1];
    }
    std::cerr << std::dec << std::nouppercase << " region#" << regionOrdinal << std::endl;
    if (uint32_t physical = 0; guestAddress < Memory::kMem1CachedBase && PPC_FindMappedAddress(guestAddress, physical)) {
        RT_LOG(RT_TAG_MEMORY) << "the game itself maps this address to physical 0x" << std::hex << physical
                  << std::dec << ", which is not memory" << std::endl;
    }

    if (regionOrdinal <= kUnmappedCpuDumpLimit) {
        if (auto* cpu = TryGetCpuContext()) {
            RT_LOG(RT_TAG_MEMORY) << "===== DUMPING CPU STATE (unmapped touch) =====" << std::endl;
            SystemBridge::DumpCpuState(cpu);
        }
        if (regionOrdinal == kUnmappedCpuDumpLimit) {
            RT_LOG(RT_TAG_MEMORY) << "further unmapped commits log the one-line record only; the "
                         "shutdown summary reports the totals."
                      << std::endl;
        }
    }
    std::cerr.flush();
}

} // namespace

bool IsActive() {
    return g_initialized;
}

void Initialize(const std::vector<RegionRequest>& regions) {
    std::lock_guard<std::mutex> lock(StateMutex());

#if !defined(MKW_GUEST_FLAT_FIXED_PAGE_SIZE)
    g_requiresCheckedAccess = HostPageSize() > kGuestPageSize;
#endif

    if (g_initialized) {
        if (!SameLayout(g_activeRegions, regions)) {
            throw std::runtime_error(
                "The flat guest address space is mapped once per process; a second Memory::Init "
                "requested a different region layout. Restart the process instead of remapping.");
        }
        // Re-init keeps the mapping and restores the pristine interception
        // state: executable pages stay protected.
        ZeroMappedStorage();
        ApplyExecutableProtectionLocked();
        ApplyNullGuardLocked();
        return;
    }

    EnsureReservation();

    // Size every section from the highest byte any of its regions reaches.
    std::unordered_map<SectionKey, uint64_t, SectionKeyHash> sizes;
    for (const auto& region : regions) {
        if (region.size == 0) continue;
        if ((region.base % kAllocationGranularity) != 0) {
            std::ostringstream oss;
            oss << "Guest region base 0x" << std::hex << region.base
                << " is not 64 KiB aligned; the flat mapping cannot place it.";
            throw std::runtime_error(oss.str());
        }
        const uint64_t end = SectionOffsetFor(region) + region.size;
        auto& current = sizes[KeyFor(region)];
        current = std::max(current, end);
    }

    for (auto& [key, size] : sizes) {
        const uint64_t rounded = RoundUp(size, kAllocationGranularity);
        Section section;
        section.size = rounded;
#if defined(_WIN32)
        section.handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                            static_cast<DWORD>(rounded >> 32),
                                            static_cast<DWORD>(rounded & 0xFFFFFFFFu), nullptr);
        if (section.handle == nullptr) {
            throw std::runtime_error(LastErrorText("CreateFileMapping for guest RAM"));
        }
        section.hostView = static_cast<uint8_t*>(
            MapViewOfFile(section.handle, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(rounded)));
        if (section.hostView == nullptr) {
            throw std::runtime_error(LastErrorText("MapViewOfFile for the host guest-RAM alias"));
        }
#else
        // The section is an anonymous shared-memory object: the SAME physical pages get mapped
        // twice below (once here as the always-accessible host view, once per-region as the
        // guest view whose protection the fault handler controls), the same "one backing store,
        // two VA aliases" trick CreateFileMapping/MapViewOfFile(3) gives Windows.
        section.fd = memfd_create("wiicompiled-guest-ram", MFD_CLOEXEC);
        if (section.fd < 0) {
            throw std::runtime_error(LastErrorText("memfd_create for guest RAM"));
        }
        if (ftruncate(section.fd, static_cast<off_t>(rounded)) != 0) {
            throw std::runtime_error(LastErrorText("ftruncate for guest RAM"));
        }
        section.hostView = static_cast<uint8_t*>(
            mmap(nullptr, static_cast<size_t>(rounded), kProtReadWrite, MAP_SHARED, section.fd, 0));
        if (section.hostView == MAP_FAILED) {
            section.hostView = nullptr;
            throw std::runtime_error(LastErrorText("mmap for the host guest-RAM alias"));
        }
#endif
        Sections()[key] = section;
    }

    for (const auto& region : regions) {
        if (region.size == 0) continue;
        const auto& section = Sections()[KeyFor(region)];
        const uint64_t offset = SectionOffsetFor(region);
        const uint64_t mappedSize =
            std::min<uint64_t>(RoundUp(region.size, kAllocationGranularity), section.size - offset);
        MapGuestView(section, offset, region.base, mappedSize);
        MappedRegions().push_back(MappedRegion{KeyFor(region), region.base, region.size,
                                               mappedSize, offset, section.hostView});
    }
    MapWrapAliasesLocked();

    // MMIO stays inaccessible in both directions so the vectored handler can report missing HLE; the old
    // PAGE_READONLY read window that returned zero turned missing devices into silent hangs instead.
    if (!CommitPlaceholder(g_base + 0xCC000000u, 0x02000000u, kProtNone)) {
        throw std::runtime_error(LastErrorText("committing the no-access MMIO window"));
    }

    ApplyExecutableProtectionLocked();
    ApplyNullGuardLocked();
#if defined(_WIN32)
    InstallVectoredHandler();
#endif

    // Freshly created section objects are demand-zero, so no explicit clear is
    // needed on the first mapping (that would fault in all 152 MiB at startup).
    g_activeRegions = regions;
    g_initialized = true;

    RT_LOG(RT_TAG_MEMORY) << "guest address space reserved at 0x" << std::hex
              << reinterpret_cast<uintptr_t>(g_base) << std::dec << " (" << MappedRegions().size()
              << " regions, " << Sections().size() << " backing stores)" << std::endl;
}

uint8_t* HostPointer(uint32_t guestAddress) {
    if (!g_initialized) return nullptr;
    for (const auto& region : MappedRegions()) {
        if (guestAddress < region.guestBase) continue;
        const uint64_t offset = static_cast<uint64_t>(guestAddress) - region.guestBase;
        if (offset >= region.guestSize) continue;
        return region.hostView + region.sectionOffset + offset;
    }
    return nullptr;
}

uint8_t* GamePointer(uint32_t address, size_t length) {
    if (!g_initialized || RequiresCheckedAccess() || length == 0 || length > kGuestSpaceSize - address) return nullptr;
    const uint32_t last = (address + static_cast<uint32_t>(length - 1u)) / kGuestPageSize;
    for (uint32_t page = address / kGuestPageSize; page <= last; ++page) {
        if (g_gamePageMapped[page] != 0) continue;
        std::lock_guard<std::mutex> lock(StateMutex());
        if (g_gamePageMapped[page] == 0 && !MapGamePageLocked(page * kGuestPageSize)) return nullptr;
    }
    return g_base + address;
}

void DropGamePages(uint32_t address) {
    std::lock_guard<std::mutex> lock(StateMutex());
    DropChangedPagesLocked((address / kGuestPageSize) % kTlbSets);
}

void DropAllGamePages() {
    std::lock_guard<std::mutex> lock(StateMutex());
    for (uint32_t set = 0; set < kTlbSets; ++set) DropChangedPagesLocked(set);
}

void HoldPages(uint32_t address, size_t length) {
    if (RequiresCheckedAccess() || !g_initialized) return;
    std::lock_guard<std::mutex> lock(StateMutex());
    ProtectGuestRange(address, length, kProtNone);
}

void OpenPages(uint32_t address, size_t length) {
    if (RequiresCheckedAccess() || !g_initialized) return;
    std::lock_guard<std::mutex> lock(StateMutex());
    const auto& executable = ExecutableProtectedPages();
    const uint64_t end = address + static_cast<uint64_t>(length);
    for (uint64_t first = address; first < end;) {
        const uint8_t guarded = executable[first / kHostPageSize];
        uint64_t last = first + kHostPageSize;
        while (last < end && executable[last / kHostPageSize] == guarded) last += kHostPageSize;
        ProtectGuestRange(first, last - first, guarded ? kProtRead : kProtReadWrite);
        first = last;
    }
}

void RegisterExecutableRange(uint32_t start, uint32_t end) {
    if (RequiresCheckedAccess() || end <= start) return;
    std::lock_guard<std::mutex> lock(StateMutex());
    if (ExecutableRanges().emplace(start, end).second) {
        ProtectExecutableRangeLocked(start, end);
        RefreshCodeAliasesLocked(start, end);
    }
}

void UnregisterExecutableRange(uint32_t start, uint32_t end) {
    if (RequiresCheckedAccess() || end <= start) return;
    std::lock_guard<std::mutex> lock(StateMutex());
    if (!ExecutableRanges().erase({start, end}) || !g_base) return;
    auto& protectedPages = ExecutableProtectedPages();
    for (uint64_t page = RoundUp(start, kHostPageSize); page + kHostPageSize <= end; page += kHostPageSize) {
        const size_t index = page / kHostPageSize;
        if (!protectedPages[index]) continue;
        // held pages stay closed until OpenPages restores their current permission.
        if (!MemoryInline::g_heldPages[index] &&
            !(page < kNullGuardSize && g_nullGuardPages[index] == NullGuard::Trapping) &&
            !ProtectGuestRange(page, kHostPageSize, kProtReadWrite))
            throw std::runtime_error("Cannot release an executable guest page.");
        protectedPages[index] = 0;
    }
    RefreshCodeAliasesLocked(start, end);
}

std::vector<CodeAlias> ExecutableAliases(uint32_t address, size_t length) {
    if (!g_haveCodeAliases.load(std::memory_order_acquire)) return {};
    std::lock_guard lock(StateMutex());
    std::vector<CodeAlias> result;
    const auto end = uint64_t(address) + length;
    auto it = g_codeAliases.lower_bound(address & ~(kGuestPageSize - 1u));
    for (; it != g_codeAliases.end() && it->first < end; ++it) {
        const auto first = std::max(address, it->first);
        const auto last = std::min<uint64_t>(end, uint64_t(it->first) + kGuestPageSize);
        result.push_back({it->second + (first - it->first), last - first});
    }
    return result;
}

FaultCounters Counters() {
    FaultCounters counters;
    counters.mmio = g_countMmio.load(std::memory_order_relaxed);
    counters.efb = g_countEfb.load(std::memory_order_relaxed);
    counters.xguard = g_countXGuard.load(std::memory_order_relaxed);
    counters.unmapped = g_countUnmapped.load(std::memory_order_relaxed);
    counters.unmappedRegions = g_countUnmappedRegions.load(std::memory_order_relaxed);
    counters.nullDereferences = g_countNullDereferences.load(std::memory_order_relaxed);
    return counters;
}

void ArmNullGuard() {
    std::lock_guard<std::mutex> lock(StateMutex());
    g_nullGuardArmed = true;
    ApplyNullGuardLocked();
}

bool FirstNullDereference(NullDereference& out) noexcept {
    if (!g_haveNullDereference.load(std::memory_order_acquire)) return false;
    out = g_firstNullDereference;
    return true;
}

void LogFaultSummary() noexcept {
    static std::atomic<bool> reported{false};
    if (reported.exchange(true, std::memory_order_relaxed)) return;
    const FaultCounters counters = Counters();
    if (counters.nullDereferences != 0) {
        RT_LOG(RT_TAG_MEMORY) << "WARNING shutdown summary: the game accessed memory through a NULL "
                  "pointer on " << counters.nullDereferences << " distinct 4 KiB pages; search the "
                  "log for '[" RT_TAG_MEMORY "] WARNING guest NULL pointer dereference'." << std::endl;
    }
    if (counters.unmapped == 0) {
        RT_LOG(RT_TAG_MEMORY) << "shutdown summary: no unmapped guest touches (efb="
                  << counters.efb << " xguard=" << counters.xguard << " mmio=" << counters.mmio
                  << ")" << std::endl;
        std::cerr.flush();
        return;
    }
    RT_LOG(RT_TAG_MEMORY) << "WARNING shutdown summary: " << counters.unmapped
              << " unmapped guest touches across " << counters.unmappedRegions
              << " distinct regions were absorbed by on-demand commits. Each one is a "
                 "guest pointer that addressed nothing; search the log for "
                 "'[" RT_TAG_MEMORY "] WARNING unmapped guest touch' for the faulting addresses."
              << std::endl;
    RT_LOG(RT_TAG_MEMORY) << "shutdown summary: efb=" << counters.efb
              << " xguard=" << counters.xguard << " mmio=" << counters.mmio << std::endl;
    std::cerr.flush();
}

bool HandleAccessViolation(void* faultAddress, bool isWrite) noexcept {
    if (!g_initialized || faultAddress == nullptr) return false;

    const uintptr_t fault = reinterpret_cast<uintptr_t>(faultAddress);
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_base);
    const uintptr_t lowest = base - kLowerWrap;
    if (fault < lowest || fault - lowest >= kGuestSpaceSize + kLowerWrap + kWrapGuard) return false;

    // Truncation maps a fault in either wrap alias onto the guest address it stands for.
    const uint32_t guestAddress = static_cast<uint32_t>(fault - base);

    // 1) Held page. Its handler opens it, so the access goes through afterwards.
    if (MemoryInline::g_heldPages[guestAddress / kHostPageSize] != 0) {
        g_countEfb.fetch_add(1, std::memory_order_relaxed);
        MemoryInline::OpenHeldPages(guestAddress, 1, isWrite);
        return true;
    }

    // 2) Executable-write guard. Only writes trap (the pages are PAGE_READONLY),
    //    so a fault here is exactly the event the guard exists to report.
    {
        const uint32_t pageIndex = guestAddress >> 12;
        bool guarded = false;
        {
            std::lock_guard<std::mutex> lock(StateMutex());
            guarded = ExecutableProtectedPages()[pageIndex] != 0;
        }
        if (guarded) {
            g_countXGuard.fetch_add(1, std::memory_order_relaxed);
            // Aborts inside CheckExecutableWrite for an unsupported patch; the
            // width and value are not recoverable from the fault record, so the
            // report carries the exact address instead.
            if (!RecompMod::HandleExecutableWrite(guestAddress, 1, 0)) {
                // A permitted write (the REL loader relocating its own text).
                // Those arrive in bulk, so the page is opened permanently
                // rather than trapping every relocation.
                std::lock_guard<std::mutex> lock(StateMutex());
                if (ProtectGuestRange(static_cast<uint64_t>(pageIndex) << 12, kHostPageSize,
                                      kProtReadWrite)) {
                    ExecutableProtectedPages()[pageIndex] = 0;
                }
            }
            return true;
        }
    }

    // 3) NULL pointer: open the page and let the access through, as it was before the guard.
    if (guestAddress < kNullGuardSize) {
        bool opened = false;
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(StateMutex());
            const uint32_t page = guestAddress / kHostPageSize;
            if (g_nullGuardPages[page] == NullGuard::Opened) {
                // Another thread opened it between the fault and this lock.
                return true;
            }
            if (g_nullGuardPages[page] == NullGuard::Trapping &&
                ProtectGuestRange(static_cast<uint64_t>(page) * kHostPageSize, kHostPageSize,
                                  kProtReadWrite)) {
                g_nullGuardPages[page] = NullGuard::Opened;
                opened = true;
                if (!g_haveNullDereference.load(std::memory_order_relaxed)) {
                    first = true;
                    NullDereference record;
                    record.address = guestAddress;
                    record.isWrite = isWrite;
                    record.activeFunction = RecompMod::CurrentTranslatedExecutionAddress();
                    if (auto* cpu = TryGetCpuContext()) record.lr = cpu->lr;
                    g_firstNullDereference = record;
                    g_haveNullDereference.store(true, std::memory_order_release);
                }
            }
        }
        if (opened) {
            g_countNullDereferences.fetch_add(1, std::memory_order_relaxed);
            ReportNullDereference(guestAddress, isWrite, first);
            return true;
        }
    }

    // 4) MMIO. PAGE_NOACCESS makes both directions faults: a write has no backing device (including a GPU
    //    FIFO store the translator failed to lower), and a read would have to invent a register value;
    //    answering zero would turn a missing device into a silent hang, so both are reported instead.
    if (IsMmio(guestAddress)) {
        g_countMmio.fetch_add(1, std::memory_order_relaxed);
        if (IsGpuFifo(guestAddress)) {
            if (isWrite) {
                ReportFatalGuestFault(
                    "GPU FIFO write reached the flat memory path", guestAddress, isWrite,
                    "Gather-pipe stores must be lowered to GX_HLE_FIFO_Write*; the written value "
                    "cannot be recovered from a fault. Fix the translator lowering for this "
                    "store.");
            }
            ReportFatalGuestFault(
                "GPU FIFO read blocked", guestAddress, isWrite,
                "The gather pipe is write-only; nothing can be read back from it. The guest code "
                "that issued this load needs GX HLE, not a memory access.");
        }
        if (isWrite) {
            ReportFatalGuestFault("MMIO write blocked (non-GPU)", guestAddress, isWrite,
                                  "Hardware registers have no backing store. Add HLE for this "
                                  "device instead of letting the write land.");
        }
        ReportFatalGuestFault("MMIO read blocked (non-GPU)", guestAddress, isWrite,
                              "Hardware registers have no backing store. Answering zero would "
                              "hang the caller in a status poll instead of reporting the gap; "
                              "add HLE for this device.");
        return true;
    }

    // 5) Unmapped address: commit the block on demand (reproducing the old zero-fill sparse-map behavior)
    //    and report it, since a commit here means a wild guest pointer that would otherwise walk over silently.
    uint64_t blockSize = kAllocationGranularity;
    uint64_t blockBase = static_cast<uint64_t>(guestAddress) & ~(blockSize - 1u);
    {
        std::lock_guard<std::mutex> lock(StateMutex());
        if (g_gamePageMapped[guestAddress / kGuestPageSize] != 0) return true; // another thread was first
#if defined(_WIN32)
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(g_base + guestAddress, &mbi, sizeof(mbi)) == 0) return false;
        // A fault in a wrap alias whose block is committed but which maps nothing would refault
        // forever on resume; aliases are mapped together with their block, so this is never ours.
        const bool viaWrapAlias = fault < base || fault - base >= kGuestSpaceSize;
        if (viaWrapAlias && mbi.State == MEM_COMMIT && !WrapAliasMapped(blockBase)) return false;
        if (mbi.State == MEM_COMMIT) {
            // Another thread already committed this block: re-running the
            // access succeeds. Any other committed-but-inaccessible state is
            // not ours to fix - resuming would fault forever, so hand the
            // exception to the crash reporter instead.
            const bool writable = (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY |
                                                  PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
            const bool readable = writable || (mbi.Protect & (PAGE_READONLY | PAGE_EXECUTE_READ |
                                                              PAGE_EXECUTE)) != 0;
            return isWrite ? writable : readable;
        }
#else
        // mprotect has no VirtualQuery counterpart to ask "is this block already committed and
        // how", so this module tracks the same fact itself (g_strayPages, checked and
        // set under this same lock): once a block has been committed READ|WRITE by an earlier
        // call here (this thread's or a racing one's), every subsequent fault on it is a no-op
        // resume - there is no POSIX equivalent of "committed but insufficiently permissioned"
        // for a block only this function ever touches.
        if (g_strayPages[(guestAddress / kGuestPageSize) % kTlbSets].contains(guestAddress & ~(kGuestPageSize - 1u))) {
            return true;
        }
#endif
        if (MapGamePageLocked(guestAddress)) return true;
        if (WrapAliasFor(blockBase) != nullptr) {
            if (WrapAliasMapped(blockBase) || !CommitWrapBlockLocked(blockBase)) return false;
        } else {
            // leave the rest of the block free for the game to map
            if (g_gameMapsPages) {
                blockSize = kGuestPageSize;
                blockBase = static_cast<uint64_t>(guestAddress) & ~(blockSize - 1u);
            }
            if (!CommitPlaceholder(g_base + blockBase, blockSize, kProtReadWrite)) return false;
        }
        for (uint64_t page = blockBase; page < blockBase + blockSize; page += kGuestPageSize) {
            g_strayPages[(page / kGuestPageSize) % kTlbSets].insert(static_cast<uint32_t>(page));
        }
    }
    g_countUnmapped.fetch_add(1, std::memory_order_relaxed);
    const uint32_t ordinal = g_countUnmappedRegions.fetch_add(1, std::memory_order_relaxed) + 1u;
    ReportUnmappedCommit(guestAddress, blockBase, blockSize, isWrite, ordinal);
    return true;
}

} // namespace GuestFlat
