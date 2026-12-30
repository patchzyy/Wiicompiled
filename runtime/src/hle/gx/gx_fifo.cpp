#include "gx_internal.h"
#include "gx_stream_common.h"
#include "gx_cp_decode.h"
#include "gx_vtx_shadow.h"
#include "isa/big_endian.h"

// Opcode constants and the stream helpers this file shares with gx_dl.cpp /
// gx_vertex.cpp; see gx_stream_common.h.
using namespace GxCmd;
using namespace GxStream;

HleGxState g_hleGxState;
static_assert(sizeof(HleGxState::fifoBytes) == GxVtxShadow::kFifoParserBufferBytes,
              "the vertex-table copy frames split XF loads against this buffer size");

namespace aurora::gx::fifo {
bool submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t vtxCount,
                     uint32_t vertexBytes);
void write_raw_draw_data(const uint8_t* data, uint32_t length);
}

void HleGxState::ResetForInit() {
    // keep the generation distinct from any cached display list layout
    const auto nextGeneration = vtxStateGeneration + 1;
    *this = {};
    vtxStateGeneration = nextGeneration;
    vtxDesc[GX_VA_POS] = GX_DIRECT;
    for (auto& table : vtxAttrFmt) {
        table[GX_VA_POS] = {GX_POS_XYZ, GX_F32, 0};
        table[GX_VA_NRM] = {GX_NRM_XYZ, GX_F32, 0};
        table[GX_VA_CLR0] = table[GX_VA_CLR1] = {GX_CLR_RGBA, GX_RGBA8, 0};
        for (int i = GX_VA_TEX0; i <= GX_VA_TEX7; ++i) {
            table[i] = {GX_TEX_ST, GX_F32, 0};
        }
    }
}

void HleGxState::ResetVertex() {
    currentAttr = NextEnabledAttr(GX_VA_PNMTXIDX - 1);
    currentComp = 0;
}

GXAttr HleGxState::NextEnabledAttr(int startAttr) {
    for (int i = startAttr + 1; i < 26; ++i) {
        if (vtxDesc[i] != GX_NONE) {
            return static_cast<GXAttr>(i);
        }
    }
    return GX_VA_NULL;
}

int HleGxState::GetExpectedCompCount(GXAttr attr, const VtxAttrFmt& fmt) {
    // Attributes with no component layout (matrix indices, XF arrays, GX_VA_NBT)
    // count as one component here: the incremental parser advances one element
    // per raw stream item for them.
    return static_cast<int>(AttrCompCount(attr, fmt, 1u));
}

// There is deliberately no indexed-aurora path here. Immediate-mode indexed
// draws are parsed incrementally, and aurora's indexed-array upload has to
// precede the draw carrying the max-index bounds, which cannot be known without
// buffering the whole primitive. Indexed attributes are therefore expanded into
// the packed direct stream above (GX_INDEX8/16 -> GX_DIRECT).

static uint32_t GetDirectAttrByteSizeForFifo(GXAttr attr, const VtxAttrFmt& fmt) {
    return DirectAttrByteSize(attr, fmt, /*matrixAttrIsOneByte=*/true, /*fallbackComps=*/1u);
}

static bool TryGetRawDirectFifoVertexSize(GXVtxFmt fmt, uint32_t& vertexSize) {
    vertexSize = 0;
    if (fmt >= GX_MAX_VTXFMT) {
        return false;
    }

    for (int attr = 0; attr < 26; ++attr) {
        const GXAttrType type = g_hleGxState.vtxDesc[attr];
        if (type == GX_NONE) {
            continue;
        }
        if (type != GX_DIRECT) {
            return false;
        }

        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const uint32_t attrBytes =
            GetDirectAttrByteSizeForFifo(gxAttr, g_hleGxState.vtxAttrFmt[fmt][attr]);
        if (attrBytes == 0) {
            return false;
        }
        vertexSize += attrBytes;
    }

    return vertexSize != 0;
}

void GxStream::PrepareImmediateDirectDraw() {
    auto& g = g_hleGxState;
    g.fifoPackedIndices = false;
    g.fifoDirectBytesRemaining = 0;
    g.fifoDirectVertexSize = 0;
    g.fifoPendingDrawGeneration = g.vtxStateGeneration;
    if (!g.inBegin || g.vertsRemaining > 0xffffu || g.currentVtxFmt >= GX_MAX_VTXFMT) {
        return;
    }
    uint32_t vertexSize = 0;
    for (int attr = 0; attr < 26; ++attr) {
        if (g.vtxDesc[attr] == GX_NONE) {
            continue;
        }
        if (g.vtxDesc[attr] != GX_DIRECT || attr == GX_VA_NRM || attr > GX_VA_TEX7) {
            return;
        }
        const auto& fmt = g.vtxAttrFmt[g.currentVtxFmt][attr];
        if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) {
            // Packed colors and RGBX padding are re-encoded by the attribute writer.
            if (!((fmt.type == GX_RGB8 && fmt.cnt == GX_CLR_RGB) ||
                  (fmt.type == GX_RGBA8 && fmt.cnt == GX_CLR_RGBA))) {
                return;
            }
        } else if (!IsMatrixIndexAttr(static_cast<GXAttr>(attr))) {
            if (static_cast<uint32_t>(fmt.type) > GX_F32 || fmt.frac > 31 ||
                static_cast<uint32_t>(fmt.cnt) > 1u) {
                return;
            }
        }
        vertexSize += GetDirectAttrByteSizeForFifo(static_cast<GXAttr>(attr), fmt);
    }
    g.fifoDirectVertexSize = vertexSize;
    g.fifoDirectBytesRemaining = vertexSize * g.vertsRemaining;
}

