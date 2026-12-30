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
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#include "host_access.h"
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
#include <ucontext.h>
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

// Wrap aliases for displacement-folded accesses (flat_memory.h, kFlatFoldsDisplacement). An access
// to `base + d` that wraps past 0 or 2^32 lands exactly 4 GiB away from its guest address, inside
// one of two kWrapGuard aliases at the ends of the reservation: host [g_base - kWrapGuard, g_base)
// stands for guest [2^32 - kWrapGuard, 2^32) and host [g_base + 4 GiB, + kWrapGuard) for guest
// [0, kWrapGuard). Each alias maps the same storage as its guest block, mirrors every protection
// change made to that block, and its faults are handled under the wrapped guest address, so a
// wrapped access behaves exactly as the 32-bit-wrapped one. Zero where nothing folds.
constexpr uint64_t kWrapGuard = kFlatFoldsDisplacement ? kFlatWrapGuardSize : 0;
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
// MMIO window, the executable-write guard, deferred-EFB-read protection, the on-demand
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

VirtualAlloc2Fn g_virtualAlloc2 = nullptr;
MapViewOfFile3Fn g_mapViewOfFile3 = nullptr;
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

struct GuardedRange {
    uint32_t start = 0;
    uint64_t end = 0;
};

std::vector<GuardedRange>& ExecutableRanges() {
    static std::vector<GuardedRange> ranges;
    return ranges;
}

// 4 KiB guest pages currently PAGE_READONLY for the executable-write guard.
std::vector<uint8_t>& ExecutableProtectedPages() {
    static std::vector<uint8_t> pages(1u << 20, 0);  // 2^32 / 4 KiB
    return pages;
}

std::vector<GuardedRange>& DeferredRanges() {
    static std::vector<GuardedRange> ranges;
    return ranges;
}

#if !defined(_WIN32)
// Windows disambiguates a racing "unmapped touch" fault via VirtualQuery (did some other thread
// already commit this 64 KiB block, and is it actually accessible enough to satisfy this access).
// mprotect has no query counterpart, so this tracks the same fact ourselves: one bit per 64 KiB
// block, set the first time this module ever commits it, checked-and-set under StateMutex() so
// two threads racing on the same never-yet-committed block still report/commit exactly once.
std::vector<uint8_t>& UnmappedCommittedBlocks() {
    static std::vector<uint8_t> blocks(1u << 16, 0);  // 2^32 / 64 KiB
    return blocks;
}
#endif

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
    if (g_virtualAlloc2 != nullptr && g_mapViewOfFile3 != nullptr) return;
    HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    if (kernelBase == nullptr) kernelBase = LoadLibraryW(L"kernelbase.dll");
    if (kernelBase != nullptr) {
        g_virtualAlloc2 =
            reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kernelBase, "VirtualAlloc2"));
        g_mapViewOfFile3 =
            reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kernelBase, "MapViewOfFile3"));
    }
    if (g_virtualAlloc2 == nullptr || g_mapViewOfFile3 == nullptr) {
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

    g_base = static_cast<uint8_t*>(reserved) + kWrapGuard;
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
        if (blockBase == kGuestSpaceSize - kWrapGuard) return g_base - kWrapGuard;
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
            for (const auto& region : MappedRegions()) {
                if (blockBase < region.guestBase ||
                    blockBase + kWrapGuard > region.guestBase + region.mappedSize) {
                    continue;
                }
                const auto& section = Sections()[region.key];
                MapSectionView(section, region.sectionOffset + (blockBase - region.guestBase),
                               WrapAliasFor(blockBase), kWrapGuard);
                WrapAliasMapped(blockBase) = true;
                break;
            }
        }
    }
}

#if defined(_WIN32)
// Commits an unmapped wrap block as shared storage mapped both at the block and at its alias, so
// the two views stay one memory. Caller holds StateMutex().
bool CommitWrapBlockLocked(uint64_t blockBase) {
    Section section;
    section.size = kWrapGuard;
    section.handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(kWrapGuard), nullptr);
    if (section.handle == nullptr) return false;
    try {
        MapSectionView(section, 0, g_base + blockBase, kWrapGuard);
        MapSectionView(section, 0, WrapAliasFor(blockBase), kWrapGuard);
    } catch (const std::exception&) {
        return false;
    }
    WrapSections().push_back(section);
    WrapAliasMapped(blockBase) = true;
    return true;
}
#endif

