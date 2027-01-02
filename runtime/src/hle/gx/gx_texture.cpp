// gx_texture.cpp - Texture Object and TLUT Functions
#include "gx_internal.h"
#include "isa/big_endian.h"
#include "runtime_log.h"
#include <dolphin/gx/GXAurora.h>

// Aurora's source layout supplies the identity carried by GXLoadTexObj.
#include <../lib/gfx/texture.hpp>

#include <algorithm>
#include <cstdlib>

// Helper to write GXTexObj structure to guest memory in SDK format
// This is needed because other code may read the structure directly
static void WriteGuestTexObj(uint32_t addr, uint32_t dataAddr, uint16_t width, uint16_t height, 
                             uint32_t format, uint32_t wrapS, uint32_t wrapT, bool mipmap,
                             bool writeTlut, uint32_t tlut) {
    dataAddr = CanonicalizeGxMainRamAddress(dataAddr);
    for (int i = 0; i < 8; i++) {
        Memory::Write32(addr + i * 4, 0);
    }

    uint32_t word0 = (wrapS & 0x3u) | ((wrapT & 0x3u) << 2) | 0x10u;
    uint32_t word1 = 0;
    if (!mipmap) {
        word0 = (word0 & 0xFFFFFF10u) | (wrapS & 0x3u) | ((wrapT & 0x3u) << 2) | 0x90u;
    } else {
        word0 = (word0 & 0xFFFFFF10u) | (wrapS & 0x3u) | ((wrapT & 0x3u) << 2) |
                (((format - 8u) < 3u) ? 0xB0u : 0xD0u);
        const uint32_t maxDim = std::max<uint32_t>(width, height);
        const uint32_t maxLod = maxDim > 0 ? (31u - static_cast<uint32_t>(__builtin_clz(maxDim))) : 0u;
        word1 |= (std::min<uint32_t>(maxLod * 16u, 0xFFu) << 8);
    }

    uint32_t blockShiftX = 2;
    uint32_t blockShiftY = 2;
    uint8_t blockType = 2;
    switch (format & 0xFu) {
    case 0:
    case 8:
        blockShiftX = 3;
        blockShiftY = 3;
        blockType = 1;
        break;
    case 1:
    case 2:
    case 9:
        blockShiftX = 3;
        blockShiftY = 2;
        blockType = 2;
        break;
    case 3:
    case 4:
    case 5:
    case 10:
        blockShiftX = 2;
        blockShiftY = 2;
        blockType = 2;
        break;
    case 6:
        blockShiftX = 2;
        blockShiftY = 2;
        blockType = 3;
        break;
    case 14:
        blockShiftX = 3;
        blockShiftY = 3;
        blockType = 0;
        break;
    default:
        blockShiftX = 2;
        blockShiftY = 2;
        blockType = 2;
        break;
    }

    const uint32_t word2 =
        ((width - 1u) & 0x3FFu) |
        (((height - 1u) & 0x3FFu) << 10) |
        ((format & 0xFu) << 20);
    const uint32_t word3 = (dataAddr >> 5) & 0x00FFFFFFu;
    const uint32_t blocksX = (static_cast<uint32_t>(width) + ((1u << blockShiftX) - 1u)) >> blockShiftX;
    const uint32_t blocksY = (static_cast<uint32_t>(height) + ((1u << blockShiftY) - 1u)) >> blockShiftY;
    const uint16_t blockCount = static_cast<uint16_t>((blocksX * blocksY) & 0x7FFFu);
    uint8_t flags = mipmap ? 0x03u : 0x02u;

    Memory::Write32(addr + 0x00, word0);
    Memory::Write32(addr + 0x04, word1);
    Memory::Write32(addr + 0x08, word2);
    Memory::Write32(addr + 0x0C, word3);
    Memory::Write32(addr + 0x14, format);
    if (writeTlut) {
        Memory::Write32(addr + 0x18, tlut);
    }
    Memory::Write16(addr + 0x1C, blockCount);
    Memory::Write8(addr + 0x1E, blockType);
    Memory::Write8(addr + 0x1F, flags);
}

// SDK min-filter enum -> the hardware encoding stored in GXTexObj word0[7:5]
// (GX2HWFiltConv). Entries 6 and 7 have no SDK filter and read back as 0; the
// inverse table (HW -> SDK) lives in gx_objects.cpp.
static const uint8_t kGxToHwMinFilter[8] = {0, 4, 1, 5, 2, 6, 0, 0};

static uint32_t SetGuestFilterBits(uint32_t word, uint32_t minFilter, uint32_t magFilter) {
    return (word & ~0xf0u) | (magFilter << 4) | (kGxToHwMinFilter[minFilter] << 5);
}

// Helper to update LOD info in guest GXTexObj structure
static void WriteGuestTexObjLOD(uint32_t addr, uint32_t minFilt, uint32_t magFilt,
                                 float minLod, float maxLod, float lodBias,
                                 bool biasClamp, bool edgeLod, uint32_t maxAniso) {
    uint32_t word0 = SetGuestFilterBits(Memory::Read32(addr), minFilt, magFilt);
    
    // edge lod is inverted, bias occupies bits 9-16 and bits 17-18 reset
    int8_t biasScaled = (int8_t)(lodBias * 32.0f);
    word0 = (word0 & ~0x7FF00u) | ((edgeLod ? 0 : 1) << 8) | ((uint32_t)(uint8_t)biasScaled << 9);
    
    // bits [20:19] = maxAniso, bit [21] = biasClamp
    word0 = (word0 & ~0x380000) | ((maxAniso & 0x3) << 19) | ((biasClamp ? 1 : 0) << 21);
    
    Memory::Write32(addr + 0x00, word0);
    
    // word1: bits [7:0] = minLod * 16, bits [15:8] = maxLod * 16
    uint8_t minLodScaled = (uint8_t)(minLod * 16.0f);
    uint8_t maxLodScaled = (uint8_t)(maxLod * 16.0f);
    uint32_t word1 = Memory::Read32(addr + 0x04);
    word1 = (word1 & 0xFFFF0000) | minLodScaled | ((uint32_t)maxLodScaled << 8);
    Memory::Write32(addr + 0x04, word1);
}

