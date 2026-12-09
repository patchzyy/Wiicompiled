// Differential checks for the known-single fadds/fsubs/fmuls/fdivs helpers, the single-multiplier
// fmuls and the known-single stfs narrowing: each must agree bit for bit with the generic form the
// translator otherwise emits, in both FPSCR[NI] modes, for exactly the operands the translator
// selects it for (see CxxLinearCodeGenerator.KnownSingleFpr.cs).
#include "guest_abi/memory_access.h"
#include "isa/ppc_isa_float.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

#if defined(__GNUC__)
#define MKW_TEST_NOINLINE __attribute__((noinline))
#else
#define MKW_TEST_NOINLINE
#endif

// The generic forms, spelled exactly as CxxLinearCodeGenerator emits them.
MKW_TEST_NOINLINE double GenericFadds(double a, double b) { return static_cast<double>(PpcForceSingleValueInline(a + b)); }
MKW_TEST_NOINLINE double GenericFsubs(double a, double b) { return static_cast<double>(PpcForceSingleValueInline(a - b)); }
MKW_TEST_NOINLINE double GenericFmuls(double a, double c) { return PpcFmulsInline(a, c); }
MKW_TEST_NOINLINE double GenericFdivs(double a, double b) { return static_cast<double>(PpcForceSingleValueInline(a / b)); }
MKW_TEST_NOINLINE double GenericFrsp(double value) { return static_cast<double>(PpcForceSingleValueInline(value)); }

MKW_TEST_NOINLINE double KnownFadds(double a, double b) { return PpcFaddsKnownSingleInline(a, b); }
MKW_TEST_NOINLINE double KnownFsubs(double a, double b) { return PpcFsubsKnownSingleInline(a, b); }
MKW_TEST_NOINLINE double KnownFmuls(double a, double c) { return PpcFmulsKnownSingleInline(a, c); }
MKW_TEST_NOINLINE double KnownFdivs(double a, double b) { return PpcFdivsKnownSingleInline(a, b); }
MKW_TEST_NOINLINE double MultiplierFmuls(double a, double c) { return PpcFmulsSingleMultiplierInline(a, c); }

MKW_TEST_NOINLINE uint32_t GenericSingleBits(double v) { return MemoryInline::ConvertPpcDoubleToSingleBits(v); }
MKW_TEST_NOINLINE uint32_t KnownSingleBits(double v) { return MemoryInline::ConvertPpcKnownSingleToSingleBits(v); }

using Binary = double (*)(double, double);

struct Case {
    const char* name;
    Binary generic;
    Binary known;
};

// An FPR holding an lfs result, widened exactly as generated code does (no host flush applies).
MKW_TEST_NOINLINE double LfsOperand(uint32_t bits)
{
    return PpcBitCastToDoubleInline(PpcConvertToDoubleBitsInline(bits));
}

// An FPR holding a single-precision result rounded in the current mode, which is what the
// translator requires of both operands of a known-single op: frsp of an lfs value. Under NI it
// flushes single subnormals, as every rounding single op does.
double RoundedOperand(uint32_t bits)
{
    return GenericFrsp(LfsOperand(bits));
}

bool IsNan(double value) { return value != value; }

uint64_t g_state = 0x9E3779B97F4A7C15ull;
uint32_t NextRandom()
{
    g_state ^= g_state << 13;
    g_state ^= g_state >> 7;
    g_state ^= g_state << 17;
    return static_cast<uint32_t>(g_state >> 16);
}