static uint32_t WriteImmediateDirectBytes(const uint8_t* bytes, uint32_t size) {
    auto& g = g_hleGxState;
    if (!g.inBegin || g.fifoDirectBytesRemaining == 0) {
        return 0;
    }
    if (!g.auroraBeginCalled) {
        if (g.fifoPendingDrawGeneration != g.vtxStateGeneration) {
            GxStream::PrepareImmediateDirectDraw();
            if (g.fifoDirectBytesRemaining == 0) {
                return 0;
            }
        }
        EnsureAuroraFrameActive();
        PublishAuroraVtxState(g.currentVtxFmt);
        EnsureDefaultGxAlphaCompare();
        GXBegin(g.currentPrim, g.currentVtxFmt, static_cast<u16>(g.vertsRemaining));
        g.auroraBeginCalled = true;
        GXMarkFrameWork();
    }
    const uint32_t count = std::min(size, g.fifoDirectBytesRemaining);
    aurora::gx::fifo::write_raw_draw_data(bytes, count);
    g.fifoDirectBytesRemaining -= count;
    g.vertsRemaining = (g.fifoDirectBytesRemaining + g.fifoDirectVertexSize - 1u) / g.fifoDirectVertexSize;
    if (g.fifoDirectBytesRemaining == 0) {
        g.inBegin = false;
        g.auroraBeginCalled = false;
        g.ResetVertex();
        GXEnd();
    }
    return count;
}

static bool TrySubmitRawDirectFifoDraw(const uint8_t* packet, uint32_t packetBytes, GXPrimitive prim,
                                       GXVtxFmt vtxFmt, uint16_t vtxCount) {
    if (packet == nullptr || packetBytes == 0 || vtxCount == 0) {
        return false;
    }

    EnsureAuroraFrameActive();

    g_hleGxState.currentVtxFmt = vtxFmt;
    g_hleGxState.currentPrim = prim;
    g_hleGxState.vertsRemaining = vtxCount;
    g_hleGxState.inBegin = false;
    g_hleGxState.auroraBeginCalled = false;
    g_hleGxState.ResetVertex();

    PublishAuroraVtxState(vtxFmt);
    EnsureDefaultGxAlphaCompare();

    if (!aurora::gx::fifo::submit_raw_draw(prim, vtxFmt, packet + 3, vtxCount, packetBytes - 3u)) {
        return false;
    }
    GXMarkFrameWork();
    return true;
}

static void DecodeColorFromArray(uint32_t addr, GXCompType type, GXCompCnt cnt, GXColor& out) {
    // Gather exactly the bytes the shared decoder consumes. GX_RGBX8 is the one
    // format whose stream footprint (4 bytes) exceeds what is decoded (3), and
    // the pre-dedup code read only those 3 from the guest array - keep it that
    // way so a 3-byte tail at the end of an array cannot start faulting.
    const uint32_t byteCount =
        (type == GX_RGBX8) ? 3u : ColorByteSize(type, cnt);
    uint8_t bytes[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < byteCount && i < 4u; ++i) {
        bytes[i] = Memory::Read8(addr + i);
    }
    DecodeColorBytes(bytes, type, cnt, out);
}

// keep this in sync with the integer paths in submitattribute.
static bool SubmitAttributeReadsFloatComps(GXAttr attr, const VtxAttrFmt& fmt) {
    switch (attr) {
    case GX_VA_POS:
    case GX_VA_NRM:
    case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3:
    case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7:
        break;
    default:
        return true;
    }
    switch (fmt.type) {
    case GX_U8:
    case GX_S8:
    case GX_U16:
    case GX_S16:
        return false;
    default:
        return true;
    }
}

void SubmitIndexedAttribute(GXAttr attr, uint32_t index) {
    const auto& fmt = g_hleGxState.vtxAttrFmt[g_hleGxState.currentVtxFmt][attr];
    const auto& arr = g_hleGxState.vtxArray[attr];
    if (arr.base == 0) {
        float comps[9]{};
        switch (attr) {
        case GX_VA_CLR0:
        case GX_VA_CLR1:
            if (fmt.cnt == GX_CLR_RGB) {
                GXColor3u8(0, 0, 0);
            } else {
                GXColor4u8(0, 0, 0, 0xFF);
            }
            break;
        case GX_VA_POS:
        case GX_VA_NRM:
        case GX_VA_TEX0:
        case GX_VA_TEX1:
        case GX_VA_TEX2:
        case GX_VA_TEX3:
        case GX_VA_TEX4:
        case GX_VA_TEX5:
        case GX_VA_TEX6:
        case GX_VA_TEX7:
            SubmitAttribute(attr, comps, fmt);
            break;
        default:
            break;
        }
        return;
    }
    const uint32_t baseAddr = arr.base + index * arr.stride;
    float comps[9]{};
    u32 rawComps[9]{};
    switch (attr) {
    case GX_VA_CLR0:
    case GX_VA_CLR1: {
        GXColor color{};
        DecodeColorFromArray(baseAddr, fmt.type, fmt.cnt, color);
        if (fmt.cnt == GX_CLR_RGB) {
            GXColor3u8(color.r, color.g, color.b);
        } else {
            GXColor4u8(color.r, color.g, color.b, color.a);
        }
        break;
    }
    case GX_VA_POS:
    case GX_VA_NRM:
    case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3:
    case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7: {
        const auto count = AttrCompCount(attr, fmt, 0u);
        const auto step = GetCompSizeBytes(fmt.type);
        const bool needFloats = SubmitAttributeReadsFloatComps(attr, fmt);
        for (uint32_t i = 0; i < count; ++i) {
            rawComps[i] = ReadArrayRawComp(baseAddr + i * step, fmt.type);
            if (needFloats) {
                comps[i] = ConvertCompToFloat(rawComps[i], fmt.type, fmt.frac);
            }
        }
        SubmitAttribute(attr, comps, fmt, rawComps);
        break;
    }
    default:
        break;
    }
}

