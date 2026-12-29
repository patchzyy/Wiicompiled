// gx_indirect.cpp - Indirect Texture / Bump Mapping
#include "gx_internal.h"
#include <dolphin/gd/GDGeometry.h>
#include <dolphin/gd/GDIndirect.h>

void GxMarkTevBpSent();

// ============================================================================
// Indirect Texture Stages
// ============================================================================

extern "C" void GX__SetNumIndStages(uint32_t n) {
    GX_DEFER_CALL(GX__SetNumIndStages, n); GXSetNumIndStages((u8)n); }
PPC_NATIVE_OVERRIDE_VOID(GXSetNumIndStages, GX__SetNumIndStages, (uint32_t n), (n));

extern "C" void GX__SetIndTexOrder(uint32_t s, uint32_t c, uint32_t m) {
    GX_DEFER_CALL(GX__SetIndTexOrder, s, c, m);
    GXSetIndTexOrder((GXIndTexStageID)s, (GXTexCoordID)(c==0xFFu?0:c), (GXTexMapID)(m==0xFFu?0:m));
}
PPC_NATIVE_OVERRIDE_VOID(GXSetIndTexOrder, GX__SetIndTexOrder, (uint32_t s, uint32_t c, uint32_t m), (s, c, m));

extern "C" void GX__SetIndTexCoordScale(uint32_t s, uint32_t ss, uint32_t ts) {
    GX_DEFER_CALL(GX__SetIndTexCoordScale, s, ss, ts);
    GXSetIndTexCoordScale((GXIndTexStageID)s, (GXIndTexScale)ss, (GXIndTexScale)ts);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetIndTexCoordScale, GX__SetIndTexCoordScale, (uint32_t s, uint32_t ss, uint32_t ts), (s, ss, ts));

extern "C" void GX__SetIndTexMtx(uint32_t id, uint32_t ma, uint32_t se) {
    // s and t selectors share the three matrix slots. the sdk defaults to slot zero.
    const uint32_t slot = id <= GX_ITM_T2 && (id & 3) ? (id & 3) - 1 : 0;
    std::array<float, 6> mtx;
    for (uint32_t i = 0; i < mtx.size(); ++i) mtx[i] = Memory::ReadFloat32(ma + i * 4);
    GxMarkTevBpSent();
    if (IsDisplayListActive()) {
        const auto coefficient = [](float value) {
            return PpcBitCastToU64Inline(PpcFctiwInline(value * 1024.0, 1)) & 0x7ffu;
        };
        for (uint32_t col = 0; col < 3; ++col) {
            const uint32_t scale = ((se + 17) >> (2 * col)) & 3;
            const uint32_t reg = GX_BP_REG_INDMTX0A + 3 * slot + col;
            WriteDisplayListData(GX_CMD_LOAD_BP_REG, 1);
            WriteDisplayListData(BP_IND_MTX(coefficient(mtx[col]), coefficient(mtx[col + 3]), scale, reg), 4);
        }
        return;
    }
    GxWorker::Run([slot, se, mtx] {
        GXSetIndTexMtx(static_cast<GXIndTexMtxID>(GX_ITM_0 + slot), mtx.data(), static_cast<s8>(se));
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetIndTexMtx, GX__SetIndTexMtx, (uint32_t id, uint32_t ma, uint32_t se), (id, ma, se));

// ============================================================================
// TEV Indirect Texture Control
// ============================================================================

extern "C" void GX__SetTevIndirect(uint32_t ts, uint32_t is, uint32_t f, uint32_t bs, uint32_t ms, uint32_t ws, uint32_t wt, uint32_t ap, uint32_t il, uint32_t as) {
    if (ts >= GX_MAX_TEVSTAGE) return;
    GxMarkTevBpSent();
    if (IsDisplayListActive()) {
        WriteDisplayListData(GX_CMD_LOAD_BP_REG, 1);
        WriteDisplayListData(BP_TEV_INDIRECT(is & 3, f & 3, bs & 7, as & 3, ms & 15, ws & 7, wt & 7,
                                             il & 1, ap & 1, GX_BP_REG_INDTEVSTAGE0 + ts), 4);
        return;
    }
    GxWorker::Run([=] {
        GXSetTevIndirect((GXTevStageID)ts, (GXIndTexStageID)(is & 3), (GXIndTexFormat)(f & 3),
            (GXIndTexBiasSel)(bs & 7), (GXIndTexMtxID)(ms & 15), (GXIndTexWrap)(ws & 7), (GXIndTexWrap)(wt & 7),
            (GXBool)(ap & 1), (GXBool)(il & 1), (GXIndTexAlphaSel)(as & 3));
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetTevIndirect, GX__SetTevIndirect, (uint32_t ts, uint32_t is, uint32_t f, uint32_t bs, uint32_t ms, uint32_t ws, uint32_t wt, uint32_t ap, uint32_t il, uint32_t as), (ts, is, f, bs, ms, ws, wt, ap, il, as));

extern "C" void GX__SetTevDirect(uint32_t s) {
    GX__SetTevIndirect(s, GX_INDTEXSTAGE0, GX_ITF_8, GX_ITB_NONE, GX_ITM_OFF, GX_ITW_OFF, GX_ITW_OFF, 0, 0, GX_ITBA_OFF);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetTevDirect, GX__SetTevDirect, (uint32_t s), (s));

extern "C" void GX__SetTevIndWarp(uint32_t ts, uint32_t is, uint32_t so, uint32_t rm, uint32_t ms) {
    const auto wrap = rm ? GX_ITW_0 : GX_ITW_OFF;
    GX__SetTevIndirect(ts, is, GX_ITF_8, so ? GX_ITB_STU : GX_ITB_NONE, ms, wrap, wrap, 0, 0, GX_ITBA_OFF);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetTevIndWarp, GX__SetTevIndWarp, (uint32_t ts, uint32_t is, uint32_t so, uint32_t rm, uint32_t ms), (ts, is, so, rm, ms));