// ============================================================================
// Texture Object Initialization
// ============================================================================

static uint32_t g_unsupportedFormatLogCount = 0;

// Must cover every format aurora's convert_texture() decodes; anything missing here is refused
// and never reaches aurora (GX_TF_C14X2 was once missing despite aurora decoding it, silently
// dropping C14X2 binds). GX_CTF_YUVA8 stays listed for THP EFB-copy frames, which never go through convert_texture.
static bool IsAuroraLoadableTexFormat(uint32_t fmt) noexcept {
    switch (fmt) {
    case GX_TF_I4:
    case GX_TF_I8:
    case GX_TF_IA4:
    case GX_TF_IA8:
    case GX_TF_C4:
    case GX_TF_C8:
    case GX_TF_C14X2:
    case GX_TF_RGB565:
    case GX_TF_RGB5A3:
    case GX_TF_Z8:
    case GX_TF_Z16:
    case GX_TF_Z24X8:
    case GX_TF_RGBA8:
    case GX_CTF_YUVA8:
    case GX_TF_CMPR:
        return true;
    default:
        return false;
    }
}

static GXTexWrapMode SanitizeWrapMode(uint32_t rawWrap) noexcept {
    switch (rawWrap) {
    case GX_CLAMP:
    case GX_REPEAT:
    case GX_MIRROR:
        return static_cast<GXTexWrapMode>(rawWrap);
    default:
        return GX_CLAMP;
    }
}

static GXTexFilter SanitizeMinFilter(uint32_t rawFilter) noexcept {
    switch (rawFilter) {
    case GX_NEAR:
    case GX_LINEAR:
    case GX_NEAR_MIP_NEAR:
    case GX_LIN_MIP_NEAR:
    case GX_NEAR_MIP_LIN:
    case GX_LIN_MIP_LIN:
        return static_cast<GXTexFilter>(rawFilter);
    case 6:
    case 7:
        // the sdk's two trailing conversion entries encode nearest.
        return GX_NEAR;
    default:
        return GX_LINEAR;
    }
}

static GXTexFilter SanitizeMagFilter(uint32_t rawFilter) noexcept {
    return (rawFilter == GX_LINEAR) ? GX_LINEAR : GX_NEAR;
}

static GXAnisotropy SanitizeAniso(uint32_t rawAniso) noexcept {
    switch (rawAniso) {
    case GX_ANISO_1:
    case GX_ANISO_2:
    case GX_ANISO_4:
        return static_cast<GXAnisotropy>(rawAniso);
    default:
        return GX_ANISO_4;
    }
}

static bool IsReasonableTextureDimensions(uint16_t width, uint16_t height) noexcept {
    // Hardware textures are small; reject absurd dimensions that can destabilize host texture creation.
    constexpr uint16_t kMaxDimension = 4096;
    return width > 0 && height > 0 && width <= kMaxDimension && height <= kMaxDimension;
}

static float SanitizeLodValue(float lod, float fallback) noexcept {
    if (!std::isfinite(lod)) {
        return fallback;
    }
    return std::clamp(lod, 0.0f, 10.0f);
}

static float SanitizeLodBias(float lodBias) noexcept {
    if (!std::isfinite(lodBias)) {
        return 0.0f;
    }
    return std::clamp(lodBias, -4.0f, 3.99f);
}

static void ApplyHostTexObjLod(GXTexObj* obj, const TexObjMeta& meta) {
    GXInitTexObjLOD(obj, static_cast<GXTexFilter>(meta.minFilter), static_cast<GXTexFilter>(meta.magFilter),
                    meta.minLod, meta.maxLod, meta.lodBias,
                    meta.biasClamp ? GX_TRUE : GX_FALSE, meta.edgeLod ? GX_TRUE : GX_FALSE,
                    static_cast<GXAnisotropy>(meta.maxAniso));
}

template <typename Update>
static void UpdateHostSampler(uint32_t addr, TexObjMeta& meta, Update update) {
    GXTexObj* obj = TryGetHostTexObj(addr);
    if (!obj) return;
    const auto& host = *reinterpret_cast<const GXTexObj_*>(obj);
    const auto mode0 = host.mode0;
    const auto mode1 = host.mode1;
    const auto tlut = host.tlut;
    update(obj);
    // aurora reuses the resolved sampler and palette by object id and data version.
    if (mode0 != host.mode0 || mode1 != host.mode1 || (tlut != host.tlut && IsPaletteTexFormat(meta.format))) {
        meta.needsUpload = true;
    }
}

static uint32_t ComputeMaxMipLevel(uint16_t width, uint16_t height) noexcept {
    uint32_t w = std::max<uint32_t>(1u, width);
    uint32_t h = std::max<uint32_t>(1u, height);
    uint32_t levels = 0;
    while (w > 1u || h > 1u) {
        w = std::max<uint32_t>(1u, w >> 1u);
        h = std::max<uint32_t>(1u, h >> 1u);
        ++levels;
    }
    return levels;
}

// setters update guest bytes synchronously and queue only their host arguments
template <typename Hle, typename Guest>
static void InitTexObjSplit(Hle&& hle, Guest&& guest) {
    guest();
    GxWorker::Run(std::forward<Hle>(hle));
}

static void FinishTexObjInit(uint32_t addr, uint32_t dataAddr, GXTexObj* obj) {
    const auto& host = *reinterpret_cast<const GXTexObj_*>(obj);
    // the sdk defaults indexed textures to nearest mip selection.
    if (host.has_mips() && IsPaletteTexFormat(host.format())) {
        GXInitTexObjFilter(obj, GX_LIN_MIP_NEAR, GX_LINEAR);
    }
    TexObjMeta meta{};
    meta.dataAddr = dataAddr;
    meta.width = static_cast<u16>(host.width());
    meta.height = static_cast<u16>(host.height());
    meta.format = host.format();
    meta.wrapS = host.wrap_s();
    meta.wrapT = host.wrap_t();
    meta.mipmap = host.has_mips();
    meta.tlut = host.tlut;
    meta.minFilter = host.min_filter();
    meta.magFilter = host.mag_filter();
    meta.maxLod = host.max_lod();
    meta.edgeLod = host.do_edge_lod();
    GetTexObjMeta(addr) = meta;
    MarkHostTexObjConstructed(addr);
}

