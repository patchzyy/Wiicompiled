// THPVideoDecode runs its own translated PPC on a host worker (OsHostCall) while the THP
// VideoDecode thread is parked, so the game thread no longer waits out a movie frame decode.
// The decode only touches memory the decoder thread owns until VideoDecode publishes the frame:
// the read buffer, the texture set it took from the free queue, the work buffer, THP's own
// statics and the locked cache. The locked cache is also nw4r g3d's matrix scratch, so the
// decoder's tiles move to a private window first. MKW_THP_HOST_DECODE=0 keeps it inline.

#include "abi_bridge.h"
#include "guest_abi/guest_symbols.h"
#include "guest_function_imports.h"
#include "memory.h"
#include "hle/os/os_host_call.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

// OS globals: the running OSThread.
constexpr uint32_t kRunningThreadAddr = 0x800000E4u;

constexpr uint32_t kLockedCacheBase = 0xE0000000u;
constexpr uint32_t kLockedCacheSize = 0x4000u;
// Past the 16 KiB that exist on console, inside the runtime's locked-cache mapping; nothing
// else on the guest side can address it.
constexpr uint32_t kPrivateLockedCacheBase = 0xE0010000u;
// The deepest THPVideoDecode chain uses 0x180 bytes of guest stack below r1
// (THPVideoDecode 0x20 + __THPReadQuantizationTable 0x160).
constexpr uint32_t kDecodeStackReserve = 0x200u;

struct LockedCachePointer {
    uint32_t addr;
    uint32_t offset;
};

// THPInit's tile buffers: Y/U/V for 512x448, then Y/U/V for 640x480 and NxN.
std::array<LockedCachePointer, 6> LockedCachePointers()
{
    return {{
        {GUEST_ADDRESS(THP::sLockedCacheY), 0x0000u},
        {(GUEST_ADDRESS(THP::sLockedCacheY) + 0x4u), 0x2000u},
        {(GUEST_ADDRESS(THP::sLockedCacheY) + 0x8u), 0x2800u},
        {GUEST_ADDRESS(THP::sLockedCacheU), 0x0000u},
        {(GUEST_ADDRESS(THP::sLockedCacheU) + 0x4u), 0x2A00u},
        {(GUEST_ADDRESS(THP::sLockedCacheU) + 0x8u), 0x3480u},
    }};
}

bool HostDecodeEnabled()
{
    static const bool enabled = [] {
        const char* value = std::getenv("MKW_THP_HOST_DECODE");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

// Every function the decode can reach must be the base translation or a runtime native: a mod
// overlay could touch memory or stack outside what this file vouches for.
bool DecodeTreeIsBase()
{
    // 0 = unknown, 1 = base, 2 = not base. Only latched once the registry is final.
    static std::atomic<int> verdict{0};
    const int cached = verdict.load(std::memory_order_acquire);
    if (cached != 0) {
        return cached == 1;
    }
    if (!TranslatedFunctionRegistry::IsLookupPublished()) {
        return false;
    }
    bool base = GuestFunctions::NextTranslation(GUEST_ADDRESS(THPVideoDecode)) ==
                GuestFunctions::BaseTranslation(GUEST_ADDRESS(THPVideoDecode));
    const uint32_t callees[] = {
        GUEST_ADDRESS(__THPReadFrameHeader), GUEST_ADDRESS(__THPReadScaneHeader), GUEST_ADDRESS(__THPReadQuantizationTable), GUEST_ADDRESS(__THPReadHuffmanTableSpecification),
        GUEST_ADDRESS(__THPPrepBitStream), GUEST_ADDRESS(__THPDecompressYUV), GUEST_ADDRESS(__THPDecompressiMCURow512x448), GUEST_ADDRESS(__THPInverseDCTNoYPos),
        GUEST_ADDRESS(__THPInverseDCTY8), GUEST_ADDRESS(__THPDecompressiMCURow640x480), GUEST_ADDRESS(__THPDecompressiMCURowNxN), GUEST_ADDRESS(__THPHuffDecodeDCTCompY),
        GUEST_ADDRESS(__THPHuffDecodeDCTCompU), GUEST_ADDRESS(__THPHuffDecodeDCTCompV), GUEST_ADDRESS(DCZeroRange), GUEST_ADDRESS(LCStoreData),
        GUEST_ADDRESS(LCStoreBlocks), GUEST_ADDRESS(LCQueueWait), GUEST_ADDRESS(PPCMfhid2),
    };
    for (const uint32_t callee : callees) {
        const TranslatedFunctionInfo* info = TranslatedFunctionRegistry::FindByAddressPtr(callee);
        base = base && info != nullptr && info->kind != FunctionKind::ModTranslated;
    }
    verdict.store(base ? 1 : 2, std::memory_order_release);
    return base;
}

bool CanUsePrivateLockedCache()
{
    if (!Memory::Contains(kPrivateLockedCacheBase, kLockedCacheSize)) {
        return false;
    }
    for (const auto& pointer : LockedCachePointers()) {
        if (Memory::Read32(pointer.addr) != kLockedCacheBase + pointer.offset) {
            return false;
        }
    }
    return true;
}

// The decoder alone uses THPInit's tile pointers. Redirect only for the
// admitted call and restore on completion, cancellation or guest faults.
void DecodeWithPrivateCache(CpuContext* cpu)
{
    const auto pointers = LockedCachePointers();
    struct Restore {
        const std::array<LockedCachePointer, 6>& pointers;
        ~Restore() {
            for (const auto& pointer : pointers) {
                Memory::Write32(pointer.addr, kLockedCacheBase + pointer.offset);
            }
        }
    } restore{pointers};
    for (const auto& pointer : pointers) {
        Memory::Write32(pointer.addr, kPrivateLockedCacheBase + pointer.offset);
    }
    GUEST_NEXT(THPVideoDecode)(cpu);
}

bool CanDecodeOnHost()
{
    if (!HostDecodeEnabled() || !DecodeTreeIsBase()) {
        return false;
    }
    try {
        // The VideoDecode thread THPPlayer creates; nothing else calls THPVideoDecode in MKW.
        return Memory::Read32(kRunningThreadAddr) == GUEST_ADDRESS(THP::sVideoDecodeThread) && CanUsePrivateLockedCache();
    } catch (const Memory::AccessViolation&) {
        return false;
    }
}

} // namespace

// THPVideoDecode(file, tileY, tileU, tileV, work) from the THP VideoDecode thread.
extern "C" void THPVideoDecode_HLE(CpuContext* ctx)
{
    const GuestFunctions::Entry decode = &GUEST_NEXT(THPVideoDecode);
    if (!CanDecodeOnHost() ||
        !OsHostCall::Run(ctx, GUEST_ADDRESS(THPVideoDecode), DecodeWithPrivateCache, kDecodeStackReserve)) {
        decode(ctx);
    }
}
REGISTER_NATIVE_WRAPPER_AS(THPVideoDecode, THPVideoDecode_HLE);