std::vector<uint32_t> OperandBits()
{
    std::vector<uint32_t> bits = {
        0x00000000u, 0x00000001u, 0x00000002u, 0x00400000u, 0x007FFFFFu, // zero and subnormals
        0x00800000u, 0x00800001u, 0x00FFFFFFu, 0x01000000u,             // around FLT_MIN
        0x1F800000u, 0x1F800001u, 0x1FFFFFFFu, 0x20000000u,             // sqrt(FLT_MIN) neighbourhood
        // Products just below FLT_MIN that round up to FLT_MIN, which NI's pre-round flush makes
        // zero: 0x3F7FFFFE * 0x00800001 and 0x1FFFFFFE * 0x20000001.
        0x1FFFFFFEu, 0x20000001u, 0x3F7FFFFEu,
        0x33800000u, 0x34000000u, 0x3F7FFFFFu, 0x3F800000u, 0x3F800001u,
        0x3FC00000u, 0x40400000u, 0x4B7FFFFFu, 0x5F7FFFFFu, 0x5F800000u,
        0x7F000000u, 0x7F7FFFFEu, 0x7F7FFFFFu,                           // near FLT_MAX
        0x7F800000u,                                                     // infinity
        0x7FC00000u, 0x7FD23456u, 0x7F812345u, 0x7FFFFFFFu, 0x7F800001u  // QNaNs and SNaNs
    };
    const size_t fixed = bits.size();
    for (size_t i = 0; i < fixed; ++i)
        bits.push_back(bits[i] | 0x80000000u);
    for (int i = 0; i < 160; ++i) {
        const uint32_t r = NextRandom();
        bits.push_back(r);                                                        // any class
        bits.push_back((r & 0x807FFFFFu) | (((r >> 23) % 40u) << 23));           // tiny or subnormal
        bits.push_back((r & 0x807FFFFFu) | ((50u + (r >> 23) % 40u) << 23));     // products near FLT_MIN
        bits.push_back((r & 0x807FFFFFu) | ((100u + (r >> 23) % 56u) << 23));    // ordinary magnitudes
    }
    return bits;
}

// Bit-exact except where both operands are NaN: which NaN propagates is then up to the host
// compiler's operand order for either form, so only NaN-ness is required.
bool SameResult(double expected, double actual, double a, double b)
{
    if (PpcBitCastToU64Inline(expected) == PpcBitCastToU64Inline(actual))
        return true;
    return IsNan(a) && IsNan(b) && IsNan(expected) && IsNan(actual);
}

int Report(int& failures, const char* name, bool niActive, double a, double b, double expected, double actual)
{
    if (failures++ < 8)
        std::fprintf(stderr, "%s NI=%d a=%016llx b=%016llx expected=%016llx actual=%016llx\n",
                     name, niActive ? 1 : 0,
                     static_cast<unsigned long long>(PpcBitCastToU64Inline(a)),
                     static_cast<unsigned long long>(PpcBitCastToU64Inline(b)),
                     static_cast<unsigned long long>(PpcBitCastToU64Inline(expected)),
                     static_cast<unsigned long long>(PpcBitCastToU64Inline(actual)));
    return failures;
}

int CheckArithmetic(const Case& c, const std::vector<double>& rounded, bool niActive)
{
    int failures = 0;
    for (double a : rounded) {
        for (double b : rounded) {
            const double expected = c.generic(a, b);
            const double actual = c.known(a, b);
            if (!SameResult(expected, actual, a, b))
                Report(failures, c.name, niActive, a, b, expected, actual);
        }
    }
    return failures;
}

// fmuls with only the multiplier known single (an lfs result, subnormals and SNaNs included);
// the multiplicand is an arbitrary double.
int CheckSingleMultiplier(const std::vector<double>& loaded, bool niActive)
{
    std::vector<double> multiplicands;
    for (int i = 0; i < 400; ++i) {
        const uint64_t raw = (static_cast<uint64_t>(NextRandom()) << 32) | NextRandom();
        multiplicands.push_back(PpcBitCastToDoubleInline(raw));
        // Keep a share of the multiplicands in a range whose products reach float range.
        const uint64_t exponent = 1023u - 160u + (NextRandom() % 320u);
        multiplicands.push_back(PpcBitCastToDoubleInline((raw & 0x800FFFFFFFFFFFFFull) | (exponent << 52)));
    }
    for (double s : loaded)
        multiplicands.push_back(s);

    int failures = 0;
    for (double a : multiplicands) {
        for (double c : loaded) {
            const double expected = GenericFmuls(a, c);
            const double actual = MultiplierFmuls(a, c);
            if (!SameResult(expected, actual, a, c))
                Report(failures, "fmuls single multiplier", niActive, a, c, expected, actual);
        }
    }
    return failures;
}