void SubmitAttribute(GXAttr attr, float* comps, const VtxAttrFmt& fmt, const u32* rawComps) {
    auto r8 = [rawComps](int idx) { return static_cast<u8>(rawComps[idx]); };
    auto rs8 = [rawComps](int idx) { return static_cast<s8>(rawComps[idx]); };
    auto r16 = [rawComps](int idx) { return static_cast<u16>(rawComps[idx]); };
    auto rs16 = [rawComps](int idx) { return static_cast<s16>(rawComps[idx]); };

    switch (attr) {
    case GX_VA_POS:
        if (rawComps) {
            if (fmt.cnt == GX_POS_XY) {
                switch (fmt.type) {
                case GX_U8: GXPosition2u8(r8(0), r8(1)); return;
                case GX_S8: GXPosition2s8(rs8(0), rs8(1)); return;
                case GX_U16: GXPosition2u16(r16(0), r16(1)); return;
                case GX_S16: GXPosition2s16(rs16(0), rs16(1)); return;
                default: break;
                }
            } else {
                switch (fmt.type) {
                case GX_U8: GXPosition3u8(r8(0), r8(1), r8(2)); return;
                case GX_S8: GXPosition3s8(rs8(0), rs8(1), rs8(2)); return;
                case GX_U16: GXPosition3u16(r16(0), r16(1), r16(2)); return;
                case GX_S16: GXPosition3s16(rs16(0), rs16(1), rs16(2)); return;
                default: break;
                }
            }
        }
        if (fmt.cnt == GX_POS_XY) {
            GXPosition2f32(comps[0], comps[1]);
        } else {
            GXPosition3f32(comps[0], comps[1], comps[2]);
        }
        break;
    case GX_VA_NRM:
        if (rawComps) {
            const bool nbt = fmt.cnt == GX_NRM_NBT || fmt.cnt == GX_NRM_NBT3;
            const int groups = nbt ? 3 : 1;
            switch (fmt.type) {
            case GX_U8:
                for (int i = 0; i < groups; ++i) {
                    GXNormal3u8(r8(i * 3), r8(i * 3 + 1), r8(i * 3 + 2));
                }
                return;
            case GX_S8:
                for (int i = 0; i < groups; ++i) {
                    GXNormal3s8(rs8(i * 3), rs8(i * 3 + 1), rs8(i * 3 + 2));
                }
                return;
            case GX_U16:
                for (int i = 0; i < groups; ++i) {
                    GXNormal3u16(r16(i * 3), r16(i * 3 + 1), r16(i * 3 + 2));
                }
                return;
            case GX_S16:
                for (int i = 0; i < groups; ++i) {
                    GXNormal3s16(rs16(i * 3), rs16(i * 3 + 1), rs16(i * 3 + 2));
                }
                return;
            default: break;
            }
        }
        if (fmt.cnt == GX_NRM_NBT || fmt.cnt == GX_NRM_NBT3) {
            for (int i = 0; i < 3; ++i) {
                GXNormal3f32(comps[i * 3], comps[i * 3 + 1], comps[i * 3 + 2]);
            }
        } else {
            GXNormal3f32(comps[0], comps[1], comps[2]);
        }
        break;
    case GX_VA_CLR0:
    case GX_VA_CLR1:
        if (fmt.cnt == GX_CLR_RGB) {
            GXColor3u8(static_cast<u8>(comps[0]), static_cast<u8>(comps[1]),
                       static_cast<u8>(comps[2]));
        } else {
            GXColor4u8(static_cast<u8>(comps[0]), static_cast<u8>(comps[1]),
                       static_cast<u8>(comps[2]), static_cast<u8>(comps[3]));
        }
        break;
    case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3:
    case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7:
        if (rawComps) {
            if (fmt.cnt == GX_TEX_S) {
                switch (fmt.type) {
                case GX_U8: GXTexCoord1u8(r8(0)); return;
                case GX_S8: GXTexCoord1s8(rs8(0)); return;
                case GX_U16: GXTexCoord1u16(r16(0)); return;
                case GX_S16: GXTexCoord1s16(rs16(0)); return;
                default: break;
                }
            } else {
                switch (fmt.type) {
                case GX_U8: GXTexCoord2u8(r8(0), r8(1)); return;
                case GX_S8: GXTexCoord2s8(rs8(0), rs8(1)); return;
                case GX_U16: GXTexCoord2u16(r16(0), r16(1)); return;
                case GX_S16: GXTexCoord2s16(rs16(0), rs16(1)); return;
                default: break;
                }
            }
        }
        if (fmt.cnt == GX_TEX_S) {
            GXTexCoord1f32(comps[0]);
        } else {
            GXTexCoord2f32(comps[0], comps[1]);
        }
        break;
    default: break;
    }
}

// A word that lands inside an XF load still short of its last word only appends: the general
// path below would push it and then stop parsing at the same incomplete packet.
static bool TryAppendIncompleteXfWord(u32 value) {
    auto& g = g_hleGxState;
    if (g.inBegin || g.fifoByteCount < 5u ||
        g.fifoReadOffset + g.fifoByteCount + 4u > g.fifoBytes.size()) {
        return false;
    }
    uint8_t* data = g.fifoBytes.data() + g.fifoReadOffset;
    if ((data[0] & GX_OPCODE_MASK_CMD) != GX_LOAD_XF_REG_CMD) {
        return false;
    }
    const uint32_t packetBytes = 5u + (static_cast<uint32_t>(ReadBE16(data + 1)) + 1u) * 4u;
    if (g.fifoByteCount + 4u >= packetBytes) {
        return false;
    }
    BigEndian::Write32(data + g.fifoByteCount, value);
    g.fifoByteCount += 4u;
    return true;
}

// use one writer for the entire draw. the typed writer tracks its own texture slot.
static bool CanCopyIndexedDraw() {
    const auto& g = g_hleGxState;
    if (g.currentAttr != GX_VA_POS || g.vtxDesc[GX_VA_POS] == GX_NONE) return false;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = g.vtxDesc[attr];
        if (type == GX_NONE) continue;
        if (type != GX_INDEX8 && type != GX_INDEX16) return false;
        if (attr != GX_VA_POS && (attr < GX_VA_TEX0 || attr > GX_VA_TEX7)) return false;
        const auto& fmt = g.vtxAttrFmt[g.currentVtxFmt][attr];
        if (static_cast<uint32_t>(fmt.type) > GX_F32 || static_cast<uint32_t>(fmt.cnt) > 1u ||
            fmt.frac > 31 || !g.vtxArray[attr].base) {
            return false;
        }
    }
    return true;
}

