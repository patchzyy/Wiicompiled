// gx_indirect.cpp - Indirect Texture / Bump Mapping
#include "gx_internal.h"

// ============================================================================
// Indirect Texture Stages
// ============================================================================

extern "C" void GX__SetNumIndStages(uint32_t n) {
    GX_DEFER_CALL(GX__SetNumIndStages, n); GXSetNumIndStages((u8)n); }
PPC_NATIVE_OVERRIDE_VOID(GX::SetNumIndStages, GX__SetNumIndStages, (uint32_t n), (n));

extern "C" void GX__SetIndTexOrder(uint32_t s, uint32_t c, uint32_t m) {
    GX_DEFER_CALL(GX__SetIndTexOrder, s, c, m);
    GXSetIndTexOrder((GXIndTexStageID)s, (GXTexCoordID)(c==0xFFu?0:c), (GXTexMapID)(m==0xFFu?0:m));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetIndTexOrder, GX__SetIndTexOrder, (uint32_t s, uint32_t c, uint32_t m), (s, c, m));

extern "C" void GX__SetIndTexCoordScale(uint32_t s, uint32_t ss, uint32_t ts) {
    GX_DEFER_CALL(GX__SetIndTexCoordScale, s, ss, ts);
    GXSetIndTexCoordScale((GXIndTexStageID)s, (GXIndTexScale)ss, (GXIndTexScale)ts);
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetIndTexCoordScale, GX__SetIndTexCoordScale, (uint32_t s, uint32_t ss, uint32_t ts), (s, ss, ts));

extern "C" void GX__SetIndTexMtx(uint32_t id, uint32_t ma, uint32_t se) {
    float m[6]; for(int i=0; i<6; ++i) m[i]=Memory::ReadFloat32(ma+i*4);
    GxWorker::Run([id, se, mtx = std::to_array(m)]() mutable { GXSetIndTexMtx((GXIndTexMtxID)id, mtx.data(), (s8)se); });
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetIndTexMtx, GX__SetIndTexMtx, (uint32_t id, uint32_t ma, uint32_t se), (id, ma, se));

// ============================================================================
// TEV Indirect Texture Control
// ============================================================================

extern "C" void GX__SetTevDirect(uint32_t s) {
    GX_DEFER_CALL(GX__SetTevDirect, s); GXSetTevDirect((GXTevStageID)s); }
PPC_NATIVE_OVERRIDE_VOID(GX::SetTevDirect, GX__SetTevDirect, (uint32_t s), (s));

extern "C" void GX__SetTevIndWarp(uint32_t ts, uint32_t is, uint32_t so, uint32_t rm, uint32_t ms) {
    GX_DEFER_CALL(GX__SetTevIndWarp, ts, is, so, rm, ms);
    GXSetTevIndWarp((GXTevStageID)std::min(ts, 15u), (GXIndTexStageID)std::min(is, 3u),
        (GXBool)so, (GXBool)rm, (GXIndTexMtxID)ms);
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetTevIndWarp, GX__SetTevIndWarp, (uint32_t ts, uint32_t is, uint32_t so, uint32_t rm, uint32_t ms), (ts, is, so, rm, ms));

extern "C" void GX__SetTevIndirect(uint32_t ts, uint32_t is, uint32_t f, uint32_t bs, uint32_t ms, uint32_t ws, uint32_t wt, uint32_t ap, uint32_t il, uint32_t as) {
    GX_DEFER_CALL(GX__SetTevIndirect, ts, is, f, bs, ms, ws, wt, ap, il, as);
    GXSetTevIndirect((GXTevStageID)std::min(ts,15u), (GXIndTexStageID)std::min(is,3u), (GXIndTexFormat)f,
        (GXIndTexBiasSel)bs, (GXIndTexMtxID)ms, (GXIndTexWrap)ws, (GXIndTexWrap)wt,
        (GXBool)ap, (GXBool)il, (GXIndTexAlphaSel)as);
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetTevIndirect, GX__SetTevIndirect, (uint32_t ts, uint32_t is, uint32_t f, uint32_t bs, uint32_t ms, uint32_t ws, uint32_t wt, uint32_t ap, uint32_t il, uint32_t as), (ts, is, f, bs, ms, ws, wt, ap, il, as));
