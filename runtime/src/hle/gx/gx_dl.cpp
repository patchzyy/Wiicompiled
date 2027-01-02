#include "gx_internal.h"
#include "gx_stream_common.h"
#include "gx_cp_decode.h"
#include "gx_vtx_shadow.h"
#include "gx_dl_cache.h"
#include "isa/big_endian.h"

#include <dolphin/gx/GXAurora.h>

#include <bit>
#include <cstdlib>
#include <new>
#include <optional>
#include <string_view>

static_assert(GxVtxShadow::kMaxWorkerCachedListBytes == GxDisplayListScanCache::kMaxSourceBytes,
              "the vertex-table copy compares the lists this cache skips by write generation only");

namespace aurora::gx::fifo {
bool in_display_list();
bool submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t vtxCount,
                     uint32_t vertexBytes);
}
extern "C" bool AuroraDisplayListNeedsPromptPublish(const void* data, uint32_t size);

namespace {

// Opcode constants and the stream helpers this file shares with gx_fifo.cpp /
// gx_vertex.cpp; see gx_stream_common.h.
using namespace GxCmd;
using namespace GxStream;
using GxCpDecode::ApplyCpRegWrite;
using GxCpDecode::SameVtxAttrFmt;

constexpr size_t kDlScanCacheMaxEntries = 8192;
constexpr size_t kDlScanCacheMaxStoredBytes = 8u * 1024u * 1024u;

// Byte footprint of one vertex of the currently configured layout. Indexed attributes are
// sized before the matrix-attribute check here (unlike BuildScanVertexLayout), but a
// GX_INDEX16 matrix attribute is impossible on real hardware so both are unreachable.
static uint32_t CalcDLVertexSize(GXVtxFmt vtxfmt) {
    uint32_t size = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = g_hleGxState.vtxDesc[attr];
        if (type == GX_NONE) continue;
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        if (type == GX_INDEX8) size += (attr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
        else if (type == GX_INDEX16) size += ((attr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u) * 2u;
        else if (type == GX_DIRECT) {
            size += DirectAttrByteSize(static_cast<GXAttr>(attr), fmt, /*matrixAttrIsOneByte=*/true,
                                       /*fallbackComps=*/0u);
        }
    }
    return size;
}

static void ApplyAuroraVtxDesc();
static uint32_t GetIndexedAttrElementSizeBytes(GXAttr attr, const VtxAttrFmt& fmt);
static void ApplyAuroraVtxAttrFmtForDisplayList(GXVtxFmt fmt, bool mixed);
static void SyncAppliedVtxStateFromHleReal();
static void SubmitLytDrawPacket(const uint8_t* packet, uint32_t packetBytes);

static inline uint8_t ScaleLytAlpha(uint8_t alpha, uint32_t modulate) {
    const int32_t product = static_cast<int32_t>(alpha) * static_cast<int32_t>(modulate & 0xFFu);
    const int32_t magic = static_cast<int32_t>(0x80808081u);
    int32_t quotient = static_cast<int32_t>((static_cast<int64_t>(magic) * product) >> 32);
    quotient = static_cast<int32_t>(quotient + product) >> 7;
    quotient += (static_cast<uint32_t>(quotient) >> 31);
    return static_cast<uint8_t>(quotient);
}

static inline uint32_t ReadLytColor(uint32_t colorAddr, int index) {
    return Memory::Read32(colorAddr + static_cast<uint32_t>(index * 4));
}

static inline uint32_t ReadModulatedLytColor(uint32_t colorAddr, int index, uint32_t alpha) {
    const uint32_t addr = colorAddr + static_cast<uint32_t>(index * 4);
    const uint8_t r = Memory::Read8(addr);
    const uint8_t g = Memory::Read8(addr + 1);
    const uint8_t b = Memory::Read8(addr + 2);
    uint8_t a = Memory::Read8(addr + 3);
    if ((alpha & 0xFFu) != 0xFFu) {
        a = ScaleLytAlpha(a, alpha);
    }
    return (static_cast<uint32_t>(r) << 24) |
           (static_cast<uint32_t>(g) << 16) |
           (static_cast<uint32_t>(b) << 8) |
           static_cast<uint32_t>(a);
}

// An nw4r::lyt quad as read on the game thread: texcoords are 8 sets of 4 corners x (s, t).
struct LytQuad {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int texCoordCount = 0;
    std::array<float, 8 * 4 * 2> texCoords{};
    bool hasColors = false;
    std::array<uint32_t, 4> colors{};
};

static inline void AppendLytTexCoords(uint8_t* packet, uint32_t& pos, const LytQuad& quad,
                                      uint32_t cornerOffset) {
    for (int i = 0; i < quad.texCoordCount; ++i) {
        const size_t at = static_cast<size_t>(i) * 8u + cornerOffset / 4u;
        BigEndian::AppendFloat32(packet, pos, quad.texCoords[at]);
        BigEndian::AppendFloat32(packet, pos, quad.texCoords[at + 1]);
    }
}

static inline void AppendLytQuadVertex(uint8_t* packet, uint32_t& pos, float x, float y, const LytQuad& quad,
                                       uint32_t cornerOffset, int colorIndex) {
    BigEndian::AppendFloat32(packet, pos, x);
    BigEndian::AppendFloat32(packet, pos, y);
    if (quad.hasColors) {
        BigEndian::Append32(packet, pos, quad.colors[colorIndex]);
    }
    AppendLytTexCoords(packet, pos, quad, cornerOffset);
}

// The four corners of an nw4r::lyt quad, in the order GX_QUADS expects, with
// each corner's texcoord byte offset and colour index. The winding order is
// load-bearing and both emit paths below share this one copy of it.
static inline void AppendLytQuadVertices(uint8_t* packet, uint32_t& pos, const LytQuad& quad) {
    AppendLytQuadVertex(packet, pos, quad.x0, quad.y0, quad, 0, 0);
    AppendLytQuadVertex(packet, pos, quad.x1, quad.y0, quad, 8, 1);
    AppendLytQuadVertex(packet, pos, quad.x1, quad.y1, quad, 24, 3);
    AppendLytQuadVertex(packet, pos, quad.x0, quad.y1, quad, 16, 2);
}

static bool CanSubmitLytDrawDirect(int texCoordCount, const uint32_t* colors) {
    if (texCoordCount < 0 || texCoordCount > 8) {
        return false;
    }
    const auto& posFmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][GX_VA_POS];
    if (g_hleGxState.vtxDesc[GX_VA_POS] != GX_DIRECT ||
        posFmt.cnt != GX_POS_XY ||
        posFmt.type != GX_F32) {
        return false;
    }

    const bool hasColors = colors != nullptr;
    const auto& clrFmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][GX_VA_CLR0];
    if (hasColors) {
        if (g_hleGxState.vtxDesc[GX_VA_CLR0] != GX_DIRECT ||
            clrFmt.cnt != GX_CLR_RGBA ||
            clrFmt.type != GX_RGBA8) {
            return false;
        }
    } else if (g_hleGxState.vtxDesc[GX_VA_CLR0] != GX_NONE) {
        return false;
    }

    if (g_hleGxState.vtxDesc[GX_VA_NRM] != GX_NONE ||
        g_hleGxState.vtxDesc[GX_VA_CLR1] != GX_NONE) {
        return false;
    }

    for (int attr = GX_VA_PNMTXIDX; attr <= GX_VA_TEX7MTXIDX; ++attr) {
        if (g_hleGxState.vtxDesc[attr] != GX_NONE) {
            return false;
        }
    }

    for (int i = 0; i < 8; ++i) {
        const GXAttr attr = static_cast<GXAttr>(GX_VA_TEX0 + i);
        const auto& fmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][attr];
        if (i < texCoordCount) {
            if (g_hleGxState.vtxDesc[attr] != GX_DIRECT ||
                fmt.cnt != GX_TEX_ST ||
                fmt.type != GX_F32) {
                return false;
            }
        } else if (g_hleGxState.vtxDesc[attr] != GX_NONE) {
            return false;
        }
    }

    return true;
}

static bool SubmitLytDrawDirect(const LytQuad& quad) {
    if (!CanSubmitLytDrawDirect(quad.texCoordCount, quad.hasColors ? quad.colors.data() : nullptr)) {
        return false;
    }


    EnsureAuroraFrameActive();

    ApplyAuroraVtxDesc();

    ApplyAuroraVtxAttrFmtForDisplayList(GX_VTXFMT0, false);

    EnsureDefaultGxAlphaCompare();


    std::array<uint8_t, 4u * (8u + 4u + 8u * 8u)> vertices{};
    uint32_t pos = 0;
    AppendLytQuadVertices(vertices.data(), pos, quad);

    if (!aurora::gx::fifo::submit_raw_draw(GX_QUADS, GX_VTXFMT0, vertices.data(), 4, pos)) {
        return false;
    }
    GXMarkFrameWork();

    SyncAppliedVtxStateFromHleReal();
    return true;
}

