#include "gx_interrupts.h"

#include "abi_bridge.h"
#include "guest_interrupt_context.h"
#include "gx_internal.h"
#include "hle_stubs.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kInterruptHandlerTable = 0x80003040u;
constexpr uint32_t kCurrentContext = 0x800000D4u;
constexpr uint32_t kTokenInterrupt = 0x12u;
constexpr uint32_t kFinishInterrupt = 0x13u;

// exception vectors that nothing installs here, 0x100 bytes for each block of registers.
constexpr uint32_t kPiRegs = 0x80001000u;
constexpr uint32_t kCpRegs = 0x80001100u;
constexpr uint32_t kPeRegs = 0x80001200u;
constexpr uint32_t kMemRegs = 0x80001300u;
constexpr uint32_t kCpStatus = kCpRegs;
constexpr uint32_t kPeToken = kPeRegs + 0x0Eu;
constexpr uint16_t kCpIdle = 0x000Cu;

// a token, or nothing for the end of a draw
using Event = std::optional<uint16_t>;

std::mutex g_mutex;
std::vector<Event> g_events;
std::atomic<bool> g_pending{false};
std::atomic<uint16_t> g_lastToken{0};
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

void RunHandler(CpuContext* cpu, Event event) {
    const uint32_t interrupt = event ? kTokenInterrupt : kFinishInterrupt;
    const uint32_t handler = Memory::Read32(kInterruptHandlerTable + interrupt * 4u);
    if (event) {
        Memory::Write16(kPeToken, *event);
    }
    if (handler == 0) {
        return;
    }
    cpu->gpr[3] = interrupt;
    cpu->gpr[4] = Memory::Read32(kCurrentContext);
    InvokeIndirectCpu(handler, cpu);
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
    GXSetDrawDoneCallback([] { Post(std::nullopt); });
}

void PostToken(uint16_t token) {
    g_lastToken.store(token, std::memory_order_release);
    Post(token);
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
    for (const Event event : TakeEvents()) {
        RunHandler(cpu, event);
    }
    return true;
}

void FinishDraw() {
    GuestInterruptCallbackContext interrupt;
    bool finished = false;
    for (const Event event : TakeEvents()) {
        RunHandler(interrupt.get(), event);
        finished |= !event;
    }
    if (!finished) {
        RunHandler(interrupt.get(), std::nullopt);
    }
}

} // namespace GxInterrupts