static void CopyIndexedAttribute(GXAttr attr, uint32_t index) {
    const auto& g = g_hleGxState;
    const auto& arr = g.vtxArray[attr];
    const auto& fmt = g.vtxAttrFmt[g.currentVtxFmt][attr];
    const auto length = GetDirectAttrByteSizeForFifo(attr, fmt);
    const auto address = arr.base + index * arr.stride;
    // the guest array and the direct fifo use the same big-endian layout.
    if (arr.base) {
        if (const auto* data = MemoryInline::GetPointerFast(address, length)) {
            aurora::gx::fifo::write_raw_draw_data(data, length);
            return;
        }
    }

    // keep the original access widths when the range spans guest mappings.
    uint8_t bytes[3 * sizeof(float)]{};
    if (arr.base) {
        const auto step = GetCompSizeBytes(fmt.type);
        for (uint32_t i = 0; i < length; i += step) {
            const auto value = ReadArrayRawComp(address + i, fmt.type);
            if (step == 4) BigEndian::Write32(bytes + i, value);
            else if (step == 2) BigEndian::Write16(bytes + i, static_cast<u16>(value));
            else bytes[i] = static_cast<u8>(value);
        }
    }
    aurora::gx::fifo::write_raw_draw_data(bytes, length);
}

static void FinishFifoAttribute(GXAttr attr) {
    auto& g = g_hleGxState;
    g.currentAttr = g.NextEnabledAttr(attr);
    g.currentComp = 0;
    if (g.currentAttr == GX_VA_NULL) {
        g.ResetVertex();
        if (g.vertsRemaining > 0 && --g.vertsRemaining == 0) {
            g.inBegin = false;
            g.auroraBeginCalled = false;
            g.fifoPackedIndices = false;
            GXEnd();
        }
    }
}

static MKW_PPC_NO_INLINE void HleFifoWriteGeneral(u32 val, uint32_t sizeBytes);

// `val` is a raw big-endian bit pattern: the FIFO stream is type-agnostic, and
// the float entry point converts before it gets here.
void HleFifoWrite(u32 val, uint32_t sizeBytes) {
    auto& g = g_hleGxState;
    if (g.fifoPackedIndices && g.inBegin && g.auroraBeginCalled && !g.fifoByteCount &&
        g.fifoPendingDrawGeneration == g.vtxStateGeneration && !IsDisplayListActive()) {
        const auto attr = g.currentAttr;
        if (sizeBytes == (g.vtxDesc[attr] == GX_INDEX16 ? 2u : 1u)) {
            CopyIndexedAttribute(attr, sizeBytes == 2 ? static_cast<u16>(val) : static_cast<u8>(val));
            FinishFifoAttribute(attr);
            return;
        }
    }
    if (!IsDisplayListActive() && g_hleGxState.fifoDirectBytesRemaining != 0) {
        const uint32_t count = sizeBytes == 0 || sizeBytes > 4 ? 4u : sizeBytes;
        uint8_t bytes[4];
        BigEndian::Write32(bytes, val);
        const uint8_t* data = bytes + 4u - count;
        const uint32_t consumed = WriteImmediateDirectBytes(data, count);
        if (consumed != 0) {
            for (uint32_t i = consumed; i < count; ++i) {
                HleFifoWriteGeneral(data[i], 1);
            }
            return;
        }
    }
    if ((sizeBytes == 0 || sizeBytes == 4) && !IsDisplayListActive() && TryAppendIncompleteXfWord(val)) {
        return;
    }
    HleFifoWriteGeneral(val, sizeBytes);
}