static void EmitLytQuad(const LytQuad& quad) {
    if (SubmitLytDrawDirect(quad)) {
        return;
    }

    std::array<uint8_t, 3u + 4u * (8u + 4u + 8u * 8u)> packet{};
    uint32_t pos = 0;
    packet[pos++] = GX_DRAW_QUADS_CMD | GX_VTXFMT0;
    BigEndian::Append16(packet.data(), pos, 4);
    AppendLytQuadVertices(packet.data(), pos, quad);
    SubmitLytDrawPacket(packet.data(), pos);
}

static inline void EmitLytDrawQuad(uint32_t posAddr, uint32_t sizeAddr, int texCoordCount,
                                   uint32_t texCoordAddr, const uint32_t* colors) {
    // GX has exactly 8 texture coordinates, so nw4r::lyt cannot ask for more; the packet buffer
    // is sized for that maximum.
    if (texCoordCount > 8) {
        return;
    }
    LytQuad quad;
    quad.x0 = Memory::ReadFloat32(posAddr);
    quad.y0 = Memory::ReadFloat32(posAddr + 4);
    // The casts pin the arithmetic to PPC single precision regardless of the
    // host's FLT_EVAL_METHOD.
    quad.x1 = static_cast<float>(quad.x0 + Memory::ReadFloat32(sizeAddr));
    quad.y1 = static_cast<float>(quad.y0 - Memory::ReadFloat32(sizeAddr + 4));
    quad.texCoordCount = std::max(texCoordCount, 0);
    for (int i = 0; i < quad.texCoordCount; ++i) {
        for (uint32_t f = 0; f < 8; ++f) {
            quad.texCoords[static_cast<size_t>(i) * 8u + f] =
                Memory::ReadFloat32(texCoordAddr + static_cast<uint32_t>(i * 32) + f * 4u);
        }
    }
    if (colors != nullptr) {
        quad.hasColors = true;
        std::copy(colors, colors + 4, quad.colors.begin());
    }
    EnsureAuroraFrameActive();
    GxWorker::Run([quad] { EmitLytQuad(quad); });
}