extern "C" void GX__InitTexObj(uint32_t oa, uint32_t da, uint32_t w, uint32_t h, uint32_t f, uint32_t ws, uint32_t wt, uint32_t m) {
    if (w == 0 || h == 0) {
        auto* cpu = TryGetCpuContext();
        RT_LOGF(RT_TAG_GX,
                "GXInitTexObj zero size oa=0x%08X da=0x%08X w=%u h=%u f=%u ws=%u wt=%u m=%u pc=0x%08X lr=0x%08X\n",
                oa, da, w, h, f, ws, wt, m, cpu ? cpu->pc : 0u, cpu ? cpu->lr : 0u);
    }
    const uint32_t canonicalDataAddr = CanonicalizeGxMainRamAddress(da);
    InitTexObjSplit([=] {
        std::lock_guard<std::mutex> guard(g_texObjMutex);
        GXTexObj* obj = CreateHostTexObj(oa);
        GXInitTexObj(obj, GuestToHostPtr(da), (u16)w, (u16)h, (GXTexFmt)f, (GXTexWrapMode)ws, (GXTexWrapMode)wt, (GXBool)m);
        FinishTexObjInit(oa, canonicalDataAddr, obj);
    }, [=] {
        WriteGuestTexObj(oa, canonicalDataAddr, (u16)w, (u16)h, f, ws, wt, m != 0, false, 0);
    });
}

PPC_NATIVE_OVERRIDE_VOID(GXInitTexObj, GX__InitTexObj, (uint32_t oa, uint32_t da, uint32_t w, uint32_t h, uint32_t f, uint32_t ws, uint32_t wt, uint32_t m), (oa, da, w, h, f, ws, wt, m));

// ============================================================================
// Texture Object Configuration
// ============================================================================

extern "C" void GX__InitTexObjCI(uint32_t oa, uint32_t da, uint32_t w, uint32_t h, uint32_t f, uint32_t ws, uint32_t wt, uint32_t m, uint32_t tl) {
    if (w == 0 || h == 0) {
        auto* cpu = TryGetCpuContext();
        RT_LOGF(RT_TAG_GX,
                "GXInitTexObjCI zero size oa=0x%08X da=0x%08X w=%u h=%u f=%u ws=%u wt=%u m=%u tl=%u pc=0x%08X lr=0x%08X\n",
                oa, da, w, h, f, ws, wt, m, tl, cpu ? cpu->pc : 0u, cpu ? cpu->lr : 0u);
    }
    const uint32_t canonicalDataAddr = CanonicalizeGxMainRamAddress(da);
    InitTexObjSplit([=] {
        std::lock_guard<std::mutex> guard(g_texObjMutex);
        GXTexObj* obj = CreateHostTexObj(oa);
        GXInitTexObjCI(obj, GuestToHostPtr(da), (u16)w, (u16)h, (GXCITexFmt)f, (GXTexWrapMode)ws, (GXTexWrapMode)wt, (GXBool)m, tl);
        FinishTexObjInit(oa, canonicalDataAddr, obj);
    }, [=] {
        WriteGuestTexObj(oa, canonicalDataAddr, (u16)w, (u16)h, f, ws, wt, m != 0, true, tl);
        // GXInitTexObjCI clears bit1 in the flags byte; keep guest memory consistent.
        try {
            uint8_t flags = Memory::Read8(oa + 0x1F);
            Memory::Write8(oa + 0x1F, static_cast<uint8_t>(flags & 0xFD));
        } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXInitTexObjCI", e); }
    });
}

PPC_NATIVE_OVERRIDE_VOID(GXInitTexObjCI, GX__InitTexObjCI, (uint32_t oa, uint32_t da, uint32_t w, uint32_t h, uint32_t f, uint32_t ws, uint32_t wt, uint32_t m, uint32_t tl), (oa, da, w, h, f, ws, wt, m, tl));

extern "C" void GX__InitTexObjLOD(uint32_t oa, uint32_t mif, uint32_t maf, float mil, float mal, float lb, uint32_t bc, uint32_t el, uint32_t ma) {
    mif = SanitizeMinFilter(mif);
    maf = SanitizeMagFilter(maf);
    bc &= 1u;
    const float fmil = SanitizeLodValue(mil, 0.0f);
    const float fmal = SanitizeLodValue(mal, 0.0f);
    lb = SanitizeLodBias(lb);
    InitTexObjSplit([=] {
        std::lock_guard<std::mutex> guard(g_texObjMutex);
        TexObjMeta& meta = GetTexObjMeta(oa);
        meta.minFilter=mif; meta.magFilter=maf; meta.minLod=fmil; meta.maxLod=fmal; meta.lodBias=lb; meta.biasClamp=(bc!=0); meta.edgeLod=(el!=0); meta.maxAniso=ma;
        UpdateHostSampler(oa, meta, [&](GXTexObj* obj) { ApplyHostTexObjLod(obj, meta); });
    }, [=] {
        WriteGuestTexObjLOD(oa, mif, maf, fmil, fmal, lb, bc != 0, el != 0, ma);
    });
}

PPC_NATIVE_OVERRIDE_VOID(GXInitTexObjLOD, GX__InitTexObjLOD, (uint32_t oa, uint32_t mif, uint32_t maf, float mil, float mal, float lb, uint32_t bc, uint32_t el, uint32_t ma), (oa, mif, maf, mil, mal, lb, bc, el, ma));

extern "C" void GX__InitTexObjWrapMode(uint32_t oa, uint32_t ws, uint32_t wt) {
    InitTexObjSplit([=] {
        std::lock_guard<std::mutex> guard(g_texObjMutex);
        TexObjMeta& meta = GetTexObjMeta(oa);
        meta.wrapS = ws;
        meta.wrapT = wt;
        UpdateHostSampler(oa, meta, [&](GXTexObj* obj) {
            GXInitTexObjWrapMode(obj, (GXTexWrapMode)ws, (GXTexWrapMode)wt);
        });
    }, [=] {
        try {
            uint32_t word0 = Memory::Read32(oa + 0x00);
            word0 = (word0 & ~0xFu) | (ws & 0x3u) | ((wt & 0x3u) << 2);
            Memory::Write32(oa + 0x00, word0);
        } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXInitTexObjWrapMode", e); }
    });
}

