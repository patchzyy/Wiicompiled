#include "aurora_events.h"
#include "game_hooks.h"
#include "netplay_clock.h"

#include <atomic>

#include <dolphin/vi.h>

namespace {

bool g_widescreen = true;
bool g_forceAspect = false;
std::atomic_bool g_requestedForceAspect{false};
bool g_policyDirty = false;

void FitCanvas(uint32_t surfaceWidth, uint32_t surfaceHeight) {
    if (g_gameHooks.fitCanvas == nullptr) {
        return;
    }
    // match the guest's widescreen setting independently of the local viewport.
    if (Netplay::Clock::Enabled()) {
        g_gameHooks.fitCanvas(1280, 720, true);
        return;
    }
    if (g_forceAspect) {
        surfaceWidth = g_widescreen ? 16u : 4u;
        surfaceHeight = g_widescreen ? 9u : 3u;
    }
    g_gameHooks.fitCanvas(surfaceWidth, surfaceHeight, g_widescreen);
}

} // namespace

void UpdateMkwDynamicAspectSurface(uint32_t surfaceWidth, uint32_t surfaceHeight) {
    const bool requestedForceAspect = g_requestedForceAspect.load(std::memory_order_acquire);
    if (g_forceAspect != requestedForceAspect) {
        g_forceAspect = requestedForceAspect;
        g_policyDirty = true;
    }
    if (surfaceWidth == 0 || surfaceHeight == 0) {
        if (Netplay::Clock::Enabled()) FitCanvas(surfaceWidth, surfaceHeight);
        return;
    }
    if (g_policyDirty) {
        if (g_forceAspect && !g_widescreen) {
            AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);
            VILockAspectRatio(4, 3);
        } else {
            AuroraSetViewportPolicy(g_forceAspect ? AURORA_VIEWPORT_16_9 : AURORA_VIEWPORT_STRETCH);
            VIUnlockAspectRatio();
        }
        g_policyDirty = false;
    }
    FitCanvas(surfaceWidth, surfaceHeight);
}

void SetMkwForceAspect(bool enabled) {
    g_requestedForceAspect.store(enabled, std::memory_order_release);
}

void ConfigureMkwDynamicAspect(bool widescreen, bool forceAspect, uint32_t surfaceWidth, uint32_t surfaceHeight) {
    g_widescreen = widescreen;
    g_forceAspect = forceAspect;
    g_requestedForceAspect.store(forceAspect, std::memory_order_relaxed);
    g_policyDirty = true;
    FitCanvas(surfaceWidth, surfaceHeight);
}