// Why lfs results stay on the generic forms. With FPSCR[NI] clear the known-single forms are exact
// for lfs operands too (single subnormals, -0.0, quiet and signaling NaNs with payloads included),
// so a proof that NI is clear would let lfs-fed chains use them. MKW sets NI at boot (OS::Init calls
// PPCSetFpNonIEEEMode), and with NI set the host DAZ reads a single subnormal operand as zero:
// 0x00400000 + 0x00C00000 is 2^-127 + 1.5 * 2^-126 = 2^-125, so the generic form gives 0x01000000
// while the known-single form gives 0x00C00000 (above FLT_MIN, so its result check misses it).
int CheckLoadedOperandsAgainstNiMode(const Case& c, const std::vector<double>& loaded, bool niActive)
{
    int failures = 0;
    if (!niActive) {
        for (double a : loaded) {
            for (double b : loaded) {
                const double expected = c.generic(a, b);
                const double actual = c.known(a, b);
                if (!SameResult(expected, actual, a, b))
                    Report(failures, c.name, niActive, a, b, expected, actual);
            }
        }
        return failures;
    }
    if (c.generic != GenericFadds)
        return failures;
    const double tiny = LfsOperand(0x00400000u);
    const double normal = LfsOperand(0x00C00000u);
    const double generic = GenericFadds(tiny, normal);
    if (PpcBitCastToU64Inline(generic) != PpcBitCastToU64Inline(LfsOperand(0x01000000u))) {
        std::fprintf(stderr, "NI generic fadds lost a single subnormal operand\n");
        ++failures;
    }
    if (PpcBitCastToU64Inline(KnownFadds(tiny, normal)) == PpcBitCastToU64Inline(generic)) {
        std::fprintf(stderr, "NI known-single fadds kept a single subnormal operand; revisit the lfs rule\n");
        ++failures;
    }
    return failures;
}

// The known-single narrowing must match stfs's general conversion for every value, not only the
// rounded singles it is selected for: widened float patterns of every exponent (subnormals, NaNs,
// SNaNs and infinities included), rounded singles, and arbitrary doubles for the round-trip guard.
int CheckStoreBits(bool niActive)
{
    int failures = 0;
    auto check = [&](double v) {
        const uint32_t expected = GenericSingleBits(v);
        const uint32_t actual = KnownSingleBits(v);
        if (expected != actual && failures++ < 8)
            std::fprintf(stderr, "stfs NI=%d value=%016llx expected=%08x actual=%08x\n",
                         niActive ? 1 : 0, static_cast<unsigned long long>(PpcBitCastToU64Inline(v)),
                         expected, actual);
    };
    for (uint32_t sign = 0; sign < 2; ++sign) {
        for (uint32_t exponent = 0; exponent < 256; ++exponent) {
            for (uint32_t i = 0; i < 4096; ++i) {
                const uint32_t fraction = i < 4 ? (i == 3 ? 0x7FFFFFu : i) : (NextRandom() & 0x7FFFFFu);
                const uint32_t bits = (sign << 31) | (exponent << 23) | fraction;
                check(LfsOperand(bits));
                check(RoundedOperand(bits));
            }
        }
    }
    for (int i = 0; i < 1000000; ++i)
        check(PpcBitCastToDoubleInline((static_cast<uint64_t>(NextRandom()) << 32) | NextRandom()));
    return failures;
}

MKW_TEST_NOINLINE double WidenSingle(uint32_t bits) { return PpcWidenSingleBitsInline(bits); }
MKW_TEST_NOINLINE double WidenSingleShadow(uint32_t bits, float& shadow) { return PpcWidenSingleBitsInline(bits, shadow); }

// The float-evaluated forms, given each operand's float: an lfs value's shadow or a rounded value's
// static_cast<float>, exactly as the translator passes them.
MKW_TEST_NOINLINE double SingleFadds(double a, double b, float as, float bs) { return PpcFaddsSingleInline(a, b, as, bs); }
MKW_TEST_NOINLINE double SingleFsubs(double a, double b, float as, float bs) { return PpcFsubsSingleInline(a, b, as, bs); }
MKW_TEST_NOINLINE double SingleFmuls(double a, double c, float as, float cs) { return PpcFmulsSingleInline(a, c, as, cs); }
MKW_TEST_NOINLINE double SingleFdivs(double a, double b, float as, float bs) { return PpcFdivsSingleInline(a, b, as, bs); }
MKW_TEST_NOINLINE uint32_t ShadowSingleBits(double v, float s) { return MemoryInline::ConvertPpcShadowedSingleToSingleBits(v, s); }

