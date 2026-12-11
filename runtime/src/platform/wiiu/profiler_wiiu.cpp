// Sampling profiler for the Wii U build (performance aid).
//
// When sd:/wiiu/apps/Wiicompiled/profile exists, a periodic OS alarm on the core of each chosen
// thread (by default the game's "Default Core 1") records where that thread is. Cafe OS runs
// alarm callbacks on its own alarm thread of the core that set the alarm, so the callback
// preempts the sampled thread, whose full context has just been saved: program counter, link
// register and stack back chain are exact. When the thread was blocked instead, the sample shows
// where it waits. (Suspending a thread from another core is no use: OSSuspendThread takes
// 10-25 ms to take effect there.)
//
// The file holds "<delay s> <duration s> <interval us> [thread name[,thread name...]]" (default
// "60 30 1000 Default Core 1"), at most one thread per core. After the run it writes profile.bin
// next to it; wiiu/tools/profile_report.py turns that into a report. Nothing runs when the file
// is absent.
#include <coreinit/alarm.h>
#include <coreinit/core.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

#define PROF_LOG(...) std::fprintf(stderr, __VA_ARGS__)

constexpr const char* kFlagPath = "/vol/external01/wiiu/apps/Wiicompiled/profile";
constexpr const char* kOutPath = "/vol/external01/wiiu/apps/Wiicompiled/profile.bin";
constexpr uint32_t kMaxFrames = 8;
constexpr uint32_t kStackSize = 64 * 1024;
constexpr uint32_t kCores = 3;

struct Sample {
    uint32_t thread;
    uint32_t pc;
    uint32_t lr;
    uint32_t depth; // low byte: frames recorded; bits 16-23: the thread's OSThreadState
    uint32_t frames[kMaxFrames];
};

// One sampled thread. Only the alarm callbacks of its core write to it, and they do not nest.
struct Target {
    char name[32] = {};
    OSThread* thread = nullptr;
    uint32_t core = 0;
    Sample* samples = nullptr;
    uint32_t capacity = 0;
    uint32_t count = 0;
    uint32_t dropped = 0;
    OSAlarm alarm;
    OSThread alarmThread;
};

uint32_t g_delayS = 60;
uint32_t g_durationS = 30;
uint32_t g_intervalUs = 1000;
char g_names[128] = "Default Core 1";
Target g_targets[kCores];
uint32_t g_targetCount = 0;
uint32_t g_wrongCore = 0;

bool InStack(const OSThread* thread, uint32_t address) {
    const auto top = reinterpret_cast<uintptr_t>(thread->stackStart);
    const auto bottom = reinterpret_cast<uintptr_t>(thread->stackEnd);
    return address >= bottom && address + 8 <= top && (address & 3) == 0;
}

// Runs on the alarm thread of the target's core, which has just preempted (or found blocked) the
// target. No locks, no allocation, no I/O.
void OnAlarm(OSAlarm* alarm, OSContext*) {
    Target& target = *static_cast<Target*>(OSGetAlarmUserData(alarm));
    if (OSGetCoreId() != target.core) {
        ++g_wrongCore;
        return;
    }
    if (target.count >= target.capacity) {
        ++target.dropped;
        return;
    }
    OSThread* thread = target.thread;
    const OSContext& context = thread->context;
    Sample& sample = target.samples[target.count++];
    sample.thread = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(thread));
    sample.pc = context.srr0;
    sample.lr = context.lr;
    uint32_t depth = 0;
    // Back chain: each frame's first word points at the caller's frame, whose second word
    // holds the return address into the caller.
    uint32_t frame = context.gpr[1];
    for (; depth < kMaxFrames && InStack(thread, frame); ++depth) {
        const uint32_t next = reinterpret_cast<const uint32_t*>(frame)[0];
        if (next <= frame || !InStack(thread, next)) {
            break;
        }
        sample.frames[depth] = reinterpret_cast<const uint32_t*>(next)[1];
        frame = next;
    }
    sample.depth = depth | (static_cast<uint32_t>(thread->state) << 16);
}

OSThread* FindThread(const char* name) {
    OSThread* head = OSGetCurrentThread();
    while (head->activeLink.prev != nullptr) {
        head = head->activeLink.prev;
    }
    int guard = 0;
    for (OSThread* thread = head; thread != nullptr && guard < 128; thread = thread->activeLink.next, ++guard) {
        const char* threadName = OSGetThreadName(thread);
        if (threadName != nullptr && std::strcmp(threadName, name) == 0) {
            return thread;
        }
    }
    return nullptr;
}

// Runs on the target's core: alarms fire on the core that set them.
int AlarmThreadEntry(int, void* argument) {
    Target& target = *static_cast<Target*>(argument);
    OSCreateAlarm(&target.alarm);
    OSSetAlarmUserData(&target.alarm, &target);
    const OSTime interval = OSMicrosecondsToTicks(g_intervalUs);
    OSSetPeriodicAlarm(&target.alarm, OSGetTime() + interval, interval, OnAlarm);
    OSSleepTicks(OSSecondsToTicks(g_durationS));
    OSCancelAlarm(&target.alarm);
    return 0;
}

