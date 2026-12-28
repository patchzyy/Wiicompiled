#include "gx_interrupts.h"

#include "abi_bridge.h"
#include "guest_interrupt_context.h"
#include "gx_internal.h"
#include "hle_stubs.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kInterruptHandlerTable = 0x80003040u;
constexpr uint32_t kCurrentContext = 0x800000D4u;
constexpr uint32_t kCpInterrupt = 0x11u;
constexpr uint32_t kTokenInterrupt = 0x12u;
constexpr uint32_t kFinishInterrupt = 0x13u;

// exception vectors that nothing installs here, 0x100 bytes for each block of registers.
constexpr uint32_t kPiRegs = 0x80001000u;
constexpr uint32_t kCpRegs = 0x80001100u;
constexpr uint32_t kPeRegs = 0x80001200u;
constexpr uint32_t kMemRegs = 0x80001300u;
constexpr uint32_t kCpStatus = kCpRegs;
constexpr uint32_t kCpControl = kCpRegs + 0x02u;
constexpr uint32_t kCpBreakPoint = kCpRegs + 0x3Cu;
constexpr uint32_t kPeToken = kPeRegs + 0x0Eu;
constexpr uint16_t kCpIdle = 0x000Cu;
constexpr uint16_t kCpAtBreakPoint = 0x0010u;
constexpr uint16_t kCpBreakPointEnabled = 0x0022u; // stop there and interrupt

struct Event {
    uint32_t interrupt;
    uint16_t value = 0; // the token, or which break point was reached
};

std::mutex g_mutex;
std::vector<Event> g_events;
std::atomic<bool> g_pending{false};
std::atomic<uint16_t> g_lastToken{0};
uint16_t g_breakPoint = 0; // guest thread only
void (*g_publish)() = nullptr;

void Post(Event event) {
    std::lock_guard lock(g_mutex);
    g_events.push_back(event);
    g_pending.store(true, std::memory_order_release);
}

std::vector<Event> TakeEvents() {
    std::lock_guard lock(g_mutex);
    g_pending.store(false, std::memory_order_relaxed);
    return std::exchange(g_events, {});
}

// the game may have disabled or moved the break point since
bool IsBreakPointCurrent(uint16_t id) {
    return id == g_breakPoint &&
           (Memory::Read16(kCpControl) & kCpBreakPointEnabled) == kCpBreakPointEnabled;
}

void RunHandler(CpuContext* cpu, const Event& event) {
    const uint32_t handler = Memory::Read32(kInterruptHandlerTable + event.interrupt * 4u);
    const bool breakPoint = event.interrupt == kCpInterrupt;
    if (event.interrupt == kTokenInterrupt) {
        Memory::Write16(kPeToken, event.value);
    }
    if (handler == 0 || (breakPoint && !IsBreakPointCurrent(event.value))) {
        return;
    }
    if (breakPoint) {
        Memory::Write16(kCpStatus, kCpIdle | kCpAtBreakPoint);
    }
    cpu->gpr[3] = event.interrupt;
    cpu->gpr[4] = Memory::Read32(kCurrentContext);
    InvokeIndirectCpu(handler, cpu);
    if (breakPoint) {
        Memory::Write16(kCpStatus, kCpIdle);
    }
}

} // namespace

namespace GxInterrupts {

void Init(void (*publish)()) {
    g_publish = publish;
    std::memset(Memory::GetPointer(kPiRegs, 0x400), 0, 0x400);
    Memory::Write16(kCpStatus, kCpIdle);
    Memory::TryWrite32(GUEST_ADDRESS(__piReg), kPiRegs);
    Memory::TryWrite32(GUEST_ADDRESS(__cpReg), kCpRegs);
    Memory::TryWrite32(GUEST_ADDRESS(__peReg), kPeRegs);
    Memory::TryWrite32(GUEST_ADDRESS(__memReg), kMemRegs);
    GXSetDrawDoneCallback([] { Post({kFinishInterrupt}); });
}

void PostToken(uint16_t token) {
    g_lastToken.store(token, std::memory_order_release);
    Post({kTokenInterrupt, token});
}

uint16_t ArmBreakPoint(uint32_t address, uint16_t control) {
    Memory::Write16(kCpBreakPoint, static_cast<uint16_t>(address));
    Memory::Write16(kCpBreakPoint + 2u, static_cast<uint16_t>((address >> 16) & 0x3FFFu));
    Memory::Write16(kCpControl, control);
    return ++g_breakPoint;
}

void ReachBreakPoint(uint16_t id) {
    Post({kCpInterrupt, id});
}

uint16_t LastToken() {
    return g_lastToken.load(std::memory_order_acquire);
}

bool Process(CpuContext* cpu) {
    // a sleeping guest may be waiting for a finish still buffered on this thread
    if (g_publish) g_publish();
    if (!g_pending.load(std::memory_order_acquire)) {
        return false;
    }
    for (const Event& event : TakeEvents()) {
        RunHandler(cpu, event);
    }
    return true;
}

void FinishDraw() {
    GuestInterruptCallbackContext interrupt;
    bool finished = false;
    for (const Event& event : TakeEvents()) {
        RunHandler(interrupt.get(), event);
        finished |= event.interrupt == kFinishInterrupt;
    }
    if (!finished) {
        RunHandler(interrupt.get(), {kFinishInterrupt});
    }
}

} // namespace GxInterrupts
