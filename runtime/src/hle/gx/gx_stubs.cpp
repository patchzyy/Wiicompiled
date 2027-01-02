#include "gx_internal.h"
#include "gx_interrupts.h"
#include "hle/os/guest_interrupt_scope.h"
#include "runtime_log.h"
#include "hle_stubs.h"

extern "C" void __GXSetSUTexRegs();

// ============================================================================
// FIFO Write Helpers
// ============================================================================

extern "C" void GX_HLE_FIFO_WriteFloat(float val) {
    u32 raw; std::memcpy(&raw, &val, 4);
    try { GX_HLE_FIFO_Write32(raw); } catch (...) { RT_LOGF(RT_TAG_GX, "FIFO write float failed\n"); }
}

static void FlushGuestDirtyState(bool drawSync) {
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (!gd) return;
        if (Memory::Read32(gd + 0x5FCu)) GX__SetDirtyState();
        if (drawSync) Memory::Write16(gd + 2, 0);
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("FlushGuestDirtyState", e); }
}

extern "C" void GX__SetDrawSync(uint32_t token) {
    // no frame is needed for this: a token after the last draw of one has nothing left to wait for
    GxWorker::Run([token] {
        AuroraGXSync();
        GxInterrupts::PostToken(static_cast<uint16_t>(token));
    });
    // the guest may only wait for the interrupt from here
    GxWorker::Kick();
    FlushGuestDirtyState(true);
}

PPC_NATIVE_OVERRIDE_VOID(GXSetDrawSync, GX__SetDrawSync, (uint32_t token), (token));

extern "C" uint32_t GX__ReadDrawSync() {
    // a guest polling the token may not submit any more work.
    GxWorker::Kick();
    return GxInterrupts::LastToken();
}
PPC_NATIVE_OVERRIDE(GXReadDrawSync, GX__ReadDrawSync, uint32_t, (), ());

extern "C" void GX__EnableBreakPt(uint32_t address) {
    const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
    if (!gd) return;
    // enable fifo reads, breakpoint detection and its interrupt.
    const uint32_t control = Memory::Read32(gd + 8) | 0x23u;
    Memory::Write32(gd + 8, control);
    const uint16_t id = GxInterrupts::ArmBreakPoint(address, static_cast<uint16_t>(control));
    // the host submits commands directly, so mark the current end of the queue.
    GxWorker::Run([id] {
        AuroraGXSync();
        GxInterrupts::ReachBreakPoint(id);
    });
    GxWorker::Kick();
}
PPC_NATIVE_OVERRIDE_VOID(GXEnableBreakPt, GX__EnableBreakPt, (uint32_t address), (address));