void ApplyExecutableProtectionLocked() {
    if (g_base == nullptr || RequiresCheckedAccess()) return;
    auto& protectedPages = ExecutableProtectedPages();
    for (const auto& range : ExecutableRanges()) {
        // Only pages fully inside the range are protected: edge pages often share a page with data
        // (MKW's THP buffers do), so guarding them would fault legitimate stores; their writes still go through the checked path.
        const uint64_t first = RoundUp(range.start, kHostPageSize);
        const uint64_t last = static_cast<uint64_t>(range.end) & ~(kHostPageSize - 1u);
        if (last <= first) continue;
        for (uint64_t page = first; page < last; page += kHostPageSize) {
            const uint32_t pageIndex = static_cast<uint32_t>(page >> 12);
            if (protectedPages[pageIndex] != 0) continue;
            if (ProtectGuestRange(page, kHostPageSize, kProtRead)) {
                protectedPages[pageIndex] = 1;
            }
        }
    }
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
    if (HandleAccessViolation(faultAddress, isWrite, info->ContextRecord)) {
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

// Logged once per newly committed 64 KiB block since a silent commit would hide a wild guest pointer bug.
// Called with StateMutex() released so the register dump (which reads guest memory) can't deadlock against it.
void ReportUnmappedCommit(uint32_t guestAddress, uint64_t blockBase, bool isWrite,
                          uint32_t regionOrdinal) {
    RT_LOG(RT_TAG_MEMORY) << "WARNING unmapped guest touch: no mapped region for 0x" << std::hex
              << std::uppercase << std::setw(8) << std::setfill('0') << guestAddress
              << std::setfill(' ') << " (" << (isWrite ? "write" : "read")
              << "); committed zero-filled block 0x" << blockBase << "-0x"
              << (blockBase + kAllocationGranularity) << " active=0x"
              << RecompMod::CurrentTranslatedExecutionAddress();
    if (auto* cpu = TryGetCpuContext()) {
        std::cerr << " pc=0x" << cpu->pc << " lr=0x" << cpu->lr << " r1=0x" << cpu->gpr[1];
    }
    std::cerr << std::dec << std::nouppercase << " region#" << regionOrdinal << std::endl;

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
        // state: deferred ranges are gone, executable pages stay protected.
        for (const auto& range : DeferredRanges()) {
            const uint64_t first = static_cast<uint64_t>(range.start) & ~(kHostPageSize - 1u);
            const uint64_t last = RoundUp(range.end, kHostPageSize);
            ProtectGuestRange(first, last - first, kProtReadWrite);
        }
        DeferredRanges().clear();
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

    // MMIO stays inaccessible in both directions, so accesses the translator did not recognise trap and
    // reach the register model too.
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

void ProtectDeferredRange(uint32_t address, size_t length) {
    if (RequiresCheckedAccess() || !g_initialized || length == 0) return;
    if (length > kGuestSpaceSize - address) return;
    const uint64_t end = static_cast<uint64_t>(address) + length;
    std::lock_guard<std::mutex> lock(StateMutex());
    const uint64_t first = static_cast<uint64_t>(address) & ~(kHostPageSize - 1u);
    const uint64_t last = RoundUp(end, kHostPageSize);
    if (!ProtectGuestRange(first, last - first, kProtNone)) {
        // An unmapped destination cannot be trapped; the checked path still
        // clears the readable bias, so nothing silently reads stale bytes.
        return;
    }
    DeferredRanges().push_back(GuardedRange{address, end});
}

void UnprotectDeferredRange(uint32_t address, size_t length) {
    if (RequiresCheckedAccess() || !g_initialized || length == 0) return;
    if (length > kGuestSpaceSize - address) return;
    std::lock_guard<std::mutex> lock(StateMutex());
    auto& ranges = DeferredRanges();
    const uint64_t end = static_cast<uint64_t>(address) + length;
    const auto it = std::find_if(ranges.begin(), ranges.end(), [&](const GuardedRange& range) {
        return range.start == address && range.end == end;
    });
    if (it == ranges.end()) return;
    ranges.erase(it);
    const uint64_t first = static_cast<uint64_t>(address) & ~(kHostPageSize - 1u);
    const uint64_t last = RoundUp(end, kHostPageSize);
    ProtectGuestRange(first, last - first, kProtReadWrite);
}

void RegisterExecutableRange(uint32_t start, uint32_t end) {
    if (RequiresCheckedAccess() || end <= start) return;
    std::lock_guard<std::mutex> lock(StateMutex());
    auto& ranges = ExecutableRanges();
    if (std::any_of(ranges.begin(), ranges.end(), [&](const GuardedRange& range) {
            return range.start == start && range.end == end;
        })) {
        return;
    }
    ranges.push_back(GuardedRange{start, end});
    ApplyExecutableProtectionLocked();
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
              << " distinct 64 KiB regions were absorbed by on-demand commits. Each one is a "
                 "guest pointer that addressed nothing; search the log for "
                 "'[" RT_TAG_MEMORY "] WARNING unmapped guest touch' for the faulting addresses."
              << std::endl;
    RT_LOG(RT_TAG_MEMORY) << "shutdown summary: efb=" << counters.efb
              << " xguard=" << counters.xguard << " mmio=" << counters.mmio << std::endl;
    std::cerr.flush();
}

namespace {

uint64_t LoadRegister(uint32_t address, unsigned size) {
    switch (size) {
    case 1: return MemoryInline::Read8Slow(address);
    case 2: return MemoryInline::Read16Slow(address);
    case 4: return MemoryInline::Read32Slow(address);
    default: return MemoryInline::Read64Slow(address);
    }
}

void StoreRegister(uint32_t address, unsigned size, uint64_t value) {
    switch (size) {
    case 1: return MemoryInline::Write8Slow(address, static_cast<uint8_t>(value));
    case 2: return MemoryInline::Write16Slow(address, static_cast<uint16_t>(value));
    case 4: return MemoryInline::Write32Slow(address, static_cast<uint32_t>(value));
    default: return MemoryInline::Write64Slow(address, value);
    }
}

// runs the trapped instruction against the register model and moves the thread past it.
bool FinishRegisterAccess(uint32_t guestAddress, uintptr_t fault, void* hostContext) {
#if defined(__x86_64__)
    if (hostContext == nullptr) return false;
    HostAccess::Registers cpu;
#if defined(_WIN32)
    auto& context = *static_cast<CONTEXT*>(hostContext);
    static_assert(offsetof(CONTEXT, R15) - offsetof(CONTEXT, Rax) == sizeof(cpu.gpr) - sizeof(cpu.gpr[0]));
    std::memcpy(cpu.gpr, &context.Rax, sizeof(cpu.gpr));
    cpu.pc = context.Rip;
    cpu.flags = context.EFlags;
#else
    constexpr int order[] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                             REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    auto& host = static_cast<ucontext_t*>(hostContext)->uc_mcontext.gregs;
    for (size_t i = 0; i < std::size(order); ++i) cpu.gpr[i] = static_cast<uint64_t>(host[order[i]]);
    cpu.pc = static_cast<uint64_t>(host[REG_RIP]);
    cpu.flags = static_cast<uint32_t>(host[REG_EFL]);
#endif
    const bool finished = HostAccess::Complete(
        cpu, fault,
        [&](unsigned size) { return HostAccess::Swap(LoadRegister(guestAddress, size), size); },
        [&](unsigned size, uint64_t value) { StoreRegister(guestAddress, size, HostAccess::Swap(value, size)); });
    if (!finished) {
        RT_LOG(RT_TAG_MEMORY) << "host instruction:" << std::hex << std::setfill('0');
        for (int i = 0; i < 12; ++i) std::cerr << ' ' << std::setw(2) << +reinterpret_cast<const uint8_t*>(cpu.pc)[i];
        std::cerr << std::dec << std::setfill(' ') << std::endl;
        return false;
    }
#if defined(_WIN32)
    std::memcpy(&context.Rax, cpu.gpr, sizeof(cpu.gpr));
    context.Rip = cpu.pc;
    context.EFlags = cpu.flags;
#else
    for (size_t i = 0; i < std::size(order); ++i) host[order[i]] = static_cast<greg_t>(cpu.gpr[i]);
    host[REG_RIP] = static_cast<greg_t>(cpu.pc);
    host[REG_EFL] = cpu.flags;
#endif
    return true;
#else
    (void)guestAddress;
    (void)fault;
    (void)hostContext;
    return false;
#endif
}

} // namespace

bool HandleAccessViolation(void* faultAddress, bool isWrite, void* hostContext) noexcept {
    if (!g_initialized || faultAddress == nullptr) return false;

    const uintptr_t fault = reinterpret_cast<uintptr_t>(faultAddress);
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_base);
    const uintptr_t lowest = base - kWrapGuard;
    if (fault < lowest || fault - lowest >= kGuestSpaceSize + 2u * kWrapGuard) return false;

    // Truncation maps a fault in either wrap alias onto the guest address it stands for.
    const uint32_t guestAddress = static_cast<uint32_t>(fault - base);

    // 1) Deferred (EFB) read: materialize the pending copy and drop the trap for the whole 4 KiB page span,
    //    not just the registered range, since protection is page-granular. Leaving a range registered but
    //    unprotected would serve stale bytes without ever faulting again.
    {
        bool covered = false;
        uint32_t rangeStart = 0;
        uint64_t rangeEnd = 0;
        uint64_t spanFirst = 0;
        uint64_t spanLast = 0;
        {
            std::lock_guard<std::mutex> lock(StateMutex());
            auto& ranges = DeferredRanges();
            const auto it = std::find_if(ranges.begin(), ranges.end(), [&](const GuardedRange& r) {
                const uint64_t first = static_cast<uint64_t>(r.start) & ~(kHostPageSize - 1u);
                const uint64_t last = RoundUp(r.end, kHostPageSize);
                return guestAddress >= first && guestAddress < last;
            });
            if (it != ranges.end()) {
                covered = true;
                rangeStart = it->start;
                rangeEnd = it->end;
                ranges.erase(it);
                spanFirst = static_cast<uint64_t>(rangeStart) & ~(kHostPageSize - 1u);
                spanLast = RoundUp(rangeEnd, kHostPageSize);
                ProtectGuestRange(spanFirst, spanLast - spanFirst, kProtReadWrite);
            }
        }
        if (covered) {
            g_countEfb.fetch_add(1, std::memory_order_relaxed);
            try {
                MemoryInline::ResolveDeferredReads(
                    static_cast<uint32_t>(spanFirst), static_cast<size_t>(spanLast - spanFirst));
            } catch (const std::exception& error) {
                ReportFatalGuestFault("deferred read materialization failed", guestAddress, isWrite,
                                      error.what());
            }
            return true;
        }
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

    // 4) MMIO. PAGE_NOACCESS makes both directions faults. The register model answers them, except for a GPU
    //    FIFO store the translator failed to lower: drawing can't run from inside a fault.
    if (IsMmio(guestAddress)) {
        g_countMmio.fetch_add(1, std::memory_order_relaxed);
        if (isWrite && IsGpuFifo(guestAddress)) {
            ReportFatalGuestFault(
                "GPU FIFO write reached the flat memory path", guestAddress, isWrite,
                "Gather-pipe stores must be lowered to GX_HLE_FIFO_Write*. Fix the translator "
                "lowering for this store.");
        }
        try {
            if (FinishRegisterAccess(guestAddress, fault, hostContext)) return true;
        } catch (const std::exception& error) {
            ReportFatalGuestFault("hardware register access blocked", guestAddress, isWrite, error.what());
        }
        ReportFatalGuestFault("hardware register access blocked", guestAddress, isWrite,
                              "This host instruction can't be finished against the register model.");
        return true;
    }

    // 5) Unmapped address: commit the block on demand (reproducing the old zero-fill sparse-map behavior)
    //    and report it, since a commit here means a wild guest pointer that would otherwise walk over silently.
    const uint64_t blockBase = static_cast<uint64_t>(guestAddress) & ~(kAllocationGranularity - 1u);
    g_countUnmapped.fetch_add(1, std::memory_order_relaxed);
    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(StateMutex());
#if defined(_WIN32)
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(g_base + blockBase, &mbi, sizeof(mbi)) == 0) return false;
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
        // how", so this module tracks the same fact itself (UnmappedCommittedBlocks, checked and
        // set under this same lock): once a block has been committed READ|WRITE by an earlier
        // call here (this thread's or a racing one's), every subsequent fault on it is a no-op
        // resume - there is no POSIX equivalent of "committed but insufficiently permissioned"
        // for a block only this function ever touches.
        const uint32_t blockIndex = static_cast<uint32_t>(blockBase / kAllocationGranularity);
        if (UnmappedCommittedBlocks()[blockIndex] != 0) {
            return true;
        }
#endif
#if defined(_WIN32)
        if (WrapAliasFor(blockBase) != nullptr) {
            if (!CommitWrapBlockLocked(blockBase)) return false;
        } else
#endif
        if (!CommitPlaceholder(g_base + blockBase, kAllocationGranularity, kProtReadWrite)) {
            return false;
        }
#if !defined(_WIN32)
        UnmappedCommittedBlocks()[blockIndex] = 1;
#endif
        committed = true;
    }
    if (committed) {
        const uint32_t ordinal = g_countUnmappedRegions.fetch_add(1, std::memory_order_relaxed) + 1u;
        ReportUnmappedCommit(guestAddress, blockBase, isWrite, ordinal);
    }
    return true;
}

} // namespace GuestFlat
