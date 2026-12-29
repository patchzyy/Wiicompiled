// gx_lighting.cpp - Lighting and Channel Control
#include "gx_stream_common.h"
#include "runtime_log.h"

#include <bit>
#include <cstdio>
#include <dolphin/gd/GDLight.h>

namespace {

// GXLightObj is an opaque 64-byte guest object. The Revolution SDK leaves
// three words at the front unused, then stores the exact 13 XF light words
// loaded by GXLoadLightObjImm. Aurora's host-side GXLightObj implementation is
// compact (it starts at color), so a guest pointer must never be passed to the
// host implementation directly.
constexpr uint32_t kLightObjSize = 0x40;
constexpr uint32_t kColorOffset = 0x0c;
constexpr uint32_t kAttnAOffset = 0x10;
constexpr uint32_t kAttnKOffset = 0x1c;
constexpr uint32_t kPositionOffset = 0x28;
constexpr uint32_t kDirectionOffset = 0x34;

uint32_t LightingGXData() {
    if (!kGXDataPtrAddr || !IsGuestSymbolKnown(kGXDataPtrAddr)) return 0;
    const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
    return gd && Memory::Contains(gd, 0x600) ? gd : 0;
}

void MarkLightingDirty(uint32_t gd, uint32_t bits) {
    Memory::Write32(gd + 0x5fc, Memory::Read32(gd + 0x5fc) | bits);
}

bool ValidateGuestLightObj(uint32_t addr, const char* operation) {
    if (addr != 0 && Memory::Contains(addr, kLightObjSize)) {
        return true;
    }
    RT_LOGF(RT_TAG_GX, "%s: invalid GXLightObj @0x%08X\n", operation, addr);
    std::fflush(stderr);
    return false;
}

float ReadGuestLightFloat(uint32_t addr, uint32_t offset) {
    return Memory::ReadFloat32(addr + offset);
}

void InitializeHostLightFromGuest(GXLightObj& host, uint32_t guestAddr) {
    GXInitLightColor(&host, DecodeGxColor(Memory::Read32(guestAddr + kColorOffset)));
    GXInitLightAttn(
        &host,
        ReadGuestLightFloat(guestAddr, kAttnAOffset + 0),
        ReadGuestLightFloat(guestAddr, kAttnAOffset + 4),
        ReadGuestLightFloat(guestAddr, kAttnAOffset + 8),
        ReadGuestLightFloat(guestAddr, kAttnKOffset + 0),
        ReadGuestLightFloat(guestAddr, kAttnKOffset + 4),
        ReadGuestLightFloat(guestAddr, kAttnKOffset + 8));
    GXInitLightPos(
        &host,
        ReadGuestLightFloat(guestAddr, kPositionOffset + 0),
        ReadGuestLightFloat(guestAddr, kPositionOffset + 4),
        ReadGuestLightFloat(guestAddr, kPositionOffset + 8));

    // GXInitLightDir negates its arguments before storing them. The guest
    // object already contains those stored XF direction components.
    GXInitLightDir(
        &host,
        -ReadGuestLightFloat(guestAddr, kDirectionOffset + 0),
        -ReadGuestLightFloat(guestAddr, kDirectionOffset + 4),
        -ReadGuestLightFloat(guestAddr, kDirectionOffset + 8));
}

} // namespace

// ============================================================================
// Light Object Load
// ============================================================================

extern "C" void GX__LoadLightObjImm(uint32_t la, uint32_t lid) {
    if (!ValidateGuestLightObj(la, "GXLoadLightObjImm")) return;
    // the sdk keeps three bits of the highest set bit index, including -1 for zero.
    const uint32_t slot = (std::bit_width(lid) - 1u) & 7u;
    if (IsDisplayListActive()) {
        std::array<uint32_t, 16> words{};
        for (uint32_t i = kColorOffset / 4; i < words.size(); ++i) {
            words[i] = Memory::Read32(la + i * 4);
        }
        WriteDisplayListData(GxCmd::GX_LOAD_XF_REG_CMD, 1);
        WriteDisplayListData(0x000f0000u | (XF_LIGHT_ID + slot * 16), 4);
        for (uint32_t word : words) WriteDisplayListData(word, 4);
    } else {
        GXLightObj host{};
        InitializeHostLightFromGuest(host, la);
        GxWorker::Run([host, slot]() mutable { GXLoadLightObjImm(&host, static_cast<GXLightID>(1u << slot)); });
    }
    if (const auto gd = LightingGXData()) Memory::Write16(gd + 2, 1);
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadLightObjImm, GX__LoadLightObjImm, (uint32_t la, uint32_t lid), (la, lid));

