// SPDX-License-Identifier: GPL-2.0-or-later
//
// Copyright 2018 Dolphin Emulator Project
//
// Portions of this file are derived from the Dolphin Emulator
// (https://github.com/dolphin-emu/dolphin):
//
//   * Source/Core/Common/FloatUtils.cpp - the Gekko/Broadway fres and frsqrte
//     estimate tables (kPpcFresEstimateInline / kPpcFrsqrteEstimateInline,
//     upstream fres_expected / frsqrte_expected) together with the
//     PpcApproximateReciprocalInline and PpcApproximateReciprocalSquareRootInline
//     interpolation routines, which are ports of upstream ApproximateReciprocal
//     and ApproximateReciprocalSquareRoot.
//
// The remainder of this header is original to this project. It is
// GPL-2.0-or-later as a consequence of the above; see THIRD-PARTY-NOTICES.md.

#pragma once
// scalar and paired floating-point operations. memory access for psq_l and
// psq_st lives in ppc_isa_quantized.h.

#include "ppc_isa_config.h"
#include "ppc_isa_fpscr.h"
#include "guest_abi/cpu_context.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

inline uint64_t PpcBitCastToU64Inline(double value)
{
    uint64_t integral = 0;
    std::memcpy(&integral, &value, sizeof(integral));
    return integral;
}

inline uint32_t PPC_FprLowWordInline(double value)
{
    return static_cast<uint32_t>(PpcBitCastToU64Inline(value));
}

inline double PpcBitCastToDoubleInline(uint64_t value)
{
    double result = 0.0;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

inline uint32_t PpcBitCastToU32Inline(float value)
{
    uint32_t integral = 0;
    std::memcpy(&integral, &value, sizeof(integral));
    return integral;
}

inline float PpcBitCastToFloatInline(uint32_t value)
{
    float result = 0.0f;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

// NOTE: PpcGetPs0Inline / PpcGetPs1Inline / PpcPackPairedInline are defined
// below the paired-single helper block (PpcPsToM128Inline and
// friends) because their register-domain implementations are written in terms
// of those helpers. Nothing between here and there uses them.

inline double PpcGetPairedFprInline(const PPC_FPR& fpr)
{
    return fpr.d;
}

inline void PpcSetPairedFprInline(PPC_FPR& fpr, double packed)
{
    fpr.d = packed;
}

#if defined(__x86_64__)
using PpcPairVec = __m128;
#elif defined(__aarch64__)
// Only 2 lanes are ever meaningful (a PPC paired-single register), so a 2-lane float32x2_t
// (one 64-bit D register) is a more natural fit than mirroring x86's 128-bit register usage.
using PpcPairVec = float32x2_t;
#endif

// Must stay inside the vector register domain. Bitcasting through a 64-bit GPR added a movq
// domain crossing on every paired-single op (630 in the THP IDCT region alone); a double
// local already lives in a vector register, so these casts compile to nothing.
inline PpcPairVec PpcPsToM128Inline(double value)
{
#if defined(__x86_64__)
    // Paired operations consume only the low two lanes.
    const __m128d pair = _mm_set_sd(value);
    return _mm_castpd_ps(__builtin_shufflevector(pair, pair, 0, -1));
#elif defined(__aarch64__)
    return vreinterpret_f32_f64(vdup_n_f64(value));
#endif
}

inline double PpcM128ToPsInline(PpcPairVec value)
{
#if defined(__x86_64__)
    return _mm_cvtsd_f64(_mm_castps_pd(value));
#elif defined(__aarch64__)
    return vget_lane_f64(vreinterpret_f64_f32(value), 0);
#endif
}

inline PpcPairVec PpcBroadcastPs0Inline(PpcPairVec lanes)
{
#if defined(__x86_64__)
    return _mm_shuffle_ps(lanes, lanes, _MM_SHUFFLE(1, 1, 1, 1));
#elif defined(__aarch64__)
    // ps0 lives in lane 1 (see the lane-accessor comment below).
    return vdup_lane_f32(lanes, 1);
#endif
}

inline PpcPairVec PpcBroadcastPs1Inline(PpcPairVec lanes)
{
#if defined(__x86_64__)
    return _mm_shuffle_ps(lanes, lanes, _MM_SHUFFLE(0, 0, 0, 0));
#elif defined(__aarch64__)
    // ps1 is already lane 0.
    return vdup_lane_f32(lanes, 0);
#endif
}

inline PpcPairVec PpcBroadcastPs0Inline(double value) { return PpcBroadcastPs0Inline(PpcPsToM128Inline(value)); }
inline PpcPairVec PpcBroadcastPs1Inline(double value) { return PpcBroadcastPs1Inline(PpcPsToM128Inline(value)); }

inline PpcPairVec PpcSplatPairInline(float value)
{
#if defined(__x86_64__)
    return _mm_set1_ps(value);
#elif defined(__aarch64__)
    return vdup_n_f32(value);
#endif
}

inline PpcPairVec PpcNegPairInline(PpcPairVec value)
{
#if defined(__x86_64__)
    value = _mm_xor_ps(value, _mm_set1_ps(-0.0f));
    // Keep the sign change before a later multiply, including under directed rounding.
    __asm__("" : "+v"(value));
#elif defined(__aarch64__)
    value = vneg_f32(value);
    __asm__("" : "+w"(value));
#endif
    return value;
}

inline PpcPairVec PpcAbsPairInline(PpcPairVec value)
{
#if defined(__x86_64__)
    return _mm_andnot_ps(_mm_set1_ps(-0.0f), value);
#elif defined(__aarch64__)
    return vabs_f32(value);
#endif
}

template <int A, int B>
inline PpcPairVec PpcMergePairInline(PpcPairVec a, PpcPairVec b)
{
    // Guest lane 0 is host lane 1. The unused upper half stays undefined.
#if defined(__x86_64__)
    return __builtin_shufflevector(b, a, 1 - B, 5 - A, -1, -1);
#elif defined(__aarch64__)
    return __builtin_shufflevector(b, a, 1 - B, 3 - A);
#endif
}

inline PpcPairVec PpcNegateNonNanLanesInline(PpcPairVec value)
{
#if defined(__x86_64__)
    const __m128 signMask = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x80000000u)));
    const __m128 negated = _mm_xor_ps(value, signMask);
    const __m128 ordered = _mm_cmpord_ps(value, value);
    return _mm_or_ps(_mm_and_ps(ordered, negated), _mm_andnot_ps(ordered, value));
#elif defined(__aarch64__)
    const uint32x2_t signMask = vdup_n_u32(0x80000000u);
    const float32x2_t negated = vreinterpret_f32_u32(veor_u32(vreinterpret_u32_f32(value), signMask));
    // NEON has no direct "ordered compare"; a value compares equal to itself iff it's not NaN.
    const uint32x2_t ordered = vceq_f32(value, value);
    return vbsl_f32(ordered, negated, value);
#endif
}

// Paired-single lane accessors. The packed double's LOW 32 bits hold ps1 and HIGH 32 bits
// hold ps0, so in the SSE float-lane view lane 0 == ps1 and lane 1 == ps0. Must stay pure
// register-domain shuffles (no arithmetic/conversion, so NaN/denormal bits pass through);
// the former union-based forms store-then-reloaded through memory, a guaranteed
// store-to-load-forwarding stall on every scalar-lane op.
inline float PpcGetPs0Inline(PpcPairVec value)
{
    // ps0 lives in lane 1; PpcBroadcastPs0Inline already splats it.
#if defined(__x86_64__)
    return _mm_cvtss_f32(PpcBroadcastPs0Inline(value));
#elif defined(__aarch64__)
    return vget_lane_f32(PpcBroadcastPs0Inline(value), 0);
#endif
}

inline float PpcGetPs1Inline(PpcPairVec value)
{
    // ps1 is already lane 0 of the packed representation.
#if defined(__x86_64__)
    return _mm_cvtss_f32(value);
#elif defined(__aarch64__)
    return vget_lane_f32(value, 0);
#endif
}

inline float PpcGetPs0Inline(double value) { return PpcGetPs0Inline(PpcPsToM128Inline(value)); }
inline float PpcGetPs1Inline(double value) { return PpcGetPs1Inline(PpcPsToM128Inline(value)); }

inline PpcPairVec PpcMakePairInline(float ps0, float ps1)
{
#if defined(__x86_64__)
    // _mm_unpacklo_ps(x, y) -> { x[0], y[0], x[1], y[1] }, so lane 0 becomes
    // ps1 and lane 1 becomes ps0, matching the union layout bit for bit.
    return _mm_unpacklo_ps(_mm_set_ss(ps1), _mm_set_ss(ps0));
#elif defined(__aarch64__)
    // Lane 0 = ps1, lane 1 = ps0, matching the union layout bit for bit.
    const float32x2_t lane0 = vdup_n_f32(ps1);
    return vset_lane_f32(ps0, lane0, 1);
#endif
}

inline double PpcPackPairedInline(float ps0, float ps1)
{
    return PpcM128ToPsInline(PpcMakePairInline(ps0, ps1));
}

// keep repeated operations on the correct side of rounding and flush mode changes.
template <typename T>
MKW_PPC_FORCE_INLINE T PpcFpModeOperandInline(T value)
{
#if defined(__x86_64__)
    __asm__ __volatile__("" : "+v"(value));
#elif defined(__aarch64__)
    __asm__ __volatile__("" : "+w"(value));
#endif
    return value;
}

// FPSCR[NI] is modeled by MXCSR FTZ (FPCR FZ), so output flushing compiles to nothing. Results the
// host rounded up to the smallest normal still need a software check against the mirrored bit
// (not STMXCSR, too hot), since NI looks at the value before rounding.
inline bool MkwHostNiActiveInline() noexcept
{
    return g_mkwHostNiActive;
}

MKW_PPC_FORCE_INLINE float PpcForceSingleValueExactInline(double value)
{
    // FPSCR[NI] flushes an exact pre-round single-subnormal even when rounding would promote it
    // to the smallest normal. g_mkwNiFlushThreshold (2^-126 active, 0.0 inactive) turns the
    // flush into a branchless mask: a set compare lane keeps just the sign bit, a clear lane
    // passes the value to the double->float conversion. A host that reads a subnormal as zero in
    // the compare gets the same answer.
#if defined(__x86_64__)
    const __m128d v = _mm_set_sd(value);
    const __m128d signMask = _mm_set_sd(-0.0);
    const __m128d magnitude = _mm_andnot_pd(signMask, v);
    const __m128d flush = _mm_cmplt_sd(magnitude, _mm_set_sd(g_mkwNiFlushThreshold));
    const __m128d kept = _mm_andnot_pd(_mm_andnot_pd(signMask, flush), v);
    return static_cast<float>(_mm_cvtsd_f64(kept));
#elif defined(__aarch64__)
    const float64x1_t v = vdup_n_f64(value);
    const uint64x1_t signMask = vdup_n_u64(0x8000000000000000ULL);
    const float64x1_t magnitude = vreinterpret_f64_u64(vbic_u64(vreinterpret_u64_f64(v), signMask));
    const uint64x1_t flush = vclt_f64(magnitude, vdup_n_f64(g_mkwNiFlushThreshold));
    const uint64x1_t signOnly = vand_u64(vreinterpret_u64_f64(v), signMask);
    const uint64x1_t kept = vbsl_u64(flush, signOnly, vreinterpret_u64_f64(v));
    return static_cast<float>(vget_lane_f64(vreinterpret_f64_u64(kept), 0));
#endif
}

