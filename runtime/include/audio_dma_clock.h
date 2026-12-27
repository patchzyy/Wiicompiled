#pragma once

#include <algorithm>
#include <cstdint>

class AudioDmaClock {
public:
    static constexpr uint32_t MaxCatchUpUs = 100'000;

    // both idle and deferred polls must return before a woken sound thread can run.
    bool Poll(uint32_t micros, double block, bool mixing, bool tickActive = false) {
        const double elapsed = micros / 1'000'000.0;
        m_pending = std::min(m_pending + elapsed, std::max(MaxCatchUpUs / 1'000'000.0, block));
        // allow a 25 hz frame plus a partial block, without spending a whole
        // streaming buffer on successive polls after a stall.
        m_budget = std::min(m_budget + elapsed * 1.25, std::max(0.045, block));
        if (tickActive || m_pending < block * (mixing ? 2 : 1) || m_budget < block) return false;
        m_pending -= block;
        m_budget -= block;
        return true;
    }

    double Pending() const { return m_pending; }

private:
    double m_pending = 0;
    double m_budget = 0;
};
