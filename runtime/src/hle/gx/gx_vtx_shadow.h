#pragma once

#include "guest_wait.h"
#include "gx_copy_regs.h"
#include "gx_cp_decode.h"
#include "gx_guest_write.h"
#include "gx_stream_common.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include <xxhash.h>

// Game-thread copy of the vertex descriptor and attribute-format tables, so GXGetVtxDesc and
// GXGetVtxAttrFmt can answer without draining the GX worker.
//
// It is exact whenever it is valid. The setters and the CP loads of VCD/VAT registers update it with
// the same code that updates the worker's g_hleGxState, at the same point of the command stream.
// Gather-pipe bytes are framed the way the worker's FIFO parser consumes them: the vertex payload
// of an open GXBegin or raw draw, sized with the per-attribute byte counts the parser uses, and
// whole commands from where the parser has nothing buffered (translated GX code writes BP loads,
// vertex-cache invalidates and display-list calls directly). Called display lists are framed the
// way every worker path walks them, draws included. Anything it cannot follow invalidates it: a
// byte it cannot frame, a list that may load VCD/VAT registers where it cannot frame it, GXInit and
// GXDrawSphere. An invalid copy costs one worker sync on the next query, which refreshes it.
//
// Every hook is a no-op on the GX worker: work replayed there was already accounted for when the
// game thread recorded it.
namespace GxVtxShadow {

// The setters' effect on a descriptor or format table, shared by g_hleGxState and this copy.
// Each returns whether the table changed.
inline uint32_t CanonicalAttr(uint32_t attr) { return attr == GX_VA_NBT ? GX_VA_NRM : attr; }

inline bool ApplySetVtxDesc(GXAttrType (&desc)[26], bool& nbtSelected, uint32_t a, uint32_t t) {
    const uint32_t attr = CanonicalAttr(a);
    if (attr >= 26) {
        return false;
    }
    bool changed = false;
    if (attr == GX_VA_NRM) {
        // disabling the other selector leaves the active normal stream intact.
        if (t == GX_NONE && nbtSelected != (a == GX_VA_NBT)) {
            return false;
        }
        const bool next = a == GX_VA_NBT && t != GX_NONE;
        changed = nbtSelected != next;
        nbtSelected = next;
    }
    changed |= desc[attr] != t;
    desc[attr] = static_cast<GXAttrType>(t);
    return changed;
}

inline bool ApplyClearVtxDesc(GXAttrType (&desc)[26], bool& nbtSelected) {
    bool changed = nbtSelected;
    nbtSelected = false;
    for (uint32_t attr = 0; attr < std::size(desc); ++attr) {
        const auto type = attr == GX_VA_POS ? GX_DIRECT : GX_NONE;
        changed |= desc[attr] != type;
        desc[attr] = type;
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
    if (attr == GX_VA_NRM) fmt.frac = GxStream::NormalFracBits(fmt.type);
    if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) fmt.frac = 0;
    bool changed = !GxCpDecode::SameVtxAttrFmt(old, fmt);
    if (a == GX_VA_NBT) {
        constexpr VtxAttrFmt kReset{};
        changed |= !GxCpDecode::SameVtxAttrFmt(fmts[vf][GX_VA_NBT], kReset);
        fmts[vf][GX_VA_NBT] = kReset;
    }
    return changed;
}

// Raw FIFO bytes the HLE parser consumes per vertex of this layout: matrix indices take one byte
// whatever their type, direct attributes their DirectAttrByteSize, indexed ones one or two bytes
// per index. Any other attribute with an invalid type makes it 0, like a layout with no vertex
// bytes: the parser skips such an attribute without finishing the vertex when it is the last one,
// so the primitive may never end.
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
        } else {
            return 0;
        }
    }
    return bytes;
}

// Display-list bytes per vertex of this layout, as every worker path sizes it: the interpreter and
// flatten walks (CalcDLVertexSize), what the interpreter consumes (SubmitDLVertex) and the index
// scan (BuildScanVertexLayout). They agree on everything but a matrix index whose type is neither
// GX_DIRECT nor GX_INDEX8, which the scan sizes as one byte and the others as two or none; for
// such a layout this returns false.
inline bool ListVertexBytes(const GXAttrType (&desc)[26], const VtxAttrFmt (&fmt)[26], uint32_t& bytes) {
    bytes = 0;
    for (int i = 0; i < 26; ++i) {
        const GXAttr attr = static_cast<GXAttr>(i);
        const GXAttrType type = desc[i];
        if (type == GX_NONE) {
            continue;
        }
        if (IsMatrixIndexAttr(attr)) {
            if (type != GX_DIRECT && type != GX_INDEX8) {
                return false;
            }
            bytes += 1u;
        } else if (type == GX_DIRECT) {
            bytes += GxStream::DirectAttrByteSize(attr, fmt[i], /*matrixAttrIsOneByte=*/true,
                                                  /*fallbackComps=*/0u);
        } else if (type == GX_INDEX8 || type == GX_INDEX16) {
            const uint32_t indices = attr == GX_VA_NRM ? GxStream::NormalIndexCount(fmt[i]) : 1u;
            bytes += (type == GX_INDEX8 ? 1u : 2u) * indices;
        }
    }
    return true;
}

