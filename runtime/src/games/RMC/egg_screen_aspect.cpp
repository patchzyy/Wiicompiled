#include "mkwii.h"

#include "abi_bridge.h"
#include "guest_abi/guest_symbols.h"
#include "hle/gx/gx_dynamic_aspect.h"
#include "memory.h"

#include <algorithm>

namespace {

uint32_t g_lastEggWidth43 = 0;
uint32_t g_lastEggWidth169 = 0;

// EGG::Screen's static canvas records. see gx_dynamic_aspect.h for the
// record layout and the anamorphic presentation model.
const uint32_t kEggScreenRecord43 = GUEST_ADDRESS(EGG::Screen::sTVModeInfo);
const uint32_t kEggScreenRecord169 = (GUEST_ADDRESS(EGG::Screen::sTVModeInfo) + 0xCu);
const uint32_t kEggActiveScreenPtr = GUEST_ADDRESS(EGG::Screen::sActive);

const uint32_t kEggScreenProjScaleX = GUEST_ADDRESS(EGG::Screen::sProjScaleX);
const uint32_t kEggScreenProjScaleY = GUEST_ADDRESS(EGG::Screen::sProjScaleY);

const uint32_t kEggScreenAspectHandler = GUEST_ADDRESS(EGG::Screen::SetTVModeDefault);

const uint32_t kMkwUpdateAllScreens = GUEST_ADDRESS(GameScreen::UpdateAll);
const uint32_t kMkwGfxDrawList = GUEST_ADDRESS(GfxManager::sDrawList);
const uint32_t kSystemManagerInstance = GUEST_ADDRESS(SystemManager::sInstance);

// The draw list is an nw4r::ut::List: +0x00 head, +0x04 tail, +0x08 u16 count,
// +0x0A u16 link offset, with next = *(node + linkOffset + 4) (List_GetNext,
// 0x800AF180).
constexpr uint32_t kMkwGfxDrawListLinkOffset = 0x0Au;

const uint32_t kMkwGfxOffscreenList = GUEST_ADDRESS(GfxManager::sOffscreenList);
constexpr uint32_t kMkwGfxOffscreenNodeScreenSlot = 0x10u;
constexpr uint32_t kEggScreenVTableOffset = 0x38u;
const uint32_t kEggScreenVTable = GUEST_ADDRESS(EGG::Screen::__vtable);
const uint32_t kMkwScreenVTable = GUEST_ADDRESS(GameScreen::__vtable);
constexpr uint32_t kEggScreenFlagsOffset = 0x34u;
constexpr uint16_t kEggScreenFlagFramebufferCanvas = 0x0008u;
constexpr uint16_t kEggScreenFlagKeepFrustumScale = 0x0040u;
constexpr uint32_t kMkwGfxNodeScreenSlots[] = {0x10u, 0x28u, 0x2Cu};

bool IsEggScreen(uint32_t address) {
    if (address == 0 || (address & 3u) != 0 || !Memory::Contains(address, 0x40u)) {
        return false;
    }
    const uint32_t vtable = Memory::Read32(address + kEggScreenVTableOffset);
    return vtable == kMkwScreenVTable || vtable == kEggScreenVTable;
}

void KeepFrustumScale(uint32_t screen) {
    if (!IsEggScreen(screen)) {
        return;
    }
    const uint16_t flags = Memory::Read16(screen + kEggScreenFlagsOffset);
    if ((flags & kEggScreenFlagKeepFrustumScale) != 0) {
        return;
    }
    Memory::Write16(screen + kEggScreenFlagsOffset,
                    static_cast<uint16_t>(flags | kEggScreenFlagKeepFrustumScale));
}

void KeepFrustumScaleOnFramebufferCanvasScreen(uint32_t screen) {
    if (!IsEggScreen(screen) ||
        (Memory::Read16(screen + kEggScreenFlagsOffset) &
         kEggScreenFlagFramebufferCanvas) == 0) {
        return;
    }
    KeepFrustumScale(screen);
}

// Walk one gfx-node list. On the on-screen list only screens that have already
// declared themselves framebuffer-canvas (bit 3) may be bypassed. On the
// offscreen list every screen is offscreen by construction, so no predicate is
// needed - and none would work anyway, because bit 3 is only set inside the
// bake itself.
void SweepGfxNodeList(uint32_t list, bool offscreenList) {
    if (!Memory::Contains(list, 0x0Cu)) {
        return;
    }
    const uint32_t linkOffset = Memory::Read16(list + kMkwGfxDrawListLinkOffset);
    // The on-screen walk also reads the menu node's parked-screen slots at
    // +0x28/+0x2C, which sit past the link words on small nodes.
    const uint32_t nodeSpan =
        std::max(linkOffset + 8u, offscreenList ? 0u : kMkwGfxNodeScreenSlots[2] + 4u);
    uint32_t node = Memory::Read32(list);
    for (int guard = 0; node != 0 && guard < 64; ++guard) {
        if (!Memory::Contains(node, nodeSpan)) {
            break;
        }
        if (offscreenList) {
            KeepFrustumScale(Memory::Read32(node + kMkwGfxOffscreenNodeScreenSlot));
        } else {
            for (const uint32_t slot : kMkwGfxNodeScreenSlots) {
                KeepFrustumScaleOnFramebufferCanvasScreen(Memory::Read32(node + slot));
            }
        }
        node = Memory::Read32(node + linkOffset + 4u);
    }
}

// Vertical expansion rides EGG::Screen's global scale, which any screen without bit 6 imports
// at projection-build time. MKW's offscreen passes only set bit 3 (fixed-size framebuffer canvas,
// record 2), so without this bypass they'd inherit the expansion and render vertically squashed.
// Re-arms every scene transition since the offscreen renderer is a per-scene singleton.
void AssertOffscreenScreenBypass() {
    SweepGfxNodeList(kMkwGfxDrawList, /*offscreenList=*/false);
    SweepGfxNodeList(kMkwGfxOffscreenList, /*offscreenList=*/true);
}

void WriteEggScreenRecord(uint32_t recordAddr, uint32_t width) {
    Memory::Write16(recordAddr, static_cast<uint16_t>(width));
    Memory::Write16(recordAddr + 0x02u,
                    static_cast<uint16_t>(MkwDynamicAspect::kEggScreenHeight));
    Memory::WriteFloat32(recordAddr + 0x04u, MkwDynamicAspect::EggHorizontalScale(width));
    Memory::WriteFloat32(recordAddr + 0x08u, 1.0f);
}

} // namespace

