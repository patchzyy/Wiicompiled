#include "nand_internal.h"
#include "guest_callback_state.h"
#include "gx_guest_write.h"

// Guest callback dispatch: host NAND work completes synchronously, so an "async" call just
// queues its guest completion callback here and an HLE pump dispatches it later.

struct PendingNandCallback {
    uint32_t callbackPtr = 0;
    int32_t result = 0;
    uint32_t commandBlock = 0;
    // Async close: held until the commit is done; on success openFlag becomes closedFlag.
    std::shared_ptr<NandCommit::Pending> commit;
    uint32_t fileInfoPtr = 0;
    uint8_t closedFlag = 0;
    int32_t fd = -1;
    bool ownsCommandBlock = false;
};

static std::mutex g_pendingNandCallbackMutex;
static std::deque<PendingNandCallback> g_pendingNandCallbacks;

static void DispatchNandCallback(CpuContext* cpu, uint32_t callbackPtr, int32_t result, uint32_t commandBlock) {
    if (callbackPtr == 0) {
        return;
    }

    // The callback signature is: void callback(int result, void* commandBlock)
    // We need to invoke it through the translated function system
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        LogNandError("InvokeNandCallback", "callback 0x%08X not found in registry", callbackPtr);
        return;
    }

    if (cpu) {
        // IOS/NAND completions are asynchronous side calls. Run them on a
        // scratch guest CPU context so callback argument setup and any
        // transient LR/CTR/nonvolatile register changes do not corrupt the
        // interrupted thread that happened to pump the completion queue.
        CpuContext callbackCpu = *cpu;
        callbackCpu.gpr[3] = static_cast<uint32_t>(result);
        callbackCpu.gpr[4] = commandBlock;
        CpuContextScope callbackScope(&callbackCpu);
        InvokeIndirectCpu(callbackPtr, &callbackCpu);
    } else {
        auto& callbackCpu = GetPersistentCpuContext();
        callbackCpu.gpr[3] = static_cast<uint32_t>(result);
        callbackCpu.gpr[4] = commandBlock;
        InvokeIndirectCpu(callbackPtr, &callbackCpu);
    }
}

void NandQueueIosCallback(uint32_t callbackPtr, int32_t result, uint32_t commandBlock) {
    if (callbackPtr == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_pendingNandCallbackMutex);
    g_pendingNandCallbacks.push_back({callbackPtr, result, commandBlock});
}

// nand stores the callback in the command block. raw ios arguments are opaque.
static void QueueNandCommand(PendingNandCallback cb) {
    if (cb.commandBlock && (!Memory::Contains(cb.commandBlock, 8) ||
                            !Memory::TryWrite32(cb.commandBlock + 4, cb.callbackPtr))) {
        // an invalid block cannot own a callback, but an outstanding close still needs to finish.
        cb.commandBlock = 0;
        cb.callbackPtr = 0;
    }
    std::lock_guard<std::mutex> lock(g_pendingNandCallbackMutex);
    if (cb.commandBlock) {
        // the next request can reuse both the block and the callback address.
        const auto physical = CanonicalizeGxMainRamAddress(cb.commandBlock);
        const auto previous = std::find_if(g_pendingNandCallbacks.begin(), g_pendingNandCallbacks.end(),
                                           [&](const PendingNandCallback& pending) {
                                               return pending.ownsCommandBlock &&
                                                      CanonicalizeGxMainRamAddress(pending.commandBlock) == physical;
                                           });
        if (previous != g_pendingNandCallbacks.end()) {
            if (previous->commit) {
                previous->callbackPtr = 0;
                previous->ownsCommandBlock = false;
            } else {
                g_pendingNandCallbacks.erase(previous);
            }
        }
        cb.ownsCommandBlock = cb.callbackPtr != 0;
    }
    if (!cb.callbackPtr && !cb.commit) return;
    g_pendingNandCallbacks.push_back(std::move(cb));
}

int32_t NandQueueCommandCallback(uint32_t callbackPtr, int32_t result, uint32_t commandBlock) {
    // callers release the request on an immediate error. only accepted requests get a completion.
    if (!NandValidAsyncCommand(callbackPtr, commandBlock)) return NAND_RESULT_INVALID;
    QueueNandCommand({callbackPtr, result, commandBlock});
    return NAND_RESULT_OK;
}

void NandQueueCommitCallback(uint32_t callbackPtr, uint32_t callbackArg,
                             std::shared_ptr<NandCommit::Pending> commit, uint32_t fileInfoPtr,
                             uint8_t closedFlag, int32_t fd) {
    QueueNandCommand({callbackPtr, 0, callbackArg, std::move(commit), fileInfoPtr, closedFlag, fd});
}

// Guest NAND callbacks can re-enter this drain: RFL's hidden-Mii loader chains one async
// load per Mii as its own completion callback, and a database fattened by online play
// nested hundreds of frames deep and crashed at boot. Hardware is iterative via the IPC
// interrupt, so a nested drain refuses here and the outermost loop dispatches the queue flat.
bool NandProcessPendingCallbacks(CpuContext* cpu, int maxToProcess) {
    if (maxToProcess <= 0) {
        return false;
    }
    if (GuestCallbacks::nandDraining) {
        return false;
    }
    struct DrainScope {
        DrainScope() { GuestCallbacks::nandDraining = true; }
        ~DrainScope() { GuestCallbacks::nandDraining = false; }
    } drainScope;

    // Host-side NAND work finishes immediately. Drain a generous chunk of the guest
    // callback queue in one pump so multi-step chains (open -> read -> close -> user cb)
    // do not get stranded across many retrace ticks and trip the RFL/Mii error path.
    const size_t maxCallbacksThisPump = std::max<size_t>(static_cast<size_t>(maxToProcess), 64);
    size_t processed = 0;
    while (processed < maxCallbacksThisPump) {
        PendingNandCallback cb{};
        {
            std::lock_guard<std::mutex> lock(g_pendingNandCallbackMutex);
            // An unfinished commit waits in place; IOS completes independent requests out of order.
            const auto ready = std::find_if(g_pendingNandCallbacks.begin(), g_pendingNandCallbacks.end(),
                                            [](const PendingNandCallback& pending) {
                                                return !pending.commit ||
                                                       pending.commit->done.load(std::memory_order_acquire);
                                            });
            if (ready == g_pendingNandCallbacks.end()) {
                break;
            }
            cb = std::move(*ready);
            g_pendingNandCallbacks.erase(ready);
        }
        if (cb.commit) {
            cb.result = cb.commit->result;
            // A reopen of the same NANDFileInfo got a new fd and owns the flag now.
            if (cb.result == NAND_RESULT_OK && static_cast<int32_t>(Memory::Read32(cb.fileInfoPtr)) == cb.fd) {
                Memory::Write8(cb.fileInfoPtr + 0x8a, cb.closedFlag);
            }
        }
        // a reused guest stack frame can overwrite the callback while the close is pending.
        uint32_t current;
        if (!cb.ownsCommandBlock || (Memory::TryRead32(cb.commandBlock + 4, current) && current == cb.callbackPtr)) {
            DispatchNandCallback(cpu, cb.callbackPtr, cb.result, cb.commandBlock);
        }
        ++processed;
    }
    return processed != 0;
}
