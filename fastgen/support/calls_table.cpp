// clang evaluates the runtime's own call templates here, so fastgen can not disagree with them.
// built with the stand-in addresses of generate.py: an address only selects a template.
#include "calls_table.h"
#include "guest_abi/guest_abi.h"
#include <type_traits>

// the reader drops this term of a condition
static_assert(MkwStateFreeAbiEnabled(0));

namespace {
template <class F> struct Signature;
template <class R, class... A> struct Signature<R (*)(A...)> {
    static constexpr bool kResult = !std::is_void_v<R>;
    static constexpr uint8_t kArguments = sizeof...(A);
    template <class T> static consteval bool word() {
        if constexpr (std::is_integral_v<T>) return sizeof(T) == 4;
        return false;
    }
    static_assert((word<A>() && ...) && (!kResult || word<R>()), "a pure native takes and returns 32-bit integers");
};

template <uint32_t Address> NativeCallInfo describe(const char *symbol) {
    using Typed = KnownTypedNativeCpuCall<Address>;
    NativeCallInfo info{symbol};
    info.options = HasRuntimeCallOptions(Address);
    if constexpr (KnownNativeCpuCall<Address>::kAvailable) {
        info.kind = NativeKind::Cpu;
    } else if constexpr (Typed::kAvailable) {
        info.kind = NativeKind::Typed;
        if constexpr (IsPureTypedNativeCpuCall<Typed>::value) {
            using Entry = Signature<std::remove_cv_t<decltype(Typed::Entry)>>;
            info.pure = true;
            info.interrupts = SetsGuestInterrupts<Typed>::value;
            info.result = Entry::kResult;
            info.arguments = Entry::kArguments;
        }
    }
    return info;
}
} // namespace

std::span<const NativeCallInfo> native_call_table() {
    static const NativeCallInfo table[] = {
#define GUEST_SYMBOL(name, value) describe<value>(#name),
#include "generated/guest_symbols_translated.inc"
#undef GUEST_SYMBOL
    };
    return table;
}