void Mkwii::FitCanvas(uint32_t surfaceWidth, uint32_t surfaceHeight, bool widescreen) {
    using namespace MkwDynamicAspect;
    const float referenceAspect = widescreen ? kPresentationAspect169 : kPresentationAspect43;
    const uint32_t width43 =
        EggRecordWidth(kEggRecordWidth43, surfaceWidth, surfaceHeight, referenceAspect);
    const uint32_t width169 =
        EggRecordWidth(kEggRecordWidth169, surfaceWidth, surfaceHeight);
    WriteEggScreenRecord(kEggScreenRecord43, width43);
    WriteEggScreenRecord(kEggScreenRecord169, width169);
    Memory::WriteFloat32(kEggScreenProjScaleX, 1.0f);
    Memory::WriteFloat32(kEggScreenProjScaleY,
                         VerticalExpansion(surfaceWidth, surfaceHeight, referenceAspect));
    AssertOffscreenScreenBypass();
    if (width43 == g_lastEggWidth43 && width169 == g_lastEggWidth169) {
        return;
    }
    g_lastEggWidth43 = width43;
    g_lastEggWidth169 = width169;
    CpuContext callbackCpu = GetPersistentCpuContext();
    if (Memory::Read32(kSystemManagerInstance) != 0 && Memory::Read32(kMkwGfxDrawList) != 0) {
        InvokeIndirectCpu(kMkwUpdateAllScreens, &callbackCpu);
        return;
    }
    if (Memory::Read32(kEggActiveScreenPtr) != 0) {
        InvokeIndirectCpu(kEggScreenAspectHandler, &callbackCpu);
    }
}

void Mkwii::KeepOffscreenScale() {
    AssertOffscreenScreenBypass();
}
