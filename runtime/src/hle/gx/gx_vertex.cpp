// gx_vertex.cpp - Vertex Descriptor and Attribute Functions
#include "gx_internal.h"
#include "netplay_probe.h"
#include "game_hooks.h"
#include "gx_stream_common.h"

#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>

#include "gx_vtx_shadow.h"
#include "fiber_manager.h"
#include "hle_stubs.h"
#include "guest_interrupt_context.h"
#include "netplay_clock.h"
#include "runtime_log.h"

#include <cstdio>
#include <cstdlib>

namespace {
using GxVtxShadow::CanonicalAttr;

template <typename Write>
void WriteVcdFields(uint32_t attr, uint32_t type, Write write) {
    if (CanonicalAttr(attr) > GX_VA_TEX7) return;
    const uint32_t field = type & (attr < GX_VA_POS ? 1u : 3u);
    // a nonzero normal selector disables the other selector before the two-bit write.
    if (CanonicalAttr(attr) == GX_VA_NRM && type != 0 && field == 0) {
        write(attr == GX_VA_NRM ? GX_VA_NBT : GX_VA_NRM, GX_NONE);
    }
    write(attr, field);
}

std::array<uint32_t, 4> VatFields(uint32_t attr, uint32_t count, uint32_t type, uint32_t frac) {
    if (CanonicalAttr(attr) != GX_VA_NRM || count != GX_NRM_NBT3) count &= 1u;
    return {attr, count, type & 7u, frac & 31u};
}

// Keep the game thread's GXSetArray mirror off the worker's vertex-state cache lines.
struct alignas(64) ApiVtxArrays {
    decltype(HleGxState::vtxArray) byAttr{};
} g_apiVtxArrays;

// The vertex tables a GXGetVtx* query answers from: the state the worker reaches after the work
// recorded so far, since display lists and raw FIFO packets change the layout there too. The
// game-thread copy is that state whenever it is valid; otherwise the worker catches up once and
// the copy is refreshed. Without deferral (on the worker, inside an inline scope, or with the
// worker off) g_hleGxState is already current.
struct VtxTablesForGet {
    const GXAttrType (&vtxDesc)[26];
    const VtxAttrFmt (&vtxAttrFmt)[8][26];
    bool nbtSelected;

    GXAttrType Type(uint32_t attr) const {
        return GxStream::DescriptorType(vtxDesc, nbtSelected, attr);
    }

