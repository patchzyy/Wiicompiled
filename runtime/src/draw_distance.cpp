#include "abi_bridge.h"
#include "guest_function_imports.h"
#include "memory.h"

#include <cstdint>
#include <limits>

// the game hides distant models and swaps in low poly ones to save time on the wii, we can
// always draw the real thing. off-screen culling and the area based hiding still apply.

namespace {

// ClipInfoMgr
constexpr uint32_t kClipInfoArrayOffset = 0x10;
constexpr uint32_t kClipInfoCountOffset = 0x18;
constexpr uint32_t kClipInfoSize = 0x24;
constexpr uint32_t kClipInfoFarSquaredOffset = 0x8;

// ModelDirector
constexpr uint32_t kDirectorFlagsOffset = 0x4;
constexpr uint32_t kDirectorLodOffset = 0x48;
constexpr uint32_t kLodHiddenScreensOffset = 0x4;
constexpr uint32_t kFlagHidesWhenFar = 0x20;
constexpr uint32_t kFlagHighPoly = 0x100;
constexpr uint32_t kFlagLowPoly = 0x200;

// DriverController
constexpr uint32_t kDriverIsFarOffset = 0xB4;

} // namespace

// ClipInfoMgr::Update
extern "C" void ClipInfoMgr_Update_80787774(CpuContext* ctx) {
    const uint32_t mgr = ctx->gpr[3];
    const uint32_t clipInfos = Memory::Read32(mgr + kClipInfoArrayOffset);
    const uint32_t count = Memory::Read32(mgr + kClipInfoCountOffset);
    for (uint32_t i = 0; i < count; ++i) {
        Memory::WriteFloat32(clipInfos + i * kClipInfoSize + kClipInfoFarSquaredOffset,
                             std::numeric_limits<float>::max());
    }
    MKW_GUEST_NEXT(80787774)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(0x80787774, ClipInfoMgr_Update_80787774, "ClipInfoMgr_Update_80787774");

// ModelDirector, picks the screens a model is hidden on because of its distance
extern "C" void ModelDirector_UpdateLod_8055d2f4(CpuContext* ctx) {
    const uint32_t director = ctx->gpr[3];
    const uint32_t flags = Memory::Read32(director + kDirectorFlagsOffset);
    if ((flags & (kFlagHidesWhenFar | kFlagHighPoly | kFlagLowPoly)) == 0) {
        return;
    }
    const uint32_t hiddenScreens = Memory::Read32(director + kDirectorLodOffset) + kLodHiddenScreensOffset;
    const uint16_t screen = static_cast<uint16_t>(1u << ctx->gpr[4]);
    const uint16_t hidden = Memory::Read16(hiddenScreens);
    Memory::Write16(hiddenScreens, static_cast<uint16_t>((flags & kFlagLowPoly) != 0 ? hidden | screen
                                                                                     : hidden & ~screen));
}
REGISTER_NATIVE_REPLACEMENT_AS(0x8055D2F4, ModelDirector_UpdateLod_8055d2f4, "ModelDirector_UpdateLod_8055d2f4");

// DriverController, far drivers skip most of their animations
extern "C" void DriverController_UpdateState_807cb198(CpuContext* ctx) {
    const uint32_t driver = ctx->gpr[3];
    MKW_GUEST_NEXT(807CB198)(ctx);
    Memory::Write8(driver + kDriverIsFarOffset, 0);
}
REGISTER_NATIVE_WRAPPER_AS(0x807CB198, DriverController_UpdateState_807cb198, "DriverController_UpdateState_807cb198");
