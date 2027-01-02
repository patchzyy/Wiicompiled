// Differential checks for the known-single fadds/fsubs/fmuls/fdivs helpers, the single-multiplier
// fmuls and the known-single stfs narrowing: each must agree bit for bit with the generic form the
// translator otherwise emits, in both FPSCR[NI] modes, for exactly the operands the translator
// selects it for (see CxxLinearCodeGenerator.KnownSingleFpr.cs).
#include "guest_abi/memory_access.h"
#include "isa/ppc_isa_float.h"
#include "isa/ppc_isa_fpscr.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

namespace {

// AArch64 FZ reads subnormal operands as zero. x86 only flushes results.
#if defined(__aarch64__)
constexpr bool kHostFlushesInputs = true;
#else
constexpr bool kHostFlushesInputs = false;
#endif

// field writes restore fx as supplied, but vx and fex always follow their causes.
static_assert(PpcFpscr::WriteField(0, 0, 6) == 0);
static_assert(PpcFpscr::WriteFields(0, 0xFF, 0x01000087) == 0x61000087);
static_assert(PpcFpscr::WriteFields(0x61000087, 0x40, 0) == 0x87);
static_assert(PpcFpscr::WriteFields(0x61000087, 0xFF, 0x60000000) == 0);
static_assert(PpcFpscr::WriteField(0x20000104, 6, 8) == 0x60000184);
static_assert(PpcFpscr::WriteField(0x60000184, 5, 0) == 0x84);
static_assert(PpcFpscr::WriteBit(0x60000184, 1, false) == 0x60000184);
static_assert(PpcFpscr::WriteBit(0x60000184, 2, false) == 0x60000184);
static_assert(PpcFpscr::WriteBit(0, 2, true) == 0);
static_assert(PpcFpscr::WriteBit(0, 20, true) == 0);
static_assert(PpcFpscr::WriteField(0, 5, 8) == 0);
static_assert(PpcFpscr::WriteFields(0, 0xFF, 0x800) == 0);
static_assert(PpcFpscr::WriteFields(0x80, 0x04, 0xF00) == 0x60000780);

// setting an already sticky exception after clearing fx leaves fx clear.
static_assert(PpcFpscr::WriteBit(0x10, 5, true) == 0xC4000010);
static_assert(PpcFpscr::WriteBit(0xC4000010, 0, false) == 0x44000010);
static_assert(PpcFpscr::WriteBit(0x44000010, 5, true) == 0x44000010);
static_assert(PpcFpscr::WriteBit(0x44000010, 5, false) == 0x10);
static_assert(PpcFpscr::WriteBit(0x08, 5, true) == 0x84000008);

#if defined(__GNUC__)
#define MKW_TEST_NOINLINE __attribute__((noinline))
#else
#define MKW_TEST_NOINLINE
#endif

// The reference forms check the double result and its rounding one after the other.
MKW_TEST_NOINLINE double GenericFadds(double a, double b) { return PpcForceSingleValueInline(PpcFaddInline(a, b)); }
MKW_TEST_NOINLINE double GenericFsubs(double a, double b) { return PpcForceSingleValueInline(PpcFsubInline(a, b)); }
MKW_TEST_NOINLINE double GenericFmuls(double a, double c) { return PpcForceSingleValueInline(PpcFmulInline(a, PpcForce25BitInline(c))); }
MKW_TEST_NOINLINE double GenericFdivs(double a, double b) { return PpcForceSingleValueInline(PpcFdivInline(a, b)); }
MKW_TEST_NOINLINE double GenericFrsp(double value) { return static_cast<double>(PpcForceSingleValueInline(value)); }

// The forms CxxLinearCodeGenerator emits for operands not known to be single.
MKW_TEST_NOINLINE double RoundedFadds(double a, double b) { return PpcRoundedFaddInline(a, b); }
MKW_TEST_NOINLINE double RoundedFsubs(double a, double b) { return PpcRoundedFsubInline(a, b); }
MKW_TEST_NOINLINE double RoundedFmuls(double a, double c) { return PpcFmulsInline(a, c); }
MKW_TEST_NOINLINE double RoundedFdivs(double a, double b) { return PpcRoundedFdivInline(a, b); }
MKW_TEST_NOINLINE double MultiplierFmuls(double a, double c) { return PpcFmulsSingleMultiplierInline(a, c); }

MKW_TEST_NOINLINE uint32_t GenericSingleBits(double v) { return MemoryInline::ConvertPpcDoubleToSingleBits(v); }
MKW_TEST_NOINLINE uint32_t KnownSingleBits(double v) { return MemoryInline::ConvertPpcKnownSingleToSingleBits(v); }

using Binary = double (*)(double, double);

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
            if (PpcBitCastToU64Inline(expected) != PpcBitCastToU64Inline(actual))
                Report(failures, "fmuls single multiplier", niActive, a, c, expected, actual);
        }
    }
    return failures;
}

