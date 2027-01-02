#pragma once

#include "guest_abi/cpu_context.h"
#include "guest_abi/exec_guard.h"
#include "guest_abi/guest_symbols.h"
#include "guest_callback_state.h"
#include "isa/ppc_isa_config.h"
#include "isa/ppc_isa_cr.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace RuntimeCrash {
[[noreturn]] void FatalMissingGuestTarget(uint32_t target, struct CpuContext* cpu) noexcept;
} // namespace RuntimeCrash

class IndirectDispatchSite;
inline void InvokeIndirectCpu(uint32_t target, CpuContext* ctx, IndirectDispatchSite* site = nullptr);

uint32_t FilterScnRendererPathMaskOption(uint32_t pathMask) noexcept;

// Some game-facing runtime options alter arguments at well-defined ABI
// boundaries. Keep this independent of the dispatch mechanism: generated
// static calls deliberately bypass InvokeDirectCpu for performance.
// (used for the path mask filtering in ScnRenderer::createPath, which leaves
// out the post-processing the game's folder or the user disabled)
// The raw dispatch table leaves these targets out, so an indirect call to one
// always reaches InvokeIndirectCpuSlow, which applies the options; the fast
// path every other indirect call takes never tests for them.
inline bool HasRuntimeCallOptions(uint32_t target) {
    return target == GUEST_ADDRESS(EGG::ScnRenderer::CreatePath) && IsGuestSymbolKnown(target);
}

inline void ApplyRuntimeCallOptions(uint32_t target, CpuContext* ctx) {
    if (HasRuntimeCallOptions(target)) {
        // ScnRenderer::createPath receives the post-processing path mask in r4.
        ctx->gpr[4] = FilterScnRendererPathMaskOption(ctx->gpr[4]);
    }
}

// Persistent per-thread CPU context used across translated function calls.
CpuContext& GetPersistentCpuContext();

enum class FunctionKind : uint8_t {
    BaseTranslated = 0,
    ModTranslated = 1,
    Native = 2,
};

inline constexpr uint32_t kPpcAllNonvolatileFprMask = 0xffffc000u;
inline constexpr uint32_t kBaseTranslatedFunctionPriority = 0;
inline constexpr uint32_t kModTranslatedFunctionPriorityBase = 100;
inline constexpr uint32_t kNativeFunctionPriority = 10000;

struct TranslatedFunctionInfo {
    uint32_t address = 0;
    const char* name = "";
    uint64_t moduleId = 0;
    uint32_t priority = 0;
    uint32_t nonvolatileFprWriteMask = kPpcAllNonvolatileFprMask;
    void* entryPoint = nullptr; // Raw typed function pointer for indirect-call resolution
    void (*rawCpuInvoker)(CpuContext*) = nullptr;
    bool mustRemainDynamicallyDispatchable = true;
    FunctionKind kind = FunctionKind::BaseTranslated;
};

// A translated function body (see MKW_TRANSLATED_BODY_CALL). Clang compiles every call through
// this type for the body's convention, so a Win64 host caller saves its own XMM6-XMM15, RSI and
// RDI around the call and a translated caller saves nothing.
using MkwTranslatedBodyEntry = void (MKW_TRANSLATED_BODY_CALL*)(CpuContext*);

#define MKW_DECLARE_TRANSLATED_BODY(symbol) \
    extern "C" MKW_TRANSLATED_BODY_CALL void MKW_TRANSLATED_BODY(symbol)(CpuContext* ctx)

#if MKW_TRANSLATED_BODY_IS_DISTINCT
// The one Win64 frame that saves XMM6-XMM15, RSI and RDI for a caller entering a System V body.
// Each public symbol tail calls into it, so a function's Win64 entry costs a few bytes of code.
MKW_PPC_NO_INLINE inline void MkwEnterTranslatedBody(CpuContext* ctx, MkwTranslatedBodyEntry body) {
    body(ctx);
}
// Defines the Win64 public symbol for a translated body defined in the same translation unit.
#define MKW_TRANSLATED_ENTRY(symbol)                                                        \
    MKW_DECLARE_TRANSLATED_BODY(symbol);                                                     \
    extern "C" void symbol(CpuContext* ctx) {                                                \
        MkwEnterTranslatedBody(ctx, &MKW_TRANSLATED_BODY(symbol));                           \
    }
#define MKW_TRANSLATED_BODY_POINTER(symbol) (&MKW_TRANSLATED_BODY(symbol))
#else
#define MKW_TRANSLATED_ENTRY(symbol)
#define MKW_TRANSLATED_BODY_POINTER(symbol) nullptr
#endif

struct RawDispatchRecord {
    uint32_t address = 0;
    void (*entry)(CpuContext*) = nullptr;
    uint32_t nonvolatileFprWriteMask = kPpcAllNonvolatileFprMask;
    bool preserveNonvolatileGprs = false;
    // The translated body behind entry, when the generated table knows it. Calling it skips the
    // shared Win64 entry frame. Always null where the body is the public symbol itself.
    MkwTranslatedBodyEntry body = nullptr;
    // The direct table can call this wrapper without a dynamic FPR guard.
    MkwTranslatedBodyEntry guardedBody = nullptr;
};

