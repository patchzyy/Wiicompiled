#pragma once

#include "hle_stubs.h"
#include "os_interrupt.h"

// keep the guest on the interrupted thread until the whole callback batch returns.
class GuestInterruptScope {
public:
    GuestInterruptScope() : level_(OS__DisableInterrupts()) { OS_HLE_BeginDeferredGuestCallbacks(); }
    ~GuestInterruptScope() {
        OS_HLE_EndDeferredGuestCallbacks();
        OS__RestoreInterrupts(level_);
    }

    GuestInterruptScope(const GuestInterruptScope&) = delete;
    GuestInterruptScope& operator=(const GuestInterruptScope&) = delete;

private:
    int32_t level_;
};
