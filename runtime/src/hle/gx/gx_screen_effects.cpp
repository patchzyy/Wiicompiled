// gx_screen_effects.cpp - Aspect-aware full-screen overlay overrides (lightning flash,
// course tint filters, credits letterbox bars).
#include "gx_internal.h"
#include "gx_dynamic_aspect.h"

extern "C" void GX_HLE_FIFO_WriteFloat(float val);

namespace {

// Verified from StaticR.bin (NTSC-U 0x8088C9CC).
constexpr float kOverlayQuadZ = -999.0f;

// PAL guest addresses mapped via MKW_GADDR to the active region.
const uint32_t kRendererPtrAddr = MKW_GADDR(809C1848);
const uint32_t kFilterEffectMgrSetupGX = MKW_GADDR(8054DAA4);
const uint32_t kCourseFilterEffectMgrSetupGX = MKW_GADDR(8054E72C);
const uint32_t kGameScreenEffectsSetupBasicGX = MKW_GADDR(8054F3C8);
const uint32_t kLensFlareMgrDrawTextures = MKW_GADDR(8054C660);
const uint32_t kLensFlareQuadDrawerDraw = MKW_GADDR(8054ADF0);
const uint32_t kGameScreenSetOrtho = MKW_GADDR(80565CB8);
const uint32_t kGameScreenSetViewport = MKW_GADDR(805654EC);

// FilterEffect layout.
constexpr uint32_t kFilterEffectVTableOffset = 0x18u;
constexpr uint32_t kFilterEffectAlphaOffset = 0x20u;
constexpr uint32_t kFilterEffectWidthOffset = 0x28u;
constexpr uint32_t kFilterEffectHeightOffset = 0x2Cu;
constexpr uint32_t kFilterEffectStaticRedOffset = 176u;
constexpr uint32_t kFilterEffectStaticGreenOffset = 177u;
constexpr uint32_t kFilterEffectStaticBlueOffset = 178u;
constexpr uint32_t kFilterEffectStaticEnabledOffset = 179u;

// CourseFilterEffect layout.
constexpr uint32_t kCourseFilterColorOffset = 0x20u;
constexpr uint32_t kCourseFilterAlphaOffset = 0x24u;
constexpr uint32_t kCourseFilterWidthOffset = 0x2Cu;
constexpr uint32_t kCourseFilterHeightOffset = 0x30u;

// CreditsBars layout.
constexpr uint32_t kCreditsBarsWidthOffset = 0x04u;
constexpr uint32_t kCreditsBarsHeightOffset = 0x08u;
constexpr uint32_t kCreditsBarsBarHeightPtrOffset = 0x0Cu;
constexpr uint32_t kCreditsBarsEnabledOffset = 0x10u;

// GameScreenEffectsMgr layout.
constexpr uint32_t kGsemLensFlareMgrOffset = 0x08u;
constexpr uint32_t kGsemFilterEffectMgrOffset = 0x0Cu;
constexpr uint32_t kGsemCourseFilterMgrOffset = 0x10u;
constexpr uint32_t kGsemCreditsBarsOffset = 0x14u;
constexpr uint32_t kGsemLensFlareEnabledOffset = 0x18u;
constexpr uint32_t kGsemFilterEffectEnabledOffset = 0x19u;

// LensFlareMgr / LensFlare layout.
constexpr uint32_t kLensFlareArrayOffset = 0x1Cu;
constexpr uint32_t kLensFlareCountOffset = 0x20u;
constexpr uint32_t kLensFlareAlphaOffset = 0x24u;
constexpr uint32_t kLensFlareQuadDrawersOffset = 0x44u;
constexpr int32_t kLensFlareQuadDrawerCount = 21;

void SetMatColor0A0(GXColor color) {
    EnsureAuroraFrameActive();
    GxWorker::Run([color] { GXSetChanMatColor(GX_COLOR0A0, color); });
}

void EmitQuad(float left, float top, float right, float bottom, float z) {
    GX__Begin_8016f0f0(GX_QUADS, GX_VTXFMT0, 4);
    GX_HLE_FIFO_WriteFloat(left);
    GX_HLE_FIFO_WriteFloat(top);
    GX_HLE_FIFO_WriteFloat(z);
    GX_HLE_FIFO_WriteFloat(right);
    GX_HLE_FIFO_WriteFloat(top);
    GX_HLE_FIFO_WriteFloat(z);
    GX_HLE_FIFO_WriteFloat(right);
    GX_HLE_FIFO_WriteFloat(bottom);
    GX_HLE_FIFO_WriteFloat(z);
    GX_HLE_FIFO_WriteFloat(left);
    GX_HLE_FIFO_WriteFloat(bottom);
    GX_HLE_FIFO_WriteFloat(z);
}

void EmitFullScreenQuad(float fallbackWidth, float fallbackHeight) {
    const auto bounds =
        MkwDynamicAspect::OrthoOverlayBounds(g_projectionVector, fallbackWidth, fallbackHeight);
    EmitQuad(bounds.left, bounds.top, bounds.right, bounds.bottom, kOverlayQuadZ);
}

uint32_t ActiveRendererScreen() {
    const uint32_t renderer = Memory::Read32(kRendererPtrAddr);
    return renderer != 0 ? Memory::Read32(renderer + 0x10u) : 0u;
}

uint32_t FilterEffectStaticBase(uint32_t filterEffect) {
    if (filterEffect == 0) {
        return 0u;
    }
    const uint32_t vtable = Memory::Read32(filterEffect + kFilterEffectVTableOffset);
    return vtable >= 8u ? (vtable - 8u) : 0u;
}

void DrawCourseFilterQuad(CpuContext& callbackCpu, uint32_t effect) {
    if (effect == 0) {
        return;
    }
    const uint32_t screen = ActiveRendererScreen();
    callbackCpu.gpr[3] = screen;
    callbackCpu.gpr[4] = 1u;
    InvokeIndirectCpu(kGameScreenSetOrtho, &callbackCpu);

    const float alpha = Memory::ReadFloat32(effect + kCourseFilterAlphaOffset);
    const GXColor color{
        Memory::Read8(effect + kCourseFilterColorOffset + 0u),
        Memory::Read8(effect + kCourseFilterColorOffset + 1u),
        Memory::Read8(effect + kCourseFilterColorOffset + 2u),
        MkwDynamicAspect::OverlayAlphaByte(alpha),
    };
    SetMatColor0A0(color);
    EmitFullScreenQuad(Memory::ReadFloat32(effect + kCourseFilterWidthOffset),
                       Memory::ReadFloat32(effect + kCourseFilterHeightOffset));

    callbackCpu.gpr[3] = 3u;
    InvokeIndirectCpu(kGameScreenSetViewport, &callbackCpu);
}

void DrawFilterEffectQuad(uint32_t effect, uint32_t filterStatic) {
    const float alpha = Memory::ReadFloat32(effect + kFilterEffectAlphaOffset);
    if (!(alpha > 0.0f) || filterStatic == 0) {
        return;
    }
    const GXColor color{
        Memory::Read8(filterStatic + kFilterEffectStaticRedOffset),
        Memory::Read8(filterStatic + kFilterEffectStaticGreenOffset),
        Memory::Read8(filterStatic + kFilterEffectStaticBlueOffset),
        MkwDynamicAspect::OverlayAlphaByte(alpha),
    };
    SetMatColor0A0(color);
    EmitFullScreenQuad(Memory::ReadFloat32(effect + kFilterEffectWidthOffset),
                       Memory::ReadFloat32(effect + kFilterEffectHeightOffset));
}

void DrawFilterEffectMgrImpl(CpuContext& callbackCpu, uint32_t mgr) {
    if (mgr == 0) {
        return;
    }
    const uint32_t effects = Memory::Read32(mgr + 0x04u);
    const int32_t count = static_cast<int32_t>(Memory::Read32(mgr + 0x08u));
    if (effects == 0 || count <= 0) {
        return;
    }
    const uint32_t firstEffect = Memory::Read32(effects);
    const uint32_t filterStatic = FilterEffectStaticBase(firstEffect);
    if (filterStatic == 0 || Memory::Read8(filterStatic + kFilterEffectStaticEnabledOffset) == 0) {
        return;
    }
    callbackCpu.gpr[3] = mgr;
    InvokeIndirectCpu(kFilterEffectMgrSetupGX, &callbackCpu);
    for (int32_t i = 0; i < count; ++i) {
        const uint32_t effect = Memory::Read32(effects + static_cast<uint32_t>(i) * 4u);
        if (effect != 0) {
            DrawFilterEffectQuad(effect, filterStatic);
        }
    }
}

void DrawCreditsBarsImpl(uint32_t bars) {
    if (bars == 0 || Memory::Read8(bars + kCreditsBarsEnabledOffset) == 0) {
        return;
    }
    const uint32_t barHeightPtr = Memory::Read32(bars + kCreditsBarsBarHeightPtrOffset);
    if (barHeightPtr == 0) {
        return;
    }
    const float cachedW = Memory::ReadFloat32(bars + kCreditsBarsWidthOffset);
    const float cachedH = Memory::ReadFloat32(bars + kCreditsBarsHeightOffset);
    const float barH = Memory::ReadFloat32(barHeightPtr);
    const auto bounds = MkwDynamicAspect::OrthoOverlayBounds(g_projectionVector, cachedW, cachedH);

    SetMatColor0A0(GXColor{0, 0, 0, 255});
    // Top letterbox bar anchored to the active top edge.
    EmitQuad(bounds.left, bounds.top, bounds.right, bounds.top + barH, kOverlayQuadZ);
    // Bottom letterbox bar anchored to the active bottom edge.
    EmitQuad(bounds.left, bounds.bottom - barH, bounds.right, bounds.bottom, kOverlayQuadZ);
}

void DrawCourseFilterEffectForPlayer(CpuContext& callbackCpu, uint32_t mgr, uint32_t playerIdx) {
    if (mgr == 0) {
        return;
    }
    const uint32_t effects = Memory::Read32(mgr + 0x04u);
    if (effects == 0) {
        return;
    }
    const uint32_t effect = Memory::Read32(effects + (playerIdx << 2));
    if (effect == 0 || !(Memory::ReadFloat32(effect + kCourseFilterAlphaOffset) > 0.0f)) {
        return;
    }
    callbackCpu.gpr[3] = mgr;
    InvokeIndirectCpu(kCourseFilterEffectMgrSetupGX, &callbackCpu);
    const uint32_t refreshedEffects = Memory::Read32(mgr + 0x04u);
    const uint32_t refreshedEffect =
        refreshedEffects != 0 ? Memory::Read32(refreshedEffects + (playerIdx << 2)) : 0u;
    DrawCourseFilterQuad(callbackCpu, refreshedEffect);
}

} // namespace

