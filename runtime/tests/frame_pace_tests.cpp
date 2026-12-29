#include "frame_pace.h"

#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

void Expect(uint32_t actual, uint32_t expected, const char* what) {
    if (actual != expected) {
        std::printf("  FAIL: %s: %u, expected %u\n", what, actual, expected);
        ++g_failures;
    }
}

// Feeds `count` frames that took `retraces` each and returns the last answer.
uint32_t Feed(FramePace& pace, uint32_t retraces, int count) {
    uint32_t spread = 0;
    for (int i = 0; i < count; ++i) {
        spread = pace.RetracesToSpreadOver(retraces);
    }
    return spread;
}

void SixtyFpsIsNeverSpread() {
    FramePace pace;
    Expect(Feed(pace, 1, 50), 1, "60 FPS");
    Expect(Feed(pace, 2, 1), 1, "one late frame at 60 FPS");
    Expect(Feed(pace, 1, 5), 1, "60 FPS after it");
    Expect(Feed(pace, 0, 20), 1, "frames that come early");
}

void ThirtyFpsIsSpreadOnceItIsSteady() {
    FramePace pace;
    Expect(Feed(pace, 2, 10), 1, "ten frames are not steady yet");
    Expect(Feed(pace, 2, 1), 2, "the eleventh is");
    Expect(Feed(pace, 1, 1), 1, "the first fast frame ends it");
}

void ALateFrameDoesNotEndThirtyFps() {
    for (const uint32_t late : {3u, 5u}) {
        FramePace pace;
        Feed(pace, 2, 14);
        Expect(Feed(pace, late, 1), 2, "the late frame itself");
        for (int i = 0; i < 14; ++i) {
            Expect(pace.RetracesToSpreadOver(2), 2, "a frame after the late one");
        }
    }
}

void SlowerThanTwentyFpsIsNoPace() {
    FramePace pace;
    Expect(Feed(pace, 3, 20), 3, "20 FPS");
    Expect(Feed(pace, 4, 20), 1, "15 FPS");
}

} // namespace

int main() {
    SixtyFpsIsNeverSpread();
    ThirtyFpsIsSpreadOnceItIsSteady();
    ALateFrameDoesNotEndThirtyFps();
    SlowerThanTwentyFpsIsNoPace();
    std::printf(g_failures == 0 ? "frame pace: all passed\n" : "frame pace: %d failed\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