MKW_PPC_FORCE_INLINE void InvokeRawDispatchRecord(const RawDispatchRecord* record, CpuContext* cpu) {
#if MKW_TRANSLATED_BODY_IS_DISTINCT
    if (record->body != nullptr) {
        record->body(cpu);
        return;
    }
#endif
    record->entry(cpu);
}

// Translator-owned indirect dispatch is split by the high address byte and
// then by 4 KiB guest pages. Each populated segment stores only the contiguous
// page range that contains verified function entry points. The final search is
// bounded to at most the 1024 aligned instruction addresses in one guest page.
struct StaticIndirectDispatchPage {
    uint32_t firstEntry = 0;
    uint16_t entryCount = 0;
    // Explicit tail padding to an 8-byte stride. The emitter writes it as a
    // literal third initializer, so it is part of the generated-data contract.
    uint16_t reserved = 0;
};

struct StaticIndirectDispatchSegment {
    const StaticIndirectDispatchPage* pages = nullptr;
    uint16_t firstPage = 0;
    uint16_t pageCount = 0;
};

struct StaticIndirectDispatchTable {
    const char* profileName = nullptr;
    const StaticIndirectDispatchSegment* segments = nullptr; // Exactly 256 high-byte segments.
    const RawDispatchRecord* entries = nullptr;
    size_t entryCount = 0;
    bool summaryOverflowClear = false; // the translated code assumes XER.SO is never set
};

inline const RawDispatchRecord* FindStaticIndirectDispatchEntry(
    const StaticIndirectDispatchTable* table,
    uint32_t address) noexcept {
    if (!table || !table->segments || !table->entries || table->entryCount == 0) {
        return nullptr;
    }

    const auto& segment = table->segments[address >> 24];
    const uint32_t pageNumber = (address >> 12) & 0x0FFFu;
    if (!segment.pages || pageNumber < segment.firstPage) {
        return nullptr;
    }
    const uint32_t relativePage = pageNumber - segment.firstPage;
    if (relativePage >= segment.pageCount) {
        return nullptr;
    }

    const auto& page = segment.pages[relativePage];
    const size_t first = page.firstEntry;
    const size_t count = page.entryCount;
    if (first > table->entryCount || count > table->entryCount - first) {
        return nullptr;
    }

    size_t lower = first;
    size_t upper = first + count;
    while (lower < upper) {
        const size_t middle = lower + (upper - lower) / 2;
        const uint32_t candidate = table->entries[middle].address;
        if (candidate < address) {
            lower = middle + 1;
        } else {
            upper = middle;
        }
    }
    return lower < first + count && table->entries[lower].address == address
        ? &table->entries[lower]
        : nullptr;
}

void RegisterStaticIndirectDispatchTable(const StaticIndirectDispatchTable* table);

class StaticIndirectDispatchTableRegistrar {
public:
    explicit StaticIndirectDispatchTableRegistrar(const StaticIndirectDispatchTable* table) {
        RegisterStaticIndirectDispatchTable(table);
    }
};

inline unsigned PpcLowestSetBitIndex(uint32_t value) noexcept {
    return static_cast<unsigned>(__builtin_ctz(value));
}

class PpcNonvolatileFprGuard {
public:
    explicit PpcNonvolatileFprGuard(CpuContext* cpu, uint32_t mask = kPpcAllNonvolatileFprMask) noexcept
        : cpu_(cpu), mask_(mask & kPpcAllNonvolatileFprMask) {
        if (!cpu_ || mask_ == 0) {
            return;
        }
        // Keep the conservative native guard a fixed-size copy.
        if (mask_ == kPpcAllNonvolatileFprMask) {
            std::memcpy(saved_.data(), cpu_->fpr + 14, saved_.size() * sizeof(PPC_FPR));
            return;
        }
        // Other contiguous masks use one copy of the selected run.
        const uint32_t lowest = mask_ & (0u - mask_);
        const uint32_t aboveRun = mask_ + lowest;
        if ((aboveRun & (aboveRun - 1u)) == 0u) {
            const unsigned first = PpcLowestSetBitIndex(mask_);
            const unsigned end = aboveRun == 0u ? 32u : PpcLowestSetBitIndex(aboveRun);
            firstSlot_ = static_cast<uint8_t>(first - 14u);
            slotCount_ = static_cast<uint8_t>(end - first);
            std::memcpy(saved_.data(), cpu_->fpr + first, slotCount_ * sizeof(PPC_FPR));
            return;
        }
        for (size_t i = 0; i < saved_.size(); ++i) {
            if ((mask_ & (1u << (14 + i))) == 0) {
                continue;
            }
            saved_[i] = cpu_->fpr[14 + i];
        }
    }

    ~PpcNonvolatileFprGuard() noexcept {
        if (!cpu_ || mask_ == 0) {
            return;
        }
        if (mask_ == kPpcAllNonvolatileFprMask) {
            std::memcpy(cpu_->fpr + 14, saved_.data(), saved_.size() * sizeof(PPC_FPR));
            return;
        }
        if (slotCount_ != 0) {
            const unsigned first = 14u + firstSlot_;
            std::memcpy(cpu_->fpr + first, saved_.data(), slotCount_ * sizeof(PPC_FPR));
            return;
        }
        for (size_t i = 0; i < saved_.size(); ++i) {
            if ((mask_ & (1u << (14 + i))) == 0) {
                continue;
            }
            cpu_->fpr[14 + i] = saved_[i];
        }
    }

