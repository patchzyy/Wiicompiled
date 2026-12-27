#pragma once

#include "core.h"

namespace WiiDsp {
namespace RegisterDetail {

enum Status : u16 {
    Carry = 0x01,
    Overflow = 0x02,
    Zero = 0x04,
    Sign = 0x08,
    Over32 = 0x10,
    TopEqual = 0x20,
    LogicZero = 0x40,
    Sticky = 0x80,
    Mode40 = 0x4000,
};

inline s64 Join40(u16 high, u16 middle, u16 low) {
    return s64(s8(high)) * 0x1'0000'0000LL + (u32(middle) << 16) + low;
}

inline u16 Indexed(u32 address, u32 wrap, s32 operand, bool carryIn) {
    // subtraction feeds the complemented index and a carry into the address adder.
    const s32 step = operand + carryIn;
    const u32 next = address + u32(step);
    const u32 carries = (address ^ u32(operand) ^ next) & (2 * (wrap | 1));
    const u32 length = wrap + 1;
    // subtracting -32768 still uses the backward wrap rule.
    if (operand >= 0 && step <= 0x7fff)
        return u16(carries > wrap ? next - length : next);

    const u32 wrapped = next + length;
    return u16(((wrapped ^ next) & carries) > wrap ? next : wrapped);
}

inline u16 Comparison(s64 value, u16 word, bool carry, bool overflow, bool over32) {
    const bool equal = ((word ^ (word >> 1)) & 0x4000) == 0;
    return (carry ? Carry : 0) | (overflow ? Overflow | Sticky : 0) |
           (value == 0 ? Zero : 0) | (value < 0 ? Sign : 0) |
           (over32 ? Over32 : 0) | (equal ? TopEqual : 0);
}

}

inline u16 Core::Read(unsigned reg) {
    reg &= 31;
    if (reg >= 12 && reg < 16) return Pop(reg - 12);
    if (reg >= 30 && (r[19] & RegisterDetail::Mode40)) {
        const s64 value = Acc(reg - 30);
        if (value != s32(value)) return value < 0 ? 0x8000 : 0x7fff;
    }
    return r[reg];
}

inline void Core::Write(unsigned reg, u16 val) {
    reg &= 31;
    if (reg >= 12 && reg < 16) {
        Push(reg - 12, val);
        return;
    }
    if (reg == 16 || reg == 17) val = u16(s8(val));
    if (reg == 18 || reg == 22) val = u8(val);
    if (reg == 19) val &= 0xfeff;
    r[reg] = val;
}

inline void Core::Extend(unsigned reg) {
    if ((reg == 30 || reg == 31) && (r[19] & RegisterDetail::Mode40))
        SetAcc(reg - 30, s64(s16(r[reg])) * 0x10000);
}

inline s64 Core::Acc(unsigned i) const {
    return RegisterDetail::Join40(r[16 + i], r[30 + i], r[28 + i]);
}

inline void Core::SetAcc(unsigned i, s64 value) {
    r[28 + i] = u16(value);
    r[30 + i] = u16(value >> 16);
    r[16 + i] = u16(s8(value >> 32));
}

inline s32 Core::Ax(unsigned i) const {
    return s32((u32(r[26 + i]) << 16) | r[24 + i]);
}

inline s64 Core::Product() const {
    return RegisterDetail::Join40(r[22], r[21], r[20]) + (s64(r[23]) << 16);
}

inline s64 Core::RoundedProduct() const {
    const s64 value = Product();
    // ties round to an even middle word.
    const s64 bias = 0x7fff + ((value >> 16) & 1);
    return (value + bias) & ~s64(0xffff);
}

inline void Core::SetProduct(s64 value) {
    r[20] = u16(value);
    r[21] = u16(value >> 16);
    r[22] = u8(value >> 32);
    r[23] = 0;
}

inline u16 Core::Advance(unsigned ar, s16 delta) const {
    return RegisterDetail::Indexed(r[ar], r[8 + ar], delta, false);
}

inline u16 Core::Retreat(unsigned ar, s16 delta) const {
    return RegisterDetail::Indexed(r[ar], r[8 + ar], ~s32(delta), true);
}

inline u16 Core::Inc(unsigned ar) const {
    const u32 address = r[ar], wrap = r[8 + ar];
    const u32 changed = address ^ (address + 1);
    return u16(changed > 2 * (wrap | 1) ? address - wrap : address + 1);
}

inline u16 Core::Dec(unsigned ar) const {
    const u32 address = r[ar], wrap = r[8 + ar];
    const u32 changed = address ^ (address + wrap);
    return u16((changed & (2 * (wrap | 1))) > wrap ? address - 1 : address + wrap);
}

inline bool Core::Condition(unsigned cc) const {
    using namespace RegisterDetail;
    const u16 sr = r[19];
    const bool less = bool(sr & Sign) != bool(sr & Overflow);
    const bool zero = sr & Zero;
    const bool odd = cc & 1;
    switch ((cc >> 1) & 7) {
    case 0: return odd == less;
    case 1: return odd == (less || zero);
    case 2: return odd == zero;
    case 3: return odd == bool(sr & Carry);
    case 4: return odd == bool(sr & Over32);
    case 5: return odd == (zero || !(sr & (Over32 | TopEqual)));
    case 6: return odd == bool(sr & LogicZero);
    default: return odd || (sr & Overflow);
    }
}

inline void Core::Flags(s64 value, bool carry, bool overflow) {
    const bool over32 = value != s32(value);
    const u16 flags = RegisterDetail::Comparison(value, u16(value >> 16), carry, overflow, over32);
    r[19] = (r[19] & 0xffc0) | flags;
}

inline void Core::Flags16(u16 value, bool carry, bool overflow, bool over32) {
    const u16 flags = RegisterDetail::Comparison(s16(value), value, carry, overflow, over32);
    r[19] = (r[19] & 0xffc0) | flags;
}

inline void Core::Logic(bool zero) {
    if (zero) r[19] |= RegisterDetail::LogicZero;
    else r[19] &= ~RegisterDetail::LogicZero;
}

inline void Core::AddFlags(s64 a, s64 b, s64 result) {
    const bool overflow = (a < 0) == (b < 0) && (a < 0) != (result < 0);
    Flags(result, u64(result) < u64(a), overflow);
}

inline void Core::SubFlags(s64 a, s64 b, s64 result) {
    const bool overflow = (a < 0) == (b > 0) && (a < 0) != (result < 0);
    Flags(result, u64(result) <= u64(a), overflow);
}

}
