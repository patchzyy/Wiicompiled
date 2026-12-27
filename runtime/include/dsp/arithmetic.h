#pragma once

#include "registers.h"

namespace WiiDsp {
namespace ArithmeticOps {

constexpr unsigned kAxLow = 0x18;
constexpr unsigned kAxHigh = 0x1a;
constexpr unsigned kAccMid = 0x1e;

// 16-bit operands line up with the middle accumulator word
constexpr s64 AtMid(s16 value) { return s64{value} * 0x10000; }

inline void Add(Core& c, unsigned d, s64 value) {
    const s64 before = c.Acc(d);
    c.SetAcc(d, before + value);
    c.AddFlags(before, value, c.Acc(d));
}

inline void Subtract(Core& c, unsigned d, s64 value) {
    const s64 before = c.Acc(d);
    c.SetAcc(d, before - value);
    c.SubFlags(before, value, c.Acc(d));
}

inline void Compare(Core& c, unsigned d, s64 value) {
    const s64 before = c.Acc(d);
    const s64 result = static_cast<s64>(static_cast<u64>(before - value) << 24) >> 24;
    c.SubFlags(before, value, result);
}

inline void Set(Core& c, unsigned d, s64 value) {
    c.SetAcc(d, value);
    c.Flags(c.Acc(d));
}

// only the middle word changes, but the over32 flag looks at the whole accumulator
inline void SetMid(Core& c, unsigned d, u16 value) {
    c.r[kAccMid + d] = value;
    const s64 acc = c.Acc(d);
    c.Flags16(value, false, false, acc != static_cast<s32>(acc));
}

// 7-bit signed count, except that -64 means no shift
constexpr int ShiftCount(u16 value) {
    const int count = value & 0x3f;
    return count != 0 && (value & 0x40) ? count - 64 : count;
}

// positive counts go left, negative counts go right
inline void Shift(Core& c, unsigned d, int count, bool logical) {
    s64 value = c.Acc(d);
    if (count >= 0) {
        value = static_cast<s64>(static_cast<u64>(value) << count);
    } else {
        if (logical)
            value &= 0xffffffffffLL;
        value >>= -count;
    }
    Set(c, d, value);
}

// halfway cases round to an even middle word. flags see the carry past bit 39
inline void RoundLow(Core& c, unsigned d) {
    const s64 acc = c.Acc(d);
    const s64 value = (acc + 0x7fff + ((acc >> 16) & 1)) & ~s64{0xffff};
    c.SetAcc(d, value);
    c.Flags(value);
}

[[clang::always_inline]] inline bool Immediate(Core& c, u16 op) {
    const unsigned d = (op >> 8) & 1;
    const u16 mid = c.r[kAccMid + d];
    switch (op & 0xfe00) {
    case 0x0400: Add(c, d, AtMid(static_cast<s8>(op))); return true;     // addis
    case 0x0600: Compare(c, d, AtMid(static_cast<s8>(op))); return true; // cmpis
    case 0x0200: break;
    default: return false;
    }

    switch (op & 0xff) {
    case 0x00: Add(c, d, AtMid(static_cast<s16>(c.Fetch()))); return true;     // addi
    case 0x20: SetMid(c, d, mid ^ c.Fetch()); return true;                     // xori
    case 0x40: SetMid(c, d, mid & c.Fetch()); return true;                     // andi
    case 0x60: SetMid(c, d, mid | c.Fetch()); return true;                     // ori
    case 0x80: Compare(c, d, AtMid(static_cast<s16>(c.Fetch()))); return true; // cmpi
    case 0xa0: c.Logic((mid & c.Fetch()) == 0); return true;                   // andf
    case 0xc0: c.Logic((~mid & c.Fetch()) == 0); return true;                  // andcf
    case 0xca: // lsrn
    case 0xcb: // asrn
        // these only exist for ac0, and count in the opposite direction to the other shifts
        if (d != 0)
            return false;
        Shift(c, 0, -ShiftCount(c.r[kAccMid + 1]), !(op & 1));
        return true;
    default: return false;
    }
}

[[clang::always_inline]] inline bool LogicOrShift(Core& c, u16 op) {
    const unsigned d = (op >> 8) & 1;
    const bool second = op & 0x200;
    const u16 mid = c.r[kAccMid + d];
    const u16 other = c.r[kAccMid + (d ^ 1)];
    const u16 axh = c.r[kAxHigh + second];
    switch (op & 0xfc80) {
    case 0x3000: SetMid(c, d, mid ^ axh); return true;                                     // xorr
    case 0x3400: SetMid(c, d, mid & axh); return true;                                     // andr
    case 0x3800: SetMid(c, d, mid | axh); return true;                                     // orr
    case 0x3c00: SetMid(c, d, second ? mid | other : mid & other); return true;            // orc, andc
    case 0x3080: SetMid(c, d, mid ^ (second ? u16{0xffff} : other)); return true;          // not, xorc
    case 0x3480: Shift(c, d, ShiftCount(axh), true); return true;                          // lsrnrx
    case 0x3880: Shift(c, d, ShiftCount(axh), false); return true;                         // asrnrx
    case 0x3c80: Shift(c, d, ShiftCount(other), !second); return true;                     // asrnr, lsrnr
    default: return false;
    }
}

// add, subtract and move share the same operand encoding
[[clang::always_inline]] inline s64 Operand(const Core& c, u16 op) {
    if (!(op & 0x800))
        return AtMid(static_cast<s16>(c.r[kAxLow + ((op >> 9) & 3)]));
    if (!(op & 0x400))
        return c.Ax((op >> 9) & 1);
    if (!(op & 0x200))
        return c.Acc(((op >> 8) & 1) ^ 1);
    return c.Product();
}

[[clang::always_inline]] inline bool Step(Core& c, u16 op) {
    const unsigned d = (op >> 8) & 1;
    switch (op & 0xfe00) {
    case 0x7000:
    case 0x7200: Add(c, d, c.r[kAxLow + ((op >> 9) & 1)]); return true; // addaxl, unsigned
    case 0x7400: Add(c, d, 0x10000); return true;                       // incm
    case 0x7600: Add(c, d, 1); return true;                             // inc
    case 0x7800: Subtract(c, d, 0x10000); return true;                  // decm
    case 0x7a00: Subtract(c, d, 1); return true;                        // dec
    case 0x7c00: { // neg
        const s64 before = c.Acc(d);
        c.SetAcc(d, -before);
        c.SubFlags(0, before, c.Acc(d));
        return true;
    }
    default: return false;
    }
}

// 8000 to dfff keep the accumulator in bit 11
[[clang::always_inline]] inline bool Single(Core& c, u16 op) {
    const unsigned d = (op >> 11) & 1;
    if ((op & 0x700) == 0x100) {
        switch (op >> 12) {
        case 0x8: Set(c, d, 0); return true;               // clr
        case 0x9: Shift(c, d, -16, false); return true;    // asr16
        case 0xa: { // abs
            const s64 value = c.Acc(d);
            Set(c, d, value < 0 ? -value : value);
            return true;
        }
        case 0xb: c.Flags(c.Acc(d)); return true;          // tst
        case 0xc:
        case 0xd: // cmpaxh
            Compare(c, d, AtMid(static_cast<s16>(c.r[kAxHigh + ((op >> 12) & 1)])));
            return true;
        default: return false;
        }
    }
    if ((op & 0xff00) == 0x8200) { // cmp
        Compare(c, 0, c.Acc(1));
        return true;
    }
    if ((op & 0xfe00) == 0x8600) { // tstaxh
        c.Flags16(c.r[kAxHigh + ((op >> 8) & 1)]);
        return true;
    }
    return false;
}

} // namespace ArithmeticOps

[[clang::always_inline]] inline bool Arithmetic(Core& c, u16 op) {
    const unsigned d = (op >> 8) & 1;
    switch (op >> 12) {
    case 0x0: return ArithmeticOps::Immediate(c, op);
    case 0x1: // lsl, lsr, asl, asr
        if ((op & 0xfe00) != 0x1400)
            return false;
        ArithmeticOps::Shift(c, d, ArithmeticOps::ShiftCount(op), !(op & 0x80));
        return true;
    case 0x3: return ArithmeticOps::LogicOrShift(c, op);
    case 0x4: ArithmeticOps::Add(c, d, ArithmeticOps::Operand(c, op)); return true;      // addr, addax, add, addp
    case 0x5: ArithmeticOps::Subtract(c, d, ArithmeticOps::Operand(c, op)); return true; // subr, subax, sub, subp
    case 0x6: // movr, movax, mov. movp belongs to the multiplier
        if ((op & 0xfe00) == 0x6e00)
            return false;
        ArithmeticOps::Set(c, d, ArithmeticOps::Operand(c, op));
        return true;
    case 0x7: return ArithmeticOps::Step(c, op);
    case 0x8:
    case 0x9:
    case 0xa:
    case 0xb:
    case 0xc:
    case 0xd: return ArithmeticOps::Single(c, op);
    case 0xf:
        switch (op & 0xfe00) {
        case 0xf000: ArithmeticOps::Shift(c, d, 16, true); return true;  // lsl16
        case 0xf400: ArithmeticOps::Shift(c, d, -16, true); return true; // lsr16
        case 0xfc00: ArithmeticOps::RoundLow(c, d); return true;         // clrl
        default: return false;
        }
    default: return false;
    }
}

} // namespace WiiDsp
