#pragma once

#include "gx_cp_decode.h"
#include "gx_stream_common.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

// Game-thread copy of the vertex descriptor and attribute-format tables, so GXGetVtxDesc and
// GXGetVtxAttrFmt can answer without draining the GX worker.
//
// It is exact whenever it is valid. The setters and the CP loads of VCD/VAT registers update it with
// the same code that updates the worker's g_hleGxState, at the same point of the command stream.
// Gather-pipe bytes are framed the way the worker's FIFO parser consumes them: the vertex payload
// of an open GXBegin or raw draw, sized with the per-attribute byte counts the parser uses, and
// whole commands from where the parser has nothing buffered (translated GX code writes BP loads,
// vertex-cache invalidates and display-list calls directly). Called display lists are framed up to
// their first draw. Anything it cannot follow invalidates it: a byte it cannot frame, a list that
// may load VCD/VAT registers past its first draw, GXInit and GXDrawSphere. An invalid copy costs
// one worker sync on the next query, which refreshes it.
//
// Every hook is a no-op on the GX worker: work replayed there was already accounted for when the
// game thread recorded it.
namespace GxVtxShadow {

// The setters' effect on a descriptor or format table, shared by g_hleGxState and this copy.
// Each returns whether the entry the setter addressed changed.
inline uint32_t CanonicalAttr(uint32_t attr) { return attr == GX_VA_NBT ? GX_VA_NRM : attr; }

inline bool ApplySetVtxDesc(GXAttrType (&desc)[26], uint32_t a, uint32_t t) {
    const uint32_t attr = CanonicalAttr(a);
    if (attr >= 26) {
        return false;
    }
    const GXAttrType old = desc[attr];
    desc[attr] = static_cast<GXAttrType>(t);
    if (a == GX_VA_NBT) {
        desc[GX_VA_NBT] = GX_NONE;
    }
    return desc[attr] != old;
}

inline bool ApplyClearVtxDesc(GXAttrType (&desc)[26]) {
    bool changed = false;
    for (auto& type : desc) {
        changed |= type != GX_NONE;
        type = GX_NONE;
    }
    return changed;
}

inline bool ApplySetVtxAttrFmt(VtxAttrFmt (&fmts)[8][26], uint32_t vf, uint32_t a, uint32_t c, uint32_t t,
                               uint32_t fr) {
    const uint32_t attr = CanonicalAttr(a);
    if (vf >= 8 || attr >= 26) {
        return false;
    }
    VtxAttrFmt& fmt = fmts[vf][attr];
    const VtxAttrFmt old = fmt;
    fmt.cnt = static_cast<GXCompCnt>(c);
    fmt.type = static_cast<GXCompType>(t);
    fmt.frac = static_cast<u8>(fr);
    if (a == GX_VA_NBT) {
        fmts[vf][GX_VA_NBT] = {};
    }
    return old.cnt != fmt.cnt || old.type != fmt.type || old.frac != fmt.frac;
}

// Raw FIFO bytes the HLE parser consumes per vertex of this layout: matrix indices take one byte
// whatever their type, direct attributes their DirectAttrByteSize, indexed ones one or two bytes
// per index. An attribute with an invalid type consumes nothing.
inline uint32_t FifoVertexBytes(const GXAttrType (&desc)[26], const VtxAttrFmt (&fmt)[26]) {
    uint32_t bytes = 0;
    for (int i = 0; i < 26; ++i) {
        const GXAttr attr = static_cast<GXAttr>(i);
        const GXAttrType type = desc[i];
        if (type == GX_NONE) {
            continue;
        }
        if (IsMatrixIndexAttr(attr)) {
            bytes += 1u;
        } else if (type == GX_DIRECT) {
            bytes += GxStream::DirectAttrByteSize(attr, fmt[i], /*matrixAttrIsOneByte=*/true,
                                                  /*fallbackComps=*/1u);
        } else if (type == GX_INDEX8 || type == GX_INDEX16) {
            const uint32_t indices = attr == GX_VA_NRM ? GxStream::NormalIndexCount(fmt[i]) : 1u;
            bytes += (type == GX_INDEX8 ? 1u : 2u) * indices;
        }
    }
    return bytes;
}

// Lists walked for the bytes below; a longer one is assumed to change the tables.
inline constexpr uint32_t kMaxScannedListBytes = 1u << 20;

// The bytes per vertex the worker's display-list walk skips for a draw: CalcDLVertexSize, which
// counts a matrix index as one byte when direct and as an index otherwise. The index scan sizes
// matrix indices as one byte whatever their type; when the two disagree this returns 0 and the
// caller gives up, so every worker path frames the list the same way.
inline uint32_t ListVertexBytes(const GXAttrType (&desc)[26], const VtxAttrFmt (&fmt)[26]) {
    uint32_t bytes = 0;
    for (int i = 0; i < 26; ++i) {
        const GXAttr attr = static_cast<GXAttr>(i);
        const GXAttrType type = desc[i];
        if (type == GX_NONE) {
            continue;
        }
        if (IsMatrixIndexAttr(attr) && type == GX_INDEX16) {
            return 0;
        }
        if (type == GX_INDEX8 || type == GX_INDEX16) {
            const uint32_t indices = attr == GX_VA_NRM ? GxStream::NormalIndexCount(fmt[i]) : 1u;
            bytes += (type == GX_INDEX8 ? 1u : 2u) * indices;
        } else if (type == GX_DIRECT) {
            const uint32_t size = GxStream::DirectAttrByteSize(attr, fmt[i], /*matrixAttrIsOneByte=*/true,
                                                               /*fallbackComps=*/0u);
            if (size == 0 && !IsMatrixIndexAttr(attr)) {
                return 0; // a direct attribute with no layout: the index scan would skip it
            }
            bytes += size;
        }
    }
    return bytes;
}

using GxCpDecode::IsVtxTableCpReg;

// Whether these list bytes could hold a VCD/VAT CP load (opcode 0x08-0x0F, register 0x50-0x97) or
// a nested list call (0x40-0x47) under any framing: each needs its bytes at some offset.
inline bool AnyVtxTableCommandBytes(const uint8_t* bytes, uint32_t size) {
    for (uint32_t i = 0; i < size; ++i) {
        const uint8_t opcode = bytes[i] & GxCmd::GX_OPCODE_MASK_CMD;
        if (opcode == GxCmd::GX_CMD_CALL_DL_CMD) {
            return true;
        }
        if (opcode == GxCmd::GX_LOAD_CP_REG_CMD && (i + 1 == size || IsVtxTableCpReg(bytes[i + 1]))) {
            return true;
        }
    }
    return false;
}

// Applies a display list's effect on the vertex tables, or returns false when it cannot tell. Every
// worker path walks lists with WalkDisplayList, which frames the register loads, NOPs and
// vertex-cache invalidates below identically and applies the VCD/VAT CP loads among them in order.
// Draws are framed with ListVertexBytes, the stride every path agrees on (a layout they would size
// differently gives up). From a call or unknown byte on, no VCD/VAT load or nested call may appear
// at any offset. The list is read when it is called,
// as the GPU would; a guest that rewrites a list before the GPU has consumed it races real
// hardware too.
inline bool ApplyListToVtxTables(GXAttrType (&desc)[26], VtxAttrFmt (&fmts)[8][26], const uint8_t* bytes,
                                 uint32_t size) {
    if (bytes == nullptr || size > kMaxScannedListBytes) {
        return false;
    }
    uint32_t pos = 0;
    while (pos < size) {
        const uint8_t cmd = bytes[pos];
        const uint8_t opcode = cmd & GxCmd::GX_OPCODE_MASK_CMD;
        uint32_t length = 0;
        if (cmd == GxCmd::GX_NOP_CMD || opcode == GxCmd::GX_CMD_INVL_VC_CMD) {
            length = 1;
        } else if (cmd == GxCmd::GX_LOAD_BP_REG_CMD) {
            length = 5;
        } else if (opcode == GxCmd::GX_LOAD_CP_REG_CMD) {
            if (size - pos < 6) {
                return false;
            }
            GxCpDecode::ApplyVtxTableCpReg(desc, fmts, bytes[pos + 1], GxStream::ReadBE32(bytes + pos + 2));
            length = 6;
        } else if (opcode == GxCmd::GX_LOAD_XF_REG_CMD) {
            if (size - pos < 3) {
                return false;
            }
            length = 5 + 4 * (static_cast<uint32_t>(GxStream::ReadBE16(bytes + pos + 1)) + 1);
        } else if (opcode >= GxCmd::GX_LOAD_INDX_A_CMD && opcode <= GxCmd::GX_LOAD_INDX_D_CMD) {
            length = 5;
        } else if (GxStream::IsDrawOpcode(opcode)) {
            if (size - pos < 3) {
                return false;
            }
            const uint32_t vertexBytes = ListVertexBytes(desc, fmts[cmd & GxCmd::GX_VAT_MASK_CMD]);
            const uint32_t vertices = GxStream::ReadBE16(bytes + pos + 1);
            if (vertexBytes == 0 && vertices != 0) {
                return !AnyVtxTableCommandBytes(bytes + pos, size - pos);
            }
            length = 3 + vertices * vertexBytes;
        } else {
            return !AnyVtxTableCommandBytes(bytes + pos, size - pos);
        }
        if (length > size - pos) {
            return false;
        }
        pos += length;
    }
    return true;
}

// Why the copy was last invalidated (diagnostics: counted, and reported with the syncs they cause).
enum class InvalidateReason : uint8_t { External, UnframedByte, ListUnreadable, ListChangesOpenPayload, ListTooLong, Count };

class Tracker {
public:
    uint32_t InvalidationCount(InvalidateReason reason) const { return m_invalidations[static_cast<int>(reason)]; }
    InvalidateReason LastInvalidation() const { return m_lastReason; }
    uint8_t LastUnframedByte() const { return m_lastUnframedByte; }
    uint32_t LastListSize() const { return m_lastListSize; }
    bool LastUnframedWhileIdle() const { return m_lastUnframedWhileIdle; }

