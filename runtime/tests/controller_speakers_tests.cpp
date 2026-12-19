#include "controller_speakers.h"
#include "wiimote_output.h"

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
    const uint32_t playing = ReservedLines(0, 0x10, 0x11);
    CHECK(playing == 0x10);
    CHECK(ReservedLines(playing, 0, 0x11) == playing);
    CHECK(ReservedLines(playing, 0, 1) == 0);
    CHECK(ReservedLines(playing, 0x08, 0x0b) == 0x08);
    CHECK(ReservedLines(playing, 0x10, 0) == 0);
    CHECK(AssignChannels(mixed, 0, 0) == kUnused);
    CHECK(AssignChannels(mixed, 0xf, 0xf) == kUnused);
    CHECK(AssignChannels(mixed, 0b1010, 0) == mixed);
    CHECK(AssignChannels(mixed, 0b1010, 0, 0b0110) == mixed);
    CHECK((AssignChannels(mixed, 0b1001, 0b1001, 0b0100) == Ports{-1, 3, -1, -1}));
    CHECK((AssignChannels(mixed, 0b1001, 0b1001, 0) == Ports{-1, 3, 0, -1}));
    CHECK((AssignChannels(kUnused, 0b0001, 0, 0b1000) == Ports{-1, -1, 0, -1}));
    CHECK((AssignChannels(mixed, 0b1010, 0b0100) == Ports{-1, 3, -1, 1}));

    const Ports original = AssignChannels(kUnused, 1, 0);
    const Ports retry = AssignChannels(original, 0, 0, playing >> 1, 1);
    CHECK(retry == original && LineMask(retry, 0) == 0);
    CHECK(AssignChannels(retry, 1, 0, playing >> 1) == original);
    const Ports other = AssignChannels(retry, 2, 0, playing >> 1, 1);
    CHECK((other == Ports{-1, -1, 1, 0}) && LineMask(other, 2) == 0x08);
    CHECK(AssignChannels(other, 3, 0, playing >> 1) == other);
    CHECK(AssignChannels(retry, 0, 0, 0, 1) == kUnused);
    CHECK(AssignChannels(retry, 0, 8, playing >> 1, 1) == kUnused);
    const Ports removed = AssignChannels(retry, 0, 0, playing >> 1);
    CHECK(removed == kUnused);
    CHECK(AssignChannels(removed, 1, 0, playing >> 1)[3] == -1);

    const LineOwner owner{{0, 7}, PS5, "aa-bb-cc-dd-ee-ff"};
    CHECK(owner.Matches({0, 7}, PS5, ""));
    CHECK(owner.Matches({0, 11}, PS5, owner.serial));
    CHECK(!owner.Matches({1, 11}, PS5, owner.serial));
    CHECK(!owner.Matches({0, 11}, PS4, owner.serial));
    CHECK(!owner.Matches({0, 11}, PS5, "aa-bb-cc-dd-ee-00"));
    CHECK(!owner.Matches({0, 11}, PS5, ""));
    CHECK(!owner.Matches({0, 0}, PS5, owner.serial));
    const LineOwner unknown{{0, 7}, PS4, "00-00-00-00-00-00"};
    CHECK(!unknown.Matches({0, 11}, PS4, unknown.serial));

    Ports fallback = AssignChannels(removed, 1, 8, playing >> 1);
    CHECK((fallback == Ports{-1, -1, 0, -1}));
    CHECK(!owner.Restore(fallback, 3, 0));
    CHECK(!owner.Restore(fallback, 3, playing | 0x08));
    CHECK((fallback == Ports{-1, -1, 0, -1}));
    CHECK(owner.Restore(fallback, 3, playing));
    CHECK(fallback == original);
    CHECK(AssignChannels(fallback, 1, 0, playing >> 1) == original);
    Ports occupied = {-1, -1, 0, 1};
    CHECK(!owner.Restore(occupied, 3, playing));
    CHECK((occupied == Ports{-1, -1, 0, 1}));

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

    const Route pending{1, 12};
    CHECK(pending.Matches({1, 12}));
    CHECK(!pending.Matches({3, 12}));
    CHECK(!pending.Matches({1, 17}));
    CHECK(!pending.Matches({}));
    CHECK(!Route{}.Matches({}));

    using namespace Wiimote::HostDetail;
    std::deque<Report> writes;
    QueueOutput(writes, {0x11, 0x10});
    for (uint8_t i = 0; i < 100; ++i) {
        QueueOutput(writes, {kReportSpeakerData, 0xa0, i});
        if (i == 97) QueueOutput(writes, {kReportSpeakerMute, 4});
        CHECK(writes.size() <= 6);
    }
    CHECK(writes.size() == 6 && writes.front()[0] == 0x11 && writes[3][0] == kReportSpeakerMute);
    CHECK(writes[1][2] == 96 && writes[2][2] == 97 && writes[4][2] == 98 && writes[5][2] == 99);
    Report packet = writes.back();
    CHECK(PrepareSpeakerData(packet, false));
    muted = true;
    CHECK(!PrepareSpeakerData(packet, false));
    muted = false;
    volume[WiiRemote] = 0;
    CHECK(!PrepareSpeakerData(packet, false));
    CHECK(PrepareSpeakerData(packet, true));
    CHECK((packet == Report{0x10, 0}));
    packet = {kReportSpeakerData, 0xa1, 0};
    CHECK(PrepareSpeakerData(packet, false));
    CHECK((packet == Report{0x10, 1}));
    volume[WiiRemote] = 1;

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
    for (Device device : {PS4, PS5}) {
        volume[device] = 0;
        Render(samples, previous, Gain(device), stereo.data());
        CHECK(std::all_of(stereo.begin(), stereo.end(), [](int s) { return s == 0; }));
        CHECK(AssignChannels(original, 1, 0, playing >> 1) == original);
        volume[device] = 1;
        Render(samples, previous, Gain(device), stereo.data());
        CHECK(stereo[15] == samples.front() && stereo.back() == samples.back());
    }
    return 0;
}
