// Data/instruction/locked cache maintenance HLE.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>

#include "abi_bridge.h"
#include "memory.h"
#include "hle_stubs.h"
#include "ppc_runtime.h"
#include "runtime_log.h"
#include "os_host_call.h"
#include "recomp_mod_loader.h"

// ============================================================================
// Data cache maintenance (DCInvalidate/Flush/Store)
// These touch hardware on console; on host we fast-path them to avoid huge
// translated loops while still validating the guest range.
// ============================================================================
namespace {
struct CacheRange {
    uint32_t start = 0;
    uint32_t size = 0;
};

constexpr uint32_t kCacheLineSize = 32;

bool NormalizeCacheRange(uint32_t addr, uint32_t length, CacheRange& out)
{
    if (length == 0) {
        return false;
    }

    const uint32_t alignedStart = addr & ~(kCacheLineSize - 1u);
    const uint64_t end = static_cast<uint64_t>(addr) + static_cast<uint64_t>(length) + (kCacheLineSize - 1u);
    const uint64_t alignedEnd = end & ~(static_cast<uint64_t>(kCacheLineSize) - 1u);
    if (alignedEnd <= alignedStart || alignedEnd >= 0x100000000ull) {
        return false;
    }

    out.start = alignedStart;
    out.size = static_cast<uint32_t>(alignedEnd - alignedStart);
    return out.size != 0;
}

bool ValidateCacheRange(const char* label, const CacheRange& range)
{
    if (range.size == 0) {
        return false;
    }

    if (!::Memory::Contains(range.start, range.size)) {
        RT_LOG(RT_TAG_OS) << label << ": range 0x" << std::hex << range.start
                  << " len=0x" << range.size << std::dec
                  << " outside guest memory; skipping" << std::endl;
        return false;
    }
    return true;
}

void ValidateCodeLines(uint32_t addr, uint32_t length)
{
    if (!length || !RecompMod::g_executableWriteGuardEnabled.load(std::memory_order_relaxed)) return;
    constexpr uint64_t space = uint64_t{1} << 32;
    const auto first = addr & ~(kCacheLineSize - 1);
    const auto last = (uint64_t(addr) + length + kCacheLineSize - 1) & ~(uint64_t(kCacheLineSize) - 1);
    RecompMod::ValidateExecutableRange(first, std::min(last, space) - first);
    if (last > space) RecompMod::ValidateExecutableRange(0, last - space);
}

void DcRangeOp(const char* label, uint32_t addr, uint32_t length, bool invalidate = false)
{
    ValidateCodeLines(addr, length);
    CacheRange range{};
    if (!NormalizeCacheRange(addr, length, range)) return;
    if (!ValidateCacheRange(label, range)) return;
    OsHostCall::NotifyGuestCacheOp(range.start, range.size, invalidate);
}
} // namespace

extern "C" void DCInvalidateRange_HLE(uint32_t addr, uint32_t length)
{
    DcRangeOp("DCInvalidateRange_HLE", addr, length, true);
}

extern "C" void DCFlushRange_HLE(uint32_t addr, uint32_t length)
{
    DcRangeOp("DCFlushRange_HLE", addr, length);
}

extern "C" void DCStoreRange_HLE(uint32_t addr, uint32_t length)
{
    DcRangeOp("DCStoreRange_HLE", addr, length);
}

extern "C" void DCFlushRangeNoSync(uint32_t addr, uint32_t length)
{
    DcRangeOp("DCFlushRangeNoSync", addr, length);
}

extern "C" void DCStoreRangeNoSync(uint32_t addr, uint32_t length)
{
    DcRangeOp("DCStoreRangeNoSync", addr, length);
}

PPC_NATIVE_OVERRIDE_VOID(DCInvalidateRange, DCInvalidateRange_HLE, (uint32_t addr, uint32_t length), (addr, length));
PPC_NATIVE_OVERRIDE_VOID(DCFlushRange, DCFlushRange_HLE, (uint32_t addr, uint32_t length), (addr, length));
PPC_NATIVE_OVERRIDE_VOID(DCStoreRange, DCStoreRange_HLE, (uint32_t addr, uint32_t length), (addr, length));
PPC_NATIVE_OVERRIDE_VOID(DCFlushRangeNoSync, DCFlushRangeNoSync, (uint32_t addr, uint32_t length), (addr, length));
PPC_NATIVE_OVERRIDE_VOID(DCStoreRangeNoSync, DCStoreRangeNoSync, (uint32_t addr, uint32_t length), (addr, length));