using SingleBinary = double (*)(double, double, float, float);

// An FPR value as the translator sees it: the double and the float operand it passes for it.
struct SingleOperand {
    double value;
    float single;
};

// An lfs result and its shadow, produced by the real load-side widening.
SingleOperand LfsSingleOperand(uint32_t bits)
{
    SingleOperand operand{};
    operand.value = WidenSingleShadow(bits, operand.single);
    return operand;
}

// lfs widening: the host-conversion fast path with its cold exact path must give the all-integer
// reference PpcConvertToDoubleBitsInline bit for bit, in the FP mode it runs under. Every fraction
// of both signs is checked for the exponents on either side of the classify boundaries (subnormals
// and zeros, the smallest normals, 1.0, the largest normals, Inf/NaN with every payload), and every
// other exponent with sampled fractions.
int CheckWidening(bool niActive)
{
    int failures = 0;
    uint64_t specials = 0;
    const auto check = [&](uint32_t bits) {
        const uint64_t expected = PpcConvertToDoubleBitsInline(bits);
        const uint64_t actual = PpcBitCastToU64Inline(WidenSingle(bits));
        if (expected != actual && failures++ < 8)
            std::fprintf(stderr, "widen NI=%d bits=%08x expected=%016llx actual=%016llx\n",
                         niActive ? 1 : 0, bits, static_cast<unsigned long long>(expected),
                         static_cast<unsigned long long>(actual));
        if (!PpcSingleBitsWidenOnHostInline(bits))
            ++specials;
    };
    for (uint32_t exponent : {0u, 1u, 2u, 127u, 253u, 254u, 255u})
        for (uint32_t low = 0; low < (1u << 24); ++low)
            check(((low >> 23) << 31) | (exponent << 23) | (low & 0x7FFFFFu));
    // Exactly the subnormals (2 * (2^23 - 1)) and the Inf/NaN patterns (2 * 2^23) took the cold path.
    if (specials != 2ull * ((1ull << 23) - 1) + 2ull * (1ull << 23)) {
        std::fprintf(stderr, "widen NI=%d: %llu patterns took the exact path\n", niActive ? 1 : 0,
                     static_cast<unsigned long long>(specials));
        ++failures;
    }
    for (uint32_t exponent = 3; exponent < 253; ++exponent)
        for (int i = 0; i < 65536; ++i)
            check((NextRandom() & 0x807FFFFFu) | (exponent << 23));
    return failures;
}

