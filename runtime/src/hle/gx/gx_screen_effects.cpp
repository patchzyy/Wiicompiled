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
extern "C" void FilterEffectMgr_SetupGX(CpuContext* ctx) {
    GUEST_NEXT(FilterEffectMgr::SetupGX)(ctx);
    StretchOverlayCanvas();
}
REGISTER_NATIVE_WRAPPER_AS(FilterEffectMgr::SetupGX, FilterEffectMgr_SetupGX);

// only the lightning flash asks for the top-left canvas (mode 1)
extern "C" void GameScreen_SetOrtho(CpuContext* ctx) {
    const bool topLeftCanvas = ctx->gpr[4] == 1;
    GUEST_NEXT(GameScreen::SetOrtho)(ctx);
    if (topLeftCanvas) {
        StretchOverlayCanvas();
    }
}
REGISTER_NATIVE_WRAPPER_AS(GameScreen::SetOrtho, GameScreen_SetOrtho);
