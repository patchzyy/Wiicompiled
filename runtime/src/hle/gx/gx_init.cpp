// gx_init.cpp - GX Initialization and FIFO Management
#include "recomp_mod_loader.h"
#include "gx_internal.h"
#include "gx_interrupts.h"
#include "gx_vtx_shadow.h"
#include "runtime_log.h"
#include <dolphin/gx/GXAurora.h>

#include <cstdio>

// Forward declarations for HLE functions used by GXInit
extern "C" void __GX__FifoInit();
extern "C" void GX__SetArray(uint32_t attr, uint32_t base, uint32_t stride);
extern "C" void __GX__PEInit();
extern "C" void __GX__SetTmemConfig(uint32_t mode);
extern "C" void GX__InitFifoBase(uint32_t fa, uint32_t ba, uint32_t s);
// GX__SetCPUFifo is already declared in gx_internal.h.
extern "C" void GX__SetGPFifo(uint32_t fa);
extern "C" void GX__SetViewport(float l, float t, float w, float h, float nz, float fz);
extern "C" void GX__SetScissor(uint32_t l, uint32_t t, uint32_t w, uint32_t h);
extern "C" void GX__SetCopyClamp(uint32_t c);
extern "C" GXFifoObj* GXInit(void* base, u32 size);

// ============================================================================
// GXInit
// ============================================================================


/**
 * GXInit HLE - Initialize the Graphics subsystem
 * This replaces the translated function that writes to MMIO addresses.
 */
extern "C" uint32_t GX__Init(uint32_t fifoBase, uint32_t fifoSize)
{
    GX_SYNC_INLINE();
    if (GxVtxShadow::OnGameThread()) GxVtxShadow::g_tracker.Invalidate();
    const uint32_t kFifoObjAddr = GUEST_ADDRESS(GX::sFifoObj);
    const uint32_t kGXDataAddr = GUEST_ADDRESS(GX::sData);
    constexpr uint32_t kGXDataSize = 0x600u;

    GXInit(GuestToHostPtr(fifoBase, fifoSize), fifoSize);
    AuroraGXSetTextureResolver([](uint32_t address, uint32_t bytes) -> const void* {
        return GuestToHostPtr(address, bytes);
    });
    g_hleGxState.ResetForInit();
    for (uint32_t attr = GX_VA_POS; attr <= GX_LIGHT_ARRAY; ++attr) {
        GX__SetArray(attr, kGXDataAddr, 0);
    }
    GxInterrupts::Init(GxWorker::Kick);
    g_alphaCompareValid = true;
    InvalidateTexObjLoads();

    // Initialize GXData structure in guest memory
    try {
        for (uint32_t offset = 0; offset < kGXDataSize; offset += 4) {
            Memory::Write32(kGXDataAddr + offset, 0);
        }
        Memory::Write8(kGXDataAddr + 0x5f8, 0);
        Memory::Write8(kGXDataAddr + 0x5f9, 1);
        Memory::Write8(kGXDataAddr + 0x5fa, 1);
        Memory::Write32(kGXDataAddr + 0x5e4, 0);
        Memory::Write32(kGXDataAddr + 0x5e8, 0);
        Memory::Write32(kGXDataAddr + 0x5fc, 0);
        Memory::Write32(kGXDataPtrAddr, kGXDataAddr);
        // GXData+0x5F8 was just cleared; drop any stale recording shadow with it.
        BeginDisplayListRecording(0, 0);
    } catch (const ::Memory::AccessViolation& e) {
        RT_LOGF(RT_TAG_GX, "Memory access violation during GXData init: %s\n", e.what());
    }

    __GX__FifoInit();
    GX__InitFifoBase(kFifoObjAddr, fifoBase, fifoSize);
    GX__SetCPUFifo(kFifoObjAddr);
    GX__SetGPFifo(kFifoObjAddr);
    __GX__PEInit();

    try {
        uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            // color, alpha and dither on, back faces culled
            Memory::Write32(gd + kGxDataBlendMode, 0x4100001c);
            Memory::Write32(gd + kGxDataPixelControl, 0x43000000);
            Memory::Write32(gd + kGxDataGenMode, 1u << 14);
            Memory::Write32(gd + 0x174, 0x0f0000ff);
            Memory::Write32(gd + kGxDataLinePointSize, 0x22000606);
            Memory::Write32(gd + 0x170, 0x27000000);
            const uint32_t baseRegs[] = {0x30, 0x38};
            for (int i = 0; i < 2; ++i) {
                uint32_t r = baseRegs[i];
                Memory::Write32(gd + 0x108 + i * 0x10, r << 24);
                Memory::Write32(gd + 0x128 + i * 0x10, (r + 1) << 24);
                Memory::Write32(gd + 0x10c + i * 0x10, (r + 2) << 24);
                Memory::Write32(gd + 0x12c + i * 0x10, (r + 3) << 24);
                Memory::Write32(gd + 0x110 + i * 0x10, (r + 4) << 24);
                Memory::Write32(gd + 0x130 + i * 0x10, (r + 5) << 24);
                Memory::Write32(gd + 0x114 + i * 0x10, (r + 6) << 24);
                Memory::Write32(gd + 0x134 + i * 0x10, (r + 7) << 24);
            }
        }
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("GXInit", e); }

    // games can rely on these without ever setting them
    const uint32_t height = VI_HLE_TvFormat() == VI_PAL ? 528 : 480;
    GX__SetViewport(0, 0, 640, static_cast<float>(height), 0, 1);
    GX__SetScissor(0, 0, 640, height);
    GX__SetCopyClamp(GX_CLAMP_TOP | GX_CLAMP_BOTTOM);

    __GX__SetTmemConfig(2);
    RT_LOGF(RT_TAG_GX, "GX initialized, FIFO at 0x%08X (base=0x%08X size=0x%08X)\n",
            kFifoObjAddr, fifoBase, fifoSize);

    return kFifoObjAddr;
}
PPC_NATIVE_OVERRIDE(GXInit, GX__Init, uint32_t, (uint32_t fifoBase, uint32_t fifoSize), (fifoBase, fifoSize));

