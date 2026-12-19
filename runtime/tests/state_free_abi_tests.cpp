// MKW_STATE_FREE_CALL is System V on Windows x64, where XMM6-XMM15, RSI and RDI are not
// callee-saved. A Win64 frame that calls into it must still see its own nonvolatile registers intact
// after a normal return, a C++ exception, a fault resumed in place, and a longjmp, and stack walks
// must unwind through the System V frame.
// Translated bodies (MKW_TRANSLATED_BODY_CALL) get the same checks on every route into them: the
// Win64 public entry, a body calling a body directly, and a host call through a raw dispatch record.
#include "guest_abi/guest_abi.h"
#include "isa/ppc_isa_config.h"

#include <windows.h>

#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <stdexcept>

namespace {

enum class Exit { Return, Throw, Fault, Jump, Walk };

volatile uint8_t* g_guardedPage = nullptr;
jmp_buf g_jump;
void* g_walkCaller = nullptr;
bool g_walkFoundCaller = false;

int g_failures = 0;
void Require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", message);
        ++g_failures;
    }
}

LONG CALLBACK CommitGuardedPage(EXCEPTION_POINTERS* info) {
    const auto* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2 ||
        reinterpret_cast<volatile uint8_t*>(record->ExceptionInformation[1]) != g_guardedPage) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    DWORD old = 0;
    VirtualProtect(const_cast<uint8_t*>(g_guardedPage), 4096, PAGE_READWRITE, &old);
    return EXCEPTION_CONTINUE_EXECUTION;
}

__attribute__((noinline)) void WalkFromHere() {
    void* frames[32]{};
    const USHORT count = RtlCaptureStackBackTrace(0, 32, frames, nullptr);
    for (USHORT i = 0; i < count; ++i) {
        const auto pc = reinterpret_cast<uintptr_t>(frames[i]);
        const auto caller = reinterpret_cast<uintptr_t>(g_walkCaller);
        g_walkFoundCaller |= pc > caller && pc - caller < 4096;
    }
}

__attribute__((noinline)) void LeaveFromWin64(Exit exit) {
    if (exit == Exit::Throw) throw std::runtime_error("through a System V frame");
    if (exit == Exit::Jump) longjmp(g_jump, 1);
    if (exit == Exit::Walk) WalkFromHere();
}

// Clobbers every register System V lets it, then leaves the requested way.
extern "C" MKW_PPC_NO_INLINE int MKW_STATE_FREE_CALL StateFreeLeaf(Exit exit, int value) {
    asm volatile("pcmpeqd %%xmm6, %%xmm6\n\tmovdqa %%xmm6, %%xmm7\n\tmovdqa %%xmm6, %%xmm8\n\t"
                 "movdqa %%xmm6, %%xmm9\n\tmovdqa %%xmm6, %%xmm10\n\tmovdqa %%xmm6, %%xmm11\n\t"
                 "movdqa %%xmm6, %%xmm12\n\tmovdqa %%xmm6, %%xmm13\n\tmovdqa %%xmm6, %%xmm14\n\t"
                 "movdqa %%xmm6, %%xmm15\n\tmovq $-1, %%rsi\n\tmovq $-1, %%rdi"
                 ::: "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14",
                     "xmm15", "rsi", "rdi", "memory");
    if (exit == Exit::Fault) g_guardedPage[0] = static_cast<uint8_t>(value);
    LeaveFromWin64(exit);
    return value + 1;
}

#define MKW_TEST_CLOBBER_GPRS     asm volatile("" ::: "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12",                  "r13", "r14", "r15", "memory")

// Call-free, so a System V red zone would let it keep these spills below RSP, where Windows writes
// the exception frame of a fault resumed in place. Translated code is built with -mno-red-zone.
extern "C" MKW_PPC_NO_INLINE uint64_t MKW_STATE_FREE_CALL SpillingLeaf(uint64_t a, uint64_t b, uint64_t c,
                                                                      uint64_t d) {
    const uint64_t v0 = a * 3, v1 = b * 5, v2 = c * 7, v3 = d * 11, v4 = a ^ d, v5 = b + c;
    MKW_TEST_CLOBBER_GPRS;
    g_guardedPage[0] = static_cast<uint8_t>(a);
    MKW_TEST_CLOBBER_GPRS;
    return v0 + (v1 << 1) + (v2 << 2) + (v3 << 3) + (v4 << 4) + (v5 << 5);
}

// Keeps ten doubles and two integers live across the call, so the Win64 caller holds them in its
// nonvolatile registers or saves them; either way they must come back unchanged.
__attribute__((noinline)) double CallWithLiveState(Exit exit, double seed) {
    double v[10];
    for (int i = 0; i < 10; ++i) v[i] = seed * (i + 2) + i;
    uint64_t a = static_cast<uint64_t>(seed) * 977u, b = a ^ 0x5A5A5A5A5A5A5A5Aull;
    const int result = StateFreeLeaf(exit, static_cast<int>(seed));
    double sum = result + static_cast<double>(a % 1000003u) + static_cast<double>(b % 1000033u);
    for (int i = 0; i < 10; ++i) sum += v[i] * (i + 1);
    return sum;
}

