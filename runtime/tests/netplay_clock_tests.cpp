#include "netplay_clock.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace {
namespace Clock = Netplay::Clock;
using namespace std::chrono_literals;
using TimeBaseContract::kTicksPerSecond;

void Require(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

void Offline() {
    Clock::Poll();
    Require(!Clock::Read() && !Clock::Enabled(), "offline clock activity started netplay");
    const auto before = std::chrono::steady_clock::now();
    const auto sample = Clock::Now();
    Require(before <= sample && sample <= std::chrono::steady_clock::now(), "offline timers left steady_clock");
}

void GuestReads() {
    Clock::Start();
    const auto epoch = Clock::Read();
    Require(epoch == 631152000ull * kTicksPerSecond, "unexpected wii epoch");
    const auto next = Clock::Read();
    Require(next > epoch, "time-base spin cannot progress");
    Clock::Start();
    Require(Clock::Read() == epoch && Clock::Read() == next, "different initial time-base sequence");
    const auto before = Clock::Now();
    Clock::Poll();
    Require(Clock::Now() > before, "guest poll without mftb made no progress");
}

void RetracePeriods() {
    Clock::Start();
    Clock::Retrace vi{Clock::Peek()};
    for (unsigned frame = 0; frame < 110; ++frame) {
        const bool pal50 = frame >= 60;
        const auto due = vi.Deadline(pal50);
        const auto start = Clock::Now();
        for (unsigned i = 0; i < 16; ++i) Clock::IdleUntilPoll(due);
        Require(Clock::Now() - start == 16ms && Clock::Peek() < due, "idle service skipped a timer slice");
        for (unsigned i = 0; i < 5; ++i) Clock::IdleUntilPoll(due);
        Require(Clock::Peek() == due, "idle advanced past the retrace");
        vi.Latch(pal50);
        if (frame == 59) Require(Clock::Now().time_since_epoch() == 1s, "60 Hz rounding drift");
    }
    Require(Clock::Now().time_since_epoch() == 2s, "50 Hz mode switch lost guest time");
}

void HostPacing() {
    const auto guest = Clock::Peek();
    const auto begin = std::chrono::steady_clock::time_point{1s};
    for (const auto period : {16666us, 20000us}) {
        Clock::Pacing pacing;
        auto stamp = begin;
        for (int i = 1; i <= 3600; ++i) {
            const auto deadline = stamp + period;
            const auto jitter = i % 23 == 0 ? 1ms : 340us;
            stamp = pacing.Stamp(deadline, deadline + jitter, period);
            Require(stamp == begin + i * period, "wake-up jitter drifted the host clock");
        }
        const auto before = stamp;
        for (int i = 0; i < 30; ++i) {
            const auto deadline = stamp + period;
            const auto now = deadline + (i == 0 ? 35ms : 0ms);
            stamp = pacing.Stamp(deadline, now, period);
            Require(stamp + period >= now + period * 7 / 8, "hitch caused back-to-back retraces");
        }
        Require(stamp == before + 30 * period, "a short hitch permanently slowed the room");
        for (int i = 0; i < 90; ++i) {
            const auto next = stamp + period;
            stamp = pacing.Stamp(next, next + 30ms, period);
            Require(pacing.behind <= 4 * period, "slow renderer built up unbounded catch-up time");
        }
        const auto due = stamp + period;
        const auto resumed = pacing.Stamp(due, due + 2200ms, period);
        Require(resumed == due + 2200ms, "network outage left a catch-up burst");
        Require(pacing.Stamp(resumed + period, resumed + period + 1ms, period) == resumed + period,
                "recovery did not resume the regular cadence");
    }
    Require(guest == Clock::Peek(), "host jitter changed simulated time");
}

void DelayedRetrace() {
    Clock::Start();
    Clock::Retrace vi{Clock::Peek()};
    vi.Latch(false);
    const auto first = Clock::Now();
    for (unsigned i = 0; i < 10000; ++i) {
        Require(Clock::Now() == first, "host timer checks changed guest time");
    }
    const auto due = vi.Deadline(false);
    for (unsigned i = 0; i < 500000; ++i) Clock::Read();
    const auto afterSpin = Clock::Peek();
    Require(afterSpin > due + kTicksPerSecond / 60, "masked spin froze at the first overdue vi");
    vi.Latch(false);
    Require(Clock::Peek() == afterSpin, "delayed retrace rewound or double-counted guest time");
    Require(vi.Deadline(false) == afterSpin + kTicksPerSecond / 60, "delayed retrace left a catch-up burst");
}
} // namespace

int main() {
    Offline();
    GuestReads();
    RetracePeriods();
    HostPacing();
    DelayedRetrace();
}
