// Sampling profiler for the Wii U build (performance aid).
//
// When sd:/wiiu/apps/Wiicompiled/profile exists, a periodic OS alarm on the core of one thread
// (by default the game's "Default Core 1") records where that thread is. Cafe OS runs alarm
// callbacks on its own alarm thread of the core that set the alarm, so the callback preempts the
// sampled thread, whose full context has just been saved: program counter, link register and
// stack back chain are exact. When the thread was blocked instead, the sample shows where it
// waits. (Suspending a thread from another core is no use: OSSuspendThread takes 10-25 ms to
// take effect there.)
//
// The file may hold "<delay s> <duration s> <interval us> [thread name]" (default
// "60 30 1000 Default Core 1"). After the run it writes profile.bin next to it;
// wiiu/tools/profile_report.py turns that into a report. Nothing runs when the file is absent.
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

struct Sample {
    uint32_t thread;
    uint32_t pc;
    uint32_t lr;
    uint32_t depth; // low byte: frames recorded; bits 16-23: the thread's OSThreadState
    uint32_t frames[kMaxFrames];
};

struct Settings {
    uint32_t delayS = 60;
    uint32_t durationS = 30;
    uint32_t intervalUs = 1000;
    char threadName[48] = "Default Core 1";
};

Settings g_settings;
OSThread* g_target = nullptr;
uint32_t g_core = 0;
Sample* g_samples = nullptr;
uint32_t g_capacity = 0;
uint32_t g_count = 0;     // only written by alarm callbacks on g_core, which do not nest
uint32_t g_dropped = 0;
uint32_t g_wrongCore = 0;

bool InStack(const OSThread* thread, uint32_t address) {
    const auto top = reinterpret_cast<uintptr_t>(thread->stackStart);
    const auto bottom = reinterpret_cast<uintptr_t>(thread->stackEnd);
    return address >= bottom && address + 8 <= top && (address & 3) == 0;
}

// Runs on the alarm thread of g_core, which has just preempted (or found blocked) the target.
// No locks, no allocation, no I/O.
void OnAlarm(OSAlarm*, OSContext*) {
    if (OSGetCoreId() != g_core) {
        ++g_wrongCore;
        return;
    }
    if (g_count >= g_capacity) {
        ++g_dropped;
        return;
    }
    OSThread* thread = g_target;
    const OSContext& context = thread->context;
    Sample& sample = g_samples[g_count++];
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
int AlarmThreadEntry(int, void*) {
    OSAlarm alarm;
    OSCreateAlarm(&alarm);
    const OSTime interval = OSMicrosecondsToTicks(g_settings.intervalUs);
    OSSetPeriodicAlarm(&alarm, OSGetTime() + interval, interval, OnAlarm);
    OSSleepTicks(OSSecondsToTicks(g_settings.durationS));
    OSCancelAlarm(&alarm);
    return 0;
}

void WriteProfile() {
    FILE* file = std::fopen(kOutPath, "wb");
    if (file == nullptr) {
        PROF_LOG("[prof] cannot write %s\n", kOutPath);
        return;
    }
    // Big-endian, like the console: magic, version, interval, core, thread count, then the
    // thread (pointer and name), then the sample count, dropped count and samples.
    const uint32_t header[5] = {0x57435046u /* WCPF */, 2u, g_settings.intervalUs, g_core, 1u};
    std::fwrite(header, sizeof(header), 1, file);
    char name[32] = {};
    std::strncpy(name, g_settings.threadName, sizeof(name) - 1);
    const uint32_t target = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_target));
    std::fwrite(&target, 4, 1, file);
    std::fwrite(name, sizeof(name), 1, file);
    const uint32_t counts[2] = {g_count, g_dropped};
    std::fwrite(counts, sizeof(counts), 1, file);
    std::fwrite(g_samples, sizeof(Sample), g_count, file);
    std::fclose(file);
    PROF_LOG("[prof] wrote %u samples of '%s' on core %u (dropped %u, wrong core %u) to profile.bin\n", g_count,
             g_settings.threadName, g_core, g_dropped, g_wrongCore);
}

int StarterEntry(int, void*) {
    OSSleepTicks(OSSecondsToTicks(g_settings.delayS));
    g_target = FindThread(g_settings.threadName);
    if (g_target == nullptr) {
        PROF_LOG("[prof] no thread named '%s'\n", g_settings.threadName);
        return 0;
    }
    const uint32_t affinity = static_cast<uint32_t>(g_target->attr) & 7u;
    g_core = affinity & 1u ? 0 : affinity & 2u ? 1 : 2;
    if ((affinity & (affinity - 1u)) != 0) {
        PROF_LOG("[prof] '%s' may run on several cores (affinity %x); sampling core %u\n", g_settings.threadName,
                 affinity, g_core);
    }
    g_capacity = g_settings.durationS * (1000000u / g_settings.intervalUs) + 1000u;
    g_samples = static_cast<Sample*>(std::malloc(sizeof(Sample) * g_capacity));
    auto* stack = static_cast<uint8_t*>(std::aligned_alloc(16, kStackSize));
    if (g_samples == nullptr || stack == nullptr) {
        PROF_LOG("[prof] out of memory\n");
        return 0;
    }
    static OSThread alarmThread;
    if (!OSCreateThread(&alarmThread, AlarmThreadEntry, 0, nullptr, stack + kStackSize, kStackSize, 16,
                        static_cast<OSThreadAttributes>(1u << g_core))) {
        PROF_LOG("[prof] could not start the alarm thread\n");
        return 0;
    }
    OSSetThreadName(&alarmThread, "Profiler alarm");
    PROF_LOG("[prof] sampling '%s' every %u us for %u s on core %u\n", g_settings.threadName,
             g_settings.intervalUs, g_settings.durationS, g_core);
    OSResumeThread(&alarmThread);
    int result = 0;
    OSJoinThread(&alarmThread, &result);
    WriteProfile();
    return 0;
}

struct Profiler {
    Profiler() {
        FILE* file = std::fopen(kFlagPath, "rb");
        if (file == nullptr) {
            return;
        }
        char line[128] = {};
        std::fgets(line, sizeof(line), file);
        std::fclose(file);
        unsigned delayS = 60, durationS = 30, intervalUs = 1000;
        int used = 0;
        if (std::sscanf(line, "%u %u %u %n", &delayS, &durationS, &intervalUs, &used) >= 3 && line[used] != '\0') {
            std::strncpy(g_settings.threadName, line + used, sizeof(g_settings.threadName) - 1);
            for (char* end = g_settings.threadName + std::strlen(g_settings.threadName);
                 end > g_settings.threadName && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ');) {
                *--end = '\0';
            }
        }
        g_settings.delayS = delayS;
        g_settings.durationS = durationS == 0 || durationS > 300 ? 30 : durationS;
        g_settings.intervalUs = intervalUs < 100 ? 100 : intervalUs;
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