MKW_PPC_COLD_LEAF inline float PpcForceSingleValueSlowInline(double value)
{
    return PpcForceSingleValueExactInline(value);
}

inline bool PpcNeedsNiRecheckInline(float value)
{
    // Drop the sign and exclude both zeros with one scaled subtraction.
    return (PpcBitCastToU32Inline(value) << 1) - 2u < 0x01000000u;
}

inline float PpcForceSingleValueInline(double value)
{
    // Convert first and take the exact pre-round check above only for a +-FLT_MIN or subnormal
    // result. A larger magnitude means |value| was at least 2^-126 (no rounding mode carries a
    // smaller one past FLT_MIN), +-0 is what the flush produces anyway, and NaN/infinity never
    // flush, so every other result matches. This keeps the mask off each single op's dependency chain.
    value = PpcFpModeOperandInline(value);
    const float converted = static_cast<float>(value);
    if (PpcNeedsNiRecheckInline(converted)) [[unlikely]]
        return PpcForceSingleValueSlowInline(value);
    return converted;
}

MKW_PPC_COLD_LEAF inline float PpcFlushSubnormalForNi(float value)
{
    return MkwHostNiActiveInline() ? PpcBitCastToFloatInline(PpcBitCastToU32Inline(value) & 0x80000000u) : value;
}

inline bool PpcSingleIsSubnormalInline(uint32_t bits)
{
    return (bits << 1) - 1u < 0x00FFFFFFu;
}

inline float PpcFlushSingleForNiInline(float value)
{
    // Only nonzero subnormals need the thread-local NI mirror.
    if (PpcSingleIsSubnormalInline(PpcBitCastToU32Inline(value))) [[unlikely]]
        return PpcFlushSubnormalForNi(value);
    return value;
}

inline double PpcFlushPairedForNiInline(double value)
{
    // Callers pass results of SSE arithmetic; MXCSR.FTZ already flushed them.
    return value;
}

MKW_PPC_COLD_LEAF inline double PpcRoundSubnormal25Bit(uint64_t bits)
{
    const uint64_t magnitude = bits & 0x7FFFFFFFFFFFFFFFULL;
    const uint64_t half = (1ULL << 27) >> (__builtin_clzll(magnitude) - 11);
    if (!half) return PpcBitCastToDoubleInline(bits);
    return PpcBitCastToDoubleInline((bits + half) & ~(2 * half - 1));
}

inline double PpcForce25BitInline(double value)
{
    const uint64_t bits = PpcBitCastToU64Inline(value);
    // Only nonzero subnormals lack the implicit leading one.
    if ((bits << 1) - 2 < 0x001FFFFFFFFFFFFEULL) [[unlikely]]
        return PpcRoundSubnormal25Bit(bits);
    if ((bits << 1) > 0xFFE0000000000000ULL) [[unlikely]]
        return value;
    return PpcBitCastToDoubleInline((bits + (1ULL << 27)) & ~0xFFFFFFFULL);
}
struct PpcEstimateEntryInline
{
    int32_t base;
    int32_t decrement;
};

inline constexpr std::array<PpcEstimateEntryInline, 32> kPpcFresEstimateInline = {{
    {0x7ff800, 0x3e1}, {0x783800, 0x3a7}, {0x70ea00, 0x371}, {0x6a0800, 0x340},
    {0x638800, 0x313}, {0x5d6200, 0x2ea}, {0x579000, 0x2c4}, {0x520800, 0x2a0},
    {0x4cc800, 0x27f}, {0x47ca00, 0x261}, {0x430800, 0x245}, {0x3e8000, 0x22a},
    {0x3a2c00, 0x212}, {0x360800, 0x1fb}, {0x321400, 0x1e5}, {0x2e4a00, 0x1d1},
    {0x2aa800, 0x1be}, {0x272c00, 0x1ac}, {0x23d600, 0x19b}, {0x209e00, 0x18b},
    {0x1d8800, 0x17c}, {0x1a9000, 0x16e}, {0x17ae00, 0x15b}, {0x14f800, 0x15b},
    {0x124400, 0x143}, {0x0fbe00, 0x143}, {0x0d3800, 0x12d}, {0x0ade00, 0x12d},
    {0x088400, 0x11a}, {0x065000, 0x11a}, {0x041c00, 0x108}, {0x020c00, 0x106},
}};

inline double PpcApproximateReciprocalInline(double value)
{
    constexpr uint64_t kSign = 0x8000000000000000ULL;
    constexpr uint64_t kExponent = 0x7FF0000000000000ULL;
    constexpr uint64_t kFraction = 0x000FFFFFFFFFFFFFULL;
    constexpr uint64_t kQuietBit = 0x0008000000000000ULL;
    const uint64_t input = PpcBitCastToU64Inline(value);
    const uint64_t mantissa = input & kFraction;
    const uint64_t sign = input & kSign;
    uint64_t exponent = input & kExponent;

    if (mantissa == 0 && exponent == 0)
        return PpcBitCastToDoubleInline(sign | kExponent);
    if (exponent == kExponent)
    {
        if (mantissa == 0)
            return PpcBitCastToDoubleInline(sign);
        return PpcBitCastToDoubleInline(input | kQuietBit);
    }
    if (exponent < (uint64_t{895} << 52))
        return std::copysign(static_cast<double>(std::numeric_limits<float>::max()), value);
    const int index = static_cast<int>(mantissa >> 37);
    const auto& entry = kPpcFresEstimateInline[static_cast<size_t>(index / 1024)];
    const int64_t estimate = static_cast<int64_t>(entry.base) -
        (static_cast<int64_t>(entry.decrement) * (index % 1024) + 1) / 2;
    if (exponent >= (uint64_t{1149} << 52)) [[unlikely]]
    {
        // ieee mode truncates the estimate into the subnormal range.
        const uint32_t shift = static_cast<uint32_t>(exponent >> 52) - 1148u;
        if (MkwHostNiActiveInline() || shift > 23)
            return PpcBitCastToDoubleInline(sign);
        const uint32_t fraction = (0x00800000u | static_cast<uint32_t>(estimate)) >> shift;
        return static_cast<double>(PpcBitCastToFloatInline(static_cast<uint32_t>(sign >> 32) | fraction));
    }
    exponent = (uint64_t{0x7FD} << 52) - exponent;
    return PpcBitCastToDoubleInline(
        sign | exponent | (static_cast<uint64_t>(estimate) << 29));
}

// Broadway/Gekko frsqrte lookup table. These constants and the interpolation
// below match the algorithm used by the checked-in Dolphin reference rather
// than substituting an exact host reciprocal square root. This lives in the
// header because frsqrte is emitted at 281 translated sites and an out-of-line
// call is a full register barrier at each of them.
inline constexpr std::array<PpcEstimateEntryInline, 32> kPpcFrsqrteEstimateInline = {{
    {0x1a7e800, -0x568}, {0x17cb800, -0x4f3}, {0x1552800, -0x48d}, {0x130c000, -0x435},
    {0x10f2000, -0x3e7}, {0x0eff000, -0x3a2}, {0x0d2e000, -0x365}, {0x0b7c000, -0x32e},
    {0x09e5000, -0x2fc}, {0x0867000, -0x2d0}, {0x06ff000, -0x2a8}, {0x05ab800, -0x283},
    {0x046a000, -0x261}, {0x0339800, -0x243}, {0x0218800, -0x226}, {0x0105800, -0x20b},
    {0x3ffa000, -0x7a4}, {0x3c29000, -0x700}, {0x38aa000, -0x670}, {0x3572000, -0x5f2},
    {0x3279000, -0x584}, {0x2fb7000, -0x524}, {0x2d26000, -0x4cc}, {0x2ac0000, -0x47e},
    {0x2881000, -0x43a}, {0x2665000, -0x3fa}, {0x2468000, -0x3c2}, {0x2287000, -0x38e},
    {0x20c1000, -0x35e}, {0x1f12000, -0x332}, {0x1d79000, -0x30a}, {0x1bf4000, -0x2e6},
}};

// The table estimate for a positive input whose exponent field may extend below the encoded range
// (a normalized subnormal), with mantissa holding the fraction bits only.
inline double PpcReciprocalSquareRootEstimateInline(int64_t exponent, uint64_t mantissa)
{
    constexpr uint64_t kExponent = 0x7FF0000000000000ULL;
    const int64_t exponentLsb = exponent & (int64_t{1} << 52);
    exponent = (((int64_t{0x3FF} << 52) -
                 ((exponent - (int64_t{0x3FE} << 52)) / 2)) &
                static_cast<int64_t>(kExponent));

    const int index = static_cast<int>(
        (static_cast<uint64_t>(exponentLsb) | mantissa) >> 37);
    const auto& entry = kPpcFrsqrteEstimateInline[static_cast<size_t>(index / 2048)];
    const int64_t estimate =
        static_cast<int64_t>(entry.base) +
        static_cast<int64_t>(entry.decrement) * (index % 2048);
    return PpcBitCastToDoubleInline(static_cast<uint64_t>(exponent) |
                                    (static_cast<uint64_t>(estimate) << 26));
}