static uint32_t SubmitDLVertex(const uint8_t* ptr, GXVtxFmt vtxfmt, const GXAttrType* sourceVtxDesc) {
    uint32_t offset = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = sourceVtxDesc[attr]; if (type == GX_NONE) continue;
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        if (type == GX_INDEX8) {
            const uint32_t indexCount = (gxAttr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
            if (gxAttr == GX_VA_NRM && indexCount == 3u) {
                const uint32_t indices[3] = {ptr[offset], ptr[offset + 1], ptr[offset + 2]};
                SubmitIndexedNormalNBT3(indices, fmt);
            } else {
                SubmitIndexedAttribute(gxAttr, ptr[offset]);
            }
            offset += indexCount;
        }
        else if (type == GX_INDEX16) {
            const uint32_t indexCount = (gxAttr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
            if (gxAttr == GX_VA_NRM && indexCount == 3u) {
                const uint32_t indices[3] = {
                    ReadBE16(ptr + offset),
                    ReadBE16(ptr + offset + 2),
                    ReadBE16(ptr + offset + 4),
                };
                SubmitIndexedNormalNBT3(indices, fmt);
            } else {
                SubmitIndexedAttribute(gxAttr, ReadBE16(ptr + offset));
            }
            offset += indexCount * 2u;
        }
        else if (type == GX_DIRECT) {
            float comps[9]{};
            switch (attr) {
            case GX_VA_PNMTXIDX: {
                const u8 idx = ptr[offset];
                offset += 1;
                GXMatrixIndex1u8(gxAttr, idx);
                break;
            }
            case GX_VA_TEX0MTXIDX: case GX_VA_TEX1MTXIDX: case GX_VA_TEX2MTXIDX:
            case GX_VA_TEX3MTXIDX: case GX_VA_TEX4MTXIDX: case GX_VA_TEX5MTXIDX:
            case GX_VA_TEX6MTXIDX: case GX_VA_TEX7MTXIDX:
                GXMatrixIndex1u8(gxAttr, ptr[offset]);
                offset += 1;
                break;
            case GX_VA_POS: {
                int count = static_cast<int>(AttrCompCount(GX_VA_POS, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            case GX_VA_NRM: {
                int count = static_cast<int>(AttrCompCount(GX_VA_NRM, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            case GX_VA_CLR0: case GX_VA_CLR1: {
                GXColor color{};
                DecodeColorBytes(ptr + offset, fmt.type, fmt.cnt, color);
                offset += ColorByteSize(fmt.type, fmt.cnt);
                if (fmt.cnt == GX_CLR_RGB) GXColor3u8(color.r, color.g, color.b); else GXColor4u8(color.r, color.g, color.b, color.a);
                break;
            }
            case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3: case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7: {
                // All eight GX_VA_TEXn share one component layout.
                int count = static_cast<int>(AttrCompCount(GX_VA_TEX0, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            default: break;
            }
        }
    }
    return offset;
}

static void ApplyAuroraVtxStateForDlBegin(GXVtxFmt fmt) {
    // Only this publish site latches the format into the HLE state; the FIFO and
    // immediate-mode sites have already done it by the time they publish.
    g_hleGxState.currentVtxFmt = fmt;

    PublishAuroraVtxState(fmt);
}


// The tables are raw bytes so that one which is not captured is not written either: the state's own
// types would fill in a few KB of defaults first.
struct HleGxVertexStateSnapshot {
    GXAttrType vtxDesc[26];
    std::byte vtxAttrFmt[8][sizeof(VtxAttrFmt[26])];
    std::byte vtxArray[sizeof(HleGxState::VtxArray[26])];
    GXVtxFmt currentVtxFmt;
    uint64_t vtxLayoutHash;
    bool vtxLayoutHashDirty;
    // Bit per vtxAttrFmt row carried in this snapshot.
    uint32_t vtxAttrFmtRows;
    bool hasVtxDesc;
    bool hasVtxArray;
    bool hasCurrentVtxFmt;
};

constexpr uint32_t kAllVtxAttrFmtRows = 0xFFu;

static void CaptureGxVertexState(HleGxVertexStateSnapshot& snapshot) {
    std::memcpy(snapshot.vtxDesc, g_hleGxState.vtxDesc, sizeof(snapshot.vtxDesc));
    std::memcpy(snapshot.vtxAttrFmt, g_hleGxState.vtxAttrFmt, sizeof(snapshot.vtxAttrFmt));
    std::memcpy(snapshot.vtxArray, g_hleGxState.vtxArray, sizeof(snapshot.vtxArray));
    snapshot.currentVtxFmt = g_hleGxState.currentVtxFmt;
    snapshot.vtxLayoutHash = g_hleGxState.vtxLayoutHash;
    snapshot.vtxLayoutHashDirty = g_hleGxState.vtxLayoutHashDirty;
    snapshot.vtxAttrFmtRows = kAllVtxAttrFmtRows;
    snapshot.hasVtxDesc = true;
    snapshot.hasVtxArray = true;
    snapshot.hasCurrentVtxFmt = true;
}

static void RestoreGxVertexState(const HleGxVertexStateSnapshot& snapshot) {
    if (snapshot.hasVtxDesc) {
        std::memcpy(g_hleGxState.vtxDesc, snapshot.vtxDesc, sizeof(snapshot.vtxDesc));
    }
    if (snapshot.vtxAttrFmtRows == kAllVtxAttrFmtRows) {
        std::memcpy(g_hleGxState.vtxAttrFmt, snapshot.vtxAttrFmt, sizeof(snapshot.vtxAttrFmt));
    } else {
        for (uint32_t fmt = 0; fmt < 8; ++fmt) {
            if ((snapshot.vtxAttrFmtRows & (1u << fmt)) == 0) {
                continue;
            }
            std::memcpy(g_hleGxState.vtxAttrFmt[fmt], snapshot.vtxAttrFmt[fmt],
                        sizeof(snapshot.vtxAttrFmt[fmt]));
        }
    }
    if (snapshot.hasVtxArray) {
        std::memcpy(g_hleGxState.vtxArray, snapshot.vtxArray, sizeof(snapshot.vtxArray));
    }
    if (snapshot.hasCurrentVtxFmt) {
        g_hleGxState.currentVtxFmt = snapshot.currentVtxFmt;
    }
    g_hleGxState.vtxLayoutHash = snapshot.vtxLayoutHash;
    g_hleGxState.vtxLayoutHashDirty = snapshot.vtxLayoutHashDirty;
    // The wholesale desc/attr-fmt overwrite above bypasses the per-field change
    // checks that normally bump this, so mirrors must be told to resync.
    ++g_hleGxState.vtxStateGeneration;
}

struct ScanAttrStep {
    GXAttr attr = GX_VA_NULL;
    uint32_t offset = 0;
    uint32_t size = 0;
    bool indexed = false;
    bool index16 = false;
};

struct ScanLayoutCacheEntry {
    // Only the indexed steps are consumed (ScanDLVerticesMaxIndices); the scan
    // has no use for the direct ones beyond their contribution to vertexSize.
    std::array<ScanAttrStep, 26> indexedSteps{};
    uint32_t indexedStepCount = 0;
    uint32_t vertexSize = 0;
    uint32_t version = 0;
    uint32_t generation = 0;
    bool valid = false;
};


struct DlCpWrite {
    uint8_t reg = 0;
    uint32_t value = 0;
};


static void CaptureGxVertexStateForCpWrites(HleGxVertexStateSnapshot& snapshot,
                                            const std::vector<DlCpWrite>& writes) {
    snapshot.vtxAttrFmtRows = 0;
    snapshot.hasVtxDesc = false;
    snapshot.hasVtxArray = false;
    snapshot.hasCurrentVtxFmt = false;
    for (const auto& write : writes) {
        const uint8_t reg = write.reg;
        if (reg == 0x50 || reg == 0x60) {
            snapshot.hasVtxDesc = true;
        } else if (reg >= 0x70 && reg <= 0x77) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x70);
        } else if (reg >= 0x80 && reg <= 0x87) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x80);
        } else if (reg >= 0x90 && reg <= 0x97) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x90);
        } else if (reg >= 0xA0 && reg <= 0xBF) {
            snapshot.hasVtxArray = true;
        }
    }
    if (snapshot.hasVtxDesc) {
        std::memcpy(snapshot.vtxDesc, g_hleGxState.vtxDesc, sizeof(snapshot.vtxDesc));
    }
    for (uint32_t fmt = 0; fmt < 8; ++fmt) {
        if ((snapshot.vtxAttrFmtRows & (1u << fmt)) == 0) {
            continue;
        }
        std::memcpy(snapshot.vtxAttrFmt[fmt], g_hleGxState.vtxAttrFmt[fmt],
                    sizeof(snapshot.vtxAttrFmt[fmt]));
    }
    if (snapshot.hasVtxArray) {
        std::memcpy(snapshot.vtxArray, g_hleGxState.vtxArray, sizeof(snapshot.vtxArray));
    }
    snapshot.vtxLayoutHash = g_hleGxState.vtxLayoutHash;
    snapshot.vtxLayoutHashDirty = g_hleGxState.vtxLayoutHashDirty;
}

struct DlScanCacheEntry {
    std::array<uint32_t, GX_VA_MAX_ATTR> maxIdx{};
    std::array<bool, GX_VA_MAX_ATTR> sawIdx{};
    std::array<uint32_t, GX_VA_MAX_ATTR> maxXfIdx{};
    std::array<uint32_t, GX_VA_MAX_ATTR> maxXfBytes{};
    std::array<bool, GX_VA_MAX_ATTR> sawXfIdx{};
    GXVtxFmt dlVtxFmt = GX_MAX_VTXFMT;
    bool dlVtxFmtMixed = false;
    bool dlHasNestedDl = false;
    bool dlHasArrayStateWrites = false;
    bool dlHasCpWrites = false;
    bool scanOk = false;
    bool needsFlatten = false;
    bool flattenOk = false;
};

// The fields a probe validates come first, next to the cache key, so a probe reads one cache line
// of the record.
struct DlScanCacheRecord {
    uint32_t listAddr = 0;
    uint32_t nbytes = 0;
    uint64_t layoutHash = 0;
    uint64_t contentDigest = 0;
    uint64_t writeGeneration = GxGuestWrite::kUntracked;
    bool byDigest = false;
    bool streamIsSource = false;
    // Whether Aurora must publish stream at once (AuroraDisplayListNeedsPromptPublish)
    bool promptPublish = false;
    DlScanCacheEntry result{};
    std::vector<DlCpWrite> cpWrites{};
    std::vector<uint8_t> stream{};
};

using DlScanCacheState = GxDisplayListScanCache::BoundedCache<DlScanCacheRecord>;

static uint64_t HashScanLayoutState() {
    if (!g_hleGxState.vtxLayoutHashDirty) {
        return g_hleGxState.vtxLayoutHash;
    }
    g_hleGxState.vtxLayoutHash =
        GxDisplayListScanCache::HashVtxLayout(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt);
    g_hleGxState.vtxLayoutHashDirty = false;
    return g_hleGxState.vtxLayoutHash;
}

static DlScanCacheState& DlScanCache() {
    static thread_local DlScanCacheState s_cache{kDlScanCacheMaxEntries, kDlScanCacheMaxStoredBytes};
    return s_cache;
}

static thread_local GxDisplayListScanCache::RegisterListMemo s_registerLists;

static void StoreDlScanCache(uint32_t listAddr, uint32_t nbytes, uint64_t layoutHash,
                             uint64_t contentDigest, uint64_t writeGeneration,
                             const DlScanCacheEntry& entry,
                             std::vector<DlCpWrite>&& cpWrites, const uint8_t* stream,
                             uint32_t streamBytes, bool streamIsSource, bool promptPublish) try {
    auto& s_cache = DlScanCache();
    const uint64_t key = GxDisplayListScanCache::MakeIdentityKey(listAddr, nbytes, layoutHash);
    DlScanCacheRecord record{};
    record.result = entry;
    record.byDigest = GxVtxShadow::ListMemo::ComparesByDigest(nbytes, entry.dlVtxFmt != GX_MAX_VTXFMT);
    record.listAddr = CanonicalizeGxMainRamAddress(listAddr);
    record.nbytes = nbytes;
    record.layoutHash = layoutHash;
    record.contentDigest = contentDigest;
    // Sampled before capture so later write notifications force revalidation.
    record.writeGeneration = writeGeneration;
    record.cpWrites = std::move(cpWrites);
    record.streamIsSource = streamIsSource;
    record.promptPublish = promptPublish;
    if (streamBytes != 0) {
        record.stream.assign(stream, stream + streamBytes);
    }
    const size_t incomingBytes = record.stream.size() + record.cpWrites.size() * sizeof(DlCpWrite);
    s_cache.Insert(key, std::move(record), incomingBytes);
} catch (const std::bad_alloc&) {
    // The current draw still has its scan results and stream.
    static std::atomic_flag logged;
    if (!logged.test_and_set()) RT_LOGF(RT_TAG_GX, "not enough memory to cache a display list\n");
}

static void BuildScanVertexLayout(GXVtxFmt vtxfmt, std::array<ScanAttrStep, 26>& indexedSteps,
                                  uint32_t& indexedStepCount, uint32_t& vertexSize) {
    indexedStepCount = 0;
    vertexSize = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = g_hleGxState.vtxDesc[attr];
        if (type == GX_NONE) {
            continue;
        }
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        ScanAttrStep step{};
        step.attr = gxAttr;
        step.offset = vertexSize;
        if (IsMatrixIndexAttr(gxAttr)) {
            step.size = 1;
        } else if (type == GX_INDEX8) {
            step.size = (gxAttr == GX_VA_NRM) ? NormalIndexCount(g_hleGxState.vtxAttrFmt[vtxfmt][attr]) : 1u;
            step.indexed = true;
        } else if (type == GX_INDEX16) {
            step.size = ((gxAttr == GX_VA_NRM) ? NormalIndexCount(g_hleGxState.vtxAttrFmt[vtxfmt][attr]) : 1u) * 2u;
            step.indexed = true;
            step.index16 = true;
        } else if (type == GX_DIRECT) {
            // Matrix attributes are handled above, so this reports 0 for them.
            step.size = DirectAttrByteSize(gxAttr, g_hleGxState.vtxAttrFmt[vtxfmt][attr],
                                           /*matrixAttrIsOneByte=*/false, /*fallbackComps=*/0u);
        }
        if (step.size == 0) {
            continue;
        }
        if (step.indexed) {
            indexedSteps[indexedStepCount++] = step;
        }
        // Every step contributes to the vertex stride, indexed or not: the
        // offsets the indexed steps carry are relative to the whole vertex.
        vertexSize += step.size;
    }
}

static const ScanLayoutCacheEntry& GetScanVertexLayout(GXVtxFmt vtxfmt,
                                                       std::array<ScanLayoutCacheEntry, 8>& cache,
                                                       uint32_t version,
                                                       uint32_t generation) {
    auto& entry = cache[static_cast<uint32_t>(vtxfmt)];
    if (entry.valid && entry.version == version && entry.generation == generation) {
        return entry;
    }
    BuildScanVertexLayout(vtxfmt, entry.indexedSteps, entry.indexedStepCount, entry.vertexSize);
    entry.version = version;
    entry.generation = generation;
    entry.valid = true;
    return entry;
}

static void ScanDLVerticesMaxIndices(const uint8_t* ptr, uint16_t vtxCount,
                                     const std::array<ScanAttrStep, 26>& steps, uint32_t stepCount,
                                     uint32_t vertexSize,
                                     std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                     std::array<bool, GX_VA_MAX_ATTR>& sawIdx) {
    if (stepCount == 0) {
        return;
    }
    const uint8_t* vertex = ptr;
    for (uint16_t v = 0; v < vtxCount; ++v, vertex += vertexSize) {
        for (uint32_t i = 0; i < stepCount; ++i) {
            const auto& step = steps[i];
            const int attr = static_cast<int>(step.attr);
            const uint32_t indexSize = step.index16 ? 2u : 1u;
            const uint32_t indexCount = std::max(1u, step.size / indexSize);
            for (uint32_t indexIdx = 0; indexIdx < indexCount; ++indexIdx) {
                const uint8_t* indexPtr = vertex + step.offset + indexIdx * indexSize;
                const uint32_t index = step.index16 ? ReadBE16(indexPtr) : *indexPtr;
                if (!sawIdx[attr] || index > maxIdx[attr]) {
                    maxIdx[attr] = index;
                    sawIdx[attr] = true;
                }
            }
        }
    }
}


static void AppendBytes(std::vector<uint8_t>& out, const uint8_t* data, uint32_t count) {
    out.insert(out.end(), data, data + count);
}

template <class Visitor>
static bool WalkDisplayList(const uint8_t* data, uint32_t nbytes, Visitor& visitor, int depth) {
    if (depth > Visitor::kMaxDepth) {
        return false;
    }
    uint32_t pos = 0;
    while (pos < nbytes) {
        const uint8_t* const cmdPtr = data + pos;
        const uint8_t cmd = data[pos++];
        if (cmd == GX_NOP_CMD) {
            if (!visitor.OnNop(cmd)) return false;
            continue;
        }
        if (cmd == GX_LOAD_BP_REG_CMD) {
            if (pos + 4u > nbytes) return false;
            if (!visitor.OnBpReg(cmdPtr, ReadBE32(data + pos))) return false;
            pos += 4u;
            continue;
        }
        const uint8_t opcode = cmd & GX_OPCODE_MASK_CMD;
        if (opcode == GX_LOAD_CP_REG_CMD) {
            if (pos + 5u > nbytes) return false;
            const uint8_t reg = GxCpDecode::CanonicalReg(data[pos]);
            if (!visitor.OnCpReg(cmdPtr, reg, ReadBE32(data + pos + 1))) return false;
            pos += 5u;
            continue;
        }
        if (opcode == GX_LOAD_XF_REG_CMD) {
            // Overflow-safe spelling of "pos + 4 <= nbytes && pos + payload <= nbytes".
            if (pos > nbytes || nbytes - pos < 4u) return false;
            const uint16_t count = ReadBE16(data + pos);
            const uint32_t payloadBytes = 4u + (static_cast<uint32_t>(count) + 1u) * 4u;
            if (payloadBytes > nbytes - pos) return false;
            if (!visitor.OnXfReg(cmdPtr, payloadBytes)) return false;
            pos += payloadBytes;
            continue;
        }
        if (opcode >= GX_LOAD_INDX_A_CMD && opcode <= GX_LOAD_INDX_D_CMD) {
            if (pos + 4u > nbytes) return false;
            if (!visitor.OnIndexedXf(cmdPtr, cmd, ReadBE32(data + pos))) return false;
            pos += 4u;
            continue;
        }
        // let the interpreter consume the one-byte metrics command. aurora masks it to a list call.
        if (IsDisplayListCall(cmd)) {
            if (pos + 8u > nbytes) return false;
            const uint32_t addr = ReadBE32(data + pos);
            const uint32_t size = ReadBE32(data + pos + 4);
            pos += 8u;
            if (!visitor.OnCallDisplayList(addr, size, depth)) return false;
            continue;
        }
        if (opcode == GX_CMD_INVL_VC_CMD) {
            if (!visitor.OnInvalidateVertexCache(cmd)) return false;
            continue;
        }
        if constexpr (Visitor::kHandlesDraw) {
            if (IsDrawOpcode(opcode)) {
                const GXVtxFmt vtxfmt = static_cast<GXVtxFmt>(cmd & GX_VAT_MASK_CMD);
                // Resolved before the count bounds check: the index scan latches
                // the list's vertex format here, and for the other two this is a
                // pure function of the current layout.
                const uint32_t vertexSize = visitor.DrawVertexSize(vtxfmt);
                if (pos + 2u > nbytes) return false;
                const uint16_t vtxCount = ReadBE16(data + pos);
                pos += 2u;
                uint32_t payloadBytes = static_cast<uint32_t>(vtxCount) * vertexSize;
                if (pos + payloadBytes > nbytes) return false;
                if (!visitor.OnDraw(cmdPtr, opcode, vtxfmt, vtxCount, data + pos, payloadBytes)) {
                    return false;
                }
                pos += payloadBytes;
                continue;
            }
        }
        if (!visitor.OnUnknownCommand(cmd)) return false;
    }
    return true;
}

// Does this list carry anything that can produce geometry? Anything the walker
// cannot model counts as "yes", which is why every hook that would have to look
// at a payload just fails the walk instead.
struct DlMayContainDrawVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = false;

    bool OnNop(uint8_t) { return true; }
    bool OnBpReg(const uint8_t*, uint32_t) { return true; }
    // CP writes must reach the HLE vertex state, and indexed XF loads need their
    // array resolved, so neither may be passed through raw.
    bool OnCpReg(const uint8_t*, uint8_t, uint32_t) { return false; }
    bool OnXfReg(const uint8_t*, uint32_t) { return true; }
    bool OnIndexedXf(const uint8_t*, uint8_t, uint32_t) { return false; }
    bool OnInvalidateVertexCache(uint8_t) { return true; }
    // Draw opcodes reach this too (kHandlesDraw is false): a draw opcode, or a
    // command byte this walker does not model, both mean "assume it draws".
    bool OnUnknownCommand(uint8_t) { return false; }
    // Aurora skips nested calls, so the child has to be flattened.
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int) { return addr == 0 || size == 0; }
};

static bool DisplayListMayContainDraw(const uint8_t* data, uint32_t nbytes) {
    DlMayContainDrawVisitor visitor;
    return !WalkDisplayList(data, nbytes, visitor, 0);
}

// Interpreter fallback
struct DlInterpretVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = true;

    bool OnNop(uint8_t) { return true; }
    bool OnInvalidateVertexCache(uint8_t) { GXInvalidateVtxCache(); return true; }
    bool OnUnknownCommand(uint8_t) { return true; }
    bool OnCpReg(const uint8_t* packet, uint8_t, uint32_t) {
        GxCpDecode::ExecuteCpPacket(packet);
        return true;
    }
    bool OnBpReg(const uint8_t* packet, uint32_t) { ExecuteBpPacket(packet); return true; }
    bool OnXfReg(const uint8_t* cmdPtr, uint32_t payloadBytes) {
        CallXfLoads(cmdPtr, 1u + payloadBytes);
        return true;
    }
    bool OnIndexedXf(const uint8_t* cmdPtr, uint8_t cmd, uint32_t value) {
        ExecuteIndexedXfPacket(cmdPtr, cmd, value);
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (addr == 0 || size == 0) return true;
        const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        if (!nested) return true;
        DlInterpretVisitor child;
        WalkDisplayList(nested, size, child, depth + 1);
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) { return CalcDLVertexSize(vtxfmt); }
    bool OnDraw(const uint8_t*, uint8_t opcode, GXVtxFmt vtxfmt, uint16_t vtxCount,
                const uint8_t* vertices, uint32_t& payloadBytes) {
        HleGxVertexStateSnapshot drawGuestState;
        CaptureGxVertexState(drawGuestState);
        ApplyAuroraVtxStateForDlBegin(vtxfmt);
        GXBegin(OpcodeToGXPrimitive(opcode), vtxfmt, vtxCount);
        GXMarkFrameWork();
        // The per-vertex decode is what advances the cursor here, exactly as
        // before the walk was shared: report what it actually consumed rather
        // than the vtxCount * stride product the walker precomputed.
        uint32_t consumed = 0;
        for (uint16_t v = 0; v < vtxCount; ++v) {
            consumed += SubmitDLVertex(vertices + consumed, vtxfmt, drawGuestState.vtxDesc);
        }
        GXEnd();
        RestoreGxVertexState(drawGuestState);
        payloadBytes = consumed;
        return true;
    }
};