    PpcNonvolatileFprGuard(const PpcNonvolatileFprGuard&) = delete;
    PpcNonvolatileFprGuard& operator=(const PpcNonvolatileFprGuard&) = delete;

private:
    CpuContext* cpu_ = nullptr;
    uint32_t mask_ = 0;
    // Partial contiguous masks fill these fields. Sparse masks use the per-bit loop.
    uint8_t firstSlot_ = 0;
    uint8_t slotCount_ = 0;
    // Every element selected by mask_ is written before it is read. Leaving the
    // remaining slots uninitialized avoids zero-filling all 18 values around a
    // call that may preserve only one or two architectural FPRs.
    std::array<PPC_FPR, 18> saved_;
};

// PpcNonvolatileFprGuard for a mask known at compile time, used by statically lowered calls
// (MKW_STATIC_TRANSLATED_GUARDED_CALL). Saves and restores exactly the registers in Mask, the
// same set the dynamic guard selects, as straight-line code with no run or bit tests at run time.
template <uint32_t Mask>
class PpcFixedNonvolatileFprGuard {
    static constexpr uint32_t kMask = Mask & kPpcAllNonvolatileFprMask;
    static_assert(kMask != 0, "a fixed FPR guard needs at least one nonvolatile FPR");

public:
    explicit PpcFixedNonvolatileFprGuard(CpuContext* cpu) noexcept : cpu_(cpu) {
        for (unsigned i = 0; i < 18; ++i) {
            if ((kMask & (1u << (14u + i))) != 0) {
                saved_[i] = cpu_->fpr[14u + i];
            }
        }
    }

    ~PpcFixedNonvolatileFprGuard() noexcept {
        for (unsigned i = 0; i < 18; ++i) {
            if ((kMask & (1u << (14u + i))) != 0) {
                cpu_->fpr[14u + i] = saved_[i];
            }
        }
    }

    PpcFixedNonvolatileFprGuard(const PpcFixedNonvolatileFprGuard&) = delete;
    PpcFixedNonvolatileFprGuard& operator=(const PpcFixedNonvolatileFprGuard&) = delete;

private:
    CpuContext* cpu_;
    // Only the slots selected by kMask are written and read.
    PPC_FPR saved_[18];
};

template <uint32_t Mask, MkwTranslatedBodyEntry Body>
MKW_TRANSLATED_BODY_CALL void InvokeFprGuardedBody(CpuContext* cpu) {
    PpcFixedNonvolatileFprGuard<Mask> guard(cpu);
    Body(cpu);
}

#define MKW_GUARDED_INDIRECT_RECORD(address, symbol, mask)                                  \
    {address, &symbol, mask, false, MKW_TRANSLATED_BODY_POINTER(symbol),                    \
     &InvokeFprGuardedBody<mask, &MKW_TRANSLATED_BODY(symbol)>}

class PpcNonvolatileGprGuard {
public:
    explicit PpcNonvolatileGprGuard(CpuContext* cpu, bool enabled = true) noexcept
        : cpu_(enabled ? cpu : nullptr) {
        if (!cpu_) {
            return;
        }
        std::memcpy(saved_.data(), cpu_->gpr + 14, saved_.size() * sizeof(uint32_t));
    }

    ~PpcNonvolatileGprGuard() noexcept {
        if (!cpu_) {
            return;
        }
        std::memcpy(cpu_->gpr + 14, saved_.data(), saved_.size() * sizeof(uint32_t));
    }

    PpcNonvolatileGprGuard(const PpcNonvolatileGprGuard&) = delete;
    PpcNonvolatileGprGuard& operator=(const PpcNonvolatileGprGuard&) = delete;

private:
    CpuContext* cpu_ = nullptr;
    // Left uninitialized: enabled writes all 18 slots before reading them, disabled reads none,
    // so skipping the zero-fill saves 72 bytes of stack work on the common disabled hot path.
    std::array<uint32_t, 18> saved_;
};

// OSLoadContext models rfi-style context restoration and intentionally replaces
// the full guest register file instead of returning like a normal ABI call. It
// can never be guarded.
inline bool ShouldPreserveNonvolatileGprsForRawCpuCall(const TranslatedFunctionInfo* info) noexcept {
    return info->kind == FunctionKind::Native && info->address != GUEST_ADDRESS(OSLoadContext);
}

inline uint32_t NonvolatileFprGuardMaskFor(const TranslatedFunctionInfo* info) noexcept {
    if (!info || info->nonvolatileFprWriteMask == 0) {
        return 0;
    }
    return info->nonvolatileFprWriteMask & kPpcAllNonvolatileFprMask;
}

template <uint32_t Target>
struct KnownTranslatedCpuCall {
    static constexpr bool kAvailable = false;
    static constexpr uint32_t kNonvolatileFprWriteMask = kPpcAllNonvolatileFprMask;
    static constexpr bool kMustRemainDynamicallyDispatchable = true;
    static constexpr void (*Entry)(CpuContext*) = nullptr;
};

