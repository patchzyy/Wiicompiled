#pragma once

#include "gx_stream_common.h"

namespace GxCpDecode {

inline uint8_t CanonicalReg(uint8_t reg) {
    if (reg >= 0x30 && reg < 0x70) return reg & 0xf0u;
    if (reg >= 0x70 && reg < 0xa0) return reg & 0xf7u;
    return reg;
}

// numeric formats 4 through 7 all load floats. color format 5 is rgba8.
inline uint32_t NormalizeVat(uint8_t reg, uint32_t value) {
    uint32_t floatBits;
    switch (reg & 0xf0u) {
    case 0x70: floatBits = (1u << 3) | (1u << 12) | (1u << 24); break;
    case 0x80: floatBits = (1u << 3) | (1u << 12) | (1u << 21) | (1u << 30); break;
    case 0x90: floatBits = (1u << 8) | (1u << 17) | (1u << 26); break;
    default: return value;
    }
    floatBits &= value;
    return value & ~((floatBits >> 1) | (floatBits >> 2));
}

inline GXAttrType AttrType2(uint32_t bits) {
    return static_cast<GXAttrType>(bits & 0x3u);
}

inline bool SameVtxAttrFmt(const VtxAttrFmt& lhs, const VtxAttrFmt& rhs) {
    return lhs.cnt == rhs.cnt && lhs.type == rhs.type && lhs.frac == rhs.frac;
}

// The VCD/VAT decoders write the descriptor or format table they are given and return whether it
// changed, so the GX worker's g_hleGxState and the game thread's copy of it (gx_vtx_shadow.h)
// decode identically.
inline bool VcdLo(GXAttrType (&desc)[26], uint32_t value) {
    bool changed = false;
    const auto assign = [&changed](GXAttrType& dst, GXAttrType next) {
        changed |= dst != next;
        dst = next;
    };
    for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7MTXIDX; ++i) {
        assign(desc[i], (value & (1u << i)) ? GX_DIRECT : GX_NONE);
    }
    assign(desc[GX_VA_POS], AttrType2(value >> 9));
    assign(desc[GX_VA_NRM], AttrType2(value >> 11));
    assign(desc[GX_VA_CLR0], AttrType2(value >> 13));
    assign(desc[GX_VA_CLR1], AttrType2(value >> 15));
    assign(desc[GX_VA_NBT], GX_NONE);
    return changed;
}

inline bool VcdHi(GXAttrType (&desc)[26], uint32_t value) {
    bool changed = false;
    for (int tex = 0; tex < 8; ++tex) {
        auto& dst = desc[GX_VA_TEX0 + tex];
        const auto next = AttrType2(value >> (tex * 2));
        changed |= dst != next;
        dst = next;
    }
    return changed;
}

inline bool VatA(VtxAttrFmt (&attrs)[26], uint32_t value) {
    const VtxAttrFmt oldPos = attrs[GX_VA_POS];
    const VtxAttrFmt oldNrm = attrs[GX_VA_NRM];
    const VtxAttrFmt oldClr0 = attrs[GX_VA_CLR0];
    const VtxAttrFmt oldClr1 = attrs[GX_VA_CLR1];
    const VtxAttrFmt oldTex0 = attrs[GX_VA_TEX0];
    auto& pos = attrs[GX_VA_POS];
    pos.cnt = ((value >> 0) & 1u) ? GX_POS_XYZ : GX_POS_XY;
    pos.type = static_cast<GXCompType>((value >> 1) & 7u);
    pos.frac = static_cast<u8>((value >> 4) & 0x1fu);

    auto& nrm = attrs[GX_VA_NRM];
    nrm.type = static_cast<GXCompType>((value >> 10) & 7u);
    nrm.cnt = (value & (1u << 9)) == 0 ? GX_NRM_XYZ
        : (value & (1u << 31)) ? GX_NRM_NBT3 : GX_NRM_NBT;
    nrm.frac = GxStream::NormalFracBits(nrm.type);

    auto& clr0 = attrs[GX_VA_CLR0];
    clr0.cnt = ((value >> 13) & 1u) ? GX_CLR_RGBA : GX_CLR_RGB;
    clr0.type = static_cast<GXCompType>((value >> 14) & 7u);
    clr0.frac = 0;

    auto& clr1 = attrs[GX_VA_CLR1];
    clr1.cnt = ((value >> 17) & 1u) ? GX_CLR_RGBA : GX_CLR_RGB;
    clr1.type = static_cast<GXCompType>((value >> 18) & 7u);
    clr1.frac = 0;

    auto& tex0 = attrs[GX_VA_TEX0];
    tex0.cnt = ((value >> 21) & 1u) ? GX_TEX_ST : GX_TEX_S;
    tex0.type = static_cast<GXCompType>((value >> 22) & 7u);
    tex0.frac = static_cast<u8>((value >> 25) & 0x1fu);
    return !SameVtxAttrFmt(oldPos, pos) || !SameVtxAttrFmt(oldNrm, nrm) ||
           !SameVtxAttrFmt(oldClr0, clr0) || !SameVtxAttrFmt(oldClr1, clr1) ||
           !SameVtxAttrFmt(oldTex0, tex0);
}