static void ParseDisplayList(const uint8_t* data, uint32_t nbytes) {
    DlInterpretVisitor visitor;
    WalkDisplayList(data, nbytes, visitor, 0);
}

struct DlIndexScanVisitor {
    static constexpr int kMaxDepth = 4;
    static constexpr bool kHandlesDraw = true;

    static std::array<ScanLayoutCacheEntry, 8>& LayoutCache() {
        static thread_local std::array<ScanLayoutCacheEntry, 8> cache;
        return cache;
    }
    static uint32_t NextLayoutGeneration() {
        static thread_local uint32_t counter = 0;
        return ++counter;
    }

    std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx;
    std::array<bool, GX_VA_MAX_ATTR>& sawIdx;
    std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx;
    std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes;
    std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx;
    GXVtxFmt* outFmt;
    uint32_t& usedRows;
    bool* outHasNestedDl;
    bool* outHasArrayStateWrites;
    bool* outHasCpWrites;
    std::vector<DlCpWrite>* outCpWrites;
    // Every walk - including each nested one - gets its own layout generation, so
    // a cached layout can only be reused inside the walk that built it.
    uint32_t layoutVersion = 1;
    uint32_t layoutGeneration = NextLayoutGeneration();
    const ScanLayoutCacheEntry* pendingLayout = nullptr;

