#pragma once

#include "hle_stubs.h"
#include "netplay_clock.h"

namespace GuestWait {

// Set only on the thread running guest code, while it runs. Guest fibers switch on this thread.
inline constinit thread_local bool t_runningGuest = false;
inline constinit thread_local bool t_callbacksBlocked = false;

struct GuestThreadScope {
    GuestThreadScope() { t_runningGuest = true; }
    ~GuestThreadScope() { t_runningGuest = false; }
    GuestThreadScope(const GuestThreadScope&) = delete;
    GuestThreadScope& operator=(const GuestThreadScope&) = delete;
};

// For waits inside a pure GX native or a FIFO store. Translated code doesn't publish r1 for those,
// so a guest callback would build its frame over the caller's live one.
class BlockCallbacks {
public:
    BlockCallbacks() : m_previous(t_callbacksBlocked) { t_callbacksBlocked = true; }
    ~BlockCallbacks() { t_callbacksBlocked = m_previous; }
    BlockCallbacks(const BlockCallbacks&) = delete;
    BlockCallbacks& operator=(const BlockCallbacks&) = delete;

private:
    bool m_previous;
};

// The wait callback of both the GX worker and Aurora's render worker.
inline void ServiceGuestTiming() {
    // Aurora calls this from any thread that blocks on its render worker, including its FIFO
    // processor and the GX worker. The pumps below run guest callbacks on the guest stack and
    // touch the alarm queue and other single-threaded guest state, so only the guest thread may
    // run them.
    // a renderer stall is local to this peer and must not schedule guest work.
    if (!t_runningGuest || t_callbacksBlocked || Netplay::Clock::Enabled()) {
        return;
    }
    // Aurora can block inside FIFO drains before control returns to GX HLE, for as long as a
    // whole display period. Keep VI retraces, alarms and audio moving at wall-clock cadence here
    // while still suppressing guest rescheduling and recursive Aurora work.
    VI_HLE_ProcessRetracesDeferred(8);
    OS_HLE_ProcessAlarmsDeferred(8);
    Audio_HLE_PollDeferred();
}

} // namespace GuestWait
