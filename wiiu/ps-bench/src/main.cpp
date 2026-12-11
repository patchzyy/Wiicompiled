// Paired-single cost on the Espresso: the same kernel through the runtime's emulation
// helpers, as native paired-single assembly, and as plain C floats. See CMakeLists.txt.
#include "guest_abi/memory.h"
#include "isa/ppc_isa_quantized.h"

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#include <cstdint>
#include <cstring>
#include <exception>

#define LOG(...) WHBLogPrintf("[wiicompiled-wiiu] ps-bench: " __VA_ARGS__)

extern "C" void NativeKernel(const void* mtx, const void* in, void* out, uint32_t count);
extern "C" uint32_t ReadGqr0();

// The generic PSQ bodies for reserved GQR encodings; GQR 0 never reaches them.
extern "C" double PPC_PsqL(uint32_t, uint32_t, uint32_t) { return 0.0; }
extern "C" void PPC_PsqSt(uint32_t, double, uint32_t, uint32_t) {}

namespace {
constexpr uint32_t kCount = 4096;
constexpr uint32_t kReps = 200;
constexpr uint32_t kMtx = 0x80200000u;
constexpr uint32_t kIn = 0x80210000u;
constexpr uint32_t kOutEmulated = 0x80300000u;
constexpr uint32_t kOutNative = 0x80340000u;
constexpr uint32_t kOutScalar = 0x80380000u;

// Kept out of the compiler's sight, as a guest GQR is in translated code.
volatile uint32_t g_gqr0 = 0;

// What translated code does for this kernel: psq_l/psq_st on guest addresses through the
// PSQ helpers, and ps_madd through the paired-single helper, with values as packed doubles.
__attribute__((noinline)) void EmulatedKernel(uint32_t mtx, uint32_t in, uint32_t out, uint32_t count) {
    const uint32_t gqr = g_gqr0;
    double m[8];
    for (uint32_t i = 0; i < 8; ++i) m[i] = PPC_PsqLGqrInline<0u, 0u>(gqr, mtx + i * 8u);
    for (uint32_t v = 0; v < count; ++v, in += 24u, out += 16u) {
        const double sx = PPC_PsqLGqrInline<0u, 0u>(gqr, in);
        const double sy = PPC_PsqLGqrInline<0u, 0u>(gqr, in + 8u);
        const double sz = PPC_PsqLGqrInline<0u, 0u>(gqr, in + 16u);
        double a = PPC_PsMaddInline(m[0], sx, m[3]);
        double b = PPC_PsMaddInline(m[4], sx, m[7]);
        a = PPC_PsMaddInline(m[1], sy, a);
        b = PPC_PsMaddInline(m[5], sy, b);
        a = PPC_PsMaddInline(m[2], sz, a);
        b = PPC_PsMaddInline(m[6], sz, b);
        PPC_PsqStGqrInline<0u, 0u>(gqr, out, a);
        PPC_PsqStGqrInline<0u, 0u>(gqr, out + 8u, b);
    }
}

// The best plain C can do: host pointers, single-precision fused multiply-adds.
__attribute__((noinline)) void ScalarKernel(const float* m, const float* in, float* out, uint32_t count) {
    for (uint32_t v = 0; v < count; ++v, in += 6, out += 4) {
        const float x = in[0], y = in[2], z = in[4];
        out[0] = __builtin_fmaf(m[4], z, __builtin_fmaf(m[2], y, __builtin_fmaf(m[0], x, m[6])));
        out[1] = __builtin_fmaf(m[5], z, __builtin_fmaf(m[3], y, __builtin_fmaf(m[1], x, m[7])));
        out[2] = __builtin_fmaf(m[12], z, __builtin_fmaf(m[10], y, __builtin_fmaf(m[8], x, m[14])));
        out[3] = __builtin_fmaf(m[13], z, __builtin_fmaf(m[11], y, __builtin_fmaf(m[9], x, m[15])));
    }
}

uint64_t Micros(OSTime ticks) { return static_cast<uint64_t>(OSTicksToMicroseconds(ticks)); }

void Run() {
    Memory::Init(Memory::Config::WiiDefaults());
    auto* mtx = reinterpret_cast<float*>(Memory::GetPointer(kMtx, 64));
    auto* in = reinterpret_cast<float*>(Memory::GetPointer(kIn, kCount * 24u));
    auto* outNative = Memory::GetPointer(kOutNative, kCount * 16u);
    auto* outScalar = Memory::GetPointer(kOutScalar, kCount * 16u);
    auto* outEmulated = Memory::GetPointer(kOutEmulated, kCount * 16u);
    if (!mtx || !in || !outNative || !outScalar || !outEmulated) {
        LOG("FAIL no host pointers for the buffers");
        return;
    }
    for (uint32_t i = 0; i < 16; ++i) mtx[i] = 0.25f + 0.125f * static_cast<float>(i);
    for (uint32_t v = 0; v < kCount; ++v) {
        const float x = 0.5f + static_cast<float>(v % 97), y = 1.0f - 0.01f * static_cast<float>(v % 53),
                    z = 3.0f + 0.001f * static_cast<float>(v);
        float* p = in + v * 6;
        p[0] = p[1] = x;
        p[2] = p[3] = y;
        p[4] = p[5] = z;
    }

    // Each runs once to warm the caches, then kReps times under the clock.
    EmulatedKernel(kMtx, kIn, kOutEmulated, kCount);
    OSTime t0 = OSGetSystemTime();
    for (uint32_t r = 0; r < kReps; ++r) EmulatedKernel(kMtx, kIn, kOutEmulated, kCount);
    const uint64_t emulatedUs = Micros(OSGetSystemTime() - t0);
    LOG("emulated (runtime helpers): %llu us", emulatedUs);

    ScalarKernel(mtx, in, reinterpret_cast<float*>(outScalar), kCount);
    t0 = OSGetSystemTime();
    for (uint32_t r = 0; r < kReps; ++r) ScalarKernel(mtx, in, reinterpret_cast<float*>(outScalar), kCount);
    const uint64_t scalarUs = Micros(OSGetSystemTime() - t0);
    LOG("plain C floats:             %llu us", scalarUs);

    const uint32_t gqr0 = ReadGqr0();
    LOG("UGQR0 = %08x", gqr0);
    if (gqr0 != 0) {
        LOG("UGQR0 is not plain float; skipping the native kernel");
        return;
    }
    NativeKernel(mtx, in, outNative, kCount);
    t0 = OSGetSystemTime();
    for (uint32_t r = 0; r < kReps; ++r) NativeKernel(mtx, in, outNative, kCount);
    const uint64_t nativeUs = Micros(OSGetSystemTime() - t0);
    LOG("native paired singles:      %llu us", nativeUs);

    LOG("vectors: %u x %u; emulated/native = %.2fx, emulated/plain C = %.2fx", kCount, kReps,
        nativeUs ? static_cast<double>(emulatedUs) / static_cast<double>(nativeUs) : 0.0,
        scalarUs ? static_cast<double>(emulatedUs) / static_cast<double>(scalarUs) : 0.0);
    LOG("results: native %s emulated, plain C %s emulated",
        std::memcmp(outNative, outEmulated, kCount * 16u) == 0 ? "==" : "!=",
        std::memcmp(outScalar, outEmulated, kCount * 16u) == 0 ? "==" : "!=");
}
} // namespace

int main(int, char**) {
    WHBProcInit();
    WHBLogCafeInit();
    WHBLogUdpInit();
    try {
        Run();
    } catch (const std::exception& e) {
        LOG("FAIL exception: %s", e.what());
    }
    LOG("done");
    while (WHBProcIsRunning()) OSSleepTicks(OSMillisecondsToTicks(100));
    WHBLogUdpDeinit();
    WHBLogCafeDeinit();
    WHBProcShutdown();
    return 0;
}