    bool OnNop(uint8_t) { return true; }
    bool OnBpReg(const uint8_t*, uint32_t) { return true; }
    bool OnXfReg(const uint8_t*, uint32_t) { return true; }
    bool OnInvalidateVertexCache(uint8_t) { return true; }
    bool OnUnknownCommand(uint8_t) { return false; }
    bool OnCpReg(const uint8_t*, uint8_t reg, uint32_t value) {
        if (outHasCpWrites) *outHasCpWrites = true;
        // the flat stream binds arrays and publishes the final layout before its first draw.
        // interpret in order if a later write would change an earlier draw or indexed xf load.
        if (reg >= 0xA0 && reg <= 0xBF) {
            const int attr = GX_VA_POS + (reg & 0x0f);
            if (sawIdx[attr] || sawXfIdx[attr]) return false;
            if (outHasArrayStateWrites) *outHasArrayStateWrites = true;
        }
        if (outCpWrites != nullptr) outCpWrites->push_back(DlCpWrite{reg, value});
        const auto generation = g_hleGxState.vtxStateGeneration;
        ApplyCpRegWrite(reg, value);
        if (generation != g_hleGxState.vtxStateGeneration) {
            if (usedRows & GxVtxShadow::RowsForVtxTableCpReg(reg)) return false;
            ++layoutVersion;
        }
        return true;
    }
    bool OnIndexedXf(const uint8_t*, uint8_t cmd, uint32_t value) {
        const int attr =
            GX_POS_MTX_ARRAY + (((cmd & GX_OPCODE_MASK_CMD) - GX_LOAD_INDX_A_CMD) / 0x08);
        const uint32_t index = value >> 16;
        const uint32_t bytes = (((value >> 12) & 0x0fu) + 1u) * 4u;
        if (attr >= 0 && attr < GX_VA_MAX_ATTR) {
            if (!sawXfIdx[attr] || index > maxXfIdx[attr]) maxXfIdx[attr] = index;
            if (bytes > maxXfBytes[attr]) maxXfBytes[attr] = bytes;
            sawXfIdx[attr] = true;
        }
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (addr == 0 || size == 0) return true;
        if (outHasNestedDl) *outHasNestedDl = true;
        try {
            const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
            if (nested) {
                DlIndexScanVisitor child{maxIdx,         sawIdx,         maxXfIdx,
                                         maxXfBytes,     sawXfIdx,       outFmt,
                                         usedRows,       outHasNestedDl, outHasArrayStateWrites,
                                         outHasCpWrites, outCpWrites};
                if (!WalkDisplayList(nested, size, child, depth + 1)) return false;
            }
            ++layoutVersion;
        } catch (...) {
            return false;
        }
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) {
        usedRows |= GxVtxShadow::kDescRow | GxVtxShadow::FormatRow(vtxfmt);
        if (outFmt && *outFmt == GX_MAX_VTXFMT) *outFmt = vtxfmt;
        pendingLayout = &GetScanVertexLayout(vtxfmt, LayoutCache(), layoutVersion, layoutGeneration);
        return pendingLayout->vertexSize;
    }
    bool OnDraw(const uint8_t*, uint8_t, GXVtxFmt fmt, uint16_t vtxCount, const uint8_t* vertices,
                uint32_t&) {
        // one array span per attribute is computed using the first draw's format.
        if (outFmt && fmt != *outFmt) {
            for (uint32_t i = 0; i < pendingLayout->indexedStepCount; ++i) {
                const GXAttr attr = pendingLayout->indexedSteps[i].attr;
                const auto& formats = g_hleGxState.vtxAttrFmt;
                if (GetIndexedAttrElementSizeBytes(attr, formats[fmt][attr]) !=
                    GetIndexedAttrElementSizeBytes(attr, formats[*outFmt][attr])) return false;
            }
        }
        ScanDLVerticesMaxIndices(vertices, vtxCount, pendingLayout->indexedSteps,
                                 pendingLayout->indexedStepCount, pendingLayout->vertexSize, maxIdx,
                                 sawIdx);
        return true;
    }
};

static bool ScanDisplayListMaxIndices(const uint8_t* data, uint32_t nbytes,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                      std::array<bool, GX_VA_MAX_ATTR>& sawIdx,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes,
                                      std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx,
                                      GXVtxFmt* outFmt, bool* outFmtMixed, bool* outHasNestedDl,
                                      bool* outHasArrayStateWrites, bool* outHasCpWrites,
                                      std::vector<DlCpWrite>* outCpWrites) {
    uint32_t usedRows = 0;
    DlIndexScanVisitor visitor{maxIdx,         sawIdx,         maxXfIdx,
                               maxXfBytes,     sawXfIdx,       outFmt,
                               usedRows,       outHasNestedDl, outHasArrayStateWrites,
                               outHasCpWrites, outCpWrites};
    if (!WalkDisplayList(data, nbytes, visitor, 0)) return false;
    if (outFmtMixed) *outFmtMixed = std::popcount(GxVtxShadow::FormatBits(usedRows)) > 1;
    return true;
}

// Inlines nested lists into one flat command stream aurora can consume directly.
// `outVerbatim` stays true only while every consumed command is appended
// unchanged, i.e. the flattened stream is a byte-for-byte copy of the source
// list. Callers use that to hand aurora the guest bytes directly.
struct DlFlattenVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = true;

    std::vector<uint8_t>& out;
    bool skipArrayState;
    bool* outVerbatim;

    bool OnNop(uint8_t cmd) { out.push_back(cmd); return true; }
    bool OnInvalidateVertexCache(uint8_t cmd) { out.push_back(cmd); return true; }
    bool OnUnknownCommand(uint8_t) { return false; }
    bool OnBpReg(const uint8_t* cmdPtr, uint32_t) { AppendBytes(out, cmdPtr, 5); return true; }
    bool OnIndexedXf(const uint8_t* cmdPtr, uint8_t, uint32_t) { AppendBytes(out, cmdPtr, 5); return true; }
    bool OnXfReg(const uint8_t* cmdPtr, uint32_t payloadBytes) {
        AppendBytes(out, cmdPtr, 1u + payloadBytes);
        return true;
    }
    // Command byte + the 2-byte vertex count + the vertex payload.
    bool OnDraw(const uint8_t* cmdPtr, uint8_t, GXVtxFmt, uint16_t, const uint8_t*,
                uint32_t& payloadBytes) {
        AppendBytes(out, cmdPtr, 3u + payloadBytes);
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) { return CalcDLVertexSize(vtxfmt); }
    bool OnCpReg(const uint8_t* cmdPtr, uint8_t reg, uint32_t value) {
        const bool arrayBaseOrStride = (reg >= 0xA0 && reg <= 0xBF);
        if (!skipArrayState || !arrayBaseOrStride) {
            const size_t start = out.size();
            AppendBytes(out, cmdPtr, 6);
            const uint32_t normalized = GxCpDecode::NormalizeVat(reg, value);
            if (reg != cmdPtr[1] || normalized != value) {
                out[start + 1] = reg;
                BigEndian::Write32(out.data() + start + 2, normalized);
                if (outVerbatim) *outVerbatim = false;
            }
        } else if (outVerbatim != nullptr) {
            *outVerbatim = false;
        }
        ApplyCpRegWrite(reg, value);
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (outVerbatim != nullptr) *outVerbatim = false;
        if (addr == 0 || size == 0) return true;
        const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        if (!nested) return true;
        DlFlattenVisitor child{out, skipArrayState, outVerbatim};
        return WalkDisplayList(nested, size, child, depth + 1);
    }
};