PPC_NATIVE_OVERRIDE_VOID(GXInitTexObjWrapMode, GX__InitTexObjWrapMode, (uint32_t oa, uint32_t ws, uint32_t wt), (oa, ws, wt));

extern "C" void GX__InitTexObjTlut(uint32_t oa, uint32_t tl) {
    InitTexObjSplit([=] {
        std::lock_guard<std::mutex> guard(g_texObjMutex);
        TexObjMeta& meta = GetTexObjMeta(oa);
        meta.tlut = tl;
        UpdateHostSampler(oa, meta, [&](GXTexObj* obj) { GXInitTexObjTlut(obj, tl); });
    }, [=] {
        // Keep guest GXTexObj coherent for later GXLoadTexObj from memory.
        try {
            Memory::Write32(oa + 0x18, tl);
        } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXInitTexObjTlut", e); }
    });
}

PPC_NATIVE_OVERRIDE_VOID(GXInitTexObjTlut, GX__InitTexObjTlut, (uint32_t oa, uint32_t tl), (oa, tl));

// GXInitTexObjFilter - sets mag/min filter modes
extern "C" void GX__InitTexObjFilter(uint32_t oa, uint32_t minFilter, uint32_t magFilter) {
    minFilter = SanitizeMinFilter(minFilter & 7);
    magFilter = SanitizeMagFilter(magFilter);
    InitTexObjSplit([=] {
        std::lock_guard<std::mutex> guard(g_texObjMutex);
        TexObjMeta& meta = GetTexObjMeta(oa);
        meta.minFilter = minFilter;
        meta.magFilter = magFilter;
        UpdateHostSampler(oa, meta, [&](GXTexObj* obj) {
            GXInitTexObjFilter(obj, static_cast<GXTexFilter>(minFilter), static_cast<GXTexFilter>(magFilter));
        });
    }, [=] {
        try {
            Memory::Write32(oa, SetGuestFilterBits(Memory::Read32(oa), minFilter, magFilter));
        } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXInitTexObjFilter", e); }
    });
}

PPC_NATIVE_OVERRIDE_VOID(GXInitTexObjFilter, GX__InitTexObjFilter, (uint32_t oa, uint32_t minFilter, uint32_t magFilter), (oa, minFilter, magFilter));

// GXInitTexObjLODBias - sets LOD bias value
extern "C" void GX__InitTexObjLODBias(uint32_t oa, float bias) {
    const float clampedBias = SanitizeLodBias(bias);

    InitTexObjSplit([=] {
        std::lock_guard<std::mutex> guard(g_texObjMutex);
        TexObjMeta& meta = GetTexObjMeta(oa);
        meta.lodBias = clampedBias;
        UpdateHostSampler(oa, meta, [&](GXTexObj* obj) { GXInitTexObjLODBias(obj, clampedBias); });
    }, [=] {
        // Update guest GXTexObj word0 with bias (scale by 32, store in bits [16:9])
        try {
            uint32_t word0 = Memory::Read32(oa + 0x00);
            int8_t biasScaled = static_cast<int8_t>(clampedBias * 32.0f);
            word0 = (word0 & 0xFFFE01FF) | ((static_cast<uint32_t>(static_cast<uint8_t>(biasScaled)) & 0xFF) << 9);
            Memory::Write32(oa + 0x00, word0);
        } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXInitTexObjLODBias", e); }
    });
}

PPC_NATIVE_OVERRIDE_VOID(GXInitTexObjLODBias, GX__InitTexObjLODBias, (uint32_t oa, float bias), (oa, bias));

// any value the game likes, not always a pointer. only the game reads it back.
extern "C" void GX__InitTexObjUserData(uint32_t oa, uint32_t userData) {
    WriteGuest32(oa + 0x10, userData, "GXInitTexObjUserData");
}

PPC_NATIVE_OVERRIDE_VOID(GXInitTexObjUserData, GX__InitTexObjUserData,
              (uint32_t oa, uint32_t userData), (oa, userData));

// ============================================================================
// Texture Loading
// ============================================================================