static void HleFifoWriteGeneral(u32 val, uint32_t sizeBytes) {
    const bool recordOnly = IsDisplayListActive();
    if (recordOnly) {
        WriteDisplayListData(val, sizeBytes);
        return;
    }

    auto resetFifoBuffer = [&]() {
        g_hleGxState.fifoReadOffset = 0;
        g_hleGxState.fifoByteCount = 0;
        g_hleGxState.fifoPendingDrawBytes = 0;
    };

    auto compactFifoBuffer = [&]() {
        if (g_hleGxState.fifoByteCount == 0) {
            g_hleGxState.fifoReadOffset = 0;
            return;
        }
        if (g_hleGxState.fifoReadOffset == 0) {
            return;
        }
        std::memmove(g_hleGxState.fifoBytes.data(),
                     g_hleGxState.fifoBytes.data() + g_hleGxState.fifoReadOffset,
                     g_hleGxState.fifoByteCount);
        g_hleGxState.fifoReadOffset = 0;
    };

    auto fifoData = [&]() -> uint8_t* {
        return g_hleGxState.fifoBytes.data() + g_hleGxState.fifoReadOffset;
    };

    auto pushBytes = [&](u32 value, uint32_t count) {
        if (count == 0) return;
        if (count > 4) count = 4;
        if (g_hleGxState.fifoReadOffset + g_hleGxState.fifoByteCount + count > g_hleGxState.fifoBytes.size()) {
            compactFifoBuffer();
            if (g_hleGxState.fifoReadOffset + g_hleGxState.fifoByteCount + count > g_hleGxState.fifoBytes.size()) {
                resetFifoBuffer();
            }
        }
        const size_t writeOffset = g_hleGxState.fifoReadOffset + g_hleGxState.fifoByteCount;
        switch (count) {
        case 4:
            BigEndian::Write32(g_hleGxState.fifoBytes.data() + writeOffset, value);
            break;
        case 2:
            BigEndian::Write16(g_hleGxState.fifoBytes.data() + writeOffset,
                               static_cast<uint16_t>(value));
            break;
        default:
            g_hleGxState.fifoBytes[writeOffset] = static_cast<uint8_t>(value & 0xFF);
            break;
        }
        g_hleGxState.fifoByteCount += count;
    };

    auto consumeBytes = [&](uint32_t count, u32& out) -> bool {
        if (count == 0 || g_hleGxState.fifoByteCount < count) return false;
        u32 value = 0;
        const uint32_t foldCount = (count > 4) ? 4 : count;
        uint8_t* data = fifoData();
        for (uint32_t i = 0; i < foldCount; ++i) {
            value = (value << 8) | data[i];
        }
        g_hleGxState.fifoReadOffset += count;
        g_hleGxState.fifoByteCount -= count;
        g_hleGxState.fifoPendingDrawBytes = 0;
        if (g_hleGxState.fifoByteCount == 0) {
            g_hleGxState.fifoReadOffset = 0;
        }
        out = value;
        return true;
    };

    pushBytes(val, sizeBytes == 0 ? 4 : sizeBytes);
    if (g_hleGxState.fifoPendingDrawBytes != 0) {
        if (g_hleGxState.fifoPendingDrawGeneration == g_hleGxState.vtxStateGeneration &&
            g_hleGxState.fifoByteCount < g_hleGxState.fifoPendingDrawBytes) {
            return;
        }
        g_hleGxState.fifoPendingDrawBytes = 0;
    }

    // Parse raw FIFO command packets written directly to the gather pipe
    // (e.g. NW4R/G3D paths that do not call the GXBegin wrapper function).
parseBufferedPackets:
    while (!g_hleGxState.inBegin) {
        if (g_hleGxState.fifoByteCount < 1) {
            break;
        }

        uint8_t* data = fifoData();
        const uint8_t cmd = data[0];
        const uint8_t opcode = cmd & GX_OPCODE_MASK_CMD;
        u32 sink = 0;

        if (cmd == GX_NOP_CMD || cmd == GX_CMD_METRICS_CMD) {
            if (!consumeBytes(1, sink)) break;
            continue;
        }

        if (opcode == GX_CMD_INVL_VC_CMD) {
            if (!consumeBytes(1, sink)) break;
            GXInvalidateVtxCache();
            continue;
        }

        if (cmd == GX_LOAD_BP_REG_CMD) {
            if (g_hleGxState.fifoByteCount < 5) break;
            ExecuteBpPacket(data);
            if (!consumeBytes(5, sink)) break;
            continue;
        }

        if (opcode == GX_LOAD_CP_REG_CMD) {
            if (g_hleGxState.fifoByteCount < 6) break;
            GxCpDecode::ExecuteCpPacket(data);
            if (!consumeBytes(6, sink)) break;
            continue;
        }

        if (opcode == GX_LOAD_XF_REG_CMD) {
            if (g_hleGxState.fifoByteCount < 5) break;
            const uint16_t countWords = ReadBE16(data + 1);
            const uint32_t packetBytes = 1u + 4u + (static_cast<uint32_t>(countWords) + 1u) * 4u;
            if (g_hleGxState.fifoByteCount < packetBytes) break;
            CallXfLoads(data, packetBytes);
            if (!consumeBytes(packetBytes, sink)) break;
            continue;
        }

        if (opcode >= GX_LOAD_INDX_A_CMD && opcode <= GX_LOAD_INDX_D_CMD) {
            if (g_hleGxState.fifoByteCount < 5) break;
            ExecuteIndexedXfPacket(data, cmd, ReadBE32(data + 1));
            if (!consumeBytes(5, sink)) break;
            continue;
        }

        if (IsDisplayListCall(cmd)) {
            if (g_hleGxState.fifoByteCount < 9) break;
            const uint32_t listAddr = ReadBE32(data + 1);
            const uint32_t listSize = ReadBE32(data + 5);
            if (!consumeBytes(9, sink)) break;
            if (listAddr != 0 && listSize > 0) {
                GxCallDisplayListFromFifo(listAddr, listSize);
            }
            continue;
        }

        if (IsDrawOpcode(opcode)) {
            if (g_hleGxState.fifoByteCount < 3) break;
            const uint16_t vtxCount = ReadBE16(data + 1);
            const GXVtxFmt vtxFmt = static_cast<GXVtxFmt>(cmd & GX_VAT_MASK_CMD);
            const GXPrimitive prim = OpcodeToGXPrimitive(cmd);
            if (vtxCount == 0) {
                if (!consumeBytes(3, sink)) break;
                continue;
            }
            uint32_t rawVertexSize = 0;
            const uint32_t packetBytes = TryGetRawDirectFifoVertexSize(vtxFmt, rawVertexSize)
                ? 3u + static_cast<uint32_t>(vtxCount) * rawVertexSize
                : 0u;
            // A packet that cannot fit the buffer is streamed per vertex instead.
            if (packetBytes != 0 && packetBytes + 3u <= g_hleGxState.fifoBytes.size()) {
                if (g_hleGxState.fifoByteCount < packetBytes) {
                    g_hleGxState.fifoPendingDrawBytes = packetBytes;
                    g_hleGxState.fifoPendingDrawGeneration = g_hleGxState.vtxStateGeneration;
                    break;
                }
                if (TrySubmitRawDirectFifoDraw(data, packetBytes, prim, vtxFmt, vtxCount)) {
                    if (!consumeBytes(packetBytes, sink)) break;
                    continue;
                }
            }
            if (!consumeBytes(3, sink)) break;

            g_hleGxState.currentVtxFmt = vtxFmt;
            g_hleGxState.currentPrim = prim;
            g_hleGxState.ResetVertex();
            if (g_hleGxState.currentAttr == GX_VA_NULL) {
                g_hleGxState.vertsRemaining = 0;
                continue;
            }
            g_hleGxState.vertsRemaining = vtxCount;
            g_hleGxState.inBegin = true;
            g_hleGxState.auroraBeginCalled = false;

            break;
        }

        // Unknown FIFO command byte outside a begin packet; discard it so stream parsing can recover.
        if (!consumeBytes(1, sink)) break;
    }

    if (!g_hleGxState.inBegin) {
        return;
    }

    if (!recordOnly && !g_hleGxState.auroraBeginCalled) {
        EnsureAuroraFrameActive();
        PublishAuroraVtxState(g_hleGxState.currentVtxFmt);
        EnsureDefaultGxAlphaCompare();
        GXBegin(g_hleGxState.currentPrim, g_hleGxState.currentVtxFmt, static_cast<u16>(g_hleGxState.vertsRemaining));
        g_hleGxState.fifoPackedIndices = CanCopyIndexedDraw();
        g_hleGxState.fifoPendingDrawGeneration = g_hleGxState.vtxStateGeneration;
        g_hleGxState.auroraBeginCalled = true;
        GXMarkFrameWork();
    }

    while (true) {
        if (!g_hleGxState.inBegin) {
            break;
        }
        GXAttr attr = g_hleGxState.currentAttr;
        if (attr == GX_VA_NULL) {
            resetFifoBuffer();
            return;
        }

        GXAttrType inputType = g_hleGxState.vtxDesc[attr];
        const VtxAttrFmt& fmt = g_hleGxState.vtxAttrFmt[g_hleGxState.currentVtxFmt][attr];

        if (IsMatrixIndexAttr(attr)) {
            if (g_hleGxState.fifoByteCount < 1) break;
            u32 raw = 0;
            if (!consumeBytes(1, raw)) break;
            if (!recordOnly) {
                GXMatrixIndex1u8(attr, static_cast<u8>(raw));
            }
            FinishFifoAttribute(attr);
            continue;
        }

        if (inputType == GX_DIRECT) {
            if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) {
                const uint32_t colorSize = ColorByteSize(fmt.type, fmt.cnt);

                if (g_hleGxState.fifoByteCount < colorSize) break;

                uint8_t colorBytes[4] = {0, 0, 0, 0};
                uint8_t* data = fifoData();
                for (uint32_t i = 0; i < colorSize && i < 4; ++i) {
                    colorBytes[i] = data[i];
                }
                g_hleGxState.fifoReadOffset += colorSize;
                g_hleGxState.fifoByteCount -= colorSize;
                if (g_hleGxState.fifoByteCount == 0) {
                    g_hleGxState.fifoReadOffset = 0;
                }

                GXColor color{};
                DecodeColorBytes(colorBytes, fmt.type, fmt.cnt, color);

                if (!recordOnly) {
                    if (fmt.cnt == GX_CLR_RGB) {
                        GXColor3u8(color.r, color.g, color.b);
                    } else {
                        GXColor4u8(color.r, color.g, color.b, color.a);
                    }
                }
                FinishFifoAttribute(attr);
                continue;
            }
            
            const int compSize = GetCompSizeBytes(fmt.type);
            if (compSize <= 0 || g_hleGxState.fifoByteCount < static_cast<size_t>(compSize)) break;
            u32 raw = 0;
            if (!consumeBytes(static_cast<uint32_t>(compSize), raw)) break;
            constexpr int kMaxComps = 9;
            if (g_hleGxState.currentComp < kMaxComps) {
                if (SubmitAttributeReadsFloatComps(attr, fmt)) {
                    g_hleGxState.compBuffer[g_hleGxState.currentComp] =
                        ConvertCompToFloat(raw, fmt.type, fmt.frac);
                }
                g_hleGxState.rawCompBuffer[g_hleGxState.currentComp] = raw;
            }
            g_hleGxState.currentComp++;
            const int expected = g_hleGxState.GetExpectedCompCount(attr, fmt);
            if (g_hleGxState.currentComp >= expected) {
                if (!recordOnly) {
                    SubmitAttribute(attr, g_hleGxState.compBuffer, fmt, g_hleGxState.rawCompBuffer);
                }
                FinishFifoAttribute(attr);
            }
            continue;
        }

        if (inputType == GX_INDEX8 || inputType == GX_INDEX16) {
            const uint32_t idxSize = (inputType == GX_INDEX8) ? 1u : 2u;
            const uint32_t indexCount = (attr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
            if (g_hleGxState.fifoByteCount < idxSize * indexCount) break;
            u32 raw[3]{};
            for (uint32_t i = 0; i < indexCount; ++i) {
                if (!consumeBytes(idxSize, raw[i])) break;
            }
            if (!recordOnly) {
                if (g_hleGxState.fifoPackedIndices &&
                    g_hleGxState.fifoPendingDrawGeneration == g_hleGxState.vtxStateGeneration) {
                    CopyIndexedAttribute(attr, raw[0]);
                } else if (attr == GX_VA_NRM && indexCount == 3u) {
                    SubmitIndexedNormalNBT3(raw, fmt);
                } else {
                    SubmitIndexedAttribute(attr, raw[0]);
                }
            }
            FinishFifoAttribute(attr);
            continue;
        }

        g_hleGxState.currentAttr = g_hleGxState.NextEnabledAttr(attr);
        g_hleGxState.currentComp = 0;
        if (g_hleGxState.currentAttr == GX_VA_NULL) {
            g_hleGxState.ResetVertex();
        }
        break;
    }
    if (!g_hleGxState.inBegin && g_hleGxState.fifoByteCount != 0) {
        goto parseBufferedPackets;
    }
}