extern "C" void GX__DrawDone() {
    VI_HLE_NoteDrawThread();
    ServiceDeferredTiming();
    if (GxWorker::ShouldDefer() && g_auroraFrameBeginDeferred) {
        // Drain the copy before starting the next frame. Keep the normal
        // draw-done token and callback even when the frame ended early.
        GxWorker::Sync(PerfStats::WaitSite::GXDrawDone);
        BeginDeferredAuroraFrame();
    }
    {
        GX_SYNC_INLINE(PerfStats::WaitSite::GXDrawDone);
        FlushGuestDirtyState(false);
        try { Memory::Write8(kGxDrawDoneFlagAddr, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXDrawDone", e); }
        {
            PerfStats::WaitScope wait{PerfStats::WaitSite::GXDrawDone};
            GXDrawDone();
        }
    }
    {
        // the game's handler can present, so it needs the worker back
        GuestInterruptScope interrupt;
        GxInterrupts::FinishDraw();
        // the sdk handler owns the flag, including while its interrupt is masked.
        constexpr uint32_t finishHandler = 0x80003040u + 4u * 0x13u;
        if (!Memory::Read32(finishHandler)) {
            try { Memory::Write8(kGxDrawDoneFlagAddr, 1); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXDrawDone", e); }
        }
    }
    OS_HLE_RescheduleAfterWait();
}
PPC_NATIVE_OVERRIDE_VOID(GXDrawDone, GX__DrawDone, (), ());

extern "C" void GX__PixModeSync() {
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) Memory::Write16(gd + 2, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXPixModeSync", e); }
    GxWorker::Run([] { GXPixModeSync(); });
}
PPC_NATIVE_OVERRIDE_VOID(GXPixModeSync, GX__PixModeSync, (), ());

// ============================================================================
// Hardware Revision / Thread Query - No-ops
// ============================================================================

extern "C" void __GX__InitRevisionBits() {}
PPC_NATIVE_OVERRIDE_VOID(__GXInitRevisionBits, __GX__InitRevisionBits, (), ());

// ============================================================================
// Texture State Management - Aurora handles internally
// ============================================================================

extern "C" void __GX__SetSUTexRegs() {
    GxWorker::Run([] { __GXSetSUTexRegs(); });
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) Memory::Write16(gd + 2, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXSetSUTexRegs", e); }
}
PPC_NATIVE_OVERRIDE_VOID(__GXSetSUTexRegs, __GX__SetSUTexRegs, (), ());

extern "C" void __GX__SetTmemConfig(uint32_t mode) {
    // TMEM layout configuration - Aurora manages internally
    (void)mode;
}
PPC_NATIVE_OVERRIDE_VOID(__GXSetTmemConfig, __GX__SetTmemConfig, (uint32_t mode), (mode));

extern "C" void __GX__FlushTextureState() {
    // BP texture state flush - Aurora handles via API
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) Memory::Write16(gd + 2, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXFlushTextureState", e); }
}
PPC_NATIVE_OVERRIDE_VOID(__GXFlushTextureState, __GX__FlushTextureState, (), ());

// ============================================================================
// Copy Configuration - No-ops for features Aurora doesn't use
// ============================================================================

extern "C" void GX__SetDispCopyFrame2Field(uint32_t f) {
    GxWorker::Run([f] { GXSetDispCopyFrame2Field(f); });
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            Memory::Write32(gd + 0x23Cu, (Memory::Read32(gd + 0x23Cu) & 0xFFFFCFFFu) | ((f & 3u) << 12));
            Memory::Write32(gd + 0x24Cu, Memory::Read32(gd + 0x24Cu) & 0xFFFFCFFFu);
        }
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXSetDispCopyFrame2Field", e); }
}
PPC_NATIVE_OVERRIDE_VOID(GXSetDispCopyFrame2Field, GX__SetDispCopyFrame2Field, (uint32_t f), (f));

extern "C" void GX__SetCopyClamp(uint32_t c) {
    GxWorker::Run([c] {
        g_copyClamp = static_cast<GXFBClamp>(c);
        GXSetCopyClamp(g_copyClamp);
    });
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            const uint32_t clamp = c & 3u;
            Memory::Write32(gd + 0x23Cu, (Memory::Read32(gd + 0x23Cu) & 0xFFFFFFFCu) | clamp);
            Memory::Write32(gd + 0x24Cu, (Memory::Read32(gd + 0x24Cu) & 0xFFFFFFFCu) | clamp);
        }
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXSetCopyClamp", e); }
}
PPC_NATIVE_OVERRIDE_VOID(GXSetCopyClamp, GX__SetCopyClamp, (uint32_t c), (c));

extern "C" void GX__ClearBoundingBox() {
    GxWorker::Run([] { GXClearBoundingBox(); });
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) Memory::Write16(gd + 2, 0);
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXClearBoundingBox", e); }
}
PPC_NATIVE_OVERRIDE_VOID(GXClearBoundingBox, GX__ClearBoundingBox, (), ());

extern "C" void GX__ReadBoundingBox(uint32_t left, uint32_t top, uint32_t right, uint32_t bottom) {
    GX_SYNC_INLINE();
    uint16_t l, t, r, b;
    GXReadBoundingBox(&l, &r, &t, &b);
    if (left) Memory::Write16(left, l);
    if (top) Memory::Write16(top, t);
    if (right) Memory::Write16(right, r);
    if (bottom) Memory::Write16(bottom, b);
}
PPC_NATIVE_OVERRIDE_VOID(GXReadBoundingBox, GX__ReadBoundingBox,
                         (uint32_t left, uint32_t top, uint32_t right, uint32_t bottom),
                         (left, top, right, bottom));

// ============================================================================
// FIFO/State Management - No-ops
// ============================================================================

extern "C" void GX__SetDirtyState() {
    if (IsDisplayListActive()) FlushDisplayListLayout();
    try { uint32_t gd = Memory::Read32(kGXDataPtrAddr); if (gd) Memory::Write32(gd + 0x5FCu, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXSetDirtyState", e); }
}
PPC_NATIVE_OVERRIDE_VOID(__GXSetDirtyState, GX__SetDirtyState, (), ());

extern "C" void GX__ResetWriteGatherPipe() {
    // WPAR reset - not needed on host
}
PPC_NATIVE_OVERRIDE_VOID(GXResetWriteGatherPipe, GX__ResetWriteGatherPipe, (), ());
