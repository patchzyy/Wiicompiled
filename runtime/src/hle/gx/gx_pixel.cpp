// gx_pixel.cpp - Pixel Processing, Blending, and Fog
#include "gx_internal.h"

// ============================================================================
// Blend Mode
// ============================================================================

extern "C" void GX__SetBlendMode(uint32_t t, uint32_t s, uint32_t d, uint32_t op) {
    GX_DEFER_CALL(GX__SetBlendMode, t, s, d, op);
    GXSetBlendMode(static_cast<GXBlendMode>(t), static_cast<GXBlendFactor>(s),
                   static_cast<GXBlendFactor>(d), static_cast<GXLogicOp>(op));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetBlendMode, GX__SetBlendMode, (uint32_t t, uint32_t s, uint32_t d, uint32_t op), (t, s, d, op));

extern "C" void GX__SetColorUpdate(uint32_t en) {
    GX_DEFER_CALL(GX__SetColorUpdate, en);
    GXSetColorUpdate(static_cast<GXBool>(en));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetColorUpdate, GX__SetColorUpdate, (uint32_t en), (en));

extern "C" void GX__SetAlphaUpdate(uint32_t en) {
    GX_DEFER_CALL(GX__SetAlphaUpdate, en);
    GXSetAlphaUpdate(static_cast<GXBool>(en));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetAlphaUpdate, GX__SetAlphaUpdate, (uint32_t en), (en));

// ============================================================================
// Z Buffer
// ============================================================================

extern "C" void GX__SetZMode(uint32_t ce, uint32_t f, uint32_t ue) {
    GX_DEFER_CALL(GX__SetZMode, ce, f, ue);
    GXSetZMode(static_cast<GXBool>(ce), static_cast<GXCompare>(f), static_cast<GXBool>(ue));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetZMode, GX__SetZMode, (uint32_t ce, uint32_t f, uint32_t ue), (ce, f, ue));

extern "C" void GX__SetZCompLoc(uint32_t bt) {
    GX_DEFER_CALL(GX__SetZCompLoc, bt);
    GXSetZCompLoc(static_cast<GXBool>(bt));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetZCompLoc, GX__SetZCompLoc, (uint32_t bt), (bt));

// ============================================================================
// Pixel Format and Dither
// ============================================================================

extern "C" void GX__SetPixelFmt(uint32_t pf, uint32_t zf) {
    GX_DEFER_CALL(GX__SetPixelFmt, pf, zf);
    GXSetPixelFmt(static_cast<GXPixelFmt>(pf), static_cast<GXZFmt16>(zf));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetPixelFmt, GX__SetPixelFmt, (uint32_t pf, uint32_t zf), (pf, zf));

extern "C" void GX__SetDither(uint32_t d) {
    GX_DEFER_CALL(GX__SetDither, d);
    GXSetDither(static_cast<GXBool>(d));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetDither, GX__SetDither, (uint32_t d), (d));

extern "C" void GX__SetDstAlpha(uint32_t en, uint32_t a) {
    GX_DEFER_CALL(GX__SetDstAlpha, en, a);
    GXSetDstAlpha(static_cast<GXBool>(en), static_cast<u8>(a));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetDstAlpha, GX__SetDstAlpha, (uint32_t en, uint32_t a), (en, a));

// ============================================================================
// Fog and Alpha Compare
// ============================================================================

extern "C" void GX__SetFog(uint32_t t, float sz, float ez, float nz, float fz, uint32_t cp) {
    const GXColor color = DecodeGxColor(Memory::Read32(cp));
    GxWorker::Run([=] { GXSetFog((GXFogType)t, sz, ez, nz, fz, color); });
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetFog, GX__SetFog, (uint32_t t, float sz, float ez, float nz, float fz, uint32_t cp), (t, sz, ez, nz, fz, cp));

extern "C" void GX__SetAlphaCompare(uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1) {
    GX_DEFER_CALL(GX__SetAlphaCompare, c0, r0, op, c1, r1);
    g_alphaCompareValid = true;
    GXSetAlphaCompare((GXCompare)c0, (u8)r0, (GXAlphaOp)op, (GXCompare)c1, (u8)r1);
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetAlphaCompare, GX__SetAlphaCompare, (uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1), (c0, r0, op, c1, r1));

extern "C" void GX__SetZTexture(uint32_t op, uint32_t f, uint32_t b) {
    GX_DEFER_CALL(GX__SetZTexture, op, f, b); GXSetZTexture((GXZTexOp)op, (GXTexFmt)f, b); }
PPC_NATIVE_OVERRIDE_VOID(GX::SetZTexture, GX__SetZTexture, (uint32_t op, uint32_t f, uint32_t b), (op, f, b));

// ============================================================================
// Culling and Clipping
// ============================================================================

extern "C" void GX__SetCullMode(uint32_t m) {
    GX_DEFER_CALL(GX__SetCullMode, m);
    GXSetCullMode(static_cast<GXCullMode>(m));
}
PPC_NATIVE_OVERRIDE_VOID(GX::SetCullMode, GX__SetCullMode, (uint32_t m), (m));

extern "C" void GX__SetCoPlanar(uint32_t en) {
    GX_DEFER_CALL(GX__SetCoPlanar, en); GXSetCoPlanar((GXBool)en); }
PPC_NATIVE_OVERRIDE_VOID(GX::SetCoPlanar, GX__SetCoPlanar, (uint32_t en), (en));

extern "C" void GX__SetClipMode(uint32_t m) {
    GX_DEFER_CALL(GX__SetClipMode, m); GXSetClipMode((GXClipMode)m); }
PPC_NATIVE_OVERRIDE_VOID(GX::SetClipMode, GX__SetClipMode, (uint32_t m), (m));