// Bytes searched for VCD/VAT loads once a list cannot be framed any further; past this the list is
// assumed to change the tables.
inline constexpr uint32_t kMaxScannedListBytes = 4096;

using GxCpDecode::IsVtxTableCpReg;

// The layout split into rows for the layout key: the descriptor table, then one row per format.
inline constexpr uint32_t kDescRow = 1u;
inline constexpr uint32_t FormatRow(uint32_t vf) { return 2u << vf; }
inline constexpr uint32_t kAllRows = (2u << 8) - 1u;
inline constexpr uint32_t FormatBits(uint32_t rows) { return (rows & kAllRows) >> 1; }

// Each size uses the shared descriptor and just its own format row.
inline void InvalidateListSizes(uint8_t& sized, uint32_t rows) {
    sized = (rows & kDescRow) != 0 ? 0 : static_cast<uint8_t>(sized & ~FormatBits(rows));
}

inline uint64_t DescriptorRowHash(const GXAttrType (&desc)[26]) {
    if constexpr (std::is_same_v<std::underlying_type_t<GXAttrType>, uint32_t>) {
        return XXH3_64bits(desc, sizeof(desc));
    } else {
        uint32_t fields[26];
        for (uint32_t a = 0; a < 26; ++a) {
            fields[a] = static_cast<uint32_t>(desc[a]);
        }
        return XXH3_64bits(fields, sizeof(fields));
    }
}

// The rows a VCD/VAT CP load may write.
inline uint32_t RowsForVtxTableCpReg(uint8_t reg) {
    reg = GxCpDecode::CanonicalReg(reg);
    if (reg == 0x50 || reg == 0x60) {
        return kDescRow;
    }
    if (reg >= 0x70 && reg <= 0x97) {
        return FormatRow((reg - 0x70u) & 0x0Fu);
    }
    return 0;
}

// look for a possible vcd/vat load or nested list call under any framing.
inline bool AnyVtxTableCommandBytes(const uint8_t* bytes, uint32_t size) {
    for (uint32_t i = 0; i < size; ++i) {
        const uint8_t opcode = bytes[i] & GxCmd::GX_OPCODE_MASK_CMD;
        if (GxStream::IsDisplayListCall(bytes[i])) {
            return true;
        }
        if (opcode == GxCmd::GX_LOAD_CP_REG_CMD && (i + 1 == size || IsVtxTableCpReg(bytes[i + 1]))) {
            return true;
        }
    }
    return false;
}

inline constexpr uint32_t kMaxListMemoWrites = 6;

// Size of the FIFO parser's command buffer (HleGxState::fifoBytes).
inline constexpr uint32_t kFifoParserBufferBytes = 4096;

// Bytes the parser needs to frame a command starting with `cmd` (an XF load and a draw learn
// their full size from this header), or 0 for a byte the copy does not frame.
constexpr uint8_t CommandHeaderBytes(uint8_t cmd) {
    const uint8_t opcode = cmd & GxCmd::GX_OPCODE_MASK_CMD;
    if (cmd == GxCmd::GX_NOP_CMD || cmd == GxCmd::GX_CMD_METRICS_CMD ||
        opcode == GxCmd::GX_CMD_INVL_VC_CMD) return 1;
    if (cmd == GxCmd::GX_LOAD_BP_REG_CMD) return 5;
    if (opcode == GxCmd::GX_LOAD_CP_REG_CMD) return 6;
    if (opcode == GxCmd::GX_LOAD_XF_REG_CMD) return 5;
    if (opcode >= GxCmd::GX_LOAD_INDX_A_CMD && opcode <= GxCmd::GX_LOAD_INDX_D_CMD) return 5;
    if (GxStream::IsDisplayListCall(cmd)) return 9;
    if (GxStream::IsDrawOpcode(opcode)) return 3;
    return 0;
}
inline constexpr auto kCommandHeaderBytes = [] {
    std::array<uint8_t, 256> bytes{};
    for (size_t cmd = 0; cmd < bytes.size(); ++cmd) {
        bytes[cmd] = CommandHeaderBytes(static_cast<uint8_t>(cmd));
    }
    return bytes;
}();

// What walking a list found, enough to replay it while its bytes stay the same (ListMemo).
struct ListWalk {
    // The vertex bytes each format in `drawn` was framed with. Only meaningful without `writes`.
    uint32_t vertexBytes[8]{};
    uint8_t drawn = 0;
    // The VCD/VAT loads, in list order; the first kMaxListMemoWrites are kept.
    uint32_t writes = 0;
    bool changed = false;
    // The rows of the tables the loads changed.
    uint32_t changedRows = 0;
    uint8_t writeRegs[kMaxListMemoWrites]{};
    uint32_t writeValues[kMaxListMemoWrites]{};
    bool canMemoize = false;
    // where the walk stopped, right behind the first efb copy, or 0.
    uint32_t copyEnd = 0;
};

