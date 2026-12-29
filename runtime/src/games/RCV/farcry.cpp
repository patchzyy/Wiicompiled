#include "game_hooks.h"
#include "game_info.h"
#include "memory.h"

namespace {

bool DeferDiscCompletion(uint32_t block) {
    // these two callbacks only wake a queue, so an early interrupt loses the wakeup
    constexpr uint32_t fileReadCallback = 0x80019024u;
    constexpr uint32_t wakeStream = 0x80171884u;
    constexpr uint32_t wakeInstaller = 0x80168e1cu;
    uint32_t callback, queue, head;
    if (!block || !Memory::TryRead32(block + 0x28, callback) || callback != fileReadCallback ||
        !Memory::TryRead32(block + 0x38, callback)) return false;
    if (callback == wakeInstaller) {
        queue = kGame.sdaBase - 22640;
    } else if (callback != wakeStream || !Memory::TryRead32(block + 0x2c, queue)) {
        return false;
    }
    return queue && Memory::TryRead32(queue, head) && !head;
}

[[maybe_unused]] const bool installed = [] {
    if (std::string_view(kGame.id) == "RCVP41") {
        g_gameHooks.deferDiscCompletion = DeferDiscCompletion;
        g_gameHooks.pollSwapDuringPostRetrace = true;
    }
    return true;
}();

}