// A refused GXLoadTexObj must not leave the previous material's texture bound in that TEV
// slot (rejection paths used to just return, so draws sampled stale, unrelated art). Bind
// aurora's empty texture instead: null image data resolves to a 1x1 transparent placeholder,
// which is also the correct result for the common case of an intentionally-transparent hide texture.
static void BindUnloadableTexturePlaceholder(uint32_t tid) {
    if (tid >= g_boundTexMaps.size()) {
        return;
    }
    // Callers hold g_texObjMutex, so this initialization is serialized.
    static GXTexObj s_placeholder{};
    static bool s_placeholderReady = false;
    if (!s_placeholderReady) {
        GXInitTexObj(&s_placeholder, nullptr, 1, 1, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
        s_placeholderReady = true;
    }
    g_boundTexMaps[tid] = {};
    GXLoadTexObj(&s_placeholder, (GXTexMapID)tid);
}

static void BindHostTexObj(uint32_t oa, uint32_t tid, GXTexObj* obj, const TexObjMeta& meta,
                           bool forceBind = false) {
    const auto& hostObj = *reinterpret_cast<const GXTexObj_*>(obj);
    BoundTexInfo binding{};
    static_cast<GxTextureBindingContract::SamplerState&>(binding) = meta;
    binding.objAddr = oa;
    binding.dataAddr = CanonicalizeGxMainRamAddress(meta.dataAddr);
    binding.texObjId = hostObj.texObjId;
    binding.texDataVersion = hostObj.texDataVersion;
    if (std::exchange(g_listMayHaveBoundTextures, false)) g_boundTexMaps = {};
    if (forceBind || !GxTextureBindingContract::SameBinding(g_boundTexMaps[tid], binding)) {
        GXLoadTexObj(obj, (GXTexMapID)tid);
        g_boundTexMaps[tid] = binding;
    }
}

static void LoadTexObjImpl(uint32_t oa, uint32_t tid) {
    static uint32_t s_invalidMetaLogCount = 0;
    static uint32_t s_invalidTidLogCount = 0;
    static uint32_t s_invalidDimLogCount = 0;
    static uint32_t s_hostExceptionLogCount = 0;
    static uint32_t s_metaLookupLogCount = 0;
    static uint32_t s_unknownFormatLogCount = 0;
    static uint32_t s_invalidDataLogCount = 0;
    std::lock_guard<std::mutex> guard(g_texObjMutex);

    if (tid >= g_boundTexMaps.size()) {
        if (s_invalidTidLogCount < 128) {
            RT_LOGF(RT_TAG_GX, "GXLoadTexObj: invalid tex map id %u (oa=0x%08X)\n", tid, oa);
            ++s_invalidTidLogCount;
        }
        return;
    }
    
    if (TexObjSlot* slot = TryGetValidatedTexObjSlot(oa)) {
        try {
            BindHostTexObj(oa, tid, slot->host->PublicPtr(), *slot);
        } catch (const std::exception& ex) {
            slot->validatedLoad.Invalidate();
            if (s_hostExceptionLogCount++ < 64) {
                RT_LOGF(RT_TAG_GX, "GXLoadTexObj rejected reason=host-exception (%s) oa=0x%08X tid=%u\n",
                        ex.what(), oa, tid);
            }
            BindUnloadableTexturePlaceholder(tid);
        } catch (...) {
            slot->validatedLoad.Invalidate();
            if (s_hostExceptionLogCount++ < 64) {
                RT_LOGF(RT_TAG_GX, "GXLoadTexObj rejected reason=host-exception-unknown oa=0x%08X tid=%u\n", oa, tid);
            }
            BindUnloadableTexturePlaceholder(tid);
        }
        return;
    }

    // Check if we have metadata for this texture, or try to extract it from guest memory
    TexObjMeta meta;
    if (!TryGetOrExtractTexObjMeta(oa, meta)) {
        if (s_metaLookupLogCount++ < 64) {
            RT_LOGF(RT_TAG_GX,
                    "GXLoadTexObj rejected reason=no-metadata oa=0x%08X tid=%u\n", oa, tid);
        }
        BindUnloadableTexturePlaceholder(tid);
        return;
    }

    if (meta.dataAddr == 0 || meta.width == 0 || meta.height == 0) {
        if (s_invalidMetaLogCount++ < 64) {
            RT_LOGF(RT_TAG_GX,
                    "GXLoadTexObj rejected reason=invalid-meta oa=0x%08X tid=%u data=0x%08X %ux%u\n",
                    oa, tid, meta.dataAddr, meta.width, meta.height);
        }
        BindUnloadableTexturePlaceholder(tid);
        return;
    }
    if (!IsReasonableTextureDimensions(meta.width, meta.height)) {
        if (s_invalidDimLogCount++ < 128) {
            RT_LOGF(RT_TAG_GX,
                    "GXLoadTexObj rejected reason=bad-dimensions oa=0x%08X tid=%u %ux%u fmt=0x%X\n",
                    oa, tid, meta.width, meta.height, meta.format);
        }
        BindUnloadableTexturePlaceholder(tid);
        return;
    }
    // One gate, two reasons: every aurora-loadable format is also a known one,
    // so a separate IsKnownTexFormat rejection could never fire on anything this
    // check would let through. The reason string still distinguishes "GX has no
    // such format" from "aurora cannot decode it", which is what triage needs.
    if (!IsAuroraLoadableTexFormat(meta.format)) {
        const bool known = IsKnownTexFormat(meta.format);
        uint32_t& logCount = known ? g_unsupportedFormatLogCount : s_unknownFormatLogCount;
        if (logCount++ < 128) {
            RT_LOGF(RT_TAG_GX,
                    "GXLoadTexObj rejected reason=%s oa=0x%08X tid=%u fmt=0x%X %ux%u\n",
                    known ? "unsupported-format" : "unknown-format", oa, tid, meta.format,
                    meta.width, meta.height);
        }
        BindUnloadableTexturePlaceholder(tid);
        return;
    }
    const float maxMipLevel = static_cast<float>(ComputeMaxMipLevel(meta.width, meta.height));
    const float minLodSafe = SanitizeLodValue(meta.minLod, 0.0f);
    float maxLodSafe = SanitizeLodValue(meta.maxLod, minLodSafe);
    maxLodSafe = std::min(maxLodSafe, maxMipLevel);
    const float clampedMinLodSafe = std::min(minLodSafe, maxLodSafe);
    const float lodBiasSafe = SanitizeLodBias(meta.lodBias);
    const uint8_t maxLod = (maxLodSafe > 0.0f) ? ((maxLodSafe > 255.0f) ? 255u : static_cast<uint8_t>(maxLodSafe)) : 0u;
    const uint32_t size = GXGetTexBufferSize(meta.width, meta.height, meta.format, (GXBool)meta.mipmap, maxLod);
    if (size == 0 || !Memory::Contains(meta.dataAddr, size)) {
        if (s_invalidDataLogCount++ < 64) {
            auto* cpu = TryGetCpuContext();
            RT_LOGF(RT_TAG_GX,
                    "GXLoadTexObj rejected reason=data-out-of-range "
                    "oa=0x%08X tid=%u data=0x%08X size=0x%X %ux%u fmt=0x%X mip=%u maxLod=%u pc=0x%08X lr=0x%08X\n",
                    oa, tid, meta.dataAddr, size, meta.width, meta.height, meta.format,
                    meta.mipmap ? 1u : 0u, static_cast<uint32_t>(maxLod),
                    cpu ? cpu->pc : 0u, cpu ? cpu->lr : 0u);
        }
        BindUnloadableTexturePlaceholder(tid);
        return;
    }
    const GXTexWrapMode wrapS = SanitizeWrapMode(meta.wrapS);
    const GXTexWrapMode wrapT = SanitizeWrapMode(meta.wrapT);
    const GXTexFilter minFilter = SanitizeMinFilter(meta.minFilter);
    const GXTexFilter magFilter = SanitizeMagFilter(meta.magFilter);
    const GXAnisotropy maxAnisoSafe = SanitizeAniso(meta.maxAniso);
    meta.wrapS = static_cast<uint32_t>(wrapS);
    meta.wrapT = static_cast<uint32_t>(wrapT);
    meta.minFilter = static_cast<uint32_t>(minFilter);
    meta.magFilter = static_cast<uint32_t>(magFilter);
    meta.maxAniso = static_cast<uint32_t>(maxAnisoSafe);
    meta.minLod = clampedMinLodSafe;
    meta.maxLod = maxLodSafe;
    meta.lodBias = lodBiasSafe;
    
    // Check if host texture object exists, create if needed
    GXTexObj* obj = TryGetHostTexObj(oa);
    const bool isPalette = IsPaletteTexFormat(meta.format);
    bool needsInit = (obj == nullptr);
    const auto metaIt = g_TexObjMeta.find(oa);
    if (!needsInit && metaIt != g_TexObjMeta.end()) {
        const TexObjMeta& cached = metaIt->second;
        if (cached.width != meta.width || cached.height != meta.height || cached.format != meta.format ||
            cached.wrapS != meta.wrapS || cached.wrapT != meta.wrapT || cached.mipmap != meta.mipmap ||
            cached.minFilter != meta.minFilter || cached.magFilter != meta.magFilter ||
            cached.minLod != meta.minLod || cached.maxLod != meta.maxLod ||
            cached.lodBias != meta.lodBias || cached.biasClamp != meta.biasClamp ||
            cached.edgeLod != meta.edgeLod || cached.maxAniso != meta.maxAniso ||
            cached.tlut != meta.tlut) {
            needsInit = true;
        }
    }
    bool tlutChanged = false;
    bool textureDataUploaded = false;
    try {
        if (needsInit) {
            if (!obj) {
                obj = CreateHostTexObj(oa);
            }
            void* dp = GuestToHostPtr(meta.dataAddr, size);
            if (dp) {
                if (isPalette) {
                    GXInitTexObjCI(obj, dp, meta.width, meta.height, (GXCITexFmt)meta.format,
                                   wrapS, wrapT,
                                   meta.mipmap ? GX_TRUE : GX_FALSE, meta.tlut);
                } else {
                    GXInitTexObj(obj, dp, meta.width, meta.height, (GXTexFmt)meta.format,
                                 wrapS, wrapT,
                                 meta.mipmap ? GX_TRUE : GX_FALSE);
                }
                ApplyHostTexObjLod(obj, meta);
            }
            MarkHostTexObjConstructed(oa);
            // Write through GetTexObjMeta so the DCStoreRange interval index is
            // told this entry's backing may have moved.
            GetTexObjMeta(oa) = meta;
        } else if (isPalette && metaIt != g_TexObjMeta.end() && metaIt->second.tlut != meta.tlut) {
            GXInitTexObjTlut(obj, meta.tlut);
            GetTexObjMeta(oa).tlut = meta.tlut;
            tlutChanged = true;
        }

        const void* dp = GuestToHostPtr(meta.dataAddr, size);
        if (dp && meta.needsUpload) {
            GXInitTexObjData(obj, dp);
            meta.needsUpload = false;
            textureDataUploaded = true;
        }
        GetTexObjMeta(oa) = meta;
        BindHostTexObj(oa, tid, obj, meta, needsInit || tlutChanged || textureDataUploaded);
        MarkTexObjLoadValidated(oa);
    } catch (const std::exception& ex) {
        if (s_hostExceptionLogCount++ < 64) {
            RT_LOGF(RT_TAG_GX,
                    "GXLoadTexObj rejected reason=host-exception (%s) oa=0x%08X tid=%u fmt=0x%X %ux%u data=0x%08X\n",
                    ex.what(), oa, tid, meta.format, meta.width, meta.height, meta.dataAddr);
        }
        BindUnloadableTexturePlaceholder(tid);
        return;
    } catch (...) {
        if (s_hostExceptionLogCount++ < 64) {
            RT_LOGF(RT_TAG_GX,
                    "GXLoadTexObj rejected reason=host-exception-unknown oa=0x%08X tid=%u fmt=0x%X %ux%u data=0x%08X\n",
                    oa, tid, meta.format, meta.width, meta.height, meta.dataAddr);
        }
        BindUnloadableTexturePlaceholder(tid);
        return;
    }
}

static uint32_t DefaultTlutRegion(uint32_t gxData, uint32_t slot) {
    // hle gxinit leaves the callback empty. a guest callback can use other storage.
    if (slot >= kMaxTluts || Memory::Read32(gxData + 0x51c) != 0) return 0;
    return gxData + 0x3d8 + slot * 16;
}

static void LoadTexObj(uint32_t oa, uint32_t region, uint32_t tid) {
    std::optional<TexObjBytes> bytes;
    uint32_t tlut = UINT32_MAX;
    const uint32_t bank = (tid & 3u) | ((tid & 4u) << 3);
    if (oa != 0 && tid < g_boundTexMaps.size()) {
        try {
            bytes = CaptureTexObjBytes(oa);
            if (IsDisplayListActive() && !((*bytes)[0x1f] & 2)) {
                tlut = BigEndian::Read32(bytes->data() + 0x18);
                const auto gd = Memory::Read32(kGXDataPtrAddr);
                const auto desc = gd ? DefaultTlutRegion(gd, tlut) : 0;
                if (desc && Memory::Read32(desc) >> 24 == 0x65) tlut = Memory::Read32(desc + 4);
            }
            // the sdk overwrites the register ids. keep the worker's sampler key independent of the map.
            constexpr uint8_t ids[] = {0x80, 0x84, 0x88, 0x94};
            for (uint32_t i = 0; i < std::size(ids); ++i) {
                auto& id = (*bytes)[4 * i];
                if (id != (ids[i] | bank)) Memory::Write8(oa + 4 * i, ids[i] | bank);
                id = ids[i];
            }
            if (region) {
                Memory::Write8(region, 0x8c | bank);
                Memory::Write8(region + 4, 0x90 | bank);
            }
        } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("LoadTexObj", e); }
    }
    if (IsDisplayListActive()) {
        if (!bytes) return;
        const auto* data = bytes->data();
        AuroraGXRecordTexture(tid, BigEndian::Read32(data), BigEndian::Read32(data + 4),
                              BigEndian::Read32(data + 8), BigEndian::Read32(data + 12), tlut);
    } else {
        GxWorker::Run([oa, tid, bytes] {
            if (bytes) {
                TexObjSnapshotScope snapshot(oa, *bytes);
                LoadTexObjImpl(oa, tid);
            } else {
                LoadTexObjImpl(oa, tid);
            }
        });
    }
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            if (bytes) {
                // automatic texture coordinate scaling reads these two register shadows
                Memory::Write32(gd + 0x564u + tid * 4, BigEndian::Read32(bytes->data() + 8) | (bank << 24));
                Memory::Write32(gd + 0x584u + tid * 4, BigEndian::Read32(bytes->data()) | (bank << 24));
                if (((*bytes)[0x1f] & 2) == 0) {
                    const auto tlut = DefaultTlutRegion(gd, BigEndian::Read32(bytes->data() + 0x18));
                    if (tlut) Memory::Write8(tlut + 4, 0x98 | bank);
                }
            }
            Memory::Write32(gd + 0x5FCu, Memory::Read32(gd + 0x5FCu) | 1u);
            Memory::Write16(gd + 2, 0);
        }
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("LoadTexObj registers", e); }
}