    bool Valid() const { return m_valid; }
    const GXAttrType (&VtxDesc() const)[26] { return m_vtxDesc; }
    const VtxAttrFmt (&VtxAttrFmts() const)[8][26] { return m_vtxAttrFmt; }

    // Called once the worker has caught up, with its tables and whether its FIFO parser is idle:
    // outside a primitive with nothing buffered.
    void Resync(const GXAttrType (&desc)[26], const VtxAttrFmt (&fmts)[8][26], bool parserIdle) {
        std::memcpy(m_vtxDesc, desc, sizeof(m_vtxDesc));
        std::memcpy(m_vtxAttrFmt, fmts, sizeof(m_vtxAttrFmt));
        m_valid = true;
        ResetParser(parserIdle);
    }

    void Invalidate(InvalidateReason reason = InvalidateReason::External) {
        if (m_valid) {
            ++m_invalidations[static_cast<int>(reason)];
            m_lastReason = reason;
        }
        m_valid = false;
        ResetParser(false);
    }

    void SetVtxDesc(uint32_t a, uint32_t t) {
        ApplySetVtxDesc(m_vtxDesc, a, t);
        LayoutChanged();
    }
    void ClearVtxDesc() {
        ApplyClearVtxDesc(m_vtxDesc);
        LayoutChanged();
    }
    void SetVtxAttrFmt(uint32_t vf, uint32_t a, uint32_t c, uint32_t t, uint32_t fr) {
        ApplySetVtxAttrFmt(m_vtxAttrFmt, vf, a, c, t, fr);
        LayoutChanged();
    }