// ============================================================================
// Channel Control
// ============================================================================

static void SetChannelColor(uint32_t c, uint32_t cp, bool material) {
    if (c > GX_COLOR1A1) return;
    EnsureAuroraFrameActive();
    const bool alphaOnly = c == GX_ALPHA0 || c == GX_ALPHA1;
    const uint32_t rgba = alphaOnly ? Memory::Read8(cp + 3) : Memory::Read32(cp);
    if (const auto gd = LightingGXData()) {
        const uint32_t index = c & 1u;
        const uint32_t addr = gd + (material ? 0xb0 : 0xa8) + index * 4;
        const uint32_t mask = alphaOnly ? 0xffu : c <= GX_COLOR1 ? 0xffffff00u : 0xffffffffu;
        Memory::Write32(addr, (Memory::Read32(addr) & ~mask) | (rgba & mask));
        MarkLightingDirty(gd, (material ? 0x400u : 0x100u) << index);
    }
    GxWorker::Run([c, material, color = DecodeGxColor(rgba)] {
        if (material) GXSetChanMatColor(static_cast<GXChannelID>(c), color);
        else GXSetChanAmbColor(static_cast<GXChannelID>(c), color);
    });
}

extern "C" void GX__SetChanAmbColor(uint32_t c, uint32_t cp) {
    SetChannelColor(c, cp, false);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetChanAmbColor, GX__SetChanAmbColor, (uint32_t c, uint32_t cp), (c, cp));

extern "C" void GX__SetChanMatColor(uint32_t c, uint32_t cp) {
    SetChannelColor(c, cp, true);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetChanMatColor, GX__SetChanMatColor, (uint32_t c, uint32_t cp), (c, cp));

extern "C" void GX__SetNumChans(uint32_t n) {
    n &= 7u;
    if (const auto gd = LightingGXData()) {
        const uint32_t mode = Memory::Read32(gd + 0x254);
        Memory::Write32(gd + 0x254, (mode & ~0x70u) | (n << 4));
        MarkLightingDirty(gd, 0x01000004u);
    }
    GxWorker::Run([n] { GXSetNumChans(static_cast<u8>(n)); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetNumChans, GX__SetNumChans, (uint32_t n), (n));

extern "C" void GX__SetChanCtrl(uint32_t ch, uint32_t en, uint32_t as, uint32_t ms, uint32_t lm, uint32_t df, uint32_t af) {
    const bool combined = ch == GX_COLOR0A0 || ch == GX_COLOR1A1;
    const uint32_t index = ch & 3u;
    en &= 1u;
    as &= 1u;
    ms &= 1u;
    lm &= 0xffu;
    df = af == GX_AF_SPEC ? 0u : df & 3u;
    if (af > GX_AF_NONE) af = GX_AF_SPOT;
    if (const auto gd = LightingGXData()) {
        const uint32_t control = XF_REG_CHAN_CTRL(ms, en, lm & 0xf, as, df,
                                                  af != GX_AF_NONE, af != GX_AF_SPEC, lm >> 4);
        Memory::Write32(gd + 0xb8 + index * 4, control);
        if (combined) Memory::Write32(gd + 0xc0 + index * 4, control);
        MarkLightingDirty(gd, (combined ? 0x5000u : 0x1000u) << index);
    }
    GxWorker::Run([=] {
        GXSetChanCtrl(static_cast<GXChannelID>(combined ? ch : index), en != 0,
                      static_cast<GXColorSrc>(as), static_cast<GXColorSrc>(ms), lm,
                      static_cast<GXDiffuseFn>(df), static_cast<GXAttnFn>(af));
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetChanCtrl, GX__SetChanCtrl, (uint32_t ch, uint32_t en, uint32_t as, uint32_t ms, uint32_t lm, uint32_t df, uint32_t af), (ch, en, as, ms, lm, df, af));
