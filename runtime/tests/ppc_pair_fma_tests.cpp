#include "isa/ppc_isa_float.h"

#include <array>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>

#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace {

bool SameBits(double lhs, double rhs)
{
    return PpcBitCastToU64Inline(lhs) == PpcBitCastToU64Inline(rhs);
}

// the oracle is the only code in the v2 test that needs fma3.
__attribute__((target("fma"), noinline))
float HardwareFma(float a, float c, float b)
{
    return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(c), _mm_set_ss(b)));
}

__attribute__((target("fma"), noinline))
double HardwareFma(double a, double c, double b)
{
    return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(c), _mm_set_sd(b)));
}

float SubtractAddend(float b, bool subtract)
{
    return subtract && !std::isnan(b) ? -b : b;
}

float ReferencePairedFma(float a, float c, float b)
{
    for (float value : {a, b, c}) {
        const uint32_t bits = PpcBitCastToU32Inline(value);
        if ((bits & 0x7FFFFFFFu) > 0x7F800000u)
            return PpcBitCastToFloatInline(bits | 0x00400000u);
    }
    const float result = HardwareFma(a, c, b);
    return std::isnan(result) ? PpcBitCastToFloatInline(0x7FC00000u) : result;
}

bool CheckPair(double actual, float a0, float a1, float c0, float c1, float b0, float b1,
               bool subtract, const char* operation)
{
    const float expected0 = ReferencePairedFma(a0, c0, SubtractAddend(b0, subtract));
    const float expected1 = ReferencePairedFma(a1, c1, SubtractAddend(b1, subtract));
    const double expected = PpcPackPairedInline(expected0, expected1);
    if (SameBits(actual, expected)) {
        return true;
    }
    std::fprintf(stderr, "%s produced the wrong paired lanes (0x%016llx, expected 0x%016llx)\n",
                 operation, static_cast<unsigned long long>(PpcBitCastToU64Inline(actual)),
                 static_cast<unsigned long long>(PpcBitCastToU64Inline(expected)));
    return false;
}

bool CheckNegatedPair(double actual, float a0, float a1, float c0, float c1, float b0, float b1,
                      bool subtract, const char* operation)
{
    const float raw0 = ReferencePairedFma(a0, c0, SubtractAddend(b0, subtract));
    const float raw1 = ReferencePairedFma(a1, c1, SubtractAddend(b1, subtract));
    const float expected0 = std::isnan(raw0) ? raw0 : -raw0;
    const float expected1 = std::isnan(raw1) ? raw1 : -raw1;
    const double expected = PpcPackPairedInline(expected0, expected1);
    if (SameBits(actual, expected)) {
        return true;
    }
    std::fprintf(stderr, "%s produced the wrong paired lanes (0x%016llx, expected 0x%016llx)\n",
                 operation, static_cast<unsigned long long>(PpcBitCastToU64Inline(actual)),
                 static_cast<unsigned long long>(PpcBitCastToU64Inline(expected)));
    return false;
}

bool CheckPairedFamily(float a0, float a1, float c0, float c1, float b0, float b1)
{
    const double a = PpcPackPairedInline(a0, a1);
    const double c = PpcPackPairedInline(c0, c1);
    const double b = PpcPackPairedInline(b0, b1);

    bool ok = true;
    ok &= CheckPair(PPC_PsMaddNoNiInline(a, c, b), a0, a1, c0, c1, b0, b1, false, "ps_madd");
    ok &= CheckPair(PPC_PsMsubNoNiInline(a, c, b), a0, a1, c0, c1, b0, b1, true, "ps_msub");
    ok &= CheckPair(PPC_PsMadds0Inline(a, c, b), a0, a1, c0, c0, b0, b1, false, "ps_madds0");
    ok &= CheckPair(PPC_PsMadds1Inline(a, c, b), a0, a1, c1, c1, b0, b1, false, "ps_madds1");
    ok &= CheckNegatedPair(PPC_PsNmaddInline(a, c, b), a0, a1, c0, c1, b0, b1, false, "ps_nmadd");
    ok &= CheckNegatedPair(PPC_PsNmsubNoNiInline(a, c, b), a0, a1, c0, c1, b0, b1, true,
                           "ps_nmsub");
    return ok;
}

bool CheckPairedSpecialCases()
{
    const float posQNaN = PpcBitCastToFloatInline(0x7FC12345u);
    const float negQNaN = PpcBitCastToFloatInline(0xFFC54321u);
    const float sNaN = PpcBitCastToFloatInline(0x7F812345u);

    bool ok = true;
    // Signed-zero propagation and exact cancellation across both lanes and broadcast ops.
    ok &= CheckPairedFamily(0.0f, -0.0f, 1.0f, 1.0f, 0.0f, -0.0f);
    ok &= CheckPairedFamily(-0.0f, 0.0f, 1.0f, -1.0f, -0.0f, -0.0f);
    ok &= CheckPairedFamily(3.0f, -3.0f, 2.0f, 2.0f, -6.0f, 6.0f);
    // Distinct broadcast multiplier lanes to catch ps_madds0 / ps_madds1 lane selection bugs.
    ok &= CheckPairedFamily(2.0f, 5.0f, 7.0f, -11.0f, 13.0f, -17.0f);
    // Quiet and signaling NaNs: verify negated ops preserve NaN sign bits.
    ok &= CheckPairedFamily(posQNaN, 2.0f, 3.0f, -4.0f, 1.0f, negQNaN);
    ok &= CheckPairedFamily(sNaN, 1.0f, 2.0f, 3.0f, 4.0f, sNaN);
    const float inf = std::numeric_limits<float>::infinity();
    ok &= CheckPairedFamily(inf, 2.0f, 0.0f, -4.0f, 1.0f, 3.0f);
    ok &= CheckPairedFamily(inf, -inf, 1.0f, 1.0f, -inf, -inf);
    ok &= CheckPairedFamily(inf, 2.0f, 0.0f, sNaN, negQNaN, posQNaN);
    return ok;
}

#if defined(__GNUC__) || defined(__clang__)
#define PPC_FMA_TEST_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define PPC_FMA_TEST_NOINLINE __declspec(noinline)
#else
#define PPC_FMA_TEST_NOINLINE
#endif