// Translator-emitted trait specializations, one macro shared by every generated shard.
// `addr` is the 8-digit hex entry point, `winner` the resolved symbol (mods/Retro Rewind can
// publish their own name). A specialization only exists for a single statically bound winner,
// so overridable/dynamically-dispatchable are hardcoded here rather than passed in.
#define MKW_TRANSLATED_TRAIT(addr, winner, nonvolatile_fpr_write_mask)                    \
    extern "C" void winner(CpuContext* ctx);                                              \
    template <>                                                                           \
    struct KnownTranslatedCpuCall<0x##addr##u> {                                          \
        static constexpr bool kAvailable = true;                                          \
        static constexpr uint32_t kNonvolatileFprWriteMask = nonvolatile_fpr_write_mask;  \
        static constexpr bool kMustRemainDynamicallyDispatchable = false;                 \
        static constexpr void (*Entry)(CpuContext*) = &winner;                            \
    }

// The same trait for a winner the translator emitted, called through its body directly.
#define MKW_TRANSLATED_BODY_TRAIT(addr, winner, nonvolatile_fpr_write_mask)               \
    MKW_DECLARE_TRANSLATED_BODY(winner);                                                  \
    template <>                                                                           \
    struct KnownTranslatedCpuCall<0x##addr##u> {                                          \
        static constexpr bool kAvailable = true;                                          \
        static constexpr uint32_t kNonvolatileFprWriteMask = nonvolatile_fpr_write_mask;  \
        static constexpr bool kMustRemainDynamicallyDispatchable = false;                 \
        static constexpr MkwTranslatedBodyEntry Entry = &MKW_TRANSLATED_BODY(winner);     \
    }

template <uint32_t Target>
struct KnownNativeCpuCall {
    static constexpr bool kAvailable = false;
    static constexpr uint32_t kNonvolatileFprWriteMask = kPpcAllNonvolatileFprMask;
    static constexpr void (*Entry)(CpuContext*) = nullptr;
};

template <uint32_t Target>
struct KnownTypedNativeCpuCall {
    static constexpr bool kAvailable = false;
};

template <typename T, typename = void>
struct IsPureTypedNativeCpuCall : std::false_type {};
template <typename T>
struct IsPureTypedNativeCpuCall<T, std::void_t<decltype(T::kPure)>> : std::bool_constant<T::kPure> {};

template <typename T, typename = void>
struct SetsGuestInterrupts : std::false_type {};
template <typename T>
struct SetsGuestInterrupts<T, std::void_t<decltype(T::kSetsInterrupts)>> : std::bool_constant<T::kSetsInterrupts> {};

#include "guest_abi/native_cpu_calls.inc"

// Only the same pure native that wins InvokeDirectCpu may bypass CpuContext.
template <uint32_t Target, typename... Args>
inline bool TryInvokeResidentNativeCpu(uint32_t* result, Args... args) {
    using Native = KnownTypedNativeCpuCall<Target>;
    if constexpr (!KnownNativeCpuCall<Target>::kAvailable && IsPureTypedNativeCpuCall<Native>::value) {
        if (HasRuntimeCallOptions(Target)) return false;
        // a completion borrows the guest stack, so the caller has to flush r1 first.
        if constexpr (SetsGuestInterrupts<Native>::value) {
            if (GuestCallbacks::InterruptServiceDue()) return false;
        }
        if constexpr (!std::is_invocable_v<decltype(Native::Entry), Args...>) {
            return false;
        } else if constexpr (std::is_void_v<decltype(Native::Entry(args...))>) {
            if (result != nullptr) return false;
            Native::Entry(args...);
        } else {
            if (result == nullptr) return false;
            *result = static_cast<uint32_t>(Native::Entry(args...));
        }
        return true;
    }
    return false;
}

// Direct-mapped thread-local memo in front of the registry lookup for targets without a raw
// dispatch record; a miss just re-runs the lookup. 512 entries (12 KiB) covers the per-frame indirect
// working set while staying L1/L2 resident, unlike 4096 which would thrash L2. Must stay a
// power of two, the index masks with (size - 1).
inline constexpr size_t kIndirectDispatchCacheEntries = 512;

// Namespace-scope `inline thread_local`, not function-local `static thread_local`, to avoid a
// thread-static init epoch check on every bctrl (same as g_currentCpuContext in guest_abi/cpu_context.h).
struct IndirectResolvedDispatchMemoEntry {
    bool valid;
    uint32_t address;
    const TranslatedFunctionInfo* info;
};
inline thread_local IndirectResolvedDispatchMemoEntry
    g_indirectResolvedDispatchMemo[kIndirectDispatchCacheEntries]{};

// Every raw dispatch record in one open-addressed table, built by Finalize and shared by all
// threads. Kept at most half full, so a lookup almost always reads a single slot, and unlike a
// per-thread memo it never misses into the generated table's page search.
struct RawDispatchHashSlot {
    uint32_t address;
    const RawDispatchRecord* record; // nullptr = empty
};

struct RawDispatchHashTable {
    const RawDispatchHashSlot* slots;
    uint32_t mask;  // slot count - 1
    uint32_t shift; // 32 - log2(slot count); Fibonacci hashing keeps the product's top bits
};

