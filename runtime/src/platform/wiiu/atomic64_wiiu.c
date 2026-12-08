/*
 * 64-bit atomics for Cafe OS.
 *
 * 32-bit PowerPC has no 64-bit atomic instructions, so GCC lowers std::atomic<uint64_t>
 * (and friends) to libatomic's __atomic_*_8 calls, and devkitPPC ships no libatomic.
 * These implement them with a small table of spinlocks hashed by address, taken with
 * interrupts disabled so that on hardware the holder is never preempted. The memory-order
 * argument is ignored: every operation is sequentially consistent (the lock's acquire and
 * release order memory on all three cores).
 *
 * The locks are plain words, not OSSpinLock: under Cemu an OSUninterruptibleSpinLock waiter
 * can spin forever. A waiter that spins long backs off with a short sleep, so it never
 * starves a holder of lower priority on its own core.
 *
 * Defined under other names and bound to the libatomic symbols with asm labels, because
 * GCC treats the __atomic_* names as built-ins.
 */

#include <coreinit/interrupts.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define MKW_ATOMIC_LOCKS 16

/* One lock per 32-byte cache line, so two locks never share a reservation granule. */
typedef struct {
  volatile uint32_t word; /* zero is unlocked */
  uint32_t pad[7];
} MkwAtomicLock;

static MkwAtomicLock s_locks[MKW_ATOMIC_LOCKS] __attribute__((aligned(32)));

typedef struct {
  MkwAtomicLock* lock;
  uint32_t interrupts;
} MkwAtomicGuard;

static MkwAtomicGuard lock_acquire(const volatile void* ptr) {
  MkwAtomicLock* lock = &s_locks[((uintptr_t)ptr >> 3) % MKW_ATOMIC_LOCKS];
  unsigned spins = 0;
  for (;;) {
    const uint32_t interrupts = OSDisableInterrupts();
    if (__atomic_exchange_n(&lock->word, 1u, __ATOMIC_ACQUIRE) == 0) {
      return (MkwAtomicGuard){lock, interrupts};
    }
    OSRestoreInterrupts(interrupts);
    while (lock->word != 0) {
      if (++spins >= 1000) {
        OSSleepTicks(OSMicrosecondsToTicks(10));
        spins = 0;
      }
    }
  }
}

static void lock_release(MkwAtomicGuard guard) {
  __atomic_store_n(&guard.lock->word, 0u, __ATOMIC_RELEASE);
  OSRestoreInterrupts(guard.interrupts);
}

uint64_t mkw_atomic_load_8(const volatile void* ptr, int order) __asm__("__atomic_load_8");
void mkw_atomic_store_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_store_8");
uint64_t mkw_atomic_exchange_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_exchange_8");
bool mkw_atomic_compare_exchange_8(volatile void* ptr, void* expected, uint64_t desired, int success,
                                   int failure) __asm__("__atomic_compare_exchange_8");
uint64_t mkw_atomic_fetch_add_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_fetch_add_8");
uint64_t mkw_atomic_fetch_sub_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_fetch_sub_8");
uint64_t mkw_atomic_fetch_and_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_fetch_and_8");
uint64_t mkw_atomic_fetch_or_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_fetch_or_8");
uint64_t mkw_atomic_fetch_xor_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_fetch_xor_8");
uint64_t mkw_atomic_add_fetch_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_add_fetch_8");
uint64_t mkw_atomic_sub_fetch_8(volatile void* ptr, uint64_t value, int order) __asm__("__atomic_sub_fetch_8");

uint64_t mkw_atomic_load_8(const volatile void* ptr, int order) {
  (void)order;
  const MkwAtomicGuard guard = lock_acquire(ptr);
  const uint64_t value = *(const volatile uint64_t*)ptr;
  lock_release(guard);
  return value;
}

void mkw_atomic_store_8(volatile void* ptr, uint64_t value, int order) {
  (void)order;
  const MkwAtomicGuard guard = lock_acquire(ptr);
  *(volatile uint64_t*)ptr = value;
  lock_release(guard);
}

uint64_t mkw_atomic_exchange_8(volatile void* ptr, uint64_t value, int order) {
  (void)order;
  const MkwAtomicGuard guard = lock_acquire(ptr);
  const uint64_t old = *(volatile uint64_t*)ptr;
  *(volatile uint64_t*)ptr = value;
  lock_release(guard);
  return old;
}

bool mkw_atomic_compare_exchange_8(volatile void* ptr, void* expected, uint64_t desired, int success, int failure) {
  (void)success;
  (void)failure;
  const MkwAtomicGuard guard = lock_acquire(ptr);
  const uint64_t current = *(volatile uint64_t*)ptr;
  uint64_t want;
  memcpy(&want, expected, sizeof(want));
  const bool equal = current == want;
  if (equal) {
    *(volatile uint64_t*)ptr = desired;
  } else {
    memcpy(expected, &current, sizeof(current));
  }
  lock_release(guard);
  return equal;
}

#define MKW_ATOMIC_RMW(name, op, returnNew)                                                                            \
  uint64_t mkw_atomic_##name##_8(volatile void* ptr, uint64_t value, int order) {                                      \
    (void)order;                                                                                                       \
    const MkwAtomicGuard guard = lock_acquire(ptr);                                                                    \
    const uint64_t old = *(volatile uint64_t*)ptr;                                                                     \
    const uint64_t result = old op value;                                                                              \
    *(volatile uint64_t*)ptr = result;                                                                                 \
    lock_release(guard);                                                                                               \
    return (returnNew) ? result : old;                                                                                 \
  }

MKW_ATOMIC_RMW(fetch_add, +, 0)
MKW_ATOMIC_RMW(fetch_sub, -, 0)
MKW_ATOMIC_RMW(fetch_and, &, 0)
MKW_ATOMIC_RMW(fetch_or, |, 0)
MKW_ATOMIC_RMW(fetch_xor, ^, 0)
MKW_ATOMIC_RMW(add_fetch, +, 1)
MKW_ATOMIC_RMW(sub_fetch, -, 1)
