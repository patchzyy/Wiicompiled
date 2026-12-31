#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

// what a display copy writes: lines of a framebuffer, usually all of them.
struct XfbCopy {
    uint32_t address = 0;
    uint32_t stride = 0;
    uint32_t lines = 0;
    bool antialiased = false; // half the efb is left then, often too little for a whole picture
};

// a picture too tall for the efb comes in several copies, in any order. these are the ones since the last present.
class XfbPieces {
public:
    // returns the start of the framebuffer the copy belongs to. known are the ones vi was given.
    uint32_t Add(const XfbCopy& copy, uint32_t height, std::initializer_list<uint32_t> known) {
        m_height = height;
        const auto old = std::find_if(m_copies.begin(), m_copies.end(),
                                      [&](const XfbCopy& other) { return other.address == copy.address; });
        if (old != m_copies.end()) m_copies.erase(old);
        else m_age = 0; // writing the same lines again is another picture, and doesn't get more time
        m_copies.push_back(copy);
        uint32_t start = copy.address;
        for (const uint32_t address : known) {
            if (address == copy.address) return address;
            if (address && Inside(copy, address)) start = address;
        }
        if (start != copy.address) return start;
        for (const auto& other : m_copies) {
            if (other.stride == copy.stride && other.address < start && Inside(copy, other.address)) start = other.address;
        }
        return start;
    }

    bool Whole(uint32_t start) const {
        constexpr uint32_t kSlack = 16; // scaling can leave out the last lines
        uint32_t end = 0;
        for (bool grew = true; grew;) {
            grew = false;
            for (const auto& copy : m_copies) {
                if (copy.address != start && !Inside(copy, start)) continue;
                const uint32_t line = copy.address == start ? 0 : (copy.address - start) / copy.stride;
                if (line > end || line + copy.lines <= end) continue;
                end = line + copy.lines;
                grew = true;
            }
        }
        return end + kSlack >= m_height;
    }

    // more copies may follow. a picture that stays short is shown anyway after a few retraces.
    bool Unfinished(uint32_t start) const {
        if (m_copies.empty() || m_age >= kPatience) return false;
        const auto& last = m_copies.back();
        return (last.antialiased || last.address != start) && !Whole(start);
    }

    void Retrace() {
        if (m_age < kPatience) ++m_age;
    }
    void Flip() { m_age = kPatience; }
    void Clear() { m_copies.clear(); }
    size_t Count() const { return m_copies.size(); }

private:
    bool Inside(const XfbCopy& copy, uint32_t start) const {
        const uint32_t offset = copy.address - start;
        return copy.address >= start && copy.stride && offset % copy.stride == 0 &&
               offset / copy.stride + copy.lines <= m_height;
    }

    static constexpr unsigned kPatience = 4;
    std::vector<XfbCopy> m_copies;
    uint32_t m_height = 0;
    unsigned m_age = 0;
};

// some games copy at the start of a draw, then flip that buffer in the
// retrace callback after drawing the next picture. track confirmed flips.
// with three buffers one more copy can wait for its flip.
struct ViRetraceCopies {
    uint32_t older = 0;
    uint32_t previous = 0;
    uint32_t current = 0;
    uint32_t pending = 0;
    uint32_t next = 0;
    unsigned streak = 0;
    bool selected = false;
    bool flushed = false;
    unsigned held = 0; // retraces the next copy has waited for its flip
    bool clears = true; // a copy that suddenly leaves the efb alone may not be the whole picture

    bool Copy(uint32_t address, bool clear, const XfbPieces& pieces = {}) {
        if (next || !address || clear != clears || address == current || address == pending) {
            clears = clear;
            Reset();
            return false;
        }
        (pending ? next : pending) = address;
        return streak >= 3 && Known(address) && !pieces.Unfinished(address);
    }

    void Select(uint32_t address, bool retracing) {
        // no new picture yet
        if (retracing && !selected && address == current) return;
        // a copy from before these were tracked
        if (retracing && !current && pending && address != pending && address != next) {
            current = address;
            return;
        }
        if (!retracing || !pending || address != pending) {
            Reset();
            return;
        }
        selected = true;
    }

    void Flush(bool retracing) {
        if (retracing) flushed = selected;
        else if (selected) Reset();
    }

    void Latch(uint32_t address) {
        if (!flushed && address != pending) {
            // whatever is shown when nothing is known yet
            if (!current) current = address;
            if (address == current && held < 3) {
                if (pending) ++held;
                return;
            }
        }
        if (!flushed || pending != address) {
            Reset();
            return;
        }
        if (!Known(address)) streak = 0;
        else if (streak < 3) ++streak;
        older = previous;
        previous = current;
        current = address;
        pending = next;
        next = 0;
        selected = flushed = false;
        held = 0;
    }

    bool Known(uint32_t address) const { return address == previous || address == older; }
    void Reset() { *this = {.clears = clears}; }
};

// gx can overwrite the back buffer several times before vi selects it for display.
// with three buffers the flip can lag a copy behind. each flip still presents once, using the newest copy.
struct ViDisplayBuffer {
    uint32_t selected = 0;
    uint32_t ready = 0;
    uint32_t waiting = 0; // an older copy that hasn't been flipped to yet

    bool Copy(uint32_t address) {
        if (ready && ready != address) waiting = ready;
        ready = address;
        return !selected || selected == address;
    }

    bool Flush(uint32_t address) {
        selected = address;
        if (!ready && waiting == address) waiting = 0;
        return Ready(address);
    }

    bool Ready(uint32_t address) const { return ready && address && (address == ready || address == waiting); }

    void Presented() {
        waiting = selected && selected != ready ? ready : 0;
        ready = 0;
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
        bool ahead; // the game recently drew before the retrace it was left to wait for
        bool Late() const { return elapsed > periods; }
    };

    Frame Present(uint32_t thread, uint32_t retrace) {
        const bool ahead = m_yielded && retrace == m_start - 1;
        const uint32_t elapsed = ahead ? 0 : retrace - m_start;
        // such a game gets two frames per retrace whenever it is left alone, so that has to stay rare
        if (ahead) m_holdoff = kHoldoff;
        else if (m_holdoff) --m_holdoff;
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
        return {elapsed, m_streak == kConfirm ? 2u : 1u, m_holdoff != 0};
    }

    // the game waits for the next retrace itself, so its frame starts there.
    void LeaveWait(uint32_t retrace) {
        Begin(retrace + 1);
        m_yielded = true;
    }

    void Begin(uint32_t retrace) {
        m_start = retrace;
        m_yielded = false;
        m_reads[0] = m_reads[1] = 0;
    }

private:
    static constexpr unsigned kPoll = 3;
    static constexpr unsigned kConfirm = 3;
    static constexpr unsigned kHoldoff = 60;
    uint32_t m_thread = 0;
    uint32_t m_start = ~0u;
    bool m_yielded = false;
    unsigned m_holdoff = 0;
    unsigned m_reads[2]{};
    unsigned m_streak = 0;
    unsigned m_misses = 0;
};