MKW_PPC_FORCE_INLINE uint32_t RawDispatchHashIndex(const RawDispatchHashTable& table, uint32_t address) {
    return ((address >> 2) * 2654435761u) >> table.shift;
}

// A direct entry must perform every guard required by the winning record.
MKW_PPC_FORCE_INLINE MkwTranslatedBodyEntry DirectIndirectDispatchEntryOf(const RawDispatchRecord& record) noexcept {
    if (!record.entry || record.preserveNonvolatileGprs) {
        return nullptr;
    }
    if (record.nonvolatileFprWriteMask != 0) {
        return record.guardedBody;
    }
#if MKW_TRANSLATED_BODY_IS_DISTINCT
    return record.body;
#else
    return record.entry;
#endif
}

// Direct-mapped front of the raw dispatch hash, built by Finalize from the hash's winners. Slot i
// covers the guest address base + 4 * i and holds the offset from anchor of that record's
// DirectIndirectDispatchEntryOf, or 0 when the address has no record with such an
// entry. Rotating (address - base) right by 2 puts an unaligned address's low bits on top, so it
// lands past span and misses like any address outside [base, base + 4 * span).
MKW_PPC_FORCE_INLINE uint32_t LookupDirectIndirectDispatchOffset(
    uint32_t address, uint32_t base, uint32_t span, const uint32_t* slots) noexcept {
    const uint32_t delta = address - base;
    const uint32_t index = (delta >> 2) | (delta << 30);
    return index < span ? slots[index] : 0u;
}

MKW_PPC_FORCE_INLINE MkwTranslatedBodyEntry DirectIndirectDispatchEntryAt(uintptr_t anchor, uint32_t offset) noexcept {
    return reinterpret_cast<MkwTranslatedBodyEntry>(anchor + offset);
}

struct DirectIndirectDispatchTable {
    uint32_t base = 0;
    uint32_t span = 0; // 0 = empty, every lookup misses
    const uint32_t* slots = nullptr;
    uintptr_t anchor = 0;
};

inline MkwTranslatedBodyEntry FindDirectIndirectDispatchEntry(const DirectIndirectDispatchTable& table,
                                                              uint32_t address) noexcept {
    const uint32_t offset = LookupDirectIndirectDispatchOffset(address, table.base, table.span, table.slots);
    return offset != 0 ? DirectIndirectDispatchEntryAt(table.anchor, offset) : nullptr;
}

class TranslatedFunctionRegistry {
public:
    static void Register(TranslatedFunctionInfo info);
    // registers a hand-written function at every copy of its symbol; does nothing without one.
    static void RegisterSymbol(TranslatedFunctionInfo info);
    static void Finalize();
    static inline bool IsLookupPublished() noexcept {
        return lookupPublished_.load(std::memory_order_acquire);
    }
    static inline const TranslatedFunctionInfo* FindByAddressPtr(uint32_t address) {
        if (!lookupPublished_.load(std::memory_order_acquire)) {
            return FindByAddressPtrSlow(address);
        }

        auto& cached = g_indirectResolvedDispatchMemo[
            ((address >> 2) * 2654435761u) & (kIndirectDispatchCacheEntries - 1)];
        if (cached.valid && cached.address == address) {
            return cached.info;
        }

        const auto* info = FindByAddressPtrSlow(address);
        cached = {true, address, info};
        return info;
    }

    // nullptr before Finalize, like the publication flag this replaced.
    static MKW_PPC_FORCE_INLINE const RawDispatchRecord* FindRawByAddressPtr(uint32_t address) {
        const RawDispatchHashTable* table = rawDispatchTable_.load(std::memory_order_acquire);
        if (table == nullptr) {
            return nullptr;
        }
        for (uint32_t index = RawDispatchHashIndex(*table, address);; index = (index + 1) & table->mask) {
            const RawDispatchHashSlot& slot = table->slots[index];
            if (slot.record == nullptr || slot.address == address) {
                return slot.record;
            }
        }
    }

    // The slot of address in the direct table: the offset of the entry the indirect fast path
    // calls, or 0 for every address whose FindRawByAddressPtr record is missing, has no direct entry or is not
    // representable in the table. Always 0 before Finalize.
    static MKW_PPC_FORCE_INLINE uint32_t FindDirectIndirectOffset(uint32_t address) noexcept {
        // span is published last with release, so acquiring it makes base and slots visible.
        const uint32_t span = directSpan_.load(std::memory_order_acquire);
        return LookupDirectIndirectDispatchOffset(address,
                                                  directBase_.load(std::memory_order_relaxed),
                                                  span,
                                                  directSlots_.load(std::memory_order_relaxed));
    }

    // The entry behind a non-zero FindDirectIndirectOffset result.
    static MKW_PPC_FORCE_INLINE MkwTranslatedBodyEntry DirectIndirectEntryAt(uint32_t offset) noexcept {
        return DirectIndirectDispatchEntryAt(directAnchor_.load(std::memory_order_relaxed), offset);
    }

private:
    static const TranslatedFunctionInfo* FindByAddressPtrSlow(uint32_t address);
    static void BuildRawDispatchTableLocked();

