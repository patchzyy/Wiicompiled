#pragma once

#include "guest_abi/exec_guard.h"
#include "guest_abi/flat_memory.h"
#include "guest_abi/flat_write_policy.h"
#include "guest_abi/memory.h"
#include "isa/ppc_isa_float.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C" void ValidateTranslatedCacheLine(uint32_t address);

inline void PpcValidateCacheLine(uint32_t address) {
    ValidateTranslatedCacheLine(address & ~31u);
}

// Hooks for GX HLE FIFO handling
extern "C" {
    void GX_HLE_FIFO_WriteFloat(float val);
    void GX_HLE_FIFO_Write32(uint32_t val);
    void GX_HLE_FIFO_Write16(uint16_t val);
    void GX_HLE_FIFO_Write8(uint8_t val);
    void GX_HLE_FIFO_WriteCommand(uint8_t command, uint32_t first, uint32_t second);
    void GX_HLE_FIFO_WriteBurst(const uint8_t* data, uint32_t sizeBytes);
}

// sdk helpers that are inlined into other guest functions. the translator calls these in their place.
extern "C" {
    uint16_t VI_HLE_ReadCableStatus();
    uint16_t DSP_HLE_ReadControl();
    void DSP_HLE_WriteControl(uint16_t value);
    uint32_t WPAD_HLE_ReadSensorBar();
    void WPAD_HLE_WriteSensorBar(uint32_t value);
}

