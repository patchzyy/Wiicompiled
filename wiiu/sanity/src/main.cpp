// Wii U toolchain sanity check: logs via OSReport (Cemu log) and UDP (udplogserver),
// compiles a small GLSL shader pair with CafeGLSL to time the runtime compiler, and
// checks that the guest memory window of the Wii U runtime can be built with
// OSAllocVirtAddr + OSMapMemory (see runtime/src/guest_flat_memory_wiiu.cpp).
#include <cafeglsl/CafeGLSLCompiler.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memorymap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/proc.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>

#include <cstdint>
#include <cstring>

#define LOG(...) WHBLogPrintf("[wiicompiled-wiiu] " __VA_ARGS__)

static void TestCafeGlsl() {
    static const char *vs =
        "#version 330\nlayout(location=0) in vec4 aPos;\nlayout(location=1) in vec4 aCol;\nout vec4 vCol;\n"
        "void main(){ gl_Position = aPos; vCol = aCol; }\n";
    static const char *ps =
        "#version 330\nin vec4 vCol;\nuniform vec4 uTint;\nlayout(location=0) out vec4 oCol;\n"
        "void main(){ oCol = vCol * uTint; }\n";
    OSTime t0 = OSGetSystemTime();
    InitGLSLCompiler();
    OSTime t1 = OSGetSystemTime();
    LOG("CafeGLSL %s init in %d ms", GetGLSLCompilerVersion(), (int)OSTicksToMilliseconds(t1 - t0));
    static char log[1024];
    GX2VertexShader *v = nullptr; GX2PixelShader *f = nullptr;
    GX2ShaderMode mode = CompileShaderPair(vs, ps, GLSL_COMPILE_AUTO, &v, &f, log, sizeof(log), GLSL_COMPILER_FLAG_NONE);
    OSTime t2 = OSGetSystemTime();
    LOG("compile pair: mode=%d vs=%p (%u B) ps=%p (%u B) in %d ms", (int)mode, v,
        v ? v->size : 0, f, f ? f->size : 0, (int)OSTicksToMilliseconds(t2 - t1));
    if (log[0]) LOG("log: %s", log);
    FreeShaders(v, f);
    DestroyGLSLCompiler();
}

// Maps a heap block into the window at windowOffset. Returns the heap block or null.
static uint8_t *MapBacking(uint32_t window, uint32_t windowOffset, uint32_t size, const char *name) {
    size = (size + OS_PAGE_SIZE - 1) & ~(OS_PAGE_SIZE - 1);
    auto *heap = static_cast<uint8_t *>(MEMAllocFromDefaultHeapEx(size, OS_PAGE_SIZE));
    if (!heap) {
        LOG("mem: %s: heap alloc of %u bytes failed", name, size);
        return nullptr;
    }
    const uint32_t phys = OSEffectiveToPhysical(reinterpret_cast<uint32_t>(heap));
    const uint32_t physEnd = OSEffectiveToPhysical(reinterpret_cast<uint32_t>(heap) + size - 1);
    const bool contiguous = physEnd == phys + size - 1;
    const BOOL mapped = OSMapMemory(window + windowOffset, phys, size, OS_MAP_MEMORY_READ_WRITE);
    LOG("mem: %s: heap=%p phys=%08x contiguous=%d -> map at %08x: %s", name, heap, phys, contiguous,
        window + windowOffset, mapped ? "ok" : "FAILED");
    return mapped ? heap : nullptr;
}

static void TestGuestWindow() {
    uint32_t rangeBase = 0, rangeSize = 0;
    OSGetMapVirtAddrRange(&rangeBase, &rangeSize);
    LOG("mem: map range %08x + %08x", rangeBase, rangeSize);

    // Same layout as the runtime: offset = guest & 0x3FFFFFFF.
    constexpr uint32_t kWindowSize = 0x20200000u;
    const uint32_t window = OSAllocVirtAddr(0, kWindowSize, OS_PAGE_SIZE);
    LOG("mem: OSAllocVirtAddr(%08x) -> %08x", kWindowSize, window);
    if (!window) return;

    uint8_t *mem1 = MapBacking(window, 0x00000000u, 0x01A00000u, "MEM1+overlay");
    uint8_t *mem2 = MapBacking(window, 0x10000000u, 0x08000000u, "MEM2");
    uint8_t *lc = MapBacking(window, 0x20000000u, 0x00101000u, "locked cache");
    if (!mem1 || !mem2 || !lc) return;

    // Write through the window at guest 0x80001234 / 0x90004321, read back via the heap alias.
    auto *base = reinterpret_cast<uint8_t *>(window);
    const uint32_t a = 0x80001234u & 0x3FFFFFFFu, b = 0x90004321u & 0x3FFFFFFFu;
    std::memcpy(base + a, "MEM1", 4);
    std::memcpy(base + b, "MEM2", 4);
    const bool aliasOk = std::memcmp(mem1 + 0x1234, "MEM1", 4) == 0 &&
                         std::memcmp(mem2 + 0x4321, "MEM2", 4) == 0;
    LOG("mem: window/heap alias %s", aliasOk ? "OK" : "MISMATCH");

    OSTime t0 = OSGetSystemTime();
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 0x01800000u; i += 4) sum += *reinterpret_cast<volatile uint32_t *>(base + i);
    OSTime t1 = OSGetSystemTime();
    LOG("mem: read 24 MiB through window in %d ms (sum %08x)", (int)OSTicksToMilliseconds(t1 - t0), sum);
}

int main(int, char **) {
    WHBProcInit();
    WHBLogCafeInit();
    WHBLogUdpInit();
    LOG("hello from wut");

    TestCafeGlsl();
    TestGuestWindow();

    int frames = 0;
    while (WHBProcIsRunning()) {
        if (++frames % 60 == 0) LOG("alive %d s", frames / 60);
        OSSleepTicks(OSMillisecondsToTicks(16));
    }
    WHBLogUdpDeinit();
    WHBLogCafeDeinit();
    WHBProcShutdown();
    return 0;
}
