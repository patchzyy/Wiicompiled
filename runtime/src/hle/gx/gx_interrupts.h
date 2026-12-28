#pragma once

#include <cstdint>

struct CpuContext;

// the GPU interrupts the game when it reaches a draw sync token, the end of a draw or a break point in
// the fifo. those come from the GX worker or Aurora; the guest's own handlers run where interrupts are
// serviced.
namespace GxInterrupts {

// points the SDK at plain memory for the registers it reaches through pointers.
void Init(void (*publish)() = nullptr);
void PostToken(uint16_t token);
uint16_t LastToken();

// replaces the current break point and returns its id. guest thread only.
uint16_t ArmBreakPoint(uint32_t address, uint16_t control);
void ReachBreakPoint(uint16_t id);

// runs the handlers of everything that arrived. guest thread only.
bool Process(CpuContext* cpu);
// the same for a guest that just waited for the GPU to finish.
void FinishDraw();

} // namespace GxInterrupts