    VtxAttrFmt Format(uint32_t vf, uint32_t a) const {
        const uint32_t attr = CanonicalAttr(a);
        if (attr < GX_VA_POS || attr > GX_VA_TEX7) return {GX_POS_XYZ, GX_U8, 0};
        if (vf >= GX_MAX_VTXFMT) return {};
        auto fmt = vtxAttrFmt[vf][attr];
        // the sdk reports a fraction only for signed integer normals.
        if (attr == GX_VA_NRM && fmt.type != GX_S8 && fmt.type != GX_S16) fmt.frac = 0;
        return fmt;
    }
};

VtxTablesForGet CurrentVtxTables() {
    if (IsDisplayListActive()) {
        return {g_dlRecordState.vtxDesc, g_dlRecordState.vtxAttrFmt, g_dlRecordState.nbtSelected};
    }
    if (!GxWorker::ShouldDefer()) {
        return {g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt, g_hleGxState.nbtSelected};
    }
    auto& shadow = GxVtxShadow::g_tracker;
    if (!shadow.Valid()) {
        GxWorker::Sync(PerfStats::WaitSite::GXGetVtx);
        shadow.Resync(g_hleGxState.vtxDesc, g_hleGxState.vtxAttrFmt,
                      !g_hleGxState.inBegin && g_hleGxState.fifoByteCount == 0, g_hleGxState.nbtSelected);
    }
    return {shadow.VtxDesc(), shadow.VtxAttrFmts(), shadow.NbtSelected()};
}

void ClearVtxDescHle() {
    if (IsDisplayListActive()) {
        GxVtxShadow::ApplyClearVtxDesc(g_dlRecordState.vtxDesc, g_dlRecordState.nbtSelected);
        g_dlRecordState.descDirty = true;
        return;
    }
    auto& g = g_hleGxState;
    if (GxVtxShadow::ApplyClearVtxDesc(g.vtxDesc, g.nbtSelected)) g.InvalidateVtxLayoutHash();
    // GXClearVtxDesc resets descriptors only; array base/stride state persists.
    GXClearVtxDesc();
}

void SetVtxDescHle(uint32_t a, uint32_t t) {
    const uint32_t attr = CanonicalAttr(a);
    if (IsDisplayListActive()) {
        GxVtxShadow::ApplySetVtxDesc(g_dlRecordState.vtxDesc, g_dlRecordState.nbtSelected, a, t);
        g_dlRecordState.descDirty = true;
        return;
    }
    auto& g = g_hleGxState;
    if (GxVtxShadow::ApplySetVtxDesc(g.vtxDesc, g.nbtSelected, a, t)) g.InvalidateVtxLayoutHash();
    if (IsMatrixIndexAttr((GXAttr)attr)) return;
    GXSetVtxDesc((GXAttr)a, (t==GX_INDEX8||t==GX_INDEX16)?GX_DIRECT:(GXAttrType)t);
}

void SetVtxAttrFmtHle(uint32_t vf, uint32_t a, uint32_t c, uint32_t t, uint32_t fr) {
    if (IsDisplayListActive()) {
        if (vf < GX_MAX_VTXFMT && a >= GX_VA_POS && a < GX_VA_MAX_ATTR) {
            GxVtxShadow::ApplySetVtxAttrFmt(g_dlRecordState.vtxAttrFmt, vf, a, c, t, fr);
            g_dlRecordState.dirtyFormats |= 1u << vf;
        }
        return;
    }
    if (GxVtxShadow::ApplySetVtxAttrFmt(g_hleGxState.vtxAttrFmt, vf, a, c, t, fr)) {
        g_hleGxState.InvalidateVtxLayoutHash();
    }
    if (vf >= GX_MAX_VTXFMT || a < GX_VA_POS || a >= GX_VA_MAX_ATTR) {
        return;
    }
    GXSetVtxAttrFmt((GXVtxFmt)vf, (GXAttr)a, (GXCompCnt)c, (GXCompType)t, (u8)fr);
}
}

bool ApiVtxArray(uint32_t attr, uint32_t& base, uint32_t& stride) {
    if (attr >= std::size(g_apiVtxArrays.byAttr)) return false;
    base = g_apiVtxArrays.byAttr[attr].base;
    stride = g_apiVtxArrays.byAttr[attr].stride;
    return base != 0;
}

// ============================================================================
// Vertex Descriptor
// ============================================================================

extern "C" void GX__ClearVtxDesc() {
    if (!IsDisplayListActive() && GxVtxShadow::OnGameThread()) GxVtxShadow::g_tracker.ClearVtxDesc();
    GX_DEFER_CALL0(ClearVtxDescHle);
    ClearVtxDescHle();
}
PPC_NATIVE_OVERRIDE_VOID(GXClearVtxDesc, GX__ClearVtxDesc, (), ());