PPC_FMA_TEST_NOINLINE float EvalFloatFma(float a, float c, float b)
{
    const float result = PpcFusedMultiplyAddFloatInline(a, c, b);
#if defined(__FMA__)
    return PpcResolveNanLaneInline(result, a, b, c);
#else
    return result;
#endif
}

// Volatiles pin the call between feclearexcept and fetestexcept; Clang would otherwise move it.
float EvaluateTrackingInvalid(float (*eval)(float, float, float), float a, float c, float b,
                              bool& invalid)
{
    volatile float va = a;
    volatile float vc = c;
    volatile float vb = b;
    volatile float result;
    std::feclearexcept(FE_ALL_EXCEPT);
    result = eval(va, vc, vb);
    invalid = std::fetestexcept(FE_INVALID) != 0;
    return result;
}

PPC_FMA_TEST_NOINLINE double EvalPsMsub(double a, double c, double b)
{
    return PPC_PsMsubNoNiInline(a, c, b);
}

PPC_FMA_TEST_NOINLINE double EvalPsNmsub(double a, double c, double b)
{
    return PPC_PsNmsubNoNiInline(a, c, b);
}

// Same pinning as EvaluateTrackingInvalid, for a paired op on operands only known at run time.
double EvaluatePairTrackingInvalid(double (*eval)(double, double, double), double a, double c,
                                   double b, bool& invalid)
{
    volatile double va = a;
    volatile double vc = c;
    volatile double vb = b;
    volatile double result;
    std::feclearexcept(FE_ALL_EXCEPT);
    result = eval(va, vc, vb);
    invalid = std::fetestexcept(FE_INVALID) != 0;
    return result;
}

// subtracting a nan preserves its sign. only signaling nans raise invalid here.
bool CheckRuntimeFusedSubtract(const char* mode)
{
    struct Case {
        float b0;
        float b1;
        uint32_t lane0;
        uint32_t lane1;
        bool invalid;
        const char* label;
    };
    const float negQNaN = PpcBitCastToFloatInline(0xFFC54321u);
    const float posSNaN = PpcBitCastToFloatInline(0x7F812345u);
    const float negSNaN = PpcBitCastToFloatInline(0xFF812345u);
    // a = (2, 3), c = (5, 7): a*c - b = (10 - b0, 21 - b1).
    const std::array<Case, 4> cases{{
        {1.0f, 0.5f, PpcBitCastToU32Inline(9.0f), PpcBitCastToU32Inline(20.5f), false,
         "finite"},
        {negQNaN, 1.0f, 0xFFC54321u, PpcBitCastToU32Inline(20.0f), false, "-qNaN subtractor"},
        {1.0f, posSNaN, PpcBitCastToU32Inline(9.0f), 0x7FC12345u, true, "+sNaN subtractor"},
        {negSNaN, 1.0f, 0xFFC12345u, PpcBitCastToU32Inline(20.0f), true, "-sNaN subtractor"},
    }};
    const double a = PpcPackPairedInline(2.0f, 3.0f);
    const double c = PpcPackPairedInline(5.0f, 7.0f);

    bool ok = true;
    for (const Case& tc : cases) {
        const double b = PpcPackPairedInline(tc.b0, tc.b1);
        const auto lane = [](uint32_t bits, bool negate) {
            const bool isNan = (bits & 0x7FFFFFFFu) > 0x7F800000u;
            return negate && !isNan ? bits ^ 0x80000000u : bits;
        };
        for (const bool negated : {false, true}) {
            bool invalid = false;
            const double actual = EvaluatePairTrackingInvalid(negated ? &EvalPsNmsub : &EvalPsMsub,
                                                              a, c, b, invalid);
            const double expected = PpcPackPairedInline(
                PpcBitCastToFloatInline(lane(tc.lane0, negated)),
                PpcBitCastToFloatInline(lane(tc.lane1, negated)));
            if (!SameBits(actual, expected) || invalid != tc.invalid) {
                std::fprintf(stderr,
                             "%s %s (%s): got 0x%016llx (FE_INVALID=%d), expected 0x%016llx "
                             "(FE_INVALID=%d)\n",
                             mode, negated ? "ps_nmsub" : "ps_msub", tc.label,
                             static_cast<unsigned long long>(PpcBitCastToU64Inline(actual)),
                             invalid ? 1 : 0,
                             static_cast<unsigned long long>(PpcBitCastToU64Inline(expected)),
                             tc.invalid ? 1 : 0);
                ok = false;
            }
        }
    }
    return ok;
}

bool CheckInvalidExceptionParity(const char* mode)
{
    constexpr float kInf = std::numeric_limits<float>::infinity();
    const float posQNaN = PpcBitCastToFloatInline(0x7FC01234u);
    const float negQNaN = PpcBitCastToFloatInline(0xFFC05678u);
    const float sNaN = PpcBitCastToFloatInline(0x7F801234u);

    struct Case {
        float a;
        float c;
        float b;
        uint32_t bits;
        bool invalid;
    };
    const std::array<Case, 7> cases{{
        {0.0f, kInf, posQNaN, 0x7fc01234u, false},
        {kInf, 0.0f, posQNaN, 0x7fc01234u, false},
        {-0.0f, -kInf, posQNaN, 0x7fc01234u, false},
        {0.0f, -kInf, negQNaN, 0xffc05678u, false},
        {kInf, 1.0f, -kInf, 0x7fc00000u, true},
        {sNaN, 1.0f, 0.0f, 0x7fc01234u, true},
        {1.0f, 1.0f, posQNaN, 0x7fc01234u, false},
    }};

    bool ok = true;
    for (const Case& tc : cases) {
        bool invalid = false;
        const float actual = EvaluateTrackingInvalid(&EvalFloatFma, tc.a, tc.c, tc.b, invalid);
        if (PpcBitCastToU32Inline(actual) != tc.bits || invalid != tc.invalid) {
            std::fprintf(stderr, "%s got 0x%08x (invalid=%d), expected 0x%08x (invalid=%d)\n",
                         mode, PpcBitCastToU32Inline(actual), invalid, tc.bits, tc.invalid);
            ok = false;
        }
    }
    return ok;
}

