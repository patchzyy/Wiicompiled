// tag each quad with the pool index and generation of the active particle.
#include "../../hle/gx/gx_internal.h"
#include "abi_bridge.h"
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

extern "C" void GetFirstDrawParticle_EldersFirst(CpuContext* ctx) {
    GUEST_NEXT(nw4r::ef::DrawStrategyImpl::GetFirstDrawParticle_EldersFirst)(ctx);
    NoteDrawnNext(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(nw4r::ef::DrawStrategyImpl::GetFirstDrawParticle_EldersFirst, GetFirstDrawParticle_EldersFirst);

extern "C" void GetFirstDrawParticle_YoungersFirst(CpuContext* ctx) {
    GUEST_NEXT(nw4r::ef::DrawStrategyImpl::GetFirstDrawParticle_YoungersFirst)(ctx);
    NoteDrawnNext(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(nw4r::ef::DrawStrategyImpl::GetFirstDrawParticle_YoungersFirst, GetFirstDrawParticle_YoungersFirst);

extern "C" void GetNextDrawParticle_EldersFirst(CpuContext* ctx) {
    GUEST_NEXT(nw4r::ef::DrawStrategyImpl::GetNextDrawParticle_EldersFirst)(ctx);
    NoteDrawnNext(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(nw4r::ef::DrawStrategyImpl::GetNextDrawParticle_EldersFirst, GetNextDrawParticle_EldersFirst);

extern "C" void GetNextDrawParticle_YoungersFirst(CpuContext* ctx) {
    GUEST_NEXT(nw4r::ef::DrawStrategyImpl::GetNextDrawParticle_YoungersFirst)(ctx);
    NoteDrawnNext(ctx->gpr[3]);
}
REGISTER_NATIVE_WRAPPER_AS(nw4r::ef::DrawStrategyImpl::GetNextDrawParticle_YoungersFirst, GetNextDrawParticle_YoungersFirst);
