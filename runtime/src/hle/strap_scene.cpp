#include "guest_function_imports.h"
#include "hle_stubs.h"
#include "memory.h"
#include "settings_overlay.h"

#include <cstdint>

namespace {
int g_strapBootFadesRemaining = 0;
} // namespace

// Fast-forward StrapScene::calc's hold counter past the 60-VBlank gate.
extern "C" void StrapScene__calc_FastBoot_800079D0(CpuContext* ctx)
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
    MKW_GUEST_NEXT(800079D0)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(0x800079D0, StrapScene__calc_FastBoot_800079D0, "StrapScene__calc_FastBoot_800079D0");

extern "C" void EGG_ColorFader_calc_FastBoot_802152D4(CpuContext* ctx)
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
    MKW_GUEST_NEXT(802152D4)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(0x802152D4, EGG_ColorFader_calc_FastBoot_802152D4, "EGG_ColorFader_calc_FastBoot_802152D4");

// StrapScene::calc calls CheckInput only after the scene's loading and timing
// gates have completed. Accepting that check advances on the first eligible
// frame without depending on a Code.pul function address or guest controller
// hardware. The PAL base DOL hash pins this entry point, and Retro Rewind
// overlays the same base-game function.
extern "C" uint32_t StrapScene__CheckInput_Skip(uint32_t scenePtr)
{
    (void)scenePtr;
    settings_overlay::NotifyStrapInputAccepted();
    return 1;
}
PPC_NATIVE_OVERRIDE(800077C8, StrapScene__CheckInput_Skip, uint32_t, (uint32_t scenePtr), (scenePtr));