bool CheckFmaResult(float actual, float expected, float a, float c, float b, const char* path,
                    const char* context)
{
    if (PpcBitCastToU32Inline(actual) == PpcBitCastToU32Inline(expected)) {
        return true;
    }
    std::fprintf(stderr,
                 "%s %s: fma(%a, %a, %a) = %a (0x%08x), expected %a (0x%08x)\n", context, path,
                 static_cast<double>(a), static_cast<double>(c), static_cast<double>(b),
                 static_cast<double>(actual), PpcBitCastToU32Inline(actual),
                 static_cast<double>(expected), PpcBitCastToU32Inline(expected));
    return false;
}

bool CheckScalarFma(float a, float c, float b, const char* context)
{
    return CheckFmaResult(EvalFloatFma(a, c, b), ReferencePairedFma(a, c, b), a, c, b, "single", context);
}

bool CheckScalarFma(double a, double c, double b, const char* context)
{
    double expected = HardwareFma(a, c, b);
    if (std::isnan(expected)) {
        expected = PpcBitCastToDoubleInline(0x7ff8000000000000ULL);
        for (double operand : {a, b, c}) {
            const uint64_t bits = PpcBitCastToU64Inline(operand);
            if ((bits << 1) > 0xffe0000000000000ULL) {
                expected = PpcBitCastToDoubleInline(bits | 0x0008000000000000ULL);
                break;
            }
        }
    }
    const double actual = PpcFmaddInline(a, c, b);
    if (SameBits(actual, expected))
        return true;
    std::fprintf(stderr, "%s double fma(%a, %a, %a) = %a (%016llx), expected %a (%016llx)\n",
                 context, a, c, b, actual, static_cast<unsigned long long>(PpcBitCastToU64Inline(actual)),
                 expected, static_cast<unsigned long long>(PpcBitCastToU64Inline(expected)));
    return false;
}

// a*c sits just below a float halfway point, so fused gives b; rounding to double first lands on
// the halfway point and ties-to-even picks the next float.
bool CheckHalfwayDoubleRounding(bool hardware)
{
    const float a = 1.0f + std::ldexp(1.0f, -23);
    const float c = 64.0f * (1.0f - std::ldexp(1.0f, -23));
    const float b = std::ldexp(1.0f, 30) + std::ldexp(1.0f, 7);

    const float fused = EvalFloatFma(a, c, b);
    const float viaDouble =
        static_cast<float>(static_cast<double>(a) * static_cast<double>(c) + static_cast<double>(b));
    if (fused != b || viaDouble == fused) {
        std::fprintf(stderr, "halfway case no longer exercises double rounding\n");
        return false;
    }

    if (!hardware)
        return CheckFmaResult(EvalFloatFma(-a, c, -b), -b, -a, c, -b, "single", "negative tie");
    bool ok = CheckScalarFma(a, c, b, "halfway double rounding");
    ok &= CheckScalarFma(-a, c, -b, "halfway double rounding (negated)");
    ok &= CheckPairedFamily(a, -a, c, c, b, -b);
    return ok;
}

// subnormal midpoints have a different spacing.
bool CheckSubnormalHalfwayDoubleRounding()
{
    const float a = -std::ldexp(3.0f + std::ldexp(3.0f, -20), -75);
    const float c = std::ldexp(1.0f - std::ldexp(1.0f, -20), -75);
    const float b = std::numeric_limits<float>::min();

    const float fused = EvalFloatFma(a, c, b);
    const float viaDouble =
        static_cast<float>(static_cast<double>(a) * static_cast<double>(c) + static_cast<double>(b));
    if (PpcBitCastToU32Inline(fused) != 0x007FFFFFu || viaDouble == fused) {
        std::fprintf(stderr, "subnormal halfway case no longer exercises double rounding\n");
        return false;
    }

    return CheckFmaResult(EvalFloatFma(-a, c, -b), -fused, -a, c, -b, "single", "negative tiny tie");
}

bool CheckEdgeValues(const char* mode)
{
    constexpr float kInf = std::numeric_limits<float>::infinity();
    const std::array<float, 20> values{
        0.0f,
        -0.0f,
        1.0f,
        -1.0f,
        0.5f,
        1.0f + std::numeric_limits<float>::epsilon(),
        1.0f - 0x1p-24f,
        PpcBitCastToFloatInline(0x007fffffu),
        PpcBitCastToFloatInline(0x7f801234u),
        PpcBitCastToFloatInline(0xffc05678u),
        std::numeric_limits<float>::min(),
        -std::numeric_limits<float>::min(),
        std::numeric_limits<float>::denorm_min(),
        -std::numeric_limits<float>::min() * 0.75f,
        std::numeric_limits<float>::max(),
        -std::numeric_limits<float>::max(),
        std::ldexp(1.0f, -63),
        std::ldexp(1.0f, 64),
        kInf,
        -kInf,
    };

    for (const float a : values) {
        for (const float c : values) {
            for (const float b : values) {
                if (!CheckScalarFma(a, c, b, mode))
                    return false;
            }
        }
    }
    constexpr double inf = std::numeric_limits<double>::infinity();
    constexpr double tiny = std::numeric_limits<double>::denorm_min();
    constexpr double min = std::numeric_limits<double>::min();
    constexpr double max = std::numeric_limits<double>::max();
    const double doubles[] = {
        0.0, -0.0, 1.0, -1.0, 0.5, 1.0 + 0x1p-52, 1.0 - 0x1p-53,
        tiny, -tiny, min, -min, PpcBitCastToDoubleInline(0x000fffffffffffffULL),
        0x1p-511, 0x1p512, max, -max, inf, -inf,
        PpcBitCastToDoubleInline(0x7ff0000000000001ULL),
        PpcBitCastToDoubleInline(0xfff8123456789abcULL),
    };
    for (double a : doubles)
        for (double c : doubles)
            for (double b : doubles)
                if (!CheckScalarFma(a, c, b, mode))
                    return false;
    return true;
}

