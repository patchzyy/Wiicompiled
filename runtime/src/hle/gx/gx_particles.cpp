// tag each quad with the pool index and generation of the active particle.
#include "gx_internal.h"
#include "guest_function_imports.h"

#include <aurora/gfx.h>

namespace {
// nw4r::ef::Particle: the number of its place in the pool, with how often that was used in the upper half.
constexpr uint32_t kNumberOffset = 0x8;

// `particle` is drawn next, or none if it is 0.
void NoteDrawnNext(uint32_t particle) {
    if (aurora_get_frame_interpolation_fps() != 0) {
        const uint32_t number = particle != 0 ? Memory::Read32(particle + kNumberOffset) : 0;
        GxWorker::Run([number] { g_hleGxState.particle = number; });
    }
}
} // namespace

extern "C" void EF__GetFirstDrawParticle_EldersFirst_8003dee0(CpuContext* ctx) {
    MKW_GUEST_NEXT(8003DEE0)(ctx);
    NoteDrawnNext(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(0x8003DEE0, EF__GetFirstDrawParticle_EldersFirst_8003dee0,
                           "EF__GetFirstDrawParticle_EldersFirst_8003dee0");

extern "C" void EF__GetFirstDrawParticle_YoungersFirst_8003df10(CpuContext* ctx) {
    MKW_GUEST_NEXT(8003DF10)(ctx);
    NoteDrawnNext(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(0x8003DF10, EF__GetFirstDrawParticle_YoungersFirst_8003df10,
                           "EF__GetFirstDrawParticle_YoungersFirst_8003df10");

extern "C" void EF__GetNextDrawParticle_EldersFirst_8003df60(CpuContext* ctx) {
    MKW_GUEST_NEXT(8003DF60)(ctx);
    NoteDrawnNext(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(0x8003DF60, EF__GetNextDrawParticle_EldersFirst_8003df60,
                           "EF__GetNextDrawParticle_EldersFirst_8003df60");

extern "C" void EF__GetNextDrawParticle_YoungersFirst_8003df90(CpuContext* ctx) {
    MKW_GUEST_NEXT(8003DF90)(ctx);
    NoteDrawnNext(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(0x8003DF90, EF__GetNextDrawParticle_YoungersFirst_8003df90,
                           "EF__GetNextDrawParticle_YoungersFirst_8003df90");