// Applies a display list's effect on the vertex tables, or returns false when it cannot tell. Every
// worker path walks lists with WalkDisplayList, which frames the commands below identically and
// applies the VCD/VAT CP loads among them in order. A draw is framed by its vertex count and the
// layout's ListVertexBytes, the size every path gives it. From a draw the paths would size
// differently, a call or an unknown byte on, no VCD/VAT load or nested call may appear at any
// offset. The list is read when it is called, as the GPU would; a guest that rewrites a list before
// the GPU has consumed it races real hardware too.
inline bool ApplyListToVtxTables(GXAttrType (&desc)[26], VtxAttrFmt (&fmts)[8][26], const uint8_t* bytes,
                                 uint32_t size, ListWalk& walk) {
    if (bytes == nullptr) {
        return false;
    }
    // Vertex bytes per format, worked out at its first draw and again after a VCD/VAT load.
    uint32_t (&vertexBytes)[8] = walk.vertexBytes;
    uint8_t sized = 0;
    bool hasMetrics = false;
    const uint32_t copyLoads = g_copyRegs.loads;
    const bool masked = g_copyRegs.Masked();
    uint32_t pos = 0;
    while (pos < size) {
        const uint8_t cmd = bytes[pos];
        const uint8_t opcode = cmd & GxCmd::GX_OPCODE_MASK_CMD;
        uint64_t length = 0;
        if (cmd == GxCmd::GX_CMD_METRICS_CMD) {
            hasMetrics = true;
            length = 1;
        } else if (cmd == GxCmd::GX_NOP_CMD || opcode == GxCmd::GX_CMD_INVL_VC_CMD) {
            length = 1;
        } else if (cmd == GxCmd::GX_LOAD_BP_REG_CMD) {
            length = 5;
            if (size - pos >= length && g_copyRegs.Load(GxStream::ReadBE32(bytes + pos + 1))) {
                walk.copyEnd = pos + 5;
                return true;
            }
        } else if (opcode == GxCmd::GX_LOAD_CP_REG_CMD) {
            if (size - pos < 6) {
                return false;
            }
            const uint8_t reg = GxCpDecode::CanonicalReg(bytes[pos + 1]);
            if (GxCpDecode::IsVtxTableCpReg(reg)) {
                const uint32_t value = GxStream::ReadBE32(bytes + pos + 2);
                if (GxCpDecode::ApplyVtxTableCpReg(desc, fmts, reg, value)) {
                    const uint32_t rows = RowsForVtxTableCpReg(reg);
                    walk.changed = true;
                    walk.changedRows |= rows;
                    InvalidateListSizes(sized, rows);
                }
                if (walk.writes < kMaxListMemoWrites) {
                    walk.writeRegs[walk.writes] = reg;
                    walk.writeValues[walk.writes] = value;
                }
                ++walk.writes;
            }
            length = 6;
        } else if (opcode == GxCmd::GX_LOAD_XF_REG_CMD) {
            if (size - pos < 3) {
                return false;
            }
            length = 5 + 4 * (static_cast<uint32_t>(GxStream::ReadBE16(bytes + pos + 1)) + 1);
        } else if (opcode >= GxCmd::GX_LOAD_INDX_A_CMD && opcode <= GxCmd::GX_LOAD_INDX_D_CMD) {
            length = 5;
        } else if (GxStream::IsDrawOpcode(opcode)) {
            const uint32_t vf = cmd & GxCmd::GX_VAT_MASK_CMD;
            if ((sized & (1u << vf)) == 0) {
                if (!ListVertexBytes(desc, fmts[vf], vertexBytes[vf])) {
                    return size - pos <= kMaxScannedListBytes && !AnyVtxTableCommandBytes(bytes + pos, size - pos);
                }
                sized |= static_cast<uint8_t>(1u << vf);
            }
            if (size - pos < 3) {
                return false;
            }
            walk.drawn |= static_cast<uint8_t>(1u << vf);
            length = 3 + static_cast<uint64_t>(GxStream::ReadBE16(bytes + pos + 1)) * vertexBytes[vf];
        } else {
            return size - pos <= kMaxScannedListBytes && !AnyVtxTableCommandBytes(bytes + pos, size - pos);
        }
        if (length > size - pos) {
            return false;
        }
        pos += static_cast<uint32_t>(length);
    }
    // the worker interprets lists with metrics from live guest bytes on every call.
    // a mask that comes in or goes out changes a load outside of the list.
    walk.canMemoize = !hasMetrics && g_copyRegs.loads == copyLoads && !masked && !g_copyRegs.Masked();
    return true;
}

// Largest list the worker's scan cache keeps (GxDisplayListScanCache::kMaxSourceBytes).
inline constexpr uint32_t kMaxWorkerCachedListBytes = 64u * 1024u;

// Lists the game thread has walked, so a list called again need not be read again. An entry holds
// a list framed to its end that either loads no VCD/VAT register, so leaves the tables alone
// wherever its draws are framed as before, or draws nothing, so always applies the same loads.
// A list with draws that the worker's scan cache can hold counts as unchanged while no write
// notification lands on it (GxGuestWrite), the contract that cache trusts when it replays the
// list's CP loads. The worker reads every other list again on each call, so those are compared by
// a digest of their bytes.
class ListMemo {
public:
    // One cache line each, so a hit on the first way reads one line.
    struct alignas(64) Entry {
        uint32_t addr = 0;
        uint32_t size = 0;
        // The write generation the list was read at or, with byDigest, the digest of its bytes.
        uint64_t stamp = GxGuestWrite::kUntracked;
        // With a generation stamp, the starting layout, which the worker's list cache also keys on.
        uint32_t layout = 0;
        uint8_t vertexBytes[8]{};
        uint8_t drawn = 0;
        uint8_t writes = 0;
        bool byDigest = false;
        uint8_t writeRegs[kMaxListMemoWrites]{};
        uint16_t nextSet = UINT16_MAX;
        uint32_t writeValues[kMaxListMemoWrites]{};
    };
    static_assert(sizeof(Entry) == 64);