struct SplitMix64 {
    uint64_t state;

    uint64_t Next()
    {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
};

float RandomFloat(SplitMix64& rng)
{
    const uint64_t r = rng.Next();
    if ((r & 3u) == 0) {
        // Any bit pattern: NaNs, infinities, subnormals and extreme exponents.
        return PpcBitCastToFloatInline(static_cast<uint32_t>(r >> 32));
    }
    // Ordinary magnitudes, where the fast path does its work.
    const uint32_t sign = static_cast<uint32_t>(r >> 63) << 31;
    const uint32_t exponent = 127u - 40u + static_cast<uint32_t>((r >> 40) % 81u);
    const uint32_t mantissa = static_cast<uint32_t>(r >> 8) & 0x007FFFFFu;
    return PpcBitCastToFloatInline(sign | (exponent << 23) | mantissa);
}

bool CheckRandomized(const char* mode)
{
    SplitMix64 rng{0x5EED0F7A11ULL};
    int failures = 0;
    for (int i = 0; i < 1'000'000 && failures < 8; ++i) {
        const float a = RandomFloat(rng);
        const float c = RandomFloat(rng);
        float b = RandomFloat(rng);
        if ((rng.Next() & 7u) == 0) {
            // Near-total cancellation against the exact product.
            b = -static_cast<float>(static_cast<double>(a) * static_cast<double>(c));
        }
        if (!CheckScalarFma(a, c, b, mode))
            ++failures;

        const double x = PpcBitCastToDoubleInline(rng.Next());
        const double z = PpcBitCastToDoubleInline(rng.Next());
        const double y = (rng.Next() & 7u) == 0 ? -(x * z) : PpcBitCastToDoubleInline(rng.Next());
        if (!CheckScalarFma(x, z, y, mode))
            ++failures;
    }
    return failures == 0;
}

bool CheckPairArithmeticFollowsNiMode()
{
    const float tiny = PpcBitCastToFloatInline(1u);
    const auto x = PpcPsToM128Inline(PpcPackPairedInline(tiny, 4.0f));
    const auto y = PpcPsToM128Inline(PpcPackPairedInline(0.0f, 1.0f));
    const auto z = PpcPsToM128Inline(PpcPackPairedInline(1.0f, 2.0f));
    auto compute = [&] {
        return std::array{PpcM128ToPsInline(PpcAddPairInline(x, y)), PpcM128ToPsInline(PpcSubPairInline(x, y)),
                          PpcM128ToPsInline(PpcMulPairInline(x, z)), PpcM128ToPsInline(PpcDivPairInline(x, z))};
    };
    MkwApplyHostNiMode(0);
    const auto ieee = compute();
    MkwApplyHostNiMode(4u);
    const auto flushed = compute();
    MkwApplyHostNiMode(0);
    constexpr float other[]{5.0f, 3.0f, 8.0f, 2.0f};
    bool ok = true;
    for (size_t i = 0; i < ieee.size(); ++i) {
        if (!SameBits(ieee[i], PpcPackPairedInline(tiny, other[i])) ||
            !SameBits(flushed[i], PpcPackPairedInline(0.0f, other[i]))) {
            std::fprintf(stderr, "paired operation %zu ignored NI change\n", i);
            ok = false;
        }
    }
    return ok;
}

// NI flushes results, never operands. With FZ the host drops the operands too.
bool CheckPairKeepsSubnormalOperandsUnderNi()
{
#if defined(__x86_64__)
    const auto x = PpcPsToM128Inline(PpcPackPairedBitsInline(0x00000001u, 0x80000001u));
    const auto minNormal = PpcSplatPairInline(std::numeric_limits<float>::min());
    const auto large = PpcSplatPairInline(0x1p100f);
    const auto zero = PpcSplatPairInline(0.0f);
    MkwApplyHostNiMode(4u);
    const std::array results{
        PpcM128ToPsInline(PpcAddPairInline(x, minNormal)),
        PpcM128ToPsInline(PpcSubPairInline(x, minNormal)),
        PpcM128ToPsInline(PpcMulPairInline(x, large)),
        PpcM128ToPsInline(PpcDivPairInline(x, PpcSplatPairInline(0x1p-100f))),
        PpcM128ToPsInline(PpcFmaddPairInline(x, large, zero)),
        PpcM128ToPsInline(PpcFmsubPairInline(large, x, zero)),
    };
    MkwApplyHostNiMode(0);
    const double scaled = PpcPackPairedInline(0x1p-49f, -0x1p-49f);
    const std::array expected{
        PpcPackPairedBitsInline(0x00800001u, 0x00000000u),
        PpcPackPairedBitsInline(0x80000000u, 0x80800001u),
        scaled, scaled, scaled, scaled,
    };
    bool ok = true;
    for (size_t i = 0; i < results.size(); ++i) {
        if (!SameBits(results[i], expected[i])) {
            std::fprintf(stderr, "paired operation %zu under NI: 0x%016llx, expected 0x%016llx\n", i,
                         static_cast<unsigned long long>(PpcBitCastToU64Inline(results[i])),
                         static_cast<unsigned long long>(PpcBitCastToU64Inline(expected[i])));
            ok = false;
        }
    }
    return ok;
#else
    return true;
#endif
}

// Same ps_msub either side of an NI toggle must give a subnormal then 0; catches the v3 asm being
// merged or moved across the MXCSR write.
bool CheckFusedSubtractFollowsNiMode()
{
#if defined(__x86_64__)
    const float denormal = PpcBitCastToFloatInline(0x00000001u);
    const double a = PpcPackPairedInline(denormal, 2.0f);
    const double c = PpcPackPairedInline(std::ldexp(1.0f, 22), 3.0f);
    const double b = PpcPackPairedInline(0.0f, 1.0f);

    MkwApplyHostNiMode(0);
    const double ieee = PPC_PsMsubNoNiInline(a, c, b);
    MkwApplyHostNiMode(0x4u);
    const double flushed = PPC_PsMsubNoNiInline(a, c, b);
    MkwApplyHostNiMode(0);

    const double expectedIeee = PpcPackPairedInline(PpcBitCastToFloatInline(0x00400000u), 5.0f);
    const double expectedFlushed = PpcPackPairedInline(0.0f, 5.0f);
    if (SameBits(ieee, expectedIeee) && SameBits(flushed, expectedFlushed)) {
        return true;
    }
    std::fprintf(stderr,
                 "ps_msub across an NI toggle: got 0x%016llx then 0x%016llx, expected 0x%016llx "
                 "then 0x%016llx\n",
                 static_cast<unsigned long long>(PpcBitCastToU64Inline(ieee)),
                 static_cast<unsigned long long>(PpcBitCastToU64Inline(flushed)),
                 static_cast<unsigned long long>(PpcBitCastToU64Inline(expectedIeee)),
                 static_cast<unsigned long long>(PpcBitCastToU64Inline(expectedFlushed)));
    return false;
#else
    return true;
#endif
}

bool CheckFmaVectors(unsigned mode)
{
    const bool flush = (mode & 4) != 0;
    const bool up = (mode & 3) == 2;
    const bool down = (mode & 3) == 3;
    const bool nearest = (mode & 3) == 0;
    const double tiny = PpcBitCastToDoubleInline(1);
    const double max = std::numeric_limits<double>::max();
    const auto check = [mode](double actual, uint64_t expected, const char* name) {
        if (PpcBitCastToU64Inline(actual) == expected)
            return true;
        std::fprintf(stderr, "%s fpscr=%u got %016llx, expected %016llx\n", name, mode,
                     static_cast<unsigned long long>(PpcBitCastToU64Inline(actual)),
                     static_cast<unsigned long long>(expected));
        return false;
    };
    constexpr uint64_t one = 0x3ff0000000000000ULL;
    constexpr uint64_t sign = 0x8000000000000000ULL;
    bool ok = check(PpcFmaddInline(1, 1, 0x1p-53), one + up, "even tie");
    ok &= check(PpcFmaddInline(1, 1 + 0x1p-52, 0x1p-53), one + 1 + (up || nearest), "odd tie");
    ok &= check(PpcFnmaddInline(1, 1, 0x1p-53), sign | (one + up), "negate after rounding");
    ok &= check(PpcFmaddInline(1, 1, -1), down ? sign : 0, "cancellation");
    ok &= check(PpcFmaddInline(-0.0, 1, -0.0), sign, "negative zero");
    ok &= check(PpcFmaddInline(1 + 0x1p-52, 1 - 0x1p-52, -1), 0xb970000000000000ULL, "product tail");
    ok &= check(PpcFmaddInline(max, 2, -max), 0x7fefffffffffffffULL, "cancel overflow");
    ok &= check(PpcFmaddInline(max, 2, 0), 0x7fefffffffffffffULL + (nearest || up), "overflow");
    ok &= check(PpcFmaddInline(tiny, 0.5, 0), up && !flush, "half subnormal");
    ok &= check(PpcFmaddInline(-tiny, tiny, 0), sign | (down && !flush), "negative underflow");
    ok &= check(PpcFmaddInline(tiny, 0x1p1023, 0), 0x3cc0000000000000ULL, "subnormal input");
    ok &= check(PpcFmaddInline(-tiny, tiny, 1), one - (down || (mode & 3) == 1), "sticky subtraction");
    const double nan = PpcBitCastToDoubleInline(0xfff0000000000042ULL);
    const double other = PpcBitCastToDoubleInline(0x7ff8123456789abcULL);
    ok &= check(PpcFnmsubInline(1, other, nan), 0xfff8000000000042ULL, "subtractor nan");
    ok &= check(PpcFmaddInline(other, nan, nan), 0x7ff8123456789abcULL, "first nan");
    ok &= check(PpcFmaddInline(0, std::numeric_limits<double>::infinity(), 1),
                0x7ff8000000000000ULL, "invalid product");
    ok &= check(PpcFmaddsInline(1, 1 + 0x1p-25, -1), 0x3e70000000000000ULL, "25-bit multiplier");
    ok &= check(PpcFmaddsInline(1, 1, 0x1p-24 + 0x1p-76), one + ((nearest || up) ? 0x20000000 : 0),
                "single just above midpoint");

    const double ones = PpcPackPairedInline(1, 1);
    const double signedOnes = PpcPackPairedInline(1, -1);
    const double half = PpcPackPairedInline(0x1p-24f, -0x1p-24f);
    const uint64_t ties = (uint64_t{0x3f800000u + up} << 32) | (0xbf800000u + down);
    ok &= check(PPC_PsMaddNoNiInline(signedOnes, ones, half), ties, "paired ties");
    ok &= check(PPC_PsNmsubNoNiInline(signedOnes, ones, PpcPackPairedInline(-0x1p-24f, 0x1p-24f)),
                ties ^ 0x8000000080000000ULL, "paired negated ties");
    const double small = PpcPackPairedBitsInline(1, 0x80000001u);
    ok &= check(PPC_PsMaddNoNiInline(small, PpcPackPairedInline(0x1p100f, 0.5f), 0.0),
                0x2700000080000000ULL | (down && !flush), "paired subnormals");
    const double boundary = PpcPackPairedInline(0x1p-126f, -0x1p-126f);
    const uint64_t above = nearest || up ? 0x00800000u : 0x007fffffu;
    const uint64_t below = nearest || down ? 0x80800000u : 0x807fffffu;
    ok &= check(PPC_PsMsubNoNiInline(small, PpcPackPairedInline(0x1p-51f, 0x1p-51f),
                                      PpcPackPairedInline(-0x1p-126f, 0x1p-126f)),
                0x0080000080800000ULL + (uint64_t{up} << 32) + down, "paired above min");
    ok &= check(PPC_PsMaddNoNiInline(small, PpcPackPairedInline(-0x1p-51f, -0x1p-51f), boundary),
                flush ? 0x80000000u : (above << 32) | below, "paired below min");
    ok &= check(PPC_PsNmsubNoNiInline(PpcPackPairedBitsInline(0xff801234u, 0x3f800000u),
                                      PpcPackPairedBitsInline(0x7fc05678u, 0x7fc05678u),
                                      PpcPackPairedBitsInline(0x7fc01111u, 0xff801111u)),
                0xffc01234ffc01111ULL, "paired nan order");
    return ok;
}

bool CheckAgainstReference()
{
    const bool hardware = __builtin_cpu_supports("avx") && __builtin_cpu_supports("fma");
    const uint32_t saved = MkwGetHostFpControl();
    MkwApplyHostNiMode(0);
    bool ok = CheckHalfwayDoubleRounding(hardware);
    ok &= CheckSubnormalHalfwayDoubleRounding();
    if (!hardware)
        std::puts("no hardware fma, running fixed vectors only");
    for (unsigned fpscr = 0; fpscr < 8; ++fpscr) {
        MkwApplyHostNiMode(fpscr);
        char mode[32];
        std::snprintf(mode, sizeof(mode), "fpscr=%u", fpscr);
        ok &= CheckFmaVectors(fpscr);
        ok &= CheckInvalidExceptionParity(mode);
        ok &= CheckRuntimeFusedSubtract(mode);
        if (hardware) {
            ok &= CheckPairedFamily(1.000000119f, -123.25f, 33554431.0f, 0.0625f, -33554430.0f, 7.75f);
            ok &= CheckPairedSpecialCases();
            ok &= CheckEdgeValues(mode);
            ok &= CheckRandomized(mode);
        }
    }
    MkwRestoreHostMxcsr(saved);
    return ok;
}

MKW_PPC_NO_INLINE bool CheckNanOrder(double a, double c, double b, double first, double firstProduct)
{
    const PpcPairVec x = PpcPsToM128Inline(a);
    const PpcPairVec y = PpcPsToM128Inline(c);
    const PpcPairVec z = PpcPsToM128Inline(b);
    const auto check = [](const char* op, PpcPairVec result, double expected) {
        const double actual = PpcM128ToPsInline(result);
        if (SameBits(actual, expected))
            return true;
        std::fprintf(stderr, "%s produced %016llx, expected %016llx\n", op,
                     static_cast<unsigned long long>(PpcBitCastToU64Inline(actual)),
                     static_cast<unsigned long long>(PpcBitCastToU64Inline(expected)));
        return false;
    };
    bool ok = check("ps_add", PpcAddPairInline(x, y), firstProduct);
    ok &= check("ps_mul", PpcMulPairInline(x, y), firstProduct);
    ok &= check("ps_sub", PpcSubPairInline(x, y), firstProduct);
    ok &= check("ps_div", PpcDivPairInline(x, y), firstProduct);
    ok &= check("ps_madd", PpcFmaddPairInline(x, y, z), first);
    ok &= check("ps_msub", PpcFmsubPairInline(x, y, z), first);
    return ok;
}

bool CheckPairedNanOrder()
{
    const double inf = PpcPackPairedBitsInline(0x7F800000u, 0xFFC00000u);
    const double invalid = PpcPackPairedBitsInline(0x7FC00000u, 0xFFC00000u);
    if (!SameBits(PPC_PsAddInline(inf, PpcPackPairedBitsInline(0xFF800000u, 0)), invalid) ||
        !SameBits(PPC_PsSubInline(inf, inf), invalid) ||
        !SameBits(PPC_PsMulInline(inf, 0.0), invalid) ||
        !SameBits(PPC_PsDivInline(inf, inf), invalid) ||
        !SameBits(PPC_PsDivInline(0.0, 0.0), PpcPackPairedBitsInline(0x7FC00000u, 0x7FC00000u))) {
        std::fprintf(stderr, "paired invalid operation changed the default nan or an input nan\n");
        return false;
    }
    const double a = PpcPackPairedBitsInline(0x7FC00001u, 0x3F800000u);
    const double b = PpcPackPairedBitsInline(0xFFC00002u, 0xFF800003u);
    const double c = PpcPackPairedBitsInline(0x7F800004u, 0x7FC00005u);
    const double ab = PpcPackPairedBitsInline(0x7FC00001u, 0xFFC00003u);
    const double ac = PpcPackPairedBitsInline(0x7FC00001u, 0x7FC00005u);
    const double cc = PpcPackPairedBitsInline(0x7FC00004u, 0x7FC00005u);
    const double bb = PpcPackPairedBitsInline(0xFFC00002u, 0xFFC00003u);
    bool ok = CheckNanOrder(a, c, b, ab, ac);
    ok &= CheckNanOrder(a, b, c, ac, ab);
    ok &= CheckNanOrder(b, c, a, bb, bb);
    ok &= CheckNanOrder(c, b, a, cc, cc);
    for (double coeff : {a, b, c}) {
        ok &= CheckPairedFamily(PpcGetPs0Inline(a), PpcGetPs1Inline(a),
                                PpcGetPs0Inline(coeff), PpcGetPs1Inline(coeff),
                                PpcGetPs0Inline(b), PpcGetPs1Inline(b));
    }
    return ok;
}

// derived from dolphin hwtests f28077b1, cputest/nan.cpp (nanmul and nanmadd).
bool CheckHwtestsInvalidProducts()
{
    const double a = PpcPackPairedBitsInline(0x7F800000u, 0xFF800000u);
    const double b = PpcPackPairedBitsInline(0xFFC00010u, 0x3F800000u);
    const double c0 = PpcPackPairedBitsInline(0, 0x7F800009u);
    const double c1 = PpcPackPairedBitsInline(0x7F800008u, 0);
    const auto check = [](const char* op, double result, uint64_t expected) {
        const uint64_t bits = PpcBitCastToU64Inline(result);
        if (bits == expected)
            return true;
        std::fprintf(stderr, "%s invalid product produced %016llx, expected %016llx\n", op,
                     static_cast<unsigned long long>(bits), static_cast<unsigned long long>(expected));
        return false;
    };
    constexpr uint64_t invalid = 0x7FC000007FC00000ull;
    // the negative nan addend wins in ps0, even for the negated result.
    constexpr uint64_t withAddend = 0xFFC000107FC00000ull;
    bool ok = check("ps_muls0", PPC_PsMuls0Inline(a, c0), invalid);
    ok &= check("ps_muls1", PPC_PsMuls1Inline(a, c1), invalid);
    ok &= check("ps_madds0", PPC_PsMadds0Inline(a, c0, b), withAddend);
    ok &= check("ps_madds1", PPC_PsMadds1Inline(a, c1, b), withAddend);
    ok &= check("ps_madd", PPC_PsMaddInline(a, 0.0, b), withAddend);
    ok &= check("ps_nmadd", PPC_PsNmaddInline(a, 0.0, b), withAddend);
    return ok;
}

bool CheckPairedSums()
{
    constexpr uint32_t lanes[] = {
        0u, 0x80000000u, 1u, 0x80000001u, 0x007FFFFFu, 0x00800000u, 0x80800001u,
        0x33800000u, 0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0x7F800000u, 0xFF800000u,
        0x7F800001u, 0xFFC12345u,
    };
    const uint32_t saved = MkwGetHostFpControl();
    bool ok = true;
    for (uint32_t ni : {0u, 4u}) {
        MkwApplyHostNiMode(ni);
        for (uint32_t a : lanes) for (uint32_t b : lanes) for (uint32_t c : lanes) {
            const double x = PpcPackPairedBitsInline(a, 0x40000000u);
            const double y = PpcPackPairedBitsInline(0x41000000u, b);
            const double z = PpcPackPairedBitsInline(c, c ^ 0x80000000u);
            const float ref = PpcForceSingleValueInline(
                static_cast<double>(PpcGetPs0Inline(x)) + PpcGetPs1Inline(y));
            const double sum0 = PPC_PsSum0Inline(x, y, z);
            const double sum1 = PPC_PsSum1Inline(x, y, z);
            const auto matches = [&](float result) {
                const uint32_t expected = (a & 0x7FFFFFFFu) > 0x7F800000u ? a | 0x00400000u :
                                          (b & 0x7FFFFFFFu) > 0x7F800000u ? b | 0x00400000u :
                                          std::isnan(ref) ? 0x7FC00000u :
                                          PpcBitCastToU32Inline(ref);
                return PpcBitCastToU32Inline(result) == expected;
            };
            if (!matches(PpcGetPs0Inline(sum0)) || !matches(PpcGetPs1Inline(sum1)) ||
                PpcBitCastToU32Inline(PpcGetPs1Inline(sum0)) != (c ^ 0x80000000u) ||
                PpcBitCastToU32Inline(PpcGetPs0Inline(sum1)) != c) {
                std::fprintf(stderr, "ps_sum mismatch for %08x %08x %08x, ni=%u\n", a, b, c, ni);
                ok = false;
                break;
            }
        }
    }
    MkwRestoreHostMxcsr(saved);
    return ok;
}

MKW_PPC_NO_INLINE double NegateThenAccumulate(double a, double c, double b, double d)
{
    const auto product = PpcMulPairInline(PpcNegPairInline(PpcPsToM128Inline(a)), PpcPsToM128Inline(c));
    return PpcM128ToPsInline(PpcFmaddPairInline(PpcPsToM128Inline(b), PpcPsToM128Inline(d), product));
}

bool CheckNegatedProductRounding()
{
    const int saved = std::fegetround();
    bool ok = true;
    volatile uint32_t bits = 0x3F800001u;
    for (int rounding : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}) {
        std::fesetround(rounding);
        const double a = PpcPackPairedBitsInline(bits, 0x7FC04238u);
        const double c = PpcPackPairedBitsInline(bits, 0x3F800000u);
        const double one = PpcPackPairedInline(1.0f, 1.0f);
        const uint32_t expected = rounding == FE_DOWNWARD ? 0xBF800003u : 0xBF800002u;
        const double result = NegateThenAccumulate(a, c, 0.0, one);
        if (!SameBits(result, PpcPackPairedBitsInline(expected, 0xFFC04238u))) {
            std::fprintf(stderr, "ps_neg before multiply, mode %d: 0x%016llx\n", rounding,
                         static_cast<unsigned long long>(PpcBitCastToU64Inline(result)));
            ok = false;
        }
    }
    std::fesetround(saved);
    return ok;
}