namespace MemoryInline {
#if defined(_WIN32)
#define MKW_MEMORY_FORCE_INLINE __forceinline
#define MKW_MEMORY_NO_INLINE __declspec(noinline)
#else
// See runtime/include/isa/ppc_isa_config.h for why non-Windows Clang needs the GNU-attribute
// spellings instead of the MS-extension keywords.
#define MKW_MEMORY_FORCE_INLINE __attribute__((always_inline)) inline
#define MKW_MEMORY_NO_INLINE __attribute__((noinline))
#endif
#define MKW_MEMORY_COLD __attribute__((cold))
inline constexpr uint32_t kPageShift = 20;
inline constexpr uint32_t kPageSize = 1u << kPageShift;
inline constexpr uint32_t kPageMask = kPageSize - 1u;
inline constexpr uint32_t kPageCount = 1u << (32 - kPageShift);
inline constexpr uint32_t kMaxFastScalarSize = 8;
inline constexpr uint32_t kWritableSubPageShift = RecompMod::kExecutableWriteGuardPageShift;
inline constexpr uint32_t kWritableSubPageSize = 1u << kWritableSubPageShift;
inline constexpr uint32_t kWritableSubPagesPerPage = kPageSize / kWritableSubPageSize;

struct PageEntry {
    uint8_t* base = nullptr;
    uint32_t limit = 0;
};

extern PageEntry g_pageTable[kPageCount];
// Encoded (host page base - guest page base) + 1 for full pages whose next
// page is contiguous. This permits any native access up to 8 bytes without a
// per-access mask/limit check. Zero retains the general PageEntry fallback.
extern uintptr_t g_fullPageBias[kPageCount];
// Runtime-active readable biases. Hosts without page traps clear them for held pages.
extern uintptr_t g_fullReadablePageBias[kPageCount];
// Same encoding, but only for pages proven not to contain executable bytes.
// Executable-range registration invalidates entries before guest execution.
extern uintptr_t g_fullWritablePageBias[kPageCount];

// Allocated only for mapped 1 MiB pages that contain both executable and data
// 4 KiB pages. Entries use the same encoded host bias as the coarse table.
// Exact executable bits remain authoritative and are checked at lookup time,
// including both sides of a cross-4-KiB access.
struct SparseWritablePageTable {
    uintptr_t encodedBias[kWritableSubPagesPerPage]{};
};
extern const SparseWritablePageTable* g_sparseWritablePageTables[kPageCount];

// Nonzero for every 4 KiB page Memory::HoldPages holds back, and for the 1 MiB pages that have one.
extern uint8_t g_heldPages[kPageCount * kWritableSubPagesPerPage];
extern uint8_t g_heldCoarsePages[kPageCount];

inline bool AnyHeldPage(uint32_t addr, uint32_t length) {
    const uint32_t first = addr >> kWritableSubPageShift;
    const uint32_t last = (addr + (length - 1u)) >> kWritableSubPageShift;
    return last < first || std::memchr(g_heldPages + first, 1, last - first + 1u) != nullptr;
}

MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD uint8_t Read8Slow(uint32_t addr);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD uint16_t Read16Slow(uint32_t addr);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD uint32_t Read32Slow(uint32_t addr);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD uint64_t Read64Slow(uint32_t addr);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD float ReadFloat32Slow(uint32_t addr);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD double ReadFloat64Slow(uint32_t addr);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void Write8Slow(uint32_t addr, uint8_t val);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void Write16Slow(uint32_t addr, uint16_t val);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void Write32Slow(uint32_t addr, uint32_t val);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void Write64Slow(uint32_t addr, uint64_t val);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void WriteFloat32Slow(uint32_t addr, double val);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void WriteFloat64Slow(uint32_t addr, double val);
template <typename T>
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD T ReadResolvedFallback(uint32_t addr);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD double ReadResolvedFallbackFloat32(uint32_t addr);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD double ReadResolvedFallbackFloat64(uint32_t addr);
template <typename T>
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void WriteResolvedFallback(uint32_t addr, T value);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void WriteResolvedFallbackFloat32(uint32_t addr, double val);
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void WriteResolvedFallbackFloat64(uint32_t addr, double val);
// opens the held pages of a range as if the guest had touched them.
MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD void OpenHeldPages(uint32_t addr, size_t length, bool write);

constexpr bool IsMmioAddress(uint32_t addr) {
    return addr >= 0xCC000000u && addr < 0xCE000000u;
}

constexpr bool IsGpuFifoAddress(uint32_t addr) {
    return addr >= 0xCC008000u && addr < 0xCC009000u;
}

// where the sdk finds the processor interface: exception vectors that nothing installs here.
constexpr uint32_t kPiRegs = 0x80001000u;

// Page protections can't cover this: an MMIO write must reach GX HLE with its value or be
// reported, and a fault record can't carry the value, so this mask/compare sits in front of
// every flat store instead.
MKW_MEMORY_FORCE_INLINE bool FlatWriteNeedsPolicy(uint32_t address) {
    return (address & 0xFE000000u) == 0xCC000000u;  // 0xCC000000..0xCDFFFFFF
}

// Test the base once for all signed D-form offsets. Near either edge, the
// plain helper checks the exact effective address before deciding how to write.
MKW_MEMORY_FORCE_INLINE constexpr bool FlatDispMayWriteMmio(uint32_t base) {
    constexpr uint32_t first = 0xCC000000u - GuestFlat::kFlatMaxDisplacement;
    constexpr uint32_t end = 0xCE000000u - GuestFlat::kFlatMinDisplacement;
    return base >= first && base < end;
}

// Gekko stfs conversion is a bit-level narrowing operation.  In particular it
// does not behave like a host double-to-float cast for values which were left
// in double precision, and it has hardware-tested handling for tiny values.
MKW_MEMORY_FORCE_INLINE uint32_t ConvertPpcDoubleToSingleBits(double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = static_cast<uint32_t>((bits >> 52) & 0x7FFu);
    // The subnormal-single arm applies to exactly the exponents 874..896; every
    // other exponent takes the plain sign/exponent/fraction narrowing below.
    // Inside that window the exponent field is nonzero, so the magnitude cannot
    // be zero and needs no separate test - the zero case (exponent 0) reaches
    // the narrowing exactly as it did when the two arms shared that test.
    if (exponent - 874u <= 22u) [[unlikely]]
    {
        uint32_t narrowed = static_cast<uint32_t>(
            0x80000000ULL | ((bits & 0x000FFFFFFFFFFFFFULL) >> 21));
        narrowed >>= (905u - exponent);
        narrowed |= static_cast<uint32_t>((bits >> 32) & 0x80000000ULL);
        return narrowed;
    }

    // Results below the documented conversion range are architecturally
    // undefined; this is the behavior measured on Gekko/Broadway hardware.
    return static_cast<uint32_t>(
        ((bits >> 32) & 0xC0000000ULL) | ((bits >> 29) & 0x3FFFFFFFULL));
}

// stfs of a value the translator proved to be a rounded single (a single-precision op result,
// frsp, or a sign/move of one). For any double that survives the float round trip,
// ConvertPpcDoubleToSingleBits yields exactly that float's bit pattern, so the store is a plain
// narrowing, folded away entirely when the host compiler can see the value came from a float op
// (it does not fold for an lfs result, whose widening branches, so those keep the generic store).
// Whatever does not round-trip bit for bit (a signaling NaN, a double the conversion rounded,
// or a subnormal the host flush mode changed) takes the general conversion, so this stays
// exact even for a value that is not single after all. The round trip is compared as bits, not
// with `!=`: a host that flushes inputs under FPSCR[NI] would see a double subnormal as equal to
// the zero it narrows to.
MKW_MEMORY_FORCE_INLINE uint32_t ConvertPpcKnownSingleToSingleBits(double value) {
    const float narrowed = static_cast<float>(value);
    const double widened = static_cast<double>(narrowed);
    uint64_t valueBits = 0;
    uint64_t widenedBits = 0;
    std::memcpy(&valueBits, &value, sizeof(valueBits));
    std::memcpy(&widenedBits, &widened, sizeof(widenedBits));
    if (widenedBits != valueBits) [[unlikely]]
        return ConvertPpcDoubleToSingleBits(value);
    uint32_t bits = 0;
    std::memcpy(&bits, &narrowed, sizeof(bits));
    return bits;
}

// stfs of an lfs value through its float shadow (PpcWidenSingleBitsInline): a non-NaN shadow is
// the single whose widening is the FPR's double, and ConvertPpcDoubleToSingleBits gives
// back exactly the loaded bits for every widened single, so the shadow's bits are the stored word.
// An unknown (NaN) shadow takes the general conversion of the double. The NaN test is an integer
// compare on the bits (sign shifted out), so no host FP flag can fold it away.
MKW_MEMORY_FORCE_INLINE uint32_t ConvertPpcShadowedSingleToSingleBits(double value, float shadow) {
    uint32_t bits = 0;
    std::memcpy(&bits, &shadow, sizeof(bits));
    if ((bits << 1) > (0x7F800000u << 1)) [[unlikely]]
        return ConvertPpcDoubleToSingleBits(value);
    return bits;
}

MKW_MEMORY_FORCE_INLINE float PpcSingleBitsToFloat(uint32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

MKW_MEMORY_FORCE_INLINE bool TryGetPointerFast(uint32_t address, size_t length, uint8_t*& pointer) {
    const uint32_t page = address >> kPageShift;
    if (length <= 8) {
        const uintptr_t encodedBias = g_fullPageBias[page];
        if (encodedBias != 0) {
            pointer = reinterpret_cast<uint8_t*>((encodedBias - 1u) + address);
            return true;
        }
    }
    const uint32_t offset = address & kPageMask;
    const auto& entry = g_pageTable[page];
    if (!entry.base || offset > entry.limit || length > entry.limit - offset) {
        pointer = nullptr;
        return false;
    }
    pointer = entry.base + offset;
    return true;
}

inline uint8_t* GetPointerFast(uint32_t address, size_t length) {
    uint8_t* pointer = nullptr;
    return TryGetPointerFast(address, length, pointer) ? pointer : nullptr;
}

// True when a write of 1..8 bytes at address touches a 4 KiB guard page holding executable bytes.
// Host page protection only covers pages fully inside an executable range, so a flat store must
// check this before writing; the span can reach at most two guard pages.
MKW_MEMORY_FORCE_INLINE bool FlatWriteSpanTouchesExecutable(uint32_t address, uint32_t length) {
    const uint32_t first = address >> kWritableSubPageShift;
    const uint32_t last = (address + (length - 1u)) >> kWritableSubPageShift;
    return (RecompMod::g_executableWriteGuardPages[first].load(std::memory_order_relaxed) |
            RecompMod::g_executableWriteGuardPages[last].load(std::memory_order_relaxed)) != 0;
}

MKW_MEMORY_FORCE_INLINE bool TryGetWritablePointerFast(
    uint32_t address, size_t length, uint8_t*& pointer) {
    // The sparse-table hit below distinguishes itself from the small-mapping
    // hit through `pointer`, so the out-parameter must start null regardless
    // of what the caller passed in. (A caller handing in an uninitialized
    // pointer used to turn every sparse hit into a write through stack
    // garbage - random host memory corruption.)
    pointer = nullptr;
    if (length == 0 || length > 8 || address > UINT32_MAX - (length - 1))
        return false;
    const uint32_t coarsePage = address >> kPageShift;
    uintptr_t encodedBias = g_fullWritablePageBias[coarsePage];
    const uint32_t endAddress = address + static_cast<uint32_t>(length - 1);
    const uint32_t firstExactPage = address >> kWritableSubPageShift;
    const uint32_t lastExactPage = endAddress >> kWritableSubPageShift;
    if (encodedBias != 0 && (endAddress >> kPageShift) != coarsePage &&
        RecompMod::g_executableWriteGuardPages[lastExactPage].load(
            std::memory_order_relaxed) != 0) {
        return false;
    }
    if (encodedBias == 0) {
        if (g_heldPages[firstExactPage] | g_heldPages[lastExactPage])
            return false;
        const auto* subTable = g_sparseWritablePageTables[coarsePage];
        if (subTable != nullptr) {
            encodedBias = subTable->encodedBias[
                (address & kPageMask) >> kWritableSubPageShift];
            if (encodedBias == 0)
                return false;
        } else {
            // Small mappings such as Broadway's 16 KiB locked cache cannot
            // populate the full-1-MiB bias table. Keep them native by proving
            // the exact access against the ordinary page entry, then applying
            // the same executable-write policy as a sparse-table hit.
            const uint32_t offset = address & kPageMask;
            const auto& entry = g_pageTable[coarsePage];
            if (!entry.base || offset > entry.limit || length > entry.limit - offset)
                return false;
            pointer = entry.base + offset;
        }

        // The exact 4 KiB guard is the final authority. Checking it on every
        // checked/sparse hit also makes later executable-range registration
        // safe when a prebuilt table still contains the old mapped bias.
        if (RecompMod::g_executableWriteGuardPages[firstExactPage].load(
                std::memory_order_relaxed) != 0 ||
            (lastExactPage != firstExactPage &&
             RecompMod::g_executableWriteGuardPages[lastExactPage].load(
                 std::memory_order_relaxed) != 0)) {
            return false;
        }

        if (pointer != nullptr)
            return true;
    }
    if (encodedBias == 0)
        return false;
    pointer = reinterpret_cast<uint8_t*>((encodedBias - 1u) + address);
    return true;
}

// Flat form: guest_flat_memory.h's page protections already answer mapped/not held/non-executable, so resolving is pure address arithmetic.
// Two checks stay inline: a wrapped guest address can't survive 64-bit `host + rangeOffset`, and an MMIO write's value isn't recoverable from a
// fault record, so a write touching that window must resolve null and fall back to Memory::Write*. Checking both range endpoints is a complete
// proof since length <= kPageSize (1 MiB) can't straddle the 32 MiB MMIO window.
MKW_MEMORY_FORCE_INLINE uint8_t* ResolveRangeHost(uint32_t base, int32_t minOffset, uint32_t length,
                                                 bool needsRead, bool needsWrite) {
    (void)needsRead;
    const uint32_t guestStart = base + static_cast<uint32_t>(minOffset);
    if (length == 0 || length > kPageSize) return nullptr;
    if (GuestFlat::RequiresCheckedAccess()) {
        // A host page can cover multiple independently-special Wii pages.
        // Returning null keeps resolved accesses on the checked Memory::*
        // path, which opens held pages and applies write policy.
        (void)needsWrite;
        return nullptr;
    }
    // needsWrite is a literal at every call site, so exactly one of these survives.
    if (needsWrite) {
        if (FlatWriteSpanNeedsPolicy(guestStart, length)) [[unlikely]] return nullptr;
    } else if (guestStart > UINT32_MAX - (length - 1)) [[unlikely]] {
        return nullptr;
    }
    return MKW_FLAT_GUEST_BASE + guestStart;
}

// Only hosts with wrap aliases can address a split stack range as one span.
MKW_MEMORY_FORCE_INLINE uint8_t* ResolveStackRangeHost(uint32_t address, uint32_t length) {
    constexpr uint32_t window = GuestFlat::kFlatMaxDisplacement - GuestFlat::kFlatMinDisplacement + 1;
    static_assert(!GuestFlat::kFlatFoldsDisplacement || window <= GuestFlat::kFlatWrapGuardSize);
    if (GuestFlat::RequiresCheckedAccess() || length == 0 || length > window) return nullptr;
    if constexpr (!GuestFlat::kFlatFoldsDisplacement) {
        if (address > UINT32_MAX - (length - 1)) return nullptr;
    }
    return MKW_FLAT_GUEST_BASE + address;
}

// Guest-address byte order. Distinct from isa/big_endian.h, which is the
// host-pointer codec; do not "unify" them.
inline uint16_t ByteSwap16(uint16_t value) {
    return __builtin_bswap16(value);
}

inline uint32_t ByteSwap32(uint32_t value) {
    return __builtin_bswap32(value);
}

inline uint64_t ByteSwap64(uint64_t value) {
    return __builtin_bswap64(value);
}

template <typename T>
inline T MaybeByteSwap(T value) {
    if constexpr (sizeof(T) == 1) {
        return value;
    } else if constexpr (sizeof(T) == 2) {
        return static_cast<T>(ByteSwap16(static_cast<uint16_t>(value)));
    } else if constexpr (sizeof(T) == 4) {
        return static_cast<T>(ByteSwap32(static_cast<uint32_t>(value)));
    } else if constexpr (sizeof(T) == 8) {
        return static_cast<T>(ByteSwap64(static_cast<uint64_t>(value)));
    } else {
        return value;
    }
}

template <typename T>
MKW_MEMORY_FORCE_INLINE bool ReadResolvedScalar(uint8_t* host, uint32_t rangeOffset, T& outValue) {
    if (!host) return false;
    if constexpr (sizeof(T) == 1) {
        outValue = host[rangeOffset];
    } else {
        T value = 0;
        std::memcpy(&value, host + rangeOffset, sizeof(T));
        outValue = MaybeByteSwap(value);
    }
    return true;
}

struct ResolvedLoadPair {
    uint32_t first = 0;
    uint32_t second = 0;
    bool valid = false;
};

template <size_t Count>
struct StackGprBlock {
    static_assert(Count == 4 || Count == 8);
    typedef uint32_t Vector __attribute__((vector_size(Count * 4), aligned(1), may_alias));
    static_assert(alignof(Vector) == 1);
    uint32_t words[Count];
};

using StackGprQuad = StackGprBlock<4>;

template <size_t Count>
MKW_MEMORY_FORCE_INLINE StackGprBlock<Count> SwapStackGprs(StackGprBlock<Count> values) {
#if defined(__SSSE3__)
    const auto order = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
#if defined(__AVX2__)
    if constexpr (Count == 8) {
        __m256i lanes;
        std::memcpy(&lanes, values.words, sizeof(lanes));
        lanes = _mm256_shuffle_epi8(lanes, _mm256_broadcastsi128_si256(order));
        std::memcpy(values.words, &lanes, sizeof(lanes));
        return values;
    }
#endif
    for (size_t i = 0; i < Count; i += 4) {
        __m128i lanes;
        std::memcpy(&lanes, values.words + i, sizeof(lanes));
        lanes = _mm_shuffle_epi8(lanes, order);
        std::memcpy(values.words + i, &lanes, sizeof(lanes));
    }
#else
    for (auto& word : values.words) word = ByteSwap32(word);
#endif
    return values;
}

struct __attribute__((packed, may_alias)) StackGprWord {
    uint32_t bits;
};

// A fault on the next page can observe or modify the first page.
template <size_t Count>
MKW_MEMORY_FORCE_INLINE bool StackGprsFitPage(const void* ptr) {
    constexpr size_t page = GuestFlat::kGuestPageSize;
    return (reinterpret_cast<uintptr_t>(ptr) & (page - 1)) <= page - sizeof(StackGprBlock<Count>);
}

template <size_t Count = 4>
MKW_MEMORY_FORCE_INLINE StackGprBlock<Count> ReadStackGprs(const uint8_t* src) {
    typedef typename StackGprBlock<Count>::Vector Vector;
    static_assert(alignof(Vector) == 1);
    StackGprBlock<Count> values;
    if (StackGprsFitPage<Count>(src)) [[likely]] {
        const auto lanes = *reinterpret_cast<const volatile Vector*>(src);
        std::memcpy(values.words, &lanes, sizeof(lanes));
    } else {
        for (size_t i = 0; i < Count; ++i)
            values.words[i] = reinterpret_cast<const volatile StackGprWord*>(src + 4 * i)->bits;
    }
    return SwapStackGprs(values);
}

template <size_t Count = 4>
MKW_MEMORY_FORCE_INLINE void WriteStackGprs(uint8_t* dst, StackGprBlock<Count> values) {
    values = SwapStackGprs(values);
    if (StackGprsFitPage<Count>(dst)) [[likely]] {
        typedef typename StackGprBlock<Count>::Vector Vector;
        static_assert(alignof(Vector) == 1);
        Vector lanes;
        std::memcpy(&lanes, values.words, sizeof(lanes));
        *reinterpret_cast<volatile Vector*>(dst) = lanes;
    } else {
        for (size_t i = 0; i < Count; ++i)
            reinterpret_cast<volatile StackGprWord*>(dst + 4 * i)->bits = values.words[i];
    }
}

MKW_MEMORY_FORCE_INLINE ResolvedLoadPair ReadResolvedPair16(
    uint8_t* host, uint32_t rangeOffset) {
    uint32_t packed = 0;
    if (!ReadResolvedScalar(host, rangeOffset, packed)) return {};
    return {packed >> 16, packed & 0xFFFFu, true};
}

MKW_MEMORY_FORCE_INLINE ResolvedLoadPair ReadResolvedPair32(uint8_t* host, uint32_t rangeOffset) {
    uint64_t packed = 0;
    if (!ReadResolvedScalar(host, rangeOffset, packed)) return {};
    return {static_cast<uint32_t>(packed >> 32), static_cast<uint32_t>(packed), true};
}

template <typename Packed>
MKW_MEMORY_FORCE_INLINE bool WriteResolvedPairFast(
    uint8_t* host, uint32_t rangeOffset, Packed packed) {
    if (!host) return false;
    const Packed swapped = MaybeByteSwap(packed);
    std::memcpy(host + rangeOffset, &swapped, sizeof(swapped));
    return true;
}

MKW_MEMORY_FORCE_INLINE bool WriteResolvedPair16(
    uint8_t* host, uint32_t rangeOffset, uint32_t packed) {
    return WriteResolvedPairFast(host, rangeOffset, packed);
}

MKW_MEMORY_FORCE_INLINE bool WriteResolvedPair32(
    uint8_t* host, uint32_t rangeOffset, uint64_t packed) {
    return WriteResolvedPairFast(host, rangeOffset, packed);
}

template <typename T>
MKW_MEMORY_FORCE_INLINE bool WriteResolvedScalar(uint8_t* host, uint32_t rangeOffset, T value) {
    if (!host) return false;
    if constexpr (sizeof(T) == 1) {
        host[rangeOffset] = static_cast<uint8_t>(value);
    } else {
        const T swapped = MaybeByteSwap(value);
        std::memcpy(host + rangeOffset, &swapped, sizeof(T));
    }
    return true;
}

template <typename T>
inline bool TryReadMappedScalar(uint32_t address, T& outValue) {
    uint8_t* ptr = nullptr;
    if (TryGetPointerFast(address, sizeof(T), ptr)) {
        if constexpr (sizeof(T) == 1) {
            outValue = *ptr;
        } else {
            T value = 0;
            std::memcpy(&value, ptr, sizeof(T));
            outValue = MaybeByteSwap(value);
        }
        return true;
    }
    return false;
}

template <typename T>
MKW_MEMORY_FORCE_INLINE bool TryReadGuestScalar(uint32_t address, T& outValue) {
    const uintptr_t encodedBias = g_fullReadablePageBias[address >> kPageShift];
    if (encodedBias == 0) [[unlikely]]
        return false;
    auto* ptr = reinterpret_cast<uint8_t*>((encodedBias - 1u) + address);
    if constexpr (sizeof(T) == 1) {
        outValue = *ptr;
    } else {
        T value = 0;
        std::memcpy(&value, ptr, sizeof(T));
        outValue = MaybeByteSwap(value);
    }
    return true;
}

template <typename T>
MKW_MEMORY_FORCE_INLINE bool TryWriteGuestScalar(uint32_t address, T value) {
    static_assert(sizeof(T) >= 1 && sizeof(T) <= kMaxFastScalarSize);
    // A mixed executable/data 1 MiB page zeroes the coarse writable bias even though most of
    // its 4 KiB sub-pages are plain data; MKW's THP buffers share such a page with .text, which
    // used to force ~15% of total CPU through the cold path. The sparse sub-page tier below
    // keeps those stores native while the exact 4 KiB executable guards stay authoritative.
    if (address > UINT32_MAX - static_cast<uint32_t>(sizeof(T) - 1u)) [[unlikely]]
        return false;
    const uint32_t coarsePage = address >> kPageShift;
    const uint32_t endAddress = address + static_cast<uint32_t>(sizeof(T) - 1u);
    if ((endAddress >> kPageShift) != coarsePage) [[unlikely]]
        return false;
    const uintptr_t encodedBias = g_fullWritablePageBias[coarsePage];
    uint8_t* ptr = nullptr;
    if (encodedBias != 0) {
        ptr = reinterpret_cast<uint8_t*>((encodedBias - 1u) + address);
    } else if (!TryGetWritablePointerFast(address, sizeof(T), ptr)) [[unlikely]] {
        return false;
    }
    if constexpr (sizeof(T) == 1) {
        *ptr = static_cast<uint8_t>(value);
    } else {
        const T swapped = MaybeByteSwap(value);
        std::memcpy(ptr, &swapped, sizeof(T));
    }
    return true;
}

// The first tier of TryWriteGuestScalar only: the access stays inside one 1 MiB page (which also
// rules out a 4 GiB wrap) and that page has a writable bias. When this stores, TryWriteGuestScalar
// would have stored the same bytes at the same host address; otherwise the caller runs the whole
// TryWriteGuestScalar out of line, so the sparse and small-mapping tiers no longer sit at every site.
template <typename T>
MKW_MEMORY_FORCE_INLINE bool TryWriteGuestScalarCoarse(uint32_t address, T value) {
    static_assert(sizeof(T) >= 1 && sizeof(T) <= kMaxFastScalarSize);
    if ((address & kPageMask) > kPageSize - static_cast<uint32_t>(sizeof(T))) [[unlikely]]
        return false;
    const uintptr_t encodedBias = g_fullWritablePageBias[address >> kPageShift];
    if (encodedBias == 0) [[unlikely]]
        return false;
    auto* ptr = reinterpret_cast<uint8_t*>((encodedBias - 1u) + address);
    if constexpr (sizeof(T) == 1) {
        *ptr = static_cast<uint8_t>(value);
    } else {
        const T swapped = MaybeByteSwap(value);
        std::memcpy(ptr, &swapped, sizeof(T));
    }
    return true;
}

MKW_MEMORY_FORCE_INLINE void WriteScalarSlow(uint32_t a, uint8_t v) { Write8Slow(a, v); }
MKW_MEMORY_FORCE_INLINE void WriteScalarSlow(uint32_t a, uint16_t v) { Write16Slow(a, v); }
MKW_MEMORY_FORCE_INLINE void WriteScalarSlow(uint32_t a, uint32_t v) { Write32Slow(a, v); }
MKW_MEMORY_FORCE_INLINE void WriteScalarSlow(uint32_t a, uint64_t v) { Write64Slow(a, v); }

// Everything Memory::Write* did past the coarse tier, unchanged. Not cold: sparse-tier stores
// (THP buffers sharing a 1 MiB page with .text) take this call every frame.
template <typename T>
MKW_MEMORY_NO_INLINE inline void WriteGuestScalarOutlined(uint32_t address, T value) {
    if (!TryWriteGuestScalar(address, value)) [[unlikely]]
        WriteScalarSlow(address, value);
}

MKW_MEMORY_NO_INLINE inline void WriteGuestFloat32Outlined(uint32_t address, double value) {
    if (TryWriteGuestScalar(address, ConvertPpcDoubleToSingleBits(value)))
        return;
    [[unlikely]] WriteFloat32Slow(address, value);
}

MKW_MEMORY_NO_INLINE inline void WriteGuestFloat64Outlined(uint32_t address, double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    if (TryWriteGuestScalar(address, bits))
        return;
    [[unlikely]] WriteFloat64Slow(address, value);
}

template <typename T>
inline bool WriteStackScalarFast(uint32_t address, T value) {
    uint8_t* ptr = nullptr;
    if (TryGetPointerFast(address, sizeof(T), ptr)) {
        if constexpr (sizeof(T) == 1) {
            *ptr = static_cast<uint8_t>(value);
        } else {
            const T swapped = MaybeByteSwap(value);
            std::memcpy(ptr, &swapped, sizeof(T));
        }
        return true;
    }
    return false;
}

inline uint8_t ReadStack8(uint32_t address) {
    return Memory::Read8(address);
}

inline uint16_t ReadStack16(uint32_t address) {
    return Memory::Read16(address);
}

inline uint32_t ReadStack32(uint32_t address) {
    return Memory::Read32(address);
}

inline uint64_t ReadStack64(uint32_t address) {
    return Memory::Read64(address);
}



// The first tier of WriteStackScalarFast (TryGetPointerFast's full-page bias, which already
// covers any access up to 8 bytes). A miss runs the original two tiers and the Memory::Write*
// fallback out of line, so a stack-form site carries one table load instead of both tiers.
MKW_MEMORY_FORCE_INLINE bool TryGetPointerCoarse(uint32_t address, uint8_t*& pointer) {
    const uintptr_t encodedBias = g_fullPageBias[address >> kPageShift];
    pointer = reinterpret_cast<uint8_t*>((encodedBias - 1u) + address);
    return encodedBias != 0;
}

template <typename T>
MKW_MEMORY_FORCE_INLINE bool TryWriteStackScalarCoarse(uint32_t address, T value) {
    static_assert(sizeof(T) >= 1 && sizeof(T) <= kMaxFastScalarSize);
    uint8_t* ptr = nullptr;
    if (!TryGetPointerCoarse(address, ptr)) [[unlikely]]
        return false;
    if constexpr (sizeof(T) == 1) {
        *ptr = static_cast<uint8_t>(value);
    } else {
        const T swapped = MaybeByteSwap(value);
        std::memcpy(ptr, &swapped, sizeof(T));
    }
    return true;
}

inline void WriteGuestScalar(uint32_t a, uint8_t v) { Memory::Write8(a, v); }
inline void WriteGuestScalar(uint32_t a, uint16_t v) { Memory::Write16(a, v); }
inline void WriteGuestScalar(uint32_t a, uint32_t v) { Memory::Write32(a, v); }
inline void WriteGuestScalar(uint32_t a, uint64_t v) { Memory::Write64(a, v); }

template <typename T>
MKW_MEMORY_NO_INLINE inline void WriteStackScalarOutlined(uint32_t address, T value) {
    if (!WriteStackScalarFast(address, value)) {
        WriteGuestScalar(address, value);
    }
}

MKW_MEMORY_NO_INLINE inline void WriteStackFloat32Outlined(uint32_t address, double value) {
    if (!WriteStackScalarFast(address, ConvertPpcDoubleToSingleBits(value))) {
        Memory::WriteFloat32(address, value);
    }
}

MKW_MEMORY_NO_INLINE inline void WriteStackFloat64Outlined(uint32_t address, double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    if (!WriteStackScalarFast(address, bits)) {
        Memory::WriteFloat64(address, value);
    }
}

inline void WriteStack8(uint32_t address, uint8_t value) {
    if (!TryWriteStackScalarCoarse(address, value)) [[unlikely]]
        WriteStackScalarOutlined(address, value);
}

inline void WriteStack16(uint32_t address, uint16_t value) {
    if (!TryWriteStackScalarCoarse(address, value)) [[unlikely]]
        WriteStackScalarOutlined(address, value);
}

inline void WriteStack32(uint32_t address, uint32_t value) {
    if (!TryWriteStackScalarCoarse(address, value)) [[unlikely]]
        WriteStackScalarOutlined(address, value);
}

inline void WriteStack64(uint32_t address, uint64_t value) {
    if (!TryWriteStackScalarCoarse(address, value)) [[unlikely]]
        WriteStackScalarOutlined(address, value);
}

inline void WriteStackFloat32(uint32_t address, double value) {
    if (!TryWriteStackScalarCoarse(address, ConvertPpcDoubleToSingleBits(value))) [[unlikely]]
        WriteStackFloat32Outlined(address, value);
}

inline void WriteStackFloat64(uint32_t address, double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    if (!TryWriteStackScalarCoarse(address, bits)) [[unlikely]]
        WriteStackFloat64Outlined(address, value);
}

template <typename T, typename SlowRead>
MKW_MEMORY_FORCE_INLINE T ReadResolved(uint8_t* host, uint32_t rangeOffset, uint32_t address,
                      SlowRead slow) {
    T value = 0;
    if (ReadResolvedScalar(host, rangeOffset, value)) {
        return value;
    }
    [[unlikely]] return slow(address);
}

MKW_MEMORY_FORCE_INLINE uint8_t ReadResolved8(uint8_t* r, uint32_t o, uint32_t a) { return ReadResolved<uint8_t>(r, o, a, ReadResolvedFallback<uint8_t>); }
MKW_MEMORY_FORCE_INLINE uint16_t ReadResolved16(uint8_t* r, uint32_t o, uint32_t a) { return ReadResolved<uint16_t>(r, o, a, ReadResolvedFallback<uint16_t>); }
MKW_MEMORY_FORCE_INLINE uint32_t ReadResolved32(uint8_t* r, uint32_t o, uint32_t a) { return ReadResolved<uint32_t>(r, o, a, ReadResolvedFallback<uint32_t>); }
// Live via isa/ppc_isa_quantized.h (the psq resolved tier packs two lanes into
// one 64-bit access); generated code never names it directly.
MKW_MEMORY_FORCE_INLINE uint64_t ReadResolved64(uint8_t* r, uint32_t o, uint32_t a) { return ReadResolved<uint64_t>(r, o, a, ReadResolvedFallback<uint64_t>); }
// lfs widens the stored bits without applying the host's arithmetic flush mode.
MKW_MEMORY_FORCE_INLINE double ReadResolvedFloat32(uint8_t* r, uint32_t o, uint32_t a) {
    uint32_t bits = 0;
    if (!ReadResolvedScalar(r, o, bits)) [[unlikely]] return ReadResolvedFallbackFloat32(a);
    return PpcWidenSingleBitsInline(bits);
}
// The same load that also writes the FPR's float shadow; the out-of-line fallback leaves it unknown.
MKW_MEMORY_FORCE_INLINE double ReadResolvedFloat32(uint8_t* r, uint32_t o, uint32_t a, float& shadow) {
    uint32_t bits = 0;
    if (!ReadResolvedScalar(r, o, bits)) [[unlikely]] {
        shadow = kPpcUnknownSingleShadow;
        return ReadResolvedFallbackFloat32(a);
    }
    return PpcWidenSingleBitsInline(bits, shadow);
}
MKW_MEMORY_FORCE_INLINE double ReadResolvedFloat64(uint8_t* r, uint32_t o, uint32_t a) {
    uint64_t bits = 0;
    if (!ReadResolvedScalar(r, o, bits)) [[unlikely]] return ReadResolvedFallbackFloat64(a);
    double value; std::memcpy(&value, &bits, sizeof(value)); return value;
}

// Preserve live guest registers at the rare call site without changing the runtime ABI.
template <auto Write, typename... Args>
MKW_PPC_COLD_PRESERVE inline void ColdWrite(uint32_t address, Args... args) {
    Write(address, args...);
}

template <typename T>
MKW_MEMORY_FORCE_INLINE void WriteResolved(uint8_t* host, uint32_t rangeOffset, uint32_t address, T value) {
    if (WriteResolvedScalar(host, rangeOffset, value)) {
        return;
    }
    [[unlikely]] ColdWrite<WriteResolvedFallback<T>>(address, value);
}

MKW_MEMORY_FORCE_INLINE void WriteResolved8(uint8_t* r, uint32_t o, uint32_t a, uint8_t v) { WriteResolved(r, o, a, v); }
MKW_MEMORY_FORCE_INLINE void WriteResolved16(uint8_t* r, uint32_t o, uint32_t a, uint16_t v) { WriteResolved(r, o, a, v); }
MKW_MEMORY_FORCE_INLINE void WriteResolved32(uint8_t* r, uint32_t o, uint32_t a, uint32_t v) { WriteResolved(r, o, a, v); }
// Live via isa/ppc_isa_quantized.h, as ReadResolved64 above.
MKW_MEMORY_FORCE_INLINE void WriteResolved64(uint8_t* r, uint32_t o, uint32_t a, uint64_t v) { WriteResolved(r, o, a, v); }
MKW_MEMORY_FORCE_INLINE void WriteResolvedFloat32(uint8_t* r, uint32_t o, uint32_t a, double v) {
    const uint32_t bits = ConvertPpcDoubleToSingleBits(v);
    if (WriteResolvedScalar(r, o, bits)) return;
    [[unlikely]] ColdWrite<WriteResolvedFallbackFloat32>(a, v);
}
MKW_MEMORY_FORCE_INLINE void WriteResolvedFloat32Native(uint8_t* r, uint32_t o, uint32_t a, float v) {
    const uint32_t bits = PpcBitCastToU32Inline(v);
    if (WriteResolvedScalar(r, o, bits)) return;
    [[unlikely]] ColdWrite<WriteResolvedFallbackFloat32>(a, PpcWidenSingleBitsInline(bits));
}
// Known-single stfs forms; see ConvertPpcKnownSingleToSingleBits. Only the narrowing differs
// from the generic store, so every slow path still receives the double value.
MKW_MEMORY_FORCE_INLINE void WriteResolvedFloat32KnownSingle(uint8_t* r, uint32_t o, uint32_t a, double v) {
    const uint32_t bits = ConvertPpcKnownSingleToSingleBits(v);
    if (WriteResolvedScalar(r, o, bits)) return;
    [[unlikely]] ColdWrite<WriteResolvedFallbackFloat32>(a, v);
}
// stfs of a value with a float shadow; see ConvertPpcShadowedSingleToSingleBits.
MKW_MEMORY_FORCE_INLINE void WriteResolvedFloat32Shadow(uint8_t* r, uint32_t o, uint32_t a, double v, float s) {
    const uint32_t bits = ConvertPpcShadowedSingleToSingleBits(v, s);
    if (WriteResolvedScalar(r, o, bits)) return;
    [[unlikely]] WriteResolvedFallbackFloat32(a, v);
}
MKW_MEMORY_FORCE_INLINE void WriteResolvedFloat64(uint8_t* r, uint32_t o, uint32_t a, double v) {
    uint64_t bits; std::memcpy(&bits, &v, sizeof(bits));
    if (WriteResolvedScalar(r, o, bits)) return;
    [[unlikely]] ColdWrite<WriteResolvedFallbackFloat64>(a, v);
}

// Flat guest memory (audit item T-MEM): the 4 GiB reservation makes a guest access a byte swap
// around `*(T*)(base + addr)`, no page-table load or limit check (interception model documented
// in guest_flat_memory.h). The one exception kept inline is the MMIO write policy, since the
// written value can't be recovered from a fault record.
//
// When a host VM page is larger than a 4 KiB Wii page, guest-view protections
// cannot distinguish adjacent special Wii pages. The general FlatRead*/
// FlatWrite* helpers then use the checked page-table path, which opens
// held pages and applies executable-write/MMIO policy before touching RAM.
// FlatWriteRam* remains direct because the translator emits it only for
// addresses it has proven are ordinary RAM.

template <typename T>
MKW_MEMORY_FORCE_INLINE T FlatLoad(uint32_t address) {
    T value{};
    std::memcpy(&value, MKW_FLAT_GUEST_BASE + address, sizeof(T));
    return MaybeByteSwap(value);
}

template <typename T>
MKW_MEMORY_FORCE_INLINE void FlatStore(uint32_t address, T value) {
    const T swapped = MaybeByteSwap(value);
    std::memcpy(MKW_FLAT_GUEST_BASE + address, &swapped, sizeof(T));
}

MKW_MEMORY_FORCE_INLINE uint8_t FlatRead8(uint32_t address) {
    if (GuestFlat::RequiresCheckedAccess()) return Memory::Read8(address);
    return FlatLoad<uint8_t>(address);
}
MKW_MEMORY_FORCE_INLINE uint16_t FlatRead16(uint32_t address) {
    if (GuestFlat::RequiresCheckedAccess()) return Memory::Read16(address);
    return FlatLoad<uint16_t>(address);
}
MKW_MEMORY_FORCE_INLINE uint32_t FlatRead32(uint32_t address) {
    if (GuestFlat::RequiresCheckedAccess()) return Memory::Read32(address);
    return FlatLoad<uint32_t>(address);
}

MKW_MEMORY_FORCE_INLINE double FlatReadFloat32(uint32_t address) {
    return PpcWidenSingleBitsInline(FlatRead32(address));
}

MKW_MEMORY_FORCE_INLINE double FlatReadFloat32(uint32_t address, float& shadow) {
    return PpcWidenSingleBitsInline(FlatRead32(address), shadow);
}

MKW_MEMORY_FORCE_INLINE double FlatReadFloat64(uint32_t address) {
    const uint64_t bits = GuestFlat::RequiresCheckedAccess()
        ? Memory::Read64(address) : FlatLoad<uint64_t>(address);
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

MKW_MEMORY_FORCE_INLINE void FlatWrite8(uint32_t address, uint8_t value) {
    if (GuestFlat::RequiresCheckedAccess()) { Memory::Write8(address, value); return; }
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { ColdWrite<Write8Slow>(address, value); return; }
    FlatStore<uint8_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWrite16(uint32_t address, uint16_t value) {
    if (GuestFlat::RequiresCheckedAccess()) { Memory::Write16(address, value); return; }
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { ColdWrite<Write16Slow>(address, value); return; }
    FlatStore<uint16_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWrite32(uint32_t address, uint32_t value) {
    if (GuestFlat::RequiresCheckedAccess()) { Memory::Write32(address, value); return; }
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { ColdWrite<Write32Slow>(address, value); return; }
    FlatStore<uint32_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWrite64(uint32_t address, uint64_t value) {
    if (GuestFlat::RequiresCheckedAccess()) { Memory::Write64(address, value); return; }
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { ColdWrite<Write64Slow>(address, value); return; }
    FlatStore<uint64_t>(address, value);
}


MKW_MEMORY_FORCE_INLINE void FlatWriteFloat32(uint32_t address, double value) {
    if (GuestFlat::RequiresCheckedAccess()) { Memory::WriteFloat32(address, value); return; }
    const uint32_t bits = ConvertPpcDoubleToSingleBits(value);
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { ColdWrite<WriteFloat32Slow>(address, value); return; }
    FlatStore<uint32_t>(address, bits);
}

// A native single already contains the stfs word, including NaN payloads.
MKW_MEMORY_FORCE_INLINE void FlatWriteFloat32Native(uint32_t address, float value) {
    const uint32_t bits = PpcBitCastToU32Inline(value);
    if (GuestFlat::RequiresCheckedAccess()) { Memory::WriteFloat32(address, PpcWidenSingleBitsInline(bits)); return; }
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { ColdWrite<WriteFloat32Slow>(address, PpcWidenSingleBitsInline(bits)); return; }
    FlatStore<uint32_t>(address, bits);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteFloat32KnownSingle(uint32_t address, double value) {
    if (GuestFlat::RequiresCheckedAccess()) { Memory::WriteFloat32(address, value); return; }
    const uint32_t bits = ConvertPpcKnownSingleToSingleBits(value);
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { ColdWrite<WriteFloat32Slow>(address, value); return; }
    FlatStore<uint32_t>(address, bits);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteFloat32Shadow(uint32_t address, double value, float shadow) {
    if (GuestFlat::RequiresCheckedAccess()) { Memory::WriteFloat32(address, value); return; }
    const uint32_t bits = ConvertPpcShadowedSingleToSingleBits(value, shadow);
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { WriteFloat32Slow(address, value); return; }
    FlatStore<uint32_t>(address, bits);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteFloat64(uint32_t address, double value) {
    if (GuestFlat::RequiresCheckedAccess()) { Memory::WriteFloat64(address, value); return; }
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    if (FlatWriteNeedsPolicy(address)) [[unlikely]] { ColdWrite<WriteFloat64Slow>(address, value); return; }
    FlatStore<uint64_t>(address, bits);
}

// A speculative guard read can precede the frame stores only on disjoint plain RAM.
MKW_MEMORY_FORCE_INLINE int32_t ProbeStackGuard8(uint32_t address, uint32_t frame, uint32_t length) {
    if (GuestFlat::RequiresCheckedAccess() || length == 0 || length > kWritableSubPageSize ||
        (frame & (kWritableSubPageSize - 1u)) > kWritableSubPageSize - length ||
        IsMmioAddress(address) || IsMmioAddress(frame)) [[unlikely]]
        return 0;
    const uintptr_t guardBias = g_fullReadablePageBias[address >> kPageShift];
    const uintptr_t frameBias = g_fullReadablePageBias[frame >> kPageShift];
    if (!guardBias || !frameBias ||
        RecompMod::g_executableWriteGuardPages[frame >> kWritableSubPageShift].load(
            std::memory_order_relaxed) != 0) [[unlikely]]
        return 0;
    // Guest mirrors share one host address. Both encoded biases include the same +1.
    if ((guardBias + address) - (frameBias + frame) < length) [[unlikely]]
        return 0;
    return static_cast<int8_t>(FlatRead8(address));
}

// Leave the final iteration to the translated loop for its register and flag results.
template <int Step>
inline void CopyByteLoopPrefix(uint32_t& src, uint32_t& dst, uint32_t& count) {
    static_assert(Step == 1 || Step == -1);
    if (count < 8 || count > kPageSize || GuestFlat::RequiresCheckedAccess()) return;

    const uint32_t from = Step == 1 ? src + 1 : src - count;
    const uint32_t to = Step == 1 ? dst + 1 : dst - count;
    // Restrict both ranges to cached RAM to exclude physical and uncached aliases.
    if ((from >> 29) != 4 || (to >> 29) != 4 ||
        (from & kPageMask) > kPageSize - count || (to & kPageMask) > kPageSize - count)
        return;
    if (Step == 1 ? (to > from && to - from < count) : (from > to && from - to < count))
        return;
    if (!g_fullReadablePageBias[from >> kPageShift] || !g_fullWritablePageBias[to >> kPageShift] ||
        AnyHeldPage(from, count) || AnyHeldPage(to, count))
        return;

    constexpr uint32_t skip = Step == 1 ? 0 : 1;
    const uint32_t prefix = count - 1;
    std::memmove(MKW_FLAT_GUEST_BASE + to + skip, MKW_FLAT_GUEST_BASE + from + skip, prefix);
    src += Step * prefix;
    dst += Step * prefix;
    count = 1;
}

MKW_MEMORY_NO_INLINE MKW_MEMORY_COLD inline void WriteZero32Slow(uint32_t alignedAddress) {
    // The host alias these writes use never traps.
    if (g_heldPages[alignedAddress >> kWritableSubPageShift] != 0)
        OpenHeldPages(alignedAddress, 32u, true);
    for (uint32_t offset = 0; offset < 32u; offset += 4u) {
        Memory::Write32(alignedAddress + offset, 0u);
    }
}

// Fast path for dcbz: masking to a 32-byte cache line guarantees the zeroed
// block cannot wrap 32-bit guest address space or cross a 4 KiB / 1 MiB page
// boundary. Requiring a mapped, non-executable-guarded coarse page preserves
// Memory::AccessViolation on unmapped addresses (matching memset_zero_32) while
// zeroing ordinary mapped guest RAM inline.
MKW_MEMORY_FORCE_INLINE void FlatZero32(uint32_t address) {
    const uint32_t aligned = address & ~31u;
    if (!GuestFlat::RequiresCheckedAccess()) [[likely]] {
        const uintptr_t encodedBias = g_fullWritablePageBias[aligned >> kPageShift];
        if (encodedBias != 0 && g_heldPages[aligned >> kWritableSubPageShift] == 0) [[likely]] {
            std::memset(reinterpret_cast<uint8_t*>((encodedBias - 1u) + aligned), 0, 32u);
            return;
        }
    }
    WriteZero32Slow(aligned);
}

// Check-free stores: emitted ONLY for addresses the translator proved at translate time are ordinary guest RAM (r1-relative stack slots, ~45%
// of flat stores), skipping the MMIO mask/compare that's pure overhead there. Still safe if that proof were ever wrong: the flat view maps
// 0xCC000000..0xCDFFFFFF PAGE_NOACCESS, so a stray MMIO store faults into the same handler and diagnostic as the checked path, just reported
// instead of dispatched inline. Never use these for an address the translator hasn't proven.

MKW_MEMORY_FORCE_INLINE void FlatWriteRam8(uint32_t address, uint8_t value) {
    FlatStore<uint8_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteRam16(uint32_t address, uint16_t value) {
    FlatStore<uint16_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteRam32(uint32_t address, uint32_t value) {
    FlatStore<uint32_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteRam64(uint32_t address, uint64_t value) {
    FlatStore<uint64_t>(address, value);
}


MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat32(uint32_t address, double value) {
    FlatStore<uint32_t>(address, ConvertPpcDoubleToSingleBits(value));
}
MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat32Native(uint32_t address, float value) {
    FlatStore<uint32_t>(address, PpcBitCastToU32Inline(value));
}

MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat32KnownSingle(uint32_t address, double value) {
    FlatStore<uint32_t>(address, ConvertPpcKnownSingleToSingleBits(value));
}

MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat32Shadow(uint32_t address, double value, float shadow) {
    FlatStore<uint32_t>(address, ConvertPpcShadowedSingleToSingleBits(value, shadow));
}

MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat64(uint32_t address, double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    FlatStore<uint64_t>(address, bits);
}

// Store-after-read family: emitted only for a store whose address expression is identical to
// that of an integer FlatRead* earlier in the same block, with nothing in between that can change
// it, and that load wrapped in FlatReadWitness. On the flat path a completed load proves the
// address is not MMIO: the window is no-access and the fault handler aborts on any MMIO read
// (guest_flat_memory.cpp). That makes FlatWriteNeedsPolicy(address) false, so the plain store
// below is exactly the arm FlatWrite* would take. Where a read proves nothing these are FlatWrite*
// itself: the checked path and macOS, whose mapping
// leaves the MMIO window as ordinary zeroed memory that reads without trapping.
//
// The witness keeps the compiler from deleting a load whose value is otherwise unused; without
// it a dead MMIO read would vanish and this store would fault instead of reaching Write*Slow.
#if defined(__APPLE__)
inline constexpr bool kFlatMmioReadsTrap = false;
#else
inline constexpr bool kFlatMmioReadsTrap = true;
#endif

template <typename T>
MKW_MEMORY_FORCE_INLINE void FlatReadWitness(T value) {
    __asm__ volatile("" : : "r"(value));
}

MKW_MEMORY_FORCE_INLINE void FlatWriteAfterRead8(uint32_t address, uint8_t value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWrite8(address, value); return; }
    FlatStore<uint8_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteAfterRead16(uint32_t address, uint16_t value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWrite16(address, value); return; }
    FlatStore<uint16_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteAfterRead32(uint32_t address, uint32_t value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWrite32(address, value); return; }
    FlatStore<uint32_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteAfterRead64(uint32_t address, uint64_t value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWrite64(address, value); return; }
    FlatStore<uint64_t>(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat32(uint32_t address, double value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWriteFloat32(address, value); return; }
    FlatStore<uint32_t>(address, ConvertPpcDoubleToSingleBits(value));
}
MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat32Native(uint32_t address, float value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWriteFloat32Native(address, value); return; }
    FlatWriteRamFloat32Native(address, value);
}

MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat32KnownSingle(uint32_t address, double value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) {
        FlatWriteFloat32KnownSingle(address, value);
        return;
    }
    FlatStore<uint32_t>(address, ConvertPpcKnownSingleToSingleBits(value));
}

MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat32Shadow(uint32_t address, double value, float shadow) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) {
        FlatWriteFloat32Shadow(address, value, shadow);
        return;
    }
    FlatStore<uint32_t>(address, ConvertPpcShadowedSingleToSingleBits(value, shadow));
}

MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat64(uint32_t address, double value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWriteFloat64(address, value); return; }
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    FlatStore<uint64_t>(address, bits);
}

// Displacement forms of the flat families above, emitted for a D-form address `base + D`. Each one
// is the plain helper applied to the 32-bit guest address base + D, with the same checks and slow
// paths. Where GuestFlat::kFlatFoldsDisplacement holds, the access itself goes to host base +
// zext(base) + sext(D) so D folds into the addressing mode (`movbe eax, [rbx + rsi + D]`) instead
// of costing a separate 32-bit add. That address differs from base + (base + D mod 2^32) only when
// base + D wraps, and then by exactly 4 GiB into one of the reservation's wrap aliases, which map
// the same storage, protections and fault handling as the guest block the wrapped address names
// (see guest_flat_memory.cpp). Every check keeps using the wrapped 32-bit address.
template <int32_t D>
MKW_MEMORY_FORCE_INLINE uint32_t FlatDispAddress(uint32_t base) {
    static_assert(D >= GuestFlat::kFlatMinDisplacement && D <= GuestFlat::kFlatMaxDisplacement,
                  "flat displacement helpers take a signed 16-bit D-form displacement");
    return base + static_cast<uint32_t>(D);
}

template <int32_t D>
MKW_MEMORY_FORCE_INLINE uint8_t* FlatDispHost(uint32_t base) {
    if constexpr (GuestFlat::kFlatFoldsDisplacement) {
        static_assert(D >= GuestFlat::kFlatMinDisplacement && D <= GuestFlat::kFlatMaxDisplacement);
        return MKW_FLAT_GUEST_BASE + static_cast<uintptr_t>(base) + static_cast<intptr_t>(D);
    } else {
        return MKW_FLAT_GUEST_BASE + FlatDispAddress<D>(base);
    }
}

template <typename T, int32_t D>
MKW_MEMORY_FORCE_INLINE T FlatLoadD(uint32_t base) {
    T value{};
    std::memcpy(&value, FlatDispHost<D>(base), sizeof(T));
    return MaybeByteSwap(value);
}

template <typename T, int32_t D>
MKW_MEMORY_FORCE_INLINE void FlatStoreD(uint32_t base, T value) {
    const T swapped = MaybeByteSwap(value);
    std::memcpy(FlatDispHost<D>(base), &swapped, sizeof(T));
}

// Recover the common base so displaced pairs can share the MMIO and wrap check.
template <int32_t D>
MKW_MEMORY_FORCE_INLINE uint8_t* ResolvePsqPairHostD(uint32_t address) {
    const uint32_t base = address - static_cast<uint32_t>(D);
    if (GuestFlat::RequiresCheckedAccess() || PsqPairWindowNeedsPolicy<D>(base)) [[unlikely]]
        return nullptr;
    return FlatDispHost<D>(base);
}

template <int32_t D> MKW_MEMORY_FORCE_INLINE uint8_t FlatRead8D(uint32_t base) {
    if (GuestFlat::RequiresCheckedAccess()) return Memory::Read8(FlatDispAddress<D>(base));
    return FlatLoadD<uint8_t, D>(base);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE uint16_t FlatRead16D(uint32_t base) {
    if (GuestFlat::RequiresCheckedAccess()) return Memory::Read16(FlatDispAddress<D>(base));
    return FlatLoadD<uint16_t, D>(base);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE uint32_t FlatRead32D(uint32_t base) {
    if (GuestFlat::RequiresCheckedAccess()) return Memory::Read32(FlatDispAddress<D>(base));
    return FlatLoadD<uint32_t, D>(base);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE double FlatReadFloat32D(uint32_t base) {
    return PpcWidenSingleBitsInline(FlatRead32D<D>(base));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE double FlatReadFloat32D(uint32_t base, float& shadow) {
    return PpcWidenSingleBitsInline(FlatRead32D<D>(base), shadow);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE double FlatReadFloat64D(uint32_t base) {
    const uint64_t bits = GuestFlat::RequiresCheckedAccess()
        ? Memory::Read64(FlatDispAddress<D>(base)) : FlatLoadD<uint64_t, D>(base);
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWrite8D(uint32_t base, uint8_t value) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWrite8>(FlatDispAddress<D>(base), value);
    FlatStoreD<uint8_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWrite16D(uint32_t base, uint16_t value) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWrite16>(FlatDispAddress<D>(base), value);
    FlatStoreD<uint16_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWrite32D(uint32_t base, uint32_t value) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWrite32>(FlatDispAddress<D>(base), value);
    FlatStoreD<uint32_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWrite64D(uint32_t base, uint64_t value) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWrite64>(FlatDispAddress<D>(base), value);
    FlatStoreD<uint64_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteFloat32D(uint32_t base, double value) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWriteFloat32>(FlatDispAddress<D>(base), value);
    FlatStoreD<uint32_t, D>(base, ConvertPpcDoubleToSingleBits(value));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteFloat32NativeD(uint32_t base, float value) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWriteFloat32Native>(FlatDispAddress<D>(base), value);
    FlatStoreD<uint32_t, D>(base, PpcBitCastToU32Inline(value));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteFloat32KnownSingleD(uint32_t base, double value) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWriteFloat32KnownSingle>(FlatDispAddress<D>(base), value);
    FlatStoreD<uint32_t, D>(base, ConvertPpcKnownSingleToSingleBits(value));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteFloat32ShadowD(uint32_t base, double value, float shadow) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWriteFloat32Shadow>(FlatDispAddress<D>(base), value, shadow);
    FlatStoreD<uint32_t, D>(base, ConvertPpcShadowedSingleToSingleBits(value, shadow));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteFloat64D(uint32_t base, double value) {
    if (GuestFlat::RequiresCheckedAccess() || FlatDispMayWriteMmio(base)) [[unlikely]]
        return ColdWrite<FlatWriteFloat64>(FlatDispAddress<D>(base), value);
    FlatStoreD<uint64_t, D>(base, PpcBitCastToU64Inline(value));
}

// Proven-RAM forms; same contract as FlatWriteRam*.
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRam8D(uint32_t base, uint8_t value) {
    FlatStoreD<uint8_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRam16D(uint32_t base, uint16_t value) {
    FlatStoreD<uint16_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRam32D(uint32_t base, uint32_t value) {
    FlatStoreD<uint32_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRam64D(uint32_t base, uint64_t value) {
    FlatStoreD<uint64_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat32D(uint32_t base, double value) {
    FlatStoreD<uint32_t, D>(base, ConvertPpcDoubleToSingleBits(value));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat32NativeD(uint32_t base, float value) {
    FlatStoreD<uint32_t, D>(base, PpcBitCastToU32Inline(value));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat32KnownSingleD(uint32_t base, double value) {
    FlatStoreD<uint32_t, D>(base, ConvertPpcKnownSingleToSingleBits(value));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat32ShadowD(uint32_t base, double value, float shadow) {
    FlatStoreD<uint32_t, D>(base, ConvertPpcShadowedSingleToSingleBits(value, shadow));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteRamFloat64D(uint32_t base, double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    FlatStoreD<uint64_t, D>(base, bits);
}

// Store-after-read forms; same contract as FlatWriteAfterRead*. The witness load used the same
// D-form address, so it touched the same host bytes this store does.
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterRead8D(uint32_t base, uint8_t value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWrite8D<D>(base, value); return; }
    FlatStoreD<uint8_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterRead16D(uint32_t base, uint16_t value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWrite16D<D>(base, value); return; }
    FlatStoreD<uint16_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterRead32D(uint32_t base, uint32_t value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWrite32D<D>(base, value); return; }
    FlatStoreD<uint32_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterRead64D(uint32_t base, uint64_t value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWrite64D<D>(base, value); return; }
    FlatStoreD<uint64_t, D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat32D(uint32_t base, double value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWriteFloat32D<D>(base, value); return; }
    FlatStoreD<uint32_t, D>(base, ConvertPpcDoubleToSingleBits(value));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat32NativeD(uint32_t base, float value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWriteFloat32NativeD<D>(base, value); return; }
    FlatWriteRamFloat32NativeD<D>(base, value);
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat32KnownSingleD(uint32_t base, double value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) {
        FlatWriteFloat32KnownSingleD<D>(base, value);
        return;
    }
    FlatStoreD<uint32_t, D>(base, ConvertPpcKnownSingleToSingleBits(value));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat32ShadowD(uint32_t base, double value, float shadow) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) {
        FlatWriteFloat32ShadowD<D>(base, value, shadow);
        return;
    }
    FlatStoreD<uint32_t, D>(base, ConvertPpcShadowedSingleToSingleBits(value, shadow));
}
template <int32_t D> MKW_MEMORY_FORCE_INLINE void FlatWriteAfterReadFloat64D(uint32_t base, double value) {
    if (!kFlatMmioReadsTrap || GuestFlat::RequiresCheckedAccess()) { FlatWriteFloat64D<D>(base, value); return; }
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    FlatStoreD<uint64_t, D>(base, bits);
}

} // namespace MemoryInline

#undef MKW_MEMORY_FORCE_INLINE
#undef MKW_MEMORY_NO_INLINE
#undef MKW_MEMORY_COLD

inline uint8_t Memory::Read8(uint32_t addr) {
    uint8_t value = 0;
    if (!MemoryInline::TryReadGuestScalar(addr, value)) [[unlikely]]
        return MemoryInline::Read8Slow(addr);
    return value;
}

inline uint16_t Memory::Read16(uint32_t addr) {
    uint16_t value = 0;
    if (!MemoryInline::TryReadGuestScalar(addr, value)) [[unlikely]]
        return MemoryInline::Read16Slow(addr);
    return value;
}

inline uint32_t Memory::Read32(uint32_t addr) {
    uint32_t value = 0;
    if (!MemoryInline::TryReadGuestScalar(addr, value)) [[unlikely]]
        return MemoryInline::Read32Slow(addr);
    return value;
}

inline uint64_t Memory::Read64(uint32_t addr) {
    uint64_t value = 0;
    if (!MemoryInline::TryReadGuestScalar(addr, value)) [[unlikely]]
        return MemoryInline::Read64Slow(addr);
    return value;
}

inline float Memory::ReadFloat32(uint32_t addr) {
    uint32_t bits = 0;
    if (!MemoryInline::TryReadGuestScalar(addr, bits)) [[unlikely]]
        return MemoryInline::ReadFloat32Slow(addr);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline double Memory::ReadFloat64(uint32_t addr) {
    uint64_t bits = 0;
    if (!MemoryInline::TryReadGuestScalar(addr, bits)) [[unlikely]]
        return MemoryInline::ReadFloat64Slow(addr);
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// Only the coarse tier is inline; see TryWriteGuestScalarCoarse.
inline void Memory::Write8(uint32_t addr, uint8_t val) {
    if (!MemoryInline::TryWriteGuestScalarCoarse(addr, val)) [[unlikely]]
        MemoryInline::WriteGuestScalarOutlined(addr, val);
}

inline void Memory::Write16(uint32_t addr, uint16_t val) {
    if (!MemoryInline::TryWriteGuestScalarCoarse(addr, val)) [[unlikely]]
        MemoryInline::WriteGuestScalarOutlined(addr, val);
}

inline void Memory::Write32(uint32_t addr, uint32_t val) {
    if (!MemoryInline::TryWriteGuestScalarCoarse(addr, val)) [[unlikely]]
        MemoryInline::WriteGuestScalarOutlined(addr, val);
}

inline void Memory::Write64(uint32_t addr, uint64_t val) {
    if (!MemoryInline::TryWriteGuestScalarCoarse(addr, val)) [[unlikely]]
        MemoryInline::WriteGuestScalarOutlined(addr, val);
}

inline void Memory::WriteFloat32(uint32_t addr, double val) {
    if (!MemoryInline::TryWriteGuestScalarCoarse(addr, MemoryInline::ConvertPpcDoubleToSingleBits(val)))
        [[unlikely]] MemoryInline::WriteGuestFloat32Outlined(addr, val);
}

inline void Memory::WriteFloat64(uint32_t addr, double val) {
    uint64_t bits = 0;
    std::memcpy(&bits, &val, sizeof(bits));
    if (!MemoryInline::TryWriteGuestScalarCoarse(addr, bits)) [[unlikely]]
        MemoryInline::WriteGuestFloat64Outlined(addr, val);
}
