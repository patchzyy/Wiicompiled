// what every helper file needs
#pragma once
#include "abi.h"
#include "guest_abi/guest_abi.h"
#include "guest_abi/guest_jump.h"
#include <cstdio>
#include <cstddef>

static bool fgc_landing(uint8_t *f, CpuContext *c, uint32_t owner) {
    return reinterpret_cast<GuestJumpFrame *>(f)->TakeLanding(c, owner);
}
static void fgc_mark(uint8_t *f, CpuContext *c) {
    reinterpret_cast<GuestJumpFrame *>(f)->Mark(c);
}
static void fgc_markctx(uint8_t *f, CpuContext *c) {
    reinterpret_cast<GuestJumpFrame *>(f)->MarkContext(c);
}

// quantized loads and stores with a known type, the scale is a value
template <unsigned T> struct FgQ {
    using type = std::conditional_t<T == 4, uint8_t,
                                    std::conditional_t<T == 5, uint16_t, std::conditional_t<T == 6, int8_t, int16_t>>>;
};
template <unsigned W, unsigned T> static inline double FgPsqL(uint32_t a, uint32_t s) {
    if constexpr (T == 0)
        return W ? PpcLoadSinglePsqFloatFastInline(a) : PpcLoadPairPsqFloatFastInline(a);
    else if constexpr (W == 0)
        return PpcLoadPairPsqIntegerFastInline<typename FgQ<T>::type>(a, s);
    else
        return PpcLoadSinglePsqQuantizedFastInline<typename FgQ<T>::type>(a, s);
}
template <unsigned W, unsigned T, typename S> static inline void FgPsqSt(uint32_t a, S source, uint32_t s) {
    const double v = PpcPsqStoreValueInline(T | s << 8, source);
    if constexpr (T == 0) {
        if (W)
            PpcStoreSinglePsqFloatFastInline(a, v);
        else
            PpcStorePairPsqFloatFastInline(a, v);
    } else if constexpr (W == 0)
        PpcStorePairPsqQuantizedFastInline<typename FgQ<T>::type>(a, v, s);
    else
        PpcStoreSinglePsqQuantizedFastInline<typename FgQ<T>::type>(a, v, s);
}
// a resolved range that can run through the alias behind the address space, so the address is not tested again
static inline uint8_t *FgHost(uint32_t a) {
    return GuestFlat::RequiresCheckedAccess() ? nullptr : MKW_FLAT_GUEST_BASE + a;
}
template <unsigned W> static inline double FgPsqLResolved(uint32_t gqr, uint32_t a) {
    return PPC_PsqLResolvedStateFallback<W>(gqr, FgHost(a), 0, a);
}
template <unsigned W> static inline void FgPsqStResolved(uint32_t gqr, uint32_t a, double v) {
    PPC_PsqStResolvedStateFallback<W>(gqr, FgHost(a), 0, a, v);
}
static float FgPs1Value(double v) {
    PpcExtendedPs1 p(v);
    return p;
}
// what a paired store writes, still holding the original doubles
static double FgPsqStoreValue(uint32_t gqr, double ps0) {
    return PpcPsqStoreValueInline(gqr, PpcPsqStoreSource{ps0});
}
static double FgPsqStoreValue(uint32_t gqr, double ps0, double ps1) {
    return PpcPsqStoreValueInline(gqr, PpcPsqStoreSource{ps0, PpcExtendedPs1{ps1}});
}
static double FgPs1ReciprocalInput(double v) {
    return PpcExtendedPs1{v}.ReciprocalInput();
}
static double FgPs1RsqrteInput(double v) {
    return PpcExtendedPs1{v}.RsqrteInput();
}
// a native that takes plain values. -1 = the caller has to flush its registers and make the whole call.
template <uint32_t Target, typename... A> static inline int64_t FgResident(A... a) {
    using Entry = decltype(KnownTypedNativeCpuCall<Target>::Entry);
    static_assert(std::is_invocable_v<Entry, A...>);
    if constexpr (std::is_void_v<std::invoke_result_t<Entry, A...>>)
        return TryInvokeResidentNativeCpu<Target>(nullptr, a...) ? 0 : -1;
    else {
        uint32_t result = 0;
        return TryInvokeResidentNativeCpu<Target>(&result, a...) ? int64_t(result) : -1;
    }
}
static void FgUndefined(uint32_t pc, uint32_t word, uint8_t *text) {
    PPC_Undefined(pc, word, reinterpret_cast<const char *>(text));
}
