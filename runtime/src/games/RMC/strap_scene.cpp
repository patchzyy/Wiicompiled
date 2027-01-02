#include "guest_function_imports.h"
#include "hle_stubs.h"
#include "memory.h"
#include "settings_overlay.h"

#include <cstdint>

namespace {
int g_strapBootFadesRemaining = 0;
} // namespace

// Fast-forward StrapScene::calc's hold counter past the 60-VBlank gate.
extern "C" void StrapScene__calc_FastBoot(CpuContext* ctx)
{
    static bool s_armed = false;
    if (!s_armed) {
        s_armed = true;
        g_strapBootFadesRemaining = 2;
    }
    const uint32_t scene = ctx ? ctx->gpr[3] : 0u;
    if (scene && Memory::Contains(scene + 3264u, sizeof(uint32_t)) &&
        Memory::Read32(scene + 3264u) < 1250u) {
        Memory::Write32(scene + 3264u, 1250u);
    }
    GUEST_NEXT(StrapScene::calc)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(StrapScene::calc, StrapScene__calc_FastBoot);

extern "C" void EGG_ColorFader_calc_FastBoot(CpuContext* ctx)
{
    const uint32_t fader = ctx ? ctx->gpr[3] : 0u;
    if (g_strapBootFadesRemaining > 0 && fader && Memory::Contains(fader, 16u)) {
        const uint32_t status = Memory::Read32(fader + 4u);
        if (status == (g_strapBootFadesRemaining == 2 ? 2u : 3u)) {
            --g_strapBootFadesRemaining;
            const uint16_t total = Memory::Read16(fader + 10u);
            Memory::Write16(fader + 12u, static_cast<uint16_t>(total < 0xFFFDu ? total + 2u : 0xFFFFu));
        }
    }
    GUEST_NEXT(EGG::ColorFader::calc)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(EGG::ColorFader::calc, EGG_ColorFader_calc_FastBoot);

// StrapScene::calc calls CheckInput only after the scene's loading and timing
// gates have completed. Accepting that check advances on the first eligible
// frame without depending on a Code.pul function address or guest controller
// hardware.
// Retro Rewind has its own version, which this replaces as well.
extern "C" void StrapScene__CheckInput_Skip(CpuContext* ctx)
{
    settings_overlay::NotifyStrapInputAccepted();
    ctx->gpr[3] = 1;
}
REGISTER_NATIVE_REPLACEMENT_AS(StrapScene::CheckInput, StrapScene__CheckInput_Skip);
