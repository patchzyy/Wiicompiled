#include "late_tick_start.h"
#include "vi_frame_cadence.h"

#include <cmath>
#include <cstdio>
#include <string>

namespace {

int g_failures = 0;
constexpr uint64_t kUs = 1'000;
constexpr uint64_t kMs = 1'000'000;
constexpr uint64_t kInterval = 16'666 * kUs;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("  FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

bool Near(double actual, double expected) { return std::abs(actual - expected) < 1e-6; }

void LeadCoversTheWorkWithAMargin() {
    using LateTickStart::LeadNanos;
    Check(LeadNanos(1.2, 0.0, kInterval) == 3'200 * kUs, "lead = work + 2 ms");
    Check(LeadNanos(0.1, 0.0, kInterval) == 3'000 * kUs, "lead floor is 3 ms");
    Check(LeadNanos(20.0, 0.0, kInterval) == kInterval - 2'000 * kUs, "lead ceiling is the interval less 2 ms");
    Check(LeadNanos(1.2, 2.0, kInterval) == 5'200 * kUs, "a miss penalty widens the lead");
    Check(LeadNanos(1.0, 0.0, 0) == 0, "no interval, no hold");
}

void MissPenaltyGrowsFastAndDecaysSlowly() {
    using LateTickStart::NextMissPenalty;
    Check(Near(NextMissPenalty(0.0, true), 2.0), "a missed retrace adds 2 ms");
    Check(Near(NextMissPenalty(7.0, true), 8.0), "the penalty stops at 8 ms");
    Check(Near(NextMissPenalty(2.0, false), 1.95), "each frame on time takes 0.05 ms off");
    Check(Near(NextMissPenalty(0.01, false), 0.0), "it never goes negative");
}

void MeterTimesTickStartToTheFirstWait() {
    LateTickStart::WorkMeter meter;
    double p99 = 0.0;
    for (uint64_t tick = 0; tick < 9; ++tick) {
        const uint64_t start = tick * kInterval;
        meter.OnTickStart(start);
        meter.OnWaitStart(start + 1 * kMs);
        meter.OnWaitStart(start + 9 * kMs);   // later waits in the same tick don't count
    }
    Check(!meter.P99(p99), "fewer than 10 ticks give no estimate");
    meter.OnTickStart(9 * kInterval);
    meter.OnWaitStart(9 * kInterval + 1 * kMs);
    Check(meter.P99(p99) && Near(p99, 1.0), "ten 1 ms ticks give 1 ms");
}

void MeterUsesTheRecentSlowTicks() {
    LateTickStart::WorkMeter meter;
    double p99 = 0.0;
    // 100 ticks: one slow 5 ms tick among 1 ms ones. The window keeps the newest 60.
    for (uint64_t tick = 0; tick < 100; ++tick) {
        const uint64_t start = tick * kInterval;
        meter.OnTickStart(start);
        meter.OnWaitStart(start + (tick == 90 ? 5 : 1) * kMs);
    }
    Check(meter.P99(p99) && Near(p99, 5.0), "a recent slow tick sets the p99");
    for (uint64_t tick = 100; tick < 200; ++tick) {
        const uint64_t start = tick * kInterval;
        meter.OnTickStart(start);
        meter.OnWaitStart(start + 1 * kMs);
    }
    Check(meter.P99(p99) && Near(p99, 1.0), "it ages out of the window");
}

void TickWithoutAWaitIsNotMeasured() {
    LateTickStart::WorkMeter meter;
    double p99 = 0.0;
    for (uint64_t tick = 0; tick < 20; ++tick) {
        meter.OnTickStart(tick * kInterval);
    }
    Check(!meter.P99(p99), "a game that never waits gives no estimate, so nothing is held");
}

void DiscardedTickRecordsNothing() {
    LateTickStart::WorkMeter meter;
    double p99 = 0.0;
    for (uint64_t tick = 0; tick < 10; ++tick) {
        const uint64_t start = tick * kInterval;
        meter.OnTickStart(start);
        meter.OnWaitStart(start + 2 * kMs);
    }
    // A retrace-context present mid-tick: neither a short sample from a re-anchored start nor a long
    // one from the stale start may be recorded.
    meter.OnTickStart(10 * kInterval);
    meter.Discard();
    meter.OnWaitStart(10 * kInterval + 15 * kMs);
    Check(meter.P99(p99) && Near(p99, 2.0), "a discarded tick adds no sample");
    meter.OnTickStart(11 * kInterval);
    meter.OnWaitStart(11 * kInterval + 3 * kMs);
    Check(meter.P99(p99) && Near(p99, 3.0), "the next paced tick is measured again");
}

void RetraceCopies() {
    ViRetraceCopies copies;
    auto flip = [&](unsigned address, bool select = true, bool flush = true) {
        copies.Select(address, select);
        copies.Flush(flush);
        copies.Latch(address);
    };
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned address = 1 + i % 2;
        Check(copies.Copy(address, true) == (i >= 5), "learn alternating retrace copies");
        if (i == 6) copies.Latch(2);
        flip(address);
    }
    Check(copies.Copy(1, true), "retain a learned flip across a missed retrace");
    flip(1, true, false);
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned address = 2 - i % 2;
        Check(!copies.Copy(address, true), "ordinary copies must wait even on empty frames");
        flip(address, i >= 8, i < 8);
    }
    copies = {};
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned address = 1 + i % 2;
        Check(copies.Copy(address, true) == (i >= 4), "learn half-rate flips from nothing");
        for (unsigned held = 0; held <= i % 3; ++held) copies.Latch(3 - address);
        flip(address);
    }
    auto split = copies;
    XfbPieces pieces;
    pieces.Add({1, 1280, 240, true}, 480, {1, 2});
    Check(!split.Copy(1, true, pieces), "a learned half-rate flip still waits for the bottom half");
    Check(copies.Copy(1, true), "a slow frame doesn't lose the rhythm");
    for (unsigned i = 0; i < 4; ++i) copies.Latch(2);
    Check(!copies.pending && !copies.streak, "forget a copy that is never flipped to");
    Check(!copies.Copy(1, false), "a partial copy must wait");
    flip(1);
    for (const bool clear : {true, false}) {
        copies = {};
        copies.Copy(3, clear);
        if (!clear) copies.Copy(3, clear);
        // from before these were tracked
        flip(2);
        for (unsigned i = 1; i < 16; ++i) {
            // the game also flushes other settings outside the retrace
            copies.Flush(false);
            Check(copies.Copy(1 + (i + 2) % 3, clear) == (i >= 6), "learn three buffers with a copy still waiting");
            if (i == 9) flip(copies.current);
            flip(1 + (i + 1) % 3);
        }
        auto other = copies;
        Check(copies.Copy(1, clear) && !copies.Copy(4, clear), "only two copies can wait for a flip");
        Check(!other.Copy(1, !clear), "a copy of another kind must wait");
    }
    for (unsigned i = 0; i < 12; ++i) {
        Check(!copies.Copy(1, true), "first copy must wait");
        Check(!copies.Copy(2, true), "multiple writes before a flip");
        flip(2);
    }
}

void DetectGuestCadence() {
    ViFrameCadence cadence;
    uint32_t tick = ~5u;
    cadence.Present(1, tick);
    auto draw = [&](uint32_t elapsed, uint32_t waiter, int polls) {
        for (uint32_t i = 0; i < elapsed; ++i) {
            for (int j = 0; j < polls; ++j) cadence.Observe(waiter, tick + i);
            if (polls < 0) cadence.Observe(waiter, tick + i, true);
        }
        tick += elapsed;
        return cadence.Present(1, tick);
    };

    for (int i = 0; i < 3; ++i)
        Check(draw(2, 1, 8).Late() == (i < 2), "confirm repeated two-retrace polls across counter wrap");
    Check(draw(2, 1, 8).periods == 2, "half-rate gameplay");
    Check(draw(1, 1, 8).periods == 1, "full-rate menu resumes immediately");
    for (int i = 0; i < 8; ++i) {
        Check(draw(2, 1, 0).Late(), "render stalls are late");
        Check(draw(2, 1, 1).Late(), "one read is not a poll");
        Check(draw(2, 2, 8).Late(), "another thread cannot set the cadence");
    }
    for (int i = 0; i < 3; ++i) {
        cadence.Observe(1, tick + 1, true);
        Check(draw(2, 1, 0).Late(), "missing one boundary then waiting is still late");
    }
    for (int i = 0; i < 3; ++i) draw(2, 1, -1);
    cadence.Observe(1, tick + 1, true);
    Check(!draw(2, 1, 0).Late(), "blocking waits establish the same cadence");
    Check(draw(3, 1, 8).Late(), "a third retrace misses the half-rate budget");
    Check(!draw(0, 1, 0).Late(), "early frames are paced by the runtime");
    cadence.Begin(++tick);
    Check(draw(1, 1, 0).elapsed == 1, "exclude host pacing from the next draw");
    for (int i = 0; i < 6; ++i) {
        cadence.Observe(1, tick, true);
        cadence.Observe(1, tick + 1);
        Check(draw(2, 1, 0).Late() == (i < 2), "wait for first tick then sample the second before presenting");
    }
    cadence.Observe(1, tick, true);
    Check(!draw(2, 1, 0).Late(), "an occasional missing read does not break a confirmed cadence");
    Check(draw(3, 1, 0).Late(), "genuine overruns still drop the frame");
    cadence.Observe(1, tick, true);
    Check(!draw(2, 1, 0).Late(), "one overrun does not lose the cadence");
    Check(draw(1, 1, 0).periods == 1, "immediate return to full rate");
    for (int i = 0; i < 6; ++i) {
        cadence.Observe(1, tick, true);
        Check(draw(2, 1, 0).Late(), "waiting once with no second observation is not enough to lock");
    }
    for (int i = 0; i < 3; ++i) draw(2, 1, 8);
    for (int i = 0; i < 4; ++i) {
        Check(draw(2, 1, 0).Late() == (i == 3), "sustained stalls lose the half-rate lock");
    }
    for (int i = 0; i < 3; ++i) draw(2, 1, 8);
    Check(cadence.Present(2, tick + 2).periods == 1, "a different presenter starts a fresh cadence");
}

void LeaveTheWaitToTheGame() {
    ViFrameCadence cadence;
    uint32_t tick = 5;
    cadence.Present(1, tick);
    for (int i = 0; i < 4; ++i) {
        cadence.LeaveWait(tick);
        const auto frame = cadence.Present(1, ++tick);
        Check(frame.elapsed == 0 && !frame.ahead && !frame.Late(), "a wait by the game counts like host pacing");
    }
    cadence.LeaveWait(tick);
    auto frame = cadence.Present(1, tick);
    Check(frame.elapsed == 0 && frame.ahead && !frame.Late(), "a game that never waits is noticed");
    ViFrameCadence slow;
    slow.LeaveWait(tick);
    frame = slow.Present(1, tick += 3);
    Check(frame.elapsed == 2 && !frame.ahead && frame.Late(), "a slow frame after yielding is late");
    // never waiting itself, the game may only be left alone once in a while
    ViFrameCadence busy;
    busy.Present(1, tick);
    const uint32_t first = tick;
    int frames = 0;
    for (; frames < 120; ++frames) {
        if (busy.Present(1, tick).ahead) busy.Begin(++tick);
        else busy.LeaveWait(tick);
    }
    Check(frames - static_cast<int>(tick - first) <= 4, "a game that never waits runs too fast");
    ViFrameCadence fresh;
    Check(!fresh.Present(1, ~1u).ahead, "nothing was yielded yet");
}

void DisplayOnlySelectedBuffer() {
    ViDisplayBuffer display;
    Check(display.Copy(1), "implicit display copy");
    display.Presented();
    Check(!display.Flush(1), "selecting an already presented buffer does not present twice");
    Check(!display.Copy(2) && !display.Copy(2), "multiple back buffer writes stay offscreen");
    Check(!display.Flush(1), "flushing the other buffer does not expose a back buffer");
    Check(display.Flush(2), "flipping presents the final copy");
    display.Presented();
    Check(display.Copy(2), "single buffering still presents on copy");
    display.Presented();

    Check(!display.Copy(3) && !display.Copy(1), "two finished buffers wait for a flip");
    Check(display.Flush(3), "flipping to the older one presents");
    display.Presented();
    Check(!display.Ready(3), "a flip presents once");
    for (uint32_t frame = 0; frame < 6; ++frame) {
        const uint32_t copy = 1 + (frame + 1) % 3, shown = 1 + frame % 3;
        Check(!display.Copy(copy) && !display.Ready(display.selected), "triple buffering copies offscreen");
        Check(display.Flush(shown), "every flip presents while running a buffer behind");
        display.Presented();
    }
    Check(!display.Flush(1), "catching up shows nothing new");
    Check(!display.Copy(2) && !display.Ready(1) && display.Flush(2), "and returns to double buffering");
}

} // namespace

int main() {
    RetraceCopies();
    DisplayOnlySelectedBuffer();
    DetectGuestCadence();
    LeaveTheWaitToTheGame();
    LeadCoversTheWorkWithAMargin();
    MissPenaltyGrowsFastAndDecaysSlowly();
    MeterTimesTickStartToTheFirstWait();
    MeterUsesTheRecentSlowTicks();
    TickWithoutAWaitIsNotMeasured();
    DiscardedTickRecordsNothing();
    if (g_failures != 0) {
        std::printf("late_tick_start_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("late_tick_start_tests: all passed\n");
    return 0;
}