// ============================================================================
// FIFO Management
// ============================================================================

extern "C" void GX__InitFifoBase(uint32_t fa, uint32_t base, uint32_t size) {
    // the sdk exposes guest addresses even when the host uses a different fifo
    Memory::Write32(fa, base);
    Memory::Write32(fa + 4, base + size - 4);
    Memory::Write32(fa + 8, size);
    Memory::Write32(fa + 0x0c, size - 0x4000);
    Memory::Write32(fa + 0x10, (size >> 1) & ~31u);
    Memory::Write32(fa + 0x14, base);
    Memory::Write32(fa + 0x18, base);
    Memory::Write32(fa + 0x1c, 0);
    GXInitFifoBase(static_cast<GXFifoObj*>(GuestToHostPtr(fa, sizeof(GXFifoObj))), GuestToHostPtr(base, size), size);
}

extern "C" void GX__SetCPUFifo(uint32_t fa) { GX_SYNC_INLINE(); GXSetCPUFifo((GXFifoObj*)GuestToHostPtr(fa, sizeof(GXFifoObj))); }
PPC_NATIVE_OVERRIDE_VOID(GXSetCPUFifo, GX__SetCPUFifo, (uint32_t fa), (fa));

extern "C" void GX__SetGPFifo(uint32_t fa) { GX_SYNC_INLINE(); GXSetGPFifo((GXFifoObj*)GuestToHostPtr(fa, sizeof(GXFifoObj))); }
PPC_NATIVE_OVERRIDE_VOID(GXSetGPFifo, GX__SetGPFifo, (uint32_t fa), (fa));

// copies the fifo pointers out of registers that never move here
extern "C" void __GX__SaveFifo() {}
PPC_NATIVE_OVERRIDE_VOID(__GXSaveFifo, __GX__SaveFifo, (), ());

extern "C" uint32_t GX__GetCPUFifo(uint32_t fa) {
    GX_SYNC_INLINE();
    auto* fifo = GXGetCPUFifo();
    if (!fifo) return 0;
    // gxgetcpufifo copies the nine sdk words, excluding opaque object padding
    constexpr size_t stateBytes = 0x24;
    auto* dest = GuestToHostPtr(fa, stateBytes);
    if (!dest) return 0;
    std::memmove(dest, fifo, stateBytes);
    RecompMod::ValidateExecutableRange(fa, stateBytes);
    return 1;
}
PPC_NATIVE_OVERRIDE(GXGetCPUFifo, GX__GetCPUFifo, uint32_t, (uint32_t fa), (fa));