    // Finalize publishes immutable registry, generated-table, and dynamic raw
    // dispatch storage. Header-inlined cache hits are enabled only after that
    // release publication, so a pre-finalization miss can never poison them.
    inline static std::atomic_bool lookupPublished_{false};
    inline static std::atomic<const RawDispatchHashTable*> rawDispatchTable_{nullptr};
    // The published DirectIndirectDispatchTable, as separate words so a lookup needs no pointer
    // chase. Written once by Finalize; directSpan_ stays 0 until the rest is in place.
    inline static std::atomic<uint32_t> directSpan_{0};
    inline static std::atomic<uint32_t> directBase_{0};
    inline static std::atomic<const uint32_t*> directSlots_{nullptr};
    inline static std::atomic<uintptr_t> directAnchor_{0};
};

// Cold, profile-owned registration data is emitted in compact table shards.
// Keeping it out of generated function bodies avoids one static constructor
// per translated function.
struct BulkTranslatedFunctionRecord {
    uint32_t address;
    const char* name;
    void (*entry)(CpuContext*);
    FunctionKind kind;
    bool preservesNonvolatileFprs;
    uint32_t nonvolatileFprWriteMask;
    uint32_t priority;
    uint64_t moduleId;
    bool mustRemainDynamicallyDispatchable;
    // The translated body behind entry, where it is a separate symbol. Registered as the host
    // address of the function so a host PC inside the body resolves to this function.
    MkwTranslatedBodyEntry body = nullptr;
};

void RegisterBulkTranslatedFunctions(const BulkTranslatedFunctionRecord* records, size_t count);

class BulkTranslatedFunctionRegistrar {
public:
    BulkTranslatedFunctionRegistrar(const BulkTranslatedFunctionRecord* records, size_t count) {
        RegisterBulkTranslatedFunctions(records, count);
    }
};

MKW_PPC_FORCE_INLINE bool TryDispatchResolvedCpuTarget(const TranslatedFunctionInfo* info, CpuContext* cpu) {
    if (!info || !info->rawCpuInvoker) {
        return false;
    }

    RecompMod::ScopedTranslatedExecutionAddress translatedExecution(info->address);
    PpcNonvolatileFprGuard fprGuard(cpu, NonvolatileFprGuardMaskFor(info));
    PpcNonvolatileGprGuard gprGuard(cpu, ShouldPreserveNonvolatileGprsForRawCpuCall(info));
    if (TryGetCpuContext() != cpu) {
        CpuContextScope scope(cpu);
        info->rawCpuInvoker(cpu);
        return true;
    }
    info->rawCpuInvoker(cpu);
    return true;
}

inline bool TryDispatchRawCpuTarget(const RawDispatchRecord* record, CpuContext* cpu) {
    if (!record || !record->entry) {
        return false;
    }
    RecompMod::ScopedTranslatedExecutionAddress translatedExecution(record->address);
    PpcNonvolatileGprGuard gprGuard(cpu, record->preserveNonvolatileGprs);
    PpcNonvolatileFprGuard fprGuard(cpu, record->nonvolatileFprWriteMask);
    if (TryGetCpuContext() != cpu) {
        CpuContextScope scope(cpu);
        InvokeRawDispatchRecord(record, cpu);
    } else {
        InvokeRawDispatchRecord(record, cpu);
    }
    return true;
}

template <uint32_t Target>
inline void DispatchKnownTranslatedCpuTargetStatic(CpuContext* cpu) {
    const auto invokeKnownTranslated = [&]() {
        KnownTranslatedCpuCall<Target>::Entry(cpu);
    };

    // A statically resolved, non-overridable translated call already running
    // in this CpuContext needs no registry, context, or diagnostic target
    // transition. This is the normal generated-to-generated hot path.
    if (TryGetCpuContext() == cpu) {
        if constexpr (KnownTranslatedCpuCall<Target>::kNonvolatileFprWriteMask == 0) {
            invokeKnownTranslated();
            return;
        } else {
            PpcNonvolatileFprGuard fprGuard(
                cpu, KnownTranslatedCpuCall<Target>::kNonvolatileFprWriteMask);
            invokeKnownTranslated();
            return;
        }
    }

    CpuContextScope contextScope(cpu);
    RecompMod::ScopedTranslatedExecutionAddress translatedExecution(Target);
    if constexpr (KnownTranslatedCpuCall<Target>::kNonvolatileFprWriteMask == 0) {
        invokeKnownTranslated();
        return;
    } else {
        PpcNonvolatileFprGuard fprGuard(cpu, KnownTranslatedCpuCall<Target>::kNonvolatileFprWriteMask);
        invokeKnownTranslated();
    }
}

[[noreturn]] inline void ReportMissingCpuTarget(uint32_t target, CpuContext* cpu) {
    // Centralized crash path: stderr diagnostics, heuristics, crash artifacts
    // in the run's log folder, popup, exit.
    RuntimeCrash::FatalMissingGuestTarget(target, cpu);
}

template <uint32_t Target>
inline const TranslatedFunctionInfo* ResolveDirectCpuTargetInfo() {
    return TranslatedFunctionRegistry::FindByAddressPtr(Target);
}