bool CheckExtendedMoves()
{
    struct Move {
        uint64_t input, truncated, nearest, up, down;
    };
    constexpr Move cases[] = {
        {0x5000000010000000, 0x5000000000000000, 0x5000000000000000, 0x5000000020000000, 0x5000000000000000},
        {0xD000000030000000, 0xD000000020000000, 0xD000000040000000, 0xD000000020000000, 0xD000000040000000},
        {0x7FF400001FFFFFFF, 0x7FF4000000000000, 0x7FF4000000000000, 0x7FF4000000000000, 0x7FF4000000000000},
        // these cases match dolphin hwtests f28077b1, cputest/pairedmove.cpp (ps_merge and ps_mr).
        {0x3FFFFFFFFFFFFFFF, 0x3FFFFFFFE0000000, 0x4000000000000000, 0x4000000000000000, 0x3FFFFFFFE0000000},
        {0x000FFFFFFFFFFFFF, 0x000FFFFFE0000000, 0, 0, 0x000FFFFFE0000000},
        {0x0000000010000001, 0, 0x20000000, 0x20000000, 0},
        {0x8000000000000001, 0x8000000000000000, 0x8000000000000000, 0x8000000000000000, 0x8000000020000000},
        {0x7FEFFFFFFFFFFFFF, 0x7FEFFFFFE0000000, 0x7FF0000000000000, 0x7FF0000000000000, 0x7FEFFFFFE0000000},
        {0x7FF5555555555555, 0x7FF5555540000000, 0x7FF5555540000000, 0x7FF5555540000000, 0x7FF5555540000000},
    };
    const uint32_t saved = MkwGetHostFpControl();
    bool ok = true;
    for (uint32_t mode = 0; mode < 8; ++mode) {
        MkwApplyHostNiMode(mode);
        for (const auto& test : cases) {
            const uint64_t expected[] = {test.nearest, test.truncated, test.up, test.down};
            const double value = PpcBitCastToDoubleInline(test.input);
            if (PpcBitCastToU64Inline(PpcRoundPs0Inline(value)) != expected[mode & 3] ||
                PpcBitCastToU64Inline(PpcExtendedPs1{value}.Value()) != test.truncated) {
                std::fprintf(stderr, "paired move mismatch for %016llx, fpscr=%u\n",
                             static_cast<unsigned long long>(test.input), mode);
                ok = false;
            }
        }
    }
    MkwApplyHostNiMode(0);
    const auto nan = PpcBitCastToDoubleInline(0x7FF400001FFFFFFFull);
    ok &= PpcBitCastToU64Inline(PpcRoundPs0Inline<true>(nan)) == 0x7FF4000020000000ull;
    // minimum subnormal matches dolphin hwtests f28077b1, cputest/pairedmove.cpp (ps_res and ps_rsqrte).
    const PpcExtendedPs1 tiny{PpcBitCastToDoubleInline(1)};
    ok &= PpcBitCastToU64Inline(PpcApproximateReciprocalInline(tiny.ReciprocalInput())) == 0xC7EFFFFFE0000000ull;
    ok &= PpcBitCastToU64Inline(PpcApproximateReciprocalSquareRootInline(tiny.RsqrteInput())) == 0x7FF8000000000000ull;
    ok &= PpcBitCastToU64Inline(PpcExtendedPs1{-0.0}.ReciprocalInput()) == 0x8000000000000000ull;
    const PpcExtendedPs1 lowNan{PpcBitCastToDoubleInline(0x7FF0000000000001ull)};
    const double reciprocal = PpcApproximateReciprocalInline(lowNan.ReciprocalInput());
    ok &= PpcBitCastToU64Inline(PpcTruncatePsLaneInline(reciprocal)) == 0x7FF8000000000000ull;
    ok &= PpcBitCastToU64Inline(PpcApproximateReciprocalSquareRootInline(lowNan.RsqrteInput())) == 0;
    MkwRestoreHostMxcsr(saved);
    return ok;
}

