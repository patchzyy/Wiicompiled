#include "gx_internal.h"
#include "gx_vtx_shadow.h"
#include "guest_wait.h"
#include "netplay_clock.h"
#include "runtime_log.h"
#include <dolphin/gd/GDGeometry.h>
#include <dolphin/gx/GXAurora.h>

#include <cstdio>

GxDisplayListState g_dlRecordState{};

void BeginDisplayListRecording(uint32_t listAddr, uint32_t sizeBytes) {
    auto& dl = g_dlRecordState;
    if (dl.active) AuroraGXEndRegisterList(GX_TRUE);
    dl.base = dl.writePtr = listAddr;
    dl.size = sizeBytes;
    dl.count = 0;
    dl.active = listAddr != 0 && sizeBytes != 0;
    dl.overflow = dl.descDirty = false;
    dl.dirtyFormats = 0;
    dl.nbtSelected = g_hleGxState.nbtSelected;
    std::memcpy(dl.vtxDesc, g_hleGxState.vtxDesc, sizeof(dl.vtxDesc));
    std::memcpy(dl.vtxAttrFmt, g_hleGxState.vtxAttrFmt, sizeof(dl.vtxAttrFmt));
    if (dl.active) AuroraGXBeginRegisterList(WriteDisplayListData);
}

// record sdk state changes even when the live layout already matches.
void FlushDisplayListLayout() {
    auto& dl = g_dlRecordState;
    GXFlush();
    constexpr auto cp = RecordCpRegister;
    if (dl.descDirty) {
        const auto& d = dl.vtxDesc;
        uint32_t matrices = 0, textures = 0;
        for (int i = 0; i < 8; ++i) {
            matrices |= (d[GX_VA_TEX0MTXIDX + i] != GX_NONE) << i;
            textures += d[GX_VA_TEX0 + i] != GX_NONE;
        }
        cp(CP_REG_VCD_LO_ID, CP_REG_VCD_LO(d[GX_VA_PNMTXIDX], matrices, d[GX_VA_POS],
                                           d[GX_VA_NRM], d[GX_VA_CLR0], d[GX_VA_CLR1]));
        const auto* t = d + GX_VA_TEX0;
        cp(CP_REG_VCD_HI_ID, CP_REG_VCD_HI(t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]));
        const auto colors = (d[GX_VA_CLR0] != GX_NONE) + (d[GX_VA_CLR1] != GX_NONE);
        const auto normals = dl.nbtSelected ? 2 : (d[GX_VA_NRM] != GX_NONE);
        WriteDisplayListData(0x10, 1);
        WriteDisplayListData(XF_REG_INVERTEXSPEC_ID, 4);
        WriteDisplayListData(XF_REG_INVTXSPEC(colors, normals, textures), 4);
        dl.descDirty = false;
    }
    for (unsigned i = 0; i < GX_MAX_VTXFMT; ++i) {
        if (!(dl.dirtyFormats & (1u << i))) continue;
        const auto& attrs = dl.vtxAttrFmt[i];
        const auto& p = attrs[GX_VA_POS];
        const auto& n = attrs[GX_VA_NRM];
        const auto* c = attrs + GX_VA_CLR0;
        const auto* t = attrs + GX_VA_TEX0;
        cp(CP_REG_VAT_GRP0_ID + i, CP_REG_VAT_GRP0(p.cnt, p.type, p.frac, n.cnt != GX_NRM_XYZ,
            n.type, c[0].cnt, c[0].type, c[1].cnt, c[1].type, t[0].cnt, t[0].type, t[0].frac,
            1u, n.cnt == GX_NRM_NBT3));
        cp(CP_REG_VAT_GRP1_ID + i, CP_REG_VAT_GRP1(t[1].cnt, t[1].type, t[1].frac, t[2].cnt,
            t[2].type, t[2].frac, t[3].cnt, t[3].type, t[3].frac, t[4].cnt, t[4].type, 1u));
        cp(CP_REG_VAT_GRP2_ID + i, CP_REG_VAT_GRP2(t[4].frac, t[5].cnt, t[5].type, t[5].frac,
            t[6].cnt, t[6].type, t[6].frac, t[7].cnt, t[7].type, t[7].frac));
    }
    dl.dirtyFormats = 0;
}

void EndDisplayListRecording(bool saveContext) {
    if (!g_dlRecordState.active) {
        return;
    }
    FlushDisplayListLayout();
    AuroraGXEndRegisterList(saveContext);
    while (!g_dlRecordState.overflow && (g_dlRecordState.count & 31u)) WriteDisplayListData(0, 1);
    g_dlRecordState.active = false;
    if (!saveContext) {
        auto& g = g_hleGxState;
        std::memcpy(g.vtxDesc, g_dlRecordState.vtxDesc, sizeof(g.vtxDesc));
        std::memcpy(g.vtxAttrFmt, g_dlRecordState.vtxAttrFmt, sizeof(g.vtxAttrFmt));
        g.nbtSelected = g_dlRecordState.nbtSelected;
        g.InvalidateVtxLayoutHash();
        GxVtxShadow::g_tracker.Invalidate();
    }
    // The list was written straight into guest RAM, past the DC notifications the display-list
    // cache keys its write-generation skip on, so re-recording a list in place must bump them.
    GxGuestWrite::NotifyWrite(g_dlRecordState.base, g_dlRecordState.size);
    // Publish the shadow cursor/count so the guest-visible fifo object at
    // kDlFifoAddr matches exactly what the per-write guest updates produced
    // before the state was cached runtime-side.
    try {
        Memory::Write32(kDlWritePtrAddr, g_dlRecordState.writePtr);
        Memory::Write32(kDlCountAddr, g_dlRecordState.count);
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("EndDisplayListRecording", e); }
}

