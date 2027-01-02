// The direct-mapped indirect dispatch table must answer exactly what the record lookup it fronts
// would let the fast path call: the winning record's entry for an unguarded, aligned record, and a
// miss (the record path) for every other address.
#define MKW_TRANSLATED_CODE 1
#include "guest_abi/guest_abi.h"
#include "direct_indirect_dispatch.h"

#include <cstdint>
#include <cstdio>
#include <vector>

template <> struct KnownTypedNativeCpuCall<0x80001100u> {
    static constexpr bool kPure = true;
    static int32_t Entry(int32_t value) { return value - 1; }
};

template <> struct KnownTypedNativeCpuCall<0x80001104u> {
    static constexpr bool kPure = true;
    inline static uint32_t written = 0;
    static void Entry(uint32_t a, uint32_t b) { written = a - b; }
};

template <> struct KnownTypedNativeCpuCall<0x80001108u> : KnownTypedNativeCpuCall<0x80001100u> {};
template <> struct KnownNativeCpuCall<0x80001108u> {
    static constexpr bool kAvailable = true;
};
constexpr uint32_t kOptions = GUEST_ADDRESS(EGG::ScnRenderer::CreatePath);
template <> struct KnownTypedNativeCpuCall<kOptions> : KnownTypedNativeCpuCall<0x80001100u> {};

