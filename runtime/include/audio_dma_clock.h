#pragma once

#include <algorithm>
#include <cstdint>

class AudioDmaClock {
public:
    static constexpr uint32_t MaxCatchUpUs = 100'000;
    // split polls can land just below an exact burst or block boundary.
    static constexpr double RoundingTolerance = 1e-12;

    // both idle and deferred polls must return before a woken sound thread can run.
    bool Poll(uint32_t micros, double block, bool mixing, bool tickActive = false) {
        const double elapsed = micros / 1'000'000.0;
        // allow a 25 hz frame plus a partial block, without spending a whole
        // streaming buffer on successive polls after a stall.
        const double budgetLimit = std::max(0.045, 0.040 + block);
        // keep the partial block even when a busy mixer defers a full one.
        const double pendingLimit = std::max(MaxCatchUpUs / 1'000'000.0, budgetLimit + block);
        m_pending = std::min(m_pending + elapsed, pendingLimit);
        m_budget = std::min(m_budget + elapsed * 1.25, budgetLimit);
        if (tickActive || m_pending + RoundingTolerance < block * (mixing ? 2 : 1) ||
            m_budget + RoundingTolerance < block) return false;
        m_pending = std::max(0.0, m_pending - block);
        m_budget = std::max(0.0, m_budget - block);
        return true;
    }

    double Pending() const { return m_pending; }

    void ChangeSampleRate(uint32_t from, uint32_t to) {
        // keep the same number of frames in flight when the dma clock changes.
        const double scale = static_cast<double>(from) / to;
        m_pending *= scale;
        m_budget *= scale;
    }

private:
    double m_pending = 0;
    double m_budget = 0;
};
