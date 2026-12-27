#pragma once

#include <algorithm>
#include <cstdint>

class AudioDmaClock {
public:
    static constexpr uint32_t MaxCatchUpUs = 100'000;

    void Advance(uint32_t micros, double block) {
        const double elapsed = micros / 1'000'000.0;
        m_pending = std::min(m_pending + elapsed, std::max(MaxCatchUpUs / 1'000'000.0, block));
        // successive polls can run before the guest refills its streaming buffers.
        // allow a frame of jitter, then repay backlog at up to 25% above real time.
        m_budget = std::min(m_budget + elapsed * 1.25, std::max(0.018, block));
    }

    bool Consume(double block, bool mixing) {
        if (m_pending < block * (mixing ? 2 : 1) || m_budget < block) return false;
        m_pending -= block;
        m_budget -= block;
        return true;
    }

    double Pending() const { return m_pending; }

private:
    double m_pending = 0;
    double m_budget = 0;
};
