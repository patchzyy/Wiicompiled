#pragma once

#include "registers.h"

namespace WiiDsp {

[[clang::always_inline]] inline bool Transfer(Core& c, u16 op) {
    const auto write = [&](unsigned reg, u16 value) {
        c.Write(reg, value);
        c.Extend(reg);
    };
    const auto postUpdate = [&](unsigned ar, unsigned mode) {
        // a load can replace the address, index or wrap register before this update.
        switch (mode) {
        case 1: c.r[ar] = c.Dec(ar); break;
        case 2: c.r[ar] = c.Inc(ar); break;
        case 3: c.r[ar] = c.Advance(ar, static_cast<s16>(c.r[4 + ar])); break;
        }
    };
    const auto statusBit = [&](u16 mask) {
        if (op & 0x0100)
            c.r[19] |= mask;
        else
            c.r[19] &= ~mask;
    };

    const unsigned reg = op & 31;
    const unsigned page = op >> 8;
    const u16 immediate = static_cast<u16>(static_cast<s8>(op));
    switch (op >> 12) {
    case 0: {
        const unsigned ar = op & 3;
        if (op < 0x0020) {
            switch (op >> 2) {
            case 0: return false;
            case 1: // dar
            case 2: // iar
                postUpdate(ar, op >> 2);
                break;
            case 3: // subarn
                c.r[ar] = c.Retreat(ar, static_cast<s16>(c.r[4 + ar]));
                break;
            default: // addarn
                c.r[ar] = c.Advance(ar, static_cast<s16>(c.r[op >> 2]));
                break;
            }
        } else if ((op & 0xffe0) == 0x0080) { // lri
            write(reg, c.Fetch());
        } else if ((op & 0xffe0) == 0x00c0) { // lr
            write(reg, c.Load(c.Fetch()));
        } else if ((op & 0xffe0) == 0x00e0) { // sr
            const u16 address = c.Fetch();
            c.Store(address, c.Read(reg));
        } else if ((op & 0xfef0) == 0x0210) { // ilrr
            write(30 + (page & 1), c.Instruction(c.r[ar]));
            postUpdate(ar, (op >> 2) & 3);
        } else if (op >= 0x0800) { // lris
            write(24 + (page & 7), immediate);
        } else {
            return false;
        }
        break;
    }
    case 1:
        if ((op & 0xfe00) == 0x1200) { // sbclr, sbset
            statusBit(static_cast<u16>(1u << (6 + (op & 7))));
        } else if (page == 0x16) { // si
            c.Store(immediate, c.Fetch());
        } else if ((op & 0xfc00) == 0x1800) { // lrr, srr
            const unsigned ar = (op >> 5) & 3;
            if (op & 0x0200)
                c.Store(c.r[ar], c.Read(reg));
            else
                write(reg, c.Load(c.r[ar]));
            postUpdate(ar, (op >> 7) & 3);
        } else if (op >= 0x1c00) { // mrr
            write((op >> 5) & 31, c.Read(reg));
        } else {
            return false;
        }
        break;
    case 2: {
        const u16 address = static_cast<u16>((c.r[18] << 8) | (op & 0xff));
        if (page < 0x28) // lrs
            write(24 + (page & 7), c.Load(address));
        else if (page < 0x2a) // srsh
            c.Store(address, c.Read(16 + (page & 1)));
        else if (page >= 0x2c) // srs
            c.Store(address, c.Read(28 + (page & 3)));
        else
            return false;
        break;
    }
    case 8:
        switch (page) {
        case 0x80: case 0x88: break; // nx
        case 0x8a: case 0x8b: statusBit(0x2000); break; // m2, m0
        case 0x8c: case 0x8d: statusBit(0x8000); break; // clr15, set15
        case 0x8e: case 0x8f: statusBit(0x4000); break; // set16, set40
        default: return false;
        }
        break;
    default:
        return false;
    }
    return true;
}

} // namespace WiiDsp
