#pragma once

#include <cstdint>

struct CpuContext {
    uint32_t gpr[32];
};

void InitializePersistentCpuContext();
CpuContext& GetPersistentCpuContext();
void InvokeIndirectCpu(uint32_t target, CpuContext* cpu);
