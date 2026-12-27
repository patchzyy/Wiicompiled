#pragma once

#include "registers.h"

namespace WiiDsp {

[[clang::always_inline]] inline bool Multiply(Core& c, u16 op) {
    constexpr unsigned sr = 19, axl = 24, axh = 26, acm = 30;
    const unsigned code = op >> 8;
    const unsigned d = code & 1;
    const unsigned s = (code >> 1) & 1;
    const auto word = [&](unsigned reg) { return static_cast<s16>(c.r[reg]); };
    const auto multiply = [&](s64 a, s64 b) {
        return a * b * ((c.r[sr] & 0x2000) ? 1 : 2);
    };
    const auto moveProduct = [&](s64 value) {
        c.SetAcc(d, value);
        c.Flags(value);
        return true;
    };
    const auto accumulate = [&](s64 product) {
        c.SetProduct(c.Product() + ((code & 4) ? -product : product));
        return true;
    };

    switch (code) {
    case 0x83:
        c.SetProduct(multiply(word(axh), word(axh)));
        return true;
    case 0x84:
        // clrp leaves two nonzero middle words that cancel with the high byte.
        c.r[20] = 0;
        c.r[21] = 0xfff0;
        c.r[22] = 0x00ff;
        c.r[23] = 0x0010;
        return true;
    case 0x85:
        c.Flags(c.Product());
        return true;
    }

    switch (code & 0xfe) {
    case 0x6e:
        return moveProduct(c.Product());
    case 0x7e:
        return moveProduct(-c.Product());
    case 0xfe:
        return moveProduct(c.RoundedProduct());
    case 0xf8:
    case 0xfa: {
        const s64 old = c.Product();
        c.SetAcc(d, c.RoundedProduct() + (c.Ax(s) & ~0xffff));
        const s64 result = c.Acc(d);
        c.Flags(result, static_cast<u64>(old) > static_cast<u64>(result));
        return true;
    }
    case 0xf2:
    case 0xf6:
        return accumulate(multiply(word(axl + d), word(axh + d)));
    }

    if ((code & 0xf0) == 0xe0) {
        if (code & 8)
            return accumulate(multiply(word(acm + s), word(axh + d)));
        return accumulate(multiply(word(axl + 2 * s), word(axl + 1 + 2 * d)));
    }

    if (code < 0x90 || code >= 0xe0 || (code & 7) == 1)
        return false;

    const unsigned x = (code >> 4) & 1;
    const unsigned y = (code >> 3) & 1;
    s64 product;
    if (code < 0xa0) {
        product = multiply(word(axl + y), word(axh + y));
    } else if (code < 0xc0) {
        // only mulx can read low halves as unsigned.
        const bool unsignedLow = (c.r[sr] & 0x8000) != 0;
        const s64 a = unsignedLow && !x ? c.r[axl] : word(axl + 2 * x);
        const s64 b = unsignedLow && !y ? c.r[axl + 1] : word(axl + 1 + 2 * y);
        product = multiply(a, b);
    } else {
        product = multiply(word(acm + x), word(axh + y));
    }

    // the accumulator uses the previous product, even when it also supplies a factor.
    switch (code & 6) {
    case 2:
        c.SetAcc(d, c.RoundedProduct());
        break;
    case 4:
        c.SetAcc(d, c.Acc(d) + c.Product());
        break;
    case 6:
        c.SetAcc(d, c.Product());
        break;
    }
    if (code & 6)
        c.Flags(c.Acc(d));
    c.SetProduct(product);
    return true;
}

}
