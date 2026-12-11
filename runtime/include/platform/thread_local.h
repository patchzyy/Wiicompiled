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

namespace detail {
// Registered stacks (see RegisterStack). A slot is free while its block is null.
struct StackRange {
    std::atomic<uintptr_t> low{0};
    std::atomic<uintptr_t> high{0};
    std::atomic<void**> block{nullptr};
};
inline constexpr uint32_t kMaxStacks = 64;
// Last slot that matched, per 64 KiB of stack address.
inline constexpr uint32_t kHintShift = 16;
inline constexpr uint32_t kHintCount = 256;
extern StackRange g_stacks[kMaxStacks];
extern std::atomic<uint32_t> g_stackCount;
extern std::atomic<uint8_t> g_stackHints[kHintCount];
// Scans every registered stack, then falls back to the OS thread-specific slot.
void** CurrentBlockSlow(uintptr_t sp) noexcept;
} // namespace detail

// Returns the calling thread's slot array, creating it on first use.
//
// Inline: translated code reaches it on every guest call (TryGetCpuContext) and many float
// operations, and an out-of-line call made those huge functions save their live registers
// around it. The usual case is one hint lookup and a range check. Relaxed loads suffice: a
// lookup only matches the stack it runs on, which the same host thread registered (its own
// stack, or a fiber made by the thread that runs it), so program order already makes that
// registration visible; a stale count or hint only takes the slow path, which gives the same
// block. (An acquire would cost an isync on PowerPC.)
__attribute__((always_inline)) inline void** CurrentBlock() noexcept {
    uintptr_t sp;
    asm volatile("mr %0, 1" : "=r"(sp));
    const uint32_t hint =
        detail::g_stackHints[(sp >> detail::kHintShift) & (detail::kHintCount - 1u)].load(std::memory_order_relaxed);
    if (hint < detail::g_stackCount.load(std::memory_order_relaxed)) [[likely]] {
        const detail::StackRange& range = detail::g_stacks[hint];
        const uintptr_t low = range.low.load(std::memory_order_relaxed);
        if (sp - low < range.high.load(std::memory_order_relaxed) - low) [[likely]] {
            if (void** block = range.block.load(std::memory_order_relaxed)) [[likely]]
                return block;
        }
    }
    return detail::CurrentBlockSlow(sp);
}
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