extern "C" void GX__LoadTexObj(uint32_t oa, uint32_t tid) {
    LoadTexObj(oa, 0, tid);
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadTexObj, GX__LoadTexObj, (uint32_t oa, uint32_t tid), (oa, tid));

extern "C" void GX__LoadTexObjPreLoaded(uint32_t oa, uint32_t region, uint32_t tid) {
    LoadTexObj(oa, region, tid);
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadTexObjPreLoaded, GX__LoadTexObjPreLoaded, (uint32_t oa, uint32_t region, uint32_t tid), (oa, region, tid));

// ============================================================================
// Texture Object Getters
// ============================================================================

extern "C" void GX__GetTexObjAll(uint32_t oa, uint32_t dp, uint32_t wp, uint32_t hp, uint32_t fp, uint32_t wsp, uint32_t wtp, uint32_t mp) {
    const auto meta = ExtractTexObjMetaFromGuest(oa);
    if (dp) Memory::Write32(dp, meta.dataAddr);
    if (wp) Memory::Write16(wp, meta.width);
    if (hp) Memory::Write16(hp, meta.height);
    if (fp) Memory::Write32(fp, meta.format);
    if (wsp) Memory::Write32(wsp, meta.wrapS);
    if (wtp) Memory::Write32(wtp, meta.wrapT);
    if (mp) Memory::Write8(mp, meta.mipmap ? 1 : 0);
}
PPC_NATIVE_OVERRIDE_VOID(GXGetTexObjAll, GX__GetTexObjAll, (uint32_t oa, uint32_t dp, uint32_t wp, uint32_t hp, uint32_t fp, uint32_t wsp, uint32_t wtp, uint32_t mp), (oa, dp, wp, hp, fp, wsp, wtp, mp));

