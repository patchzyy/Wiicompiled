// what every helper file needs
#pragma once
#include "guest_abi/guest_abi.h"
#include "guest_abi/guest_jump.h"
#include <cstdio>
#include <cstddef>
#define FG extern "C" __attribute__((sysv_abi))

static bool fgc_landing(uint8_t *f) {
    return reinterpret_cast<GuestJumpFrame *>(f)->TakeLanding();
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
static float FgPs1Value(double v) {
    PpcExtendedPs1 p(v);
    return p;
}
static void FgUndefined(uint32_t pc, uint32_t word) {
    static char text[64];
    std::snprintf(text, sizeof text, "UNIMPLEMENTED 0x%08X: 0x%08X", pc, word);
    PPC_Undefined(pc, word, text);
}