inline double PpcApproximateReciprocalSquareRootInline(double value)
{
    constexpr uint64_t kSign = 0x8000000000000000ULL;
    constexpr uint64_t kExponent = 0x7FF0000000000000ULL;
    constexpr uint64_t kFraction = 0x000FFFFFFFFFFFFFULL;
    constexpr uint64_t kQuietBit = 0x0008000000000000ULL;
    constexpr uint64_t kCanonicalQuietNaN = kExponent | kQuietBit;

    const uint64_t input = PpcBitCastToU64Inline(value);
    // A positive normal input (sign clear, exponent field 1..0x7FE) needs none of the checks below.
    if (input - (uint64_t{1} << 52) < (uint64_t{0x7FE} << 52)) [[likely]]
    {
        return PpcReciprocalSquareRootEstimateInline(
            static_cast<int64_t>(input & kExponent), input & kFraction);
    }

    uint64_t mantissa = input & kFraction;
    const uint64_t sign = input & kSign;
    int64_t exponent = static_cast<int64_t>(input & kExponent);

    if (mantissa == 0 && exponent == 0)
    {
        return PpcBitCastToDoubleInline(sign | kExponent);
    }

    if (static_cast<uint64_t>(exponent) == kExponent)
    {
        if (mantissa == 0)
        {
            return sign ? PpcBitCastToDoubleInline(kCanonicalQuietNaN) : 0.0;
        }
        return PpcBitCastToDoubleInline(input | kQuietBit);
    }

    if (sign != 0)
    {
        return PpcBitCastToDoubleInline(kCanonicalQuietNaN);
    }

    if (exponent == 0)
    {
        // Normalize a subnormal while allowing the signed exponent to extend
        // below the IEEE-754 encoded range, exactly as the hardware estimate
        // interpolation expects.
        do
        {
            exponent -= int64_t{1} << 52;
            mantissa <<= 1;
        } while ((mantissa & (uint64_t{1} << 52)) == 0);
        mantissa &= kFraction;
        exponent += int64_t{1} << 52;
    }

    return PpcReciprocalSquareRootEstimateInline(exponent, mantissa);
}

// broadway writes this high word for mffs and integer conversions. negative
// inputs that convert to zero also set bit 31, observable through stfd.
inline double PpcPackIntegerWordInline(uint32_t word, bool negative = false)
{
    const uint64_t high = negative && word == 0 ? 0xFFF8000100000000ull : 0xFFF8000000000000ull;
    return PpcBitCastToDoubleInline(high | word);
}

inline double PpcFctiwInline(double value, uint32_t rounding, uint32_t* fpscr = nullptr)
{
    constexpr uint32_t fi = 1u << 17, fr = 1u << 18;
    const uint64_t bits = PpcBitCastToU64Inline(value);
    const uint64_t magnitude = bits & 0x7FFFFFFFFFFFFFFFull;
    const bool negative = (bits >> 63) != 0;
    uint32_t word;
    bool inexact = false;
    bool increment = false;

    // a negative operand just below int_min may still round into range.
    bool invalid = magnitude >= PpcBitCastToU64Inline(2147483649.0);
    if (!invalid) {
        const double absolute = PpcBitCastToDoubleInline(magnitude);
        const uint32_t whole = static_cast<uint32_t>(absolute);
        // compare bits so a host that flushes inputs cannot hide a fractional one.
        inexact = magnitude != PpcBitCastToU64Inline(static_cast<double>(whole));
        if (inexact) {
            const uint32_t mode = rounding & 3u;
            if (mode == 0) {
                const double midpoint = static_cast<double>(whole) + 0.5;
                increment = absolute > midpoint || (absolute == midpoint && (whole & 1u));
            } else {
                increment = mode == (negative ? 3u : 2u);
            }
        }
        const uint32_t rounded = whole + increment;
        invalid = rounded > (negative ? 0x80000000u : 0x7FFFFFFFu);
        word = negative ? 0u - rounded : rounded;
    }

    const bool nan = magnitude > 0x7FF0000000000000ull;
    if (invalid)
        word = negative || nan ? 0x80000000u : 0x7FFFFFFFu;
    if (fpscr) {
        uint32_t status = *fpscr & ~(fi | fr);
        if (invalid) {
            if (nan && !(magnitude & 0x0008000000000000ull))
                status = PpcFpscr::WriteBit(status, 7, true); // vxsnan
            status = PpcFpscr::WriteBit(status, 23, true); // vxcvi
        } else if (inexact) {
            status = PpcFpscr::WriteBit(status, 6, true); // xx
            status |= fi | (increment ? fr : 0u);
        }
        *fpscr = status;
    }
    return PpcPackIntegerWordInline(word, negative);
}

// Bit-identical std::fma(float) without an FMA instruction: a float product is exact in double.
// Halfway sums, results <= FLT_MIN and subnormal/non-finite operands fall back to std::fma.
inline float PpcFusedMultiplyAddFloatViaDoubleInline(float a, float c, float b)
{
    const auto isNormalOrZero = [](float value) {
        const uint32_t absBits = PpcBitCastToU32Inline(value) & 0x7FFFFFFFu;
        return absBits == 0u || (absBits - 0x00800000u) < 0x7F000000u;
    };
    if (isNormalOrZero(a) && isNormalOrZero(c) && isNormalOrZero(b)) [[likely]] {
        const double sum =
            static_cast<double>(a) * static_cast<double>(c) + static_cast<double>(b);
        const uint64_t bits = PpcBitCastToU64Inline(sum);
        const uint64_t magnitude = bits & 0x7FFFFFFFFFFFFFFFULL;
        constexpr uint64_t kFloatMinNormal = 0x3810000000000000ULL;
        // Double bits below a normal float's LSB, and the halfway pattern within them.
        constexpr uint64_t kBelowFloatLsbMask = 0x1FFFFFFFULL;
        constexpr uint64_t kFloatHalfway = 0x10000000ULL;
        if ((magnitude == 0 || magnitude > kFloatMinNormal) &&
            (bits & kBelowFloatLsbMask) != kFloatHalfway) [[likely]]
            return static_cast<float>(sum);
    }
    return std::fma(a, c, b);
}

// On v2, std::fma is a CRT call that is ~12x slower in software without hardware FMA (THP decode).
// Use the double path there; CPUs with FMA3/FMA4 keep the CRT's hardware path.
inline float PpcFusedMultiplyAddFloatInline(float a, float c, float b)
{
    a = PpcFpModeOperandInline(a);
#if defined(__x86_64__) && !defined(__FMA__) && !(defined(__GLIBC__) && defined(__FMA4__))
    bool crtHasHardwareFma = __builtin_cpu_supports("fma");
#if defined(__GLIBC__)
    // glibc's fmaf also dispatches to FMA4.
    crtHasHardwareFma = crtHasHardwareFma ||
                        (__builtin_cpu_supports("fma4") && __builtin_cpu_supports("avx"));
#endif
    if (!crtHasHardwareFma)
        return PpcFusedMultiplyAddFloatViaDoubleInline(a, c, b);
#endif
    return std::fma(a, c, b);
}

// The addend a lane FMA sees; a NaN subtractor stays unnegated so its sign matches Gekko/vfmsub.
template <bool Subtract>
inline float PpcPsMaddLaneAddendInline(float b)
{
    if constexpr (Subtract) {
        if ((PpcBitCastToU32Inline(b) & 0x7FFFFFFFu) <= 0x7F800000u)
            return -b;
    }
    return b;
}

MKW_PPC_FORCE_INLINE uint32_t PpcQuietSingleNanBitsInline(float value)
{
    const uint32_t bits = PpcBitCastToU32Inline(value);
    return (bits << 1) > 0xFF000000u ? bits | 0x00400000u : 0u;
}

MKW_PPC_FORCE_INLINE float PpcResolveNanLaneInline(float result, float a, float b, float c = 0.0f)
{
    if ((PpcBitCastToU32Inline(result) << 1) > 0xFF000000u) [[unlikely]] {
        if (const uint32_t nan = PpcQuietSingleNanBitsInline(a))
            return PpcBitCastToFloatInline(nan);
        if (const uint32_t nan = PpcQuietSingleNanBitsInline(b))
            return PpcBitCastToFloatInline(nan);
        if (const uint32_t nan = PpcQuietSingleNanBitsInline(c))
            return PpcBitCastToFloatInline(nan);
        return PpcBitCastToFloatInline(0x7FC00000u);
    }
    return result;
}

MKW_PPC_FORCE_INLINE double PpcSelectArithmeticNanInline(double a, double b, double c = 0.0)
{
    // Resolve the original operands before rounding or negating the NaN.
    for (double input : {a, b, c}) {
        const uint64_t bits = PpcBitCastToU64Inline(input);
        if ((bits << 1) > 0xFFE0000000000000ULL)
            return PpcBitCastToDoubleInline(bits | 0x0008000000000000ULL);
    }
    return PpcBitCastToDoubleInline(0x7FF8000000000000ull);
}

MKW_PPC_COLD_LEAF inline double PpcArithmeticNanResult(double a, double b, double c = 0.0)
{
    return PpcSelectArithmeticNanInline(a, b, c);
}

inline double PpcBinaryResultInline(double result, double a, double b)
{
    if ((PpcBitCastToU64Inline(result) << 1) > 0xFFE0000000000000ull) [[unlikely]]
        return PpcArithmeticNanResult(a, b);
    return result;
}

inline double PpcFaddInline(double a, double b)
{
    a = PpcFpModeOperandInline(a);
    return PpcBinaryResultInline(a + b, a, b);
}

inline double PpcFsubInline(double a, double b)
{
    a = PpcFpModeOperandInline(a);
    return PpcBinaryResultInline(a - b, a, b);
}

inline double PpcFdivInline(double a, double b)
{
    a = PpcFpModeOperandInline(a);
    return PpcBinaryResultInline(a / b, a, b);
}

MKW_PPC_COLD_PRESERVE inline double PpcFmulExceptional(double a, double c, double result)
{
    const uint64_t aBits = PpcBitCastToU64Inline(a);
    const uint64_t cBits = PpcBitCastToU64Inline(c);
    constexpr uint64_t magnitudeMask = 0x7FFFFFFFFFFFFFFFULL;
    const auto [smallerBits, largerBits] = std::minmax({aBits & magnitudeMask, cBits & magnitudeMask});
    if (!MkwHostNiActiveInline() || smallerBits == 0 || largerBits > 0x7FF0000000000000ULL)
        return PpcBinaryResultInline(result, a, c);

    // ni preserves inputs. scale the smaller operand by 2^128, rebuilding
    // a subnormal from its fraction so a host that flushes inputs cannot discard it.
    const double x = smallerBits < 0x0010000000000000ULL
        ? static_cast<double>(smallerBits) * 0x1p-946
        : PpcBitCastToDoubleInline(smallerBits) * 0x1p128;
    const double y = PpcBitCastToDoubleInline(largerBits);
    const double sign = PpcBitCastToDoubleInline(aBits ^ cBits);
    // check the exact product against 2^-1022 before rounding, at the same scale.
    if (std::fma(x, y, -0x1p-894) < 0.0)
        return std::copysign(0.0, sign);
    return (std::copysign(x, sign) * y) * 0x1p-128;
}

inline double PpcFmulInline(double a, double c)
{
    const double result = PpcFpModeOperandInline(a) * c;
#if defined(__x86_64__) && !__FINITE_MATH_ONLY__
    // The host already flushed tiny results, except one it rounded up to the smallest normal.
    const bool exceptional = !__builtin_islessgreater(std::abs(result), std::numeric_limits<double>::min());
#else
    // A zero may also come from a flushed subnormal operand.
    const uint64_t magnitude = PpcBitCastToU64Inline(result) & 0x7FFFFFFFFFFFFFFFULL;
    const bool exceptional = magnitude <= 0x0010000000000000ULL || magnitude > 0x7FF0000000000000ULL;
#endif
    if (exceptional) [[unlikely]]
        return PpcFmulExceptional(a, c, result);
    return result;
}

