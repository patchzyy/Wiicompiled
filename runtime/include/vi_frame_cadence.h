#pragma once

#include <cstdint>

// some games copy at the start of a draw, then flip that buffer in the
// retrace callback after drawing the next picture. track confirmed flips.
struct ViRetraceCopies {
    uint32_t previous = 0;
    uint32_t current = 0;
    uint32_t pending = 0;
    unsigned streak = 0;
    bool selected = false;
    bool flushed = false;
    bool held = false;
    bool previousHeld = false;

    bool Copy(uint32_t address, bool clear) {
        if (pending || !address || !clear || address == current) {
            *this = {};
            return false;
        }
        pending = address;
        return streak >= 3 && address == previous;
    }

    void Select(uint32_t address, bool retracing) {
        if (!retracing || !pending || address != pending) {
            *this = {};
            return;
        }
        selected = true;
    }

    void Flush(bool retracing) {
        if (!retracing) *this = {};
        else flushed = selected;
    }

    void Latch(uint32_t address) {
        if (address == current && !flushed && !held) {
            held = true;
            return;
        }
        if (!flushed || pending != address) {
            *this = {};
            return;
        }
        if (address != previous || (held && previousHeld)) streak = 0;
        else if (streak < 3) ++streak;
        previousHeld = held;
        previous = current;
        current = address;
        pending = 0;
        selected = flushed = held = false;
    }
};

// gx can overwrite the back buffer several times before vi selects it for display.
struct ViDisplayBuffer {
    uint32_t selected = 0;
    uint32_t ready = 0;

    bool Copy(uint32_t address) {
        ready = address;
        return !selected || selected == address;
    }

    bool Flush(uint32_t address) {
        selected = address;
        return ready && ready == selected;
    }
};

// only the presenting thread's waits count. a slow render can span two
// retraces too, but it doesn't wait for both of them.
class ViFrameCadence {
public:
    void Observe(uint32_t thread, uint32_t retrace, bool blocking = false) {
        const uint32_t index = retrace - m_start;
        if (thread != m_thread || index >= 2) return;
        auto& reads = m_reads[index];
        if (blocking) reads = kPoll;
        else if (reads < kPoll) ++reads;
    }

    struct Frame {
        uint32_t elapsed;
        uint32_t periods;
        bool Late() const { return elapsed > periods; }
    };

    Frame Present(uint32_t thread, uint32_t retrace) {
        const uint32_t elapsed = retrace - m_start;
        // a single read can finish the second wait if rendering used up its budget.
        const bool confirmed = m_streak == kConfirm;
        const bool waiting = (m_reads[0] == kPoll && m_reads[1] != 0) ||
                             (confirmed && m_reads[1] == kPoll);
        if (thread != m_thread || elapsed < 2 || elapsed > 3) {
            m_streak = 0;
        } else if (elapsed == 2 && waiting) {
            if (!confirmed) ++m_streak;
            m_misses = 0;
        } else if (!confirmed || ++m_misses > kConfirm) {
            m_streak = 0;
        }
        m_thread = thread;
        Begin(retrace);
        return {elapsed, m_streak == kConfirm ? 2u : 1u};
    }

    void Begin(uint32_t retrace) {
        m_start = retrace;
        m_reads[0] = m_reads[1] = 0;
    }

private:
    static constexpr unsigned kPoll = 3;
    static constexpr unsigned kConfirm = 3;
    uint32_t m_thread = 0;
    uint32_t m_start = ~0u;
    unsigned m_reads[2]{};
    unsigned m_streak = 0;
    unsigned m_misses = 0;
};