    // GxBeginImpl drops whatever the parser had buffered and starts the primitive; the parser is
    // idle again once the whole payload has arrived.
    void Begin(uint32_t vf, uint32_t vertexCount) {
        ResetParser(false);
        if (m_valid && vf < 8) {
            m_payloadBytes = PayloadBytesFor(vf, vertexCount);
        }
    }
    // GX__End keeps a partial vertex buffered, to be parsed as commands.
    void End() { ResetParser(false); }

    // One gather-pipe write: the low `size` bytes of `value`, big-endian, as HleFifoWrite sees it.
    void FifoWrite(uint32_t value, uint32_t size) {
        uint8_t bytes[4];
        BigEndian::Write32(bytes, value);
        size = size == 0 || size > 4 ? 4u : size;
        FifoBytes(bytes + 4 - size, size);
    }

    // Gather-pipe bytes on their way to the worker's FIFO parser, which consumes them as one stream.
    void FifoBytes(const uint8_t* bytes, uint32_t count) {
        uint32_t i = 0;
        while (m_valid && i < count) {
            if (m_payloadBytes != 0) {
                const uint32_t take = std::min(m_payloadBytes, count - i);
                m_payloadBytes -= take;
                i += take;
                m_parserIdle = m_payloadBytes == 0;
            } else if (m_cmdNeed != 0) {
                if (m_cmdLen < sizeof(m_cmd)) {
                    m_cmd[m_cmdLen] = bytes[i];
                }
                ++m_cmdLen;
                ++i;
                if (m_cmdLen == m_cmdNeed) {
                    CommandBytesArrived();
                }
            } else if (m_parserIdle && CommandHeaderBytes(bytes[i]) != 0) {
                m_cmd[0] = bytes[i];
                m_cmdLen = 1;
                m_cmdNeed = CommandHeaderBytes(bytes[i]);
                ++i;
                if (m_cmdLen == m_cmdNeed) {
                    CommandBytesArrived();
                }
            } else {
                m_lastUnframedByte = bytes[i];
                m_lastUnframedWhileIdle = m_parserIdle;
                Invalidate(InvalidateReason::UnframedByte);
            }
        }
    }