template <bool Subtract, bool SingleMultiplier = false>
inline float PpcAccurateSingleMaddInline(double a, double c, double b)
{
    // Gekko single-precision fused operations keep the full precision of A
    // and B, round C to a 25-bit significand, and round only the final result
    // to float32.  A double FMA is almost sufficient, but an exact result just
    // beyond a float32 halfway point can be rounded to a double tie first.
    // Recover the direction of that discarded error for those tie cases.
    const double roundedC = SingleMultiplier ? c : PpcForce25BitInline(c);
    const double signedB = Subtract ? -b : b;
    a = PpcFpModeOperandInline(a);
    double result = std::fma(a, roundedC, signedB);
    const uint64_t resultBits = PpcBitCastToU64Inline(result);
    constexpr uint64_t kDiscardedMask = 0x000000001FFFFFFFULL;
    constexpr uint64_t kEvenTie = 0x0000000010000000ULL;
    bool needsCorrection = (resultBits & kDiscardedMask) == kEvenTie;
    constexpr uint64_t kMinNormal = 0x3810000000000000ULL;
    const uint64_t magnitude = resultBits & 0x7FFFFFFFFFFFFFFFULL;
#if __FINITE_MATH_ONLY__
    const bool tinyOrNan = magnitude <= kMinNormal || magnitude > 0x7FF0000000000000ULL;
#else
    const bool tinyOrNan = !__builtin_isgreater(std::abs(result), 0x1p-126);
#endif
    if (tinyOrNan) [[unlikely]] {
        if (magnitude > 0x7FF0000000000000ULL)
            return static_cast<float>(PpcArithmeticNanResult(a, b, c));
        // Subnormal midpoints are odd multiples of 2^-150. NI also needs
        // the side of FLT_MIN the exact sum fell on before rounding.
        const int exponent = static_cast<int>(magnitude >> 52) - 1023;
        const int lowBit = __builtin_ctzll(magnitude | (1ULL << 52));
        needsCorrection = magnitude == kMinNormal || exponent - 52 + lowBit == -150;
        if (!needsCorrection)
            return PpcForceSingleValueInline(result);
    }
    if (needsCorrection)
    {
        const double aPrime = signedB - result;
        const double bPrime = result + aPrime;
        const double deltaA = std::fma(a, roundedC, aPrime);
        const double deltaB = signedB - bPrime;
        const double error = deltaA + deltaB;
        if (error != 0.0)
        {
            result = PpcBitCastToDoubleInline(
                (error > 0.0) == (result > 0.0) ? resultBits + 1 : resultBits - 1);
        }
        return PpcForceSingleValueSlowInline(result);
    }
    // above 2^-126 there is nothing left to flush.
    return static_cast<float>(result);
}

inline double PpcFmulsNoNiInline(double a, double c)
{
    return static_cast<double>(static_cast<float>(PpcFmulInline(a, PpcForce25BitInline(c))));
}

// fadds/fsubs/fmuls/fdivs with both operands known single, evaluated in float. `as`/`bs` are the
// operands as floats: the float shadow of an lfs value, or static_cast<float> of a value rounded
// to single in this function (exact; the host folds it into the producing float op). Either may be
// a NaN standing for "unknown". The float result is the generic form's result except when it is a
// NaN (a NaN operand, an unknown shadow, or an invalid operation) or +-FLT_MIN (FPSCR[NI]'s
// pre-round flush), and those recompute the generic form from the doubles. The host never changes
// an operand: x86 only flushes results, and with FZ neither operand is a single subnormal, since a
// shadow never is there (PpcWidenSingleBitsInline) and a value rounded in this function was rounded
// in the same mode, which flushed it. Exactness otherwise:
// - NI clear: the float result rounds the exact result once; the generic form rounds it to double
//   and then to float, which is the same for + - * / (53 >= 2*24 + 2; a subnormal float result
//   included: a sum or product of two singles is exact in double, and a quotient that is not a
//   float midpoint is at least 2^-24 relative away from one, more than a double rounding moves it).
// - NI set: the host FTZ never produces a subnormal, and an exact result below 2^-126 is flushed to
//   +-0 by both forms (the double result of two singles never rounds up to 2^-126 from below) or,
//   if the host rounded it up first, comes out as +-FLT_MIN and takes the generic form.
template <bool CheckMin>
inline bool PpcSingleResultNeedsGenericInline(float result)
{
#if defined(__x86_64__) && !__FINITE_MATH_ONLY__
    // UCOMISS sets ZF for either equality or unordered.
    if constexpr (CheckMin)
        return !__builtin_islessgreater(std::abs(result), std::numeric_limits<float>::min());
    return std::isnan(result);
#else
    // Keep the NaN check in translation units built with finite-math-only.
    const uint32_t magnitudeBits = PpcBitCastToU32Inline(result) << 1;
    constexpr uint32_t kFloatMinNormalBits = 0x00800000u << 1;
    constexpr uint32_t kFloatInfinityBits = 0x7F800000u << 1;
    return (CheckMin && magnitudeBits == kFloatMinNormalBits) || magnitudeBits > kFloatInfinityBits;
#endif
}

template <bool CheckMin = true, typename Op>
inline double PpcSingleArithmeticInline(double a, double b, float as, float bs, Op op)
{
    const float result = op(PpcFpModeOperandInline(as), bs);
    if (PpcSingleResultNeedsGenericInline<CheckMin>(result)) [[unlikely]] {
        const double wide = op(PpcFpModeOperandInline(a), b);
        return static_cast<double>(PpcForceSingleValueSlowInline(PpcBinaryResultInline(wide, a, b)));
    }
    return static_cast<double>(result);
}

// Sums and differences are multiples of 2^-149, so no tiny result can round up to FLT_MIN.
inline double PpcFaddsSingleInline(double a, double b, float as, float bs)
{
    return PpcSingleArithmeticInline<false>(a, b, as, bs, [](auto x, auto y) { return x + y; });
}

inline double PpcFsubsSingleInline(double a, double b, float as, float bs)
{
    return PpcSingleArithmeticInline<false>(a, b, as, bs, [](auto x, auto y) { return x - y; });
}

inline double PpcFmulsSingleInline(double a, double c, float as, float cs)
{
    return PpcSingleArithmeticInline(a, c, as, cs, [](auto x, auto y) { return x * y; });
}

inline double PpcFdivsSingleInline(double a, double b, float as, float bs)
{
    return PpcSingleArithmeticInline(a, b, as, bs, [](auto x, auto y) { return x / y; });
}

template <typename Op>
MKW_PPC_COLD_LEAF inline float PpcRoundedSingleSlow(double a, double b, Op op)
{
    double result = op(PpcFpModeOperandInline(a), b);
    if ((PpcBitCastToU64Inline(result) << 1) > 0xFFE0000000000000ull)
        result = PpcSelectArithmeticNanInline(a, b);
    return PpcForceSingleValueExactInline(result);
}

// fadds/fsubs/fmuls/fdivs on double operands. One check of the single result covers both the double
// operation and its rounding: a NaN is still a NaN after the conversion, and a tiny value that the
// host did not already flush to a zero of the same sign can only come out as +-FLT_MIN. With NI
// clear nothing is flushed and subnormal results are final.
template <typename Op>
inline float PpcRoundedSingleInline(double a, double b, Op op)
{
    const float result = static_cast<float>(op(PpcFpModeOperandInline(a), b));
    if (PpcSingleResultNeedsGenericInline<true>(result)) [[unlikely]]
        return PpcRoundedSingleSlow(a, b, op);
    return result;
}

inline float PpcRoundedFaddInline(double a, double b)
{
    return PpcRoundedSingleInline(a, b, [](double x, double y) { return x + y; });
}

inline float PpcRoundedFsubInline(double a, double b)
{
    return PpcRoundedSingleInline(a, b, [](double x, double y) { return x - y; });
}

inline float PpcRoundedFdivInline(double a, double b)
{
    return PpcRoundedSingleInline(a, b, [](double x, double y) { return x / y; });
}

inline float PpcRoundedFmulInline(double a, double c)
{
#if defined(__x86_64__)
    return PpcRoundedSingleInline(a, c, [](double x, double y) { return x * y; });
#else
    // A zero may also come from a flushed subnormal operand.
    return PpcForceSingleValueInline(PpcFmulInline(a, c));
#endif
}

inline double PpcFmulsInline(double a, double c)
{
    return static_cast<double>(PpcRoundedFmulInline(a, PpcForce25BitInline(c)));
}

// fmuls whose multiplier alone is known single (any float value, an lfs result included):
// PpcForce25BitInline only clears and rounds at bit 27 and below, which are zero in a widened
// float (normal or single subnormal, NaN or infinity), so it is the identity there whatever the
// FP mode. `a` may still carry double precision.
inline double PpcFmulsSingleMultiplierInline(double a, double c)
{
    return static_cast<double>(PpcRoundedFmulInline(a, c));
}

template <bool Subtract, bool Negate>
inline double PpcDoubleMaddInline(double a, double c, double b)
{
    a = PpcFpModeOperandInline(a);
    const double result = std::fma(a, c, Subtract ? -b : b);
    if ((PpcBitCastToU64Inline(result) << 1) > 0xFFE0000000000000ull) [[unlikely]]
        return PpcArithmeticNanResult(a, b, c);
    // a negated fma rounds before the final sign change.
    return Negate ? -PpcFpModeOperandInline(result) : result;
}

inline double PpcFmaddInline(double a, double c, double b)
{
    return PpcDoubleMaddInline<false, false>(a, c, b);
}

inline double PpcFmsubInline(double a, double c, double b)
{
    return PpcDoubleMaddInline<true, false>(a, c, b);
}

inline double PpcFnmaddInline(double a, double c, double b)
{
    return PpcDoubleMaddInline<false, true>(a, c, b);
}

inline double PpcFnmsubInline(double a, double c, double b)
{
    return PpcDoubleMaddInline<true, true>(a, c, b);
}

inline double PpcFmaddsInline(double a, double c, double b)
{
    return static_cast<double>(PpcAccurateSingleMaddInline<false>(a, c, b));
}

inline double PpcFmsubsInline(double a, double c, double b)
{
    return static_cast<double>(PpcAccurateSingleMaddInline<true>(a, c, b));
}

inline float PpcNegateNonNanInline(float result)
{
    return (PpcBitCastToU32Inline(result) << 1) > 0xFF000000u ? result : -result;
}

inline double PpcFnmaddsInline(double a, double c, double b)
{
    return static_cast<double>(PpcNegateNonNanInline(PpcAccurateSingleMaddInline<false>(a, c, b)));
}