// One check of the single result must find everything the two checks of the reference forms find:
// NaNs, results the host rounds up to FLT_MIN, and nothing else, in every rounding mode.
int CheckRoundedArithmetic(bool niActive)
{
    struct RoundedCase {
        const char* name;
        Binary generic;
        Binary rounded;
    };
    const RoundedCase cases[] = {
        {"fadds rounded", GenericFadds, RoundedFadds},
        {"fsubs rounded", GenericFsubs, RoundedFsubs},
        {"fmuls rounded", GenericFmuls, RoundedFmuls},
        {"fdivs rounded", GenericFdivs, RoundedFdivs},
    };
    std::vector<double> operands;
    for (uint64_t bits : {0x0000000000000000ull, 0x0000000000000001ull, 0x000FFFFFFFFFFFFFull, 0x0010000000000000ull,
                          0x3690000000000000ull, 0x36A0000000000000ull, 0x37FFFFFFFFFFFFFFull,             // 2^-150, 2^-149
                          0x380FFFFFDFFFFFFFull, 0x380FFFFFE0000000ull, 0x380FFFFFF0000000ull,             // below 2^-126
                          0x380FFFFFFFFFFFFFull, 0x3810000000000000ull, 0x3810000000000001ull, 0x3810000010000000ull,
                          0x3CA0000000000000ull, 0x3FEFFFFFFFFFFFFFull, 0x3FF0000000000000ull, 0x3FF0000010000000ull,
                          0x47EFFFFFE0000000ull, 0x47EFFFFFEFFFFFFFull, 0x47EFFFFFF0000000ull,             // around FLT_MAX
                          0x7FEFFFFFFFFFFFFFull, 0x7FF0000000000000ull,
                          0x7FF0000000000001ull, 0x7FF4000000000000ull, 0x7FF8000100000000ull, 0x7FFFFFFFFFFFFFFFull}) {
        operands.push_back(PpcBitCastToDoubleInline(bits));
        operands.push_back(PpcBitCastToDoubleInline(bits | (1ull << 63)));
    }
    int failures = 0;
    const auto check = [&](const RoundedCase& c, double a, double b) {
        const double expected = c.generic(a, b);
        const double actual = c.rounded(a, b);
        if (PpcBitCastToU64Inline(expected) != PpcBitCastToU64Inline(actual))
            Report(failures, c.name, niActive, a, b, expected, actual);
    };
    const auto nearMinimum = [](uint64_t exponent) {
        const uint64_t raw = (static_cast<uint64_t>(NextRandom()) << 32) | NextRandom();
        uint64_t fraction = raw & 0x000FFFFFFFFFFFFFull;
        if (raw & (1ull << 62))
            fraction = (raw & (1ull << 61)) ? 0x000FFFFFFFFFFFFFull - (fraction & 0x3FFFFFFFull) : fraction & 0x3FFFFFFFull;
        return PpcBitCastToDoubleInline((raw & (1ull << 63)) | (exponent << 52) | fraction);
    };
    for (uint32_t rn = 0; rn < 4; ++rn) {
        MkwApplyHostNiMode((niActive ? 4u : 0u) | rn);
        for (const RoundedCase& c : cases)
            for (double a : operands)
                for (double b : operands)
                    check(c, a, b);
        for (int i = 0; i < 1000000; ++i) {
            // Results around 2^-126, from sums, differences, products and quotients.
            const uint64_t target = 1023u - 129u + NextRandom() % 6u;
            const uint64_t ea = 1023u - 100u + NextRandom() % 200u;
            switch (i & 3) {
            case 0:
            case 1: check(cases[i & 3], nearMinimum(target), nearMinimum(target - NextRandom() % 40u)); break;
            case 2: check(cases[2], nearMinimum(ea), nearMinimum(target + 1023u - ea)); break;
            default: check(cases[3], nearMinimum(ea), nearMinimum(ea + 1023u - target)); break;
            }
        }
    }
    MkwApplyHostNiMode(niActive ? 4u : 0u);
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
MKW_TEST_NOINLINE double WidenLoadedSingle(float value) { return PpcWidenSingleInline(PpcLoadedSingle{value}); }
MKW_TEST_NOINLINE bool CanWidenLoadedSingle(float value) { return PpcSingleBitsWidenOnHostInline(PpcBitCastToU32Inline(value)); }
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
    for (uint32_t exponent = 0; exponent < 256; ++exponent) {
        for (uint32_t sign : {0u, 0x80000000u}) {
            for (uint32_t fraction : {0u, 1u, 0x003FFFFFu, 0x00400000u, 0x007FFFFFu}) {
                const uint32_t bits = sign | (exponent << 23) | fraction;
                const bool expected = kHostFlushesInputs
                    ? exponent != 255 && (exponent != 0 || fraction == 0)
                    : exponent != 255 || fraction == 0;
                const double pair = PpcPackPairedBitsInline(bits, 0x3F800000u);
                if (PpcBitCastToU64Inline(PPC_PsToScalarInline(pair)) != PpcConvertToDoubleBitsInline(bits) &&
                    failures++ < 8)
                    std::fprintf(stderr, "paired widen NI=%d bits=%08x\n", niActive, bits);
                const double scalar = PpcWidenSingleBitsInline(bits);
                const uint64_t replicated = (uint64_t{bits} << 32) | bits;
                if ((PpcBitCastToU64Inline(PPC_PsFromScalarInline(scalar)) != replicated ||
                     PpcBitCastToU64Inline(PPC_PsFromScalarNoNiInline(scalar)) != replicated) && failures++ < 8)
                    std::fprintf(stderr, "paired narrow NI=%d bits=%08x\n", niActive, bits);
                if (CanWidenLoadedSingle(PpcBitCastToFloatInline(bits)) != expected && failures++ < 8)
                    std::fprintf(stderr, "widen classification NI=%d bits=%08x expected=%d\n",
                                 niActive, bits, expected);
            }
        }
    }
    uint64_t specials = 0;
    const auto check = [&](uint32_t bits) {
        const uint64_t expected = PpcConvertToDoubleBitsInline(bits);
        const uint64_t actual = PpcBitCastToU64Inline(WidenSingle(bits));
        const uint64_t loaded = PpcBitCastToU64Inline(WidenLoadedSingle(PpcBitCastToFloatInline(bits)));
        if (expected != loaded && failures++ < 8)
            std::fprintf(stderr, "loaded widen NI=%d bits=%08x expected=%016llx actual=%016llx\n",
                         niActive ? 1 : 0, bits, static_cast<unsigned long long>(expected),
                         static_cast<unsigned long long>(loaded));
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
    // Exactly the NaNs (2 * (2^23 - 1)) took the cold path, and with FZ also the subnormals (as
    // many again) and the two infinities.
    constexpr uint64_t kNans = 2ull * ((1ull << 23) - 1);
    if (specials != (kHostFlushesInputs ? 2 * kNans + 2 : kNans)) {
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
// passes them: lfs values with their shadows (NaNs, and with FZ subnormals and infinities, carry an
// unknown shadow) and values rounded in the current mode with static_cast<float>, in every combination.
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
        if (PpcBitCastToU64Inline(expected) != PpcBitCastToU64Inline(actual))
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
    // Why an lfs subnormal must carry an unknown shadow with FZ. OSInit sets FPSCR[NI] at boot
    // (PPCSetFpNonIEEEMode), and FZ then reads a single subnormal float operand as zero:
    // 0x00400000 + 0x00C00000 is 2^-127 + 1.5 * 2^-126 = 2^-125, so the generic form gives
    // 0x01000000 while the float form fed the subnormal as a known float gives 0x00C00000 (above
    // FLT_MIN, so its result check misses it). The unknown shadow sends it to the generic form.
    const SingleOperand tiny = LfsSingleOperand(0x00400000u);
    const SingleOperand normal = LfsSingleOperand(0x00C00000u);
    if ((tiny.single == tiny.single) == kHostFlushesInputs) {
        std::fprintf(stderr, "wrong shadow for an lfs subnormal\n");
        ++failures;
    }
    const double expected = GenericFadds(tiny.value, normal.value);
    if (expected != 0x1p-125) {
        std::fprintf(stderr, "NI=%d: fadds dropped a subnormal operand\n", niActive ? 1 : 0);
        ++failures;
    }
    const double withKnownSubnormal =
        SingleFadds(tiny.value, normal.value, PpcBitCastToFloatInline(0x00400000u), normal.single);
    const bool hazard = PpcBitCastToU64Inline(withKnownSubnormal) != PpcBitCastToU64Inline(expected);
    if (hazard != (niActive && kHostFlushesInputs)) {
        std::fprintf(stderr, "NI=%d: a known subnormal float operand %s the generic result\n",
                     niActive ? 1 : 0, hazard ? "changed" : "kept");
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

int CheckNativeArithmetic(bool niActive)
{
    const auto bits = OperandBits();
    int failures = 0;
    if (PpcBitCastToU32Inline(PpcMaddSingleInline<false, false>(-0.0f, 1.0f, -0.0f)) != 0x80000000u ||
        PpcBitCastToU32Inline(PpcMaddSingleInline<true, false>(-0.0f, 1.0f, 0.0f)) != 0x80000000u ||
        PpcBitCastToU32Inline(PpcMaddSingleInline<true, true>(0.0f, 1.0f, 0.0f)) != 0x80000000u ||
        PpcBitCastToU32Inline(PpcMaddSingleInline<false, true>(-0.0f, 1.0f, -0.0f)) != 0u)
        ++failures;
    for (const uint32_t raw : {0x7f800123u, 0xff800123u, 0x7fc12345u, 0xffc12345u}) {
        const PpcLoadedSingle b{PpcBitCastToFloatInline(raw)};
        const uint32_t expected = raw | 0x00400000u;
        const double z = LfsOperand(raw);
        for (const float result : {static_cast<float>(PpcFmsubsInline(2.0, 3.0, z)),
                                   static_cast<float>(PpcFnmsubsInline(2.0, 3.0, z)),
                                   PpcMaddSingleInline<true, false>(2.0f, 3.0f, b),
                                   PpcMaddSingleInline<true, true>(2.0f, 3.0f, b)}) {
            if (PpcBitCastToU32Inline(result) != expected && failures++ < 8)
                std::fprintf(stderr, "fmsubs NI=%d subtractor=%08x expected=%08x actual=%08x\n",
                             niActive, raw, expected, PpcBitCastToU32Inline(result));
        }
    }
    const auto check = [&](auto a, auto c, auto b) {
        const double x = PpcWidenSingleInline(a);
        const double y = PpcWidenSingleInline(c);
        const double z = PpcWidenSingleInline(b);
        const auto compare = [&](const char* name, double expected, float actual, double addend = 0.0) {
            for (double operand : {x, addend, y}) {
                if (!IsNan(operand)) continue;
                expected = LfsOperand(GenericSingleBits(operand) | 0x00400000u);
                break;
            }
            if (PpcBitCastToU64Inline(expected) != PpcBitCastToU64Inline(actual) && failures++ < 8)
                std::fprintf(stderr, "%s NI=%d a=%08x c=%08x b=%08x expected=%08x actual=%08x\n",
                             name, niActive, GenericSingleBits(x), GenericSingleBits(y), GenericSingleBits(addend),
                             GenericSingleBits(expected), PpcBitCastToU32Inline(actual));
        };
        compare("native fadds", GenericFadds(x, y), PpcFaddsSingleInline(a, c));
        compare("native fsubs", GenericFsubs(x, y), PpcFsubsSingleInline(a, c));
        compare("native fmuls", GenericFmuls(x, y), PpcFmulsSingleInline(a, c));
        compare("native fdivs", GenericFdivs(x, y), PpcFdivsSingleInline(a, c));
        compare("native fmadds", PpcFmaddsInline(x, y, z), PpcMaddSingleInline<false, false>(a, c, b), z);
        compare("native fmsubs", PpcFmsubsInline(x, y, z), PpcMaddSingleInline<true, false>(a, c, b), z);
        compare("native fnmadds", PpcFnmaddsInline(x, y, z), PpcMaddSingleInline<false, true>(a, c, b), z);
        compare("native fnmsubs", PpcFnmsubsInline(x, y, z), PpcMaddSingleInline<true, true>(a, c, b), z);
    };

    for (const uint32_t x : bits) {
        const PpcLoadedSingle a{PpcBitCastToFloatInline(x)};
        if (GenericSingleBits(PpcWidenSingleInline(a)) != x) ++failures;
        const float rounded = static_cast<float>(RoundedOperand(x));
        for (const uint32_t y : bits) {
            const PpcLoadedSingle c{PpcBitCastToFloatInline(y)};
            const PpcLoadedSingle b{PpcBitCastToFloatInline(bits[NextRandom() % bits.size()])};
            check(a, c, b);
            check(rounded, c, b.value);
            check(a, c.value, rounded);
            check(rounded, c.value, b.value);
        }
    }
    return failures;
}

int CheckNativeSubnormalMadd(bool niActive, uint32_t mode)
{
    // A double FMA loses the difference just above a midpoint or just below FLT_MIN.
    const volatile float x = -(3.0f + 3.0f * 0x1p-20f) * 0x1p-75f;
    const volatile float minNormal = 0x1p-126f;
    constexpr float c = (1.0f - 0x1p-20f) * 0x1p-75f;
#if defined(__x86_64__)
    constexpr uint32_t down = 1, up = 2;
#elif defined(__aarch64__)
    constexpr uint32_t down = 2, up = 1;
#endif
    int failures = 0;
    for (bool negative : {false, true}) {
        const float a = negative ? -x : x;
        const float b = negative ? -minNormal : minNormal;
        const bool larger = mode == 0 || mode == (negative ? down : up);
        const uint32_t sign = negative ? 0x80000000u : 0u;
        const uint32_t expected = sign | (niActive ? 0u : (larger ? 0x007FFFFFu : 0x007FFFFEu));
        const auto check = [&](const char* name, float result, uint32_t bits) {
            if (PpcBitCastToU32Inline(result) != bits && failures++ < 8)
                std::fprintf(stderr, "%s subnormal NI=%d rounding=%u expected=%08x actual=%08x\n",
                             name, niActive, mode, bits, PpcBitCastToU32Inline(result));
        };
        check("fmadds", PpcMaddSingleInline<false, false>(a, c, b), expected);
        check("fmsubs", PpcMaddSingleInline<true, false>(a, c, PpcLoadedSingle{-b}), expected);
        check("fnmadds", PpcMaddSingleInline<false, true>(PpcLoadedSingle{a}, c, b), expected ^ 0x80000000u);
        check("fnmsubs", PpcMaddSingleInline<true, true>(a, PpcLoadedSingle{c}, -b), expected ^ 0x80000000u);
        check("generic fmadds", static_cast<float>(PpcFmaddsInline(a, c, b)), expected);
        check("mixed fmsubs", PpcRoundedMaddInline<true, false, true>(a, c, -b), expected);
        const PpcLoadedSingle tinyC{PpcBitCastToFloatInline(0x007FFFF8u)};
        check("fmadds tiny multiplier", PpcMaddSingleInline<false, false>(a * 0x1p51f, tinyC, b), expected);
        const uint32_t boundary = sign | (niActive ? 0u : (larger ? 0x00800000u : 0x007FFFFFu));
        const float delta = negative ? 0x1p-100f : -0x1p-100f;
        check("fmadds below FLT_MIN", PpcMaddSingleInline<false, false>(delta, 0x1p-100f, b), boundary);
        check("fmadds tiny load", PpcMaddSingleInline<false, false>(
            PpcLoadedSingle{negative ? 0x1p-149f : -0x1p-149f}, 0x1p-51f, b), boundary);
        check("generic fmsubs below FLT_MIN", static_cast<float>(PpcFmsubsInline(-b, 0x1p-126, -b)), boundary);
        check("mixed fmadds below FLT_MIN", PpcRoundedMaddInline<false, false, false>(delta, 0x1p-100, b), boundary);
        // Just above FLT_MIN nothing is flushed, but a midpoint still needs its lost side.
        const double midpoint = b * (1.0 + 0x1p-24);
        const uint32_t inside = sign | (larger && mode != 0 ? 0x00800001u : 0x00800000u);
        const uint32_t outside = sign | (larger ? 0x00800001u : 0x00800000u);
        check("fmadds inside midpoint", static_cast<float>(PpcFmaddsInline(delta, 0x1p-100, midpoint)), inside);
        check("fmadds outside midpoint", static_cast<float>(PpcFmaddsInline(-delta, 0x1p-100, midpoint)), outside);
        check("fnmsubs inside midpoint", static_cast<float>(PpcFnmsubsInline(delta, 0x1p-100, -midpoint)),
              inside ^ 0x80000000u);
    }
    return failures;
}

int CheckNativeNanOrder(bool niActive)
{
    struct Case { uint32_t a, c, b, binary, fused; };
    constexpr Case cases[] = {
        {0xffc15313u, 0x7fc15313u, 0x7f812345u, 0xffc15313u, 0xffc15313u},
        {0x7f800123u, 0xffc54321u, 0xff812345u, 0x7fc00123u, 0x7fc00123u},
        {0x3f800000u, 0x7f800123u, 0xffc54321u, 0x7fc00123u, 0xffc54321u},
        {0x00000001u, 0xff812345u, 0x00000001u, 0xffc12345u, 0xffc12345u},
        {0x00000001u, 0xffc54321u, 0x7f812345u, 0xffc54321u, 0x7fc12345u},
    };
    int failures = 0;
    for (const Case& test : cases) {
        const PpcLoadedSingle a{PpcBitCastToFloatInline(test.a)};
        const PpcLoadedSingle c{PpcBitCastToFloatInline(test.c)};
        const PpcLoadedSingle b{PpcBitCastToFloatInline(test.b)};
        const auto check = [&](uint32_t expected, float actual) {
            if (PpcBitCastToU32Inline(actual) != expected && failures++ < 8)
                std::fprintf(stderr, "NaN order NI=%d a=%08x c=%08x b=%08x expected=%08x actual=%08x\n",
                             niActive, test.a, test.c, test.b, expected, PpcBitCastToU32Inline(actual));
        };
        check(test.binary, PpcFaddsSingleInline(a, c));
        check(test.binary, PpcFsubsSingleInline(a, c));
        check(test.binary, PpcFmulsSingleInline(a, c));
        check(test.binary, PpcFdivsSingleInline(a, c));
        check(test.fused, PpcMaddSingleInline<false, false>(a, c, b));
        check(test.fused, PpcMaddSingleInline<true, false>(a, c, b));
        check(test.fused, PpcMaddSingleInline<false, true>(a, c, b));
        check(test.fused, PpcMaddSingleInline<true, true>(a, c, b));
    }
    return failures;
}

using ChainResults = std::array<uint64_t, 3>;

MKW_TEST_NOINLINE ChainResults NativeChain(uint32_t input, uint32_t bias, double pair)
{
    const auto lanes = PpcMulPairInline(PpcPsToM128Inline(pair), PpcSplatPairInline(0.5f));
    const PpcLoadedSingle offset{PpcBitCastToFloatInline(bias)};
    const float product = PpcFmulsSingleInline(PpcLoadedSingle{PpcBitCastToFloatInline(input)}, PpcGetPs0Inline(lanes));
    const float diff = PpcFsubsSingleInline(product, offset);
    const float fused = PpcMaddSingleInline<false, false>(diff, PpcGetPs1Inline(lanes), offset);
    const float quotient = PpcFdivsSingleInline(fused, PpcGetPs0Inline(lanes));
    return {PpcBitCastToU64Inline(PpcPackPairedInline(product, diff)),
            PpcBitCastToU64Inline(PpcPackPairedInline(fused, quotient)),
            PpcBitCastToU64Inline(PpcM128ToPsInline(PpcNegPairInline(lanes)))};
}

int CheckMixedChains(bool niActive)
{
    const uint32_t saved = MkwGetHostFpControl();
#if defined(__x86_64__)
    constexpr unsigned shift = 13;
#elif defined(__aarch64__)
    constexpr unsigned shift = 22;
#endif
    const auto inputs = OperandBits();
    int failures = 0;
    for (uint32_t mode = 0; mode < 4; ++mode) {
        MkwSetHostFpControl((saved & ~(3u << shift)) | (mode << shift));
        failures += CheckNativeSubnormalMadd(niActive, mode);
        failures += CheckNativeNanOrder(niActive);
        for (uint32_t input : inputs) for (uint32_t bias : {0u, 1u, 0x807fffffu, 0x3eaaaabbu}) {
            const double b = LfsOperand(bias);
            const double product = GenericFmuls(LfsOperand(input), 1.125);
            const double diff = GenericFsubs(product, b);
            const double fused = PpcFmaddsInline(diff, -0.75, b);
            const double quotient = GenericFdivs(fused, 1.125);
            const ChainResults expected{
                (uint64_t{GenericSingleBits(product)} << 32) | GenericSingleBits(diff),
                (uint64_t{GenericSingleBits(fused)} << 32) | GenericSingleBits(quotient),
                0xbf9000003f400000ull};
            const auto actual = NativeChain(input, bias, PpcPackPairedInline(2.25f, -1.5f));
            for (size_t i = 0; i < actual.size(); ++i)
                if (actual[i] != expected[i] && failures++ < 8)
                    std::fprintf(stderr, "mixed chain NI=%d rounding=%u input=%08x bias=%08x part=%zu expected=%016llx actual=%016llx\n",
                                 niActive, mode, input, bias, i, static_cast<unsigned long long>(expected[i]),
                                 static_cast<unsigned long long>(actual[i]));
        }
    }
    MkwRestoreHostMxcsr(saved);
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

MKW_TEST_NOINLINE int CheckMixedMaddNaNs()
{
    const double a = PpcBitCastToDoubleInline(0x7FF8200000000000ull);
    const double b = PpcBitCastToDoubleInline(0xFFF0400000000000ull);
    int failures = 0;
    for (uint64_t bits : {0x7FF0000000000001ull, 0x7FFFFFFFFFFFFFFFull,
                          0xFFF0000000000001ull, 0xFFFFFFFFFFFFFFFFull}) {
        const double c = PpcBitCastToDoubleInline(bits);
        const uint32_t expected = (static_cast<uint32_t>(bits >> 32) & 0x80000000u) |
                                  (static_cast<uint32_t>(bits >> 29) & 0x007FFFFFu) | 0x7FC00000u;
        auto check = [&](float result, uint32_t wanted) {
            if (PpcBitCastToU32Inline(result) != wanted && failures++ < 8)
                std::fprintf(stderr, "mixed NaN c=%016llx expected=%08x actual=%08x\n",
                             static_cast<unsigned long long>(bits), wanted, PpcBitCastToU32Inline(result));
        };
        check(PpcRoundedMaddInline<false, false, false>(1.0, c, 2.0), expected);
        check(PpcRoundedMaddInline<true, true, false>(1.0, c, 2.0), expected);
        check(PpcRoundedMaddInline<true, false, false>(1.0, c, b), 0xFFC20000u);
        check(PpcRoundedMaddInline<false, true, false>(a, c, b), 0x7FC10000u);
        check(static_cast<float>(PpcFmulsInline(1.0, c)), expected);
    }
    return failures;
}

int CheckScalarNaNs()
{
    const double a = PpcBitCastToDoubleInline(0x7FF0000100000000ull);
    const double b = PpcBitCastToDoubleInline(0xFFF8000200000000ull);
    const double c = PpcBitCastToDoubleInline(0x7FF8000300000000ull);
    const double inf = std::numeric_limits<double>::infinity();
    int failures = 0;
    for (auto op : {PpcFaddInline, PpcFsubInline, PpcFmulInline, PpcFdivInline}) {
        if (PpcBitCastToU64Inline(op(a, b)) != 0x7FF8000100000000ull ||
            PpcBitCastToU64Inline(op(b, a)) != 0xFFF8000200000000ull)
            ++failures;
    }
    for (auto op : {GenericFadds, GenericFsubs, GenericFmuls, GenericFdivs,
                    RoundedFadds, RoundedFsubs, RoundedFmuls, RoundedFdivs}) {
        if (PpcBitCastToU64Inline(op(a, b)) != 0x7FF8000100000000ull ||
            PpcBitCastToU64Inline(op(b, a)) != 0xFFF8000200000000ull)
            ++failures;
    }
    for (double invalid : {GenericFadds(inf, -inf), GenericFsubs(inf, inf),
                           GenericFmuls(inf, 0.0), GenericFdivs(0.0, 0.0),
                           RoundedFadds(inf, -inf), RoundedFsubs(inf, inf),
                           RoundedFmuls(inf, 0.0), RoundedFdivs(0.0, 0.0)}) {
        if (PpcBitCastToU64Inline(invalid) != 0x7FF8000000000000ull)
            ++failures;
    }
    for (auto op : {PpcFmaddInline, PpcFmsubInline, PpcFnmaddInline, PpcFnmsubInline,
                    PpcFmaddsInline, PpcFmsubsInline, PpcFnmaddsInline, PpcFnmsubsInline}) {
        if (PpcBitCastToU64Inline(op(a, c, b)) != 0x7FF8000100000000ull ||
            PpcBitCastToU64Inline(op(1.0, c, b)) != 0xFFF8000200000000ull ||
            PpcBitCastToU64Inline(op(inf, 0.0, b)) != 0xFFF8000200000000ull ||
            PpcBitCastToU64Inline(op(inf, 0.0, 1.0)) != 0x7FF8000000000000ull) {
            std::fprintf(stderr, "scalar fused nan selection\n");
            ++failures;
        }
    }
    return failures;
}

int CheckColdCalls()
{
#if defined(__AVX__) && defined(__clang__)
    // keep all four doubles live across each helper, as in translated code.
    auto check = [](auto operation) {
        __m256d live = _mm256_set_pd(4.0, 3.0, 2.0, 1.0);
        asm volatile("" : "+x"(live));
        volatile float value = operation();
        asm volatile("" : "+x"(live));
        (void)value;
        return _mm256_movemask_pd(_mm256_cmp_pd(live, _mm256_set_pd(4.0, 3.0, 2.0, 1.0), _CMP_EQ_OQ)) == 15;
    };
    for (double input : {std::numeric_limits<double>::quiet_NaN(), 0x1p-130}) {
        if (!check([&] { return PpcForceSingleValueSlowInline(input); }) ||
            !check([&] { return PpcRoundedFaddInline(input, input); }) ||
            !check([&] { return PpcFaddsSingleInline(static_cast<float>(input), static_cast<float>(input)); })) {
            std::fprintf(stderr, "cold floating point helper lost the upper vector lanes\n");
            return 1;
        }
    }
#endif
    return 0;
}

int CheckMultiplyUnderflow(bool niActive)
{
    constexpr uint64_t tiny = 1;
    constexpr uint64_t minNormal = 0x0010000000000000ull;
    constexpr uint64_t maxFinite = 0x7FEFFFFFFFFFFFFFull;
    constexpr uint64_t infinity = 0x7FF0000000000000ull;
    constexpr uint64_t one = 0x3FF0000000000000ull;
    constexpr uint64_t sign = 1ull << 63;
    struct Case {
        uint64_t a, c, expected;
    };
    const Case cases[] = {
        {tiny, maxFinite, 0x3CCFFFFFFFFFFFFFull},
        {minNormal, one - 1, niActive ? 0 : minNormal},
        {minNormal, one, minNormal},
        {tiny, 0x4330000000000000ull, minNormal},
        {minNormal - 1, 0x4000000000000000ull, 2 * (minNormal - 1)},
        {tiny, one, niActive ? 0 : tiny},
        {tiny, tiny, 0},
        {tiny, infinity, infinity},
        {tiny, 0, 0},
    };
    int failures = 0;
    const auto check = [&](uint64_t lhs, uint64_t rhs, uint64_t expected) {
        const double a = PpcFpModeOperandInline(PpcBitCastToDoubleInline(lhs));
        const double c = PpcFpModeOperandInline(PpcBitCastToDoubleInline(rhs));
        const double result = PpcFmulInline(a, c);
        if (PpcBitCastToU64Inline(result) != expected)
            Report(failures, "fmul underflow", niActive, a, c, PpcBitCastToDoubleInline(expected), result);
    };
    for (const auto& test : cases) {
        for (auto sa : {uint64_t{0}, sign}) {
            for (auto sc : {uint64_t{0}, sign}) {
                check(test.a | sa, test.c | sc, test.expected ^ sa ^ sc);
                check(test.c | sc, test.a | sa, test.expected ^ sa ^ sc);
            }
        }
    }
    const double multiplicand = PpcBitCastToDoubleInline(maxFinite);
    const double multiplier = PpcBitCastToDoubleInline(tiny);
    const double single = GenericFmuls(multiplicand, multiplier);
    if (single != 0x1p-50)
        Report(failures, "fmuls subnormal multiplier", niActive, multiplicand, multiplier, 0x1p-50, single);
    return failures;
}

int CheckPairedUnderflow(bool ni)
{
    int failures = 0;
    const auto check = [&](const char* name, double actual, uint32_t high, uint32_t low) {
        const double expected = PpcPackPairedBitsInline(high, low);
        if (PpcBitCastToU64Inline(actual) != PpcBitCastToU64Inline(expected))
            Report(failures, name, ni, 0.0, 0.0, expected, actual);
    };
    const uint32_t positive = ni ? 0u : 0x00800000u;
    const uint32_t negative = positive | 0x80000000u;
    // (1 - 2^-23) * (1 + 2^-23) rounds to one from below.
    const double x = PpcPackPairedBitsInline(0x3F7FFFFEu, 0xBF7FFFFEu);
    const double y = PpcPackPairedBitsInline(0x00800001u, 0x00800001u);
    check("ps_mul", PPC_PsMulInline(x, y), positive, negative);
    check("ps_muls1", PPC_PsMuls1Inline(x, y), positive, negative);
    check("ps_mul exact", PPC_PsMulInline(PpcPackPairedInline(0x1p-126f, -0x1p-126f),
                                         PpcPackPairedInline(1.0f, 1.0f)), 0x00800000u, 0x80800000u);
    const double a = PpcPackPairedInline(-0x1p-76f, 0x1p-76f);
    const double c = PpcPackPairedInline(0x1p-76f, 0x1p-76f);
    const double b = PpcPackPairedInline(0x1p-126f, -0x1p-126f);
    check("ps_madd", PPC_PsMaddInline(a, c, b), positive, negative);
    // a tiny product can be lost even by an intermediate double rounding.
    check("ps_madd tiny input", PPC_PsMaddInline(PpcPackPairedBitsInline(0x80000001u, 1u),
                                                PpcPackPairedInline(0x1p-51f, 0x1p-51f), b), positive, negative);
    const uint32_t subnormal = ni ? 0u : 0x007FFFFFu;
    check("ps_madd tiny addend", PPC_PsMaddInline(b, PpcPackPairedInline(1.0f, 1.0f),
                                                 PpcPackPairedBitsInline(0x80000001u, 1u)),
          subnormal, subnormal | 0x80000000u);
    check("ps_madds0", PPC_PsMadds0Inline(a, c, b), positive, negative);
    check("ps_msub", PPC_PsMsubInline(a, c, PPC_PsNegInline(b)), positive, negative);
    check("ps_nmadd", PPC_PsNmaddInline(a, c, b), negative, positive);
    check("ps_nmsub", PPC_PsNmsubInline(a, c, PPC_PsNegInline(b)), negative, positive);
    check("ps_madd nan", PPC_PsMaddInline(a, c, PpcPackPairedBitsInline(0x00800000u, 0xFF812345u)),
          positive, 0xFFC12345u);
    MkwApplyHostNiMode((ni ? 4u : 0u) | 2u);
    check("ps_div", PPC_PsDivInline(b, PpcPackPairedBitsInline(0x3F800001u, 0x3F800000u)),
          positive, 0x80800000u);
    MkwApplyHostNiMode(ni ? 4u : 0u);
    return failures;
}

int CheckIntegerConversions(bool niActive)
{
    struct Case {
        double input;
        uint64_t expected[4]; // nearest even, toward zero, ceiling, floor
    };
    constexpr uint64_t zero = 0xFFF8000000000000ull;
    constexpr uint64_t negZero = 0xFFF8000100000000ull;
    constexpr uint64_t negOne = 0xFFF80000FFFFFFFFull;
    constexpr uint64_t min = 0xFFF8000080000000ull;
    constexpr uint64_t max = 0xFFF800007FFFFFFFull;
    const Case cases[] = {
        {0.0, {zero, zero, zero, zero}},
        {-0.0, {negZero, negZero, negZero, negZero}},
        {PpcBitCastToDoubleInline(1), {zero, zero, zero + 1, zero}},
        {PpcBitCastToDoubleInline(0x8000000000000001ull), {negZero, negZero, negZero, negOne}},
        {0x1p-149, {zero, zero, zero + 1, zero}},
        {-0x1p-149, {negZero, negZero, negZero, negOne}},
        {0.5, {zero, zero, zero + 1, zero}},
        {-0.5, {negZero, negZero, negZero, negOne}},
        {-0x1.0000000000001p-1, {negOne, negZero, negZero, negOne}},
        {-1.5, {negOne - 1, negOne, negOne, negOne - 1}},
        {2.5, {zero + 2, zero + 2, zero + 3, zero + 2}},
        {3.5, {zero + 4, zero + 3, zero + 4, zero + 3}},
        {2147483646.5, {max - 1, max - 1, max, max - 1}},
        {2147483647.5, {max, max, max, max}},
        {2147483648.0, {max, max, max, max}},
        {-2147483647.5, {min, min + 1, min + 1, min}},
        {-2147483648.5, {min, min, min, min}},
        {std::numeric_limits<double>::infinity(), {max, max, max, max}},
        {-std::numeric_limits<double>::infinity(), {min, min, min, min}},
        {PpcBitCastToDoubleInline(0x7FF0000000000001ull), {min, min, min, min}},
        {PpcBitCastToDoubleInline(0xFFF8000000000123ull), {min, min, min, min}},
    };
    int failures = 0;
    for (const auto& c : cases) {
        for (uint32_t rn = 0; rn < 4; ++rn) {
            const double input = PpcFpModeOperandInline(c.input);
            const double result = PpcFctiwInline(input, (niActive ? 0x80000004u : 0x80000000u) | rn);
            if (PpcBitCastToU64Inline(result) != c.expected[rn] ||
                (rn == 1 && PpcBitCastToU64Inline(PPC_Fctiwz(input)) != c.expected[rn])) {
                std::fprintf(stderr, "integer conversion %a rn=%u ni=%d\n", input, rn, niActive);
                ++failures;
            }
        }
    }
    return failures;
}

int CheckIntegerConversionStatus(bool ni)
{
    constexpr uint32_t fx = 0x80000000u, fex = 0x40000000u, vx = 0x20000000u;
    constexpr uint32_t xx = 0x02000000u, vxsnan = 0x01000000u, vxcvi = 0x100u;
    constexpr uint32_t fr = 0x40000u, fi = 0x20000u, ve = 0x80u, xe = 8u;
    const uint32_t preserved = 0x0001A000u | (ni ? 4u : 0u);
    struct Case {
        double input;
        uint32_t before;
        uint32_t after;
    };
    const Case cases[] = {
        {-0.0, fr | fi, 0},
        {42.0, xx | fr | fi, xx},
        {2.5, fr, fx | xx | fi},
        {-3.5, xe, fx | fex | xx | xe | fi | fr},
        {1.25, xx, xx | fi},
        {PpcBitCastToDoubleInline(1), 2u, fx | xx | fi | fr | 2u},
        {-2147483648.0, fr | fi, 0},
        {-2147483648.5, 0, fx | xx | fi},
        {-2147483648.5, 3u, fx | vx | vxcvi | 3u},
        {2147483647.5, 1u, fx | xx | fi | 1u},
        {2147483647.5, fr | fi, fx | vx | vxcvi},
        {std::numeric_limits<double>::infinity(), ve, fx | fex | vx | vxcvi | ve},
        {PpcBitCastToDoubleInline(0xFFF8000000000001ull), vx | vxcvi, vx | vxcvi},
        {PpcBitCastToDoubleInline(0x7FF0000000000001ull), vx | vxcvi, fx | vx | vxcvi | vxsnan},
    };
    int failures = 0;
    for (const Case& test : cases) {
        uint32_t fpscr = preserved | test.before;
        PpcFctiwInline(PpcFpModeOperandInline(test.input), fpscr, &fpscr);
        if (fpscr != (preserved | test.after)) {
            std::fprintf(stderr, "fctiw %a NI=%d before=%08x expected=%08x actual=%08x\n",
                         test.input, ni, test.before, preserved | test.after, fpscr);
            ++failures;
        }
    }

    CpuContext cpu{};
    cpu.fpscr = preserved | 2u;
    CpuContextScope scope(&cpu);
    if (PPC_FprLowWordInline(PPC_Fctiwz(1.75)) != 1u ||
        cpu.fpscr != (preserved | 2u | fx | xx | fi)) {
        std::fprintf(stderr, "fctiwz ignored truncation or failed to update fpscr\n");
        ++failures;
    }
    PPC_Fctiwz(PpcBitCastToDoubleInline(0xFFF0000000000001ull));
    if (cpu.fpscr != (preserved | 2u | fx | xx | vx | vxcvi | vxsnan)) {
        std::fprintf(stderr, "fctiwz lost exception flags\n");
        ++failures;
    }
    return failures;
}

int CheckForce25Bit()
{
    int failures = 0;
    auto check = [&](uint64_t bits) {
        uint64_t fraction = bits & 0x000FFFFFFFFFFFFFull;
        uint64_t round = 1ull << 27;
        if (!(bits & 0x7FF0000000000000ull) && fraction) {
            while (!(fraction & (1ull << 52))) {
                fraction <<= 1;
                round >>= 1;
            }
        }
        const bool nonfinite = (bits & 0x7FF0000000000000ull) == 0x7FF0000000000000ull;
        const uint64_t expected = !nonfinite && round ? (bits & ~(round - 1)) + (bits & round) : bits;
        const uint64_t actual = PpcBitCastToU64Inline(PpcForce25BitInline(PpcBitCastToDoubleInline(bits)));
        if (actual != expected && failures++ < 8)
            std::fprintf(stderr, "force25 %016llx\n", static_cast<unsigned long long>(bits));
    };
    for (uint64_t top = 0; top < 0x1000; ++top)
        for (uint64_t low : {0ull, 1ull, 0x7FFFFFFull, 0x8000000ull, 0x8000001ull, 0xFFFFFFFFFFFFFull})
            check((top << 52) | low);
    for (unsigned bit = 0; bit < 52; ++bit) {
        const uint64_t leading = 1ull << bit;
        for (uint64_t sign : {0ull, 1ull << 63})
            for (int delta = -1; delta <= 1; ++delta)
                check(sign | (leading + (leading >> 25) + delta));
    }
    return failures;
}

int CheckNiRecheck()
{
    for (uint32_t sign : {0u, 0x80000000u}) {
        for (uint32_t bits : {0u, 1u, 0x007FFFFFu, 0x00800000u, 0x00800001u,
                              0x7F800000u, 0x7F800001u, 0x7FFFFFFFu}) {
            const float value = PpcBitCastToFloatInline(sign | bits);
            const bool nan = bits > 0x7F800000u;
            if (PpcSingleIsSubnormalInline(sign | bits) != (bits > 0 && bits < 0x00800000u) ||
                PpcNeedsNiRecheckInline(value) != (bits > 0 && bits <= 0x00800000u) ||
                PpcSingleResultNeedsGenericInline<false>(value) != nan ||
                PpcSingleResultNeedsGenericInline<true>(value) != (nan || bits == 0x00800000u))
                return 1;
        }
    }
    return 0;
}

int CheckSelect(bool ni)
{
    const double positive = PpcPackPairedBitsInline(0x7F800001u, 0x80000000u);
    const double negative = PpcPackPairedBitsInline(0x80000001u, 0xFFC00001u);
    const auto select = [&](uint32_t a, uint32_t b) {
        const double control = PpcFpModeOperandInline(PpcPackPairedBitsInline(a, b));
        return PpcBitCastToU64Inline(PPC_PsSelInline(positive, control, negative));
    };
    const double tiny = PpcFpModeOperandInline(PpcBitCastToDoubleInline(0x8000000000000001ull));
    if (select(0x80000001u, 0x80000000u) != 0x8000000180000000ull ||
        select(0x7F800000u, 0x7F800001u) != 0x7F800001FFC00001ull ||
        PPC_Fsel(tiny, -1.0, 1.0) != -1.0 ||
        PPC_Fsel(-0.0, -1.0, 1.0) != 1.0) {
        std::fprintf(stderr, "select NI=%d\n", ni);
        return 1;
    }
    return 0;
}

int CheckPairedEstimates(bool ni)
{
    int failures = 0;
    const auto check = [&](uint64_t input, uint64_t expected) {
        const double pair = PpcFpModeOperandInline(PpcBitCastToDoubleInline(input));
        const uint64_t replicated = (expected & 0xFFFFFFFF00000000ull) | (expected >> 32);
        if (PpcBitCastToU64Inline(PPC_PsRes(pair)) != expected ||
            PpcBitCastToU64Inline(PPC_Fres(pair)) != replicated ||
            PpcBitCastToU64Inline(PPC_Fres(PPC_PsFromScalarInline(PPC_PsToScalarInline(pair)))) != replicated) {
            std::fprintf(stderr, "reciprocal NI=%d input=%016llx\n", ni, static_cast<unsigned long long>(input));
            ++failures;
        }
    };
    check(0x0000000180000001ull, 0x7F7FFFFFFF7FFFFFull);
    check(0x800000003F800000ull, 0xFF8000003F7FF800ull);
    check(0x7E800000FF000000ull, ni ? 0x0000000080000000ull : 0x007FFC00803FFE00ull);
    check(0xFF8123457F800000ull, 0xFFC1234500000000ull);

    const auto scalar = [&](uint64_t raw, uint32_t expected) {
        const double input = PpcFpModeOperandInline(PpcBitCastToDoubleInline(raw));
        const double result = PpcFresScalarInline(input);
        const double pair = PpcPackPairedBitsInline(expected, expected);
        if (PpcBitCastToU64Inline(result) != PpcBitCastToU64Inline(pair))
            Report(failures, "fres", ni, input, 0.0, pair, result);
    };
    // rounding to single before the lookup would cross these table boundaries.
    scalar(0x3FF0001FFFFFFFFFull, 0x3F7FF800u);
    scalar(0x3FF0002000000000ull, 0x3F7FF60Fu);
    scalar(0x37EFFFFFFFFFFFFFull, 0x7F7FFFFFu);
    scalar(0x37F0000000000000ull, 0x7F7FF800u);
    scalar(0xFFF0000000000001ull, 0xFFC00000u);

    // the low three estimate bits are discarded even at an odd halfway point.
    if (PpcPsRsqrteLaneBitsInline(PpcBitCastToFloatInline(0x3F800100u)) != 0x3F7FF30Bu ||
        PpcPsRsqrteLaneBitsInline(PpcBitCastToFloatInline(1u)) != 0x64B4FD00u ||
        PpcPsRsqrteLaneBitsInline(PpcBitCastToFloatInline(0x80000001u)) != 0x7FC00000u) {
        std::fprintf(stderr, "paired reciprocal square root NI=%d\n", ni);
        ++failures;
    }
    return failures;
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

int CheckRepeatedArithmeticAcrossRoundingChange(bool ni)
{
    int failures = 0;
    for (uint32_t rn : {0u, 2u, 3u, 1u}) {
        MkwApplyHostNiMode((ni ? 4u : 0u) | rn);
        const auto check = [&](const char* name, double result, uint64_t expected) {
            const uint64_t actual = PpcBitCastToU64Inline(result);
            if (actual != expected && failures++ < 8)
                std::fprintf(stderr, "%s NI=%d rn=%u expected=%016llx actual=%016llx\n", name, ni, rn,
                             static_cast<unsigned long long>(expected), static_cast<unsigned long long>(actual));
        };
        const uint64_t up = rn == 2u;
        const uint64_t down = rn == 3u;
        const uint64_t one = 0x3FF0000000000000ull;
        const uint64_t negative = 0xBFF0000000000000ull;
        const uint64_t single = one + (up << 29);
        const uint64_t negativeSingle = negative + (down << 29);
        check("fadd", PpcFaddInline(1.0, 0x1p-53), one + up);
        check("fsub", PpcFsubInline(-1.0, 0x1p-53), negative + down);
        check("fmul", PpcFmulInline(0x1.0000000000001p0, 0x1.0000000000001p0), one + 2 + up);
        check("fdiv", PpcFdivInline(1.0, 3.0), 0x3FD5555555555555ull + up);
        check("fmadd", PpcFmaddInline(1.0, 1.0, 0x1p-53), one + up);
        check("fnmadd", PpcFnmaddInline(1.0, 1.0, 0x1p-53), negative + up);
        check("fmsub", PpcFmsubInline(-1.0, 1.0, 0x1p-53), negative + down);
        check("fnmsub", PpcFnmsubInline(-1.0, 1.0, 0x1p-53), one + down);
        check("frsp", PpcForceSingleValueInline(1.0 + 0x1p-24), single);
        check("negative frsp", PpcForceSingleValueInline(-1.0 - 0x1p-24), negativeSingle);
        check("fadds", PpcRoundedFaddInline(1.0, 0x1p-24), single);
        check("fsubs", PpcRoundedFsubInline(-1.0, 0x1p-24), negativeSingle);
        check("fmadds", PpcFmaddsInline(1.0, 1.0, 0x1p-24), single);
        check("fmsubs", PpcFmsubsInline(-1.0, 1.0, 0x1p-24), negativeSingle);
        check("fnmadds", PpcFnmaddsInline(1.0, 1.0, 0x1p-24), negative + (up << 29));
        check("fnmsubs", PpcFnmsubsInline(-1.0, 1.0, 0x1p-24), one + (down << 29));
        check("native fnmadds", PpcMaddSingleInline<false, true>(1.0f, 1.0f, 0x1p-24f), negative + (up << 29));
        check("native fnmsubs", PpcMaddSingleInline<true, true>(-1.0f, 1.0f, 0x1p-24f), one + (down << 29));
        check("fadds shadow", PpcFaddsSingleInline(1.0, 0x1p-24, 1.0f, 0x1p-24f), single);
        check("fsubs shadow", PpcFsubsSingleInline(-1.0, 0x1p-24, -1.0f, 0x1p-24f), negativeSingle);
    }
    MkwApplyHostNiMode(ni ? 4u : 0u);
    return failures;
}

int CheckRepeatedArithmeticAcrossNiChange()
{
    auto compute = [] {
        constexpr float min = 0x1p-126f;
        const float larger = PpcBitCastToFloatInline(0x00800001u);
        return std::array{PpcFaddsSingleInline(larger, -min), PpcFsubsSingleInline(larger, min),
                          PpcFmulsSingleInline(min, 0.5f), PpcFdivsSingleInline(min, 2.0f),
                          PpcMaddSingleInline<false, false>(min, 0.5f, 0.0f),
                          PpcPairedSumInline(larger, -min),
                          PpcRoundedFmulInline(0x1p-126, 0.5), PpcRoundedFdivInline(0x1p-126, 2.0)};
    };
    MkwApplyHostNiMode(0);
    const auto standard = compute();
    MkwApplyHostNiMode(4u);
    const auto flushed = compute();
    MkwApplyHostNiMode(0);
    constexpr uint32_t expected[]{1u, 1u, 0x400000u, 0x400000u, 0x400000u, 1u, 0x400000u, 0x400000u};
    int failures = 0;
    for (size_t i = 0; i < standard.size(); ++i) {
        if (PpcBitCastToU32Inline(standard[i]) != expected[i] || PpcBitCastToU32Inline(flushed[i]) != 0u) {
            std::fprintf(stderr, "single operation %zu across NI change returned %08x and %08x\n", i,
                         PpcBitCastToU32Inline(standard[i]), PpcBitCastToU32Inline(flushed[i]));
            ++failures;
        }
    }
    return failures;
}

}  // namespace

int main()
{
    const uint32_t savedControl = MkwGetHostFpControl();
    int failures = CheckRepeatedArithmeticAcrossNiChange();
    for (bool niActive : {false, true}) {
        MkwApplyHostNiMode(niActive ? 0x4u : 0u);
        // The translator drops every known-single fact at an FPSCR write, so operands are
        // produced in the mode they are consumed in.
        std::vector<double> loaded;
        for (uint32_t bits : OperandBits())
            loaded.push_back(LfsOperand(bits));
        failures += CheckSingleMultiplier(loaded, niActive);
        failures += CheckStoreBits(niActive);
        failures += CheckWidening(niActive);
        failures += CheckMultiplyUnderflow(niActive);
        failures += CheckPairedUnderflow(niActive);
        failures += CheckIntegerConversions(niActive);
        failures += CheckIntegerConversionStatus(niActive);
        failures += CheckRepeatedArithmeticAcrossRoundingChange(niActive);
        failures += CheckSelect(niActive);
        failures += CheckPairedEstimates(niActive);
        failures += CheckRoundedArithmetic(niActive);
        failures += CheckSingleArithmetic(niActive);
        failures += CheckNativeArithmetic(niActive);
        failures += CheckMixedChains(niActive);
        failures += CheckMixedMaddNaNs();
        failures += CheckScalarNaNs();
        failures += CheckColdCalls();
        failures += CheckNiRecheck();
        failures += CheckShadowStoreBits(niActive);
    }
    MkwRestoreHostMxcsr(savedControl);
    failures += CheckForce25Bit();
    failures += CheckFrsqrte();

    if (failures != 0)
        std::fprintf(stderr, "%d known-single mismatches\n", failures);
    return failures == 0 ? 0 : 1;
}
