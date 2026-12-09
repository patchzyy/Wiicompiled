#pragma once
// Thread-local storage where the compiler's `thread_local` cannot be used.
//
// On Wii U (Cafe OS) native TLS does not work: GCC's PowerPC TLS code uses r2 as
// the thread pointer, which Cafe OS reserves as the SDA2 base, and elf2rpl cannot
// represent PowerPC TLS relocations at all. There MKW_EMULATED_TLS is set and each
// thread-local variable lives in a per-thread block that hangs off an OSThread
// thread-specific slot, created lazily on first use in that thread. Every other
// platform keeps plain `thread_local` and never sees this code.
//
// Usage, keeping every use site unchanged:
//
//   Function-local:
//     #if MKW_EMULATED_TLS
//     MKW_TLS_LOCAL(Clock::time_point, lastPoll, Clock::now());
//     #else
//     static thread_local Clock::time_point lastPoll = Clock::now();
//     #endif
//   binds `lastPoll` as a reference to this thread's instance.
//
//   Namespace scope (header or .cpp, defined exactly once per program):
//     #if MKW_EMULATED_TLS
//     MKW_TLS_GLOBAL(bool, t_onWorker, false)
//     #define t_onWorker MKW_TLS_REF(t_onWorker)
//     #else
//     constinit thread_local bool t_onWorker = false;
//     #endif
//   An `extern thread_local` declaration in a header becomes the accessor there,
//   and its .cpp definition is compiled only when !MKW_EMULATED_TLS.
//
// The initializer is evaluated lazily, once per thread, like a function-local
// thread_local. A type with a top-level comma needs an alias first. Initializers are
// brace-initialized (std::type_identity_t<type>{...}), so pointer types work too.
//
// Limitation: instances are not destroyed when their thread exits (Cafe OS gives
// no portable per-thread destructor hook that coexists with wut's own use); the
// runtime's threads live for the whole process, so this only matters for
// short-lived threads.

#if defined(__WIIU__)
#define MKW_EMULATED_TLS 1
#else
#define MKW_EMULATED_TLS 0
#endif

#if MKW_EMULATED_TLS
#include <atomic>
#include <cstdint>
#include <new>
#include <type_traits>

namespace MkwTls {

// Upper bound on distinct thread-local variables in the program. Exceeding it
// is a fatal configuration error reported by AllocateIndex.
inline constexpr uint32_t kMaxSlots = 128;

// Returns the calling thread's slot array, creating it on first use.
void** CurrentBlock() noexcept;
// Hands out slot indices 1..kMaxSlots-1 (0 means "not assigned yet").
uint32_t AllocateIndex() noexcept;

// Lookups from code running on a registered stack find the block by stack pointer instead of
// asking the OS (an import call per access). The stack is tied to the calling thread's block.
// Only for stacks that are unregistered before their memory is freed: guest fibers, and the
// thread that runs them, which lives until exit.
void RegisterStack(uintptr_t low, uintptr_t high) noexcept;
void UnregisterStack(uintptr_t low) noexcept;
void RegisterCurrentThreadStack() noexcept;
void UnregisterCurrentThreadStack() noexcept;

template <typename Tag>
inline uint32_t SlotIndex() noexcept {
    // Not a guarded static: the guard would cost an acquire on every access.
    // Two threads racing here may each allocate an index; only one wins and the
    // other index is simply never used.
    static std::atomic<uint32_t> index{0};
    uint32_t current = index.load(std::memory_order_acquire);
    if (current == 0) [[unlikely]] {
        uint32_t expected = 0;
        const uint32_t fresh = AllocateIndex();
        current = index.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)
            ? fresh : expected;
    }
    return current;
}

template <typename Tag, typename T, typename Make>
inline T& Get(Make&& make) {
    void*& slot = CurrentBlock()[SlotIndex<Tag>()];
    if (slot == nullptr) [[unlikely]]
        slot = new T(make());
    return *static_cast<T*>(slot);
}

} // namespace MkwTls

#define MKW_TLS_LOCAL(type, name, ...)                                                   \
    struct name##MkwTlsTag {};                                                           \
    type& name = ::MkwTls::Get<name##MkwTlsTag, type>(                                   \
        [&] { return std::type_identity_t<type>{__VA_ARGS__}; })

#define MKW_TLS_GLOBAL(type, name, ...)                                                  \
    struct name##MkwTlsTag {};                                                           \
    inline type& name##MkwTls() {                                                        \
        return ::MkwTls::Get<name##MkwTlsTag, type>(                                     \
            [] { return std::type_identity_t<type>{__VA_ARGS__}; });                     \
    }

#define MKW_TLS_REF(name) name##MkwTls()

#endif // MKW_EMULATED_TLS