extern "C" void __GX__FifoInit()
{
    constexpr uint32_t kCpInterruptId = 0x11u;
    constexpr uint32_t kCpInterruptMask = 0x4000u;
    const uint32_t kCpInterruptHandlerAddr = GUEST_ADDRESS(GXCPInterruptHandler);
    const uint32_t kGxCurrentThreadPtrAddr = GUEST_ADDRESS(GX::sCurrentThread);
    const uint32_t kGxThreadQueueAddr = GUEST_ADDRESS(GX::sFifoThreadQueue);
    const uint32_t kCpuFifoObjAddr = GUEST_ADDRESS(GX::sCPUFifo);
    const uint32_t kGpFifoObjAddr = GUEST_ADDRESS(GX::sGPFifo);
    constexpr size_t kFifoObjSize = 0x24u;
    const uint32_t kFifoWrapFlagAddr = GUEST_ADDRESS(GX::sFifoWrapped);
    const uint32_t kFifoWrapFlag2Addr = (GUEST_ADDRESS(GX::sFifoWrapped) + 0x1u);

    if (IsGuestSymbolKnown(kCpInterruptHandlerAddr)) {
        __OSSetInterruptHandler_hle(kCpInterruptId, kCpInterruptHandlerAddr);
        __OSUnmaskInterrupts_hle(kCpInterruptMask);
    }

    try { Memory::Write32(kGxCurrentThreadPtrAddr, OS__GetCurrentThread_hle()); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXFifoInit", e); }
    try { Memory::Write32(kGxThreadQueueAddr, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXFifoInit", e); }

    auto zeroBlock = [](uint32_t addr, size_t sizeBytes) {
        for (size_t offset = 0; offset < sizeBytes; offset += 4) {
            Memory::Write32(addr + static_cast<uint32_t>(offset), 0);
        }
    };

    try { zeroBlock(kCpuFifoObjAddr, kFifoObjSize); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXFifoInit", e); }
    try { zeroBlock(kGpFifoObjAddr, kFifoObjSize); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXFifoInit", e); }

    try { Memory::Write8(kFifoWrapFlagAddr, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXFifoInit", e); }
    try { Memory::Write8(kFifoWrapFlag2Addr, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXFifoInit", e); }
}

extern "C" void __GX__PEInit()
{
    GX_SYNC_INLINE();
    constexpr uint32_t kPeTokenInterruptId = 0x12u;
    constexpr uint32_t kPeFinishInterruptId = 0x13u;
    constexpr uint32_t kPeTokenInterruptMask = 0x80000000u >> kPeTokenInterruptId;
    constexpr uint32_t kPeFinishInterruptMask = 0x80000000u >> kPeFinishInterruptId;
    const uint32_t kPeTokenHandlerAddr = GUEST_ADDRESS(GXTokenInterruptHandler);
    const uint32_t kPeFinishHandlerAddr = GUEST_ADDRESS(GXFinishInterruptHandler);
    const uint32_t kPeThreadQueueAddr = GUEST_ADDRESS(GX::sFinishQueue);

    if (IsGuestSymbolKnown(kPeTokenHandlerAddr)) {
        __OSSetInterruptHandler_hle(kPeTokenInterruptId, kPeTokenHandlerAddr);
        __OSUnmaskInterrupts_hle(kPeTokenInterruptMask);
    }
    if (IsGuestSymbolKnown(kPeFinishHandlerAddr)) {
        __OSSetInterruptHandler_hle(kPeFinishInterruptId, kPeFinishHandlerAddr);
        __OSUnmaskInterrupts_hle(kPeFinishInterruptMask);
    }

    try { Memory::Write32(kPeThreadQueueAddr, 0); } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXPEInit", e); }
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            const uint16_t cur = Memory::Read16(gd + 0x0Au);
            Memory::Write16(gd + 0x0Au, static_cast<uint16_t>(cur | 0x000Fu));
        }
    } catch (const ::Memory::AccessViolation& e) { LogGxMemoryError("__GXPEInit", e); }
}
PPC_NATIVE_OVERRIDE_VOID(__GXPEInit, __GX__PEInit, (), ());

// ============================================================================
// Display List Recording
// ============================================================================

namespace {
// Display-list recording runs inline: the guest list buffer and its size are needed synchronously.
bool g_dlInline = false;
}

extern "C" void GX__BeginDisplayList(uint32_t la, uint32_t s) {
    if (!g_dlInline) {
        GxWorker::BeginInline();
        g_dlInline = true;
    }
    try {
        uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (!gd) return;
        if (Memory::Read32(gd + 0x5FCu)) GX__SetDirtyState();
        if (Memory::Read8(gd + 0x5F9u)) {
            const uint32_t saved = GUEST_ADDRESS(GX::sDisplayListSavedData);
            std::memcpy(Memory::GetPointer(saved, 0x600), Memory::GetPointer(gd, 0x600), 0x600);
            RecompMod::ValidateExecutableRange(saved, 0x600);
        }
        Memory::Write32((GUEST_ADDRESS(GX::sDisplayListFifo) + 0x4u), la + s - 4u);
        Memory::Write32((GUEST_ADDRESS(GX::sDisplayListFifo) + 0x1Cu), 0);
        Memory::Write8(kDlFifoAddr + kDlWrapFlagOffset, 0);
        Memory::Write32(GUEST_ADDRESS(GX::sDisplayListFifo), la);
        Memory::Write32((GUEST_ADDRESS(GX::sDisplayListFifo) + 0x8u), s);
        Memory::Write32((GUEST_ADDRESS(GX::sDisplayListFifo) + 0x14u), la);
        Memory::Write32((GUEST_ADDRESS(GX::sDisplayListFifo) + 0x18u), la);
        Memory::Write8(gd + 0x5F8u, 1u);
        // Mirror the guest fifo-object fields the FIFO write path consumes so
        // HleFifoWrite never has to read them back out of guest memory.
        GXFlush();
        BeginDisplayListRecording(la, s);
        GX__GetCPUFifo(GUEST_ADDRESS(GX::sDisplayListOldCpuFifo));
        GX__SetCPUFifo(GUEST_ADDRESS(GX::sDisplayListFifo));
    } catch (const ::Memory::AccessViolation& e) {
        LogGxMemoryError("GXBeginDisplayList", e);
    } catch (const std::exception& e) {
        if (IsFirstGxError("GXBeginDisplayList failed")) RT_LOGF(RT_TAG_GX, "GXBeginDisplayList failed: %s\n", e.what());
    }
}
PPC_NATIVE_OVERRIDE_VOID(GXBeginDisplayList, GX__BeginDisplayList, (uint32_t la, uint32_t s), (la, s));

static void EndDisplayListInline() {
    if (g_dlInline) {
        g_dlInline = false;
        GxWorker::EndInline();
    }
}

extern "C" uint32_t GX__EndDisplayList() {
    try {
        GXFlush();
        GX__GetCPUFifo(GUEST_ADDRESS(GX::sDisplayListFifo));
        GX__SetCPUFifo(GUEST_ADDRESS(GX::sDisplayListOldCpuFifo));

        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        const bool saveContext = !gd || Memory::Read8(gd + 0x5F9u) != 0;
        if (gd) {
            if (saveContext) {
                const int32_t interruptLevel = OS__DisableInterrupts();
                const uint32_t savedWord8 = Memory::Read32(gd + 0x08u);
                std::memcpy(Memory::GetPointer(gd, 0x600),
                            Memory::GetPointer(GUEST_ADDRESS(GX::sDisplayListSavedData), 0x600),
                            0x600);
                RecompMod::ValidateExecutableRange(gd, 0x600);
                Memory::Write32(gd + 0x08u, savedWord8);
                OS__RestoreInterrupts(interruptLevel);
            }
            Memory::Write8(gd + 0x5F8u, 0);
        }

        // Publish the cached cursor/count before the count is read back below.
        // Done unconditionally: the original read of GXData+0x5F8 returned
        // "inactive" whenever the GXData pointer was null, so recording must
        // stop here even on the gd == 0 path.
        EndDisplayListRecording(saveContext);
        EndDisplayListInline();

        if (g_dlRecordState.overflow || Memory::Read8(kDlFifoAddr + kDlWrapFlagOffset)) return 0;
        return Memory::Read32(kDlCountAddr);
    } catch (...) {
        // Leaving the shadow active would silently swallow every subsequent
        // FIFO write into a dead list.
        EndDisplayListRecording();
        EndDisplayListInline();
        return 0;
    }
}
PPC_NATIVE_OVERRIDE(GXEndDisplayList, GX__EndDisplayList, uint32_t, (), ());

// ============================================================================
// Flush
// ============================================================================

extern "C" void GX__Flush() {
    if (IsDisplayListActive()) {
        FlushDisplayListLayout();
        return;
    }
    // EGG flushes right after GXCopyDisp. The frame end already handed the worker every command and
    // nothing was recorded since, so this flush must not begin the next frame; pending dirty state
    // goes out with that frame's first draw.
    if (GxWorker::ShouldDefer() && g_auroraFrameBeginDeferred) {
        return;
    }
    GX_DEFER_CALL0(GX__Flush);
    GXFlush();
}
PPC_NATIVE_OVERRIDE_VOID(GXFlush, GX__Flush, (), ());

// both throw away the commands the gpu hasn't run yet, for a gpu that hangs. aurora's never does.
extern "C" void GX__AbortFrame() {}
PPC_NATIVE_OVERRIDE_VOID(GXAbortFrame, GX__AbortFrame, (), ());
PPC_NATIVE_OVERRIDE_VOID(__GXAbort, GX__AbortFrame, (), ());
