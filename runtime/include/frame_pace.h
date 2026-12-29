#pragma once

#include <cstdint>

// The time a frame's pictures are spread over. A game that draws at 30 FPS takes two retraces for every frame, and the
// pictures DLSS generates belong into that whole time, not into its first half.
class FramePace {
public:
    // `retracesElapsed` is what the frame just sealed took. Returns the number of retraces to spread its pictures over.
    // Only a steady pace counts, and a late frame now and then does not change it.
    uint32_t RetracesToSpreadOver(uint32_t retracesElapsed) noexcept {
        constexpr uint32_t kSteadyFrames = 10;
        constexpr uint32_t kSlowestPace = 3;
        m_framesAtPace = retracesElapsed == m_pace ? m_framesAtPace + 1 : 0;
        m_pace = retracesElapsed;
        if (m_pace < m_steadyPace) {
            // Faster again: its pictures would run into those of the next frame.
            m_steadyPace = 1;
        } else if (m_framesAtPace >= kSteadyFrames) {
            m_steadyPace = m_pace <= kSlowestPace ? m_pace : 1;
        }
        return m_steadyPace;
    }

private:
    uint32_t m_pace = 1;
    uint32_t m_framesAtPace = 0;
    uint32_t m_steadyPace = 1;
};