static bool FlattenDisplayListForAurora(const uint8_t* data, uint32_t nbytes,
                                        std::vector<uint8_t>& out, bool skipArrayState,
                                        bool* outVerbatim = nullptr) {
    DlFlattenVisitor visitor{out, skipArrayState, outVerbatim};
    return WalkDisplayList(data, nbytes, visitor, 0);
}

static std::vector<uint8_t>& FlattenDisplayListScratch() {
    static thread_local std::vector<uint8_t> s_scratch;
    return s_scratch;
}

static bool s_appliedVtxDescValid = false;
static std::array<GXAttrType, 26> s_appliedVtxDesc{};
static bool s_appliedVtxAttrFmtValid = false;
static VtxAttrFmt s_appliedVtxAttrFmt[8][26]{};

// True only while the applied-state mirror is a verbatim copy of HLE vertex state at
// generation s_appliedVtxStateGeneration; any HLE-side mutation bumps that generation, so the
// memoized republish below can never observe a stale match.
static bool s_appliedVtxStateMatchesHle = false;
static uint32_t s_appliedVtxStateGeneration = 0;

static void InvalidateAppliedAuroraState() {
    s_appliedVtxDescValid = false;
    s_appliedVtxAttrFmtValid = false;
    s_appliedVtxStateMatchesHle = false;
    for (auto& array : s_appliedArrays) {
        array.valid = false;
    }
}

static void SyncAppliedVtxStateFromHleReal() {
    // skip the republish only when the mirror is already an exact copy of
    // HLE state
    if (s_appliedVtxStateMatchesHle && s_appliedVtxDescValid && s_appliedVtxAttrFmtValid &&
        s_appliedVtxStateGeneration == g_hleGxState.vtxStateGeneration) {
        return;
    }
    // The mirrors are dense arrays of the same trivially copyable element types
    // as their HLE counterparts, so publish them with memcpys instead of
    // 234 individual element assignments.
    static_assert(sizeof(s_appliedVtxDesc) == sizeof(g_hleGxState.vtxDesc));
    static_assert(sizeof(s_appliedVtxAttrFmt) == sizeof(g_hleGxState.vtxAttrFmt));
    std::memcpy(s_appliedVtxDesc.data(), g_hleGxState.vtxDesc, sizeof(g_hleGxState.vtxDesc));
    if (g_hleGxState.nbtSelected) {
        std::swap(s_appliedVtxDesc[GX_VA_NRM], s_appliedVtxDesc[GX_VA_NBT]);
    }
    s_appliedVtxDescValid = true;

    std::memcpy(s_appliedVtxAttrFmt, g_hleGxState.vtxAttrFmt, sizeof(g_hleGxState.vtxAttrFmt));
    s_appliedVtxAttrFmtValid = true;

    s_appliedVtxStateMatchesHle = true;
    s_appliedVtxStateGeneration = g_hleGxState.vtxStateGeneration;
}

static void ApplyAuroraVtxDesc() {
    const bool hadValidState = s_appliedVtxDescValid;
    if (!hadValidState) {
        s_appliedVtxStateMatchesHle = false;
    }
    // Aurora's live descriptor, read straight back out of its CP shadow registers. This is the ground
    // truth the applied-state mirror is checked against. Setting NRM or NBT can change the other one,
    // so it is read again after every set.
    u64 live = AuroraGetVtxDescTypes();
    for (int attr = 0; attr < 26; ++attr) {
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const GXAttrType type = GxStream::DescriptorType(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, attr);
        bool needsPublish = !hadValidState || s_appliedVtxDesc[attr] != type;
        // xf array pseudo-attributes have no cp descriptor bits.
        if (!needsPublish && (gxAttr <= GX_VA_TEX7 || gxAttr == GX_VA_NBT)) {
            needsPublish = ((live >> (2 * attr)) & 3u) != static_cast<u32>(type);
        }
        if (needsPublish) {
            GXSetVtxDesc(gxAttr, type);
            s_appliedVtxDesc[attr] = type;
            live = AuroraGetVtxDescTypes();
        }
    }
    s_appliedVtxDescValid = true;
}

// even with separate nbt indices, the last index can address the tangent at components 6-8
static uint32_t GetIndexedAttrElementSizeBytes(GXAttr attr, const VtxAttrFmt& fmt) {
    return DirectAttrByteSize(attr, fmt, /*matrixAttrIsOneByte=*/false, /*fallbackComps=*/0u);
}

static void ApplyAuroraVtxAttrFmt(GXVtxFmt fmt) {
    const bool hadValidState = s_appliedVtxAttrFmtValid;
    // Rows other than `fmt` keep their contents and every write below copies
    // g_hleGxState, so an already-matching mirror still matches. Only the rebuild
    // from an invalidated mirror leaves the untouched rows divergent.
    if (!hadValidState) {
        s_appliedVtxStateMatchesHle = false;
    } else if (std::memcmp(s_appliedVtxAttrFmt[fmt], g_hleGxState.vtxAttrFmt[fmt],
                           sizeof(s_appliedVtxAttrFmt[fmt])) == 0) {
        // equal bytes are equal formats; differing padding only takes the loop below.
        return;
    }
    for (int attr = 0; attr < 26; ++attr) {
        if (attr == GX_VA_NBT) continue;
        if (IsMatrixIndexAttr(static_cast<GXAttr>(attr))) continue;
        const auto& f = g_hleGxState.vtxAttrFmt[fmt][attr];
        if (hadValidState && SameVtxAttrFmt(s_appliedVtxAttrFmt[fmt][attr], f)) {
            continue;
        }
        GXSetVtxAttrFmt(fmt, static_cast<GXAttr>(attr), f.cnt, f.type, f.frac);
        s_appliedVtxAttrFmt[fmt][attr] = f;
    }
    s_appliedVtxAttrFmtValid = true;
}

static void ApplyAuroraVtxAttrFmtAll() {
    for (int fmt = 0; fmt < 8; ++fmt) {
        ApplyAuroraVtxAttrFmt(static_cast<GXVtxFmt>(fmt));
    }
}

static void ApplyAuroraVtxAttrFmtForDisplayList(GXVtxFmt fmt, bool mixed) {
    if (!mixed && fmt < GX_MAX_VTXFMT) {
        ApplyAuroraVtxAttrFmt(fmt);
        return;
    }
    ApplyAuroraVtxAttrFmtAll();
}

static void SubmitLytDrawPacket(const uint8_t* packet, uint32_t packetBytes) {
    if (packet == nullptr || packetBytes == 0) {
        return;
    }
    EnsureAuroraFrameActive();
    ApplyAuroraVtxDesc();
    ApplyAuroraVtxAttrFmtForDisplayList(GX_VTXFMT0, false);
    EnsureDefaultGxAlphaCompare();

    GXCallDisplayList(packet, packetBytes);
    GXMarkFrameWork();
    SyncAppliedVtxStateFromHleReal();
}

// A span inside one fully mapped 1 MiB page resolves straight from the page bias, the pointer
// Contains + GuestToHostPtr would give after two table lookups.
static const uint8_t* ResolveDisplayListArray(uint32_t base, uint32_t span) {
#if !defined(__APPLE__)
    // macOS has to keep GuestToHostPtr's canonical alias, which is the GX resource identity there.
    if (base != 0 && span != 0) {
        const uint32_t page = base >> MemoryInline::kPageShift;
        const uint32_t last = base + span - 1u;
        if (last >= base && (last >> MemoryInline::kPageShift) == page) {
            if (const uintptr_t bias = MemoryInline::g_fullPageBias[page]; bias != 0) {
                return reinterpret_cast<const uint8_t*>((bias - 1u) + base);
            }
        }
    }
#endif
    if (!Memory::Contains(base, span)) {
        return nullptr;
    }
    return static_cast<const uint8_t*>(GuestToHostPtr(base, span));
}