// packed single inputs already have the required precision.
bool CheckPsMerges()
{
    constexpr uint32_t lanes[] = {
        0x7F800001u, 0xFFC00002u, 0x7FA00003u, 0xFF800004u, 0x00000005u, 0x80000006u,
        0x3F800000u, 0xC2280000u, 0x00000000u, 0x80000000u, 0x7F800000u, 0x007FFFFFu,
    };
    bool ok = true;
    const auto check = [&](double actual, uint32_t ps0, uint32_t ps1, const char* operation) {
        const double expected = PpcPackPairedBitsInline(ps0, ps1);
        if (!SameBits(actual, expected)) {
            std::fprintf(stderr, "%s produced 0x%016llx, expected 0x%016llx\n", operation,
                         static_cast<unsigned long long>(PpcBitCastToU64Inline(actual)),
                         static_cast<unsigned long long>(PpcBitCastToU64Inline(expected)));
            ok = false;
        }
    };
    for (const uint32_t a0 : lanes) for (const uint32_t a1 : lanes) for (const uint32_t b0 : lanes) {
        const uint32_t b1 = lanes[(a0 ^ a1 ^ b0) % std::size(lanes)];
        const double a = PpcPackPairedBitsInline(a0, a1);
        const double b = PpcPackPairedBitsInline(b0, b1);
        check(PPC_PsMerge00Inline(a, b), a0, b0, "ps_merge00");
        check(PPC_PsMerge01Inline(a, b), a0, b1, "ps_merge01");
        check(PPC_PsMerge10Inline(a, b), a1, b0, "ps_merge10");
        check(PPC_PsMerge11Inline(a, b), a1, b1, "ps_merge11");
        const auto x = PpcPsToM128Inline(a);
        const auto y = PpcPsToM128Inline(b);
        check(PpcM128ToPsInline(PpcMergePairInline<0, 0>(x, y)), a0, b0, "vector ps_merge00");
        check(PpcM128ToPsInline(PpcMergePairInline<0, 1>(x, y)), a0, b1, "vector ps_merge01");
        check(PpcM128ToPsInline(PpcMergePairInline<1, 0>(x, y)), a1, b0, "vector ps_merge10");
        check(PpcM128ToPsInline(PpcMergePairInline<1, 1>(x, y)), a1, b1, "vector ps_merge11");
        check(PpcM128ToPsInline(PpcNegPairInline(x)), a0 ^ 0x80000000u, a1 ^ 0x80000000u, "vector ps_neg");
        check(PpcM128ToPsInline(PpcAbsPairInline(x)), a0 & 0x7fffffffu, a1 & 0x7fffffffu, "vector ps_abs");
        if ((a0 & 0x7fffffffu) > 0x7f800000u && (a1 & 0x7fffffffu) > 0x7f800000u) {
            check(PpcM128ToPsInline(PpcFmaddPairInline(x, x, x)), a0 | 0x00400000u, a1 | 0x00400000u, "vector ps_madd NaNs");
            check(PpcM128ToPsInline(PpcFmsubPairInline(x, x, x)), a0 | 0x00400000u, a1 | 0x00400000u, "vector ps_msub NaNs");
        }
        // frA == frB.
        check(PPC_PsMerge00Inline(a, a), a0, a0, "ps_merge00 aliased");
        check(PPC_PsMerge01Inline(a, a), a0, a1, "ps_merge01 aliased");
        check(PPC_PsMerge10Inline(a, a), a1, a0, "ps_merge10 aliased");
        check(PPC_PsMerge11Inline(a, a), a1, a1, "ps_merge11 aliased");
    }
    return ok;
}

}  // namespace

int main()
{
    bool ok = CheckFusedSubtractFollowsNiMode();
    ok &= CheckPairArithmeticFollowsNiMode();
    ok &= CheckPairKeepsSubnormalOperandsUnderNi();
    ok &= CheckPairedNanOrder();
    ok &= CheckHwtestsInvalidProducts();
    ok &= CheckPairedSums();
    ok &= CheckPsMerges();
    ok &= CheckExtendedMoves();
    ok &= CheckNegatedProductRounding();
    ok &= CheckAgainstReference();
    return ok ? 0 : 1;
}
