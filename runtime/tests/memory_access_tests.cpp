#include "memory.h"
#include "guest_flat_memory.h"
#include "gx_guest_write.h"
#include "isa/big_endian.h"
#include "isa/ppc_isa_float.h"
#include "isa/ppc_isa_fpenv.h"
#include "isa/ppc_isa_quantized.h"
#include "system_bridge.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__linux__) && defined(__x86_64__)
#include <signal.h>
#include <ucontext.h>
#endif

// Link with memory.cpp and the platform's real guest_flat_memory implementation.
namespace RecompMod {
std::atomic<bool> g_executableWriteGuardEnabled{false};
std::atomic<uint8_t> g_executableWriteGuardPages[kExecutableWriteGuardPageCount]{};
std::atomic<uint8_t> g_executableWriteGuardCoarsePages[kExecutableWriteGuardCoarsePageCount]{};
std::atomic<uint8_t> g_executableWriteGuardMidPages[kExecutableWriteGuardMidPageCount]{};
uint32_t CurrentTranslatedExecutionAddress() noexcept { return 0x80012340u; }
bool HandleExecutableWrite(uint32_t, size_t, uint64_t) { return false; }
}

void SystemBridge::DumpCpuState(const CpuContext*) {}
// a game's own mappings: one block with its pages mixed up, and memory in two places it can move or take away
static uint32_t g_movingPage = 0x60000u;
bool PPC_FindMappedAddress(uint32_t address, uint32_t& physical) {
    if (address >> 12 == 0x50010u || address >> 12 == 0x50050u) {
        physical = g_movingPage + (address & 0xFFFu);
        return g_movingPage != 0;
    }
    physical = ((address & 0xFFFFu) + 0x40000u) ^ 0x1000u;
    return address >> 16 == 0x5000u;
}
void ShowRuntimeFatalPopup(std::string_view, std::string_view) noexcept { std::abort(); }
const char* MissingGuestSymbolName(uint32_t) { return nullptr; }

static std::vector<uint32_t>* fifoFloats;
extern "C" void GX_HLE_FIFO_WriteFloat(float value) {
    if (!fifoFloats) std::abort();
    fifoFloats->push_back(PpcBitCastToU32Inline(value));
}
static std::vector<uint32_t> fifoWords;
extern "C" void GX_HLE_FIFO_Write32(uint32_t word) { fifoWords.push_back(word); }
static std::vector<uint8_t> fifoBytes;
extern "C" void GX_HLE_FIFO_Write16(uint16_t value) {
    fifoBytes.push_back(static_cast<uint8_t>(value >> 8));
    fifoBytes.push_back(static_cast<uint8_t>(value));
}
extern "C" void GX_HLE_FIFO_Write8(uint8_t value) { fifoBytes.push_back(value); }