// The float-evaluated single ops against the generic forms for every operand kind the translator
// passes them: lfs values with their shadows (subnormals, infinities and NaNs carry an unknown
// shadow) and values rounded in the current mode with static_cast<float>, in every combination.
// Fixed edge operands in all pairs, then random operands steered to tiny, subnormal and FLT_MIN
// results, where FPSCR[NI]'s flush and the host FTZ could disagree.
int CheckSingleArithmetic(bool niActive)
{
    struct SingleCase {
        const char* name;
        Binary generic;
        SingleBinary single;
    };
    const SingleCase cases[] = {
        {"fadds single", GenericFadds, SingleFadds},
        {"fsubs single", GenericFsubs, SingleFsubs},
        {"fmuls single", GenericFmuls, SingleFmuls},
        {"fdivs single", GenericFdivs, SingleFdivs},
    };
    const auto rounded = [](uint32_t bits) {
        const double value = RoundedOperand(bits);
        return SingleOperand{value, static_cast<float>(value)};
    };
    std::vector<SingleOperand> operands;
    for (uint32_t bits : OperandBits()) {
        operands.push_back(LfsSingleOperand(bits));
        operands.push_back(rounded(bits));
    }
    int failures = 0;
    const auto check = [&](const SingleCase& c, const SingleOperand& a, const SingleOperand& b) {
        const double expected = c.generic(a.value, b.value);
        const double actual = c.single(a.value, b.value, a.single, b.single);
        if (!SameResult(expected, actual, a.value, b.value))
            Report(failures, c.name, niActive, a.value, b.value, expected, actual);
    };
    for (const SingleCase& c : cases)
        for (const SingleOperand& a : operands)
            for (const SingleOperand& b : operands)
                check(c, a, b);
    for (int i = 0; i < 2000000; ++i) {
        const uint32_t r = NextRandom();
        const uint32_t sign = r & 0x80000000u;
        // Exponent pairs whose sums, differences, products and quotients land around 2^-126.
        const uint32_t ea = 1u + NextRandom() % 254u;
        uint32_t eb = 0;
        switch (i & 3) {
        case 0: eb = ea; break;                                                   // +/- cancellation
        case 1: eb = (127u + 127u - 126u + 4u - (NextRandom() % 9u)) - ea; break; // product ~2^-126
        case 2: eb = ea + 126u - 4u + (NextRandom() % 9u); break;                 // quotient ~2^-126
        default: eb = 1u + NextRandom() % 254u; break;
        }
        if (eb < 1u || eb > 254u)
            eb = 1u + eb % 254u;
        const uint32_t fa = NextRandom() & 0x7FFFFFu;
        const uint32_t fb = (i & 4) ? (fa ^ (NextRandom() & 0xFFu)) : (NextRandom() & 0x7FFFFFu);
        const uint32_t abits = sign | (ea << 23) | fa;
        const uint32_t bbits = (NextRandom() & 0x80000000u) | (eb << 23) | fb;
        const SingleOperand a = (i & 8) ? rounded(abits) : LfsSingleOperand(abits);
        const SingleOperand b = (i & 16) ? rounded(bbits) : LfsSingleOperand(bbits);
        check(cases[(i >> 5) & 3], a, b);
    }
    // NI reads a single subnormal operand as zero in float arithmetic, so an lfs subnormal must
    // reach the generic form through its unknown shadow (see CheckLoadedOperandsAgainstNiMode).
    const SingleOperand tiny = LfsSingleOperand(0x00400000u);
    if (tiny.single == tiny.single) {
        std::fprintf(stderr, "an lfs subnormal got a known shadow\n");
        ++failures;
    }
    return failures;
}

// stfs through an lfs shadow (and its fneg/fabs copies) must store what the general conversion of
// the double stores, for every single pattern class.
int CheckShadowStoreBits(bool niActive)
{
    int failures = 0;
    const auto check = [&](double value, float shadow) {
        const uint32_t expected = GenericSingleBits(value);
        const uint32_t actual = ShadowSingleBits(value, shadow);
        if (expected != actual && failures++ < 8)
            std::fprintf(stderr, "stfs shadow NI=%d value=%016llx expected=%08x actual=%08x\n",
                         niActive ? 1 : 0, static_cast<unsigned long long>(PpcBitCastToU64Inline(value)),
                         expected, actual);
    };
    const auto checkBits = [&](uint32_t bits) {
        const SingleOperand loaded = LfsSingleOperand(bits);
        check(loaded.value, loaded.single);
        check(-loaded.value, -loaded.single);
        check(std::fabs(loaded.value), std::fabs(loaded.single));
    };
    for (uint32_t exponent : {0u, 1u, 2u, 127u, 253u, 254u, 255u})
        for (uint32_t low = 0; low < (1u << 24); low += 3)
            checkBits(((low >> 23) << 31) | (exponent << 23) | (low & 0x7FFFFFu));
    for (uint32_t exponent = 3; exponent < 253; ++exponent)
        for (int i = 0; i < 16384; ++i)
            checkBits((NextRandom() & 0x807FFFFFu) | (exponent << 23));
    return failures;
}

