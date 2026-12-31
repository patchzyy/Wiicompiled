#pragma once

#include "guest_callback_state.h"

#include <cstdint>

struct CpuContext;

inline constexpr uint32_t kInterruptMaskDspAi = 0x04000000u;
inline constexpr uint32_t kInterruptMaskDspDsp = 0x01000000u;
// set by the dsp core. it can finish while the guest has interrupts off and never polls again.
inline constinit thread_local bool g_dspInterruptPending = false;

// makes the next native call publish the guest's registers, so an interrupt can run on its stack.
inline void OS_HLE_RequestInterruptService() noexcept {
    GuestCallbacks::interruptEnables = GuestCallbacks::kInterruptEnablesPerService;
}

namespace GuestCallbacks {
// set when every guest thread sleeps, so nothing is left to do but wait for the completion pump.
inline bool allAsleep = false;
}

bool OS_HLE_InterruptMasked(uint32_t mask);
bool OS_HLE_HasReadyThreads();
// calls the handler the game installed for this interrupt. false when there is none.
bool OS_HLE_DispatchInterrupt(uint32_t mask);
void OS_HLE_RestoreInterruptMirror(bool enabled) noexcept;
extern "C" void PPCMtdec_HLE();
extern "C" int32_t OS__DisableInterrupts();
extern "C" int32_t OS__EnableInterrupts();
extern "C" int32_t OS__RestoreInterrupts(int32_t level);
extern "C" uint32_t __OSUnmaskInterrupts_hle(uint32_t mask);

// the sdk installs a temporary oscontext on the interrupted stack before calling guest code
class GuestOSInterruptContext {
public:
    explicit GuestOSInterruptContext(CpuContext* cpu);
    ~GuestOSInterruptContext();
    GuestOSInterruptContext(const GuestOSInterruptContext&) = delete;
    GuestOSInterruptContext& operator=(const GuestOSInterruptContext&) = delete;

    uint32_t interrupted() const { return interrupted_; }

private:
    CpuContext* cpu_;
    uint32_t stack_;
    uint32_t interrupted_;
    uint32_t temporary_ = 0;
};
