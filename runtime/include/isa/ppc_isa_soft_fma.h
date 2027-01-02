#pragma once

#include "ppc_isa_fpenv.h"

#include <cstdint>
#include <type_traits>

namespace PpcSoftFma {

using Wide = unsigned __int128;

template <typename T>
struct Format {
    using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
    static constexpr int fraction = sizeof(T) == 4 ? 23 : 52;
    static constexpr int bias = sizeof(T) == 4 ? 127 : 1023;
    static constexpr uint64_t sign = uint64_t{1} << (sizeof(T) * 8 - 1);
    static constexpr uint64_t hidden = uint64_t{1} << fraction;
    static constexpr uint64_t infinity = sign - hidden;
    static constexpr uint64_t quiet = hidden >> 1;

    static T Value(uint64_t bits) { return __builtin_bit_cast(T, static_cast<Bits>(bits)); }
    static uint64_t Raw(T value) { return __builtin_bit_cast(Bits, value); }
};

struct Term {
    uint64_t significand;
    int exponent;
};

template <typename F>
inline Term Unpack(uint64_t magnitude)
{
    const int exponent = static_cast<int>(magnitude >> F::fraction);
    if (exponent)
        return {(magnitude & (F::hidden - 1)) | F::hidden, exponent - F::bias};
    if (!magnitude)
        return {0, -4096}; // below every nonzero product
    const int shift = __builtin_clzll(magnitude) - (63 - F::fraction);
    return {magnitude << shift, 1 - F::bias - shift};
}

template <typename UInt>
inline UInt ShiftRightSticky(UInt value, int shift)
{
    constexpr int width = sizeof(UInt) * 8;
    if (shift >= width)
        return value != 0;
    if (!shift)
        return value;
    return (value >> shift) | ((value << (width - shift)) != 0);
}

template <typename F>
inline uint64_t Round(uint64_t value, unsigned rounding, bool negative)
{
    constexpr int shift = 63 - F::fraction;
    constexpr uint64_t half = uint64_t{1} << (shift - 1);
    const uint64_t retained = value >> shift;
    const uint64_t discarded = value & (2 * half - 1);
    const bool increment = rounding == _MM_ROUND_NEAREST
        ? discarded > half || (discarded == half && (retained & 1))
        : discarded && rounding == (negative ? _MM_ROUND_DOWN : _MM_ROUND_UP);
    return retained + increment;
}

template <typename Result, bool GuestSingle>
inline Result Pack(Wide sum, int exponent, bool negative, unsigned control)
{
    using F = Format<Result>;
    const unsigned rounding = control & _MM_ROUND_MASK;
    const uint64_t sign = negative ? F::sign : 0;
    const uint64_t high = static_cast<uint64_t>(sum >> 64);
    const int shift = high ? __builtin_clzll(high) : 64 + __builtin_clzll(static_cast<uint64_t>(sum));
    sum <<= shift;
    exponent += 1 - shift;
    uint64_t value = static_cast<uint64_t>(sum >> 64) | (static_cast<uint64_t>(sum) != 0);

    if (exponent > F::bias) {
        const bool toInfinity = rounding == _MM_ROUND_NEAREST ||
                                rounding == (negative ? _MM_ROUND_DOWN : _MM_ROUND_UP);
        return F::Value(sign | (toInfinity ? F::infinity : F::infinity - 1));
    }
    constexpr int minimum = 1 - F::bias;
    if (exponent < minimum) {
        // x86 checks tininess after rounding to full precision with unrestricted
        // exponent. gekko single precision flushes even a sum that would carry.
        if ((control & kMkwFpControlFlushToZeroBits) &&
            (GuestSingle || exponent < minimum - 1 || Round<F>(value, rounding, negative) < 2 * F::hidden))
            return F::Value(sign);
        value = ShiftRightSticky(value, minimum - exponent);
        exponent = minimum;
    }
    // adding the hidden bit also carries into the exponent at a rounding boundary.
    const uint64_t scale = static_cast<uint64_t>(exponent + F::bias - 1) << F::fraction;
    return F::Value(sign | (scale + Round<F>(value, rounding, negative)));
}

template <typename Result, typename Input>
MKW_PPC_NO_INLINE inline Result Fused(Input a, Input c, Input b)
{
    using In = Format<Input>;
    using Out = Format<Result>;
    static_assert(Out::fraction <= In::fraction);
    const unsigned control = MkwGetHostFpControl();
    const uint64_t x = In::Raw(a), y = In::Raw(b), z = In::Raw(c);
    const uint64_t ax = x & ~In::sign, ay = y & ~In::sign, az = z & ~In::sign;
    const bool productNegative = ((x ^ z) & In::sign) != 0;
    const bool addendNegative = (y & In::sign) != 0;
    if (ax >= In::infinity || ay >= In::infinity || az >= In::infinity) [[unlikely]] {
        const auto signaling = [](uint64_t m) { return m > In::infinity && !(m & In::quiet); };
        if (ax > In::infinity || ay > In::infinity || az > In::infinity) {
            if (signaling(ax) || signaling(ay) || signaling(az))
                MkwSetHostFpControl(control | _MM_EXCEPT_INVALID);
            // register field order is a, b, c even though the product is a*c.
            const uint64_t nan = ax > In::infinity ? x : ay > In::infinity ? y : z;
            const uint64_t payload = (nan & (In::hidden - 1)) >> (In::fraction - Out::fraction);
            return Out::Value((nan & In::sign ? Out::sign : 0) | Out::infinity | Out::quiet | payload);
        }
        const bool infiniteProduct = ax == In::infinity || az == In::infinity;
        if (infiniteProduct && (!ax || !az || (ay == In::infinity && productNegative != addendNegative))) {
            MkwSetHostFpControl(control | _MM_EXCEPT_INVALID);
            return Out::Value(Out::infinity | Out::quiet);
        }
        const bool negative = infiniteProduct ? productNegative : addendNegative;
        return Out::Value(Out::infinity | (negative ? Out::sign : 0));
    }

    const Term left = Unpack<In>(ax), right = Unpack<In>(az), addend = Unpack<In>(ay);
    Wide product = static_cast<Wide>(left.significand) * right.significand;
    const int carry = static_cast<int>(product >> (2 * In::fraction + 1));
    const int productExponent = left.exponent + right.exponent + carry;
    // bit 126 leaves room for a carry and at least 21 low bits below the
    // exact product. cancellation of close terms therefore loses no bits.
    product <<= 126 - 2 * In::fraction - carry;
    Wide offset = static_cast<Wide>(addend.significand) << (126 - In::fraction);
    const int exponent = productExponent > addend.exponent ? productExponent : addend.exponent;
    if (productExponent < exponent)
        product = ShiftRightSticky(product, exponent - productExponent);
    else if (addend.exponent < exponent)
        offset = ShiftRightSticky(offset, exponent - addend.exponent);

    const bool subtract = productNegative != addendNegative;
    const bool productLarger = product >= offset;
    const Wide sum = subtract ? (productLarger ? product - offset : offset - product) : product + offset;
    if (!sum) {
        const bool negative = subtract ? (control & _MM_ROUND_MASK) == _MM_ROUND_DOWN : productNegative;
        return Out::Value(negative ? Out::sign : 0);
    }
    return Pack<Result, !std::is_same_v<Input, Result>>(
        sum, exponent, productLarger ? productNegative : addendNegative, control);
}

} // namespace PpcSoftFma
