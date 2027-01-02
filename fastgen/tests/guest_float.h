// what the runtime's float helpers return with the guest's non-ieee mode on. only integers, so neither the host's
// rounding mode nor the compiler can change an answer
#pragma once
#include "ir.h"
#include <algorithm>
#include <bit>
#include <initializer_list>
#include <utility>

namespace guest {
using Mantissa = unsigned __int128;

struct Format {
    int fraction, exponent;

    u64 infinity() const { return ((1ull << exponent) - 1) << fraction; }
    u64 sign(u64 x) const { return x & 1ull << (fraction + exponent); }
    u64 size(u64 x) const { return x & ((1ull << (fraction + exponent)) - 1); }
    u64 quiet() const { return 1ull << (fraction - 1); }
    int bias() const { return (1 << (exponent - 1)) - 1; }
    bool nan(u64 x) const { return size(x) > infinity(); }
    bool infinite(u64 x) const { return size(x) == infinity(); }
    // subnormals count as zero
    u64 flushed(u64 x) const { return size(x) >> fraction ? x : sign(x); }
};
inline constexpr Format single{23, 8}, full{52, 11};

// mantissa * 2^exponent
struct Number {
    bool negative = false;
    Mantissa mantissa = 0;
    int exponent = 0;
};

inline int highest(Mantissa m) {
    const u64 high = u64(m >> 64);
    return high ? 127 - std::countl_zero(high) : 63 - std::countl_zero(u64(m));
}
inline Number unpack(Format f, u64 x) {
    const int e = int(f.size(x) >> f.fraction);
    const u64 low = x & ((1ull << f.fraction) - 1);
    return {f.sign(x) != 0, e ? low | 1ull << f.fraction : low, std::max(e, 1) - f.bias() - f.fraction};
}
// to nearest, ties to even. a value below the smallest normal number is zero, also when rounding would save it
inline u64 pack(Format f, Number n) {
    const u64 sign = u64(n.negative) << (f.fraction + f.exponent);
    if (!n.mantissa)
        return sign;
    const int high = highest(n.mantissa), e = high + n.exponent + f.bias(), drop = high - f.fraction;
    if (e < 1)
        return sign;
    u64 kept;
    if (drop <= 0)
        kept = u64(n.mantissa) << -drop;
    else {
        kept = u64(n.mantissa >> drop);
        const Mantissa rest = n.mantissa & ((Mantissa(1) << drop) - 1), half = Mantissa(1) << (drop - 1);
        kept += rest > half || (rest == half && kept & 1);
    }
    return sign | std::min((u64(e - 1) << f.fraction) + kept, f.infinity()); // the leading one adds to the exponent
}

inline Number product(Number a, Number b) {
    return {a.negative != b.negative, a.mantissa * b.mantissa, a.exponent + b.exponent};
}
// what falls off the end only matters as "not zero"
inline Number sum(Number a, Number b) {
    if (!a.mantissa && !b.mantissa)
        return {a.negative && b.negative};
    if (!a.mantissa || !b.mantissa)
        return a.mantissa ? a : b;
    for (Number *n : {&a, &b}) {
        const int shift = 125 - highest(n->mantissa);
        n->mantissa <<= shift;
        n->exponent -= shift;
    }
    if (a.exponent < b.exponent)
        std::swap(a, b);
    const int distance = a.exponent - b.exponent;
    if (distance > 125)
        b.mantissa = 1;
    else {
        const bool lost = b.mantissa & ((Mantissa(1) << distance) - 1);
        b.mantissa = b.mantissa >> distance | Mantissa(lost);
    }
    if (a.negative == b.negative)
        return {a.negative, a.mantissa + b.mantissa, a.exponent};
    if (a.mantissa == b.mantissa)
        return {};
    return a.mantissa > b.mantissa ? Number{a.negative, a.mantissa - b.mantissa, a.exponent}
                                   : Number{b.negative, b.mantissa - a.mantissa, a.exponent};
}
inline Number quotient(Number a, Number b) {
    const Mantissa up = a.mantissa << 74;
    return {a.negative != b.negative, up / b.mantissa | Mantissa(up % b.mantissa != 0), a.exponent - b.exponent - 74};
}

// the first nan of the operands, quiet. without one the operation was invalid
inline u64 notNumber(Format f, std::initializer_list<u64> operands) {
    for (u64 x : operands)
        if (f.nan(x))
            return x | f.quiet();
    return f.infinity() | f.quiet();
}

enum { Add, Subtract, Multiply, Divide };
inline u64 binary(Format f, int sub, u64 a, u64 b) {
    const u64 minus = 1ull << (f.fraction + f.exponent);
    if (f.nan(a) || f.nan(b))
        return notNumber(f, {a, b});
    if (sub == Subtract)
        b ^= minus;
    const bool big = f.infinite(a) || f.infinite(b);
    const u64 sign = f.sign(a) ^ f.sign(b);
    switch (sub) {
    case Add:
    case Subtract:
        if (big)
            return f.infinite(a) && f.infinite(b) && sign ? notNumber(f, {}) : f.infinite(a) ? a : b;
        return pack(f, sum(unpack(f, a), unpack(f, b)));
    case Multiply:
        if (big)
            return !f.size(a) || !f.size(b) ? notNumber(f, {}) : sign | f.infinity();
        return pack(f, product(unpack(f, a), unpack(f, b)));
    }
    if (f.infinite(a) ? f.infinite(b) : !f.size(a) && !f.size(b))
        return notNumber(f, {});
    if (f.infinite(a) || !f.size(b))
        return sign | f.infinity();
    return f.infinite(b) ? sign : pack(f, quotient(unpack(f, a), unpack(f, b)));
}
// a * c + b with one rounding. the addend comes before the multiplier when there are several nans
inline u32 fused(u32 a, u32 c, u32 b, bool subtract, bool negate = false) {
    constexpr Format f = single;
    constexpr u32 minus = 0x80000000;
    if (f.nan(a) || f.nan(b) || f.nan(c))
        return u32(notNumber(f, {a, b, c}));
    if (subtract)
        b ^= minus;
    u64 result;
    if (f.infinite(a) || f.infinite(c)) {
        const u64 first = binary(f, Multiply, a, c);
        if (f.nan(first))
            return u32(first);
        result = binary(f, Add, first, b);
    } else if (f.infinite(b))
        result = b;
    else
        result = pack(f, sum(product(unpack(f, a), unpack(f, c)), unpack(f, b)));
    return u32(f.nan(result) || !negate ? result : result ^ minus);
}

// ---- conversions
inline u32 toSingle(u64 x) {
    const u32 sign = u32(full.sign(x) >> 32);
    if (full.nan(x))
        return sign | u32(single.infinity() | single.quiet()) | (u32(x >> 29) & 0x3fffff);
    return full.infinite(x) ? sign | u32(single.infinity()) : u32(pack(single, unpack(full, x)));
}
// keeps signalling nans
inline u64 widen(u32 x) {
    const u64 sign = single.sign(x) << 32;
    if (single.size(x) >= single.infinity())
        return sign | full.infinity() | u64(x & 0x7fffff) << 29;
    return pack(full, unpack(single, x));
}
inline u64 toDouble(u32 x) {
    return single.nan(x) ? widen(x) | full.quiet() : widen(u32(single.flushed(x)));
}
// multiplier of a single operation, rounded to 25 bits
inline u64 force25(u64 x) {
    if (full.nan(x))
        return x;
    u64 half = 1ull << 27;
    const u64 size = full.size(x);
    if (!size)
        return x;
    if (!(size >> full.fraction)) {
        half >>= std::countl_zero(size) - 11;
        if (!half)
            return x;
    }
    return (x + half) & ~(2 * half - 1);
}
inline u32 topBits(u64 x) { return (u32(x >> 32) & 0xc0000000) | (u32(x >> 29) & 0x3fffffff); }
inline int exponentOf(u64 x) { return int(x >> 52 & 0x7ff); }
// of these sizes a single would be subnormal
inline bool smallSingle(u64 x) { return exponentOf(x) >= 874 && exponentOf(x) <= 896; }
// stfs: never rounds
inline u32 stored(u64 x) {
    if (!smallSingle(x))
        return topBits(x);
    return (0x80000000u | u32((x & 0xfffffffffffffull) >> 21)) >> (905 - exponentOf(x)) | u32(full.sign(x) >> 32);
}
// operand of a pair: a subnormal single stays when it is exact
inline u32 narrow(u64 x) {
    if (exponentOf(x) == 0x7ff && topBits(x) & 0x7fffff)
        return topBits(x);
    if (smallSingle(x) && !(x & ((1ull << std::min(926 - exponentOf(x), 52)) - 1)))
        return stored(x);
    return toSingle(x);
}

// ---- the operations of the helpers
inline u32 singles(int sub, u32 a, u32 b) { return u32(binary(single, sub, a, b)); }
inline u64 doubles(int sub, u64 a, u64 b) {
    return sub == Multiply ? binary(full, sub, a, b) : binary(full, sub, full.flushed(a), full.flushed(b));
}
inline u32 rounded(int sub, u64 a, u64 b) { return toSingle(doubles(sub, a, b)); }

template <class G> u64 lanes(G lane) { return u64(lane(32)) << 32 | lane(0); }
inline u32 lane(u64 pair, int shift) { return u32(pair >> shift); }
inline u64 pairs(int sub, u64 a, u64 b) {
    return lanes([&](int i) {
        return u32(binary(single, sub, single.flushed(lane(a, i)), single.flushed(lane(b, i))));
    });
}
// a lane that ends up as the smallest normal number is done again with what was flushed
inline u64 fusedPairs(u64 a, u64 c, u64 b, bool subtract) {
    return lanes([&](int i) {
        const u32 x = lane(a, i), y = lane(c, i), z = lane(b, i);
        const u32 result = fused(u32(single.flushed(x)), u32(single.flushed(y)), u32(single.flushed(z)), subtract);
        return single.size(result) == 1u << 23 ? fused(x, y, z, subtract) : result;
    });
}
inline u64 flushedPair(u64 x) {
    return lanes([&](int i) { return u32(single.flushed(lane(x, i))); });
}

// plain c++ arithmetic: signalling nans go first
inline u64 native(Format f, int sub, u64 a, u64 b) {
    if (f.nan(b) && !(b & f.quiet()) && !(f.nan(a) && !(a & f.quiet())))
        return b | f.quiet();
    return binary(f, sub, f.flushed(a), f.flushed(b));
}

// 0 = equal, -1, 1, or 2 when one is no number
inline int order(Format f, u64 a, u64 b) {
    if (f.nan(a) || f.nan(b))
        return 2;
    auto place = [&](u64 x) { return f.sign(x) ? -i64(f.size(x)) : i64(f.size(x)); };
    const i64 x = place(f.flushed(a)), y = place(f.flushed(b));
    return x < y ? -1 : x > y;
}
} // namespace guest
