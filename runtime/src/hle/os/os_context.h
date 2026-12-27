#pragma once

#include "guest_abi/cpu_context.h"

namespace OsHleInternal {

// the sdk saves thread registers in oscontext, while the hid registers stay on the processor
inline void RestoreThreadContext(CpuContext& dest, const CpuContext& saved, const CpuContext& processor)
{
    const uint32_t hid0 = processor.hid0;
    const uint32_t hid1 = processor.hid1;
    const uint32_t hid2 = processor.hid2;
    dest = saved;
    dest.hid0 = hid0;
    dest.hid1 = hid1;
    dest.hid2 = hid2;
}

} // namespace OsHleInternal
