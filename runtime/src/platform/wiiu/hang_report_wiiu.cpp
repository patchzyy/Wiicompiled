// Hang reports for the Wii U build (debugging aid).
//
// When sd:/wiiu/apps/Wiicompiled/hang_report exists, a background thread writes every Cafe OS
// thread's program counter, link register and stack back chain to stderr every ten
// seconds. Cemu shows that log in log.txt; powerpc-eabi-addr2line -f -C -e WiiCompiled.elf
// turns the addresses into functions. Nothing runs when the file is absent.
#include <coreinit/debug.h>
#include <coreinit/thread.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <thread>

namespace {

// stderr, so the reports also reach the UDP console mirror (OSReport does not).
#define HANG_LOG(...) std::fprintf(stderr, __VA_ARGS__)

constexpr int kMaxFrames = 24;
constexpr auto kInterval = std::chrono::seconds(10);

bool InStack(const OSThread* thread, uint32_t address) {
    const auto top = reinterpret_cast<uintptr_t>(thread->stackStart);
    const auto bottom = reinterpret_cast<uintptr_t>(thread->stackEnd);
    return address >= bottom && address + 8 <= top && (address & 3) == 0;
}

void ReportThread(OSThread* thread, bool self) {
    const char* name = OSGetThreadName(thread);
    const OSContext& context = thread->context;
    HANG_LOG("[hang] thread %p '%s' core-affinity=%x prio=%d state=%d%s pc=%08x lr=%08x sp=%08x\n",
             thread, name ? name : "?", static_cast<unsigned>(thread->attr), thread->priority,
             static_cast<int>(thread->state), self ? " (reporter)" : "", context.srr0, context.lr,
             context.gpr[1]);
    if (self) {
        return;
    }
    uint32_t frame = context.gpr[1];
    char line[512];
    int length = 0;
    for (int depth = 0; depth < kMaxFrames && InStack(thread, frame); ++depth) {
        const auto* words = reinterpret_cast<const uint32_t*>(frame);
        const uint32_t next = words[0];
        if (next <= frame || !InStack(thread, next)) {
            break;
        }
        const uint32_t savedLr = reinterpret_cast<const uint32_t*>(next)[1];
        length += snprintf(line + length, sizeof(line) - length, " %08x", savedLr);
        if (length >= static_cast<int>(sizeof(line)) - 12) {
            break;
        }
        frame = next;
    }
    if (length != 0) {
        HANG_LOG("[hang]   frames:%s\n", line);
    }
}

void ReportAllThreads() {
    OSThread* self = OSGetCurrentThread();
    OSThread* head = self;
    while (head->activeLink.prev != nullptr) {
        head = head->activeLink.prev;
    }
    int count = 0;
    for (OSThread* thread = head; thread != nullptr && count < 64; thread = thread->activeLink.next, ++count) {
        ReportThread(thread, thread == self);
    }
    HANG_LOG("[hang] %d thread(s)\n", count);
}

struct HangReporter {
    HangReporter() {
        std::error_code ec;
        if (!std::filesystem::exists("/vol/external01/wiiu/apps/Wiicompiled/hang_report", ec)) {
            return;
        }
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(kInterval);
                ReportAllThreads();
            }
        }).detach();
    }
};

HangReporter g_hangReporter;

} // namespace