    // A list call leaves the FIFO parser alone; only the list's own commands matter. An open
    // payload was sized with the layout at Begin, so a list that changes the layout mid-primitive
    // leaves the rest of it framed differently from the worker.
    void CallDisplayList(const uint8_t* bytes, uint32_t size) {
        if (!m_valid) {
            return;
        }
        if (m_payloadBytes == 0) {
            if (!ApplyListToVtxTables(m_vtxDesc, m_vtxAttrFmt, bytes, size)) {
                m_lastListSize = size;
                Invalidate(size > kMaxScannedListBytes ? InvalidateReason::ListTooLong
                                                       : InvalidateReason::ListUnreadable);
            }
            return;
        }
        GXAttrType desc[26];
        VtxAttrFmt fmts[8][26];
        std::memcpy(desc, m_vtxDesc, sizeof(desc));
        std::memcpy(fmts, m_vtxAttrFmt, sizeof(fmts));
        if (!ApplyListToVtxTables(m_vtxDesc, m_vtxAttrFmt, bytes, size) ||
            std::memcmp(desc, m_vtxDesc, sizeof(desc)) != 0 || std::memcmp(fmts, m_vtxAttrFmt, sizeof(fmts)) != 0) {
            Invalidate(InvalidateReason::ListChangesOpenPayload);
        }
    }

    uint32_t PayloadBytes() const { return m_payloadBytes; }

private:
    void ResetParser(bool idle) {
        m_payloadBytes = 0;
        m_cmdLen = 0;
        m_cmdNeed = 0;
        m_parserIdle = idle;
    }

    uint32_t PayloadBytesFor(uint32_t vf, uint32_t vertexCount) const {
        const uint64_t bytes =
            static_cast<uint64_t>(vertexCount) * FifoVertexBytes(m_vtxDesc, m_vtxAttrFmt[vf]);
        return bytes <= UINT32_MAX ? static_cast<uint32_t>(bytes) : 0u;
    }

