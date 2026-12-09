// Condition variables for newlib on Cafe OS, replacing wut's (linked with --wrap for every
// __syscall_cond_* function).
//
// Every condition variable in the image (std::condition_variable, pthread_cond_*,
// std::atomic::wait in libstdc++) ends in these syscalls. wut implements them on
// OSFastCondition, with two problems:
//  * Its timed wait arms an OSAlarm that lives on the waiter's stack, and the alarm callback
//    signals the condition through a pointer on that stack. When the alarm fires while the
//    waiter is already returning, the callback signals through whatever the stack holds by
//    then: Cemu crashed waking a thread queue at a null or garbage address, and the queues
//    of real threads were corrupted.
//  * Broadcast wakes a single waiter.
//
// Here every waiter waits on an OSEvent of its own, queued on the condition variable under
// the condition's own lock. A signal sets the event of the first queued waiter and dequeues
// it while holding that lock, and a waiter leaves only after taking the lock to dequeue
// itself, so no event is touched after its waiter returns. A waiter queues itself before it
// releases the caller's mutex, so a signal sent after that cannot be lost.
#include <coreinit/event.h>
#include <coreinit/fastmutex.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/time.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <new>
#include <sys/lock.h>

namespace {

constexpr uint64_t kUntimed = UINT64_MAX;
// Untimed waits still wake up this often and report a spurious wakeup, which every caller
// must handle: a wakeup lost anywhere else then costs a slice instead of a deadlock.
constexpr uint64_t kUntimedSliceNs = 100'000'000;

struct Waiter {
    OSEvent event;
    Waiter* next = nullptr;
};

struct Cond {
    OSFastMutex lock;
    Waiter* head = nullptr;
    Waiter* tail = nullptr;
};

Cond* GetCond(_COND_T* handle) {
    uint32_t current = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
    if (current != 0) {
        return reinterpret_cast<Cond*>(current);
    }
    void* memory = MEMAllocFromDefaultHeapEx(sizeof(Cond), 8);
    if (memory == nullptr) {
        return nullptr;
    }
    auto* cond = new (memory) Cond;
    OSFastMutex_Init(&cond->lock, nullptr);
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(handle, &expected, reinterpret_cast<uint32_t>(cond), false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        MEMFreeToDefaultHeap(memory);
        return reinterpret_cast<Cond*>(expected);
    }
    return cond;
}

// Under cond->lock.
void Remove(Cond* cond, Waiter* waiter) {
    Waiter* previous = nullptr;
    for (Waiter* it = cond->head; it != nullptr; previous = it, it = it->next) {
        if (it != waiter) {
            continue;
        }
        (previous != nullptr ? previous->next : cond->head) = it->next;
        if (cond->tail == it) {
            cond->tail = previous;
        }
        return;
    }
}

int Wake(_COND_T* handle, bool all) {
    Cond* cond = GetCond(handle);
    if (cond == nullptr) {
        return ENOMEM;
    }
    OSFastMutex_Lock(&cond->lock);
    while (Waiter* waiter = cond->head) {
        cond->head = waiter->next;
        if (cond->head == nullptr) {
            cond->tail = nullptr;
        }
        waiter->next = nullptr;
        OSSignalEvent(&waiter->event);
        if (!all) {
            break;
        }
    }
    OSFastMutex_Unlock(&cond->lock);
    return 0;
}

template <typename Unlock, typename Relock>
int Wait(_COND_T* handle, uint64_t timeoutNs, Unlock unlock, Relock relock) {
    Cond* cond = GetCond(handle);
    if (cond == nullptr) {
        return ENOMEM;
    }
    Waiter waiter;
    OSInitEvent(&waiter.event, FALSE, OS_EVENT_MODE_MANUAL);
    OSFastMutex_Lock(&cond->lock);
    (cond->tail != nullptr ? cond->tail->next : cond->head) = &waiter;
    cond->tail = &waiter;
    OSFastMutex_Unlock(&cond->lock);

    unlock();
    const bool untimed = timeoutNs == kUntimed;
    const BOOL signaled = OSWaitEventWithTimeout(&waiter.event, untimed ? kUntimedSliceNs : timeoutNs);

    OSFastMutex_Lock(&cond->lock);
    Remove(cond, &waiter); // No-op when a signal dequeued it.
    OSFastMutex_Unlock(&cond->lock);
    relock();
    return signaled || untimed ? 0 : ETIMEDOUT;
}

} // namespace

extern "C" {

void __syscall_lock_acquire(_LOCK_T* lock);
void __syscall_lock_release(_LOCK_T* lock);
void __syscall_lock_acquire_recursive(_LOCK_RECURSIVE_T* lock);
void __syscall_lock_release_recursive(_LOCK_RECURSIVE_T* lock);

int __wrap___syscall_cond_signal(_COND_T* cond) {
    return Wake(cond, false);
}

int __wrap___syscall_cond_broadcast(_COND_T* cond) {
    return Wake(cond, true);
}

int __wrap___syscall_cond_wait(_COND_T* cond, _LOCK_T* lock, uint64_t timeoutNs) {
    return Wait(
        cond, timeoutNs, [lock] { __syscall_lock_release(lock); }, [lock] { __syscall_lock_acquire(lock); });
}

int __wrap___syscall_cond_wait_recursive(_COND_T* cond, _LOCK_RECURSIVE_T* lock, uint64_t timeoutNs) {
    return Wait(
        cond, timeoutNs, [lock] { __syscall_lock_release_recursive(lock); },
        [lock] { __syscall_lock_acquire_recursive(lock); });
}

void __wrap___syscall_cond_close(_COND_T* handle) {
    const uint32_t current = __atomic_exchange_n(handle, 0u, __ATOMIC_ACQ_REL);
    if (current != 0) {
        auto* cond = reinterpret_cast<Cond*>(current);
        cond->~Cond();
        MEMFreeToDefaultHeap(cond);
    }
}

} // extern "C"