inline bool VatB(VtxAttrFmt (&attrs)[26], uint32_t value) {
    VtxAttrFmt before[4];
    for (int tex = 1; tex <= 4; ++tex) before[tex - 1] = attrs[GX_VA_TEX0 + tex];
    for (int tex = 1; tex <= 4; ++tex) {
        const int shift = (tex - 1) * 9;
        auto& attr = attrs[GX_VA_TEX0 + tex];
        attr.cnt = ((value >> shift) & 1u) ? GX_TEX_ST : GX_TEX_S;
        attr.type = static_cast<GXCompType>((value >> (shift + 1)) & 7u);
        if (tex != 4) {
            attr.frac = static_cast<u8>((value >> (shift + 4)) & 0x1fu);
        }
    }
    bool changed = false;
    for (int tex = 1; tex <= 4; ++tex) changed |= !SameVtxAttrFmt(before[tex - 1], attrs[GX_VA_TEX0 + tex]);
    return changed;
}

inline bool VatC(VtxAttrFmt (&attrs)[26], uint32_t value) {
    VtxAttrFmt before[4];
    for (int tex = 4; tex <= 7; ++tex) before[tex - 4] = attrs[GX_VA_TEX0 + tex];
    attrs[GX_VA_TEX4].frac = static_cast<u8>(value & 0x1fu);
    for (int tex = 5; tex <= 7; ++tex) {
        const int shift = 5 + (tex - 5) * 9;
        auto& attr = attrs[GX_VA_TEX0 + tex];
        attr.cnt = ((value >> shift) & 1u) ? GX_TEX_ST : GX_TEX_S;
        attr.type = static_cast<GXCompType>((value >> (shift + 1)) & 7u);
        attr.frac = static_cast<u8>((value >> (shift + 4)) & 0x1fu);
    }
    bool changed = false;
    for (int tex = 4; tex <= 7; ++tex) changed |= !SameVtxAttrFmt(before[tex - 4], attrs[GX_VA_TEX0 + tex]);
    return changed;
}

inline bool IsVtxTableCpReg(uint8_t reg) { return reg >= 0x50 && reg < 0xa0; }

// Applies a CP load of a vertex descriptor or attribute format register; true when the tables
// changed.
inline bool ApplyVtxTableCpReg(GXAttrType (&desc)[26], VtxAttrFmt (&fmts)[8][26], uint8_t reg,
                               uint32_t value) {
    reg = CanonicalReg(reg);
    if (reg == 0x50) {
        return VcdLo(desc, value);
    }
    if (reg == 0x60) {
        return VcdHi(desc, value);
    }
    if (reg >= 0x70 && reg <= 0x77) {
        return VatA(fmts[reg - 0x70], NormalizeVat(reg, value));
    }
    if (reg >= 0x80 && reg <= 0x87) {
        return VatB(fmts[reg - 0x80], NormalizeVat(reg, value));
    }
    if (reg >= 0x90 && reg <= 0x97) {
        return VatC(fmts[reg - 0x90], NormalizeVat(reg, value));
    }
    return false;
}

// scans and cache replays only update the hle vertex tables.
inline void ApplyCpRegWrite(uint8_t reg, uint32_t value) {
    if (IsVtxTableCpReg(reg)) {
        if (ApplyVtxTableCpReg(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt, reg, value)) {
            g_hleGxState.InvalidateVtxLayoutHash();
        }
        return;
    }
    if (reg >= 0xA0 && reg <= 0xAF) {
        const int attr = (reg - 0xA0) + GX_VA_POS;
        if (attr >= 0 && attr < 26) {
            const uint32_t base = DecodeCpArrayBaseGuestAddress(value);
            if (attr == GX_POS_MTX_ARRAY && base != g_hleGxState.vtxArray[attr].base) {
                g_hleGxState.matrixObject = 0;
                GXSetPosMtxArrayObject(0);
            }
            g_hleGxState.vtxArray[attr].base = base;
        }
        return;
    }
    if (reg >= 0xB0 && reg <= 0xBF) {
        const int attr = (reg - 0xB0) + GX_VA_POS;
        if (attr >= 0 && attr < 26) {
            g_hleGxState.vtxArray[attr].stride = static_cast<uint8_t>(value);
        }
        return;
    }
}

inline void ExecuteCpPacket(const uint8_t* packet) {
    const uint8_t reg = CanonicalReg(packet[1]);
    if (reg == 0x30 || reg == 0x40) {
        // matrix indices are consumed by aurora, not the vertex layout decoder.
        const uint8_t command[]{packet[0], reg, packet[2], packet[3], packet[4], packet[5]};
        GXCallDisplayList(command, sizeof(command));
        GXMarkFrameWork();
        return;
    }
    ApplyCpRegWrite(reg, GxStream::ReadBE32(packet + 2));
}

} // namespace GxCpDecode
