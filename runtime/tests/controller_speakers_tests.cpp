#include "controller_speakers.h"

#include <algorithm>
#include <bit>
#include <cstdio>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "failed: %s\n", #expr); return 1; } } while (0)

int main() {
    using namespace ControllerSpeakers;
    const Ports mixed = AssignChannels(kUnused, 0b1010, 0b1001);
    CHECK((mixed == Ports{-1, 3, 1, -1}));
    CHECK(LineMask(mixed) == 0b01100);
    CHECK(LineMask(kUnused) == 0);
    CHECK(AssignChannels(mixed, 0, 0) == kUnused);
    CHECK(AssignChannels(mixed, 0xf, 0xf) == kUnused);
    CHECK(AssignChannels(mixed, 0b1010, 0) == mixed);
    CHECK((AssignChannels(mixed, 0b1010, 0b0100) == Ports{-1, 3, -1, 1}));
    for (unsigned wpad = 0; wpad < 16; ++wpad) {
        for (unsigned ready = 0; ready < 16; ++ready) {
            auto routes = AssignChannels(mixed, ready, wpad);
            CHECK(!(LineMask(routes) & ((wpad << 1) | 1)));
            unsigned assigned = 0;
            for (int i = 0; i < 4; ++i) {
                if (routes[i] < 0) continue;
                CHECK(!(wpad & (1u << i)));
                const unsigned port = 1u << routes[i];
                CHECK((ready & port) && !(assigned & port));
                assigned |= port;
            }
            CHECK(assigned == ready || std::count(routes.begin(), routes.end(), -1) == std::popcount(wpad));
        }
    }

    Samples samples{};
    samples[0] = 32767;
    samples[1] = -32768;
    samples.back() = 1000;
    std::array<int16_t, 2 * kFrames> stereo{};
    int previous = 0;
    Render(samples, previous, 0.5f, stereo.data());
    for (size_t i = 0; i < kFrames; ++i) CHECK(stereo[2 * i] == 0);
    CHECK(stereo[15] == 16383 && stereo[31] == -16384 && stereo.back() == 500);
    CHECK(previous == 1000);
    Render(samples, previous, 0, stereo.data());
    CHECK(std::all_of(stereo.begin(), stereo.end(), [](int s) { return s == 0; }));
    return 0;
}