    static bool ComparesByDigest(uint32_t size, uint8_t drawn) {
        return drawn == 0 || size > kMaxWorkerCachedListBytes;
    }

    // The entry for this list, unchecked: Store keeps one entry per list.
    Entry* Lookup(uint32_t addr, uint32_t size) {
        if (m_entries.empty()) {
            return nullptr;
        }
        Entry* set = &m_entries[Set(addr, size) * kWays];
        for (uint32_t way = 0; way < kWays; ++way) {
            if (set[way].addr == addr && set[way].size == size) {
                return &set[way];
            }
        }
        return nullptr;
    }

    static bool MatchesDigest(const Entry& entry, const uint8_t* bytes) {
        return bytes != nullptr && XXH3_64bits(bytes, entry.size) == entry.stamp;
    }

    // Makes a held entry the set's first way, so storing a list evicts the other one.
    const Entry& Touch(Entry& entry) {
        const size_t slot = static_cast<size_t>(&entry - m_entries.data());
#if defined(__GNUC__) || defined(__clang__)
        // Draw order often repeats. Start fetching the next set one list before its lookup.
        if (entry.nextSet < kSets) {
            __builtin_prefetch(&m_entries[entry.nextSet * kWays]);
        }
        const auto set = static_cast<uint16_t>(slot / kWays);
        if (m_previousSet < kSets && m_entries[m_previousSet * kWays].nextSet != set) {
            m_entries[m_previousSet * kWays].nextSet = set;
        }
        m_previousSet = set;
#endif
        const size_t way = slot % kWays;
        if (way == 0) {
            return entry;
        }
        Entry* first = &entry - way;
        std::swap(*first, entry);
        return *first;
    }

    void Store(uint32_t addr, uint32_t size, uint64_t generation, uint32_t layout, const uint8_t* bytes,
               const ListWalk& walk) {
        if (!walk.canMemoize || walk.writes > kMaxListMemoWrites || (walk.writes != 0 && walk.drawn != 0)) {
            return;
        }
        Entry entry{addr, size};
        entry.byDigest = ComparesByDigest(size, walk.drawn);
        if (entry.byDigest) {
            entry.stamp = XXH3_64bits(bytes, size);
        } else if (generation != GxGuestWrite::kUntracked) {
            entry.stamp = generation;
            entry.layout = layout;
        } else {
            return;
        }
        for (uint32_t vf = 0; vf < 8; ++vf) {
            if ((walk.drawn & (1u << vf)) != 0) {
                if (walk.vertexBytes[vf] > UINT8_MAX) {
                    return;
                }
                entry.vertexBytes[vf] = static_cast<uint8_t>(walk.vertexBytes[vf]);
            }
        }
        entry.drawn = walk.drawn;
        entry.writes = static_cast<uint8_t>(walk.writes);
        std::memcpy(entry.writeRegs, walk.writeRegs, sizeof(entry.writeRegs));
        std::memcpy(entry.writeValues, walk.writeValues, sizeof(entry.writeValues));
        if (m_entries.empty()) {
            // The memo is only a cache, so a failed allocation just skips the insert.
            try {
                m_entries.resize(kSets * kWays);
            } catch (const std::bad_alloc&) {
                return;
            }
        }
        Entry* set = &m_entries[Set(addr, size) * kWays];
        uint32_t way = 0;
        while (way + 1 < kWays && !(set[way].addr == addr && set[way].size == size)) {
            ++way;
        }
        for (; way > 0; --way) {
            set[way] = set[way - 1];
        }
        set[0] = entry;
    }

private:
    static constexpr uint32_t kSets = 2048;
    static constexpr uint32_t kWays = 2;

    static uint32_t Set(uint32_t addr, uint32_t size) {
        return ((addr >> 5) ^ (addr >> 16) ^ (size * 0x9E3779B1u)) & (kSets - 1);
    }

    std::vector<Entry> m_entries;
    uint16_t m_previousSet = UINT16_MAX;
};

class Tracker {
public:
    // what the caller has to do about the bytes it passed. Behind() counts the ones that come after it.
    enum class Event : uint8_t {
        None,
        Copy,     // run the efb copy in g_copyRegs
        ListCopy, // call the list in CopyList() in parts, there is a copy in it
        Lost,     // an invalid copy saw what looks like a copy register: Recover()
    };
    struct ListCall {
        uint32_t addr = 0;
        uint32_t size = 0;
        uint32_t copyEnd = 0;
    };
    uint32_t Behind() const { return m_behind; }
    const ListCall& CopyList() const { return m_copyList; }

