#pragma once
#include "guest_abi/guest_abi.h"

void AccuracyProbe(bool trace, uint32_t pc, CpuContext* cpu);

// only explicit tags select the probe. ordinary missing targets still abort.
template <bool Trace>
inline void ReportMissingCpuTarget(uint32_t pc, CpuContext* cpu) {
    AccuracyProbe(Trace, pc, cpu);
}