template <uint32_t Target>
inline const TranslatedFunctionInfo* ResolveDirectCpuTargetInfoCached() {
    // Only latch a result once the registry is published (immutable for the process lifetime);
    // a pre-finalization miss or provisional winner must never be cached. 0 = not yet resolved,
    // 1 = negative-cache sentinel, avoiding a second ready flag on the hot path.
    static std::atomic<uintptr_t> cachedValue{0};
    constexpr uintptr_t kNegativeCache = 1;
    const uintptr_t cached = cachedValue.load(std::memory_order_acquire);
    if (cached != 0) {
        return cached == kNegativeCache
            ? nullptr
            : reinterpret_cast<const TranslatedFunctionInfo*>(cached);
    }
    if (!TranslatedFunctionRegistry::IsLookupPublished()) {
        return ResolveDirectCpuTargetInfo<Target>();
    }
    const auto* info = ResolveDirectCpuTargetInfo<Target>();
    cachedValue.store(info != nullptr
                          ? reinterpret_cast<uintptr_t>(info)
                          : kNegativeCache,
                      std::memory_order_release);
    return info;
}

enum class BaseTranslatedCpuVerdict : uint8_t { Unresolved, Other, Base };

// Share the registry lookup across all state-free sites. Only published winners are stable.
MKW_PPC_COLD_PRESERVE inline bool ResolveBaseTranslatedCpuTarget(
    uint32_t target, std::atomic<BaseTranslatedCpuVerdict>& cachedVerdict) {
    const bool publishable = TranslatedFunctionRegistry::IsLookupPublished();
    const auto* info = TranslatedFunctionRegistry::FindByAddressPtr(target);
    const bool active = info != nullptr && info->kind == FunctionKind::BaseTranslated;
    if (publishable) {
        cachedVerdict.store(active ? BaseTranslatedCpuVerdict::Base : BaseTranslatedCpuVerdict::Other,
                            std::memory_order_release);
    }
    return active;
}

template <uint32_t Target>
inline bool IsBaseTranslatedCpuTargetActive() {
    static std::atomic<BaseTranslatedCpuVerdict> cachedVerdict{BaseTranslatedCpuVerdict::Unresolved};
    const auto cached = cachedVerdict.load(std::memory_order_acquire);
    if (cached == BaseTranslatedCpuVerdict::Unresolved) [[unlikely]] {
        return ResolveBaseTranslatedCpuTarget(Target, cachedVerdict);
    }
    return cached == BaseTranslatedCpuVerdict::Base;
}

template <uint32_t Target>
inline void InvokeDirectCpu(CpuContext* ctx) {
    static_assert(Target != 0, "InvokeDirectCpu cannot target address 0");
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    ApplyRuntimeCallOptions(Target, cpu);
    if constexpr (KnownNativeCpuCall<Target>::kAvailable) {
        const auto invokeKnownNative = [&]() {
            PpcNonvolatileGprGuard gprGuard(cpu);
            if (TryGetCpuContext() != cpu) {
                CpuContextScope scope(cpu);
                KnownNativeCpuCall<Target>::Entry(cpu);
                return;
            }
            KnownNativeCpuCall<Target>::Entry(cpu);
        };
        if constexpr (KnownNativeCpuCall<Target>::kNonvolatileFprWriteMask == 0) {
            invokeKnownNative();
        } else {
            PpcNonvolatileFprGuard fprGuard(cpu, KnownNativeCpuCall<Target>::kNonvolatileFprWriteMask);
            invokeKnownNative();
        }
        return;
    }

    if constexpr (IsPureTypedNativeCpuCall<KnownTypedNativeCpuCall<Target>>::value) {
        KnownTypedNativeCpuCall<Target>::Invoke(cpu);
        return;
    } else if constexpr (KnownTypedNativeCpuCall<Target>::kAvailable) {
        PpcNonvolatileGprGuard gprGuard(cpu);
        if (TryGetCpuContext() != cpu) {
            CpuContextScope scope(cpu);
            KnownTypedNativeCpuCall<Target>::Invoke(cpu);
        } else {
            KnownTypedNativeCpuCall<Target>::Invoke(cpu);
        }
        return;
    }

    if constexpr (KnownTranslatedCpuCall<Target>::kAvailable) {
        DispatchKnownTranslatedCpuTargetStatic<Target>(cpu);
        return;
    }

    const auto* registeredInfo = ResolveDirectCpuTargetInfoCached<Target>();
    if (TryDispatchResolvedCpuTarget(registeredInfo, cpu)) {
        return;
    }

    ReportMissingCpuTarget(Target, cpu);
}

// Cold tail of InvokeIndirectJump: a bctr target that is not a registered function.
[[noreturn]] MKW_PPC_NO_INLINE MKW_PPC_COLD void ReportMissingIndirectJumpTarget(uint32_t target, CpuContext* cpu);

#if defined(MKW_INDIRECT_DISPATCH_CROSSCHECK)
// Debug-only: build with -DMKW_INDIRECT_DISPATCH_CROSSCHECK to check every indirect hit against
// the record lookup it replaces. A hit with a different entry traps. A miss is always allowed: the
// table leaves out targets outside its span, beyond the 32-bit entry offset or after a failed
// allocation, and a miss takes the record path, which is exact.
[[noreturn]] MKW_PPC_NO_INLINE MKW_PPC_COLD void ReportDirectIndirectDispatchMismatch(
    uint32_t target, const void* direct, const void* expected);