inline double PpcFnmsubsInline(double a, double c, double b)
{
    return static_cast<double>(PpcNegateNonNanInline(PpcAccurateSingleMaddInline<true>(a, c, b)));
}

inline double PpcWidenLaneInline(float lane);

enum class PpcPairOp { AddSub, Mul, Div, Madd, Msub };

template <PpcPairOp Op>
MKW_PPC_COLD_PRESERVE inline PpcPairVec PpcResolvePairLanesInline(
    PpcPairVec result, PpcPairVec a, PpcPairVec b, PpcPairVec c)
{
    const auto resolve = [](float lane, float x, float y, float z) {
        // a result rounded up to flt_min can hide a tiny pre-round value from host ftz.
        if constexpr (Op != PpcPairOp::AddSub) {
            if (PpcNeedsNiRecheckInline(lane) && MkwHostNiActiveInline()) {
                const double left = PpcWidenLaneInline(x);
                const double right = PpcWidenLaneInline(y);
                if constexpr (Op == PpcPairOp::Mul)
                    return PpcForceSingleValueInline(left * right);
                else if constexpr (Op == PpcPairOp::Div)
                    return PpcForceSingleValueInline(left / right);
                else
                    return PpcAccurateSingleMaddInline<Op == PpcPairOp::Msub, true>(
                        left, PpcWidenLaneInline(z), right);
            }
        }
        return PpcResolveNanLaneInline(lane, x, y, z);
    };
    return PpcMakePairInline(
        resolve(PpcGetPs0Inline(result), PpcGetPs0Inline(a), PpcGetPs0Inline(b), PpcGetPs0Inline(c)),
        resolve(PpcGetPs1Inline(result), PpcGetPs1Inline(a), PpcGetPs1Inline(b), PpcGetPs1Inline(c)));
}

template <PpcPairOp Op = PpcPairOp::AddSub>
inline PpcPairVec PpcFinishPairInline(
    PpcPairVec result, PpcPairVec a, PpcPairVec b, PpcPairVec c = PpcSplatPairInline(0.0f))
{
    // sums and differences are exact multiples of the smallest single subnormal.
    constexpr bool checkMin = Op != PpcPairOp::AddSub;
    const auto minimum = PpcSplatPairInline(std::numeric_limits<float>::min());
#if defined(__x86_64__)
    __m128 special = _mm_cmpunord_ps(result, result);
    if constexpr (checkMin) {
#if defined(__AVX__)
        special = _mm_cmp_ps(PpcAbsPairInline(result), minimum, _CMP_EQ_UQ);
#else
        special = _mm_or_ps(special, _mm_cmpeq_ps(PpcAbsPairInline(result), minimum));
#endif
    }
    const bool slow = (_mm_movemask_ps(special) & 3) != 0;
#elif defined(__aarch64__)
    uint32x2_t special = vmvn_u32(vceq_f32(result, result));
    if constexpr (checkMin)
        special = vorr_u32(special, vceq_f32(PpcAbsPairInline(result), minimum));
    const bool slow = vget_lane_u64(vreinterpret_u64_u32(special), 0) != 0;
#endif
    if (slow) [[unlikely]]
        return PpcResolvePairLanesInline<Op>(result, a, b, c);
    return result;
}

// Pin commutative operands in guest order for NaN payload selection. A shorter
// VEX encoding can otherwise make the assembler exchange the sources.
#if defined(__AVX512VL__)
#define MKW_PPC_ORDERED_ENCODING "%{evex%} "
#else
#define MKW_PPC_ORDERED_ENCODING "%{vex3%} "
#endif

// MXCSR can change between operations with identical operands.
inline PpcPairVec PpcMulPairInline(PpcPairVec lhs, PpcPairVec rhs)
{
#if defined(__x86_64__)
#if defined(__AVX__)
    PpcPairVec result;
    __asm__ __volatile__(MKW_PPC_ORDERED_ENCODING "vmulps {%2, %1, %0|%0, %1, %2}" : "=v"(result) : "v"(lhs), "v"(rhs));
#else
    PpcPairVec result = lhs;
    __asm__ __volatile__("mulps {%1, %0|%0, %1}" : "+x"(result) : "x"(rhs));
#endif
#elif defined(__aarch64__)
    const PpcPairVec result = vmul_f32(PpcFpModeOperandInline(lhs), rhs);
#endif
    return PpcFinishPairInline<PpcPairOp::Mul>(result, lhs, rhs);
}

inline double PPC_PsMulInline(double lhs, double rhs)
{
    return PpcFlushPairedForNiInline(
        PpcM128ToPsInline(PpcMulPairInline(PpcPsToM128Inline(lhs), PpcPsToM128Inline(rhs))));
}

inline double PPC_PsMulNoNiInline(double lhs, double rhs)
{
    return PpcM128ToPsInline(PpcMulPairInline(PpcPsToM128Inline(lhs), PpcPsToM128Inline(rhs)));
}

#if defined(__x86_64__) && defined(__FMA__)
template <bool Subtract>
inline PpcPairVec PpcFusedPairAsmInline(PpcPairVec a, PpcPairVec multiplier, PpcPairVec result)
{
    if constexpr (Subtract) {
        __asm__ __volatile__("vfmsub231ps {%2, %1, %0|%0, %1, %2}"
                             : "+v"(result) : "v"(a), "v"(multiplier));
    } else {
        __asm__ __volatile__("vfmadd231ps {%2, %1, %0|%0, %1, %2}"
                             : "+v"(result) : "v"(a), "v"(multiplier));
    }
    return result;
}
#endif

template <bool Subtract>
inline PpcPairVec PpcFusedPairInline(PpcPairVec a, PpcPairVec c, PpcPairVec b)
{
#if defined(__x86_64__) && defined(__FMA__)
    const PpcPairVec result = PpcFusedPairAsmInline<Subtract>(a, c, b);
#elif defined(__x86_64__)
    const auto fused = [](float x, float z, float y) {
        const float lane = PpcFusedMultiplyAddFloatInline(x, z, PpcPsMaddLaneAddendInline<Subtract>(y));
        return PpcFlushSingleForNiInline(lane);
    };
    const PpcPairVec result = PpcMakePairInline(
        fused(PpcGetPs0Inline(a), PpcGetPs0Inline(c), PpcGetPs0Inline(b)),
        fused(PpcGetPs1Inline(a), PpcGetPs1Inline(c), PpcGetPs1Inline(b)));
#elif defined(__aarch64__)
    const PpcPairVec result = vfma_f32(Subtract ? vneg_f32(b) : b, PpcFpModeOperandInline(a), c);
#endif
    return PpcFinishPairInline<Subtract ? PpcPairOp::Msub : PpcPairOp::Madd>(result, a, b, c);
}

inline PpcPairVec PpcFmaddPairInline(PpcPairVec multiplicand, PpcPairVec multiplier, PpcPairVec addend)
{
    return PpcFusedPairInline<false>(multiplicand, multiplier, addend);
}

inline PpcPairVec PpcFmsubPairInline(PpcPairVec multiplicand, PpcPairVec multiplier, PpcPairVec subtractor)
{
    return PpcFusedPairInline<true>(multiplicand, multiplier, subtractor);
}

inline double PPC_PsMsubInline(double multiplicand, double multiplier, double subtractor)
{
    return PpcM128ToPsInline(PpcFmsubPairInline(
        PpcPsToM128Inline(multiplicand), PpcPsToM128Inline(multiplier), PpcPsToM128Inline(subtractor)));
}

inline double PPC_PsMsubNoNiInline(double multiplicand, double multiplier, double subtractor)
{
    return PPC_PsMsubInline(multiplicand, multiplier, subtractor);
}

inline double PPC_PsMaddInline(double multiplicand, double multiplier, double addend)
{
    return PpcM128ToPsInline(PpcFmaddPairInline(
        PpcPsToM128Inline(multiplicand), PpcPsToM128Inline(multiplier), PpcPsToM128Inline(addend)));
}

inline double PPC_PsMaddNoNiInline(double multiplicand, double multiplier, double addend)
{
    return PPC_PsMaddInline(multiplicand, multiplier, addend);
}

template <int Lane>
inline PpcPairVec PpcFmaddBroadcastInline(PpcPairVec a, PpcPairVec pair, PpcPairVec b)
{
    static_assert(Lane == 0 || Lane == 1);
    const auto c = Lane == 0 ? PpcBroadcastPs0Inline(pair) : PpcBroadcastPs1Inline(pair);
    return PpcFmaddPairInline(a, c, b);
}

inline double PPC_PsMadds0Inline(double multiplicand, double multiplier, double addend)
{
    return PpcM128ToPsInline(PpcFmaddBroadcastInline<0>(
        PpcPsToM128Inline(multiplicand), PpcPsToM128Inline(multiplier), PpcPsToM128Inline(addend)));
}

inline double PPC_PsMadds1Inline(double multiplicand, double multiplier, double addend)
{
    return PpcM128ToPsInline(PpcFmaddBroadcastInline<1>(
        PpcPsToM128Inline(multiplicand), PpcPsToM128Inline(multiplier), PpcPsToM128Inline(addend)));
}

inline double PPC_PsNmsubInline(double multiplicand, double multiplier, double subtractor)
{
    return PpcM128ToPsInline(PpcNegateNonNanLanesInline(PpcFmsubPairInline(
        PpcPsToM128Inline(multiplicand), PpcPsToM128Inline(multiplier), PpcPsToM128Inline(subtractor))));
}

inline double PPC_PsNmsubNoNiInline(double multiplicand, double multiplier, double subtractor)
{
    return PPC_PsNmsubInline(multiplicand, multiplier, subtractor);
}

inline double PPC_PsNmaddInline(double multiplicand, double multiplier, double addend)
{
    return PpcM128ToPsInline(PpcNegateNonNanLanesInline(PpcFmaddPairInline(
        PpcPsToM128Inline(multiplicand), PpcPsToM128Inline(multiplier), PpcPsToM128Inline(addend))));
}

inline double PPC_PsMuls0Inline(double aValue, double cValue)
{
    return PpcFlushPairedForNiInline(PpcM128ToPsInline(
        PpcMulPairInline(PpcPsToM128Inline(aValue), PpcBroadcastPs0Inline(cValue))));
}

inline double PPC_PsMuls1Inline(double aValue, double cValue)
{
    return PpcFlushPairedForNiInline(PpcM128ToPsInline(
        PpcMulPairInline(PpcPsToM128Inline(aValue), PpcBroadcastPs1Inline(cValue))));
}

inline PPC_FPR PpcMakePairedResultInline(float ps0, float ps1);

inline uint32_t PpcConvertToSingleFTZInline(uint64_t value);