// frsqrte before its positive-normal fast path, kept as the reference the fast path must match.
uint64_t ReferenceFrsqrteBits(uint64_t input)
{
    constexpr uint64_t kSign = 0x8000000000000000ULL, kExponent = 0x7FF0000000000000ULL;
    constexpr uint64_t kFraction = 0x000FFFFFFFFFFFFFULL, kQuietBit = 0x0008000000000000ULL;
    uint64_t mantissa = input & kFraction;
    const uint64_t sign = input & kSign;
    int64_t exponent = static_cast<int64_t>(input & kExponent);
    if (mantissa == 0 && exponent == 0) return sign | kExponent;
    if (static_cast<uint64_t>(exponent) == kExponent)
        return mantissa == 0 ? (sign ? kExponent | kQuietBit : 0u) : input | kQuietBit;
    if (sign != 0) return kExponent | kQuietBit;
    if (exponent == 0) {
        do { exponent -= int64_t{1} << 52; mantissa <<= 1; } while ((mantissa & (uint64_t{1} << 52)) == 0);
        mantissa &= kFraction;
        exponent += int64_t{1} << 52;
    }
    const int64_t exponentLsb = exponent & (int64_t{1} << 52);
    exponent = ((int64_t{0x3FF} << 52) - ((exponent - (int64_t{0x3FE} << 52)) / 2)) & static_cast<int64_t>(kExponent);
    const int index = static_cast<int>((static_cast<uint64_t>(exponentLsb) | mantissa) >> 37);
    const auto& entry = kPpcFrsqrteEstimateInline[static_cast<size_t>(index / 2048)];
    const int64_t estimate = static_cast<int64_t>(entry.base) + static_cast<int64_t>(entry.decrement) * (index % 2048);
    return sign | static_cast<uint64_t>(exponent) | (static_cast<uint64_t>(estimate) << 26);
}

MKW_TEST_NOINLINE uint64_t FrsqrteBits(uint64_t input)
{
    return PpcBitCastToU64Inline(PPC_Frsqrte(PpcBitCastToDoubleInline(input)));
}

int CheckFrsqrte()
{
    int failures = 0;
    const auto check = [&](uint64_t input) {
        if (FrsqrteBits(input) != ReferenceFrsqrteBits(input) && failures++ < 8)
            std::fprintf(stderr, "frsqrte %016llx\n", static_cast<unsigned long long>(input));
    };
    // Every exponent and sign with edge and table-boundary mantissas, then random patterns.
    for (uint64_t top = 0; top < 0x1000; ++top)
        for (uint64_t mantissa : {0ull, 1ull, 0x000FFFFFFFFFFFFFull, 0x0008000000000000ull,
                                  0x0000002000000000ull, 0x0000001FFFFFFFFFull, 0x0007FFE000000000ull})
            check((top << 52) | mantissa);
    uint64_t state = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 4000000; ++i) {
        state ^= state << 13; state ^= state >> 7; state ^= state << 17;
        check(state);
    }
    return failures;
}

}  // namespace

int main()
{
    const Case cases[] = {
        {"fadds", GenericFadds, KnownFadds},
        {"fsubs", GenericFsubs, KnownFsubs},
        {"fmuls", GenericFmuls, KnownFmuls},
        {"fdivs", GenericFdivs, KnownFdivs},
    };

    const uint32_t savedControl = MkwGetHostFpControl();
    int failures = 0;
    for (bool niActive : {false, true}) {
        MkwApplyHostNiMode(niActive ? 0x4u : 0u);
        // The translator drops every known-single fact at an FPSCR write, so operands are
        // produced in the mode they are consumed in.
        std::vector<double> loaded;
        std::vector<double> rounded;
        for (uint32_t bits : OperandBits()) {
            loaded.push_back(LfsOperand(bits));
            rounded.push_back(RoundedOperand(bits));
        }
        for (const Case& c : cases) {
            failures += CheckArithmetic(c, rounded, niActive);
            failures += CheckLoadedOperandsAgainstNiMode(c, loaded, niActive);
        }
        failures += CheckSingleMultiplier(loaded, niActive);
        failures += CheckStoreBits(niActive);
        failures += CheckWidening(niActive);
        failures += CheckSingleArithmetic(niActive);
        failures += CheckShadowStoreBits(niActive);
    }
    MkwRestoreHostMxcsr(savedControl);
    failures += CheckFrsqrte();

    if (failures != 0)
        std::fprintf(stderr, "%d known-single mismatches\n", failures);
    return failures == 0 ? 0 : 1;
}