extern "C" void ICInvalidateRange_HLE(uint32_t addr, uint32_t length)
{
    ValidateCodeLines(addr, length);
}

extern "C" void ICFlashInvalidate_HLE()
{
    RecompMod::ValidateAllExecutableCode();
}

namespace {

constexpr uint32_t kCacheOpLineSize = 32u;
constexpr uint32_t kLcOpPageSize = 4096u;
constexpr uint32_t kLcOpMaxBlocksPerTransfer = 128u;
constexpr uint32_t kHid2LockedCacheEnable = 0x10000000u;
constexpr uint32_t kHid2DmaErrorEnables = 0x000f0000u;

uint32_t AlignDown32(uint32_t value)
{
    return value & ~(kCacheOpLineSize - 1u);
}

uint32_t AlignUp32(uint32_t value)
{
    return (value + (kCacheOpLineSize - 1u)) & ~(kCacheOpLineSize - 1u);
}

uint32_t DecodeLcBlockCount(uint32_t encodedBlockCount)
{
    const uint32_t blocks = encodedBlockCount & 0x7Fu;
    return blocks == 0 ? kLcOpMaxBlocksPerTransfer : blocks;
}

bool CopyGuestRange(uint32_t dstAddr, uint32_t srcAddr, uint32_t len, const char* opName)
{
    if (len == 0) {
        return true;
    }

    try {
        auto* dst = ::Memory::GetPointer(dstAddr, len);
        auto* src = ::Memory::GetPointer(srcAddr, len);
        MemoryInline::OpenHeldPages(srcAddr, len, false);
        std::memmove(dst, src, len);
        RecompMod::ValidateExecutableRange(dstAddr, len);
        return true;
    } catch (const ::Memory::AccessViolation& e) {
        RT_LOG(RT_TAG_OS) << opName << ": memory access failed @0x" << std::hex << e.address()
                  << " len=0x" << len << std::dec << " (" << e.reason() << ")" << std::endl;
        return false;
    }
}

} // namespace

extern "C" void DCZeroRange_HLE(CpuContext* ctx)
{
    const uint32_t addr = static_cast<uint32_t>(ctx->gpr[3]);
    const uint32_t len = static_cast<uint32_t>(ctx->gpr[4]);
    if (len == 0) {
        return;
    }

    const uint32_t alignedAddr = AlignDown32(addr);
    const uint32_t alignedLen = AlignUp32((addr - alignedAddr) + len);

    // kachow kachow kachow kachow kachow 
    // cars 2, my beloved
    // kachow kachow kachow kachow kachow
    // (kachow)
    // ok but forreal, cars 2 zeroes the first 32kb of ram, but since the wii doesnt instantly write to ram but has cache
    // the fuckers that made the game didnt want people to emulate the game, so they just go "jk" and throw the cache away causing it
    // to never actually get written to ram.
    // so on real hardware its fine but here it breaks, dolphin had the same issue (https://dolphin-emu.org/blog/2025/09/16/dolphin-progress-report-release-2509)
    // anyways that was fun, a human comment!? in this codebase! that must be celebrated!!11 i thought this was AI slop??
    // — here have some em-dashes !!! — — —— ——— —— !!! wow !!! This comment is load-bearing!
    // smoke test!
    if (alignedAddr == ::Memory::kMem1CachedBase) {
        return;
    }
    try {
        auto* dst = ::Memory::GetPointer(alignedAddr, alignedLen);
        std::memset(dst, 0, alignedLen);
        RecompMod::ValidateExecutableRange(alignedAddr, alignedLen);
        OsHostCall::NotifyGuestRamDmaWrite(alignedAddr, alignedLen);
    } catch (const ::Memory::AccessViolation& e) {
        RT_LOG(RT_TAG_OS) << "DCZeroRange: memory access failed @0x" << std::hex << e.address()
                  << " len=0x" << alignedLen << std::dec << " (" << e.reason() << ")" << std::endl;
    }
}

extern "C" void LCEnable_HLE(CpuContext* ctx)
{
    ctx->hid2 |= kHid2LockedCacheEnable | kHid2DmaErrorEnables;
}

extern "C" void LCDisable_HLE(CpuContext* ctx)
{
    ctx->hid2 &= ~kHid2LockedCacheEnable;
}