    bool Valid() const { return m_valid; }
    bool NbtSelected() const { return m_nbtSelected; }
    const GXAttrType (&VtxDesc() const)[26] { return m_vtxDesc; }
    const VtxAttrFmt (&VtxAttrFmts() const)[8][26] { return m_vtxAttrFmt; }

    // Called once the worker has caught up, with its tables and whether its FIFO parser is idle:
    // outside a primitive with nothing buffered.
    void Resync(const GXAttrType (&desc)[26], const VtxAttrFmt (&fmts)[8][26], bool parserIdle,
                bool nbtSelected = false) {
        m_nbtSelected = nbtSelected;
        std::memcpy(m_vtxDesc, desc, sizeof(m_vtxDesc));
        std::memcpy(m_vtxAttrFmt, fmts, sizeof(m_vtxAttrFmt));
        m_valid = true;
        TablesChanged(kAllRows);
        m_knownLoads = 0;
        ResetParser(parserIdle);
    }

    void Invalidate() {
        m_valid = false;
        m_lastByte = 0;
        ResetParser(false);
    }

    // finds the place in the stream again by asking the worker's parser, which has to have every
    // byte before it. False inside a primitive.
    bool Recover() {
        // the caller may be a fifo store
        GuestWait::BlockCallbacks block;
        GxWorker::Sync();
        const auto& g = g_hleGxState;
        if (g.inBegin) return false;
        Resync(g.vtxDesc, g.vtxAttrFmt, true, g.nbtSelected);
        FifoBytes(g.fifoBytes.data() + g.fifoReadOffset, static_cast<uint32_t>(g.fifoByteCount));
        return m_valid;
    }

