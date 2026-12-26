// gx_screen_effects.cpp - keeps full-screen race overlays covering the dynamic aspect canvas
#include "gx_dynamic_aspect.h"
#include "gx_internal.h"
#include "guest_function_imports.h"

namespace {

// overlay quads start at (0, 0) and draw through position matrix 0
void StretchOverlayCanvas() {
    GxWorker::Run([mtx = MkwDynamicAspect::OverlayCanvasMatrix(g_projectionVector)] {
        GXLoadPosMtxImm(mtx.data(), GX_PNMTX0);
    });
}

} // namespace

// course tint and credits bars draw right after this setup
extern "C" void FilterEffectMgr_SetupGX_8054daa4(CpuContext* ctx) {
    MKW_GUEST_NEXT(8054DAA4)(ctx);
    StretchOverlayCanvas();
}
REGISTER_NATIVE_WRAPPER_AS(0x8054DAA4, FilterEffectMgr_SetupGX_8054daa4, "FilterEffectMgr_SetupGX_8054daa4");

// only the lightning flash asks for the top-left canvas (mode 1)
extern "C" void GameScreen_SetOrtho_80565cb8(CpuContext* ctx) {
    const bool topLeftCanvas = ctx->gpr[4] == 1;
    MKW_GUEST_NEXT(80565CB8)(ctx);
    if (topLeftCanvas) {
        StretchOverlayCanvas();
    }
}
REGISTER_NATIVE_WRAPPER_AS(0x80565CB8, GameScreen_SetOrtho_80565cb8, "GameScreen_SetOrtho_80565cb8");
