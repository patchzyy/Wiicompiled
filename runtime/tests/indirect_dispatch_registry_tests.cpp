// Indirect calls through the real function registry reach the same variant as before the direct
// dispatch table: the precedence winner, guarded records through their guards, natives, runtime
// call options, and the diagnostic execution address. Built twice, plain and with
// MKW_INDIRECT_DISPATCH_CROSSCHECK, which checks every lookup against the record lookup.
#include "abi_bridge.h"
#include "system_bridge.h"

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>
#include <string_view>

// abi_bridge.cpp's links into the rest of the runtime. Every one is a fatal path these tests never take.
extern "C" void DumpHostStackTraceForRuntimeHelper() {}
void MarkFatalErrorReported() {}
void SetRuntimeExitCode(int) {}
void ShowRuntimeFatalPopup(std::string_view, std::string_view) noexcept { std::abort(); }
std::string SystemBridge::NullDereferenceNote() { return {}; }
namespace RuntimeCrash {
void WriteCrashArtifacts(std::string_view, std::string_view, const uint32_t*) noexcept {}
void FatalMissingGuestTarget(uint32_t target, CpuContext*) noexcept {
    std::fprintf(stderr, "FAIL: missing guest target 0x%08X\n", target);
    std::abort();
}
} // namespace RuntimeCrash

namespace {

int g_failures = 0;
void Require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

uint32_t g_ran = 0;
uint32_t g_seenExecution = 0;
CpuContext* g_seenContext = nullptr;

void Record(uint32_t tag) {
    g_ran = tag;
    g_seenExecution = RecompMod::g_currentTranslatedExecutionAddress;
    g_seenContext = TryGetCpuContext();
}

// Keep zero in the direct window and a registered target beyond its span.
constexpr uint32_t kA = 0x560u;
constexpr uint32_t kB = 0x564u;
constexpr uint32_t kC = 0x568u;
constexpr uint32_t kD = 0x56Cu;
constexpr uint32_t kHigh = 0x81234560u;
constexpr uint32_t kNative = 0x81234570u;
const uint32_t kOptions = GUEST_ADDRESS(EGG::ScnRenderer::CreatePath);
IndirectDispatchSite g_site;

} // namespace

#define TEST_TRANSLATED(symbol, tag)                                                      \
    MKW_TRANSLATED_ENTRY(symbol)                                                          \
    extern "C" MKW_TRANSLATED_BODY_CALL void MKW_TRANSLATED_BODY(symbol)(CpuContext* ctx) { \
        (void)ctx;                                                                        \
        Record(tag);                                                                      \
    }

TEST_TRANSLATED(fn_a, 0xA)
TEST_TRANSLATED(fn_b_base, 0xB0)
TEST_TRANSLATED(fn_b_mod, 0xB1)
TEST_TRANSLATED(fn_options, 0x0E)
TEST_TRANSLATED(fn_high, 0x81)

MKW_TRANSLATED_ENTRY(fn_zero)
extern "C" MKW_TRANSLATED_BODY_CALL void MKW_TRANSLATED_BODY(fn_zero)(CpuContext* ctx) {
    ctx->fpr[31].raw = 0xCAFEu;
    InvokeIndirectCpu(kD, ctx, &g_site);
    Require(g_ran == 0xD && g_seenExecution == kD, "nested call can replace the same site's winner");
    Require(ctx->fpr[31].raw == 0xCAFEu, "the nested guard restores the outer body's register");
    Record(0x10);
}

MKW_TRANSLATED_ENTRY(fn_c)
extern "C" MKW_TRANSLATED_BODY_CALL void MKW_TRANSLATED_BODY(fn_c)(CpuContext* ctx) {
    Record(0xC);
    ctx->fpr[31].raw = 0xDEADDEADDEADDEADull; // f31 is in its write mask, so the caller restores it
}