inline float PpcNarrowPairedOperandInline(double value)
{
    // preserve exact lfs operands across a representation change, even with host ftz.
    const uint64_t raw = PpcBitCastToU64Inline(value);
    const uint32_t exponent = static_cast<uint32_t>((raw >> 52) & 0x7FFu);
    if (exponent == 0x7FFu) [[unlikely]] {
        const uint32_t bits = PpcConvertToSingleFTZInline(raw);
        if ((bits & 0x007FFFFFu) != 0)
            return PpcBitCastToFloatInline(bits);
    } else if (exponent - 874u <= 22u) [[unlikely]] {
        const double scaled = std::fabs(value) * 0x1p149;
        const uint32_t fraction = static_cast<uint32_t>(scaled);
        if (scaled == fraction)
            return PpcBitCastToFloatInline(static_cast<uint32_t>(raw >> 32 & 0x80000000u) | fraction);
    }
    return static_cast<float>(value);
}

inline double PPC_PsFromScalarInline(double value)
{
    const float single = PpcNarrowPairedOperandInline(value);
    return PpcPackPairedInline(single, single);
}

inline double PPC_PsFromScalarNoNiInline(double value)
{
    return PPC_PsFromScalarInline(value);
}

// ps_merge* are pure lane selections (result.ps0 from frA, result.ps1 from frB). On x86 two
// shuffles build the result bit-exact without round-tripping through the pack helper; NEON has
// no equally cheap 2-lane general shuffle, so its branch expresses the exact same selection
// (verified against the x86 comments below, lane for lane) directly in terms of the portable
// Get/Pack accessors instead.
inline double PPC_PsMerge00Inline(double aValue, double bValue)
{
    // result.ps0 = a.ps0, result.ps1 = b.ps0 (lane0 = b.ps0/b lane1, lane1 = a.ps0/a lane1)
#if defined(__x86_64__)
    const __m128 gathered = _mm_shuffle_ps(
        PpcPsToM128Inline(bValue), PpcPsToM128Inline(aValue), _MM_SHUFFLE(1, 1, 1, 1));
    return PpcM128ToPsInline(_mm_shuffle_ps(gathered, gathered, _MM_SHUFFLE(0, 0, 2, 0)));
#elif defined(__aarch64__)
    return PpcPackPairedInline(PpcGetPs0Inline(aValue), PpcGetPs0Inline(bValue));
#endif
}

inline double PPC_PsMerge01Inline(double aValue, double bValue)
{
    // result.ps0 = a.ps0, result.ps1 = b.ps1 (lane0 = b.ps1/b lane0, lane1 = a.ps0/a lane1)
#if defined(__x86_64__)
    const __m128 gathered = _mm_shuffle_ps(
        PpcPsToM128Inline(bValue), PpcPsToM128Inline(aValue), _MM_SHUFFLE(1, 1, 0, 0));
    return PpcM128ToPsInline(_mm_shuffle_ps(gathered, gathered, _MM_SHUFFLE(0, 0, 2, 0)));
#elif defined(__aarch64__)
    return PpcPackPairedInline(PpcGetPs0Inline(aValue), PpcGetPs1Inline(bValue));
#endif
}

inline double PPC_PsMerge10Inline(double aValue, double bValue)
{
    // result.ps0 = a.ps1, result.ps1 = b.ps0 (lane0 = b.ps0/b lane1, lane1 = a.ps1/a lane0)
#if defined(__x86_64__)
    const __m128 gathered = _mm_shuffle_ps(
        PpcPsToM128Inline(bValue), PpcPsToM128Inline(aValue), _MM_SHUFFLE(0, 0, 1, 1));
    return PpcM128ToPsInline(_mm_shuffle_ps(gathered, gathered, _MM_SHUFFLE(0, 0, 2, 0)));
#elif defined(__aarch64__)
    return PpcPackPairedInline(PpcGetPs1Inline(aValue), PpcGetPs0Inline(bValue));
#endif
}

inline double PPC_PsMerge11Inline(double aValue, double bValue)
{
    // result.ps0 = a.ps1, result.ps1 = b.ps1 (lane0 = b.ps1/b lane0, lane1 = a.ps1/a lane0):
    // plain unpcklps on x86.
#if defined(__x86_64__)
    return PpcM128ToPsInline(
        _mm_unpacklo_ps(PpcPsToM128Inline(bValue), PpcPsToM128Inline(aValue)));
#elif defined(__aarch64__)
    return PpcPackPairedInline(PpcGetPs1Inline(aValue), PpcGetPs1Inline(bValue));
#endif
}

inline PpcPairVec PpcAddPairInline(PpcPairVec lhs, PpcPairVec rhs)
{
#if defined(__x86_64__)
#if defined(__AVX__)
    PpcPairVec result;
    __asm__ __volatile__(MKW_PPC_ORDERED_ENCODING "vaddps {%2, %1, %0|%0, %1, %2}" : "=v"(result) : "v"(lhs), "v"(rhs));
#else
    PpcPairVec result = lhs;
    __asm__ __volatile__("addps {%1, %0|%0, %1}" : "+x"(result) : "x"(rhs));
#endif
#elif defined(__aarch64__)
    const PpcPairVec result = vadd_f32(PpcFpModeOperandInline(lhs), rhs);
#endif
    return PpcFinishPairInline(result, lhs, rhs);
}

#undef MKW_PPC_ORDERED_ENCODING

inline PpcPairVec PpcSubPairInline(PpcPairVec lhs, PpcPairVec rhs)
{
#if defined(__x86_64__)
#if defined(__AVX__)
    PpcPairVec result;
    __asm__ __volatile__("vsubps {%2, %1, %0|%0, %1, %2}" : "=v"(result) : "v"(lhs), "v"(rhs));
#else
    PpcPairVec result = lhs;
    __asm__ __volatile__("subps {%1, %0|%0, %1}" : "+x"(result) : "x"(rhs));
#endif
#elif defined(__aarch64__)
    const PpcPairVec result = vsub_f32(PpcFpModeOperandInline(lhs), rhs);
#endif
    return PpcFinishPairInline(result, lhs, rhs);
}

inline PpcPairVec PpcDivPairInline(PpcPairVec lhs, PpcPairVec rhs)
{
#if defined(__x86_64__)
#if defined(__AVX__)
    PpcPairVec result;
    __asm__ __volatile__("vdivps {%2, %1, %0|%0, %1, %2}" : "=v"(result) : "v"(lhs), "v"(rhs));
#else
    PpcPairVec result = lhs;
    __asm__ __volatile__("divps {%1, %0|%0, %1}" : "+x"(result) : "x"(rhs));
#endif
#elif defined(__aarch64__)
    const PpcPairVec result = vdiv_f32(PpcFpModeOperandInline(lhs), rhs);
#endif
    return PpcFinishPairInline<PpcPairOp::Div>(result, lhs, rhs);
}

inline double PPC_PsAddInline(double aValue, double bValue)
{
    return PpcFlushPairedForNiInline(
        PpcM128ToPsInline(PpcAddPairInline(PpcPsToM128Inline(aValue), PpcPsToM128Inline(bValue))));
}

inline double PPC_PsAddNoNiInline(double aValue, double bValue)
{
    return PpcM128ToPsInline(
        PpcAddPairInline(PpcPsToM128Inline(aValue), PpcPsToM128Inline(bValue)));
}

inline double PPC_PsSelInline(double lhsValue, double controlValue, double rhsValue)
{
#if defined(__x86_64__) && !__FINITE_MATH_ONLY__
    const __m128 nonnegative = _mm_cmpge_ps(PpcPsToM128Inline(controlValue), _mm_setzero_ps());
    return PpcM128ToPsInline(
        _mm_blendv_ps(PpcPsToM128Inline(rhsValue), PpcPsToM128Inline(lhsValue), nonnegative));
#else
    // with fz a negative subnormal would compare equal to zero.
    const auto nonnegative = [](float control) {
        const uint32_t bits = PpcBitCastToU32Inline(control);
        return bits <= 0x7F800000u || bits == 0x80000000u;
    };
    return PpcPackPairedInline(
        nonnegative(PpcGetPs0Inline(controlValue)) ? PpcGetPs0Inline(lhsValue) : PpcGetPs0Inline(rhsValue),
        nonnegative(PpcGetPs1Inline(controlValue)) ? PpcGetPs1Inline(lhsValue) : PpcGetPs1Inline(rhsValue));
#endif
}

inline double PPC_PsSubInline(double aValue, double bValue)
{
    return PpcFlushPairedForNiInline(
        PpcM128ToPsInline(PpcSubPairInline(PpcPsToM128Inline(aValue), PpcPsToM128Inline(bValue))));
}

inline double PPC_PsSubNoNiInline(double aValue, double bValue)
{
    return PpcM128ToPsInline(
        PpcSubPairInline(PpcPsToM128Inline(aValue), PpcPsToM128Inline(bValue)));
}

inline double PPC_PsDivInline(double aValue, double bValue)
{
    return PpcFlushPairedForNiInline(
        PpcM128ToPsInline(PpcDivPairInline(PpcPsToM128Inline(aValue), PpcPsToM128Inline(bValue))));
}

inline double PPC_PsNegInline(double value)
{
    return PpcM128ToPsInline(PpcNegPairInline(PpcPsToM128Inline(value)));
}

inline double PPC_PsAbsInline(double value)
{
    return PpcM128ToPsInline(PpcAbsPairInline(PpcPsToM128Inline(value)));
}

inline float PpcPairedSumInline(float a, float b)
{
    const float result = PpcFpModeOperandInline(a) + b;
    return PpcResolveNanLaneInline(result, a, b);
}

template <int Lane>
inline PpcPairVec PpcSumPairInline(PpcPairVec a, PpcPairVec b, PpcPairVec c)
{
    const float sum = PpcPairedSumInline(PpcGetPs0Inline(a), PpcGetPs1Inline(b));
    // only the sum is rounded. the other lane is a move.
    if constexpr (Lane == 0)
        return PpcMakePairInline(sum, PpcGetPs1Inline(c));
    return PpcMakePairInline(PpcGetPs0Inline(c), sum);
}

inline double PPC_PsSum0Inline(double aValue, double bValue, double cValue)
{
    return PpcM128ToPsInline(PpcSumPairInline<0>(
        PpcPsToM128Inline(aValue), PpcPsToM128Inline(bValue), PpcPsToM128Inline(cValue)));
}

inline double PPC_PsSum1Inline(double aValue, double bValue, double cValue)
{
    return PpcM128ToPsInline(PpcSumPairInline<1>(
        PpcPsToM128Inline(aValue), PpcPsToM128Inline(bValue), PpcPsToM128Inline(cValue)));
}