double Expected(double seed, int result) {
    uint64_t a = static_cast<uint64_t>(seed) * 977u, b = a ^ 0x5A5A5A5A5A5A5A5Aull;
    double sum = result + static_cast<double>(a % 1000003u) + static_cast<double>(b % 1000033u);
    for (int i = 0; i < 10; ++i) sum += (seed * (i + 2) + i) * (i + 1);
    return sum;
}

// The catching frame's own live doubles must survive the unwind through the System V frame.
__attribute__((noinline)) bool CatchWithLiveState(double seed) {
    double v[10];
    for (int i = 0; i < 10; ++i) v[i] = seed * (i + 3);
    try {
        CallWithLiveState(Exit::Throw, seed);
    } catch (const std::runtime_error&) {
        double sum = 0;
        for (int i = 0; i < 10; ++i) sum += v[i] * (i + 1);
        double expected = 0;
        for (int i = 0; i < 10; ++i) expected += seed * (i + 3) * (i + 1);
        return sum == expected;
    }
    return false;
}

} // namespace

// A translated leaf: clobbers every register System V lets it, then leaves the way gpr[4] asks.
MKW_TRANSLATED_ENTRY(TranslatedLeafForAbiTest)
extern "C" MKW_PPC_NO_INLINE void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(TranslatedLeafForAbiTest)(
    CpuContext* MKW_RESTRICT ctx) {
    asm volatile("pcmpeqd %%xmm6, %%xmm6\n\tmovdqa %%xmm6, %%xmm7\n\tmovdqa %%xmm6, %%xmm8\n\t"
                 "movdqa %%xmm6, %%xmm9\n\tmovdqa %%xmm6, %%xmm10\n\tmovdqa %%xmm6, %%xmm11\n\t"
                 "movdqa %%xmm6, %%xmm12\n\tmovdqa %%xmm6, %%xmm13\n\tmovdqa %%xmm6, %%xmm14\n\t"
                 "movdqa %%xmm6, %%xmm15\n\tmovq $-1, %%rsi\n\tmovq $-1, %%rdi"
                 ::: "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14",
                     "xmm15", "rsi", "rdi", "memory");
    const auto exit = static_cast<Exit>(ctx->gpr[4]);
    if (exit == Exit::Fault) g_guardedPage[0] = static_cast<uint8_t>(ctx->gpr[3]);
    LeaveFromWin64(exit);
    ctx->gpr[3] += 1;
}

// A translated caller entering the leaf's body directly, the way a lowered direct call does.
MKW_TRANSLATED_ENTRY(TranslatedCallerForAbiTest)
extern "C" MKW_PPC_NO_INLINE void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(TranslatedCallerForAbiTest)(
    CpuContext* MKW_RESTRICT ctx) {
    MKW_TRANSLATED_BODY(TranslatedLeafForAbiTest)(ctx);
    ctx->gpr[3] += 1;
}