extern "C" void LCLoadBlocks_HLE(CpuContext* ctx)
{
    const uint32_t dstAddr = static_cast<uint32_t>(ctx->gpr[3]);
    const uint32_t srcAddr = static_cast<uint32_t>(ctx->gpr[4]);
    const uint32_t blocks = DecodeLcBlockCount(static_cast<uint32_t>(ctx->gpr[5]));
    const uint32_t len = blocks * kCacheOpLineSize;
    if (CopyGuestRange(dstAddr, srcAddr, len, "LCLoadBlocks")) {
        // RAM->LC loads are DMA reads on console, but the destination range is
        // still a guest RAM alias as far as the runtime is concerned; notify it
        // the same way LCStoreBlocks below does.
        OsHostCall::NotifyGuestRamDmaWrite(dstAddr, len);
    }
}

extern "C" void LCStoreBlocks_HLE(CpuContext* ctx)
{
    const uint32_t dstAddr = static_cast<uint32_t>(ctx->gpr[3]);
    const uint32_t srcAddr = static_cast<uint32_t>(ctx->gpr[4]);
    const uint32_t blocks = DecodeLcBlockCount(static_cast<uint32_t>(ctx->gpr[5]));
    const uint32_t len = blocks * kCacheOpLineSize;
    if (CopyGuestRange(dstAddr, srcAddr, len, "LCStoreBlocks")) {
        // LC->RAM stores are DMA writes on console; no flush follows them.
        OsHostCall::NotifyGuestRamDmaWrite(dstAddr, len);
    }
}

extern "C" uint32_t LCStoreData_HLE(CpuContext* ctx)
{
    const uint32_t dstAddr = static_cast<uint32_t>(ctx->gpr[3]);
    const uint32_t srcAddr = static_cast<uint32_t>(ctx->gpr[4]);
    // locked cache dma transfers whole lines, including the final partial line
    const uint32_t len = AlignUp32(ctx->gpr[5]);
    if (CopyGuestRange(dstAddr, srcAddr, len, "LCStoreData") && len != 0) {
        OsHostCall::NotifyGuestRamDmaWrite(dstAddr, len);
    }

    const uint32_t pagesQueued = len == 0 ? 0u : 1u + (len - 1u) / kLcOpPageSize;
    ctx->gpr[3] = pagesQueued;
    return pagesQueued;
}

extern "C" uint32_t LCQueueLength_HLE()
{
    // We execute LC transfers synchronously, so the DMA queue is always drained.
    return 0;
}

extern "C" void LCQueueWait_HLE(CpuContext*)
{
    // Synchronous HLE copy completes immediately.
}

extern "C" void DCEnable_HLE(CpuContext* cpu)
{
    cpu->hid0 |= 0x4000u;
}

extern "C" void ICEnable_HLE(CpuContext* cpu)
{
    cpu->hid0 |= 0x8000u;
}

extern "C" void OS____CacheInit(CpuContext* cpu)
{
    ICEnable_HLE(cpu);
    DCEnable_HLE(cpu);
}

PPC_NATIVE_OVERRIDE_VOID(DCEnable, DCEnable_HLE, (CpuContext* cpu), (cpu));
PPC_NATIVE_OVERRIDE_VOID(DCZeroRange, DCZeroRange_HLE, (CpuContext* ctx), (ctx)); // DCZeroRange
PPC_NATIVE_OVERRIDE_VOID(ICInvalidateRange, ICInvalidateRange_HLE, (uint32_t addr, uint32_t length), (addr, length)); // ICInvalidateRange
PPC_NATIVE_OVERRIDE_VOID(ICFlashInvalidate, ICFlashInvalidate_HLE, (), ()); // ICFlashInvalidate
PPC_NATIVE_OVERRIDE_VOID(ICEnable, ICEnable_HLE, (CpuContext* cpu), (cpu));
PPC_NATIVE_OVERRIDE_VOID(__LCEnable, LCEnable_HLE, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(LCEnable, LCEnable_HLE, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(LCDisable, LCDisable_HLE, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(LCLoadBlocks, LCLoadBlocks_HLE, (CpuContext* ctx), (ctx)); // LCLoadBlocks
PPC_NATIVE_OVERRIDE_VOID(LCStoreBlocks, LCStoreBlocks_HLE, (CpuContext* ctx), (ctx)); // LCStoreBlocks
PPC_NATIVE_OVERRIDE(LCStoreData, LCStoreData_HLE, uint32_t, (CpuContext* ctx), (ctx)); // LCStoreData
PPC_NATIVE_OVERRIDE(LCQueueLength, LCQueueLength_HLE, uint32_t, (), ());
PPC_NATIVE_OVERRIDE_VOID(LCQueueWait, LCQueueWait_HLE, (CpuContext* ctx), (ctx)); // LCQueueWait
PPC_NATIVE_OVERRIDE_VOID(__OSCacheInit, OS____CacheInit, (CpuContext* cpu), (cpu));