// Must behave exactly like GX_HLE_FIFO_Write32/16/8 run byte by byte. The ring is not
// bulk-appended ahead of a single parse because the parser can re-enter GX HLE (nested display
// lists, XF/draw calls), which would misorder that work relative to the stream.
static void HleFifoWriteBurstChunked(const uint8_t* data, uint32_t sizeBytes) {
    uint32_t offset = 0;
    for (; offset + 4u <= sizeBytes; offset += 4u) {
        HleFifoWrite(ReadBE32(data + offset), 4);
    }
    if (offset + 2u <= sizeBytes) {
        HleFifoWrite(static_cast<u32>(ReadBE16(data + offset)), 2);
        offset += 2u;
    }
    if (offset < sizeBytes) {
        HleFifoWrite(static_cast<u32>(data[offset]), 1);
    }
}

// Applies complete register-load packets straight to the parser's own entry points, skipping the
// serialize/ring/re-parse round trip; returns bytes consumed, caller hands the rest to
// HleFifoWriteBurstChunked. Safe (per gd_fifo_hle.cpp's GdCanApplyDirect) only on a packet
// boundary with nothing buffered, outside a GXBegin packet and outside display-list recording;
// any other opcode or a truncated packet just stops the walk.
static uint32_t ApplyFifoPacketsDirect(const uint8_t* data, uint32_t sizeBytes) {
    uint32_t offset = 0;

    while (offset < sizeBytes) {
        // Re-tested per packet, not once per burst: nothing currently re-enters GX HLE mid-walk,
        // but if it ever does, breaking here just hands the remainder to the ring.
        if (IsDisplayListActive() || g_hleGxState.inBegin || g_hleGxState.fifoByteCount != 0) {
            break;
        }

        const uint8_t* packet = data + offset;
        const uint32_t avail = sizeBytes - offset;
        const uint8_t cmd = packet[0];
        const uint8_t opcode = cmd & GX_OPCODE_MASK_CMD;

        if (cmd == GX_NOP_CMD || cmd == GX_CMD_METRICS_CMD) {
            offset += 1u;
            continue;
        }

        if (cmd == GX_LOAD_BP_REG_CMD) {
            if (avail < 5u) break;
            ExecuteBpPacket(packet);
            offset += 5u;
            continue;
        }

        if (opcode == GX_LOAD_CP_REG_CMD) {
            if (avail < 6u) break;
            GxCpDecode::ExecuteCpPacket(packet);
            offset += 6u;
            continue;
        }

        if (opcode == GX_LOAD_XF_REG_CMD) {
            if (avail < 5u) break;
            const uint16_t countWords = ReadBE16(packet + 1);
            const uint32_t packetBytes = 1u + 4u + (static_cast<uint32_t>(countWords) + 1u) * 4u;
            if (avail < packetBytes) break;
            // Aurora parses a run of adjacent XF loads in one call. The run stays inside this
            // burst, so it keeps its order against the CP/BP writes around it.
            uint32_t runBytes = packetBytes;
            while (avail - runBytes >= 5u) {
                const uint8_t* next = packet + runBytes;
                if ((next[0] & GX_OPCODE_MASK_CMD) != GX_LOAD_XF_REG_CMD) break;
                const uint32_t nextBytes = 5u + (static_cast<uint32_t>(ReadBE16(next + 1)) + 1u) * 4u;
                if (avail - runBytes < nextBytes) break;
                runBytes += nextBytes;
            }
            CallXfLoads(packet, runBytes);
            offset += runBytes;
            continue;
        }

        break;
    }

    return offset;
}