void WriteDisplayListData(uint32_t val, uint32_t sizeBytes) {
    GxDisplayListState& dl = g_dlRecordState;
    if (!dl.active || dl.overflow) {
        return;
    }
    try {
        if (sizeBytes != 1 && sizeBytes != 2) sizeBytes = 4;
        if (sizeBytes > dl.size - dl.count || dl.writePtr > UINT32_MAX - sizeBytes) {
            dl.overflow = true;
            Memory::Write8(kDlFifoAddr + kDlWrapFlagOffset, 1);
            return;
        }
        const uint32_t writePtr = dl.writePtr;
        switch (sizeBytes) {
        case 1:
            Memory::Write8(writePtr, static_cast<uint8_t>(val));
            break;
        case 2:
            Memory::Write16(writePtr, static_cast<uint16_t>(val));
            break;
        default:
            Memory::Write32(writePtr, val);
            break;
        }

        dl.writePtr += sizeBytes;
        dl.count += sizeBytes;
    } catch (const Memory::AccessViolation&) {
        dl.overflow = true;
    }
}

bool RetryNetplayAuroraFrame() {
    if (!Netplay::Clock::Enabled()) return false;

    // a local surface loss must not skip a guest present or delay fifo interrupts.
    GuestWait::BlockCallbacks block;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        UpdateAuroraAndProcessEvents();
        if (aurora_begin_frame()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);
    RT_LOGF(RT_TAG_GX, "could not begin a frame for 30 seconds, closing netplay session\n");
    ExitForAuroraWindowClose();
}

void BeginNextAuroraFrameWithRetry(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    uint32_t attempts = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        UpdateAuroraAndProcessEvents();
        ++attempts;
        if (BeginAuroraFrame()) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // Retry window expired: the aurora frame stays INACTIVE and every GX
    // command until the next EnsureAuroraFrameActive is silently dropped
    // (draws, one-shot bakes, copies). This is a frame-loss event.
    static uint32_t s_beginExpiredLogCount = 0;
    if (s_beginExpiredLogCount < 256 || (s_beginExpiredLogCount & 255) == 0) {
        RT_LOGF(RT_TAG_GX, "BeginAuroraFrame retry EXPIRED after %u attempts; frame remains inactive (n=%u)\n",
                attempts, s_beginExpiredLogCount + 1);
    }
    ++s_beginExpiredLogCount;
}

void BeginDeferredAuroraFrame() {
    if (!g_auroraFrameBeginDeferred) {
        return;
    }
    if (g_auroraFrameActive.load(std::memory_order_acquire)) {
        g_auroraFrameBeginDeferred = false;
        GxWorker::SetBeforeNextRecord(nullptr);
    } else {
        BeginAuroraFrame();
    }
}

void BeginDeferredAuroraFrameBeforeRecord() {
    // The calling GX entry may be a pure native, and may have updated the vertex shadow already.
    GuestWait::BlockCallbacks block;
    BeginDeferredAuroraFrame();
}

void EnsureAuroraFrameForFifoSlow() {
    // The game thread can't see where draws start in recorded FIFO bytes, so any write may begin the
    // frame. A failed begin is only retried once the next frame is presented.
    static int s_attemptedFrame = -1;
    GuestWait::BlockCallbacks block;
    BeginDeferredAuroraFrame();
    if (g_auroraFrameActive.load(std::memory_order_acquire) || s_attemptedFrame == g_gxFrameCount) {
        return;
    }
    s_attemptedFrame = g_gxFrameCount;
    UpdateAuroraAndProcessEvents();
    BeginAuroraFrame();
}

void EnsureAuroraFrameActive() {
    // The game thread begins frames before it records work for the GX worker.
    if (GxWorker::OnWorker()) {
        return;
    }
    if (!g_auroraFrameActive.load(std::memory_order_acquire)) {
        BeginDeferredAuroraFrame();
    }
    if (!g_auroraFrameActive.load(std::memory_order_acquire)) {
        if (Netplay::Clock::Enabled()) {
            // BeginAuroraFrame handles retries for every netplay caller, including vi.
            UpdateAuroraAndProcessEvents();
            BeginAuroraFrame();
        } else {
            BeginNextAuroraFrameWithRetry();
        }
    }
}

namespace {
// Whether the GX half of the current frame has begun, on either path. Inline frame calls only run
// after a sync, so the ring orders every access.
bool g_frameGxBegun = false;
}

void SetAuroraFrameGxBegun(bool begun) { g_frameGxBegun = begun; }

void GxWorkerBeginFrame() {
    // gfx::begin_frame can briefly fail to map a staging buffer; retry like the inline path does.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    {
        // Mostly blocked on a free frame slot and staging buffer.
        PerfStats::WaitScope wait{PerfStats::WaitSite::FrameSlot};
        while (!(g_frameGxBegun = aurora_begin_frame_gx()) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (!g_frameGxBegun) {
        RT_LOGF(RT_TAG_GX, "GX worker could not begin an aurora frame\n");
    }
}

void GxWorkerEndFrame(AuroraImguiFrame* imgui) {
    if (g_frameGxBegun) {
        aurora_end_frame_gx(imgui);
    } else {
        aurora_release_imgui_frame(imgui);
    }
    g_frameGxBegun = false;
    PerfStats::OnGxWorkerFrame();
}