extern "C" void GX__SetVtxDesc(uint32_t a, uint32_t t) {
    WriteVcdFields(a, t, [](uint32_t attr, uint32_t type) {
        if (!IsDisplayListActive() && GxVtxShadow::OnGameThread()) GxVtxShadow::g_tracker.SetVtxDesc(attr, type);
        GX_DEFER_CALL(SetVtxDescHle, attr, type);
        SetVtxDescHle(attr, type);
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetVtxDesc, GX__SetVtxDesc, (uint32_t a, uint32_t t), (a, t));

extern "C" void GX__SetVtxDescv(uint32_t la) {
    if(!la) return; uint32_t p=la;
    std::vector<std::array<uint32_t, 2>> list;
    while(true){
        uint32_t a=Memory::Read32(p);
        if(a==0xFFu) break;
        WriteVcdFields(a, Memory::Read32(p + 4), [&](uint32_t attr, uint32_t type) {
            list.push_back({attr, type});
        });
        p+=8;
    }
    if (!IsDisplayListActive() && GxVtxShadow::OnGameThread()) {
        for (const auto& [a, t] : list) GxVtxShadow::g_tracker.SetVtxDesc(a, t);
    }
    GxWorker::Run([list = std::move(list)] {
        for (const auto& [a, t] : list) SetVtxDescHle(a, t);
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetVtxDescv, GX__SetVtxDescv, (uint32_t la), (la));

extern "C" void GX__GetVtxDesc(uint32_t a, uint32_t tp) {
    const auto tables = CurrentVtxTables();
    const GXAttrType type = tables.Type(a);
    if (tp) {
        Memory::Write32(tp, static_cast<uint32_t>(type));
    }
}
PPC_NATIVE_OVERRIDE_VOID(GXGetVtxDesc, GX__GetVtxDesc, (uint32_t a, uint32_t tp), (a, tp));

extern "C" void GX__GetVtxDescv(uint32_t la) {
    if (!la) {
        return;
    }
    const auto tables = CurrentVtxTables();

    uint32_t p = la;
    for (uint32_t a = GX_VA_PNMTXIDX; a <= GX_VA_TEX7; ++a) {
        Memory::Write32(p, a);
        Memory::Write32(p + 4, static_cast<uint32_t>(tables.Type(a)));
        p += 8;
    }
    Memory::Write32(p, GX_VA_NBT);
    Memory::Write32(p + 4, static_cast<uint32_t>(tables.Type(GX_VA_NBT)));
    p += 8;
    Memory::Write32(p, GX_VA_NULL);
}
PPC_NATIVE_OVERRIDE_VOID(GXGetVtxDescv, GX__GetVtxDescv, (uint32_t la), (la));

// ============================================================================
// Vertex Attribute Format
// ============================================================================

extern "C" void GX__SetVtxAttrFmt(uint32_t vf, uint32_t a, uint32_t c, uint32_t t, uint32_t fr) {
    if (a < GX_VA_POS || CanonicalAttr(a) > GX_VA_TEX7) return;
    const auto [attr, count, type, frac] = VatFields(a, c, t, fr);
    if (!IsDisplayListActive() && GxVtxShadow::OnGameThread()) {
        GxVtxShadow::g_tracker.SetVtxAttrFmt(vf, attr, count, type, frac);
    }
    GX_DEFER_CALL(SetVtxAttrFmtHle, vf, attr, count, type, frac);
    SetVtxAttrFmtHle(vf, attr, count, type, frac);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetVtxAttrFmt, GX__SetVtxAttrFmt, (uint32_t vf, uint32_t a, uint32_t c, uint32_t t, uint32_t fr), (vf, a, c, t, fr));

extern "C" void GX__SetVtxAttrFmtv(uint32_t vf, uint32_t la) {
    if(!la) return; uint32_t p=la;
    std::vector<std::array<uint32_t, 4>> list;
    while(true){
        uint32_t a=Memory::Read32(p);
        if(a==0xFFu) break;
        if (a >= GX_VA_POS && CanonicalAttr(a) <= GX_VA_TEX7) {
            list.push_back(VatFields(a, Memory::Read32(p + 4), Memory::Read32(p + 8), Memory::Read8(p + 12)));
        }
        p+=16;
    }
    if (!IsDisplayListActive() && GxVtxShadow::OnGameThread()) {
        for (const auto& [a, c, t, fr] : list) GxVtxShadow::g_tracker.SetVtxAttrFmt(vf, a, c, t, fr);
    }
    GxWorker::Run([vf, list = std::move(list)] {
        for (const auto& [a, c, t, fr] : list) SetVtxAttrFmtHle(vf, a, c, t, fr);
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetVtxAttrFmtv, GX__SetVtxAttrFmtv, (uint32_t vf, uint32_t la), (vf, la));

extern "C" void GX__GetVtxAttrFmt(uint32_t vf, uint32_t a, uint32_t cp, uint32_t tp, uint32_t fp) {
    const auto tables = CurrentVtxTables();
    const auto fmt = tables.Format(vf, a);
    if (cp) {
        Memory::Write32(cp, static_cast<uint32_t>(fmt.cnt));
    }
    if (tp) {
        Memory::Write32(tp, static_cast<uint32_t>(fmt.type));
    }
    if (fp) {
        Memory::Write8(fp, fmt.frac);
    }
}
PPC_NATIVE_OVERRIDE_VOID(GXGetVtxAttrFmt, GX__GetVtxAttrFmt, (uint32_t vf, uint32_t a, uint32_t cp, uint32_t tp, uint32_t fp), (vf, a, cp, tp, fp));

extern "C" void GX__GetVtxAttrFmtv(uint32_t vf, uint32_t la) {
    if (!la) {
        return;
    }
    const auto tables = CurrentVtxTables();

    uint32_t p = la;
    for (uint32_t a = GX_VA_POS; a <= GX_VA_TEX7; ++a) {
        const auto fmt = tables.Format(vf, a);
        Memory::Write32(p, a);
        Memory::Write32(p + 4, static_cast<uint32_t>(fmt.cnt));
        Memory::Write32(p + 8, static_cast<uint32_t>(fmt.type));
        Memory::Write8(p + 12, fmt.frac);
        p += 16;
    }
    Memory::Write32(p, GX_VA_NULL);
}
PPC_NATIVE_OVERRIDE_VOID(GXGetVtxAttrFmtv, GX__GetVtxAttrFmtv, (uint32_t vf, uint32_t la), (vf, la));

// ============================================================================
// Vertex Arrays
// ============================================================================

extern "C" void GX__SetArray(uint32_t a, uint32_t ba, uint32_t str) {
    const uint32_t attr = CanonicalAttr(a);
    const uint32_t index = attr - GX_VA_POS;
    if (index >= 16) return;
    if (IsDisplayListActive()) {
        // the sdk writes 30 bits. the wii cp keeps 29 on replay.
        RecordCpRegister(0xA0 + index, ba & 0x3fffffffu);
        RecordCpRegister(0xB0 + index, str);
        return;
    }
    // keep the common cached guest pointer without probing memory.
    const uint32_t base = (ba & 0xe0000000u) == 0x80000000u && ba != 0x80000000u
        ? ba : DecodeCpArrayBaseGuestAddress(ba);
    const auto stride = static_cast<uint8_t>(str);
    if (!GxWorker::OnWorker()) g_apiVtxArrays.byAttr[attr] = {base, stride};
    const uint32_t model = attr == GX_POS_MTX_ARRAY && g_gameHooks.modelOfMatrices && !GxWorker::OnWorker() &&
                                   aurora_get_frame_interpolation_fps() != 0
                               ? g_gameHooks.modelOfMatrices(base) : 0;
    GxWorker::Run([attr, base, stride, model] {
        g_hleGxState.vtxArray[attr] = {base, stride};
        if (attr == GX_POS_MTX_ARRAY) {
            g_hleGxState.matrixObject = model;
            GXSetPosMtxArrayObject(model);
        }
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetArray, GX__SetArray, (uint32_t a, uint32_t ba, uint32_t str), (a, ba, str));

// ============================================================================
// Texture Coordinate Generation
// ============================================================================

extern "C" void GX__SetNumTexGens(uint32_t n) {
    GX_DEFER_CALL(GX__SetNumTexGens, n);
    GXSetNumTexGens((u8)n);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetNumTexGens, GX__SetNumTexGens, (uint32_t n), (n));

extern "C" void GX__SetTexCoordGen2(uint32_t dc, uint32_t f, uint32_t sp, uint32_t m, uint32_t n, uint32_t pm) {
    GX_DEFER_CALL(GX__SetTexCoordGen2, dc, f, sp, m, n, pm);
    if (sp >= static_cast<uint32_t>(GX_MAX_TEXGENSRC)) {
        uint32_t pc = 0;
        uint32_t lr = 0;
        if (auto* cpu = TryGetCpuContext()) {
            pc = cpu->pc;
            lr = cpu->lr;
        }
        RT_LOGF(RT_TAG_GX,
                "GXSetTexCoordGen2 invalid src=%u dst=%u type=%u mtx=%u norm=%u post=%u PC=0x%08X LR=0x%08X\n",
                sp, dc, f, m, n, pm, pc, lr);
    }
    GXSetTexCoordGen2((GXTexCoordID)dc, (GXTexGenType)f, (GXTexGenSrc)sp, m, (GXBool)n, pm);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetTexCoordGen2, GX__SetTexCoordGen2, (uint32_t dc, uint32_t f, uint32_t sp, uint32_t m, uint32_t n, uint32_t pm), (dc, f, sp, m, n, pm));

extern "C" void GX__EnableTexOffsets(uint32_t coord, uint32_t lineEnable, uint32_t pointEnable) {
    GX_DEFER_CALL(GX__EnableTexOffsets, coord, lineEnable, pointEnable);
    GXEnableTexOffsets(static_cast<GXTexCoordID>(coord),
                       lineEnable ? GX_TRUE : GX_FALSE,
                       pointEnable ? GX_TRUE : GX_FALSE);
}
PPC_NATIVE_OVERRIDE_VOID(GXEnableTexOffsets, GX__EnableTexOffsets, (uint32_t coord, uint32_t lineEnable, uint32_t pointEnable), (coord, lineEnable, pointEnable));

extern "C" void GX__SetLineWidth(uint32_t width, uint32_t texOffsets) {
    UpdateGxData(kGxDataLinePointSize, 0, 8, width);
    UpdateGxData(kGxDataLinePointSize, 16, 3, texOffsets);
    GxWorker::Run([width, texOffsets] {
        GXSetLineWidth(static_cast<u8>(width), static_cast<GXTexOffset>(texOffsets));
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetLineWidth, GX__SetLineWidth, (uint32_t width, uint32_t texOffsets), (width, texOffsets));

extern "C" void GX__SetPointSize(uint32_t pointSize, uint32_t texOffsets) {
    UpdateGxData(kGxDataLinePointSize, 8, 8, pointSize);
    UpdateGxData(kGxDataLinePointSize, 19, 3, texOffsets);
    GxWorker::Run([pointSize, texOffsets] {
        GXSetPointSize(static_cast<u8>(pointSize), static_cast<GXTexOffset>(texOffsets));
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetPointSize, GX__SetPointSize, (uint32_t pointSize, uint32_t texOffsets), (pointSize, texOffsets));

// ============================================================================
// Begin/End Drawing
// ============================================================================

namespace {
thread_local bool g_inGxBeginOrFifo = false;
thread_local std::chrono::steady_clock::time_point g_nextDeferredTimingPoll{};
}

void ServiceDeferredTiming() {
    if (g_inGxBeginOrFifo) {
        return;
    }

    Netplay::Clock::Poll();
    const auto now = Netplay::Clock::Now();
    if (now < g_nextDeferredTimingPoll) {
        return;
    }
    g_nextDeferredTimingPoll = now + std::chrono::milliseconds(1);

    g_inGxBeginOrFifo = true;
    try {
        if (Fiber::GuestFiberManager::IsInitialized()) {
            // keep both guest clocks moving during long draws. reschedule after callbacks unwind.
            VI_HLE_ProcessRetracesDeferred(8);
            OS_HLE_ProcessAlarmsDeferred(8);
            Audio_HLE_PollDeferred();
        } else if (TryGetCpuContext() != nullptr) {
            // Same interrupt isolation as the deferred paths above: this GX call
            // is mid-execution of a translated function, so the retrace
            // callbacks must not publish their registers into its context.
            GuestInterruptCallbackContext interrupt;
            VI_HLE_PollRetrace(interrupt.get());
        }
    } catch (...) {
        g_inGxBeginOrFifo = false;
        throw;
    }
    g_inGxBeginOrFifo = false;
    // let the sound thread consume the dma notification between draws.
    OS_HLE_RescheduleAfterWait();
}

static void GxBeginImpl(uint32_t t, uint32_t vf, uint32_t nv);

extern "C" void GX__Begin_HLE(uint32_t t, uint32_t vf, uint32_t nv) {
    const uint8_t opcode = static_cast<uint8_t>(t | vf);
    nv = static_cast<uint16_t>(nv);
    if (Netplay::Probe::current) Netplay::Probe::current->Draw((uint32_t(opcode) << 16) | nv);
    if(IsDisplayListActive()){
        FlushDisplayListLayout();
        WriteDisplayListData(opcode, 1);
        WriteDisplayListData(nv, 2);
        return;
    }
    t = opcode & 0xf8u;
    vf = opcode & 7u;
    ServiceDeferredTiming();
    if (GxVtxShadow::OnGameThread()) GxVtxShadow::g_tracker.Begin(vf, nv);
    GX_DEFER_CALL(GxBeginImpl, t, vf, nv);
    GxBeginImpl(t, vf, nv);
}

static void GxBeginImpl(uint32_t t, uint32_t vf, uint32_t nv) {
    GxStream::PublishAuroraVtxState(static_cast<GXVtxFmt>(vf));
    if (g_hleGxState.particle != 0 && t == GX_QUADS && nv == 4) {
        GXSetVertexOwner(g_hleGxState.particle);
    }
    g_hleGxState.currentVtxFmt=(GXVtxFmt)vf; g_hleGxState.currentPrim=(GXPrimitive)t;
    g_hleGxState.vertsRemaining=nv; g_hleGxState.inBegin=nv!=0; g_hleGxState.auroraBeginCalled=false;
    g_hleGxState.fifoReadOffset = 0;
    g_hleGxState.fifoByteCount=0; g_hleGxState.ResetVertex();
    g_hleGxState.fifoPendingDrawBytes = 0;
    GxStream::PrepareImmediateDirectDraw();
}
PPC_NATIVE_OVERRIDE_VOID(GXBegin, GX__Begin_HLE, (uint32_t t, uint32_t vf, uint32_t nv), (t, vf, nv));

extern "C" void GX__End_HLE() {
    if (IsDisplayListActive()) return;
    if (GxVtxShadow::OnGameThread()) GxVtxShadow::g_tracker.End();
    GX_DEFER_CALL0(GX__End_HLE);
    g_hleGxState.fifoDirectBytesRemaining = 0;
    g_hleGxState.inBegin=false; GXEnd(); }
PPC_NATIVE_OVERRIDE_VOID(GXEnd, GX__End_HLE, (), ());


extern "C" void GX__DrawSphere(uint32_t numMajor, uint32_t numMinor) {
    // It draws through a temporary layout and restores it behind the game-thread setters' back.
    if (GxVtxShadow::OnGameThread()) GxVtxShadow::g_tracker.Invalidate();
    if (GxWorker::ShouldDefer()) {
        EnsureAuroraFrameActive();
        GxWorker::Submit([=] { GX__DrawSphere(numMajor, numMinor); });
        return;
    }
    constexpr uint32_t kAttrCount = 26;
    constexpr float kSphereRadius = 1.0f;
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kTwoPi = kPi * 2.0f;

    std::array<GXAttrType, kAttrCount> savedVtxDesc{};
    std::array<VtxAttrFmt, kAttrCount> savedFmt3{};
    for (uint32_t i = 0; i < kAttrCount; ++i) {
        savedVtxDesc[i] = GxStream::DescriptorType(g_hleGxState.vtxDesc, g_hleGxState.nbtSelected, i);
        savedFmt3[i] = g_hleGxState.vtxAttrFmt[GX_VTXFMT3][i];
    }

    const bool hadTex0 = savedVtxDesc[GX_VA_TEX0] != GX_NONE;

    bool drawOpen = false;
    try {
        EnsureAuroraFrameActive();

        ClearVtxDescHle();

        GX__SetVtxDesc(GX_VA_POS, GX_DIRECT);
        GX__SetVtxDesc(GX_VA_NRM, GX_DIRECT);
        GX__SetVtxAttrFmt(GX_VTXFMT3, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
        GX__SetVtxAttrFmt(GX_VTXFMT3, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
        if (hadTex0) {
            GX__SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
            GX__SetVtxAttrFmt(GX_VTXFMT3, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
        }

        const float majorStep = kPi / static_cast<float>(numMajor);
        const float minorStep = kTwoPi / static_cast<float>(numMinor);
        const float invRadius = 1.0f / kSphereRadius;

        for (uint32_t major = 0; major < numMajor; ++major) {
            const float major0 = static_cast<float>(major) * majorStep;
            const float major1 = major0 + majorStep;

            const float ring0 = kSphereRadius * std::sin(major0);
            const float ring1 = kSphereRadius * std::sin(major1);
            const float z0 = kSphereRadius * std::cos(major0);
            const float z1 = kSphereRadius * std::cos(major1);

            const uint16_t vertexCount = static_cast<uint16_t>(((numMinor + 1u) * 2u) & 0xFFFEu);
            GXBegin(GX_TRIANGLESTRIP, GX_VTXFMT3, vertexCount);
            drawOpen = true;

            const float nz0 = z0 * invRadius;
            const float nz1 = z1 * invRadius;

            for (uint32_t minor = 0; minor <= numMinor; ++minor) {
                const float minorAngle = static_cast<float>(minor) * minorStep;
                const float c = std::cos(minorAngle);
                const float s = std::sin(minorAngle);

                const float x1 = c * ring1;
                const float y1 = s * ring1;
                GXPosition3f32(x1, y1, z1);
                GXNormal3f32(x1 * invRadius, y1 * invRadius, nz1);
                if (hadTex0) {
                    GXTexCoord2f32(static_cast<float>(minor) / static_cast<float>(numMinor),
                                   static_cast<float>(major + 1u) / static_cast<float>(numMajor));
                }

                const float x0 = c * ring0;
                const float y0 = s * ring0;
                GXPosition3f32(x0, y0, z0);
                GXNormal3f32(x0 * invRadius, y0 * invRadius, nz0);
                if (hadTex0) {
                    GXTexCoord2f32(static_cast<float>(minor) / static_cast<float>(numMinor),
                                   static_cast<float>(major) / static_cast<float>(numMajor));
                }
            }
            GXEnd();
            drawOpen = false;
        }
    } catch (...) {
        if (drawOpen) {
            GXEnd();
            drawOpen = false;
        }
    }

    ClearVtxDescHle();
    for (uint32_t attr = 0; attr < kAttrCount; ++attr) {
        const GXAttrType type = savedVtxDesc[attr];
        if (type != GX_NONE || attr == GX_VA_POS) {
            GX__SetVtxDesc(attr, static_cast<uint32_t>(type));
        }
    }
    for (uint32_t attr = GX_VA_POS; attr <= GX_VA_TEX7; ++attr) {
        const VtxAttrFmt& fmt = savedFmt3[attr];
        GX__SetVtxAttrFmt(GX_VTXFMT3, attr, static_cast<uint32_t>(fmt.cnt), static_cast<uint32_t>(fmt.type), fmt.frac);
    }
}
PPC_NATIVE_OVERRIDE_VOID(GXDrawSphere, GX__DrawSphere, (uint32_t numMajor, uint32_t numMinor), (numMajor, numMinor));