    void SetVtxDesc(uint32_t a, uint32_t t) {
        LayoutChanged(ApplySetVtxDesc(m_vtxDesc, m_nbtSelected, a, t) ? kDescRow : 0u);
    }
    void ClearVtxDesc() {
        LayoutChanged(ApplyClearVtxDesc(m_vtxDesc, m_nbtSelected) ? kDescRow : 0u);
    }
    void SetVtxAttrFmt(uint32_t vf, uint32_t a, uint32_t c, uint32_t t, uint32_t fr) {
        LayoutChanged(ApplySetVtxAttrFmt(m_vtxAttrFmt, vf, a, c, t, fr) ? FormatRow(vf) : 0u);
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

    static void PrefetchList(uint32_t address) {
#if defined(__GNUC__) || defined(__clang__)
        if (address != 0) {
            if (const auto* bytes = MemoryInline::GetPointerFast(address, 128)) {
                __builtin_prefetch(bytes);
                __builtin_prefetch(bytes + 64);
            }
        }
#endif
    }

    bool CanStartListCall(uint8_t command) const {
        return m_valid && m_parserIdle && m_payloadBytes == 0 && m_cmdNeed == 0 &&
               GxStream::IsDisplayListCall(command);
    }

    Event FifoListCall(uint32_t addr, uint32_t size) {
        if (addr == 0 || size == 0) return Event::None;
        const uint32_t copyEnd = CallGuestDisplayList(addr, size);
        if (copyEnd == 0) return Event::None;
        m_copyList = {addr, size, copyEnd};
        m_behind = 0;
        return Event::ListCopy;
    }

    // One gather-pipe write: the low `size` bytes of `value`, big-endian, as HleFifoWrite sees it.
    [[gnu::always_inline]] Event FifoWrite(uint32_t value, uint32_t size) {
        size = size == 0 || size > 4 ? 4u : size;
        if (m_payloadBytes >= size) {
            m_payloadBytes -= size;
            if (m_payloadBytes == 0) m_parserIdle = true;
            return Event::None;
        }
        const uint32_t end = m_cmdLen + size;
        if (end <= m_cmdNeed) {
            if (size == 4 && m_cmdNeed == 9 && GxStream::IsDisplayListCall(m_cmd[0])) {
                if (end == 9) {
                    m_cmdLen = 0;
                    m_cmdNeed = 0;
                    return FifoListCall(GxStream::ReadBE32(m_cmd + 1), value);
                }
                if (end == 5) PrefetchList(value);
            }
            // Only XF data can extend past the saved header. Its payload is opaque.
            if (end <= sizeof(m_cmd)) {
                uint8_t bytes[4];
                BigEndian::Write32(bytes, value);
                std::memcpy(m_cmd + m_cmdLen, bytes + 4 - size, size);
            }
            m_cmdLen = end;
            return end == m_cmdNeed ? CommandBytesArrived() : Event::None;
        }
        if (size == 1 && m_parserIdle) {
            const auto cmd = static_cast<uint8_t>(value);
            if (const uint32_t header = kCommandHeaderBytes[cmd]; header != 0) {
                if (header != 1) StartCommand(cmd, header);
                return Event::None;
            }
        }
        return FifoWriteBytes(value, size);
    }
    // The rest of FifoWrite, kept out of line so the checks above inline into each write stub.
    [[gnu::noinline]] Event FifoWriteBytes(uint32_t value, uint32_t size) {
        uint8_t bytes[4];
        BigEndian::Write32(bytes, value);
        return FifoBytes(bytes + 4 - size, size);
    }

    // Gather-pipe bytes on their way to the worker's FIFO parser, which consumes them as one stream.
    // stops at an event; the bytes behind it have to be passed again.
    Event FifoBytes(const uint8_t* bytes, uint32_t count) {
        uint32_t i = 0;
        while (m_valid && i < count) {
            if (m_payloadBytes != 0) {
                const uint32_t take = std::min(m_payloadBytes, count - i);
                m_payloadBytes -= take;
                i += take;
                m_parserIdle = m_payloadBytes == 0;
            } else if (m_cmdNeed != 0) {
                // Only the first bytes are kept; the rest of an XF load is skipped whole.
                const uint32_t take = std::min(m_cmdNeed - m_cmdLen, count - i);
                if (m_cmdLen < sizeof(m_cmd)) {
                    std::memcpy(m_cmd + m_cmdLen, bytes + i,
                                std::min<uint32_t>(take, static_cast<uint32_t>(sizeof(m_cmd)) - m_cmdLen));
                }
                m_cmdLen += take;
                i += take;
                if (m_cmdLen == m_cmdNeed) {
                    if (const Event event = CommandBytesArrived(); event != Event::None) {
                        m_behind = count - i;
                        return event;
                    }
                }
            } else if (const uint32_t header = m_parserIdle ? kCommandHeaderBytes[bytes[i]] : 0u; header != 0) {
                // A command whose bytes are all here is framed in place.
                if (header <= count - i) {
                    const uint8_t* cmd = bytes + i;
                    if ((cmd[0] & GxCmd::GX_OPCODE_MASK_CMD) == GxCmd::GX_LOAD_XF_REG_CMD) {
                        const uint32_t length = XfLoadBytes(cmd);
                        if (length > kFifoParserBufferBytes - 3) {
                            Invalidate();
                            break;
                        }
                        if (length <= count - i) {
                            i += length;
                            continue;
                        }
                    } else {
                        i += header;
                        if (const Event event = CommandArrived(cmd); event != Event::None) {
                            m_behind = count - i;
                            return event;
                        }
                        continue;
                    }
                }
                StartCommand(bytes[i++], header);
            } else {
                Invalidate();
            }
        }
        if (!m_valid && FindCopyRegister(bytes + i, count - i)) {
            m_behind = count - i;
            return Event::Lost;
        }
        return Event::None;
    }

    // a call of the list at guest `addr`, read from guest RAM unless the copy remembers it. Returns
    // where the first efb copy in it ends, and leaves the rest of the list to another call, or 0.
    uint32_t CallGuestDisplayList(uint32_t addr, uint32_t size) {
        if (!m_valid) {
            return 0;
        }
        const uint8_t* bytes = nullptr;
        bool resolved = false;
        uint64_t generation = GxGuestWrite::kUntracked;
        bool sampled = false;
        if (ListMemo::Entry* entry = m_memo.Lookup(addr, size); entry != nullptr) {
            bool holds;
            if (entry->byDigest) {
                bytes = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
                resolved = true;
                holds = ListMemo::MatchesDigest(*entry, bytes);
            } else {
                // Sample before reading the list. Only an unchanged generation needs the layout.
                generation = GxGuestWrite::GenerationForRange(addr, size);
                sampled = true;
                holds = GxGuestWrite::CanSkipDigest(entry->stamp, generation) && entry->layout == LayoutKey();
            }
            if (holds && Replay(m_memo.Touch(*entry))) {
                return 0;
            }
        }
        if (!sampled) {
            generation = GxGuestWrite::GenerationForRange(addr, size);
        }
        if (!resolved) {
            bytes = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        }
        // A list remembered by generation leaves the tables as they are, so its starting layout is
        // the one after it.
        ListWalk walk;
        CallDisplayList(bytes, size, walk);
        if (m_valid) {
            const bool byLayout =
                generation != GxGuestWrite::kUntracked && !ListMemo::ComparesByDigest(size, walk.drawn);
            m_memo.Store(addr, size, generation, byLayout ? LayoutKey() : 0u, bytes, walk);
        }
        return walk.copyEnd;
    }

    // A list call leaves the FIFO parser alone; only the list's own commands matter. An open
    // payload was sized with the layout at Begin, so a list that changes the layout mid-primitive
    // leaves the rest of it framed differently from the worker.
    void CallDisplayList(const uint8_t* bytes, uint32_t size) {
        ListWalk walk;
        CallDisplayList(bytes, size, walk);
    }

    void CallDisplayList(const uint8_t* bytes, uint32_t size, ListWalk& walk) {
        if (!m_valid) {
            return;
        }
        if (m_payloadBytes == 0) {
            const bool framed = ApplyListToVtxTables(m_vtxDesc, m_vtxAttrFmt, bytes, size, walk);
            if (walk.writes != 0) {
                m_knownLoads = 0;
            }
            if (!framed) {
                Invalidate();
            } else if (walk.changed) {
                TablesChanged(walk.changedRows);
            }
            return;
        }
        GXAttrType desc[26];
        VtxAttrFmt fmts[8][26];
        std::memcpy(desc, m_vtxDesc, sizeof(desc));
        std::memcpy(fmts, m_vtxAttrFmt, sizeof(fmts));
        if (!ApplyListToVtxTables(m_vtxDesc, m_vtxAttrFmt, bytes, size, walk) ||
            std::memcmp(desc, m_vtxDesc, sizeof(desc)) != 0 || std::memcmp(fmts, m_vtxAttrFmt, sizeof(fmts)) != 0) {
            Invalidate();
        }
        if (walk.writes != 0) {
            m_knownLoads = 0;
        }
    }

    uint32_t PayloadBytes() const { return m_payloadBytes; }

private:
    // nothing frames the stream here, so a copy register can only be guessed from its bytes.
    bool FindCopyRegister(const uint8_t* bytes, uint32_t count) {
        bool found = false;
        for (uint32_t i = 0; i < count; ++i) {
            found |= m_lastByte == GxCmd::GX_LOAD_BP_REG_CMD && GxCopyRegs::Contains(bytes[i]);
            m_lastByte = bytes[i];
        }
        return found;
    }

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

    void StartCommand(uint8_t cmd, uint32_t header) {
        m_cmd[0] = cmd;
        m_cmdLen = 1;
        m_cmdNeed = header;
    }

    [[gnu::noinline]] Event CommandBytesArrived() {
        const uint8_t cmd = m_cmd[0];
        const uint8_t opcode = cmd & GxCmd::GX_OPCODE_MASK_CMD;
        if (opcode == GxCmd::GX_LOAD_XF_REG_CMD && m_cmdNeed == 5) {
            m_cmdNeed = XfLoadBytes(m_cmd);
            // The parser buffers a split XF load whole, with up to three bytes of the write that
            // ends it; a longer one overflows its buffer, which drops it and frames the rest anew.
            if (m_cmdNeed > kFifoParserBufferBytes - 3) {
                Invalidate();
            }
            return Event::None;
        }
        m_cmdLen = 0;
        m_cmdNeed = 0;
        return CommandArrived(m_cmd);
    }

    // The whole size of an XF load, from its 5-byte header.
    static uint32_t XfLoadBytes(const uint8_t* header) {
        return 5 + 4 * (static_cast<uint32_t>(GxStream::ReadBE16(header + 1)) + 1);
    }

    // A whole command but an XF load, its header bytes at `bytes`, once the parser has framed it.
    Event CommandArrived(const uint8_t* bytes) {
        const uint8_t cmd = bytes[0];
        const uint8_t opcode = cmd & GxCmd::GX_OPCODE_MASK_CMD;
        if (cmd == GxCmd::GX_LOAD_BP_REG_CMD) {
            if (g_copyRegs.Load(GxStream::ReadBE32(bytes + 1))) {
                m_behind = 0;
                return Event::Copy;
            }
        } else if (opcode == GxCmd::GX_LOAD_CP_REG_CMD) {
            ApplyCpLoad(bytes[1], GxStream::ReadBE32(bytes + 2));
        } else if (GxStream::IsDisplayListCall(cmd)) {
            // The parser calls the list in place, then carries on with an empty buffer.
            return FifoListCall(GxStream::ReadBE32(bytes + 1), GxStream::ReadBE32(bytes + 5));
        } else if (GxStream::IsDrawOpcode(opcode)) {
            const uint16_t vertexCount = GxStream::ReadBE16(bytes + 1);
            if (vertexCount != 0) {
                m_payloadBytes = PayloadBytesFor(cmd & GxCmd::GX_VAT_MASK_CMD, vertexCount);
                // only an empty layout ends at the header. invalid attributes have unknown size.
                m_parserIdle = m_payloadBytes == 0 &&
                    std::all_of(std::begin(m_vtxDesc), std::end(m_vtxDesc),
                                [](GXAttrType type) { return type == GX_NONE; });
            }
        }
        return Event::None;
    }

    // A remembered list's effect, when it is the one walking it again would have: false when its
    // draws would now be framed differently, or when its loads land mid-primitive.
    bool Replay(const ListMemo::Entry& entry) {
        if (entry.writes == 0) {
            for (uint32_t vf = 0; vf < 8; ++vf) {
                if ((entry.drawn & (1u << vf)) != 0 && CurrentListVertexBytes(vf) != entry.vertexBytes[vf]) {
                    return false;
                }
            }
            return true;
        }
        if (m_payloadBytes != 0) {
            return false;
        }
        for (uint32_t i = 0; i < entry.writes; ++i) {
            ApplyCpLoad(entry.writeRegs[i], entry.writeValues[i]);
        }
        return true;
    }

    // ListVertexBytes of the current layout, or UINT32_MAX where the paths disagree; remembered until
    // the tables are next written.
    uint32_t CurrentListVertexBytes(uint32_t vf) {
        if ((m_listSized & (1u << vf)) == 0) {
            if (!ListVertexBytes(m_vtxDesc, m_vtxAttrFmt[vf], m_listVertexBytes[vf])) {
                m_listVertexBytes[vf] = UINT32_MAX;
            }
            m_listSized |= static_cast<uint8_t>(1u << vf);
        }
        return m_listVertexBytes[vf];
    }

    // Any write to the tables drops the sizes and the hashes of the rows it wrote.
    void TablesChanged(uint32_t rows) {
        InvalidateListSizes(m_listSized, rows);
        m_dirtyRows |= rows;
    }

    // Index of a decoded VCD/VAT register among m_knownLoads, or -1.
    static int KnownLoadIndex(uint8_t reg) {
        if (reg == 0x50) return 0;
        if (reg == 0x60) return 1;
        const uint32_t vf = reg & 0x0Fu;
        if (vf >= 8) return -1;
        if ((reg & 0xF0u) == 0x70) return static_cast<int>(2 + vf);
        if ((reg & 0xF0u) == 0x80) return static_cast<int>(10 + vf);
        if ((reg & 0xF0u) == 0x90) return static_cast<int>(18 + vf);
        return -1;
    }

    // The loads whose registers' fields still hold what the load decoded to, by the rows a setter
    // may write: the descriptor's for VCD_LO and VCD_HI, a format's for its VAT_A/B/C.
    static uint32_t KnownLoadsOfRows(uint32_t rows) {
        const uint32_t vats = FormatBits(rows);
        return ((rows & kDescRow) != 0 ? 0x3u : 0u) | (vats << 2) | (vats << 10) | (vats << 18);
    }

    // A VCD/VAT CP load. Each register decodes to its own fields, a function of the value alone,
    // and no two registers share a field; a load of the value the fields last decoded from, with
    // nothing written to them since, leaves them as they are.
    void ApplyCpLoad(uint8_t reg, uint32_t value) {
        reg = GxCpDecode::CanonicalReg(reg);
        const int known = KnownLoadIndex(reg);
        if (known >= 0 && (m_knownLoads & (1u << known)) != 0 && m_knownValues[known] == value) {
            return;
        }
        if (GxCpDecode::ApplyVtxTableCpReg(m_vtxDesc, m_vtxAttrFmt, reg, value)) {
            TablesChanged(RowsForVtxTableCpReg(reg));
        }
        if (known >= 0) {
            m_knownLoads |= 1u << known;
            m_knownValues[known] = value;
        }
    }

    // A hash of the whole layout, so a memo hit needs the layout the worker's cache needs. It is
    // a hash of the row hashes, and only the rows written since the last key are hashed again.
    uint32_t LayoutKey() {
        if (m_dirtyRows != 0) {
            if ((m_dirtyRows & kDescRow) != 0) {
                m_rowHashes[0] = DescriptorRowHash(m_vtxDesc);
            }
            for (uint32_t dirty = FormatBits(m_dirtyRows); dirty != 0; dirty &= dirty - 1) {
                const int vf = std::countr_zero(dirty);
                m_rowHashes[1 + vf] = FormatRowHash(m_vtxAttrFmt[vf]);
            }
            m_dirtyRows = 0;
            m_layoutKey = static_cast<uint32_t>(XXH3_64bits(m_rowHashes, sizeof(m_rowHashes)));
        }
        return m_layoutKey;
    }

    // Every field of a format row, packed without loss into 234 bytes (XXH3's mid-size range).
    static uint64_t FormatRowHash(const VtxAttrFmt (&fmts)[26]) {
        struct Packed {
            uint64_t cntType[26];
            uint8_t frac[26];
        } packed;
        static_assert(sizeof(Packed::cntType) + sizeof(Packed::frac) == 234);
        for (uint32_t a = 0; a < 26; ++a) {
            packed.cntType[a] = static_cast<uint64_t>(static_cast<uint32_t>(fmts[a].cnt)) |
                                (static_cast<uint64_t>(static_cast<uint32_t>(fmts[a].type)) << 32);
            packed.frac[a] = fmts[a].frac;
        }
        return XXH3_64bits(&packed, sizeof(Packed::cntType) + sizeof(Packed::frac));
    }

    // A layout change mid-primitive changes how the worker parses the rest of it. Between
    // primitives it leaves the parser's buffer alone. A setter that wrote no new value changed no
    // row, but still ends the payload count.
    void LayoutChanged(uint32_t rows) {
        if (rows != 0) {
            TablesChanged(rows);
            m_knownLoads &= ~KnownLoadsOfRows(rows);
        }
        if (m_payloadBytes != 0) {
            m_payloadBytes = 0;
            m_parserIdle = false;
        }
    }

    GXAttrType m_vtxDesc[26]{};
    bool m_nbtSelected = false;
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
    // CurrentListVertexBytes, for the formats in m_listSized.
    uint32_t m_listVertexBytes[8]{};
    uint8_t m_listSized = 0;
    // LayoutKey and the row hashes it is made of, current but for the rows in m_dirtyRows.
    uint64_t m_rowHashes[9]{};
    uint32_t m_layoutKey = 0;
    uint32_t m_dirtyRows = kAllRows;
    // The VCD/VAT loads applied last whose fields nothing else has written since (KnownLoadIndex).
    uint32_t m_knownLoads = 0;
    uint32_t m_knownValues[26]{};
    // the bytes behind the last event, and the list call it was for.
    uint32_t m_behind = 0;
    ListCall m_copyList;
    // the byte before the next one while the copy is invalid.
    uint8_t m_lastByte = 0;
    ListMemo m_memo;
};

inline Tracker g_tracker;

inline bool OnGameThread() { return !GxWorker::OnWorker(); }

} // namespace GxVtxShadow
