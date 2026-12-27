#pragma once

#include "abi_bridge.h"

void VI_HLE_ForceRetrace(CpuContext*);
void VI_HLE_PollRetrace(CpuContext*);
void VI_HLE_ProcessRetracesDeferred(int);
void OS_HLE_RescheduleAfterWait();
void VI_HLE_WaitForNextRetracePoll();
bool VI_HLE_IsAdvancingRetrace();
void Audio_HLE_Poll(CpuContext*);
void Audio_HLE_PollDeferred();
bool OS_HLE_InterruptsEnabled() noexcept;
extern "C" void OS_HLE_ProcessAlarmsDeferred(int maxToProcess);

#define PPC_NATIVE_OVERRIDE_VOID(symbol, name, args, call)