static bool ApplyAuroraArraysForDisplayList(const std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                            const std::array<bool, GX_VA_MAX_ATTR>& sawIdx,
                                            GXVtxFmt vtxfmt) {
    static std::array<std::array<std::vector<uint8_t>, 2>, GX_VA_MAX_ATTR> s_packedArrays;
    static std::array<uint32_t, GX_VA_MAX_ATTR> s_packedArrayCursor{};
    bool ok = true;
    if (vtxfmt >= GX_MAX_VTXFMT) {
        vtxfmt = g_hleGxState.currentVtxFmt;
    }
    for (int attr = 0; attr < 26; ++attr) {
        const GXAttrType type = g_hleGxState.vtxDesc[attr]; if (type != GX_INDEX8 && type != GX_INDEX16) continue;
        if (!sawIdx[attr]) continue;
        const auto& arr = g_hleGxState.vtxArray[attr];
        if (arr.base == 0 || arr.stride == 0) { ok = false; continue; }
        const uint32_t count = maxIdx[attr] + 1u;
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        const uint32_t elemSize = GetIndexedAttrElementSizeBytes(gxAttr, fmt);
        if (elemSize == 0) {
            ok = false;
            continue;
        }
        const uint32_t span = (count > 0) ? (static_cast<uint32_t>((count - 1u) * arr.stride) + elemSize) : 0u;
        const bool needsPack = arr.stride > 0xffu;
        const uint8_t* hostPtr = ResolveDisplayListArray(arr.base, span);
        if (!hostPtr) {
            ok = false;
            continue;
        }
        // Aurora's storage-fetch shaders consume guest big-endian bytes directly
        // and honor the array stride. Keep the backing pointer stable so per-frame
        // storage uploads can be cached instead of repacking every display-list call.
        if (!needsPack) {
            ApplyAuroraArrayIfChanged(gxAttr, hostPtr, span, static_cast<uint8_t>(arr.stride));
            continue;
        }
        auto& packed = s_packedArrays[attr][++s_packedArrayCursor[attr] & 1u];
        if (!PackIndexedAttrData(hostPtr, arr.stride, count, elemSize, packed)) {
            ok = false;
            continue;
        }
        ApplyAuroraArrayIfChanged(gxAttr, packed.data(), static_cast<uint32_t>(packed.size()), static_cast<uint8_t>(elemSize));
    }
    return ok;
}

static bool ApplyAuroraIndexedXFArraysForDisplayList(const std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx,
                                                     const std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes,
                                                     const std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx) {
    bool ok = true;
    for (int attr = GX_POS_MTX_ARRAY; attr <= GX_LIGHT_ARRAY; ++attr) {
        if (!sawXfIdx[attr]) {
            continue;
        }
        const auto& arr = g_hleGxState.vtxArray[attr];
        const uint32_t bytes = maxXfBytes[attr];
        if (arr.base == 0 || arr.stride == 0 || bytes == 0) {
            ok = false;
            continue;
        }
        const uint32_t span = maxXfIdx[attr] * arr.stride + bytes;
        const uint8_t* hostPtr = ResolveDisplayListArray(arr.base, span);
        if (!hostPtr) {
            ok = false;
            continue;
        }
        ApplyAuroraArrayIfChanged(static_cast<GXAttr>(attr), hostPtr, span, static_cast<uint8_t>(arr.stride));
    }
    return ok;
}

} // namespace

extern "C" void GxNotifyDisplayListMemoryWrite(uint32_t addr, uint32_t size) {
    GxGuestWrite::NotifyWrite(addr, size);
}

static bool MayHoldEfbCopy(uint32_t listAddr, uint32_t nbytes) {
    constexpr uint8_t trigger[]{GX_LOAD_BP_REG_CMD, GxCopyRegs::kTrigger};
    const auto* list = static_cast<const char*>(GuestToHostPtr(listAddr, nbytes));
    return list && std::string_view(list, nbytes).find(std::string_view(reinterpret_cast<const char*>(trigger),
                                                                        sizeof(trigger))) != std::string_view::npos;
}

