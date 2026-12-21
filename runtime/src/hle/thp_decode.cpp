// THPVideoDecode runs its own translated PPC on a host worker (OsHostCall) while the THP
// VideoDecode thread is parked, so the game thread no longer waits out a movie frame decode.
// The decode only touches memory the decoder thread owns until VideoDecode publishes the frame:
// the read buffer, the texture set it took from the free queue, the work buffer, THP's own
// statics and the locked cache. The locked cache is also nw4r g3d's matrix scratch, so the
// decoder's tiles move to a private window first. MKW_THP_HOST_DECODE=0 keeps it inline.

#include "abi_bridge.h"
#include "guest_abi/guest_region.h"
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
        {MKW_GADDR(80350638), 0x0000u},
        {MKW_GADDR(8035063C), 0x2000u},
        {MKW_GADDR(80350640), 0x2800u},
        {MKW_GADDR(80350760), 0x0000u},
        {MKW_GADDR(80350764), 0x2A00u},
        {MKW_GADDR(80350768), 0x3480u},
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
    bool base = GuestFunctions::NextTranslation(MKW_GADDR(801B3BAC)) ==
                GuestFunctions::BaseTranslation(MKW_GADDR(801B3BAC));
    const uint32_t callees[] = {
        MKW_GADDR(801B3E6C), MKW_GADDR(801B3FA0), MKW_GADDR(801B40B4), MKW_GADDR(801B444C),
        MKW_GADDR(801B4810), MKW_GADDR(801B4A58), MKW_GADDR(801B4B5C), MKW_GADDR(801B4DA8),
        MKW_GADDR(801B5234), MKW_GADDR(801B56C8), MKW_GADDR(801B5918), MKW_GADDR(801B5B74),
        MKW_GADDR(801B61D0), MKW_GADDR(801B6858), MKW_GADDR(801A16E4), MKW_GADDR(801A18DC),
        MKW_GADDR(801A18B8), MKW_GADDR(801A1988), MKW_GADDR(8012E630),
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
    MKW_GUEST_NEXT(801B3BAC)(cpu);
}

bool CanDecodeOnHost()
{
    if (!HostDecodeEnabled() || !DecodeTreeIsBase()) {
        return false;
    }
    try {
        // The VideoDecode thread THPPlayer creates; nothing else calls THPVideoDecode in MKW.
        return Memory::Read32(kRunningThreadAddr) == MKW_GADDR(809C04B8) && CanUsePrivateLockedCache();
    } catch (const Memory::AccessViolation&) {
        return false;
    }
}

} // namespace

// THPVideoDecode(file, tileY, tileU, tileV, work) from the THP VideoDecode thread.
extern "C" void THPVideoDecode_801b3bac(CpuContext* ctx)
{
    const GuestFunctions::Entry decode = &MKW_GUEST_NEXT(801B3BAC);
    if (!CanDecodeOnHost() ||
        !OsHostCall::Run(ctx, MKW_GADDR(801B3BAC), DecodeWithPrivateCache, kDecodeStackReserve)) {
        decode(ctx);
    }
}
REGISTER_NATIVE_WRAPPER_AS(0x801B3BAC, THPVideoDecode_801b3bac, "THPVideoDecode_801b3bac");