extern "C" void GX__GetTexObjLODAll(uint32_t oa, uint32_t mifp, uint32_t mafp, uint32_t milp, uint32_t malp, uint32_t lbp, uint32_t bcp, uint32_t elp, uint32_t map) {
    // the renderer may have clamped the sampler to the available mip levels
    const auto meta = ExtractTexObjMetaFromGuest(oa);
    if (mifp) Memory::Write32(mifp, meta.minFilter);
    if (mafp) Memory::Write32(mafp, meta.magFilter);
    if (milp) Memory::WriteFloat32(milp, meta.minLod);
    if (malp) Memory::WriteFloat32(malp, meta.maxLod);
    if (lbp) Memory::WriteFloat32(lbp, meta.lodBias);
    if (bcp) Memory::Write8(bcp, meta.biasClamp ? 1 : 0);
    if (elp) Memory::Write8(elp, meta.edgeLod ? 1 : 0);
    if (map) Memory::Write32(map, meta.maxAniso);
}
PPC_NATIVE_OVERRIDE_VOID(GXGetTexObjLODAll, GX__GetTexObjLODAll, (uint32_t oa, uint32_t mifp, uint32_t mafp, uint32_t milp, uint32_t malp, uint32_t lbp, uint32_t bcp, uint32_t elp, uint32_t map), (oa, mifp, mafp, milp, malp, lbp, bcp, elp, map));

// ============================================================================
// TLUT (Texture Lookup Table)
// ============================================================================

static constexpr uint32_t kTlutLoadRegister = 0x64000000u;

extern "C" void GX__InitTlutObj(uint32_t object, uint32_t data, uint32_t format, uint32_t entries) {
    // nw4r copies and compares these words before loading a palette
    try {
        Memory::Write32(object, (format & 3u) << 10);
        Memory::Write32(object + 4, kTlutLoadRegister | ((data >> 5) & 0x00ffffffu));
        Memory::Write16(object + 8, static_cast<uint16_t>(entries));
        GxWorker::Run([object] {
            std::lock_guard guard(g_tlutObjMutex);
            if (auto it = g_TlutObjMeta.find(object); it != g_TlutObjMeta.end()) {
                it->second.dirty = true;
            }
        });
    } catch (const Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_GX, "GXInitTlutObj", e);
    }
}
PPC_NATIVE_OVERRIDE_VOID(GXInitTlutObj, GX__InitTlutObj, (uint32_t oa, uint32_t da, uint32_t f, uint32_t e), (oa, da, f, e));