MKW_TRANSLATED_ENTRY(fn_d)
extern "C" MKW_TRANSLATED_BODY_CALL void MKW_TRANSLATED_BODY(fn_d)(CpuContext* ctx) {
    Record(0xD);
    ctx->fpr[14].raw = 0x1400u;
    ctx->fpr[15].raw = 0x1500u;
    ctx->fpr[31].paired.ps1 = 31.0f;
}

extern "C" void fn_native(CpuContext* ctx) {
    Record(0x4E);
    ctx->gpr[20] = 0xDEADDEADu; // natives run behind the r14-r31 guard
}

REGISTER_NATIVE_FUNCTION(Test::Missing, fn_native);

namespace {

const BulkTranslatedFunctionRecord kBase =
    {kB, "b_base", &fn_b_base, FunctionKind::BaseTranslated, true, 0u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_b_base)};
const BulkTranslatedFunctionRecord kFunctions[] = {
    {0u, "zero", &fn_zero, FunctionKind::BaseTranslated, false, 0x80000000u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_zero)},
    {kA, "a", &fn_a, FunctionKind::BaseTranslated, true, 0u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_a)},
    {kB, "b_mod", &fn_b_mod, FunctionKind::ModTranslated, true, 0u, 100u, 7u, false, MKW_TRANSLATED_BODY_POINTER(fn_b_mod)},
    {kC, "c", &fn_c, FunctionKind::BaseTranslated, false, 0x80000000u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_c)},
    {kD, "d", &fn_d, FunctionKind::BaseTranslated, false, 0x80004000u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_d)},
    {kOptions, "options", &fn_options, FunctionKind::BaseTranslated, true, 0u, 0u, 0u, false,
     MKW_TRANSLATED_BODY_POINTER(fn_options)},
    {kHigh, "high", &fn_high, FunctionKind::BaseTranslated, true, 0u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_high)},
};

// The generated table for those winners, as the translator emits it.
const RawDispatchRecord kEntries[] = {
    MKW_GUARDED_INDIRECT_RECORD(0u, fn_zero, 0x80000000u),
    {kA, &fn_a, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_a)},
    {kB, &fn_b_mod, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_b_mod)},
    {kC, &fn_c, 0x80000000u, false, MKW_TRANSLATED_BODY_POINTER(fn_c)},
    MKW_GUARDED_INDIRECT_RECORD(kD, fn_d, 0x80004000u),
    {kOptions, &fn_options, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_options)},
    {kHigh, &fn_high, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_high)},
};
const StaticIndirectDispatchPage kPages00[] = {{0u, 5u, 0u}};
const StaticIndirectDispatchPage kPages80[] = {{5u, 1u, 0u}};
const StaticIndirectDispatchPage kPages81[] = {{6u, 1u, 0u}};
StaticIndirectDispatchSegment kSegments[256] = {};
const StaticIndirectDispatchTable kTable{"test", kSegments, kEntries, std::size(kEntries), true};

void Call(uint32_t target, CpuContext* ctx) {
    g_ran = 0;
    g_seenExecution = 0;
    g_seenContext = nullptr;
    InvokeIndirectCpu(target, ctx, &g_site);
}

} // namespace

