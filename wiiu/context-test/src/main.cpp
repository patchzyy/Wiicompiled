// Guest-fiber backend test for Wii U; see ../CMakeLists.txt.
#include "host_context.h"

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#include <cstdint>
#include <cstring>
#include <stdexcept>

#define LOG(...) WHBLogPrintf("[wiicompiled-wiiu] ctx-test: " __VA_ARGS__)

namespace {
int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) ++g_failures;
    LOG("%s %s", ok ? "ok  " : "FAIL", what);
}

// Same stack size the runtime gives each guest fiber (fiber_manager.cpp).
constexpr std::size_t kStackSize = 1024 * 1024;

HostContext::Handle g_scheduler = nullptr;

// --- ping-pong -------------------------------------------------------------
struct Worker {
    HostContext::Handle self = nullptr;
    uint32_t switches = 0;
    double value = 0.0;
    uint32_t id = 0;
};

void WorkerEntry(void* argument) {
    auto* worker = static_cast<Worker*>(argument);
    // Locals kept live across every switch, so the compiler holds some of them in
    // callee-saved registers (r14-r31, f14-f31) that libco must preserve.
    double a = 1.0 + worker->id, b = 0.5 * worker->id;
    uint32_t x = 0x1000u * worker->id, y = worker->id;
    for (;;) {
        a = a * 1.000001 + b;
        x = x * 1664525u + 1013904223u + y;
        ++worker->switches;
        worker->value = a + static_cast<double>(x & 0xFFFFu);
        HostContext::Switch(g_scheduler);
    }
}

// --- exceptions and recursion on a coroutine stack --------------------------
struct Probe {
    bool caught = false;
    uint32_t depthResult = 0;
};

[[gnu::noinline]] void ThrowFrom(int depth) {
    volatile char pad[64];
    pad[0] = static_cast<char>(depth);
    if (depth == 0) throw std::runtime_error("from coroutine");
    ThrowFrom(depth - 1);
    (void)pad[0];
}

[[gnu::noinline]] uint32_t Recurse(uint32_t depth) {
    volatile uint8_t frame[256];
    std::memset(const_cast<uint8_t*>(frame), static_cast<int>(depth), sizeof(frame));
    const uint32_t below = depth == 0 ? 0 : Recurse(depth - 1);
    return below + frame[depth % sizeof(frame)];
}

void ProbeEntry(void* argument) {
    auto* probe = static_cast<Probe*>(argument);
    try {
        ThrowFrom(16);
    } catch (const std::runtime_error& error) {
        probe->caught = std::strcmp(error.what(), "from coroutine") == 0;
    }
    // ~2400 frames of >256 bytes: well past a typical Cafe OS thread stack, well within 1 MiB.
    probe->depthResult = Recurse(2400);
    for (;;) HostContext::Switch(g_scheduler);
}

uint32_t ExpectedRecurse(uint32_t depth) {
    uint32_t sum = 0;
    for (uint32_t d = 0; d <= depth; ++d) sum += static_cast<uint8_t>(d);
    return sum;
}

void RunTests() {
    Check(HostContext::InitializeScheduler(&g_scheduler) && g_scheduler != nullptr, "scheduler initialized");
    Check(HostContext::IsCurrent(g_scheduler), "scheduler is current");

    Worker workers[3];
    for (uint32_t i = 0; i < 3; ++i) {
        workers[i].id = i + 1;
        workers[i].self = HostContext::Create(kStackSize, WorkerEntry, &workers[i]);
    }
    Check(workers[0].self && workers[1].self && workers[2].self, "3 contexts created (1 MiB stacks)");

    // Reference values computed without any switching.
    double expectA[3];
    uint32_t expectX[3];
    constexpr uint32_t kRounds = 100000;
    for (uint32_t i = 0; i < 3; ++i) {
        double a = 1.0 + workers[i].id, b = 0.5 * workers[i].id;
        uint32_t x = 0x1000u * workers[i].id, y = workers[i].id;
        for (uint32_t r = 0; r < kRounds; ++r) {
            a = a * 1.000001 + b;
            x = x * 1664525u + 1013904223u + y;
        }
        expectA[i] = a;
        expectX[i] = x;
    }

    // The scheduler keeps its own callee-saved state live across the switches too.
    double schedulerAcc = 3.25;
    uint32_t schedulerSum = 7;
    const OSTime t0 = OSGetSystemTime();
    for (uint32_t r = 0; r < kRounds; ++r) {
        for (uint32_t i = 0; i < 3; ++i) {
            HostContext::Switch(workers[i].self);
            schedulerAcc += 0.25;
            schedulerSum += i;
        }
    }
    const OSTime t1 = OSGetSystemTime();
    bool sequencesOk = true;
    for (uint32_t i = 0; i < 3; ++i) {
        sequencesOk = sequencesOk && workers[i].switches == kRounds &&
                      workers[i].value == expectA[i] + static_cast<double>(expectX[i] & 0xFFFFu);
    }
    Check(sequencesOk, "300k switches: every context's GPR/FPR state intact");
    Check(schedulerAcc == 3.25 + 0.25 * 3 * kRounds && schedulerSum == 7 + 3 * kRounds,
          "scheduler's own state intact");
    Check(HostContext::IsCurrent(g_scheduler), "back on the scheduler");
    const int64_t us = OSTicksToMicroseconds(t1 - t0);
    LOG("600k context switches in %d ms (%d ns per switch)", static_cast<int>(us / 1000),
        static_cast<int>(us * 1000 / (2 * 3 * kRounds)));

    Probe probe;
    HostContext::Handle probeContext = HostContext::Create(kStackSize, ProbeEntry, &probe);
    HostContext::Switch(probeContext);
    Check(probe.caught, "C++ exception thrown and caught on a coroutine stack");
    Check(probe.depthResult == ExpectedRecurse(2400), "deep recursion (~600 KiB) on a coroutine stack");

    HostContext::Destroy(probeContext);
    for (auto& worker : workers) HostContext::Destroy(worker.self);
    HostContext::ShutdownScheduler(g_scheduler);
    Check(true, "contexts destroyed, scheduler shut down");
}
} // namespace

int main(int, char**) {
    WHBProcInit();
    WHBLogCafeInit();
    WHBLogUdpInit();
    try {
        RunTests();
    } catch (const std::exception& e) {
        ++g_failures;
        LOG("FAIL exception: %s", e.what());
    }
    LOG("done: %d failure(s)", g_failures);

    while (WHBProcIsRunning()) {
        OSSleepTicks(OSMillisecondsToTicks(100));
    }
    WHBLogUdpDeinit();
    WHBLogCafeDeinit();
    WHBProcShutdown();
    return 0;
}