namespace {

enum class Route { PublicEntry, BodyToBody, RawDispatchBody };
constexpr Route kRoutes[] = {Route::PublicEntry, Route::BodyToBody, Route::RawDispatchBody};
constexpr uint32_t kRouteIncrement[] = {1, 2, 1};

volatile double g_liveDoubles[10] = {1.5, -2.25, 3.0, 4.75, -5.5, 6.125, 7.0, -8.5, 9.25, 10.0};
volatile uint64_t g_liveIntegers[8] = {0x1111, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666, 0x7777, 0x8888};

// Enters a translated body by one route. Ten doubles and eight integers loaded from volatile
// memory stay live across the call, more than the Win64 callee-saved GPRs other than RSI and RDI
// can hold, so the caller keeps them in XMM6-XMM15, RSI and RDI or saves them itself.
__attribute__((noinline)) bool CallTranslatedWithLiveState(Route route, Exit exit, uint32_t value, uint32_t* result) {
    double d[10];
    uint64_t n[8];
    for (int i = 0; i < 10; ++i) d[i] = g_liveDoubles[i];
    for (int i = 0; i < 8; ++i) n[i] = g_liveIntegers[i];
    CpuContext ctx{};
    ctx.gpr[3] = value;
    ctx.gpr[4] = static_cast<uint32_t>(exit);
    if (route == Route::PublicEntry) {
        TranslatedLeafForAbiTest(&ctx);
    } else if (route == Route::BodyToBody) {
        TranslatedCallerForAbiTest(&ctx);
    } else {
        const RawDispatchRecord record{0x80001000u, &TranslatedLeafForAbiTest, 0u, false,
                                       MKW_TRANSLATED_BODY_POINTER(TranslatedLeafForAbiTest)};
        InvokeRawDispatchRecord(&record, &ctx);
    }
    *result = ctx.gpr[3];
    bool intact = true;
    for (int i = 0; i < 10; ++i) intact &= d[i] == g_liveDoubles[i];
    for (int i = 0; i < 8; ++i) intact &= n[i] == g_liveIntegers[i];
    return intact;
}

// The catching frame's own live state must survive the unwind through the translated frames.
__attribute__((noinline)) bool CatchTranslatedWithLiveState(Route route) {
    double d[10];
    uint64_t n[8];
    for (int i = 0; i < 10; ++i) d[i] = g_liveDoubles[i] * 3;
    for (int i = 0; i < 8; ++i) n[i] = g_liveIntegers[i] * 5;
    try {
        uint32_t result = 0;
        CallTranslatedWithLiveState(route, Exit::Throw, 1, &result);
    } catch (const std::runtime_error&) {
        bool intact = true;
        for (int i = 0; i < 10; ++i) intact &= d[i] == g_liveDoubles[i] * 3;
        for (int i = 0; i < 8; ++i) intact &= n[i] == g_liveIntegers[i] * 5;
        return intact;
    }
    return false;
}

void CheckTranslatedBodies() {
    Require(MKW_TRANSLATED_BODY_IS_DISTINCT == 1, "translated bodies are System V on Windows x64");
    Require(MKW_TRANSLATED_BODY_POINTER(TranslatedLeafForAbiTest) != nullptr, "raw dispatch records carry the body");
    for (const Route route : kRoutes) {
        const uint32_t increment = kRouteIncrement[static_cast<int>(route)];
        uint32_t result = 0;
        Require(CallTranslatedWithLiveState(route, Exit::Return, 41, &result) && result == 41 + increment,
                "translated body: normal return keeps Win64 nonvolatile registers");
        Require(CatchTranslatedWithLiveState(route), "translated body: exception unwinds through it");

        void* handler = AddVectoredExceptionHandler(1, CommitGuardedPage);
        result = 0;
        Require(CallTranslatedWithLiveState(route, Exit::Fault, 23, &result) && result == 23 + increment,
                "translated body: fault resumed in place");
        Require(g_guardedPage[0] == 23, "translated body: faulting store completed");
        DWORD old = 0;
        VirtualProtect(const_cast<uint8_t*>(g_guardedPage), 4096, PAGE_NOACCESS, &old);
        RemoveVectoredExceptionHandler(handler);

        g_walkCaller = reinterpret_cast<void*>(&CallTranslatedWithLiveState);
        g_walkFoundCaller = false;
        CallTranslatedWithLiveState(route, Exit::Walk, 5, &result);
        Require(g_walkFoundCaller, "translated body: stack walk unwinds through it");

        double live[10];
        for (int i = 0; i < 10; ++i) live[i] = g_liveDoubles[i] * 7;
        if (setjmp(g_jump) == 0) {
            CallTranslatedWithLiveState(route, Exit::Jump, 9, &result);
            Require(false, "translated body: longjmp returned");
        } else {
            bool intact = true;
            for (int i = 0; i < 10; ++i) intact &= live[i] == g_liveDoubles[i] * 7;
            Require(intact, "translated body: longjmp through it");
        }
    }
}

} // namespace

int main() {
    Require(CallWithLiveState(Exit::Return, 41.0) == Expected(41.0, 42), "normal return");

    Require(CatchWithLiveState(17.0), "exception through a System V frame");

    g_guardedPage = static_cast<volatile uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS));
    void* handler = AddVectoredExceptionHandler(1, CommitGuardedPage);
    Require(CallWithLiveState(Exit::Fault, 23.0) == Expected(23.0, 24), "fault resumed in a System V frame");
    Require(g_guardedPage[0] == 23, "faulting store completed");
    DWORD old = 0;
    VirtualProtect(const_cast<uint8_t*>(g_guardedPage), 4096, PAGE_NOACCESS, &old);
    const uint64_t a = 0x1111, b = 0x2222, c = 0x3333, d = 0x4444;
    Require(SpillingLeaf(a, b, c, d) ==
                a * 3 + (b * 5 << 1) + (c * 7 << 2) + (d * 11 << 3) + ((a ^ d) << 4) + ((b + c) << 5),
            "spills survive a fault resumed in a call-free System V leaf");
    RemoveVectoredExceptionHandler(handler);

    g_walkCaller = reinterpret_cast<void*>(&CallWithLiveState);
    CallWithLiveState(Exit::Walk, 5.0);
    Require(g_walkFoundCaller, "stack walk unwinds through a System V frame");

    volatile double seed = 9.0;
    double live[10];
    for (int i = 0; i < 10; ++i) live[i] = seed * (i + 5);
    if (setjmp(g_jump) == 0) {
        CallWithLiveState(Exit::Jump, seed);
        Require(false, "longjmp returned");
    } else {
        double sum = 0, expected = 0;
        for (int i = 0; i < 10; ++i) {
            sum += live[i];
            expected += 9.0 * (i + 5);
        }
        Require(sum == expected, "longjmp through a System V frame");
    }

    CheckTranslatedBodies();

    if (g_failures == 0) std::printf("state-free ABI checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
