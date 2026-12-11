// Per-thread blocks for MKW_EMULATED_TLS; see include/platform/thread_local.h.
#include "platform/thread_local.h"

#include <coreinit/debug.h>
#include <coreinit/thread.h>

#include <cstdlib>
#include <mutex>

namespace MkwTls {
namespace {
// Slot 13 is the last one wut leaves to applications (14 and 15 are its own).
constexpr OSThreadSpecificID kBlockSlot = OS_THREAD_SPECIFIC_13;
std::atomic<uint32_t> g_nextIndex{1};

using detail::g_stackCount;
using detail::g_stackHints;
using detail::g_stacks;
using detail::kHintCount;
using detail::kHintShift;
using detail::kMaxStacks;
using detail::StackRange;
std::mutex g_stackMutex;

void** BlockFromOs() noexcept {
    void* block = OSGetThreadSpecific(kBlockSlot);
    if (block == nullptr) [[unlikely]] {
        block = std::calloc(kMaxSlots, sizeof(void*));
        if (block == nullptr)
            OSFatal("Wiicompiled: out of memory for thread-local storage");
        OSSetThreadSpecific(kBlockSlot, block);
    }
    return static_cast<void**>(block);
}

inline void** Match(const StackRange& range, uintptr_t sp) noexcept {
    const uintptr_t low = range.low.load(std::memory_order_relaxed);
    if (sp - low < range.high.load(std::memory_order_relaxed) - low) {
        return range.block.load(std::memory_order_relaxed);
    }
    return nullptr;
}
} // namespace

// Writers publish a stack's bounds before its block and clear the block before the bounds, so a
// stack in use cannot be unregistered underneath code running on it. Threads on other cores look
// up their own stacks at the same time, so there is one hint per 64 KiB of stack address rather
// than one shared hint that kept being overwritten.
namespace detail {
StackRange g_stacks[kMaxStacks];
std::atomic<uint32_t> g_stackCount{0};
std::atomic<uint8_t> g_stackHints[kHintCount]{};

void** CurrentBlockSlow(uintptr_t sp) noexcept {
    const uint32_t count = g_stackCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; ++i) {
        if (void** block = Match(g_stacks[i], sp)) {
            g_stackHints[(sp >> kHintShift) & (kHintCount - 1u)].store(static_cast<uint8_t>(i),
                                                                         std::memory_order_relaxed);
            return block;
        }
    }
    return BlockFromOs();
}
} // namespace detail

void RegisterStack(uintptr_t low, uintptr_t high) noexcept {
    if (low >= high)
        return;
    void** block = BlockFromOs();
    std::lock_guard<std::mutex> lock(g_stackMutex);
    const uint32_t count = g_stackCount.load(std::memory_order_relaxed);
    uint32_t slot = count;
    for (uint32_t i = 0; i < count; ++i) {
        if (g_stacks[i].block.load(std::memory_order_relaxed) == nullptr) {
            slot = i;
            break;
        }
    }
    if (slot == kMaxStacks)
        return; // Lookups from this stack take the OS path.
    g_stacks[slot].low.store(low, std::memory_order_relaxed);
    g_stacks[slot].high.store(high, std::memory_order_relaxed);
    g_stacks[slot].block.store(block, std::memory_order_release);
    if (slot == count)
        g_stackCount.store(count + 1, std::memory_order_release);
}

void UnregisterStack(uintptr_t low) noexcept {
    std::lock_guard<std::mutex> lock(g_stackMutex);
    const uint32_t count = g_stackCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; ++i) {
        if (g_stacks[i].block.load(std::memory_order_relaxed) != nullptr &&
            g_stacks[i].low.load(std::memory_order_relaxed) == low) {
            g_stacks[i].block.store(nullptr, std::memory_order_release);
            g_stacks[i].low.store(0, std::memory_order_relaxed);
            g_stacks[i].high.store(0, std::memory_order_relaxed);
            return;
        }
    }
}

void RegisterCurrentThreadStack() noexcept {
    const OSThread* thread = OSGetCurrentThread();
    // stackStart is the top of the stack, stackEnd its lowest address.
    RegisterStack(reinterpret_cast<uintptr_t>(thread->stackEnd),
                  reinterpret_cast<uintptr_t>(thread->stackStart));
}

void UnregisterCurrentThreadStack() noexcept {
    UnregisterStack(reinterpret_cast<uintptr_t>(OSGetCurrentThread()->stackEnd));
}

uint32_t AllocateIndex() noexcept {
    const uint32_t index = g_nextIndex.fetch_add(1, std::memory_order_relaxed);
    if (index >= kMaxSlots)
        OSFatal("Wiicompiled: more thread-local variables than MkwTls::kMaxSlots");
    return index;
}

} // namespace MkwTls
