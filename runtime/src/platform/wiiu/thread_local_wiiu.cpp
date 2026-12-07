// Per-thread blocks for MKW_EMULATED_TLS; see include/platform/thread_local.h.
#include "platform/thread_local.h"

#include <coreinit/debug.h>
#include <coreinit/thread.h>

#include <cstdlib>

namespace MkwTls {
namespace {
// Slot 13 is the last one wut leaves to applications (14 and 15 are its own).
constexpr OSThreadSpecificID kBlockSlot = OS_THREAD_SPECIFIC_13;
std::atomic<uint32_t> g_nextIndex{1};
} // namespace

void** CurrentBlock() noexcept {
    void* block = OSGetThreadSpecific(kBlockSlot);
    if (block == nullptr) [[unlikely]] {
        block = std::calloc(kMaxSlots, sizeof(void*));
        if (block == nullptr)
            OSFatal("Wiicompiled: out of memory for thread-local storage");
        OSSetThreadSpecific(kBlockSlot, block);
    }
    return static_cast<void**>(block);
}

uint32_t AllocateIndex() noexcept {
    const uint32_t index = g_nextIndex.fetch_add(1, std::memory_order_relaxed);
    if (index >= kMaxSlots)
        OSFatal("Wiicompiled: more thread-local variables than MkwTls::kMaxSlots");
    return index;
}

} // namespace MkwTls
