// Indirect calls through the real function registry reach the same variant as before the direct
// dispatch table: the precedence winner, guarded records through their guards, natives, runtime
// call options, and the diagnostic execution address. Built twice, plain and with
// MKW_INDIRECT_DISPATCH_CROSSCHECK, which checks every lookup against the record lookup.
#include "abi_bridge.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string_view>

// abi_bridge.cpp's links into the rest of the runtime. Every one is a fatal path these tests never take.
extern "C" const uint8_t kMkwGuestRegion = 0;
namespace GuestSmallData {
extern const uint32_t kSda1Base = 0;
extern const uint32_t kSda2Base = 0;
} // namespace GuestSmallData
extern "C" void DumpHostStackTraceForRuntimeHelper() {}
void MarkFatalErrorReported() {}
void SetRuntimeExitCode(int) {}
void ShowRuntimeFatalPopup(std::string_view, std::string_view) noexcept { std::abort(); }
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

constexpr uint32_t kA = 0x81234560u;
constexpr uint32_t kB = 0x81234564u;
constexpr uint32_t kC = 0x81234568u;
constexpr uint32_t kNative = 0x8123456Cu;
constexpr uint32_t kOptions = 0x8023BD38u; // HasRuntimeCallOptions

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

MKW_TRANSLATED_ENTRY(fn_c)
extern "C" MKW_TRANSLATED_BODY_CALL void MKW_TRANSLATED_BODY(fn_c)(CpuContext* ctx) {
    Record(0xC);
    ctx->fpr[31].raw = 0xDEADDEADDEADDEADull; // f31 is in its write mask, so the caller restores it
}

extern "C" void fn_native(CpuContext* ctx) {
    Record(0x4E);
    ctx->gpr[20] = 0xDEADDEADu; // natives run behind the r14-r31 guard
}

namespace {

const BulkTranslatedFunctionRecord kFunctions[] = {
    {kA, "a", &fn_a, FunctionKind::BaseTranslated, true, 0u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_a)},
    {kB, "b_base", &fn_b_base, FunctionKind::BaseTranslated, true, 0u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_b_base)},
    {kB, "b_mod", &fn_b_mod, FunctionKind::ModTranslated, true, 0u, 100u, 7u, false, MKW_TRANSLATED_BODY_POINTER(fn_b_mod)},
    {kC, "c", &fn_c, FunctionKind::BaseTranslated, false, 0x80000000u, 0u, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_c)},
    {kOptions, "options", &fn_options, FunctionKind::BaseTranslated, true, 0u, 0u, 0u, false,
     MKW_TRANSLATED_BODY_POINTER(fn_options)},
};

// The generated table for those winners, as the translator emits it.
const RawDispatchRecord kEntries[] = {
    {kOptions, &fn_options, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_options)},
    {kA, &fn_a, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_a)},
    {kB, &fn_b_mod, 0u, false, MKW_TRANSLATED_BODY_POINTER(fn_b_mod)},
    {kC, &fn_c, 0x80000000u, false, MKW_TRANSLATED_BODY_POINTER(fn_c)},
};
const StaticIndirectDispatchPage kPages80[] = {{0u, 1u, 0u}};
const StaticIndirectDispatchPage kPages81[] = {{1u, 3u, 0u}};
StaticIndirectDispatchSegment kSegments[256] = {};
const StaticIndirectDispatchTable kTable{"test", kSegments, kEntries, std::size(kEntries)};

void Call(uint32_t target, CpuContext* ctx) {
    g_ran = 0;
    g_seenExecution = 0;
    g_seenContext = nullptr;
    InvokeIndirectCpu(target, ctx);
}

} // namespace

int main() {
    kSegments[0x80] = {kPages80, 0x23Bu, 1u};
    kSegments[0x81] = {kPages81, 0x234u, 1u};
    RegisterStaticIndirectDispatchTable(&kTable);
    RegisterBulkTranslatedFunctions(kFunctions, std::size(kFunctions));
    {
        TranslatedFunctionInfo native;
        native.address = kNative;
        native.name = "native";
        native.kind = FunctionKind::Native;
        native.entryPoint = reinterpret_cast<void*>(&fn_native);
        native.rawCpuInvoker = &fn_native;
        TranslatedFunctionRegistry::Register(native);
    }

    CpuContext ctx{};
    Require(TranslatedFunctionRegistry::FindDirectIndirectOffset(kA) == 0, "before Finalize the direct table is empty");
    {
        CpuContextScope scope(&ctx);
        Call(kB, &ctx);
        Require(g_ran == 0xB1, "before Finalize: the mod override wins through the registry");
    }

    TranslatedFunctionRegistry::Finalize();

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
    for (uint32_t address : {kC, kNative, kOptions, kA + 1u, kA + 2u, kA + 3u, kA - 4u, kNative + 4u, 0u, 0xFFFFFFFCu}) {
        Require(TranslatedFunctionRegistry::FindDirectIndirectOffset(address) == 0,
                "guarded, native, runtime-option, unaligned and unregistered addresses miss the direct table");
    }

    {
        CpuContextScope scope(&ctx);
        RecompMod::ScopedTranslatedExecutionAddress outer(0x80000100u);

        Call(kA, &ctx);
        Require(g_ran == 0xA && g_seenExecution == kA && g_seenContext == &ctx, "a: runs with its execution address");
        Require(RecompMod::g_currentTranslatedExecutionAddress == 0x80000100u, "a: the execution address is restored");

        Call(kB, &ctx);
        Require(g_ran == 0xB1 && g_seenExecution == kB, "b: the mod override runs");

        ctx.fpr[31].raw = 0x1234ull;
        Call(kC, &ctx);
        Require(g_ran == 0xC && g_seenExecution == kC, "c: the guarded record runs");
        Require(ctx.fpr[31].raw == 0x1234ull, "c: its write-mask guard restores f31");

        ctx.gpr[20] = 0x55u;
        Call(kNative, &ctx);
        Require(g_ran == 0x4E && g_seenExecution == kNative, "native: runs");
        Require(ctx.gpr[20] == 0x55u, "native: the r14-r31 guard restores r20");

        RuntimeGameGraphicsOptions::SetDisabledPostProcessingPaths(0x10u);
        ctx.gpr[4] = 0xFFu;
        Call(kOptions, &ctx);
        Require(g_ran == 0x0E && ctx.gpr[4] == 0xCFu, "runtime call options apply before the call");

        g_ran = 0;
        InvokeIndirectJump(kA, &ctx);
        Require(g_ran == 0xA && g_seenExecution == kA, "indirect jump: a runs");
        Require(RecompMod::g_currentTranslatedExecutionAddress == 0x80000100u, "indirect jump: the address is restored");
    }

    // Called from another context: the record path switches to the callee's context.
    {
        CpuContext other{};
        CpuContextScope scope(&ctx);
        Call(kA, &other);
        Require(g_ran == 0xA && g_seenContext == &other, "other context: a runs in the callee's context");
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