int main(int argc, char**) {
    PPC_CheckSummaryOverflow(0x80000000u); // nothing assumes SO is clear yet
    kSegments[0] = {kPages00, 0u, 1u};
    kSegments[kOptions >> 24] = {kPages80, static_cast<uint16_t>((kOptions >> 12) & 0xFFF), 1u};
    kSegments[0x81] = {kPages81, 0x234u, 1u};
    RegisterStaticIndirectDispatchTable(&kTable);
    PPC_CheckSummaryOverflow(0x6000FF7Fu);
    if (argc > 1) { // has to stop here
        std::signal(SIGABRT, [](int) { std::_Exit(0); });
        PPC_CheckSummaryOverflow(0x80000000u);
        return 1;
    }
    RegisterBulkTranslatedFunctions(&kBase, 1);
    Require(IsBaseTranslatedCpuTargetActive<kB>() && !IsBaseTranslatedCpuTargetActive<kA>(),
            "base checks see provisional registrations and misses");
    CpuContext ctx{};
    {
        CpuContextScope scope(&ctx);
        Call(kB, &ctx);
        Require(g_ran == 0xB0, "a provisional base winner is callable before the mod registers");
    }
    RegisterBulkTranslatedFunctions(kFunctions, std::size(kFunctions));
    {
        TranslatedFunctionInfo native;
        native.address = kNative;
        native.name = "native";
        native.kind = FunctionKind::Native;
        native.entryPoint = reinterpret_cast<void*>(&fn_native);
        native.rawCpuInvoker = &fn_native;
        TranslatedFunctionRegistry::RegisterSymbol(native);
    }

    Require(TranslatedFunctionRegistry::FindDirectIndirectOffset(kA) == 0, "before Finalize the direct table is empty");
    {
        CpuContextScope scope(&ctx);
        Call(kB, &ctx);
        Require(g_ran == 0xB1, "before Finalize: the mod override wins through the registry");
    }

    TranslatedFunctionRegistry::Finalize();
    const uint32_t missing = GUEST_ADDRESS(Test::Missing);
    Require(!IsGuestSymbolKnown(missing), "the missing symbol has a poison address");
    Require(!HasRuntimeCallOptions(missing) && HasRuntimeCallOptions(kOptions),
            "only a known runtime option target can change a call");
    Require(TranslatedFunctionRegistry::FindByAddressPtr(missing) == nullptr,
            "a native missing from the map is not registered");
    for (int pass = 0; pass < 2; ++pass) {
        Require(IsBaseTranslatedCpuTargetActive<kA>() && !IsBaseTranslatedCpuTargetActive<kB>() &&
                !IsBaseTranslatedCpuTargetActive<kNative>() && !IsBaseTranslatedCpuTargetActive<kA + 1u>(),
                "only published base winners pass the cold and cached checks");
    }

#if MKW_TRANSLATED_BODY_IS_DISTINCT
    Require(TranslatedFunctionRegistry::FindDirectIndirectOffset(kA) != 0, "a is in the direct table");
    Require(TranslatedFunctionRegistry::DirectIndirectEntryAt(TranslatedFunctionRegistry::FindDirectIndirectOffset(kB)) ==
                MKW_TRANSLATED_BODY_POINTER(fn_b_mod),
            "b's slot is the mod body");
#endif
#if defined(MKW_INDIRECT_DISPATCH_CROSSCHECK)
    // A table built with a smaller span or a failed allocation misses a registered unguarded
    // target; the crosscheck must let that miss fall back to the record path.
    CrossCheckDirectIndirectEntry(kA, nullptr);
#endif
    Require(TranslatedFunctionRegistry::FindDirectIndirectOffset(kD) != 0,
            "d: direct slot uses a fixed FPR guard");
    Require(g_site.FindOffset(1u) == 0 && g_site.FindOffset(0u) != 0, "an empty slot handles unaligned and zero targets");
    for (uint32_t address : {kC, kNative, kOptions, kA + 1u, kA + 2u, kA + 3u, kA - 4u, kNative + 4u, kHigh, 0xFFFFFFFCu}) {
        Require(TranslatedFunctionRegistry::FindDirectIndirectOffset(address) == 0,
                "guarded, native, runtime-option, unaligned and unregistered addresses miss the direct table");
        Require(g_site.FindOffset(address) == 0, "a warm site still misses every excluded address");
    }

    {
        CpuContextScope scope(&ctx);
        RecompMod::ScopedTranslatedExecutionAddress outer(0x80000100u);

        ctx.fpr[14].raw = 0x56u;
        ctx.fpr[31].raw = 0x78u;
        Call(0u, &ctx);
        Require(g_ran == 0x10 && g_seenExecution == 0x80000100u &&
                ctx.fpr[14].raw == 0x56u && ctx.fpr[31].raw == 0x78u,
                "zero retains the outer execution address across nested guarded calls");

        Call(kA, &ctx);
        Require(g_ran == 0xA && g_seenExecution == kA && g_seenContext == &ctx, "a: runs with its execution address");
        Require(RecompMod::g_currentTranslatedExecutionAddress == 0x80000100u, "a: the execution address is restored");
        Require(g_site.FindOffset(kA + 1u) == 0, "an unaligned alias misses a cached address");
        Call(kHigh, &ctx);
        Require(g_ran == 0x81 && g_seenExecution == kHigh, "an out-of-span alias takes the record path");

        Call(kB, &ctx);
        Require(g_ran == 0xB1 && g_seenExecution == kB, "b: the mod override runs");
        TranslatedFunctionRegistry::Finalize();
        Call(kB, &ctx);
        Require(g_ran == 0xB1 && g_seenExecution == kB, "a repeated finalization keeps the cached mod winner");

        ctx.fpr[31].raw = 0x1234ull;
        Call(kC, &ctx);
        Require(g_ran == 0xC && g_seenExecution == kC, "c: the guarded record runs");
        Require(ctx.fpr[31].raw == 0x1234ull, "c: its write-mask guard restores f31");

        ctx.fpr[14].raw = 0x1u;
        ctx.fpr[31].paired.ps1 = 2.0f;
        Call(kD, &ctx);
        Require(g_ran == 0xD && g_seenContext == &ctx && g_seenExecution == kD, "d: guarded body runs");
        ctx.fpr[15].raw = 0;
        Call(kD, &ctx);
        Require(ctx.fpr[14].raw == 0x1u && ctx.fpr[15].raw == 0x1500u && ctx.fpr[31].paired.ps1 == 2.0f,
                "d: sparse guard restores only masked FPRs, including the second lane");
        Require(RecompMod::g_currentTranslatedExecutionAddress == 0x80000100u, "d: execution address restored");

        ctx.gpr[20] = 0x55u;
        Call(kNative, &ctx);
        Require(g_ran == 0x4E && g_seenExecution == kNative, "native: runs");
        Require(ctx.gpr[20] == 0x55u, "native: the r14-r31 guard restores r20");

        RuntimeGameGraphicsOptions::SetDisabledPostProcessingPaths(0x30u);
        ctx.gpr[4] = 0xFFu;
        Call(kOptions, &ctx);
        Require(g_ran == 0x0E && ctx.gpr[4] == 0xCFu, "runtime call options apply before the call");

        g_ran = 0;
        InvokeIndirectJump(kA, &ctx, &g_site);
        Require(g_ran == 0xA && g_seenExecution == kA, "indirect jump: a runs");
        Require(RecompMod::g_currentTranslatedExecutionAddress == 0x80000100u, "indirect jump: the address is restored");
    }

    // Called from another context: the record path switches to the callee's context.
    {
        CpuContext other{};
        CpuContextScope scope(&ctx);
        Call(kA, &other);
        Require(g_ran == 0xA && g_seenContext == &other, "other context: a runs in the callee's context");
        other.fpr[14].raw = 0x1u;
        other.fpr[31].paired.ps1 = 2.0f;
        Call(kD, &other);
        Require(g_ran == 0xD && g_seenContext == &other && g_seenExecution == kD, "d: raw body runs in other context");
        Require(other.fpr[14].raw == 0x1u && other.fpr[15].raw == 0x1500u && other.fpr[31].paired.ps1 == 2.0f,
                "d: raw path preserves the same FPRs");
        Require(TryGetCpuContext() == &ctx, "other context: the caller's context is restored");
    }
    {
        CpuContext other{};
        Call(kB, &other);
        Require(g_ran == 0xB1 && g_seenContext == &other, "no context: b runs in the callee's context");
        Require(TryGetCpuContext() == nullptr, "no context: no context is left behind");
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