MKW_PPC_NO_INLINE inline void CrossCheckDirectIndirectEntry(uint32_t target, MkwTranslatedBodyEntry direct) {
    const RawDispatchRecord* record = TranslatedFunctionRegistry::FindRawByAddressPtr(target);
    // An unaligned record has no slot, so its calls miss and take the record path, which is exact.
    const MkwTranslatedBodyEntry expected =
        record != nullptr && (target & 3u) == 0
            ? DirectIndirectDispatchEntryOf(*record)
            : nullptr;
    if (direct != nullptr && direct != expected) {
        ReportDirectIndirectDispatchMismatch(target, reinterpret_cast<const void*>(direct),
                                             reinterpret_cast<const void*>(expected));
    }
}
#endif

// Each generated call site remembers its last direct-table hit. Finalize publishes
// that table once. Publish the exact address and offset together so another thread
// can never combine different winners, and acquires the same immutable anchor.
class IndirectDispatchSite {
public:
    MKW_PPC_FORCE_INLINE uint32_t FindOffset(uint32_t target) noexcept {
        const uint64_t cached = last_.load(std::memory_order_acquire);
        if (static_cast<uint32_t>(cached) == target) [[likely]] {
            return static_cast<uint32_t>(cached >> 32);
        }
        const uint32_t offset = TranslatedFunctionRegistry::FindDirectIndirectOffset(target);
        if (offset != 0) {
            last_.store((static_cast<uint64_t>(offset) << 32) | target, std::memory_order_release);
        }
        return offset;
    }

private:
    // An unaligned target always misses the direct table. Address zero is legal.
    std::atomic<uint64_t> last_{1u};
};

// The direct entry includes any FPR guard. A different CpuContext still needs the record path.
MKW_PPC_FORCE_INLINE bool TryDispatchDirectIndirectTarget(uint32_t target, CpuContext* cpu,
                                                        IndirectDispatchSite* site = nullptr) {
    const uint32_t offset = site ? site->FindOffset(target) : TranslatedFunctionRegistry::FindDirectIndirectOffset(target);
#if defined(MKW_INDIRECT_DISPATCH_CROSSCHECK)
    CrossCheckDirectIndirectEntry(
        target, offset != 0 ? TranslatedFunctionRegistry::DirectIndirectEntryAt(offset) : nullptr);
#endif
    if (offset == 0) [[unlikely]] {
        return false;
    }
    // Both thread-locals are read before branching on either: Windows TLS lowering recomputes
    // the thread's TLS block address in every basic block that touches one.
    const uint32_t currentExecution = RecompMod::g_currentTranslatedExecutionAddress;
    if (TryGetCpuContext() != cpu) [[unlikely]] {
        return false;
    }
    RecompMod::ScopedTranslatedExecutionAddress translatedExecution(target, currentExecution);
    TranslatedFunctionRegistry::DirectIndirectEntryAt(offset)(cpu);
    return true;
}

MKW_PPC_NO_INLINE inline void InvokeIndirectJumpSlow(uint32_t target, CpuContext* cpu) {
    if (TryDispatchRawCpuTarget(TranslatedFunctionRegistry::FindRawByAddressPtr(target), cpu)) {
        return;
    }

    // Cold fallback for dynamically registered or signature-only targets.
    const auto* info = TranslatedFunctionRegistry::FindByAddressPtr(target);
    if (info) {
        if (TryDispatchResolvedCpuTarget(info, cpu)) {
            return;
        }
    }
    ReportMissingIndirectJumpTarget(target, cpu);
}

// Indirect jump (bctr without link) - used for switch tables.
inline void InvokeIndirectJump(uint32_t target, CpuContext* ctx, IndirectDispatchSite* site = nullptr) {
    // Use the caller's context, not the persistent global context!
    // This is essential for tail calls via bctr where the 'this' pointer (r3)
    // must be passed correctly to the target function.
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    if (TryDispatchDirectIndirectTarget(target, cpu, site)) {
        return;
    }
    InvokeIndirectJumpSlow(target, cpu);
}

MKW_PPC_NO_INLINE inline void InvokeIndirectCpuSlow(uint32_t target, CpuContext* cpu) {
    if (target == 0) {
        ReportMissingCpuTarget(target, cpu);
    }
    ApplyRuntimeCallOptions(target, cpu);
    if (TryDispatchRawCpuTarget(TranslatedFunctionRegistry::FindRawByAddressPtr(target), cpu)) {
        return;
    }
    if (TryDispatchResolvedCpuTarget(TranslatedFunctionRegistry::FindByAddressPtr(target), cpu)) {
        return;
    }
    ReportMissingCpuTarget(target, cpu);
}

inline void InvokeIndirectCpu(uint32_t target, CpuContext* ctx, IndirectDispatchSite* site) {
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    if (TryDispatchDirectIndirectTarget(target, cpu, site)) {
        return;
    }
    InvokeIndirectCpuSlow(target, cpu);
}
