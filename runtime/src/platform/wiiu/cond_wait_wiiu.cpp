// Condition variable waits without a timeout, as bounded waits (linked with
// --wrap=__syscall_cond_wait and --wrap=__syscall_cond_wait_recursive).
//
// Every condition variable wait in the image (std::condition_variable, pthread_cond_wait,
// std::atomic::wait in libstdc++) ends in wut's __syscall_cond_wait. Its untimed path can
// lose a wakeup under Cemu, and a waiter then never wakes, or never gives its mutex back
// to the thread that would wake it: GXDrawDone waiting for Aurora's FIFO worker deadlocked
// that way. Its timed path works. An untimed wait therefore becomes a short timed one
// whose timeout is reported as a spurious wakeup, which every caller of a condition
// variable must already handle by re-checking its predicate.
#include <cerrno>
#include <cstdint>

namespace {
constexpr uint64_t kUntimed = UINT64_MAX;
constexpr uint64_t kSliceNs = 2'000'000; // 2 ms
} // namespace

extern "C" {

int __real___syscall_cond_wait(void* cond, void* lock, uint64_t timeoutNs);
int __real___syscall_cond_wait_recursive(void* cond, void* lock, uint64_t timeoutNs);

int __wrap___syscall_cond_wait(void* cond, void* lock, uint64_t timeoutNs) {
    if (timeoutNs != kUntimed) {
        return __real___syscall_cond_wait(cond, lock, timeoutNs);
    }
    const int result = __real___syscall_cond_wait(cond, lock, kSliceNs);
    return result == ETIMEDOUT ? 0 : result;
}

int __wrap___syscall_cond_wait_recursive(void* cond, void* lock, uint64_t timeoutNs) {
    if (timeoutNs != kUntimed) {
        return __real___syscall_cond_wait_recursive(cond, lock, timeoutNs);
    }
    const int result = __real___syscall_cond_wait_recursive(cond, lock, kSliceNs);
    return result == ETIMEDOUT ? 0 : result;
}

} // extern "C"
