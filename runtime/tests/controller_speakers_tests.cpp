#include "controller_speakers.h"

#include <algorithm>
#include <cstdio>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "failed: %s\n", #expr); return 1; } } while (0)

int main() {
    using namespace ControllerSpeakers;
    std::array<int16_t, 18> samples{};
    samples[0] = 32767;
    samples[1] = -32768;
    samples.back() = 1000;
    std::array<int16_t, 2 * kFramesPerSample * samples.size()> stereo{};
    int previous = 0;
    Render(samples, previous, 0.5f, stereo.data());
    for (size_t i = 0; i < stereo.size(); i += 2) CHECK(stereo[i] == 0);
    CHECK(stereo[15] == 16383 && stereo[31] == -16384 && stereo.back() == 500);
    CHECK(previous == 1000);
    for (Device device : {PS4, PS5}) {
        volume[device] = 0;
        Render(samples, previous, Gain(device), stereo.data());
        CHECK(std::all_of(stereo.begin(), stereo.end(), [](int s) { return s == 0; }));
        volume[device] = 1;
        Render(samples, previous, Gain(device), stereo.data());
        CHECK(stereo[15] == samples.front() && stereo.back() == samples.back());
        muted = true;
        CHECK(Gain(device) == 0);
        muted = false;
    }
    return 0;
}