static void LoadTlutImpl(uint32_t object, uint32_t slot, const TlutObjMeta& palette) {
    std::lock_guard guard(g_tlutObjMutex);
    const auto it = g_TlutObjMeta.find(object);
    if (it == g_TlutObjMeta.end() || it->second.dirty ||
        it->second.dataAddr != palette.dataAddr || it->second.entries != palette.entries ||
        it->second.format != palette.format) {
        if (!ValidateTlutData(object, palette)) return;
        auto* host = CreateHostTlutObj(object);
        GXInitTlutObj(host, GuestToHostPtr(palette.dataAddr), static_cast<GXTlutFmt>(palette.format), palette.entries);
        MarkHostTlutObjConstructed(object);
        GetTlutObjMeta(object) = palette;
    }
    GXLoadTlut(GetHostTlutObj(object), static_cast<GXTlut>(slot));
}

extern "C" void GX__LoadTlut(uint32_t object, uint32_t slot) {
    if (slot >= kMaxTluts) {
        RT_LOGF(RT_TAG_GX, "GXLoadTlut: invalid TLUT index %u (oa=0x%08X)\n", slot, object);
        return;
    }
    try {
        // the guest may reuse this descriptor before the worker gets to it
        const uint32_t source = Memory::Read32(object + 4);
        if ((source & 0xff000000u) != kTlutLoadRegister) return;
        // default gx regions start at 0xc0000 and 0xe0000, in 512-byte units above 0x80000
        const uint32_t region = slot < 16 ? 0x200u + slot * 16 : 0x300u + (slot - 16) * 64;
        const uint32_t control = Memory::Read32(object);
        const uint32_t entryWord = Memory::Read32(object + 8);
        const uint32_t tlut = (control & ~0x3ffu) | region;
        Memory::Write32(object, tlut);
        const TlutObjMeta palette{
            .dataAddr = (source & 0x00ffffffu) << 5,
            .entries = static_cast<uint16_t>(entryWord >> 16),
            .format = (control >> 10) & 3u,
            .dirty = false,
        };
        if (IsDisplayListActive()) {
            const uint32_t lines = (palette.entries + 15u) / 16u;
            if (lines && lines <= 1024) {
                WriteDisplayListData(GX_CMD_LOAD_BP_REG, 1);
                WriteDisplayListData(source, 4);
                WriteDisplayListData(GX_CMD_LOAD_BP_REG, 1);
                WriteDisplayListData(0x65000000u | (lines << 10) | region, 4);
            }
        } else {
            GxWorker::Run([object, slot, palette] { LoadTlutImpl(object, slot, palette); });
        }
        const uint32_t gxData = Memory::Read32(kGXDataPtrAddr);
        if (gxData) {
            Memory::Write16(gxData + 2, 0);
            if (const auto dest = DefaultTlutRegion(gxData, slot)) {
                // the default region holds the load command followed by the whole descriptor.
                const uint32_t lines = slot < 16 ? 16u : 64u;
                Memory::Write32(dest, 0x65000000u | (lines << 10) | region);
                Memory::Write32(dest + 4, tlut);
                Memory::Write32(dest + 8, source);
                Memory::Write32(dest + 12, entryWord);
            }
        }
    } catch (const Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_GX, "GXLoadTlut", e);
    }
}
PPC_NATIVE_OVERRIDE_VOID(GXLoadTlut, GX__LoadTlut, (uint32_t oa, uint32_t tl), (oa, tl));

// ============================================================================
// Texture Invalidation and Coordinate Control
// ============================================================================

extern "C" void GX__InvalidateTexAll() {
    GX_DEFER_CALL0(GX__InvalidateTexAll);
    // Real GX invalidates its internal texture cache here. Aurora forwards the
    // invalidate to the renderer, which keeps unchanged source uploads hot but
    // revalidates reused guest buffers before serving cached texture handles.
    GXInvalidateTexAll();
}
PPC_NATIVE_OVERRIDE_VOID(GXInvalidateTexAll, GX__InvalidateTexAll, (), ());

extern "C" void GX__SetTexCoordScaleManually(uint32_t c, uint32_t en, uint32_t ss, uint32_t ts) { GxWorker::Run([c, en, ss, ts] { GXSetTexCoordScaleManually((GXTexCoordID)c, (GXBool)en, (u16)ss, (u16)ts); }); try{ uint32_t gd=Memory::Read32(kGXDataPtrAddr); if(gd){ Memory::Write32(gd+0x5E4u, (Memory::Read32(gd+0x5E4u)&~(1u<<c))|((en&1u)<<c)); if(en){ uint32_t sa=gd+0x108u+c*4u, ta=gd+0x128u+c*4u; Memory::Write32(sa, (Memory::Read32(sa)&0xFFFF0000u)|((ss-1)&0xFFFFu)); Memory::Write32(ta, (Memory::Read32(ta)&0xFFFF0000u)|((ts-1)&0xFFFFu)); Memory::Write16(gd+2, 0); } } }catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXSetTexCoordScaleManually", e); } }
PPC_NATIVE_OVERRIDE_VOID(GXSetTexCoordScaleManually, GX__SetTexCoordScaleManually, (uint32_t c, uint32_t en, uint32_t ss, uint32_t ts), (c, en, ss, ts));

extern "C" void GX__SetTexCoordBias(uint32_t c, uint32_t se, uint32_t te) { GxWorker::Run([c, se, te] { GXSetTexCoordBias((GXTexCoordID)c, (GXBool)se, (GXBool)te); }); try{ uint32_t gd=Memory::Read32(kGXDataPtrAddr); if(gd){ uint32_t sa=gd+0x108u+c*4u, ta=gd+0x128u+c*4u; Memory::Write32(sa, (Memory::Read32(sa)&0xFFFEFFFFu)|((se&1u)<<16)); Memory::Write32(ta, (Memory::Read32(ta)&0xFFFEFFFFu)|((te&1u)<<16)); if(Memory::Read32(gd+0x5E4u)&(1u<<c)) Memory::Write16(gd+2, 0); } }catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXSetTexCoordBias", e); } }
PPC_NATIVE_OVERRIDE_VOID(GXSetTexCoordBias, GX__SetTexCoordBias, (uint32_t c, uint32_t se, uint32_t te), (c, se, te));