// FilterEffect::Draw (PAL 0x8054D388 / NTSC-U 0x80547E4C)
extern "C" void FilterEffect__Draw_HLE(CpuContext* ctx) {
    const uint32_t effect = ctx->gpr[3];
    DrawFilterEffectQuad(effect, FilterEffectStaticBase(effect));
}
PPC_NATIVE_OVERRIDE_VOID(8054D388, FilterEffect__Draw_HLE, (CpuContext* ctx), (ctx));

// FilterEffectMgr::Draw (PAL 0x8054D908 / NTSC-U 0x805483CC)
extern "C" void FilterEffectMgr__Draw_HLE(CpuContext* ctx) {
    CpuContext callbackCpu = ctx ? *ctx : GetPersistentCpuContext();
    DrawFilterEffectMgrImpl(callbackCpu, ctx->gpr[3]);
}
PPC_NATIVE_OVERRIDE_VOID(8054D908, FilterEffectMgr__Draw_HLE, (CpuContext* ctx), (ctx));

// CourseFilterEffect::Draw (PAL 0x8054E098 / NTSC-U 0x80548B5C)
extern "C" void CourseFilterEffect__Draw_HLE(CpuContext* ctx) {
    CpuContext callbackCpu = ctx ? *ctx : GetPersistentCpuContext();
    DrawCourseFilterQuad(callbackCpu, ctx->gpr[3]);
}
PPC_NATIVE_OVERRIDE_VOID(8054E098, CourseFilterEffect__Draw_HLE, (CpuContext* ctx), (ctx));