// Display-list recording just copies bytes into the guest list buffer and advances the shadow
// cursor, so a burst is one logical append as long as it doesn't cross the list end; a burst that
// would wrap falls back to the per-write path instead. Returns false to signal that fallback.
static bool WriteDisplayListBurst(const uint8_t* data, uint32_t sizeBytes) {
    GxDisplayListState& dl = g_dlRecordState;
    if (dl.overflow) return true;
    if (!dl.active || dl.base == 0 || dl.size == 0 || dl.writePtr == 0) {
        // Same guard WriteDisplayListData applies; let the per-write path
        // reproduce its (silent) drop.
        return false;
    }

    const uint32_t end = dl.base + dl.size;
    if (dl.writePtr > end || (end - dl.writePtr) < sizeBytes) {
        return false;
    }

    // Guest-visible bytes are written through the ordinary store path, so
    // unaligned cursors, MMIO policy and executable-write guards all behave as
    // they do for a single store. The cursor and count advance per element so a
    // failed write in the middle leaves exactly the completed prefix recorded.
    try {
        uint32_t offset = 0;
        for (; offset + 4u <= sizeBytes; offset += 4u) {
            Memory::Write32(dl.writePtr, ReadBE32(data + offset));
            dl.writePtr += 4u;
            dl.count += 4u;
        }
        if (offset + 2u <= sizeBytes) {
            Memory::Write16(dl.writePtr, ReadBE16(data + offset));
            dl.writePtr += 2u;
            dl.count += 2u;
            offset += 2u;
        }
        if (offset < sizeBytes) {
            Memory::Write8(dl.writePtr, data[offset]);
            dl.writePtr += 1u;
            dl.count += 1u;
        }
    } catch (const Memory::AccessViolation&) {
        dl.overflow = true;
    }
    return true;
}

static void FifoWriteBurstImpl(const uint8_t* data, uint32_t sizeBytes);

static void SubmitFifoBytes(const uint8_t* data, uint32_t sizeBytes) {
    if (sizeBytes == 0) {
        return;
    }
    if (GxWorker::ShouldDefer()) {
        EnsureAuroraFrameForFifo();
        GxWorker::FifoBurst(data, sizeBytes);
        return;
    }
    FifoWriteBurstImpl(data, sizeBytes);
}

using TrackerEvent = GxVtxShadow::Tracker::Event;

