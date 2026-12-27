#pragma once

#include <cstdint>

struct CpuContext;

inline constexpr uint32_t kInterruptMaskDspAi = 0x04000000u;
inline constexpr uint32_t kInterruptMaskDspDsp = 0x01000000u;

bool OS_HLE_InterruptMasked(uint32_t mask);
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
