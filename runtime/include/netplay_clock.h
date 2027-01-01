#pragma once

#include "timebase_contract.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace Netplay::Clock {

// the wii rtc counts from 2000. start every session at midnight on 2020-01-01.
inline constexpr uint64_t kEpoch = 7305ull * 86400 * TimeBaseContract::kTicksPerSecond;
inline constexpr uint64_t kMillisecond = TimeBaseContract::kTicksPerSecond / 1000;

// zero keeps standalone ppc builds and offline games on their usual clocks.
inline std::atomic<uint64_t> ticks{0};

inline void Start() noexcept {
    ticks.store(kEpoch, std::memory_order_relaxed);
}

inline uint64_t Peek() noexcept {
    return ticks.load(std::memory_order_relaxed);
}

inline bool Enabled() noexcept {
    return Peek() != 0;
}

// a guest can spin on mftb with interrupts masked. charge a small fixed
// amount of work per read so even a delay longer than a frame can finish.
inline uint64_t Read() noexcept {
    return Enabled() ? ticks.fetch_add(8, std::memory_order_relaxed) : 0;
}

// keep the existing timer queues, but measure their deadlines in guest time.
inline std::chrono::steady_clock::time_point Now() noexcept {
    using Host = std::chrono::steady_clock;
    const uint64_t current = Peek();
    if (!current) return Host::now();
    const auto elapsed = TimeBaseContract::TicksToDuration(current - kEpoch);
    return Host::time_point(std::chrono::duration_cast<Host::duration>(elapsed));
}

// guest polling loops can also wait without reading the time base.
inline void Poll() noexcept {
    if (Enabled()) ticks.fetch_add(64, std::memory_order_relaxed);
}

inline void AdvanceTo(uint64_t deadline) noexcept {
    uint64_t current = Peek();
    while (current && current < deadline &&
           !ticks.compare_exchange_weak(current, deadline, std::memory_order_relaxed)) {}
}

// recover short host hitches gradually so a slower display doesn't permanently
// lose a frame against its peers. long stops resume at the normal cadence.
struct Pacing {
    using Host = std::chrono::steady_clock;
    Host::duration behind{};

    Host::time_point Stamp(Host::time_point target, Host::time_point now, Host::duration interval) noexcept {
        if (now < target) return target;
        const auto late = now - target;
        if (late >= interval * 6) {
            behind = {};
            return now;
        }
        behind = std::min(behind + late, interval * 4);
        const auto correction = std::min(behind, interval / 8);
        behind -= correction;
        return now - correction;
    }
};

struct Retrace {
    uint64_t last = 0;

    // use exact guest periods, independently of the rounded presentation interval.
    uint64_t Deadline(bool pal50) const noexcept {
        return last + TimeBaseContract::kTicksPerSecond / (pal50 ? 50 : 60);
    }

    void Latch(bool pal50) noexcept {
        AdvanceTo(Deadline(pal50));
        // a long interrupt-masked spin leaves one pending vi, with no catch-up debt.
        last = Peek();
    }
};

inline void IdleUntilPoll(uint64_t deadline) noexcept {
    const auto next = Peek() + kMillisecond;
    AdvanceTo(next < deadline ? next : deadline);
}

} // namespace Netplay::Clock