// runs the efb copies the tracker finds in these bytes. the parser gets what comes before a copy
// first, and the rest once the copy is done.
[[gnu::noinline]] static void SubmitAroundCopies(TrackerEvent event, const uint8_t* data, uint32_t sizeBytes) {
    GuestWait::BlockCallbacks block;
    auto& tracker = GxVtxShadow::g_tracker;
    bool recovered = false;
    while (event != TrackerEvent::None) {
        const uint32_t count = sizeBytes - tracker.Behind();
        // the parser must not finish a call that runs in parts, so it only gets the start and drops it
        const bool list = event == TrackerEvent::ListCopy;
        SubmitFifoBytes(data, list ? count - 1u : count);
        data += count;
        sizeBytes -= count;
        if (list) {
            const auto call = tracker.CopyList();
            GxWorker::Run([] { g_hleGxState.fifoReadOffset = g_hleGxState.fifoByteCount = 0; });
            GxCallListAroundCopy(call.addr, call.size, call.copyEnd);
        } else if (event == TrackerEvent::Copy) {
            GxCopyFromRegisters(g_copyRegs);
        } else if ((recovered && count == 0) || !tracker.Recover()) {
            // vertex data that looks like a copy register, or nothing the tracker can follow
            break;
        }
        recovered = event == TrackerEvent::Lost;
        // beginning the frame can run other gx work, which the tracker has to see first
        if (GxWorker::ShouldDefer()) {
            EnsureAuroraFrameForFifo();
        }
        event = tracker.FifoBytes(data, sizeBytes);
    }
    SubmitFifoBytes(data, sizeBytes);
}

[[gnu::noinline]] static void SubmitWriteAroundCopies(TrackerEvent event, u32 val, uint32_t sizeBytes) {
    const uint32_t count = sizeBytes == 0 || sizeBytes > 4 ? 4u : sizeBytes;
    uint8_t bytes[4];
    BigEndian::Write32(bytes, val);
    SubmitAroundCopies(event, bytes + 4u - count, count);
}

[[gnu::noinline]] static void FifoWriteSlow(u32 val, uint32_t sizeBytes) {
    // Beginning the frame comes first so the shadow sees the write in the order the worker does.
    const bool defer = GxWorker::ShouldDefer();
    if (defer) {
        EnsureAuroraFrameForFifo();
    }
    // A recording display list stores the write; anything else reaches the FIFO parser.
    if (GxVtxShadow::OnGameThread() && !IsDisplayListActive()) {
        if (const auto event = GxVtxShadow::g_tracker.FifoWrite(val, sizeBytes); event != TrackerEvent::None) {
            SubmitWriteAroundCopies(event, val, sizeBytes);
            return;
        }
    }
    if (defer) {
        GxWorker::FifoWrite(val, sizeBytes);
        return;
    }
    HleFifoWrite(val, sizeBytes);
}

[[gnu::always_inline]] static inline void FifoWrite(u32 val, uint32_t sizeBytes) {
    if (!GxWorker::FifoRecordOpen()) {
        FifoWriteSlow(val, sizeBytes);
        return;
    }
    EnsureAuroraFrameForFifo();
    if (const auto event = GxVtxShadow::g_tracker.FifoWrite(val, sizeBytes); event != TrackerEvent::None) [[unlikely]] {
        SubmitWriteAroundCopies(event, val, sizeBytes);
        return;
    }
    GxWorker::FifoWrite(val, sizeBytes);
}

extern "C" void GX_HLE_FIFO_Write32(uint32_t val) { FifoWrite(val, 4); }
extern "C" void GX_HLE_FIFO_Write16(uint16_t val) { FifoWrite(static_cast<u32>(val), 2); }
extern "C" void GX_HLE_FIFO_Write8(uint8_t val) { FifoWrite(static_cast<u32>(val), 1); }

extern "C" void GX_HLE_FIFO_WriteCommand(uint8_t command, uint32_t first, uint32_t second) {
    // Only skip the intermediate parser states for a whole list call at a command boundary.
    if (GxWorker::ShouldDefer() && g_auroraFrameActive.load(std::memory_order_acquire) &&
        !IsDisplayListActive() && GxVtxShadow::g_tracker.CanStartListCall(command)) {
        GxVtxShadow::Tracker::PrefetchList(first);
        GxWorker::FifoWrite(command, 1);
        GxWorker::FifoWrite(first, 4);
        if (const auto event = GxVtxShadow::g_tracker.FifoListCall(first, second); event != TrackerEvent::None) {
            SubmitWriteAroundCopies(event, second, 4);
            return;
        }
        GxWorker::FifoWrite(second, 4);
        return;
    }
    GX_HLE_FIFO_Write8(command);
    GX_HLE_FIFO_Write32(first);
    GX_HLE_FIFO_Write32(second);
}

extern "C" void GX_HLE_FIFO_WriteBurst(const uint8_t* data, uint32_t sizeBytes) {
    if (data == nullptr || sizeBytes == 0) {
        return;
    }
    // Beginning the frame comes first so the shadow sees the burst in the order the worker does.
    const bool defer = GxWorker::ShouldDefer();
    if (defer) {
        EnsureAuroraFrameForFifo();
    }
    // A recording display list stores the burst; anything else reaches the FIFO parser.
    if (GxVtxShadow::OnGameThread() && !IsDisplayListActive()) {
        if (const auto event = GxVtxShadow::g_tracker.FifoBytes(data, sizeBytes); event != TrackerEvent::None) {
            SubmitAroundCopies(event, data, sizeBytes);
            return;
        }
    }
    if (defer) {
        GxWorker::FifoBurst(data, sizeBytes);
        return;
    }
    FifoWriteBurstImpl(data, sizeBytes);
}

void GxWorkerReplayFifoWrite(uint32_t value, uint32_t sizeBytes) { HleFifoWrite(value, sizeBytes); }

void GxWorkerReplayFifoBurst(const uint8_t* data, uint32_t sizeBytes) { FifoWriteBurstImpl(data, sizeBytes); }

static void FifoWriteBurstImpl(const uint8_t* data, uint32_t sizeBytes) {
    if (IsDisplayListActive() && WriteDisplayListBurst(data, sizeBytes)) {
        return;
    }

    if (!IsDisplayListActive()) {
        const uint32_t consumed = WriteImmediateDirectBytes(data, sizeBytes);
        data += consumed;
        sizeBytes -= consumed;
        if (sizeBytes == 0) {
            return;
        }
    }

    const uint32_t applied = ApplyFifoPacketsDirect(data, sizeBytes);
    if (applied < sizeBytes) {
        HleFifoWriteBurstChunked(data + applied, sizeBytes - applied);
    }
}