// CourseFilterEffectMgr::Draw (PAL 0x8054E5DC / NTSC-U 0x805490A0)
extern "C" void CourseFilterEffectMgr__Draw_HLE(CpuContext* ctx) {
    CpuContext callbackCpu = ctx ? *ctx : GetPersistentCpuContext();
    DrawCourseFilterEffectForPlayer(callbackCpu, ctx->gpr[3], ctx->gpr[4]);
}
PPC_NATIVE_OVERRIDE_VOID(8054E5DC, CourseFilterEffectMgr__Draw_HLE, (CpuContext* ctx), (ctx));

// CreditsBars::Draw (PAL 0x8054E9D4 / NTSC-U 0x80549498)
extern "C" void CreditsBars__Draw_HLE(CpuContext* ctx) {
    DrawCreditsBarsImpl(ctx->gpr[3]);
}
PPC_NATIVE_OVERRIDE_VOID(8054E9D4, CreditsBars__Draw_HLE, (CpuContext* ctx), (ctx));

// GameScreenEffectsMgr::Draw (PAL 0x8054F41C / NTSC-U 0x80549EE0)
extern "C" void GameScreenEffectsMgr__Draw_HLE(CpuContext* ctx) {
    const uint32_t self = ctx->gpr[3];
    if (self == 0) {
        return;
    }
    const bool drawLensFlare = Memory::Read8(self + kGsemLensFlareEnabledOffset) != 0;
    const uint32_t filterMgr = Memory::Read32(self + kGsemFilterEffectMgrOffset);
    const uint32_t filterEffects = filterMgr != 0 ? Memory::Read32(filterMgr + 0x04u) : 0u;
    const int32_t filterCount =
        filterMgr != 0 ? static_cast<int32_t>(Memory::Read32(filterMgr + 0x08u)) : 0;
    const uint32_t filterStatic =
        (filterEffects != 0 && filterCount > 0) ? FilterEffectStaticBase(Memory::Read32(filterEffects)) : 0u;
    const bool drawFilter =
        Memory::Read8(self + kGsemFilterEffectEnabledOffset) != 0 && filterStatic != 0 &&
        Memory::Read8(filterStatic + kFilterEffectStaticEnabledOffset) != 0;
    const uint32_t creditsBars = Memory::Read32(self + kGsemCreditsBarsOffset);

    CpuContext callbackCpu = ctx ? *ctx : GetPersistentCpuContext();
    if (drawLensFlare || drawFilter || creditsBars != 0) {
        InvokeIndirectCpu(kGameScreenEffectsSetupBasicGX, &callbackCpu);
    }

    if (drawLensFlare) {
        const uint32_t lensMgr = Memory::Read32(self + kGsemLensFlareMgrOffset);
        if (lensMgr != 0) {
            callbackCpu.gpr[3] = lensMgr;
            InvokeIndirectCpu(kLensFlareMgrDrawTextures, &callbackCpu);
            const uint32_t flareArray = Memory::Read32(lensMgr + kLensFlareArrayOffset);
            const int32_t flareCount = static_cast<int32_t>(Memory::Read32(lensMgr + kLensFlareCountOffset));
            if (flareArray != 0) {
                for (int32_t i = 0; i < flareCount; ++i) {
                    const uint32_t flare = Memory::Read32(flareArray + static_cast<uint32_t>(i) * 4u);
                    if (flare == 0) {
                        continue;
                    }
                    const uint32_t alphaByte =
                        static_cast<uint32_t>(static_cast<int16_t>(Memory::Read16(flare + kLensFlareAlphaOffset))) &
                        0xFFu;
                    for (int32_t j = 0; j < kLensFlareQuadDrawerCount; ++j) {
                        const uint32_t quadDrawer =
                            Memory::Read32(flare + kLensFlareQuadDrawersOffset + static_cast<uint32_t>(j) * 4u);
                        if (quadDrawer != 0) {
                            callbackCpu.gpr[3] = quadDrawer;
                            callbackCpu.gpr[4] = alphaByte;
                            InvokeIndirectCpu(kLensFlareQuadDrawerDraw, &callbackCpu);
                        }
                    }
                }
            }
        }
    }

    if (drawFilter) {
        DrawFilterEffectMgrImpl(callbackCpu, filterMgr);
    }

    if (creditsBars != 0) {
        DrawCreditsBarsImpl(creditsBars);
    }
}
PPC_NATIVE_OVERRIDE_VOID(8054F41C, GameScreenEffectsMgr__Draw_HLE, (CpuContext* ctx), (ctx));

// GameScreenEffectsMgr::DrawCourseFilterEffects (PAL 0x8054F7A4 / NTSC-U 0x8054A268)
// Draws the lightning (Thunder) white screen flash.
extern "C" void GameScreenEffectsMgr__DrawCourseFilterEffects_HLE(CpuContext* ctx) {
    const uint32_t self = ctx->gpr[3];
    if (self == 0) {
        return;
    }
    CpuContext callbackCpu = ctx ? *ctx : GetPersistentCpuContext();
    DrawCourseFilterEffectForPlayer(callbackCpu, Memory::Read32(self + kGsemCourseFilterMgrOffset),
                                    ctx->gpr[4]);
}
PPC_NATIVE_OVERRIDE_VOID(8054F7A4, GameScreenEffectsMgr__DrawCourseFilterEffects_HLE, (CpuContext* ctx), (ctx));