namespace {

int g_failures = 0;
void Require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

MKW_PPC_NO_INLINE void ClearCarry() {
    g_currentCpuContext->xer &= ~(1u << 29);
}

MKW_PPC_NO_INLINE uint32_t CarryAfterHelper(CpuContext* MKW_RESTRICT ctx) {
    ctx->xer |= 1u << 29;
    ClearCarry();
    return (ctx->xer >> 29) & 1u;
}

void TestHelperContextAlias() {
    CpuContext cpu{};
    CpuContextScope scope(&cpu);
    Require(CarryAfterHelper(&cpu) == 0, "translated code sees the helper's carry update");
}

void TestResidentNativeDispatch() {
    uint32_t r3 = 0xFFFFFFFFu;
    Require(TryInvokeResidentNativeCpu<0x80001100u>(&r3, r3) && r3 == 0xFFFFFFFEu,
            "native result overwrites its own signed argument");
    Require(TryInvokeResidentNativeCpu<0x80001104u>(nullptr, 9u, 4u) &&
            KnownTypedNativeCpuCall<0x80001104u>::written == 5u, "void native gets ordered arguments");
    Require(!TryInvokeResidentNativeCpu<0x80001104u>(&r3, 5u, 4u) &&
            KnownTypedNativeCpuCall<0x80001104u>::written == 5u, "signature mismatch skips the native");
    Require(!TryInvokeResidentNativeCpu<0x80001100u>(&r3, r3, 0u), "wrong argument count keeps dispatch");
    Require(!TryInvokeResidentNativeCpu<0x80001108u>(&r3, r3), "context native takes precedence");
    Require(!TryInvokeResidentNativeCpu<0x8000110Cu>(&r3, r3), "unknown call falls back");
    Require(!TryInvokeResidentNativeCpu<kOptions>(&r3, r3), "runtime call options keep dispatch");
    Require(r3 == 0xFFFFFFFEu, "fallback leaves the input untouched");
}

extern "C" void PublicA(CpuContext* ctx) { ctx->gpr[3] = 0xA0u; }
extern "C" void PublicB(CpuContext* ctx) { ctx->gpr[3] = 0xB0u; }
extern "C" MKW_TRANSLATED_BODY_CALL void BodyA(CpuContext* ctx) { ctx->gpr[3] = 0xA1u; }
extern "C" MKW_TRANSLATED_BODY_CALL void BodyB(CpuContext* ctx) { ctx->gpr[3] = 0xB1u; }
extern "C" MKW_TRANSLATED_BODY_CALL void BodyC(CpuContext* ctx) { ctx->gpr[3] = 0xC1u; }

// A record as the generated table emits it for a translated winner.
RawDispatchRecord Translated(uint32_t address, void (*entry)(CpuContext*), MkwTranslatedBodyEntry body) {
#if MKW_TRANSLATED_BODY_IS_DISTINCT
    return RawDispatchRecord{address, entry, 0u, false, body};
#else
    (void)body;
    return RawDispatchRecord{address, entry, 0u, false, nullptr};
#endif
}

// What the fast path calls for record, as the table must store it.
MkwTranslatedBodyEntry Expected(const RawDispatchRecord& record) {
    if (!record.entry || record.preserveNonvolatileGprs) return nullptr;
    if (record.nonvolatileFprWriteMask != 0) return record.guardedBody;
#if MKW_TRANSLATED_BODY_IS_DISTINCT
    return record.body;
#else
    return record.entry;
#endif
}

DirectIndirectDispatchStorage Build(const std::vector<const RawDispatchRecord*>& records,
                                    uint32_t maxSpan = kDirectIndirectDispatchMaxSpan) {
    return BuildDirectIndirectDispatchTable(records.data(), records.size(), maxSpan);
}

MkwTranslatedBodyEntry Find(const DirectIndirectDispatchStorage& storage, uint32_t address) {
    return FindDirectIndirectDispatchEntry(storage.table, address);
}

MkwTranslatedBodyEntry FakeEntry(uintptr_t value) {
    return reinterpret_cast<MkwTranslatedBodyEntry>(value);
}

void TestRegistrationAndCall() {
    const RawDispatchRecord a = Translated(0x80001000u, &PublicA, &BodyA);
    const RawDispatchRecord b = Translated(0x80001004u, &PublicB, &BodyB);
    const RawDispatchRecord c = Translated(0x80250000u, &PublicA, &BodyC);
    const auto storage = Build({&c, &a, &b}); // input order does not matter
    Require(storage.entryCount == 3 && storage.excludedCount == 0, "registration: all three records are in the table");
    Require(Find(storage, a.address) == Expected(a), "registration: a resolves to its entry");
    Require(Find(storage, b.address) == Expected(b), "registration: b resolves to its entry");
    Require(Find(storage, c.address) == Expected(c), "registration: c resolves to its entry");
    Require(Find(storage, 0x80001008u) == nullptr, "registration: the slot after b misses");
    Require(Find(storage, 0x80100000u) == nullptr, "registration: an address between records misses");

    CpuContext ctx{};
    Find(storage, b.address)(&ctx);
#if MKW_TRANSLATED_BODY_IS_DISTINCT
    Require(ctx.gpr[3] == 0xB1u, "call: the looked-up body runs");
#else
    Require(ctx.gpr[3] == 0xB0u, "call: the looked-up entry runs");
#endif
}

void TestReplacementKeepsHashPrecedence() {
    const RawDispatchRecord base = Translated(0x80002000u, &PublicA, &BodyA);
    const RawDispatchRecord mod = Translated(0x80002000u, &PublicB, &BodyB);
    {
        const auto storage = Build({&mod, &base});
        Require(Find(storage, 0x80002000u) == Expected(mod), "replacement: the first record at an address wins");
        Require(storage.entryCount == 1, "replacement: a repeated address takes one slot");
    }
    {
        // The hash's winner is guarded, so the fast path must not call the unguarded loser.
        RawDispatchRecord guarded = mod;
        guarded.nonvolatileFprWriteMask = 0xC0000000u;
        const auto storage = Build({&guarded, &base});
        Require(Find(storage, 0x80002000u) == nullptr, "replacement: a guarded winner hides the unguarded loser");
    }
    {
        // Same when the winner has no body behind a distinct entry.
        const RawDispatchRecord entryOnly{0x80002000u, &PublicB, 0u, false, nullptr};
        const auto storage = Build({&entryOnly, &base});
#if MKW_TRANSLATED_BODY_IS_DISTINCT
        Require(Find(storage, 0x80002000u) == nullptr, "replacement: an entry-only winner hides the loser");
#else
        Require(Find(storage, 0x80002000u) == Expected(entryOnly), "replacement: an entry-only winner wins");
#endif
    }
}

void TestRemoval() {
    const RawDispatchRecord a = Translated(0x80003000u, &PublicA, &BodyA);
    const RawDispatchRecord b = Translated(0x80003010u, &PublicB, &BodyB);
    const auto both = Build({&a, &b});
    const auto onlyA = Build({&a});
    Require(Find(both, b.address) == Expected(b), "removal: b is present before");
    Require(Find(onlyA, b.address) == nullptr, "removal: a table built without b misses b");
    Require(Find(onlyA, a.address) == Expected(a), "removal: a is unaffected");
}

void TestOutOfRange() {
    const RawDispatchRecord a = Translated(0x80004000u, &PublicA, &BodyA);
    const RawDispatchRecord b = Translated(0x80005000u, &PublicB, &BodyB);
    const auto storage = Build({&a, &b});
    for (uint32_t address : {0x80003FFCu, 0x80005004u, 0x00000000u, 0x7FFFFFFCu, 0x81000000u, 0xFFFFFFFCu,
                             0x80004000u - 0x80000000u, 0x80004000u + 0x80000000u}) {
        Require(Find(storage, address) == nullptr, "out of range: an address outside the records misses");
    }
}

void TestUnaligned() {
    const RawDispatchRecord a = Translated(0x80006000u, &PublicA, &BodyA);
    const RawDispatchRecord b = Translated(0x80006004u, &PublicB, &BodyB);
    const RawDispatchRecord odd = Translated(0x80006009u, &PublicA, &BodyC);
    const auto storage = Build({&a, &b, &odd});
    Require(storage.entryCount == 2, "unaligned: an unaligned record stays out");
    for (uint32_t delta = 1; delta < 4; ++delta) {
        Require(Find(storage, a.address + delta) == nullptr, "unaligned: a + 1..3 misses");
        Require(Find(storage, b.address + delta) == nullptr, "unaligned: b + 1..3 misses");
        Require(Find(storage, a.address - delta) == nullptr, "unaligned: a - 1..3 misses");
    }
    Require(Find(storage, odd.address) == nullptr, "unaligned: the unaligned record's address misses");
}

void TestNullAndGuarded() {
    const DirectIndirectDispatchTable empty{};
    Require(FindDirectIndirectDispatchEntry(empty, 0u) == nullptr, "null: an empty table misses 0");
    Require(FindDirectIndirectDispatchEntry(empty, 0x80004000u) == nullptr, "null: an empty table misses everything");

    const RawDispatchRecord noEntry{0x80007000u, nullptr, 0u, false, &BodyA};
    RawDispatchRecord fprGuarded = Translated(0x80007004u, &PublicA, &BodyA);
    fprGuarded.nonvolatileFprWriteMask = 0x80000000u;
    RawDispatchRecord gprGuarded = Translated(0x80007008u, &PublicA, &BodyA);
    gprGuarded.preserveNonvolatileGprs = true;
    const RawDispatchRecord ok = Translated(0x8000700Cu, &PublicB, &BodyB);
    const auto storage = Build({&noEntry, &fprGuarded, &gprGuarded, nullptr, &ok});
    Require(Find(storage, noEntry.address) == nullptr, "null: a record without an entry misses");
    Require(Find(storage, fprGuarded.address) == nullptr, "guarded: an FPR-guarded record misses");
    Require(Find(storage, gprGuarded.address) == nullptr, "guarded: a GPR-guarded record misses");
    Require(Find(storage, ok.address) == Expected(ok), "null: a valid record beside them still resolves");
    Require(Find(storage, 0u) == nullptr, "null: address 0 misses");

    // Address 0 is a legal record address; the table answers it like any other.
    const RawDispatchRecord zero = Translated(0x00000000u, &PublicB, &BodyB);
    const RawDispatchRecord four = Translated(0x00000004u, &PublicA, &BodyA);
    const auto low = Build({&zero, &four});
    Require(Find(low, 0u) == Expected(zero) && Find(low, 4u) == Expected(four),
            "null: records at addresses 0 and 4 resolve like the hash");
    Require(Find(low, 0xFFFFFFFCu) == nullptr && Find(low, 8u) == nullptr, "null: neighbours of 0 miss");

    const auto none = Build({&noEntry, &fprGuarded});
    Require(none.table.span == 0 && none.entryCount == 0, "null: no eligible record builds an empty table");
    Require(Find(none, 0u) == nullptr && Find(none, noEntry.address) == nullptr, "null: the empty table misses");
}

void TestLimits() {
    // Records 1 MiB apart with a 64 Ki-slot (256 KiB) span limit: the densest window wins.
    const RawDispatchRecord far1{0x80000000u, &PublicA, 0u, false, FakeEntry(0x10000)};
    const RawDispatchRecord near1{0x80100000u, &PublicA, 0u, false, FakeEntry(0x10010)};
    const RawDispatchRecord near2{0x80100100u, &PublicA, 0u, false, FakeEntry(0x10020)};
    const RawDispatchRecord far2{0x80200000u, &PublicA, 0u, false, FakeEntry(0x10030)};
    const auto storage = Build({&far1, &near1, &near2, &far2}, 1u << 16);
#if MKW_TRANSLATED_BODY_IS_DISTINCT
    Require(storage.entryCount == 2 && storage.excludedCount == 2, "limits: only the densest window is kept");
    Require(Find(storage, near1.address) == FakeEntry(0x10010) && Find(storage, near2.address) == FakeEntry(0x10020),
            "limits: the window's records resolve");
    Require(Find(storage, far1.address) == nullptr && Find(storage, far2.address) == nullptr,
            "limits: records outside the window miss");
    Require(storage.table.span <= (1u << 16), "limits: span stays within the limit");

    // An entry more than 4 GiB above the lowest one cannot be an offset and stays out.
    const RawDispatchRecord low{0x80300000u, &PublicA, 0u, false, FakeEntry(0x1000)};
    const RawDispatchRecord high{0x80300004u, &PublicA, 0u, false, FakeEntry(0x1000 + (uintptr_t{5} << 30))};
    const auto offsets = Build({&low, &high});
    Require(Find(offsets, low.address) == FakeEntry(0x1000), "limits: the low entry resolves");
    Require(Find(offsets, high.address) == nullptr && offsets.excludedCount == 1,
            "limits: an entry beyond a 32-bit offset misses");
#else
    (void)storage;
#endif
}

void TestMatchesHashOverRealisticSpread() {
    // Every address around a spread of records answers like the hash lookup would.
    std::vector<RawDispatchRecord> records;
    for (uint32_t i = 0; i < 2000; ++i) {
        const uint32_t address = 0x80004000u + i * 52u + ((i % 7) == 0 ? 0x200000u : 0u);
        RawDispatchRecord record = Translated(address, (i & 1) ? &PublicA : &PublicB, (i & 2) ? &BodyA : &BodyB);
        record.nonvolatileFprWriteMask = (i % 5) == 0 ? 0xC0000000u : 0u;
        record.preserveNonvolatileGprs = (i % 11) == 0;
        records.push_back(record);
    }
    std::vector<const RawDispatchRecord*> pointers;
    for (const auto& record : records) pointers.push_back(&record);
    const auto storage = Build(pointers);

    std::vector<const RawDispatchRecord*> byAddress(0x400000u / 4u, nullptr);
    for (const auto& record : records) byAddress[(record.address - 0x80000000u) / 4u] = &record;
    long mismatches = 0;
    for (uint32_t address = 0x80000000u; address < 0x80400000u; ++address) {
        const RawDispatchRecord* record = (address & 3u) == 0 ? byAddress[(address - 0x80000000u) / 4u] : nullptr;
        const MkwTranslatedBodyEntry expected = record != nullptr ? Expected(*record) : nullptr;
        mismatches += Find(storage, address) != expected;
    }
    Require(mismatches == 0, "spread: every address matches the record lookup");
}

} // namespace

int main() {
    TestHelperContextAlias();
    TestResidentNativeDispatch();
    TestRegistrationAndCall();
    TestReplacementKeepsHashPrecedence();
    TestRemoval();
    TestOutOfRange();
    TestUnaligned();
    TestNullAndGuarded();
    TestLimits();
    TestMatchesHashOverRealisticSpread();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
