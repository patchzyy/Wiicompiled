#pragma once

#include <cstdint>

namespace GuestCallbacks {
// Saved and restored with the executing host fiber.
inline thread_local bool nandDraining = false;

// set while finished device work still owes the guest a callback. delivers what it can and returns whether it did.
inline bool (*completionPump)() = nullptr;

// how often the game enabled interrupts since they were last serviced there. a busy thread that never
// waits would otherwise keep retraces and alarms from the threads that wait for them.
inline uint32_t interruptEnables = 0;
constexpr uint32_t kInterruptEnablesPerService = 256;

inline bool InterruptServiceDue() {
    return completionPump || interruptEnables >= kInterruptEnablesPerService;
}

void ServiceEnabledInterrupts();
}