inline uint32_t PpcConvertToSingleFTZInline(uint64_t value)
{
    const uint32_t exp = static_cast<uint32_t>((value >> 52) & 0x7FFu);
    if (exp > 896u)
    {
        return static_cast<uint32_t>(((value >> 32) & 0xC0000000ULL) |
                                     ((value >> 29) & 0x3FFFFFFFULL));
    }

    return static_cast<uint32_t>((value >> 32) & 0x80000000ULL);
}

MKW_PPC_FORCE_INLINE double PpcWidenExceptionalSingleInline(uint32_t value)
{
    const uint64_t sign = static_cast<uint64_t>(value & 0x80000000u) << 32;
    const uint32_t fraction = value & 0x007FFFFFu;
    if (value & 0x7F800000u)
        return PpcBitCastToDoubleInline(sign | 0x7FF0000000000000ull | (uint64_t{fraction} << 29));

    // Nonzero subnormal. Normalize the leading bit into the implicit position.
    const unsigned shift = __builtin_clz(fraction) - 8;
    const uint64_t exponent = 1023 - 126 - shift;
    return PpcBitCastToDoubleInline(sign | (exponent << 52) |
                                   (uint64_t{(fraction << shift) & 0x007FFFFFu} << 29));
}

MKW_PPC_COLD_LEAF inline double PpcWidenExceptionalSingle(uint32_t value)
{
    return PpcWidenExceptionalSingleInline(value);
}

inline uint64_t PpcConvertToDoubleBitsInline(uint32_t value)
{
    // A host that flushes inputs loses a subnormal, and the conversion quiets signaling NaNs.
    const uint32_t magnitude = value & 0x7FFFFFFFu;
    if (magnitude - 1u < 0x007FFFFFu || magnitude >= 0x7F800000u) [[unlikely]]
        return PpcBitCastToU64Inline(PpcWidenExceptionalSingle(value));
    return PpcBitCastToU64Inline(static_cast<double>(PpcBitCastToFloatInline(value)));
}

inline bool PpcSingleBitsWidenOnHostInline(uint32_t value)
{
#if defined(__x86_64__) && !__FINITE_MATH_ONLY__
    // CVTSS2SD is exact for everything but signaling NaNs.
    return !std::isnan(PpcBitCastToFloatInline(value));
#else
    // The high bits vanish only for exponents 0 and 255. Keeping the low exponent
    // bit with the fraction makes only signed zeros pass in those two groups.
    const uint32_t high = (value + 0x00800000u) & 0x7F000000u;
    return high >= (value & 0x00FFFFFFu);
#endif
}

// lfs/lfsx/lfsu widening. Bit-identical to PpcConvertToDoubleBitsInline (the reference the runtime
// tests compare it against) but returns a double, so the value stays in a vector register.
inline double PpcWidenSingleBitsInline(uint32_t value)
{
    if (!PpcSingleBitsWidenOnHostInline(value)) [[unlikely]]
        return PpcWidenExceptionalSingle(value);
    return static_cast<double>(PpcBitCastToFloatInline(value));
}

inline double PpcWidenLaneInline(float lane)
{
    return PpcWidenSingleBitsInline(PpcBitCastToU32Inline(lane));
}

inline double PPC_PsToScalarInline(double value)
{
    return PpcWidenLaneInline(PpcGetPs0Inline(value));
}

// paired moves keep the double exponent and only reduce the significand.
inline constexpr uint64_t kPpcPsMoveUnit = uint64_t{1} << 29;

inline double PpcTruncatePsLaneInline(double value)
{
    return PpcBitCastToDoubleInline(PpcBitCastToU64Inline(value) & ~(kPpcPsMoveUnit - 1));
}

template <bool Sum1 = false>
inline double PpcRoundPs0Inline(double value)
{
    constexpr uint64_t exponent = 0x7FF0000000000000ull;
    constexpr uint64_t half = kPpcPsMoveUnit / 2;
    const uint64_t bits = PpcBitCastToU64Inline(value);
    const uint64_t tail = bits & (kPpcPsMoveUnit - 1);
    uint64_t result = bits - tail;
    // ps_sum1 runs the copied lane through the rounder even for a nan.
    if (tail == 0 || (!Sum1 && (bits & exponent) == exponent))
        return PpcBitCastToDoubleInline(result);

    const auto mode = MkwGetHostFpControl() & kMkwFpControlRoundingMask;
    const bool increment = mode == kMkwFpControlRoundingBits[0]
        ? tail > half || (tail == half && (result & kPpcPsMoveUnit))
        : mode == kMkwFpControlRoundingBits[2 + (bits >> 63)];
    if (increment)
    {
        result += kPpcPsMoveUnit;
        if ((bits & exponent) == 0)
            result &= ~exponent;
    }
    return PpcBitCastToDoubleInline(result);
}

// retain the discarded bits until the read. the estimate unit distinguishes
// a nonzero ps1 truncated to zero from an actual signed zero.
struct PpcExtendedPs1
{
    double source = 0;

    PpcExtendedPs1() = default;
    PpcExtendedPs1(float lane) : source(PpcWidenLaneInline(lane)) {}
    explicit PpcExtendedPs1(double lane) : source(lane) {}

    double Value() const { return PpcTruncatePsLaneInline(source); }
    operator float() const { return PpcNarrowPairedOperandInline(Value()); }

    double ReciprocalInput() const
    {
        const uint64_t magnitude = PpcBitCastToU64Inline(source) & 0x7FFFFFFFFFFFFFFFull;
        if (magnitude != 0 && magnitude < kPpcPsMoveUnit)
            return -std::fabs(source);
        return source;
    }

    // rsqrte uses the truncated fraction, including for nan payloads.
    double RsqrteInput() const
    {
        const uint64_t magnitude = PpcBitCastToU64Inline(source) & 0x7FFFFFFFFFFFFFFFull;
        return magnitude < kPpcPsMoveUnit ? ReciprocalInput() : Value();
    }
};

inline double PpcPsSumLaneInline(double a, double b)
{
    return PpcWidenLaneInline(PpcForceSingleValueInline(PpcFaddInline(a, b)));
}

// a raw single load, which may still be a subnormal or a signaling nan.
struct PpcLoadedSingle
{
    float value;
};

inline float PpcSingleValueInline(PpcLoadedSingle v)
{
#if defined(__x86_64__)
    return v.value;
#else
    // One reusable check per loaded value. The NaN result check sends
    // subnormals, which FZ would drop, to the exact path without testing every operand again.
    const uint32_t bits = PpcBitCastToU32Inline(v.value);
    return PpcBitCastToFloatInline(PpcSingleIsSubnormalInline(bits) ? 0x7FC00000u : bits);
#endif
}
inline float PpcSingleValueInline(float v) { return v; }
inline double PpcWidenSingleInline(PpcLoadedSingle v) { return PpcWidenLaneInline(v.value); }
inline double PpcWidenSingleInline(float v) { return static_cast<double>(v); }

// Keep the arithmetic fallback a leaf so live vectors survive the call. NaNs were handled before.
MKW_PPC_FORCE_INLINE double PpcWidenArithmeticOperandInline(PpcLoadedSingle v)
{
#if defined(__x86_64__)
    return static_cast<double>(v.value);
#else
    const uint32_t bits = PpcBitCastToU32Inline(v.value);
    return PpcSingleBitsWidenOnHostInline(bits) ? static_cast<double>(v.value) : PpcWidenExceptionalSingleInline(bits);
#endif
}

MKW_PPC_FORCE_INLINE double PpcWidenArithmeticOperandInline(float v)
{
    return static_cast<double>(v);
}

MKW_PPC_FORCE_INLINE uint32_t PpcQuietSingleNanBitsInline(PpcLoadedSingle value)
{
    return PpcQuietSingleNanBitsInline(value.value);
}

template <typename A, typename B, typename Op>
MKW_PPC_COLD_LEAF inline float PpcNativeSingleSlow(A a, B b, Op op)
{
    if (const uint32_t nan = PpcQuietSingleNanBitsInline(a))
        return PpcBitCastToFloatInline(nan);
    if (const uint32_t nan = PpcQuietSingleNanBitsInline(b))
        return PpcBitCastToFloatInline(nan);
    const double result = op(PpcWidenArithmeticOperandInline(a), PpcWidenArithmeticOperandInline(b));
    if ((PpcBitCastToU64Inline(result) << 1) > 0xFFE0000000000000ull)
        return PpcBitCastToFloatInline(0x7FC00000u);
    return PpcForceSingleValueExactInline(result);
}

template <bool CheckMin, typename A, typename B, typename Op>
inline float PpcNativeSingleInline(A a, B b, Op op)
{
    const float result = op(PpcFpModeOperandInline(PpcSingleValueInline(a)), PpcSingleValueInline(b));
    if (PpcSingleResultNeedsGenericInline<CheckMin>(result)) [[unlikely]]
        return PpcNativeSingleSlow(a, b, op);
    return result;
}

template <typename A, typename B>
inline float PpcFaddsSingleInline(A a, B b)
{
    return PpcNativeSingleInline<false>(a, b, [](auto x, auto y) { return x + y; });
}

template <typename A, typename B>
inline float PpcFsubsSingleInline(A a, B b)
{
    return PpcNativeSingleInline<false>(a, b, [](auto x, auto y) { return x - y; });
}

template <typename A, typename C>
inline float PpcFmulsSingleInline(A a, C c)
{
    return PpcNativeSingleInline<true>(a, c, [](auto x, auto y) { return x * y; });
}

template <typename A, typename B>
inline float PpcFdivsSingleInline(A a, B b)
{
    return PpcNativeSingleInline<true>(a, b, [](auto x, auto y) { return x / y; });
}

template <bool Subtract, bool Negate, bool SingleMultiplier>
inline float PpcRoundedMaddInline(double a, double c, double b)
{
    const float result = PpcAccurateSingleMaddInline<Subtract, SingleMultiplier>(a, c, b);
    if constexpr (Negate)
        return PpcNegateNonNanInline(result);
    return result;
}

template <bool Subtract, bool Negate, typename A, typename C, typename B>
MKW_PPC_COLD_PRESERVE inline float PpcMaddSingleSlow(A a, C c, B b)
{
    // a*c +/- b selects NaNs in register field order, before either negation.
    if (const uint32_t nan = PpcQuietSingleNanBitsInline(a))
        return PpcBitCastToFloatInline(nan);
    if (const uint32_t nan = PpcQuietSingleNanBitsInline(b))
        return PpcBitCastToFloatInline(nan);
    if (const uint32_t nan = PpcQuietSingleNanBitsInline(c))
        return PpcBitCastToFloatInline(nan);
    return PpcRoundedMaddInline<Subtract, Negate, true>(
        PpcWidenSingleInline(a), PpcWidenSingleInline(c), PpcWidenSingleInline(b));
}