// trackShadow is false when the FIFO parser makes the call, since the shadow already tracked the
// CALL_DL command in the FIFO bytes.
static void CallDisplayList(uint32_t listAddr, uint32_t nbytes, bool trackShadow) {
    if (nbytes == 0 || listAddr == 0) return;
    // true when the list has an efb copy in it, which makes it more than one call.
    const auto trackListCall = [&] {
        auto& tracker = GxVtxShadow::g_tracker;
        if (!trackShadow || !GxVtxShadow::OnGameThread() ||
            (!tracker.Valid() && !(MayHoldEfbCopy(listAddr, nbytes) && tracker.Recover()))) {
            return false;
        }
        const uint32_t copyEnd = tracker.CallGuestDisplayList(listAddr, nbytes);
        if (copyEnd != 0) GxCallListAroundCopy(listAddr, nbytes, copyEnd);
        return copyEnd != 0;
    };
    // List bytes and the arrays it indexes are GPU-side reads, so they are read when the worker runs.
    if (GxWorker::ShouldDefer()) {
        // The frame wait can run guest code that queues its own GX state first; track the list after
        // it so the copy applies changes in the worker's order.
        EnsureAuroraFrameActive();
        if (trackListCall()) return;
        GxWorker::Submit([=] { GX__CallDisplayList(listAddr, nbytes); });
        return;
    }
    try {
        const auto* guestList = static_cast<const uint8_t*>(GuestToHostPtr(listAddr, nbytes));
        if (!guestList) {
            trackListCall();
            return;
        }

        // Frame waits can dispatch guest code before the worker-side snapshot is taken; track the list
        // after them, like the deferred path. A FIFO call was already walked from the FIFO bytes, so
        // the shadow is dropped instead if that wait could have run guest code after the walk.
        const bool frameWasActive = g_auroraFrameActive.load(std::memory_order_acquire);
        EnsureAuroraFrameActive();
        if (trackListCall()) return;
        if (!trackShadow && !frameWasActive && GxVtxShadow::OnGameThread()) {
            GxVtxShadow::g_tracker.Invalidate();
        }
        GxDisplayListScanCache::DisplayListBytes bytes{guestList, nbytes};
        g_listMayHaveBoundTextures = true;
        const bool allowScanCache = bytes.CanCache();
        const uint64_t writeGeneration = allowScanCache
                                             ? GxGuestWrite::GenerationForRange(listAddr, nbytes)
                                             : GxGuestWrite::kUntracked;
        const auto callRegisterList = [&](bool promptPublish) {
            GXMarkFrameWork();
            AuroraHintDisplayListPromptPublish(bytes.Data(), nbytes, promptPublish);
            GXCallDisplayList(bytes.Data(), nbytes);
            // The republish is required even for register-only lists (verified by
            // experiment: dropping it corrupts in-race geometry decode). It is
            // instead memoized inside SyncAppliedVtxStateFromHleReal, so a run of
            // register-only lists between draws pays for at most one mirror copy.
            SyncAppliedVtxStateFromHleReal();
        };
        if (allowScanCache) {
            if (const auto promptPublish = s_registerLists.Find(listAddr, nbytes, bytes)) {
                callRegisterList(*promptPublish);
                return;
            }
        }
        const uint64_t scanLayoutHash = allowScanCache ? HashScanLayoutState() : 0;
        const DlScanCacheRecord* cached =
            allowScanCache ? GxDisplayListScanCache::Probe(DlScanCache(), bytes, listAddr, nbytes,
                                                          scanLayoutHash, writeGeneration)
                           : nullptr;

        // Register-only lists are never stored in the scan cache.
        if (cached == nullptr && !DisplayListMayContainDraw(bytes.Data(), nbytes)) {
            const bool promptPublish = AuroraDisplayListNeedsPromptPublish(bytes.Data(), nbytes);
            if (allowScanCache) {
                s_registerLists.Store(listAddr, nbytes, bytes, promptPublish);
            }
            callRegisterList(promptPublish);
            return;
        }

        // Most calls hit a cached list without CP writes and never take a snapshot.
        HleGxVertexStateSnapshot stateBeforeScan;
        bool hasStateBeforeScan = false;

        std::optional<DlScanCacheEntry> scanned;
        const DlScanCacheEntry& scan = cached ? cached->result : scanned.emplace();
        const uint8_t* auroraStream = nullptr;
        uint32_t auroraStreamBytes = 0;
        // Aurora's prompt-publish answer for the stream it is handed, once the cache knows it.
        std::optional<bool> promptPublish;
        const auto callAuroraList = [&promptPublish](const uint8_t* data, uint32_t size) {
            if (promptPublish) {
                AuroraHintDisplayListPromptPublish(data, size, *promptPublish);
            }
            GXCallDisplayList(data, size);
        };
        if (cached != nullptr) {
            promptPublish = cached->promptPublish;
            // A scan/flatten only mutates HLE vertex state through the CP writes
            // embedded in the list. Replaying the recorded writes in stream order
            // lands g_hleGxState exactly where the uncached path would have left it.
            if (scan.dlHasCpWrites) {
                CaptureGxVertexStateForCpWrites(stateBeforeScan, cached->cpWrites);
                hasStateBeforeScan = true;
            }
            for (const auto& write : cached->cpWrites) {
                ApplyCpRegWrite(write.reg, write.value);
            }
            if (scan.needsFlatten && scan.flattenOk) {
                auroraStream = cached->stream.data();
                auroraStreamBytes = static_cast<uint32_t>(cached->stream.size());
            }
        } else {
            const auto* list = bytes.Data();
            std::vector<DlCpWrite> cpWrites{};
            // The scan discovers the list's CP writes as it walks, so this path
            // cannot narrow the snapshot the way the cached one does.
            CaptureGxVertexState(stateBeforeScan);
            hasStateBeforeScan = true;
            scanned->scanOk = ScanDisplayListMaxIndices(
                list, nbytes, scanned->maxIdx, scanned->sawIdx, scanned->maxXfIdx, scanned->maxXfBytes,
                scanned->sawXfIdx, &scanned->dlVtxFmt, &scanned->dlVtxFmtMixed, &scanned->dlHasNestedDl,
                &scanned->dlHasArrayStateWrites, &scanned->dlHasCpWrites, &cpWrites);
            scanned->needsFlatten = scan.dlHasNestedDl || scan.dlHasArrayStateWrites || scan.dlHasCpWrites;
            bool flattenVerbatim = true;
            auto& flattened = FlattenDisplayListScratch();
            if (scan.scanOk && scan.needsFlatten) {
                RestoreGxVertexState(stateBeforeScan);
                flattened.clear();
                scanned->flattenOk = FlattenDisplayListForAurora(list, nbytes, flattened, scan.dlHasArrayStateWrites,
                                                                 &flattenVerbatim);
                if (scan.flattenOk) {
                    if (flattenVerbatim) {
                        auroraStream = list;
                        auroraStreamBytes = nbytes;
                    } else {
                        auroraStream = flattened.data();
                        auroraStreamBytes = static_cast<uint32_t>(flattened.size());
                    }
                }
            }
            // Nested lists stay uncached: the digest only covers the outer list, so a
            // rewritten callee would go undetected. Everything else is cacheable since the
            // scan/flatten are pure functions of the list bytes and the layout-hash cache key.
            if (allowScanCache && scan.scanOk && !scan.dlHasNestedDl && (!scan.needsFlatten || scan.flattenOk)) {
                const bool storeFlattened = scan.needsFlatten && scan.flattenOk && !flattenVerbatim;
                const uint8_t* stream = storeFlattened ? flattened.data() : list;
                const uint32_t streamBytes = storeFlattened ? static_cast<uint32_t>(flattened.size()) : nbytes;
                // The stream stored is the one handed to Aurora below, so its answer serves both.
                promptPublish = AuroraDisplayListNeedsPromptPublish(stream, streamBytes);

                StoreDlScanCache(listAddr, nbytes, scanLayoutHash, bytes.Digest(),
                                 writeGeneration, scan, std::move(cpWrites), stream,
                                 streamBytes, !storeFlattened, *promptPublish);
            }
        }

        if (scan.needsFlatten) {
            bool flattenApplyOk = scan.flattenOk && scan.scanOk && auroraStream != nullptr && auroraStreamBytes != 0;
            if (flattenApplyOk) {
                ApplyAuroraVtxDesc();
                ApplyAuroraVtxAttrFmtForDisplayList(scan.dlVtxFmt, scan.dlVtxFmtMixed);
                const bool flattenArraysOk =
                    ApplyAuroraArraysForDisplayList(scan.maxIdx, scan.sawIdx, scan.dlVtxFmt);
                const bool flattenXfOk =
                    ApplyAuroraIndexedXFArraysForDisplayList(scan.maxXfIdx, scan.maxXfBytes, scan.sawXfIdx);
                flattenApplyOk = flattenArraysOk && flattenXfOk;
            }
            if (flattenApplyOk) {
                GXMarkFrameWork();
                callAuroraList(auroraStream, auroraStreamBytes);
                // No flip back to GX_DIRECT here
                SyncAppliedVtxStateFromHleReal();
                return;
            }

        } else {
            bool applyOk = scan.scanOk;
            bool arraysOk = false;
            bool xfOk = false;
            if (scan.scanOk) {
                ApplyAuroraVtxDesc();
                ApplyAuroraVtxAttrFmtForDisplayList(scan.dlVtxFmt, scan.dlVtxFmtMixed);
                arraysOk = ApplyAuroraArraysForDisplayList(scan.maxIdx, scan.sawIdx, scan.dlVtxFmt);
                xfOk = ApplyAuroraIndexedXFArraysForDisplayList(scan.maxXfIdx, scan.maxXfBytes, scan.sawXfIdx);
                applyOk = arraysOk && xfOk;
            }
            if (applyOk) {
                GXMarkFrameWork();
                callAuroraList(cached ? cached->stream.data() : bytes.Data(), nbytes);

                SyncAppliedVtxStateFromHleReal();
                return;
            }

        }

        if (hasStateBeforeScan) {
            RestoreGxVertexState(stateBeforeScan);
        }
        if (!GxWorker::OnWorker() && !g_auroraFrameActive.load(std::memory_order_acquire)) {
            EnsureAuroraFrameForFifo();
            // A frame wait may have run another display list on this thread.
            bytes = GxDisplayListScanCache::DisplayListBytes{guestList, nbytes};
        }
        GXMarkFrameWork();
        InvalidateAppliedAuroraState();
        ParseDisplayList(bytes.Data(), nbytes);
        InvalidateAppliedAuroraState();
    } catch (const ::Memory::AccessViolation& e) {
        LogGxMemoryError("GXCallDisplayList", e);
    } catch (const std::exception& e) {
        if (IsFirstGxError("GXCallDisplayList failed")) RT_LOGF(RT_TAG_GX, "GXCallDisplayList failed: %s\n", e.what());
    }
}

extern "C" void GX__CallDisplayList(uint32_t listAddr, uint32_t nbytes) {
    CallDisplayList(listAddr, nbytes, true);
}

void GxCallDisplayListFromFifo(uint32_t listAddr, uint32_t nbytes) { CallDisplayList(listAddr, nbytes, false); }

void GxCallListAroundCopy(uint32_t listAddr, uint32_t nbytes, uint32_t copyEnd) {
    CallDisplayList(listAddr, copyEnd - 5u, false);
    GxCopyFromRegisters(g_copyRegs);
    CallDisplayList(listAddr + copyEnd, nbytes - copyEnd, true);
}

PPC_NATIVE_OVERRIDE_VOID(GXCallDisplayList, GX__CallDisplayList, (uint32_t listAddr, uint32_t nbytes), (listAddr, nbytes));

extern "C" void nw4r__lyt__detail__DrawQuad(CpuContext* ctx) {
    uint32_t colors[4];
    const uint32_t colorAddr = ctx->gpr[7];
    const uint32_t* colorPtr = nullptr;
    if (colorAddr != 0) {
        colors[0] = ReadLytColor(colorAddr, 0);
        colors[1] = ReadLytColor(colorAddr, 1);
        colors[2] = ReadLytColor(colorAddr, 2);
        colors[3] = ReadLytColor(colorAddr, 3);
        colorPtr = colors;
    }

    EmitLytDrawQuad(ctx->gpr[3], ctx->gpr[4], static_cast<int32_t>(ctx->gpr[5]), ctx->gpr[6], colorPtr);
}

REGISTER_NATIVE_FUNCTION(nw4r::lyt::detail::DrawQuad, nw4r__lyt__detail__DrawQuad);

extern "C" void nw4r__lyt__detail__DrawQuadMultiTex(CpuContext* ctx) {
    uint32_t colors[4];
    const uint32_t colorAddr = ctx->gpr[7];
    const uint32_t* colorPtr = nullptr;
    if (colorAddr != 0) {
        const uint32_t alpha = ctx->gpr[8];
        colors[0] = ReadModulatedLytColor(colorAddr, 0, alpha);
        colors[1] = ReadModulatedLytColor(colorAddr, 1, alpha);
        colors[2] = ReadModulatedLytColor(colorAddr, 2, alpha);
        colors[3] = ReadModulatedLytColor(colorAddr, 3, alpha);
        colorPtr = colors;
    }

    EmitLytDrawQuad(ctx->gpr[3], ctx->gpr[4], static_cast<int32_t>(ctx->gpr[5]), ctx->gpr[6], colorPtr);
}

REGISTER_NATIVE_FUNCTION(nw4r::lyt::detail::DrawQuadMultiTex, nw4r__lyt__detail__DrawQuadMultiTex);