    // Bytes the parser needs to frame a command starting with `cmd` (an XF load and a draw learn
    // their full size from this header), or 0 for a byte the copy does not frame.
    static uint32_t CommandHeaderBytes(uint8_t cmd) {
        const uint8_t opcode = cmd & GxCmd::GX_OPCODE_MASK_CMD;
        if (cmd == GxCmd::GX_NOP_CMD || opcode == GxCmd::GX_CMD_INVL_VC_CMD) return 1;
        if (cmd == GxCmd::GX_LOAD_BP_REG_CMD) return 5;
        if (opcode == GxCmd::GX_LOAD_CP_REG_CMD) return 6;
        if (opcode == GxCmd::GX_LOAD_XF_REG_CMD) return 5;
        if (opcode >= GxCmd::GX_LOAD_INDX_A_CMD && opcode <= GxCmd::GX_LOAD_INDX_D_CMD) return 5;
        if (opcode == GxCmd::GX_CMD_CALL_DL_CMD) return 9;
        if (GxStream::IsDrawOpcode(opcode)) return 3;
        return 0;
    }

    void CommandBytesArrived() {
        const uint8_t cmd = m_cmd[0];
        const uint8_t opcode = cmd & GxCmd::GX_OPCODE_MASK_CMD;
        if (opcode == GxCmd::GX_LOAD_XF_REG_CMD && m_cmdNeed == 5) {
            m_cmdNeed = 5 + 4 * (static_cast<uint32_t>(GxStream::ReadBE16(m_cmd + 1)) + 1);
            return;
        }
        m_cmdLen = 0;
        m_cmdNeed = 0;
        if (opcode == GxCmd::GX_LOAD_CP_REG_CMD) {
            GxCpDecode::ApplyVtxTableCpReg(m_vtxDesc, m_vtxAttrFmt, m_cmd[1], GxStream::ReadBE32(m_cmd + 2));
        } else if (opcode == GxCmd::GX_CMD_CALL_DL_CMD) {
            // The parser calls the list in place, then carries on with an empty buffer.
            const uint32_t addr = GxStream::ReadBE32(m_cmd + 1);
            const uint32_t size = GxStream::ReadBE32(m_cmd + 5);
            if (addr != 0 && size != 0) {
                CallDisplayList(static_cast<const uint8_t*>(GuestToHostPtr(addr, size)), size);
            }
        } else if (GxStream::IsDrawOpcode(opcode)) {
            const uint16_t vertexCount = GxStream::ReadBE16(m_cmd + 1);
            if (vertexCount != 0) {
                // A layout with no vertex bytes makes the parser swallow the stream.
                m_payloadBytes = PayloadBytesFor(cmd & GxCmd::GX_VAT_MASK_CMD, vertexCount);
                m_parserIdle = false;
            }
        }
    }

    // A layout change mid-primitive changes how the worker parses the rest of it. Between
    // primitives it leaves the parser's buffer alone.
    void LayoutChanged() {
        if (m_payloadBytes != 0) {
            m_payloadBytes = 0;
            m_parserIdle = false;
        }
    }

    GXAttrType m_vtxDesc[26]{};
    VtxAttrFmt m_vtxAttrFmt[8][26]{};
    bool m_valid = false;
    // Remaining vertex bytes of the open GXBegin or raw draw.
    uint32_t m_payloadBytes = 0;
    // The command the parser is collecting: its first bytes, how many have arrived, how many it needs.
    uint8_t m_cmd[9]{};
    uint32_t m_cmdLen = 0;
    uint32_t m_cmdNeed = 0;
    // The parser has nothing buffered and is outside a primitive, so the next byte is an opcode.
    bool m_parserIdle = false;
    uint32_t m_invalidations[static_cast<int>(InvalidateReason::Count)]{};
    InvalidateReason m_lastReason = InvalidateReason::External;
    uint8_t m_lastUnframedByte = 0;
    uint32_t m_lastListSize = 0;
    bool m_lastUnframedWhileIdle = false;
};

inline Tracker g_tracker;

inline bool OnGameThread() { return !GxWorker::OnWorker(); }

} // namespace GxVtxShadow