void WriteProfile() {
    FILE* file = std::fopen(kOutPath, "wb");
    if (file == nullptr) {
        PROF_LOG("[prof] cannot write %s\n", kOutPath);
        return;
    }
    // Big-endian, like the console: magic, version 3, interval, target count; then per target its
    // core, thread pointer, name, sample count, dropped count and samples.
    const uint32_t header[4] = {0x57435046u /* WCPF */, 3u, g_intervalUs, g_targetCount};
    std::fwrite(header, sizeof(header), 1, file);
    for (uint32_t i = 0; i < g_targetCount; ++i) {
        const Target& target = g_targets[i];
        const uint32_t head[2] = {target.core, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(target.thread))};
        std::fwrite(head, sizeof(head), 1, file);
        std::fwrite(target.name, sizeof(target.name), 1, file);
        const uint32_t counts[2] = {target.count, target.dropped};
        std::fwrite(counts, sizeof(counts), 1, file);
        std::fwrite(target.samples, sizeof(Sample), target.count, file);
        PROF_LOG("[prof] '%s' on core %u: %u samples (dropped %u)\n", target.name, target.core, target.count,
                 target.dropped);
    }
    std::fclose(file);
    PROF_LOG("[prof] wrote profile.bin (wrong core %u)\n", g_wrongCore);
}

// Finds the named threads and gets a target ready for each one on a core not taken yet.
void FindTargets() {
    bool coreTaken[kCores] = {};
    for (char* name = std::strtok(g_names, ","); name != nullptr; name = std::strtok(nullptr, ",")) {
        while (*name == ' ') ++name;
        OSThread* thread = FindThread(name);
        if (thread == nullptr) {
            PROF_LOG("[prof] no thread named '%s'\n", name);
            continue;
        }
        const uint32_t affinity = static_cast<uint32_t>(thread->attr) & 7u;
        const uint32_t core = affinity & 1u ? 0 : affinity & 2u ? 1 : 2;
        if ((affinity & (affinity - 1u)) != 0) {
            PROF_LOG("[prof] '%s' may run on several cores (affinity %x); sampling core %u\n", name, affinity, core);
        }
        if (coreTaken[core] || g_targetCount == kCores) {
            PROF_LOG("[prof] skipping '%s': core %u already sampled\n", name, core);
            continue;
        }
        coreTaken[core] = true;
        Target& target = g_targets[g_targetCount];
        std::strncpy(target.name, name, sizeof(target.name) - 1);
        target.thread = thread;
        target.core = core;
        target.capacity = g_durationS * (1000000u / g_intervalUs) + 1000u;
        target.samples = static_cast<Sample*>(std::malloc(sizeof(Sample) * target.capacity));
        if (target.samples == nullptr) {
            PROF_LOG("[prof] out of memory for '%s'\n", name);
            continue;
        }
        ++g_targetCount;
    }
}

int StarterEntry(int, void*) {
    OSSleepTicks(OSSecondsToTicks(g_delayS));
    FindTargets();
    uint32_t started = 0;
    for (uint32_t i = 0; i < g_targetCount; ++i) {
        Target& target = g_targets[i];
        auto* stack = static_cast<uint8_t*>(std::aligned_alloc(16, kStackSize));
        if (stack == nullptr ||
            !OSCreateThread(&target.alarmThread, AlarmThreadEntry, 0, &target, stack + kStackSize, kStackSize, 16,
                            static_cast<OSThreadAttributes>(1u << target.core))) {
            PROF_LOG("[prof] could not start the alarm thread for '%s'\n", target.name);
            target.count = 0;
            continue;
        }
        OSSetThreadName(&target.alarmThread, "Profiler alarm");
        PROF_LOG("[prof] sampling '%s' every %u us for %u s on core %u\n", target.name, g_intervalUs, g_durationS,
                 target.core);
        OSResumeThread(&target.alarmThread);
        ++started;
    }
    if (started == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < g_targetCount; ++i) {
        int result = 0;
        OSJoinThread(&g_targets[i].alarmThread, &result);
    }
    WriteProfile();
    return 0;
}

struct Profiler {
    Profiler() {
        FILE* file = std::fopen(kFlagPath, "rb");
        if (file == nullptr) {
            return;
        }
        char line[160] = {};
        std::fgets(line, sizeof(line), file);
        std::fclose(file);
        unsigned delayS = 60, durationS = 30, intervalUs = 1000;
        int used = 0;
        if (std::sscanf(line, "%u %u %u %n", &delayS, &durationS, &intervalUs, &used) >= 3 && line[used] != '\0') {
            std::strncpy(g_names, line + used, sizeof(g_names) - 1);
            for (char* end = g_names + std::strlen(g_names);
                 end > g_names && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ');) {
                *--end = '\0';
            }
        }
        g_delayS = delayS;
        g_durationS = durationS == 0 || durationS > 300 ? 30 : durationS;
        g_intervalUs = intervalUs < 100 ? 100 : intervalUs;
        static OSThread starter;
        auto* stack = static_cast<uint8_t*>(std::aligned_alloc(16, kStackSize));
        if (stack == nullptr ||
            !OSCreateThread(&starter, StarterEntry, 0, nullptr, stack + kStackSize, kStackSize, 16,
                            OS_THREAD_ATTRIB_AFFINITY_CPU0)) {
            PROF_LOG("[prof] could not start the profiler\n");
            return;
        }
        OSSetThreadName(&starter, "Profiler");
        OSResumeThread(&starter);
    }
};

Profiler g_profiler;

} // namespace
