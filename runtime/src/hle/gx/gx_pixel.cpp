// gx_pixel.cpp - Pixel Processing, Blending, and Fog
#include "gx_internal.h"
#include "gx_copy_regs.h"

// ============================================================================
// Blend Mode
// ============================================================================

extern "C" void GX__SetBlendMode(uint32_t t, uint32_t s, uint32_t d, uint32_t op) {
    GX_DEFER_CALL(GX__SetBlendMode, t, s, d, op);
    GXSetBlendMode(static_cast<GXBlendMode>(t), static_cast<GXBlendFactor>(s),
                   static_cast<GXBlendFactor>(d), static_cast<GXLogicOp>(op));
}
PPC_NATIVE_OVERRIDE_VOID(GXSetBlendMode, GX__SetBlendMode, (uint32_t t, uint32_t s, uint32_t d, uint32_t op), (t, s, d, op));

extern "C" void GX__SetColorUpdate(uint32_t en) {
    UpdateGxData(kGxDataBlendMode, 3, 1, en);
    GxWorker::Run([en] { GXSetColorUpdate(en & 1u); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetColorUpdate, GX__SetColorUpdate, (uint32_t en), (en));

extern "C" void GX__SetAlphaUpdate(uint32_t en) {
    UpdateGxData(kGxDataBlendMode, 4, 1, en);
    GxWorker::Run([en] { GXSetAlphaUpdate(en & 1u); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetAlphaUpdate, GX__SetAlphaUpdate, (uint32_t en), (en));

// ============================================================================
// Z Buffer
// ============================================================================

extern "C" void GX__SetZMode(uint32_t ce, uint32_t f, uint32_t ue) {
    GX_DEFER_CALL(GX__SetZMode, ce, f, ue);
    GXSetZMode(ce & 1u, static_cast<GXCompare>(f & 7u), ue & 1u);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetZMode, GX__SetZMode, (uint32_t ce, uint32_t f, uint32_t ue), (ce, f, ue));

extern "C" void GX__SetZCompLoc(uint32_t bt) {
    GX_DEFER_CALL(GX__SetZCompLoc, bt);
    GXSetZCompLoc(bt & 1u);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetZCompLoc, GX__SetZCompLoc, (uint32_t bt), (bt));

// ============================================================================
// Pixel Format and Dither
// ============================================================================

extern "C" void GX__SetPixelFmt(uint32_t pf, uint32_t zf) {
    // the register has one value for all yuv formats
    constexpr uint8_t kHardwareFormat[]{0, 1, 2, 3, 4, 4, 4, 5};
    UpdateGxData(kGxDataPixelControl, 0, 3, kHardwareFormat[pf & 7u]);
    UpdateGxData(kGxDataPixelControl, 3, 3, zf);
    if (!IsDisplayListActive()) g_copyRegs.SetPixelFormat(kHardwareFormat[pf & 7u]);
    GxWorker::Run([pf, zf] { GXSetPixelFmt(static_cast<GXPixelFmt>(pf), static_cast<GXZFmt16>(zf)); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetPixelFmt, GX__SetPixelFmt, (uint32_t pf, uint32_t zf), (pf, zf));

extern "C" void GX__SetDither(uint32_t d) {
    UpdateGxData(kGxDataBlendMode, 2, 1, d);
    GxWorker::Run([d] { GXSetDither(d & 1u); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetDither, GX__SetDither, (uint32_t d), (d));

extern "C" void GX__SetDstAlpha(uint32_t en, uint32_t a) {
    GX_DEFER_CALL(GX__SetDstAlpha, en, a);
    GXSetDstAlpha(en & 1u, static_cast<u8>(a));
}
PPC_NATIVE_OVERRIDE_VOID(GXSetDstAlpha, GX__SetDstAlpha, (uint32_t en, uint32_t a), (en, a));

// ============================================================================
// Fog and Alpha Compare
// ============================================================================

extern "C" void GX__SetFog(uint32_t t, float sz, float ez, float nz, float fz, uint32_t cp) {
    const GXColor color = DecodeGxColor(Memory::Read32(cp));
    GxWorker::Run([=] { GXSetFog((GXFogType)t, sz, ez, nz, fz, color); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetFog, GX__SetFog, (uint32_t t, float sz, float ez, float nz, float fz, uint32_t cp), (t, sz, ez, nz, fz, cp));

extern "C" void GX__SetAlphaCompare(uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1) {
    GX_DEFER_CALL(GX__SetAlphaCompare, c0, r0, op, c1, r1);
    g_alphaCompareValid = true;
    GXSetAlphaCompare((GXCompare)c0, (u8)r0, (GXAlphaOp)op, (GXCompare)c1, (u8)r1);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetAlphaCompare, GX__SetAlphaCompare, (uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1), (c0, r0, op, c1, r1));

extern "C" void GX__SetZTexture(uint32_t op, uint32_t f, uint32_t b) {
    GX_DEFER_CALL(GX__SetZTexture, op, f, b);
    GXSetZTexture(static_cast<GXZTexOp>(op & 3u), static_cast<GXTexFmt>(f), b);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetZTexture, GX__SetZTexture, (uint32_t op, uint32_t f, uint32_t b), (op, f, b));

// ============================================================================
// Culling and Clipping
// ============================================================================

extern "C" void GX__SetCullMode(uint32_t m) {
    // the register swaps front and back
    UpdateGxData(kGxDataGenMode, 14, 2, ((m & 1u) << 1) | ((m >> 1) & 1u));
    GxWorker::Run([m] { GXSetCullMode(static_cast<GXCullMode>(m & 3u)); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetCullMode, GX__SetCullMode, (uint32_t m), (m));

extern "C" void GX__SetCoPlanar(uint32_t en) {
    UpdateGxData(kGxDataGenMode, 19, 1, en);
    GxWorker::Run([en] { GXSetCoPlanar(en & 1u); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetCoPlanar, GX__SetCoPlanar, (uint32_t en), (en));

extern "C" void GX__SetClipMode(uint32_t m) {
    GX_DEFER_CALL(GX__SetClipMode, m); GXSetClipMode((GXClipMode)m); }
PPC_NATIVE_OVERRIDE_VOID(GXSetClipMode, GX__SetClipMode, (uint32_t m), (m));