namespace {
constexpr size_t kBankSize = 2 * MemoryInline::kPageSize + 0x1000;
constexpr uint32_t kSmallBase = 0xE0000000u;
constexpr uint32_t kTopBase = 0xFFFF0000u;
constexpr std::array<uint32_t, 6> kBanks{
    0u, 0x80000000u, 0xC0000000u, 0x10000000u, 0x90000000u, 0xD0000000u};

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

Memory::Config TestConfig() {
    Memory::Config config;
    for (uint32_t base : kBanks)
        config.regions.push_back({"bank", base, kBankSize});
    config.regions.push_back({"small", kSmallBase, 0x1000});
    config.regions.push_back({"top", kTopBase, 0x10000});
    return config;
}

void TestInvalidConfig() {
    const auto* saved = Memory::GetPointer(0x80000000u);
    for (const auto& region : std::array<Memory::RegionConfig, 3>{
             Memory::RegionConfig{"huge", 0x80000000u, SIZE_MAX},
             Memory::RegionConfig{"wrap", kTopBase, 0x10001},
             Memory::RegionConfig{"wrap", 1u, SIZE_MAX}}) {
        Memory::Config invalid;
        invalid.regions.push_back(region);
        bool rejected = false;
        try {
            Memory::Init(invalid);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        Require(rejected, "invalid region size was accepted");
        Require(Memory::GetPointer(0x80000000u) == saved,
                "invalid region size discarded the existing memory map");
    }
}

template <size_t Count>
void CheckStackGprs(MemoryInline::StackGprBlock<Count> regs) {
    constexpr size_t length = sizeof(regs.words);
    for (size_t offset = 1; offset <= length; ++offset) {
        uint8_t bytes[2 * length + 1]{};
        MemoryInline::WriteStackGprs(bytes + offset, regs);
        Require(bytes[offset - 1] == 0 && bytes[offset + length] == 0, "stack store outside range");
        for (size_t i = 0; i < length; ++i) {
            const auto expected = static_cast<uint8_t>(regs.words[i / 4] >> (24 - 8 * (i % 4)));
            Require(bytes[offset + i] == expected, "stack GPR byte order");
        }
        const auto loaded = MemoryInline::ReadStackGprs<Count>(bytes + offset);
        Require(std::memcmp(regs.words, loaded.words, sizeof(regs.words)) == 0, "stack GPR round trip");
    }
}

void TestStackGprs() {
    CheckStackGprs<4>({{0x0102ABCDu, 0xFFFFFFFFu, 0x800000FFu, 0x12345678u}});
    CheckStackGprs<8>({{0x0102ABCDu, 0xFFFFFFFFu, 0x800000FFu, 0x12345678u,
                        0xABCDEF21u, 0x87654321u, 0x10203040u, 0xF0E0D0C0u}});
}

void TestUnalignedBigEndianScalars() {
    std::array<uint8_t, 16> bytes{};
    bytes.front() = 0xaa;
    bytes.back() = 0xbb;
    BigEndian::Write16(bytes.data(), 1, 0x1234);
    BigEndian::Write32(bytes.data(), 3, 0x89abcdef);
    BigEndian::Write64(bytes.data(), 7, 0x0102030405060708ull);
    const std::array<uint8_t, 16> expected{
        0xaa, 0x12, 0x34, 0x89, 0xab, 0xcd, 0xef, 1, 2, 3, 4, 5, 6, 7, 8, 0xbb};
    Require(bytes == expected, "unaligned big-endian stores changed byte order or adjacent bytes");
    Require(BigEndian::Read16(bytes.data() + 1) == 0x1234, "unaligned big-endian halfword");
    Require(BigEndian::Read32(bytes.data() + 3) == 0x89abcdef, "unaligned big-endian word");
    BigEndian::WriteFloat32(bytes.data() + 3, -0.0f);
    Require(BigEndian::Read32(bytes.data() + 3) == 0x80000000, "negative zero lost its sign");
}

void TestRanges() {
    for (uint32_t base : kBanks) {
        const uint32_t end = base + static_cast<uint32_t>(kBankSize);
        Require(Memory::Contains(base, 0), "empty range at bank start failed");
        Require(Memory::Contains(end, 0), "empty range at bank end failed");
        Require(!Memory::Contains(end + 1, 0), "empty range beyond bank end passed");
        Require(Memory::GetPointer(end, 0) == Memory::GetPointer(base) + kBankSize,
                "bank end pointer changed");
        Require(Memory::Contains(base, kBankSize), "whole bank range failed");
        Require(!Memory::Contains(base, kBankSize + 1), "range beyond bank passed");
        Require(Memory::Contains(end - 8, 8), "exact endpoint failed");
        Require(!Memory::Contains(end - 8, 9), "one-byte overrun passed");
        Require(!Memory::Contains(end, 1), "nonempty bank end passed");
        Require(Memory::Contains(base + MemoryInline::kPageSize - 4, 16),
                "valid page-crossing range failed");

        for (uint32_t address : {base, base + 1, end - 1, end}) {
            for (size_t length : {SIZE_MAX, SIZE_MAX - 1, SIZE_MAX - size_t(address),
                                  size_t(GuestFlat::kGuestSpaceSize)}) {
                uint8_t* pointer = Memory::GetPointer(base);
                Require(!MemoryInline::TryGetPointerFast(address, length, pointer) && !pointer,
                        "fast range lookup accepted an oversized native length");
                Require(!Memory::Contains(address, length),
                        "region lookup accepted an oversized native length");
                Require(!MemoryInline::TryGetWritablePointerFast(address, length, pointer),
                        "writable lookup accepted an oversized native length");
            }
        }
        uint8_t* pointer = nullptr;
        Require(MemoryInline::TryGetPointerFast(end, 0, pointer),
                "partial-page end pointer failed");
        Require(!MemoryInline::TryGetWritablePointerFast(end, 0, pointer),
                "writable lookup accepted an empty range");
    }

    Require(!Memory::Contains(0x70000000u, 0), "unmapped empty range passed");
    Require(Memory::Contains(UINT32_MAX, 1), "last guest byte failed");
    Require(!Memory::Contains(UINT32_MAX, 2), "guest address wrap passed");
    Require(Memory::Contains(kTopBase, 0x10000), "range ending at 4 GiB failed");
    Require(!Memory::Contains(kTopBase, 0x10001), "range exceeding 4 GiB passed");
    bool rejected = false;
    try {
        (void)Memory::GetPointer(0x80000001u, SIZE_MAX);
    } catch (const Memory::AccessViolation& error) {
        rejected = error.address() == 0x80000001u && error.length() == SIZE_MAX;
    }
    Require(rejected, "GetPointer did not reject the overflowing range");

    for (size_t bank = 0; bank < 2; ++bank) {
        const uint32_t physical = bank == 0 ? 0u : 0x10000000u;
        const uint32_t value = 0x12345678u + static_cast<uint32_t>(bank);
        Memory::Write32(physical + 0x100, value);
        Require(Memory::Read32(physical + 0x80000100u) == value &&
                Memory::Read32(physical + 0xC0000100u) == value,
                "cached/uncached aliases lost coherence");

        const uint32_t split = physical + MemoryInline::kPageSize - 4;
        MemoryInline::FlatWriteFloat64(split + 0xC0000000u, PpcBitCastToDoubleInline(0x0123456789ABCDEFull));
        Require(Memory::Read32(split + 0x80000000u) == 0x01234567u &&
                    Memory::Read32(split + 4) == 0x89ABCDEFu && Memory::Read8(split + 7) == 0xEF,
                "cross-page double changed byte order through a RAM alias");
    }

    Require(MemoryInline::ResolveStackRangeHost(0x80010000u, 16) ==
                (GuestFlat::RequiresCheckedAccess() ? nullptr : MKW_FLAT_GUEST_BASE + 0x80010000u),
            "stack range did not follow host page policy");
    Require(!MemoryInline::ResolveStackRangeHost(0u, 0) && !MemoryInline::ResolveStackRangeHost(0u, 0x10001),
            "stack range exceeded the displacement window");
    Require(MemoryInline::ResolveStackRangeHost(kTopBase, 0x10000) ==
                (GuestFlat::RequiresCheckedAccess() ? nullptr : MKW_FLAT_GUEST_BASE + kTopBase),
            "stack range ending at 4 GiB failed");
    auto* wrapped = MemoryInline::ResolveStackRangeHost(0xFFFFFFF8u, 16);
    if constexpr (GuestFlat::kFlatFoldsDisplacement) {
        Require(wrapped != nullptr, "a wrapped stack range could not use the alias");
        const auto last = Memory::Read64(0xFFFFFFF8u);
        const auto first = Memory::Read64(0u);
        Memory::Write64(0xFFFFFFF8u, 0x0123456789ABCDEFull);
        Memory::Write64(0u, 0xFEDCBA9876543210ull);
        const auto quad = MemoryInline::ReadStackGprs(wrapped);
        Memory::Write64(0xFFFFFFF8u, last);
        Memory::Write64(0u, first);
        Require(quad.words[0] == 0x01234567u && quad.words[1] == 0x89ABCDEFu &&
                    quad.words[2] == 0xFEDCBA98u && quad.words[3] == 0x76543210u,
                "wrapped stack range did not map the first guest page");
    } else {
        Require(!wrapped, "stack range wrapped without a host alias");
    }
    Require(MemoryInline::ResolveRangeHost(0u, 0, 0, true, false) == nullptr,
            "resolved range accepted zero length");
    Require(MemoryInline::ResolveRangeHost(0u, 0, UINT32_MAX, true, false) == nullptr,
            "resolved range accepted an enormous length");
    Require(MemoryInline::ResolveRangeHost(0u, 0, MemoryInline::kPageSize + 1, true, false) == nullptr,
            "resolved range exceeded its maximum length");
    Require(MemoryInline::ResolveRangeHost(UINT32_MAX, 0, 2, true, false) == nullptr,
            "resolved range wrapped the guest address");
    Require(MemoryInline::ResolveRangeHost(0xCBFFFFFFu, 0, 2, false, true) == nullptr,
            "resolved write crossed into MMIO");
    Require(MemoryInline::ResolveRangeHost(0xCDFFFFFFu, 0, 2, false, true) == nullptr,
            "resolved write crossed out of MMIO");
    if (!GuestFlat::RequiresCheckedAccess()) {
        Require(MemoryInline::ResolveRangeHost(UINT32_MAX, 0, 1, true, false) ==
                    MKW_FLAT_GUEST_BASE + UINT32_MAX,
                "resolved range ending at 4 GiB failed");
        Require(MemoryInline::ResolveRangeHost(UINT32_MAX, 1, 1, true, false) == MKW_FLAT_GUEST_BASE,
                "effective-address addition stopped wrapping at 32 bits");
        Require(MemoryInline::ResolveRangeHost(4u, -4, 1, true, false) == MKW_FLAT_GUEST_BASE,
                "negative effective-address offset failed");
    }
}

void TestWritableRanges() {
    const double pair = PpcMakePairedResultInline(1.0f, -2.0f).d;
    PpcStorePairPsqFloatStackInline(0xCC008000u, pair);
    PpcStoreSinglePsqFloatStackInline(0xCC008000u, pair);
    Require(fifoWords == std::vector<uint32_t>{0x3F800000u, 0xC0000000u, 0x3F800000u},
            "stack helper bypassed FIFO policy");
    PpcStorePairPsqFloatStackFromScalarDInline<296>(0xCC008000u, -2.0);
    Require(fifoWords.size() == 5 && fifoWords[3] == 0xC0000000u && fifoWords[4] == 0xC0000000u,
            "displaced scalar stack save bypassed FIFO policy");
    constexpr uint32_t base = 0x80018000;
    MemoryInline::WriteResolved8(nullptr, 1, base, 0x12);
    MemoryInline::WriteResolved16(nullptr, 2, base + 2, 0x3456);
    MemoryInline::WriteResolved32(nullptr, 4, base + 4, 0x789ABCDE);
    MemoryInline::WriteResolved64(nullptr, 8, base + 8, 0x123456789ABCDEF0ull);
    MemoryInline::WriteResolvedFloat32(nullptr, 16, base + 16, -1.5);
    MemoryInline::WriteResolvedFloat32KnownSingle(nullptr, 20, base + 20, 2.5);
    MemoryInline::WriteResolvedFloat64(nullptr, 24, base + 24, -3.25);
    Require(Memory::Read8(base) == 0x12 && Memory::Read16(base + 2) == 0x3456 &&
            Memory::Read32(base + 4) == 0x789ABCDE && Memory::Read64(base + 8) == 0x123456789ABCDEF0ull &&
            Memory::ReadFloat32(base + 16) == -1.5f && Memory::ReadFloat32(base + 20) == 2.5f &&
            Memory::ReadFloat64(base + 24) == -3.25, "unresolved stores corrupted values");

    uint8_t* pointer = nullptr;
    Require(MemoryInline::TryGetWritablePointerFast(kSmallBase + 0xFFC, 4, pointer),
            "small mapping exact endpoint failed");
    Require(!MemoryInline::TryGetWritablePointerFast(kSmallBase + 0xFFC, 5, pointer),
            "small mapping overrun passed");
    Require(!MemoryInline::TryGetWritablePointerFast(kSmallBase + 0x1001, 1, pointer),
            "small mapping offset beyond limit passed");
    Require(!MemoryInline::TryGetWritablePointerFast(UINT32_MAX, 2, pointer),
            "writable range wrapped the guest address");
    const uint32_t executable = 0x80004000u;
    RecompMod::g_executableWriteGuardPages[executable >> 12].store(1);
    RecompMod::g_executableWriteGuardCoarsePages[executable >> 20].store(1);
    Memory::RefreshWritableFastPathsForExecutableRanges();
    Require(MemoryInline::g_sparseWritablePageTables[executable >> 20] != nullptr,
            "test did not reach sparse writable lookup");
    Require(MemoryInline::TryGetWritablePointerFast(executable - 8, 8, pointer),
            "sparse writable exact endpoint failed");
    Require(!MemoryInline::TryGetWritablePointerFast(executable - 1, 2, pointer),
            "sparse writable range crossed an executable page");
    Require(!MemoryInline::TryGetWritablePointerFast(executable, 1, pointer),
            "sparse writable range entered an executable page");
    Require(!MemoryInline::TryGetWritablePointerFast(executable - 1, SIZE_MAX, pointer),
            "sparse writable lookup accepted an overflowing length");
    RecompMod::g_executableWriteGuardPages[executable >> 12].store(0);
    RecompMod::g_executableWriteGuardCoarsePages[executable >> 20].store(0);
    Memory::RefreshWritableFastPathsForExecutableRanges();
}

// ranges with a callback of their own, on top of the held pages
struct HeldRange {
    uint32_t address;
    size_t length;
    bool (*callback)(void*);
    void* user;
};
std::vector<HeldRange> g_heldRanges;

void OnHeldAccess(uint32_t address, bool) {
    const auto onPage = [page = address >> 12](const HeldRange& range) {
        return range.address >> 12 <= page && page <= (range.address + range.length - 1) >> 12;
    };
    std::vector<HeldRange> touched;
    std::copy_if(g_heldRanges.begin(), g_heldRanges.end(), std::back_inserter(touched), onPage);
    std::erase_if(g_heldRanges, onPage);
    for (const auto& range : touched) Memory::OpenPages(range.address, range.length);
    for (const auto& range : touched) range.callback(range.user);
}

void Hold(uint32_t address, size_t length, bool (*callback)(void*), void* user) {
    Memory::SetHeldAccessHandler(OnHeldAccess);
    g_heldRanges.push_back({address, length, callback, user});
    Memory::HoldPages(address, length);
}

void OpenAll() {
    for (const auto& range : g_heldRanges) Memory::OpenPages(range.address, range.length);
    g_heldRanges.clear();
}

bool CountRead(void* user) {
    ++*static_cast<unsigned*>(user);
    return true;
}

void TestStackReads() {
    constexpr uint32_t base = 0x80010001u;
    auto* data = Memory::GetPointer(base, 8);
    auto materialize = [](void* data) {
        const uint8_t bytes[] = {0x3F, 0x80, 0, 0, 0x40, 0, 0, 0};
        std::memcpy(data, bytes, sizeof(bytes));
        return true;
    };
    auto defer = [&] {
        std::memset(data, 0, 8);
        Hold(base, 8, materialize, data);
    };
    defer();
    Require(MemoryInline::FlatRead8(base) == 0x3Fu, "held byte stack read");
    defer();
    Require(MemoryInline::FlatRead16(base) == 0x3F80u, "held halfword stack read");
    defer();
    Require(MemoryInline::FlatRead32(base) == 0x3F800000u, "held word stack read");
    defer();
    Require(PpcBitCastToU64Inline(MemoryInline::FlatReadFloat64(base)) == 0x3F80000040000000ull, "held doubleword stack read");
    // a flat pair load only materializes through the fault handler.
    if (GuestFlat::kFlatFoldsDisplacement || GuestFlat::RequiresCheckedAccess()) {
        defer();
        const double pair = PpcLoadPairPsqFloatStackInline(base);
        Require(PpcGetPs0Inline(pair) == 1.0f && PpcGetPs1Inline(pair) == 2.0f, "held paired stack read");
        defer();
        const double displaced = PpcLoadPairPsqFloatDInline<32760>(base);
        Require(PpcGetPs0Inline(displaced) == 1.0f && PpcGetPs1Inline(displaced) == 2.0f,
                "held displaced paired stack read");
    }
    OpenAll();
}

void TestStackGprPages() {
    if constexpr (!GuestFlat::kFlatFoldsDisplacement) return;
    constexpr uint32_t base = 0x80010FF8u;
    auto* slots = MemoryInline::ResolveStackRangeHost(base, 16);
    Require(slots != nullptr, "stack slots failed resolution");
    const MemoryInline::StackGprQuad regs{{1, 2, 3, 4}};
    uint64_t before = 0;
    auto observe = [](void* data) {
        *static_cast<uint64_t*>(data) = Memory::Read64(base);
        Memory::Write64(base, 0x1122334455667788ull);
        return true;
    };
    Memory::Write64(base, 0);
    const MemoryInline::StackGprBlock<8> wide{{1, 2, 3, 4, 5, 6, 7, 8}};
    Hold(base + 8, 8, observe, &before);
    MemoryInline::WriteStackGprs(slots, wide);
    Require(before == 0x0000000100000002ull && Memory::Read64(base) == 0x1122334455667788ull,
            "eight-register save crossed a held page out of order");
    Memory::Write64(base, 0x0000000100000002ull);
    Hold(base + 8, 8, observe, &before);
    const auto restored = MemoryInline::ReadStackGprs<8>(slots);
    Require(std::memcmp(&restored, &wide, sizeof(wide)) == 0 && Memory::Read64(base) == 0x1122334455667788ull,
            "eight-register restore crossed a held page out of order");
    Memory::Write64(base, 0);
    Hold(base + 8, 8, observe, &before);
    MemoryInline::WriteStackGprs(slots, regs);
    Require(before == 0x0000000100000002ull && Memory::Read64(base) == 0x1122334455667788ull &&
                Memory::Read64(base + 8) == 0x0000000300000004ull,
            "stack GPR save combined accesses across a held page");

    Memory::Write64(base, 0x0000000100000002ull);
    Hold(base + 8, 8, observe, &before);
    const auto loaded = MemoryInline::ReadStackGprs(slots);
    Require(std::memcmp(&loaded, &regs, sizeof(regs)) == 0 && Memory::Read64(base) == 0x1122334455667788ull,
            "stack GPR restore combined accesses across a held page");
    unsigned calls = 0;
    Hold(base + 8, 8, CountRead, &calls);
    MemoryInline::ReadStackGprs(slots);
    Require(calls == 1, "unused GPRs lost their guest loads");
    OpenAll();
}

void TestStackFprPages() {
    if constexpr (!GuestFlat::kFlatFoldsDisplacement) return;
    constexpr uint32_t base = 0x80010FF0u;
    auto* slots = MemoryInline::ResolveStackRangeHost(base, 32);
    auto* pairs = MemoryInline::ResolvePsqPairHostD<8>(base + 8);
    Require(slots && pairs, "ordinary stack slots failed resolution");
    unsigned order = 0;
    struct Page { unsigned& order; unsigned digit; } low{order, 1}, high{order, 2};
    auto record = [](void* data) {
        auto& page = *static_cast<Page*>(data);
        page.order = 10 * page.order + page.digit;
        return true;
    };
    auto protect = [&] {
        order = 0;
        Hold(base, 8, record, &low);
        Hold(base + 16, 8, record, &high);
    };
    protect();
    PpcSaveStackFprsInline(slots, pairs, {-1.0, 2.0});
    Require(order == 21, "stack FPR save accessed guest pages out of order");
    protect();
    double first, second;
    PpcRestoreStackFprsInline(slots, first, second);
    Require(order == 21 && first == -1.0 && second == 2.0,
            "stack FPR restore accessed guest pages out of order");
    protect();
    PpcRestoreStackFprsInline(slots, first, second);
    Require(order == 21, "unused FPRs lost their guest loads");
    protect();
    const auto scheduled = PpcRestoreStackFprInline(slots + 16);
    const volatile uint32_t gpr = MemoryInline::ReadStackGprs(slots).words[0];
    Require(gpr == 0xBFF00000u && scheduled == 2.0 && order == 21,
            "scheduled final FPR load moved past the GPR restore");

    // Both doubles end before the page containing the second paired save.
    unsigned calls = 0;
    auto* tail = MemoryInline::ResolveStackRangeHost(base - 8, 24);
    Require(tail != nullptr, "ordinary stack tail failed resolution");
    Memory::Write64(base - 8, PpcBitCastToU64Inline(-3.0));
    Hold(base + 16, 8, CountRead, &calls);
    PpcRestoreStackFprsInline(tail, first, second);
    Require(calls == 0 && first == -3.0 && PpcBitCastToU64Inline(second) == 0xBF800000BF800000ull,
            "stack FPR restore touched a paired slot beyond the final double");
    auto* three = MemoryInline::ResolveStackRangeHost(base - 32, 48);
    Require(three != nullptr, "three stack slots failed resolution");
    PpcSaveStackFprsInline(three, three + 8, {1.0, 2.0, 3.0});
    Require(calls == 0 && Memory::Read64(base + 8) == 0x4040000040400000ull,
            "three stack FPR saves touched a fourth slot or lost the third");
    OpenAll();
}

void TestStackGuardProbe() {
    constexpr uint32_t guard = 0x80012000u;
    constexpr uint32_t frame = 0x80120000u;
    constexpr uint32_t length = 40;
    using MemoryInline::ProbeStackGuard8;
    for (uint32_t value = 0; value < 256; ++value) {
        Memory::Write8(guard, static_cast<uint8_t>(value));
        const auto expected = GuestFlat::RequiresCheckedAccess() ? 0 : static_cast<int8_t>(value);
        Require(ProbeStackGuard8(guard, frame, length) == expected, "guard sign extension");
    }
    for (uint32_t offset = 0; offset < length; ++offset) {
        Memory::Write8(frame + offset, 1);
        Require(ProbeStackGuard8(frame + offset, frame, length) == 0 &&
                ProbeStackGuard8(frame + offset + 0x40000000u, frame, length) == 0 &&
                ProbeStackGuard8(frame + offset, frame - 0x80000000u, length) == 0,
                "frame aliases guard");
    }
    constexpr uint32_t nextPage = frame + MemoryInline::kWritableSubPageSize;
    const int32_t expected = GuestFlat::RequiresCheckedAccess() ? 0 : -1;
    Require(ProbeStackGuard8(guard, nextPage - length, length) == expected &&
            ProbeStackGuard8(guard, nextPage - length + 1, length) == 0,
            "frame must fit in one exact page");
    Require(ProbeStackGuard8(guard, frame, 0) == 0 &&
            ProbeStackGuard8(guard, frame, UINT32_MAX) == 0 &&
            ProbeStackGuard8(guard, 0x801FFFFCu, length) == 0 &&
            ProbeStackGuard8(guard, 0xFFFFFFF0u, length) == 0,
            "invalid frame range admitted");
    Require(ProbeStackGuard8(guard, 0xCC008000u, length) == 0 &&
            ProbeStackGuard8(0xCC008000u, frame, length) == 0 &&
            ProbeStackGuard8(guard, 0xC0012000u, length) == 0 &&
            ProbeStackGuard8(0x00120000u, frame, length) == 0,
            "guard crossed MMIO or a mirrored mapping");
    RecompMod::g_executableWriteGuardPages[frame >> 12].store(1);
    RecompMod::g_executableWriteGuardCoarsePages[frame >> 20].store(1);
    Memory::RefreshWritableFastPathsForExecutableRanges();
    Require(ProbeStackGuard8(guard, frame, length) == 0, "frame crossed executable code");
    Require(ProbeStackGuard8(guard, nextPage, length) == expected, "adjacent data page blocked");
    RecompMod::g_executableWriteGuardPages[frame >> 12].store(0);
    RecompMod::g_executableWriteGuardCoarsePages[frame >> 20].store(0);
    Memory::RefreshWritableFastPathsForExecutableRanges();

    for (uint32_t address : {guard, frame}) {
        unsigned calls = 0;
        Hold(address, 1, CountRead, &calls);
        Require(ProbeStackGuard8(guard, frame, length) == expected &&
                    calls == (address == guard && !GuestFlat::RequiresCheckedAccess()), "probe missed the held guard");
        calls = 0;
        OpenAll();
    }
}

void TestByteLoopPrefix() {
    constexpr uint32_t base = 0x80010000;
    auto* bytes = Memory::GetPointer(base, 32);
    for (int step : {1, -1}) {
        for (int i = 0; i < 32; ++i) bytes[i] = static_cast<uint8_t>(i);
        uint32_t src = base + (step == 1 ? 3 : 16);
        uint32_t dst = base + (step == 1 ? -1 : 20);
        uint32_t count = 16;
        if (step == 1) MemoryInline::CopyByteLoopPrefix<1>(src, dst, count);
        else MemoryInline::CopyByteLoopPrefix<-1>(src, dst, count);
        if (GuestFlat::RequiresCheckedAccess()) {
            Require(count == 16, "checked access bypassed");
            continue;
        }
        Require(count == 1 && src == base + (step == 1 ? 18 : 1) &&
                dst == base + (step == 1 ? 14 : 5), "incorrect loop registers");
        for (int i = 0; i < 32; ++i) {
            const bool copied = step == 1 ? i < 15 : i >= 5 && i < 20;
            Require(bytes[i] == (copied ? i + step * 4 : i), "incorrect overlap copy");
        }
    }
    auto unchanged = [](uint32_t src, uint32_t dst, uint32_t count) {
        const auto initial = count;
        MemoryInline::CopyByteLoopPrefix<1>(src, dst, count);
        Require(count == initial, "unsafe copy was accelerated");
    };
    unchanged(base, base + 1, 16);
    unchanged(0x800FFFF8, base, 16);
    unchanged(base, 0x800FFFF8, 16);
    unchanged(base, base + 32, UINT32_MAX);
    unchanged(base, base + 32, 0);
    unchanged(base, 0xC0010000, 16);
    unsigned calls = 0;
    Hold(base, 32, CountRead, &calls);
    unchanged(base, 0x80100100, 16);
    unchanged(0x80100100, base, 16);
    OpenAll();
}

unsigned g_accesses = 0;
uint32_t g_accessAddress = 0;
bool g_accessWrites = false;

void TestHeldPages() {
    Memory::SetHeldAccessHandler([](uint32_t address, bool write) {
        Memory::OpenPages(address, 1);
        ++g_accesses;
        g_accessAddress = address;
        g_accessWrites = write;
    });
    using MemoryInline::AnyHeldPage;
    Memory::HoldPages(0x80000001u, SIZE_MAX);
    Memory::HoldPages(0x80000100u, 0);
    Memory::HoldPages(UINT32_MAX, 2);
    Require(!AnyHeldPage(0x80000000u, MemoryInline::kPageSize) && !AnyHeldPage(UINT32_MAX, 1),
            "an invalid range held pages");

    Memory::HoldPages(0x80001100u, 0x1000);
    Require(!AnyHeldPage(0x80000000u, 0x1000) && AnyHeldPage(0x80001000u, 1) && AnyHeldPage(0x80002fffu, 1) &&
                !AnyHeldPage(0x80003000u, 1) && AnyHeldPage(0x80000fffu, 2) && !AnyHeldPage(0xC0001100u, 1),
            "a hold does not cover exactly its pages");
    MemoryInline::OpenHeldPages(0x80000000u, 0x1000, false);
    MemoryInline::OpenHeldPages(0x80001000u, 0, false);
    Require(g_accesses == 0, "an access outside the held pages reached the handler");
    MemoryInline::OpenHeldPages(0x80000ffcu, 8, false);
    Require(g_accesses == 1 && g_accessAddress == 0x80001000u && !g_accessWrites && AnyHeldPage(0x80002000u, 1),
            "an access did not open just its own page");
    MemoryInline::OpenHeldPages(0x80001000u, 0x2000, true);
    Require(g_accesses == 2 && g_accessAddress == 0x80002000u && g_accessWrites, "an open page reached the handler");

    Memory::HoldPages(0x80001000u, 0x2000);
    MemoryInline::FlatWrite32(0x80001010u, 0x12345678u);
    Require(g_accesses == 3 && g_accessWrites && g_accessAddress == 0x80001010u, "a store missed its held page");
    Require(MemoryInline::FlatRead32(0x80001010u) == 0x12345678u && g_accesses == 3, "a store was lost");
    [[maybe_unused]] volatile uint8_t loaded = MemoryInline::FlatRead8(0x80002345u);
    // the compiler does not know that a load can end up in the handler
    std::atomic_signal_fence(std::memory_order_seq_cst);
    Require(g_accesses == 4 && !g_accessWrites && g_accessAddress == 0x80002345u, "a load missed its held page");

    Memory::HoldPages(0x80001000u, 0x2000);
    Memory::Reset();
    Memory::Init(TestConfig());
    loaded = MemoryInline::FlatRead8(0x80001000u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    Require(g_accesses == 4, "a reset left pages held");
}

void TestGameMappings() {
    if (GuestFlat::RequiresCheckedAccess()) return;
    // touched before the game maps it
    const uint32_t moving = std::exchange(g_movingPage, 0u);
    Require(MemoryInline::FlatRead32(0x50010010u) == 0u, "an unmapped page is not empty");
    g_movingPage = moving;
    GuestFlat::DropGamePages(0x50010000u);

    const auto before = GuestFlat::Counters().unmappedRegions;
    MemoryInline::FlatWrite32(0x80042344u, 0xCAFEF00Du);
    Require(MemoryInline::FlatRead32(0x50003344u) == 0xCAFEF00Du, "a mapped page does not show the memory");
    MemoryInline::FlatWrite32(0x50003348u, 0x12345678u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    Require(MemoryInline::FlatRead32(0x80042348u) == 0x12345678u, "a mapped page does not write the memory");

    // native code sees both pages in one piece, mapped before or not
    MemoryInline::FlatWrite32(0x80045FFCu, 0x11111111u);
    MemoryInline::FlatWrite32(0x80044000u, 0x22222222u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    const uint8_t* across = Memory::GetPointer(0x50004FFCu, 8);
    Require(across[0] == 0x11 && across[4] == 0x22, "native code does not see the mapped pages");
    MemoryInline::FlatWrite32(0x80042360u, 0xFFFFFFFFu);
    MemoryInline::FlatZero32(0x50003360u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    Require(MemoryInline::FlatRead32(0x80042360u) == 0u, "dcbz missed a mapped page");
    Require(!Memory::Contains(0x5000FFFCu, 0x1008u), "a range with a page missing passed");

    MemoryInline::FlatWrite32(0x80060010u, 0xAAAAAAAAu);
    MemoryInline::FlatWrite32(0x80061010u, 0xBBBBBBBBu);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    Require(MemoryInline::FlatRead32(0x50010010u) == 0xAAAAAAAAu, "the moving page is not mapped");
    Require(MemoryInline::FlatRead32(0x50050010u) == 0xAAAAAAAAu, "the second moving page is not mapped");
    GuestFlat::DropGamePages(0x50010000u);
    Require(Memory::Contains(0x50010010u), "a page that did not change was dropped");
    RecompMod::g_executableWriteGuardPages[0x60].store(1);
    GuestFlat::RegisterExecutableRange(0x60000u, 0x61000u);
    const auto guarded = GuestFlat::ExecutableAliases(0x50010FFCu, 8);
    Require(guarded.size() == 1 && guarded.front().physical == 0x60FFCu && guarded.front().length == 4,
            "existing game mapping missed the guard or crossed its page");
    g_movingPage = 0x61000u;
    GuestFlat::DropGamePages(0x50010000u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    Require(MemoryInline::FlatRead32(0x50010010u) == 0xBBBBBBBBu, "a moved page still shows the old memory");
    Require(MemoryInline::FlatRead32(0x50050010u) == 0xBBBBBBBBu, "a flush only dropped the page it named");
    Require(GuestFlat::ExecutableAliases(0x50010000u, 0x41000u).empty(), "a moved mapping kept a stale guard");
    // a flush names no page, only the set they are in
    g_movingPage = 0x60000u;
    GuestFlat::DropGamePages(0x00010000u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    Require(MemoryInline::FlatRead32(0x50010010u) == 0xAAAAAAAAu, "a flush kept the old memory");
    Require(GuestFlat::ExecutableAliases(0x50010010u, 4).size() == 1, "a new mapping missed an active guard");
    RecompMod::g_executableWriteGuardPages[0x60].store(0);
    GuestFlat::UnregisterExecutableRange(0x60000u, 0x61000u);
    Require(GuestFlat::ExecutableAliases(0x50010010u, 4).empty(), "unloading left a mapped alias guarded");
    MemoryInline::FlatWrite32(0x50010010u, 0xAAAAAAAAu);
    Require(GuestFlat::Counters().unmappedRegions == before, "a mapped page counted as unmapped");

    g_movingPage = 0;
    GuestFlat::DropGamePages(0x50010000u);
    Require(!Memory::Contains(0x50010010u), "a removed page is still mapped");
    Require(MemoryInline::FlatRead32(0x50010010u) == 0u, "a removed page still shows the memory");
    Require(MemoryInline::FlatRead32(0x50003344u) == 0xCAFEF00Du, "removing a page took another with it");
    g_movingPage = 0x61000u;
    GuestFlat::DropAllGamePages();
    std::atomic_signal_fence(std::memory_order_seq_cst);
    Require(MemoryInline::FlatRead32(0x50010010u) == 0xBBBBBBBBu, "a page mapped again stayed empty");
}

void TestHeldEndpoint() {
#if !defined(__APPLE__)
    // The macOS mapping backend has no handler for held pages.
    if (GuestFlat::RequiresCheckedAccess()) return;
    unsigned calls = 0;
    Hold(UINT32_MAX, 1, CountRead, &calls);
    Require(GuestFlat::HandleAccessViolation(MKW_FLAT_GUEST_BASE + UINT32_MAX, false),
            "last-byte held fault was not handled");
    Require(calls == 1, "last-byte held fault did not reach its handler");
    Require(!MemoryInline::AnyHeldPage(UINT32_MAX, 1), "last-byte fault left its page held");
    OpenAll();
#endif
}

void TestAccessAcrossEnd() {
    if (!GuestFlat::kFlatWrapsAccess || GuestFlat::RequiresCheckedAccess()) return;
    constexpr uint32_t start = 0xFFFFFFF9u;
    constexpr uint64_t bits = 0x400921FB54442D18ull;
    MemoryInline::FlatWrite64(start, bits);
    Require(MemoryInline::FlatRead8(0) == 0x18, "straddling store did not wrap to the first byte");
    MemoryInline::FlatWrite8(0, 0x19);
    Require(MemoryInline::FlatReadFloat64(start) == PpcBitCastToDoubleInline(bits + 1),
            "straddling load did not share the first byte");

    auto* const upper = MKW_FLAT_GUEST_BASE + GuestFlat::kGuestSpaceSize;
    unsigned calls = 0;
    Hold(0, 1, CountRead, &calls);
    Require(GuestFlat::HandleAccessViolation(upper, false) && calls == 1,
            "straddling load did not open guest page zero");
    Require(!GuestFlat::HandleAccessViolation(upper + GuestFlat::kFlatWrapGuardSize, false),
            "claimed a fault beyond the upper alias");
    if (!GuestFlat::kFlatFoldsDisplacement)
        Require(!GuestFlat::HandleAccessViolation(MKW_FLAT_GUEST_BASE - 1, false),
                "claimed a fault below a non-folding mapping");
    OpenAll();
}

struct SingleCase { uint32_t single; uint64_t widened; };
constexpr SingleCase kSingles[]{
    {0x00000000u, 0x0000000000000000ull}, {0x80000000u, 0x8000000000000000ull},
    {0x00000001u, 0x36A0000000000000ull}, {0x80000001u, 0xB6A0000000000000ull},
    {0x0040000Bu, 0x38000002C0000000ull}, {0x8040000Bu, 0xB8000002C0000000ull},
    {0x007FFFFFu, 0x380FFFFFC0000000ull}, {0x807FFFFFu, 0xB80FFFFFC0000000ull},
    {0x00800000u, 0x3810000000000000ull}, {0x80800000u, 0xB810000000000000ull},
    {0x00800001u, 0x3810000020000000ull}, {0x3F800000u, 0x3FF0000000000000ull},
    {0xBF800000u, 0xBFF0000000000000ull}, {0x7F7FFFFFu, 0x47EFFFFFE0000000ull},
    {0x7F800000u, 0x7FF0000000000000ull}, {0xFF800000u, 0xFFF0000000000000ull},
    {0x7F800001u, 0x7FF0000020000000ull}, {0xFF800001u, 0xFFF0000020000000ull},
    {0x7FC12345u, 0x7FF82468A0000000ull}, {0xFFC12345u, 0xFFF82468A0000000ull},
};

MKW_PPC_NO_INLINE double FlatSingle(uint32_t address) {
    return MemoryInline::FlatReadFloat32(address);
}

MKW_PPC_NO_INLINE double ResolvedSingle(uint8_t* host, uint32_t offset, uint32_t address) {
    return MemoryInline::ReadResolvedFloat32(host, offset, address);
}

struct PendingSingle {
    uint32_t address;
    uint32_t bits;
    unsigned calls = 0;
};

bool MaterializeSingle(void* user) {
    auto& pending = *static_cast<PendingSingle*>(user);
    Memory::Write32(pending.address, pending.bits);
    ++pending.calls;
    return true;
}

void TestHeldCrossPage() {
    constexpr uint32_t end = Memory::kMem1CachedBase + MemoryInline::kPageSize;
    Memory::Write64(end - 4, 0x1122334400000000ull);
    PendingSingle pending{end, 0x55667788u};
    Hold(end, 4, MaterializeSingle, &pending);
    Require(MemoryInline::FlatRead32(end - 4) == 0x11223344u && pending.calls == 0,
            "a load before a held page opened it");
    Memory::RefreshWritableFastPathsForExecutableRanges();
    Require(PpcBitCastToU64Inline(MemoryInline::FlatReadFloat64(end - 4)) == 0x1122334455667788ull && pending.calls == 1,
            "a load that reaches into a held page missed it");
}

void CheckSingle(uint32_t address, const SingleCase& value) {
    Memory::Write32(address, value.single);
    CpuContext cpu{};
    cpu.fpr[2].d = FlatSingle(address);
    Require(PpcBitCastToU64Inline(cpu.fpr[2].d) == value.widened, "flat single load changed the stored bits");
    cpu.fpr[2].d = MemoryInline::FlatReadFloat32D<4>(address - 4);
    Require(PpcBitCastToU64Inline(cpu.fpr[2].d) == value.widened, "positive-offset single load changed the stored bits");
    cpu.fpr[2].d = MemoryInline::FlatReadFloat32D<-4>(address + 4);
    Require(PpcBitCastToU64Inline(cpu.fpr[2].d) == value.widened, "negative-offset single load changed the stored bits");
    auto* host = Memory::GetPointer(address - 4, 8);
    cpu.fpr[3].d = ResolvedSingle(host, 4, address);
    Require(PpcBitCastToU64Inline(cpu.fpr[3].d) == value.widened, "resolved single load changed the stored bits");
    cpu.fpr[4].d = ResolvedSingle(nullptr, 0, address);
    Require(PpcBitCastToU64Inline(cpu.fpr[4].d) == value.widened, "fallback single load changed the stored bits");
    Require(PpcBitCastToU64Inline(MemoryInline::ReadResolvedFallbackFloat32(address)) == value.widened,
            "checked single load changed the stored bits");
}

// The all-integer widening PpcConvertToDoubleBitsInline used before normals took the host
// conversion; kept here as the oracle.
uint64_t ReferenceWidenSingle(uint32_t value) {
    const uint64_t x = value;
    uint64_t exp = (x >> 23) & 0xFFu;
    uint64_t frac = x & 0x007FFFFFu;
    if (exp > 0 && exp < 255) {
        const uint64_t y = !(exp >> 7);
        const uint64_t z = (y << 61) | (y << 60) | (y << 59);
        return ((x & 0xC0000000ULL) << 32) | z | ((x & 0x3FFFFFFFULL) << 29);
    }
    if (exp == 0 && frac != 0) {
        exp = 1023 - 126;
        do {
            frac <<= 1;
            --exp;
        } while ((frac & 0x00800000u) == 0);
        return ((x & 0x80000000ULL) << 32) | (exp << 52) | ((frac & 0x007FFFFFULL) << 29);
    }
    const uint64_t y = exp >> 7;
    const uint64_t z = (y << 61) | (y << 60) | (y << 59);
    return ((x & 0xC0000000ULL) << 32) | z | ((x & 0x3FFFFFFFULL) << 29);
}

MKW_PPC_NO_INLINE uint64_t WidenSingle(uint32_t value) { return PpcConvertToDoubleBitsInline(value); }

void CheckWidening(uint32_t value) {
    Require(WidenSingle(value) == ReferenceWidenSingle(value), "single widening differs from the reference");
    Require(WidenSingle(value | 0x80000000u) == ReferenceWidenSingle(value | 0x80000000u),
            "negative single widening differs from the reference");
}

void TestSingleWideningUnderControl() {
    // Zeros, the smallest/largest denormal and normal, Inf, QNaN and SNaN payloads.
    for (uint32_t value : {0x00000000u, 0x00000001u, 0x00000002u, 0x00012345u, 0x00400000u, 0x007FFFFFu,
                           0x00800000u, 0x00800001u, 0x3F800000u, 0x3FFFFFFFu, 0x40000000u, 0x7F7FFFFFu,
                           0x7F800000u, 0x7F800001u, 0x7FA00000u, 0x7FBFFFFFu, 0x7FC00000u, 0x7FC12345u,
                           0x7FFFFFFFu}) {
        CheckWidening(value);
    }
    // Every exponent with low, high and mixed mantissas, then a stride across all patterns.
    for (uint32_t exp = 0; exp < 256; ++exp) {
        for (uint32_t frac : {0x000000u, 0x000001u, 0x2AAAAAu, 0x400000u, 0x555555u, 0x7FFFFEu, 0x7FFFFFu}) {
            CheckWidening((exp << 23) | frac);
        }
    }
    for (uint64_t value = 0; value <= 0x7FFFFFFFull; value += 4093) {
        CheckWidening(static_cast<uint32_t>(value));
    }
}

bool MaterializeFilledLine(void* user) {
    std::memset(Memory::GetPointer(*static_cast<uint32_t*>(user), 32), 0xCC, 32);
    return true;
}

void TestFlatZero32() {
    // 32-byte cache-line zeroing (dcbz): zeroes the aligned 32-byte block, masks
    // unaligned inputs down to the enclosing 32-byte boundary, leaves neighbors
    // untouched, and maintains cached/uncached alias coherence.
    for (uint32_t base : {0x80000400u, 0x90000400u}) {
        for (uint32_t offset = 0; offset < 96u; offset += 4u) {
            Memory::Write32(base + offset, 0xA5A55A5Au);
        }
        // Pass an unaligned offset inside [base + 32, base + 64).
        MemoryInline::FlatZero32(base + 32u + 19u);
        for (uint32_t offset = 0; offset < 32u; offset += 4u) {
            Require(Memory::Read32(base + offset) == 0xA5A55A5Au,
                    "FlatZero32 clobbered bytes before the 32-byte line");
        }
        for (uint32_t offset = 32u; offset < 64u; offset += 4u) {
            Require(Memory::Read32(base + offset) == 0u,
                    "FlatZero32 did not zero the entire 32-byte line");
        }
        for (uint32_t offset = 64u; offset < 96u; offset += 4u) {
            Require(Memory::Read32(base + offset) == 0xA5A55A5Au,
                    "FlatZero32 clobbered bytes after the 32-byte line");
        }
        const uint32_t uncached = base | 0xC0000000u;
        Require(Memory::Read32(uncached + 32u) == 0u && Memory::Read32(uncached + 60u) == 0u,
                "FlatZero32 lost cached/uncached alias coherence");
    }

    // A held line must open before the zeroing,
    // not afterwards on top of it.
    uint32_t heldLine = 0x80000600u;
    Hold(heldLine, 32, MaterializeFilledLine, &heldLine);
    MemoryInline::FlatZero32(heldLine + 8u);
    for (uint32_t offset = 0; offset < 32u; offset += 4u) {
        Require(Memory::Read32(heldLine + offset) == 0u,
                "FlatZero32 let a held page overwrite the zeroed line");
    }
    OpenAll();

    // Unmapped addresses must raise Memory::AccessViolation like memset_zero_32
    // instead of committing backing through the flat reservation fault handler.
    bool threw = false;
    try {
        MemoryInline::FlatZero32(0x70000020u);
    } catch (const Memory::AccessViolation&) {
        threw = true;
    }
    Require(threw, "FlatZero32 did not reject an unmapped address");
}

void TestSingleLoads() {
    struct RestoreControl {
        uint32_t saved = MkwGetHostFpControl();
        ~RestoreControl() { MkwRestoreHostMxcsr(saved); }
    } restore;
    for (uint32_t control : {restore.saved & ~kMkwFpControlFlushToZeroBits,
                             restore.saved | kMkwFpControlFlushToZeroBits}) {
        MkwRestoreHostMxcsr(control);
        TestSingleWideningUnderControl();
        for (const auto& value : kSingles) {
            for (uint32_t bank : kBanks) {
                CheckSingle(bank + 0x100u, value);
                CheckSingle(bank + MemoryInline::kPageSize - 2, value);
                CheckSingle(bank + static_cast<uint32_t>(kBankSize) - 4, value);
            }
            CheckSingle(kSmallBase + 4, value);
            CheckSingle(UINT32_MAX - 3, value);
            if (!GuestFlat::RequiresCheckedAccess()) continue;
            PendingSingle pending{0x80000200u, value.single};
            Memory::Write32(pending.address, 0);
            Hold(pending.address, 4, MaterializeSingle, &pending);
            Require(PpcBitCastToU64Inline(ResolvedSingle(nullptr, 0, pending.address)) == value.widened &&
                        pending.calls == 1,
                    "single fallback did not open the held page");
        }
    }
}
// The pre-split decisions, kept verbatim so the new inline tiers can be compared against them.
bool OldSpanNeedsPolicy(uint32_t address, uint32_t length) {
    return address > UINT32_MAX - (length - 1) || MemoryInline::FlatWriteNeedsPolicy(address) ||
           MemoryInline::FlatWriteNeedsPolicy(address + (length - 1));
}

uint8_t* OldResolveRangeHost(uint32_t start, uint32_t length, bool needsWrite) {
    if (length == 0 || length > MemoryInline::kPageSize || start > UINT32_MAX - (length - 1)) return nullptr;
    // Hosts with pages larger than 4 KiB keep every resolved access on the checked path.
    if (GuestFlat::RequiresCheckedAccess()) return nullptr;
    if (needsWrite && (MemoryInline::FlatWriteNeedsPolicy(start) ||
                       MemoryInline::FlatWriteNeedsPolicy(start + (length - 1))))
        return nullptr;
    return MKW_FLAT_GUEST_BASE + start;
}

void CheckSpanAndRange(uint32_t address, uint32_t length, uint64_t& mismatches) {
    mismatches += MemoryInline::FlatWriteSpanNeedsPolicy(address, length) != OldSpanNeedsPolicy(address, length);
    for (bool needsWrite : {false, true}) {
        mismatches += MemoryInline::ResolveRangeHost(address, 0, length, true, needsWrite) !=
                      OldResolveRangeHost(address, length, needsWrite);
    }
}

void TestSpanPolicy() {
    // Both forms only change value next to these edges, so sweep around each one for every
    // width the translator and psq helpers use, then stride the whole space.
    uint64_t mismatches = 0;
    const uint32_t lengths[] = {1u, 2u, 3u, 4u, 7u, 8u, 16u, 24u, 4096u, MemoryInline::kPageSize - 1,
                                MemoryInline::kPageSize};
    for (uint32_t length : lengths) {
        for (uint32_t edge : {0u, 0xCC000000u, 0xCE000000u}) {
            for (uint32_t offset = 0; offset < 0x4000u; ++offset) {
                CheckSpanAndRange(edge - 0x2000u + offset, length, mismatches);
                CheckSpanAndRange(edge - length - 0x10u + (offset & 0x3Fu), length, mismatches);
            }
        }
        for (uint64_t address = 0; address <= UINT32_MAX; address += 65521u)
            CheckSpanAndRange(static_cast<uint32_t>(address), length, mismatches);
    }
    Require(mismatches == 0, "span policy check differs from the wrap and both-endpoint checks");
    Require(MemoryInline::ResolveRangeHost(0x80000000u, 0, 0u, true, true) == nullptr &&
                MemoryInline::ResolveRangeHost(0x80000000u, 0, MemoryInline::kPageSize + 1, true, false) == nullptr,
            "range lengths outside 1..kPageSize must stay unresolved");
}

// Old Memory::Write* bodies: every tier inline, then the policy path.
template <typename T>
void OldWriteGuest(uint32_t address, T value) {
    if (!MemoryInline::TryWriteGuestScalar(address, value)) MemoryInline::WriteScalarSlow(address, value);
}

void OldWriteGuestFloat32(uint32_t address, double value) {
    if (!MemoryInline::TryWriteGuestScalar(address, MemoryInline::ConvertPpcDoubleToSingleBits(value)))
        MemoryInline::WriteFloat32Slow(address, value);
}

void OldWriteGuestFloat64(uint32_t address, double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    if (!MemoryInline::TryWriteGuestScalar(address, bits)) MemoryInline::WriteFloat64Slow(address, value);
}

// Old WriteStack* bodies: both TryGetPointerFast tiers inline, then Memory::Write*.
template <typename T>
void OldWriteStack(uint32_t address, T value) {
    if (!MemoryInline::WriteStackScalarFast(address, value)) MemoryInline::WriteGuestScalar(address, value);
}

void OldPsqStorePairFloatStack(uint32_t address, double value) {
    uint8_t* host = nullptr;
    if (MemoryInline::TryGetPointerFast(address, sizeof(uint64_t), host)) {
        PpcStorePairPsqFloatToHostInline(host, value);
        return;
    }
    Memory::Write64(address, PpcStorePairPsqFloatBitsPackedInline(PpcBitCastToU64Inline(value)));
}

struct WriteOutcome {
    bool threw = false;
    std::array<int, 24> bytes{};  // -1 marks an unmapped byte
    bool operator==(const WriteOutcome& other) const { return threw == other.threw && bytes == other.bytes; }
};

template <typename Write>
WriteOutcome RunWrite(uint32_t address, Write write) {
    WriteOutcome outcome;
    const uint32_t first = address - 8u;
    for (uint32_t i = 0; i < outcome.bytes.size(); ++i) {
        if (Memory::Contains(first + i, 1)) *Memory::GetPointer(first + i, 1) = 0x5A;
    }
    try {
        write();
    } catch (const Memory::AccessViolation&) {
        outcome.threw = true;
    }
    for (uint32_t i = 0; i < outcome.bytes.size(); ++i)
        outcome.bytes[i] = Memory::Contains(first + i, 1) ? *Memory::GetPointer(first + i, 1) : -1;
    return outcome;
}

template <typename NewWrite, typename OldWrite>
void CompareWrite(uint32_t address, NewWrite newWrite, OldWrite oldWrite, const char* what) {
    const WriteOutcome expected = RunWrite(address, oldWrite);
    const WriteOutcome actual = RunWrite(address, newWrite);
    if (!(actual == expected)) {
        // std::cerr may be silenced here, so the case travels in the exception.
        char where[16];
        std::snprintf(where, sizeof(where), "0x%08X", address);
        throw std::runtime_error(std::string(what) + " split store differs from the original tiers at " + where);
    }
}

std::vector<uint32_t> StoreBoundaryAddresses(uint32_t executable) {
    std::vector<uint32_t> addresses;
    const auto around = [&](uint32_t edge) {
        for (uint32_t delta = 0; delta <= 9u; ++delta) {
            addresses.push_back(edge - delta);
            addresses.push_back(edge + delta);
        }
    };
    for (uint32_t base : kBanks) {
        around(base + 0x100u);
        around(base + MemoryInline::kPageSize);
        around(base + 2 * MemoryInline::kPageSize);
        around(base + static_cast<uint32_t>(kBankSize));
    }
    around(kSmallBase);
    around(kSmallBase + 0x1000u);
    around(executable);
    around(executable + 0x1000u);
    around(0u);  // top of the space: the "top" region ends exactly at 4 GiB
    around(0xCC000000u);
    around(0xCE000000u);
    return addresses;
}

void TestSplitStores() {
    // A mixed 1 MiB page (one executable 4 KiB page) zeroes the coarse bias and forces the
    // sparse tier, exactly the THP-buffer shape the outlined path must keep native.
    const uint32_t executable = 0x80004000u;
    RecompMod::g_executableWriteGuardPages[executable >> 12].store(1);
    RecompMod::g_executableWriteGuardCoarsePages[executable >> 20].store(1);
    Memory::RefreshWritableFastPathsForExecutableRanges();
    Require(MemoryInline::g_sparseWritablePageTables[executable >> 20] != nullptr,
            "split store test did not reach the sparse writable tier");

    std::cerr.setstate(std::ios::failbit);  // unmapped slow paths dump a host stack each time
    struct RestoreCerr { ~RestoreCerr() { std::cerr.clear(); } } restoreCerr;
    for (uint32_t address : StoreBoundaryAddresses(executable)) {
        if (MemoryInline::IsGpuFifoAddress(address) || MemoryInline::IsGpuFifoAddress(address + 7u)) continue;
        const uint8_t v8 = 0xA1;
        const uint16_t v16 = 0xB2C3;
        const uint32_t v32 = 0xD4E5F607u;
        const uint64_t v64 = 0x1122334455667788ull;
        const double f = -1.5e-3;
        CompareWrite(address, [&] { Memory::Write8(address, v8); }, [&] { OldWriteGuest(address, v8); }, "Write8");
        CompareWrite(address, [&] { Memory::Write16(address, v16); }, [&] { OldWriteGuest(address, v16); }, "Write16");
        CompareWrite(address, [&] { Memory::Write32(address, v32); }, [&] { OldWriteGuest(address, v32); }, "Write32");
        CompareWrite(address, [&] { Memory::Write64(address, v64); }, [&] { OldWriteGuest(address, v64); }, "Write64");
        CompareWrite(address, [&] { Memory::WriteFloat32(address, f); }, [&] { OldWriteGuestFloat32(address, f); },
                     "WriteFloat32");
        CompareWrite(address, [&] { Memory::WriteFloat64(address, f); }, [&] { OldWriteGuestFloat64(address, f); },
                     "WriteFloat64");
        CompareWrite(address, [&] { MemoryInline::WriteStack8(address, v8); }, [&] { OldWriteStack(address, v8); },
                     "WriteStack8");
        CompareWrite(address, [&] { MemoryInline::WriteStack16(address, v16); }, [&] { OldWriteStack(address, v16); },
                     "WriteStack16");
        CompareWrite(address, [&] { MemoryInline::WriteStack32(address, v32); }, [&] { OldWriteStack(address, v32); },
                     "WriteStack32");
        CompareWrite(address, [&] { MemoryInline::WriteStack64(address, v64); }, [&] { OldWriteStack(address, v64); },
                     "WriteStack64");
        CompareWrite(address, [&] { MemoryInline::WriteStackFloat32(address, f); },
                     [&] { OldWriteStack(address, MemoryInline::ConvertPpcDoubleToSingleBits(f)); },
                     "WriteStackFloat32");
        CompareWrite(address, [&] { MemoryInline::WriteStackFloat64(address, f); },
                     [&] { OldWriteStack(address, PpcBitCastToU64Inline(f)); }, "WriteStackFloat64");
        const double paired = PpcMakePairedResultInline(1.25f, -3.5f).d;
        // flat pairs commit unmapped blocks like every other flat store, so only RAM and policy addresses compare.
        if (Memory::Contains(address, 8) || MemoryInline::FlatWriteSpanNeedsPolicy(address, 8))
            CompareWrite(address, [&] { PpcStorePairPsqFloatStackInline(address, paired); },
                         [&] {
                             if (GuestFlat::RequiresCheckedAccess()) OldWriteGuest(address, PpcBitCastToU64Inline(paired));
                             else OldPsqStorePairFloatStack(address, paired);
                         }, "psq stack pair store");
    }

    RecompMod::g_executableWriteGuardPages[executable >> 12].store(0);
    RecompMod::g_executableWriteGuardCoarsePages[executable >> 20].store(0);
    Memory::RefreshWritableFastPathsForExecutableRanges();
}

void TestRedirectedPipe() {
    constexpr uint32_t pipe = 0xCC008000u;
    constexpr uint32_t end = MemoryInline::kPiRegs + 0x10u;
    constexpr uint32_t write = MemoryInline::kPiRegs + 0x14u;
    fifoWords.clear();
    fifoBytes.clear();
    Memory::Write32(end, 0x04000000u);
    Memory::Write32(write, 0x00000400u);
    MemoryInline::Write8Slow(pipe, 0x12u);
    MemoryInline::Write8Slow(pipe, 0x34u);
    MemoryInline::Write16Slow(pipe, 0x5678u);
    MemoryInline::Write32Slow(pipe, 0x9ABCDEF0u);
    MemoryInline::Write64Slow(pipe, 0x0011223344556677u);
    MemoryInline::WriteFloat32Slow(pipe, 1.0);
    Require(fifoWords.empty() && fifoBytes.empty(), "a redirected pipe reached the gpu");
    Require(Memory::Read32(0x80000400u) == 0x12345678u, "redirected small stores");
    Require(Memory::Read32(0x80000404u) == 0x9ABCDEF0u, "redirected word");
    Require(Memory::Read64(0x80000408u) == 0x0011223344556677u, "redirected pair");
    Require(Memory::Read32(0x80000410u) == 0x3F800000u, "redirected float");
    Require(Memory::Read32(write) == 0x414u, "redirected pipe position");

    constexpr uint32_t target = 0x90000400u;
    const auto before = GxGuestWrite::GenerationForRange(target, 32);
    unsigned calls = 0;
    Hold(target, 32, CountRead, &calls);
    Memory::Write32(write, 0x30000400u);
    MemoryInline::FlatWrite32(pipe, 0x11223344u);
    Require(calls == 1 && Memory::Read32(target) == 0x11223344u, "redirected write missed held MEM2");
    Require(Memory::Read32(write) == 0x10000404u, "redirected pipe retained non-address bits");
    Require(!GxGuestWrite::CanSkipDigest(before, GxGuestWrite::GenerationForRange(target, 32)),
            "redirected write left a stale display list");

    Memory::Write32(end, 0u);
    MemoryInline::Write32Slow(pipe, 7u);
    Require(fifoWords.size() == 1 && fifoWords[0] == 7u, "a restored pipe missed the gpu");
    fifoWords.clear();
}

void TestNativeSingleStores() {
    constexpr uint32_t base = 0x80000400u;
    constexpr uint32_t fifo = 0xCC008000u;
    const uint32_t saved = MkwGetHostFpControl();
    for (uint32_t ni : {0u, 4u}) {
        MkwApplyHostNiMode(ni);
        for (uint32_t bits : {0u, 0x80000000u, 1u, 0x807fffffu, 0x3f800000u, 0x7f800000u,
                              0x7f800123u, 0xffc12345u}) {
            const float value = PpcBitCastToFloatInline(bits);
            MemoryInline::FlatWriteFloat32Native(base, value);
            MemoryInline::FlatWriteFloat32NativeD<4>(base, value);
            MemoryInline::FlatWriteRamFloat32Native(base + 8, value);
            MemoryInline::FlatWriteRamFloat32NativeD<12>(base, value);
            (void)MemoryInline::FlatRead32(base + 16);
            MemoryInline::FlatWriteAfterReadFloat32Native(base + 16, value);
            (void)MemoryInline::FlatRead32D<20>(base);
            MemoryInline::FlatWriteAfterReadFloat32NativeD<20>(base, value);
            MemoryInline::WriteResolvedFloat32Native(Memory::GetPointer(base), 24, base + 24, value);
            MemoryInline::WriteResolvedFloat32Native(nullptr, 28, base + 28, value);
            for (uint32_t offset = 0; offset < 32; offset += 4)
                Require(Memory::Read32(base + offset) == bits, "native stfs changed a guest word");

            for (double wide : {1.0 + 0x1.8p-24, -0x1p-140, PpcBitCastToDoubleInline(0x7ff0000100000000ull)}) {
                const uint64_t packed = (uint64_t{PpcBitCastToU32Inline(value)} << 32) |
                    MemoryInline::ConvertPpcDoubleToSingleBits(wide);
                Require(MemoryInline::WriteResolvedPair32(Memory::GetPointer(base), 0, packed),
                        "resolved stfs pair failed");
                MemoryInline::WriteResolvedFloat32(nullptr, 8, base + 8, PpcWidenSingleBitsInline(bits));
                MemoryInline::WriteResolvedFloat32(nullptr, 12, base + 12, wide);
                Require(Memory::Read64(base) == Memory::Read64(base + 8), "resolved stfs pair changed guest words");
            }

            std::vector<uint32_t> words;
            fifoFloats = &words;
            MemoryInline::FlatWriteFloat32Native(fifo, value);
            MemoryInline::FlatWriteFloat32NativeD<4>(fifo - 4, value);
            MemoryInline::WriteResolvedFloat32Native(nullptr, 0, fifo, value);
            GX_HLE_FIFO_WriteFloat(static_cast<float>(value));
            fifoFloats = nullptr;
            Require(words.size() == 4, "native stfs changed the FIFO write count");
            Require(words[0] == bits, "flat native stfs changed a FIFO word");
            Require(words[1] == bits, "D-form native stfs changed a FIFO word");
            Require(words[2] == bits, "resolved native stfs changed a FIFO word");
            Require(words[3] == bits, "direct native stfs changed a FIFO word");
            Require(PpcBitCastToU32Inline(static_cast<float>(value)) == bits, "burst native stfs changed a FIFO word");
        }
    }
    MkwRestoreHostMxcsr(saved);
}

void TestFlatWriteAfterRead() {
    // Where FlatWriteNeedsPolicy is false the store-after-read family writes what FlatWrite* writes.
    for (uint32_t address : {0x80000300u, 0x90000301u, kSmallBase + 0x10u}) {
        (void)MemoryInline::FlatRead32(address);
        MemoryInline::FlatWriteAfterRead32(address, 0x01020304u);
        Require(Memory::Read32(address) == 0x01020304u, "FlatWriteAfterRead32 stored the wrong bytes");
        MemoryInline::FlatWriteAfterRead16(address, 0xA0B0u);
        MemoryInline::FlatWriteAfterRead8(address + 2u, 0xC0u);
        Require(Memory::Read32(address) == 0xA0B0C004u, "FlatWriteAfterRead8/16 stored the wrong bytes");
        MemoryInline::FlatWriteAfterReadFloat64(address, 2.0);
        Require(Memory::Read64(address) == PpcBitCastToU64Inline(2.0), "FlatWriteAfterReadFloat64 stored the wrong bytes");
        MemoryInline::FlatWriteAfterReadFloat32(address, 0.5);
        MemoryInline::FlatWriteAfterReadFloat32KnownSingle(address + 4u, 0.25);
        Require(Memory::Read32(address) == 0x3F000000u && Memory::Read32(address + 4u) == 0x3E800000u,
                "FlatWriteAfterReadFloat32 stored the wrong bytes");
    }
}

// Each D-form helper must equal its plain helper applied to the 32-bit-wrapped guest address
// base + D, including when base + D wraps past 4 GiB or below 0, where a displacement-folding host
// accesses a wrap alias instead of the guest block itself.
template <int32_t D>
void CheckDisplacementRoundTrip(uint32_t base, uint32_t seed) {
    const uint32_t address = base + static_cast<uint32_t>(D);
    Memory::Write32(address, seed);
    Require(MemoryInline::FlatRead32D<D>(base) == seed, "FlatRead32D read the wrong address");
    Require(MemoryInline::FlatRead16D<D>(base) == (seed >> 16), "FlatRead16D read the wrong address");
    Require(MemoryInline::FlatRead8D<D>(base) == (seed >> 24), "FlatRead8D read the wrong address");

    MemoryInline::FlatWrite32D<D>(base, seed ^ 0x11111111u);
    Require(Memory::Read32(address) == (seed ^ 0x11111111u), "FlatWrite32D wrote the wrong address");
    MemoryInline::FlatWrite16D<D>(base, 0xBEEFu);
    MemoryInline::FlatWrite8D<D + 2>(base, 0x5Au);
    Require(Memory::Read32(address) == (0xBEEF0000u | 0x5A00u | ((seed ^ 0x11111111u) & 0xFFu)),
            "FlatWrite16D/FlatWrite8D wrote the wrong bytes");
    MemoryInline::FlatWriteRam32D<D>(base, seed + 1u);
    Require(Memory::Read32(address) == seed + 1u, "FlatWriteRam32D wrote the wrong address");
    MemoryInline::FlatWriteRam16D<D>(base, 0x1234u);
    MemoryInline::FlatWriteRam8D<D + 3>(base, 0x77u);
    Require((Memory::Read32(address) >> 8) == ((0x1234u << 8) | (((seed + 1u) >> 8) & 0xFFu)) &&
                (Memory::Read32(address) & 0xFFu) == 0x77u,
            "FlatWriteRam16D/FlatWriteRam8D wrote the wrong bytes");
    (void)MemoryInline::FlatRead32D<D>(base);
    MemoryInline::FlatWriteAfterRead32D<D>(base, seed + 2u);
    MemoryInline::FlatWriteAfterRead16D<D>(base, 0x4321u);
    MemoryInline::FlatWriteAfterRead8D<D + 2>(base, 0x99u);
    Require(Memory::Read32(address) == ((0x4321u << 16) | 0x9900u | ((seed + 2u) & 0xFFu)),
            "FlatWriteAfterRead*D wrote the wrong bytes");

    MemoryInline::FlatWriteFloat64D<D>(base, -3.25);
    Require(Memory::Read64(address) == PpcBitCastToU64Inline(-3.25), "FlatWriteFloat64D wrote the wrong bytes");
    Require(MemoryInline::FlatReadFloat64D<D>(base) == -3.25, "FlatReadFloat64D read the wrong address");
    MemoryInline::FlatWriteRamFloat64D<D>(base, 6.5);
    Require(Memory::Read64(address) == PpcBitCastToU64Inline(6.5), "FlatWriteRamFloat64D wrote the wrong bytes");
    MemoryInline::FlatWriteAfterReadFloat64D<D>(base, 0.125);
    Require(Memory::Read64(address) == PpcBitCastToU64Inline(0.125),
            "FlatWriteAfterReadFloat64D wrote the wrong bytes");
    MemoryInline::FlatWriteFloat32D<D>(base, 0.5);
    MemoryInline::FlatWriteFloat32KnownSingleD<D + 4>(base, 0.25);
    Require(Memory::Read32(address) == 0x3F000000u && Memory::Read32(address + 4u) == 0x3E800000u,
            "FlatWriteFloat32D/KnownSingleD wrote the wrong bytes");
    Require(MemoryInline::FlatReadFloat32D<D>(base) == 0.5 && MemoryInline::FlatReadFloat32D<D + 4>(base) == 0.25,
            "FlatReadFloat32D read the wrong address");
    MemoryInline::FlatWriteRamFloat32D<D>(base, 1.5);
    MemoryInline::FlatWriteRamFloat32KnownSingleD<D + 4>(base, -1.0);
    Require(Memory::Read32(address) == 0x3FC00000u && Memory::Read32(address + 4u) == 0xBF800000u,
            "FlatWriteRamFloat32D/KnownSingleD wrote the wrong bytes");
    MemoryInline::FlatWriteAfterReadFloat32D<D>(base, 2.0);
    MemoryInline::FlatWriteAfterReadFloat32KnownSingleD<D + 4>(base, -2.0);
    Require(Memory::Read32(address) == 0x40000000u && Memory::Read32(address + 4u) == 0xC0000000u,
            "FlatWriteAfterReadFloat32D/KnownSingleD wrote the wrong bytes");
}

// nothing answers for a register, so the report has to say where to put the native.
template <typename Access>
void RequireRegisterReport(uint32_t address, size_t length, const char* kind, Access access) {
    try {
        access();
    } catch (const Memory::AccessViolation& error) {
        const std::string text = error.what();
        Require(error.address() == address && error.length() == length && text.find(kind) != std::string::npos &&
                    text.find("80012340") != std::string::npos,
                "register report lacks the address, size, direction or function");
        return;
    }
    throw std::runtime_error("a hardware register answered");
}

void TestHardwareRegistersReport() {
    constexpr uint32_t base = 0xCD0000C0u;
    for (uint32_t address : {0xCC003000u, base, 0xCD8000C0u}) {
        RequireRegisterReport(address, 1, "read", [&] { Memory::Read8(address); });
        RequireRegisterReport(address, 2, "read", [&] { Memory::Read16(address); });
        RequireRegisterReport(address, 4, "read", [&] { Memory::Read32(address); });
        RequireRegisterReport(address, 8, "read", [&] { Memory::Read64(address); });
    }
    RequireRegisterReport(base, 4, "read", [] { Memory::ReadFloat32(base); });
    RequireRegisterReport(base + 1, 1, "write", [] { MemoryInline::FlatWrite8D<1>(base, 0xAB); });
    RequireRegisterReport(base + 2, 2, "write", [] { MemoryInline::FlatWrite16D<2>(base, 0xFEDC); });
    RequireRegisterReport(base, 4, "write", [] { MemoryInline::FlatWrite32(base, 1); });
    RequireRegisterReport(base, 4, "write", [] { MemoryInline::FlatWriteFloat32(base, 1.0); });
    RequireRegisterReport(base, 4, "write", [] { Memory::WriteFloat64(base, 1.0); });
}

void TestGatherPage() {
    constexpr uint32_t fifo = 0xCC008000u;
    static_assert(!MemoryInline::IsGpuFifoAddress(fifo - 1) && MemoryInline::IsGpuFifoAddress(fifo));
    static_assert(MemoryInline::IsGpuFifoAddress(fifo + 0xFFF) && !MemoryInline::IsGpuFifoAddress(fifo + 0x1000));

    fifoWords.clear();
    MemoryInline::FlatWriteFloat64(fifo, PpcBitCastToDoubleInline(0x7FF8123456789ABCull));
    MemoryInline::FlatWrite32D<0x100>(fifo, 0x11223344u);
    MemoryInline::WriteResolvedFloat64(nullptr, 0, fifo + 0xFF8, -0.0);
    Require(fifoWords == std::vector<uint32_t>{0x7FF81234u, 0x56789ABCu, 0x11223344u, 0x80000000u, 0u},
            "gather page lost or reordered store bits");

    bool blocked = false;
    try {
        Memory::Write64(fifo + 0xFFC, 0xAABBCCDD11223344ull);
    } catch (const Memory::AccessViolation& error) {
        blocked = error.address() == fifo + 0x1000 && error.length() == 4;
    }
    Require(blocked && fifoWords.size() == 6 && fifoWords.back() == 0xAABBCCDDu,
            "gather page accepted a word beyond its end");

    constexpr std::array<uint8_t, 3> prefix{0x12, 0x34, 0x56};
    for (uint32_t count : {1u, 2u, 3u}) {
        blocked = false;
        fifoBytes.clear();
        try {
            Memory::Write32(fifo + 0x1000 - count, 0x12345678u);
        } catch (const Memory::AccessViolation& error) {
            blocked = error.address() == fifo + 0x1000;
        }
        Require(blocked && fifoWords.size() == 6 && fifoBytes.size() == count &&
                    std::memcmp(fifoBytes.data(), prefix.data(), count) == 0,
                "unaligned write crossed the gather page");
    }
}

void TestDisplacementForms() {
    for (int32_t d = GuestFlat::kFlatMinDisplacement; d <= GuestFlat::kFlatMaxDisplacement; ++d) {
        Require(MemoryInline::FlatDispMayWriteMmio(0xCC000000u - static_cast<uint32_t>(d)) &&
                    MemoryInline::FlatDispMayWriteMmio(0xCDFFFFFFu - static_cast<uint32_t>(d)),
                "displaced store missed an MMIO endpoint");
    }
    Require(!MemoryInline::FlatDispMayWriteMmio(0xCBFF8000u) &&
                !MemoryInline::FlatDispMayWriteMmio(0xCE008000u),
            "displaced store guard reaches past the signed displacement limits");
    CompareWrite(0xCC000000u, [] { MemoryInline::FlatWrite8D<32767>(0xCBFF8001u, 42); },
                 [] { MemoryInline::FlatWrite8(0xCC000000u, 42); }, "lowest displaced MMIO base");
    CompareWrite(0xCDFFFFFFu, [] { MemoryInline::FlatWrite8D<-32768>(0xCE007FFFu, 42); },
                 [] { MemoryInline::FlatWrite8(0xCDFFFFFFu, 42); }, "highest displaced MMIO base");

    constexpr uint32_t frame = 0x80018000u;
    PpcStorePairPsqFloatStackFromScalarDInline<-32768>(frame - 32768, 0.25);
    PpcStorePairPsqFloatStackFromScalarDInline<32760>(frame + 32760, -0.5);
    Require(Memory::Read64(frame - 32768) == 0x3E8000003E800000ull &&
                Memory::Read64(frame + 32760) == 0xBF000000BF000000ull,
            "displaced scalar stack save changed the effective address");
    Require(!MemoryInline::ResolvePsqPairHostD<8>(0xFFFFFFFCu) &&
                !MemoryInline::ResolvePsqPairHostD<-8>(0xCBFFFFFCu) &&
                !MemoryInline::ResolvePsqPairHostD<16>(0xCDFFFFFFu),
            "displaced scalar stack save missed wrap or MMIO");
    if constexpr (GuestFlat::kFlatFoldsDisplacement) {
        unsigned calls = 0;
        Hold(frame + 24, 8, CountRead, &calls);
        PpcStorePairPsqFloatStackFromScalarDInline<24>(frame + 24, 1.0);
        Require(calls == 1 && Memory::Read64(frame + 24) == 0x3F8000003F800000ull,
                "displaced scalar stack save missed the held page");
        Hold(frame + 24, 8, CountRead, &calls);
        PpcStorePairPsqFloatStackInline(frame + 24, PpcMakePairedResultInline(1.0f, -2.0f).d);
        Require(calls == 2 && Memory::Read64(frame + 24) == 0x3F800000C0000000ull,
                "stack pair store missed the held page");
        OpenAll();
    }

    // No wrap: ordinary banks, both displacement signs and the 16-bit limits.
    CheckDisplacementRoundTrip<4>(0x80000400u, 0xA1B2C3D4u);
    CheckDisplacementRoundTrip<-8>(0x90000408u, 0x01020304u);
    CheckDisplacementRoundTrip<32767 - 8>(0x80000000u, 0x55AA55AAu);
    CheckDisplacementRoundTrip<-32768>(0xC0010000u, 0xDEADBEEFu);
    // Wrap past 4 GiB onto guest 0x00000000.. (bank 0) from the top block.
    CheckDisplacementRoundTrip<0x20>(0xFFFFFFF0u, 0x13579BDFu);
    CheckDisplacementRoundTrip<32767 - 8>(0xFFFFFFFFu, 0x2468ACE0u);
    CheckDisplacementRoundTrip<8>(0xFFFFFFFCu, 0x0F1E2D3Cu);
    // Wrap below 0 onto guest 0xFFFF....: the top block.
    CheckDisplacementRoundTrip<-16>(0x00000008u, 0xCAFEF00Du);
    CheckDisplacementRoundTrip<-32768>(0x00000000u, 0x76543210u);
    CheckDisplacementRoundTrip<-12>(0x00000004u, 0x89ABCDEFu);

    // Where accesses fold their displacement a wrapping access lands in a wrap alias 4 GiB away;
    // everywhere else it addresses the 32-bit-wrapped guest address like the plain helpers.
    if constexpr (GuestFlat::kFlatFoldsDisplacement) {
        Require(MemoryInline::FlatDispHost<0x20>(0xFFFFFFF0u) == MKW_FLAT_GUEST_BASE + GuestFlat::kGuestSpaceSize + 0x10u &&
                    MemoryInline::FlatDispHost<-16>(0x8u) == MKW_FLAT_GUEST_BASE - 0x8,
                "a folded wrapping access did not address its wrap alias");
    } else {
        Require(MemoryInline::FlatDispHost<0x20>(0xFFFFFFF0u) == MKW_FLAT_GUEST_BASE + 0x10u &&
                    MemoryInline::FlatDispHost<-16>(0x8u) == MKW_FLAT_GUEST_BASE + 0xFFFFFFF8u,
                "an unfolded wrapping access did not wrap its guest address in 32 bits");
    }

    if constexpr (GuestFlat::kFlatFoldsDisplacement) {
        // A protection change on a wrap block applies to its alias too: a held page
        // 0 opens when a wrapping access reaches it, exactly as a direct access would. These
        // raw accesses fault for real, so they also rely on the in-process handler the folding
        // (Windows) mapping installs; without aliases a D-form access is the plain one.
        unsigned calls = 0;
        Hold(0x100u, 4, CountRead, &calls);
        volatile uint32_t sink = MemoryInline::FlatRead32D<0x200>(0xFFFFFF00u);
        Require(calls == 1, "a wrapping read did not open its held guest page");
        sink = MemoryInline::FlatRead32D<0x200>(0xFFFFFF00u);
        (void)sink;
        Require(calls == 1, "an open page fired again through the wrap alias");
        Hold(0xFFFFFFF0u, 4, CountRead, &calls);
        MemoryInline::FlatWriteRam32D<-0x20>(0x10u, 0x600DF00Du);
        Require(calls == 2, "a wrapping store did not open its held guest page");
        Require(Memory::Read32(0xFFFFFFF0u) == 0x600DF00Du, "the wrapping store was lost when the page opened");
        OpenAll();

        // The handler maps an alias fault onto the guest address it stands for.
        Hold(0x40u, 4, CountRead, &calls);
        Require(GuestFlat::HandleAccessViolation(MKW_FLAT_GUEST_BASE + GuestFlat::kGuestSpaceSize + 0x40u, false),
                "an upper wrap alias fault was not handled");
        Require(calls == 3, "an upper wrap alias fault did not resolve guest 0x40");
        Require(!GuestFlat::HandleAccessViolation(
                    MKW_FLAT_GUEST_BASE + GuestFlat::kGuestSpaceSize + GuestFlat::kFlatWrapGuardSize, false),
                "a fault past the upper wrap alias was claimed as guest memory");
        Require(!GuestFlat::HandleAccessViolation(MKW_FLAT_GUEST_BASE - GuestFlat::kFlatWrapGuardSize - 1u, false),
                "a fault below the lower wrap alias was claimed as guest memory");
        OpenAll();

        // A held range the guest mapping cannot protect (it runs into an uncommitted
        // placeholder) must not leave the alias trapping: the wrapping read just reads.
        const unsigned before = calls;
        Hold(0x100u, 0x220000u, CountRead, &calls);
        sink = MemoryInline::FlatRead32D<0x200>(0xFFFFFF00u);
        (void)sink;
        Require(calls == before, "an unprotectable held range trapped through the wrap alias");
        OpenAll();
    }
}

// Runs in its own process with neither wrap block mapped: a first touch through either the alias
// or the block commits one zero-filled store both views share, as an unmapped touch did before.
void TestWrapUnmapped() {
#if !defined(__APPLE__)
    if constexpr (!GuestFlat::kFlatFoldsDisplacement) return;
    const auto before = GuestFlat::Counters();
    // Low block, first touched through the upper alias.
    Require(MemoryInline::FlatRead32D<0x20>(0xFFFFFFF0u) == 0u, "an unmapped wrap block did not read as zero");
    MemoryInline::FlatWriteRam32D<0x20>(0xFFFFFFF0u, 0x0BADCAFEu);
    Require(MemoryInline::FlatRead32(0x10u) == 0x0BADCAFEu, "the low wrap block and its alias do not share storage");
    MemoryInline::FlatWrite32(0x14u, 0x12345678u);
    Require(MemoryInline::FlatRead32D<0x24>(0xFFFFFFF0u) == 0x12345678u,
            "a direct store to the low wrap block is not visible through its alias");
    // High block, first touched directly.
    MemoryInline::FlatWrite32(0xFFFFFFF8u, 0xFEEDFACEu);
    Require(MemoryInline::FlatRead32D<-16>(0x8u) == 0xFEEDFACEu,
            "a direct store to the high wrap block is not visible through its alias");
    MemoryInline::FlatWriteAfterRead32D<-16>(0x8u, 0x01234567u);
    Require(MemoryInline::FlatRead32(0xFFFFFFF8u) == 0x01234567u,
            "a store through the lower alias is not visible in the high wrap block");
    const auto after = GuestFlat::Counters();
    Require(after.unmappedRegions == before.unmappedRegions + 2u,
            "each unmapped wrap block must be committed and reported exactly once");

    // Both bases are MMIO, but these effective addresses are plain unmapped memory.
    MemoryInline::FlatWrite32D<-4>(0xCC000000u, 0x11223344u);
    MemoryInline::FlatWriteFloat64D<1>(0xCDFFFFFFu, -3.25);
    Require(MemoryInline::FlatRead32(0xCBFFFFFCu) == 0x11223344u &&
                MemoryInline::FlatReadFloat64(0xCE000000u) == -3.25,
            "near-MMIO stores bypassed flat memory");
#endif
}
// Runs in its own process: once armed, every translated access below 64 KiB traps first.
void TestNullGuard() {
#if !defined(__APPLE__)
    if (GuestFlat::RequiresCheckedAccess()) return;
    Memory::Write32(0x38u, 0x97DC0000u);
    GuestFlat::NullDereference first;
    Require(!GuestFlat::FirstNullDereference(first), "a NULL dereference was recorded before the guard was armed");
    GuestFlat::ArmNullGuard();
    Memory::Write32(0x1004u, 0x11223344u);
    Require(Memory::Read32(0x1004u) == 0x11223344u, "native access through the host view was trapped");
    Require(GuestFlat::HandleAccessViolation(MKW_FLAT_GUEST_BASE + 0x38u, false), "a NULL read was not handled");
    Require(GuestFlat::FirstNullDereference(first) && first.address == 0x38u && !first.isWrite,
            "the NULL read was not recorded");
    Require(MemoryInline::FlatRead32(0x38u) == 0x97DC0000u, "the NULL read did not see the memory behind it");
    Require(GuestFlat::HandleAccessViolation(MKW_FLAT_GUEST_BASE + 0x2008u, true),
            "a NULL write on another page was not handled");
    Require(GuestFlat::FirstNullDereference(first) && first.address == 0x38u,
            "a later NULL dereference replaced the first");
    Require(GuestFlat::Counters().nullDereferences == 2u, "each trapping page must be reported once");
#endif
}
} // namespace

int main(int argc, char** argv) {
    try {
#if defined(__linux__) && defined(__x86_64__)
        // the game installs this in main.cpp, which the standalone test doesn't link
        struct sigaction action {};
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_SIGINFO;
        action.sa_sigaction = [](int sig, siginfo_t* info, void* context) {
            const bool write = (static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_ERR] & 2) != 0;
            if (!GuestFlat::HandleAccessViolation(info->si_addr, write)) std::_Exit(128 + sig);
        };
        Require(sigaction(SIGSEGV, &action, nullptr) == 0 && sigaction(SIGBUS, &action, nullptr) == 0,
                "could not install guest memory fault handlers");
#endif
        const std::string_view selection = argc > 1 ? argv[1] : "all";
        if (selection == "wrap-unmapped") {
            // Neither wrap block is mapped: drop bank 0 and the top region.
            Memory::Config config;
            for (uint32_t base : kBanks)
                if (base != 0u) config.regions.push_back({"bank", base, kBankSize});
            Memory::Init(config);
            TestWrapUnmapped();
            Memory::Reset();
            return 0;
        }
        if (selection == "null-guard") {
            Memory::Init(TestConfig());
            TestNullGuard();
            Memory::Reset();
            return 0;
        }
        Memory::Init(TestConfig());
        Require(selection == "all" || selection == "ranges" || selection == "single-loads" ||
                    selection == "held-endpoint" || selection == "stores",
                "expected all, ranges, single-loads, held-endpoint, stores, wrap-unmapped or null-guard");
        if (selection == "all" || selection == "ranges") {
            TestUnalignedBigEndianScalars();
            TestStackGprs();
            TestStackReads();
            TestStackGprPages();
            TestStackFprPages();
            TestRanges();
            TestWritableRanges();
            TestByteLoopPrefix();
            TestStackGuardProbe();
            TestFlatZero32();
            TestHeldPages();
            TestGameMappings();
            TestHeldCrossPage();
            TestInvalidConfig();
        }
        if (selection == "all" || selection == "held-endpoint") {
            TestHeldEndpoint();
            TestAccessAcrossEnd();
        }
        if (selection == "all" || selection == "stores") {
            TestSpanPolicy();
            TestSplitStores();
            TestFlatWriteAfterRead();
            TestRedirectedPipe();
            TestNativeSingleStores();
            TestHardwareRegistersReport();
            TestGatherPage();
            TestDisplacementForms();
        }
        if (selection == "all" || selection == "single-loads") TestSingleLoads();
        Memory::Reset();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