// Three single operands need one fused rounding. Keep the double path for
// NaN selection, subnormals FZ would drop and the pre-round NI threshold.
template <bool Subtract, bool Negate, typename A, typename C, typename B>
inline float PpcMaddSingleInline(A a, C c, B b)
{
    const float addend = PpcSingleValueInline(b);
    const float result = PpcFusedMultiplyAddFloatInline(
        PpcSingleValueInline(a), PpcSingleValueInline(c), Subtract ? -addend : addend);
#if defined(__x86_64__) && defined(__FMA__)
    // Hardware FMA already rounds once and observes FTZ. Only FLT_MIN can
    // have rounded up from an exact tiny value that NI must flush.
    const bool slow = PpcSingleResultNeedsGenericInline<true>(result);
#else
    const bool slow = PpcSingleResultNeedsGenericInline<false>(result) || PpcNeedsNiRecheckInline(result);
#endif
    if (slow) [[unlikely]]
        return PpcMaddSingleSlow<Subtract, Negate>(a, c, b);
    return Negate ? -PpcFpModeOperandInline(result) : result;
}

// Float shadow of an FPR the translator knows holds a single (CxxLinearCodeGenerator.KnownSingleFpr.cs).
// A shadow is either exactly the float whose widening is the FPR's double, or a NaN meaning
// "unknown, use the double". An lfs shadow is the loaded float when the host widens it exactly and
// the NaN for every pattern the cold path widens. With FZ that includes subnormals, which the host
// would read as zero, so float arithmetic on a shadow sees the same value the double arithmetic does.
inline constexpr float kPpcUnknownSingleShadow = std::numeric_limits<float>::quiet_NaN();

// lfs widening that also produces the FPR's float shadow.
inline double PpcWidenSingleBitsInline(uint32_t value, float& shadow)
{
    if (!PpcSingleBitsWidenOnHostInline(value)) [[unlikely]] {
        shadow = kPpcUnknownSingleShadow;
        return PpcWidenExceptionalSingle(value);
    }
    const float single = PpcBitCastToFloatInline(value);
    shadow = single;
    return static_cast<double>(single);
}

inline double PpcPackPairedBitsInline(uint32_t ps0, uint32_t ps1)
{
#if defined(__x86_64__)
    return _mm_cvtsd_f64(_mm_castsi128_pd(_mm_unpacklo_epi32(
        _mm_cvtsi32_si128(static_cast<int>(ps1)), _mm_cvtsi32_si128(static_cast<int>(ps0)))));
#else
    return PpcBitCastToDoubleInline((static_cast<uint64_t>(ps0) << 32) | ps1);
#endif
}

inline PPC_FPR PpcMakePairedResultInline(float ps0, float ps1)
{
    PPC_FPR result{};
    result.paired.ps0 = ps0;
    result.paired.ps1 = ps1;
    return result;
}

extern "C" void PPC_Mtfsf(uint32_t fieldMask, double source);
extern "C" void PPC_Mtfsfi(uint32_t field, uint32_t value);
extern "C" void PPC_Mtfsb0(uint32_t bit);
extern "C" void PPC_Mtfsb1(uint32_t bit);
extern "C" double PPC_Mffs();
extern "C" uint32_t PPC_RecordFpscr(uint32_t cr);
extern "C" void PPC_SetResultFlags(uint32_t isSingle, double result);
extern "C" void PPC_PsSetResultFlags(uint32_t lane, double result);
extern "C" void PPC_SetCompareFlags(uint32_t crField, uint32_t cr);

extern "C" double PPC_PsAdd(double lhs, double rhs);
extern "C" double PPC_PsSub(double lhs, double rhs);
extern "C" double PPC_PsDiv(double lhs, double rhs);
extern "C" double PPC_PsNeg(double value);
extern "C" double PPC_PsMul(double lhs, double rhs);
extern "C" double PPC_PsMsub(double lhs, double mul, double sub);
extern "C" double PPC_PsMadd(double lhs, double mul, double add);
extern "C" double PPC_PsNmsub(double lhs, double mul, double sub);
extern "C" double PPC_PsMadds0(double lhs, double mul, double add);
extern "C" double PPC_PsMadds1(double lhs, double mul, double add);
extern "C" double PPC_PsNmadd(double lhs, double mul, double add);
extern "C" double PPC_PsSel(double lhs, double control, double rhs);
inline float PpcReciprocalLaneInline(float lane)
{
    return static_cast<float>(PpcApproximateReciprocalInline(PpcWidenLaneInline(lane)));
}

extern "C" inline double PPC_PsRes(double value)
{
    return PpcPackPairedInline(PpcReciprocalLaneInline(PpcGetPs0Inline(value)),
                               PpcReciprocalLaneInline(PpcGetPs1Inline(value)));
}

inline uint32_t PpcPsRsqrteLaneBitsInline(float lane)
{
    // both lanes truncate the estimate. every finite nonzero result fits a normal single.
    const double input = PpcWidenLaneInline(lane);
    return PpcConvertToSingleFTZInline(PpcBitCastToU64Inline(PpcApproximateReciprocalSquareRootInline(input)));
}

extern "C" double PPC_PsRsqrte(double value);
// Pack a scalar double into a paired-single FPR value (ps0=ps1=float(value)).
extern "C" double PPC_PsFromScalar(double value);
// Extract the ps0 lane as a scalar double (used to feed single-precision ops).
extern "C" double PPC_PsToScalar(double value);
extern "C" double PPC_PsMerge00(double a, double b);
extern "C" double PPC_PsMerge01(double a, double b);
extern "C" double PPC_PsMerge10(double a, double b);
extern "C" double PPC_PsMerge11(double a, double b);
extern "C" double PPC_Fsqrt(double value);

// Hot scalar float helpers, defined inline so the compiler can see through them instead of
// taking a cross-TU caller-saved register barrier at ~2,500 call sites in the hottest float
// code in the game (bodies moved verbatim from ppc_helpers.cpp/fpu_helpers.cpp). PPC_PsRes
// above uses the same pattern.

inline double PpcFresScalarInline(double value)
{
    // fres reads a double and replicates the single estimate into both lanes.
    const float result = static_cast<float>(PpcApproximateReciprocalInline(value));
    return PpcPackPairedInline(result, result);
}

// older translations pass a packed pair to this entry point.
extern "C" inline double PPC_Fres(double value)
{
    return PpcFresScalarInline(PPC_PsToScalarInline(value));
}

extern "C" inline double PPC_Frsqrte(double value)
{
    // frsqrte (opcode 63) takes the full scalar-double input (generated code normalizes
    // scalar/paired ownership beforehand) and returns exact Gekko estimate bits only; FPSCR/
    // Rc/FPRF updates need instruction-level context this value-only helper doesn't have.
    return PpcApproximateReciprocalSquareRootInline(value);
}

extern "C" inline double PPC_Fsel(double control, double negative, double positive)
{
#if defined(__x86_64__) && !__FINITE_MATH_ONLY__
    return control >= 0.0 ? positive : negative;
#else
    const uint64_t bits = PpcBitCastToU64Inline(control);
    return (bits <= 0x7FF0000000000000ull || bits == 0x8000000000000000ull) ? positive : negative;
#endif
}

extern "C" inline double PPC_Fctiwz(double value)
{
    CpuContext* cpu = TryGetCpuContext();
    const uint64_t magnitude = PpcBitCastToU64Inline(value) & 0x7FFFFFFFFFFFFFFFull;
    if (cpu && magnitude < PpcBitCastToU64Inline(2147483648.0)) [[likely]] {
        const auto word = static_cast<int32_t>(value);
        // compare bits so a host that flushes inputs cannot hide a fractional one.
        const bool inexact = magnitude != PpcBitCastToU64Inline(std::fabs(static_cast<double>(word)));
        constexpr uint32_t xx = 1u << 25, fr = 1u << 18, fi = 1u << 17;
        // the first inexact result also has to raise fx.
        if (!inexact || (cpu->fpscr & xx)) [[likely]] {
            cpu->fpscr = (cpu->fpscr & ~(fr | fi)) | (inexact ? fi : 0u);
            return PpcPackIntegerWordInline(static_cast<uint32_t>(word), std::signbit(value));
        }
    }
    return PpcFctiwInline(value, 1u, cpu ? &cpu->fpscr : nullptr);
}

extern "C" double PPC_Fmadd(double multiplicand, double multiplier, double addend);
extern "C" double PPC_Fmsub(double multiplicand, double multiplier, double subtractor);
extern "C" double PPC_Fnmadd(double multiplicand, double multiplier, double addend);
extern "C" double PPC_Fnmsub(double multiplicand, double multiplier, double subtractor);
// Single-precision scalar helpers (fadds/fsubs/fmuls/fdivs and fused variants).
extern "C" double PPC_Fadds(double a, double b);
extern "C" double PPC_Fsubs(double a, double b);
extern "C" double PPC_Fmuls(double a, double b);
extern "C" double PPC_Fdivs(double a, double b);
// The fused single-precision family is a thin wrapper over the Ppc*Inline
// bodies above; keeping the wrapper out of line meant the wrapper itself was
// the register barrier. See the block at PPC_Fres for why there is no LTO to
// fall back on.
extern "C" inline double PPC_Fmadds(double multiplicand, double multiplier, double addend)
{
    return PpcFmaddsInline(multiplicand, multiplier, addend);
}

extern "C" inline double PPC_Fmsubs(double multiplicand, double multiplier, double subtractor)
{
    return PpcFmsubsInline(multiplicand, multiplier, subtractor);
}

extern "C" inline double PPC_Fnmadds(double multiplicand, double multiplier, double addend)
{
    return PpcFnmaddsInline(multiplicand, multiplier, addend);
}

extern "C" inline double PPC_Fnmsubs(double multiplicand, double multiplier, double subtractor)
{
    return PpcFnmsubsInline(multiplicand, multiplier, subtractor);
}

extern "C" double PPC_Fctiw(double value);   // Convert float to int using FPSCR rounding mode
extern "C" void PPC_Stfiwx(uint32_t addr, double fprValue);  // Store Float as Integer Word (indexed)
extern "C" double PPC_PsSum0(double a, double b, double c);
extern "C" double PPC_PsSum1(double a, double b, double c);
extern "C" double PPC_PsMuls0(double a, double c);
extern "C" double PPC_PsMuls1(double a, double c);
extern "C" double PPC_PsAbs(double value);

// Floating-point comparison helper (fcmpu/fcmpo)
extern "C" void PPC_Fcmp(uint32_t crField, double a, double b);
extern "C" void PPC_PsCmpo0(uint32_t crField, double a, double b);
extern "C" void PPC_PsCmpu0(uint32_t crField, double a, double b);
extern "C" void PPC_PsCmpo1(uint32_t crField, double a, double b);
extern "C" void PPC_PsCmpu1(uint32_t crField, double a, double b);
extern "C" double PPC_PsNabs(double value);
extern "C" double PPC_PsMr(double value);
