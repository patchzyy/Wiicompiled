#pragma once

#include <cstdint>

struct CpuContext;

// the pixel engine interrupts the game when it reaches a draw sync token or the end of a draw. those
// come from the GX worker or Aurora; the guest's own handlers run where interrupts are serviced.
namespace GxInterrupts {

// points the SDK at plain memory for the registers it reaches through pointers.
void Init(void (*publish)() = nullptr);
void PostToken(uint16_t token);
uint16_t LastToken();

// runs the handlers of everything that arrived. guest thread only.
bool Process(CpuContext* cpu);
// the same for a guest that just waited for the GPU to finish.
void FinishDraw();

} // namespace GxInterrupts
