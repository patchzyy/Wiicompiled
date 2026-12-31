#pragma once

#include "abi_bridge.h"

template <uint32_t Target>
const TranslatedFunctionInfo* ResolveDirectCpuTargetInfoCached();
[[noreturn]] void ReportMissingCpuTarget(uint32_t address, CpuContext* cpu);
