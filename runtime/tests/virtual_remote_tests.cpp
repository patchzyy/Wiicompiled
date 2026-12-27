#include "virtual_remote.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <string_view>

namespace {

using Bytes = std::vector<uint8_t>;
using Wiimote::Extension;

#define CHECK(cond) do { if (!(cond)) { \
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    std::exit(EXIT_FAILURE); \
} } while (0)

struct Pad {
    Wiimote::VirtualRemote remote;
    Wiimote::RemoteInput input;
    Bytes report;

    void Send(const Bytes& data) { remote.Output(data.data(), data.size()); }
    bool Pop(uint64_t us = 0) { return remote.Pop(report, input, us); }
    void Expect(const Bytes& bytes) { CHECK(Pop() && report == bytes); }
    Bytes Read(uint16_t address, size_t count) {
        CHECK(Pop() && report.size() == 22 && report[0] == 0x21);
        CHECK(report[3] == (count - 1) * 16);
        CHECK(((report[4] << 8) | report[5]) == address);
        return {report.begin() + 6, report.begin() + 6 + count};
    }
};

void TestSetup() {
    Pad pad;
    pad.remote.Reset(Extension::Nunchuk);
    pad.input.buttons = 0x1008;
    pad.Send({0x11, 0x12});
    pad.Send({0x13, 0x06});
    pad.Send({0x14, 0x04});
    pad.Send({0x15, 0});
    pad.Expect({0x22, 0x10, 8, 0x11, 0});
    pad.Expect({0x22, 0x10, 8, 0x13, 0});
    pad.Expect({0x20, 0x10, 8, 0x1E, 0, 0, 0xC0});

    pad.input.buttons = 0;
    pad.Send({0x17, 0, 0, 0, 0x16, 0, 20});
    Bytes accel = pad.Read(0x16, 16);
    const Bytes tail = pad.Read(0x26, 4);
    accel.insert(accel.end(), tail.begin(), tail.end());
    CHECK(std::equal(accel.begin(), accel.begin() + 10, accel.begin() + 10));
    CHECK(accel[2] == 128 && accel[6] == 154);
    CHECK(accel[9] == std::accumulate(accel.begin(), accel.begin() + 9, uint8_t{0x55}));

    pad.Send({0x16, 4, 0xA4, 0, 0xF0, 1, 0x55});
    pad.Send({0x16, 4, 0xA4, 0, 0xFB, 1, 0});
    pad.Send({0x17, 4, 0xA4, 0, 0xFA, 0, 6});
    pad.Expect({0x22, 0, 0, 0x16, 0});
    pad.Expect({0x22, 0, 0, 0x16, 0});
    CHECK(pad.Read(0xFA, 6) == Bytes({0, 0, 0xA4, 0x20, 0, 0}));
    pad.Send({0x17, 4, 0xA4, 0, 0x20, 0, 32});
    const Bytes cal = pad.Read(0x20, 16);
    CHECK(pad.Read(0x30, 16) == cal);
    CHECK(cal[8] == 228 && cal[9] == 28 && cal[10] == 128);
    CHECK(cal[14] == std::accumulate(cal.begin(), cal.begin() + 14, uint8_t{0x55}));
    CHECK(cal[15] == static_cast<uint8_t>(cal[14] + 0x55));
}

void TestReporting() {
    Pad pad;
    pad.remote.Reset(Extension::Nunchuk);
    pad.input = Wiimote::MapRemoteInput(Extension::Nunchuk, [](std::string_view key) {
        return key == "left" || key == "a" || key == "nunchuk_up" || key == "nunchuk_z" ? 1.f : 0.f;
    }, true, 0);
    pad.Send({0x13, 4});
    pad.Send({0x12, 6, 0x37});
    pad.Expect({0x22, 1, 8, 0x12, 0});
    pad.Expect({0x37, 1, 8, 128, 128, 154, 0xAC, 0x80, 0x56, 0x54, 0x80,
                255, 255, 255, 255, 255, 128, 228, 128, 128, 154, 2});
    CHECK(!pad.Pop(9999));
    CHECK(pad.Pop(10000));
    pad.Send({0x12, 0, 0x33});
    pad.Expect({0x33, 1, 8, 128, 128, 154, 0xAC, 0x80, 0x53, 0x54, 0x80, 0x63,
                255, 255, 255, 255, 255, 255});
    CHECK(!pad.Pop(10000));
    pad.input.buttons = 0;
    CHECK(pad.Pop(20000) && pad.report[1] == 0 && pad.report[2] == 0);
    pad.Send({0x12, 4, 0x3E});
    CHECK(pad.Pop() && pad.report.size() == 22 && pad.report[0] == 0x3E);
    CHECK(pad.report[1] == 0x20 && pad.report[2] == 0x40 && pad.report[3] == 128);
    CHECK(pad.report[4] == 0xAC && pad.report[7] == 52 && pad.report[9] == 54);
    CHECK(pad.Pop(10000) && pad.report[0] == 0x3F && pad.report[4] == 0xFF);

    pad.remote.Reset(Extension::Classic);
    pad.input = Wiimote::MapRemoteInput(Extension::Classic, [](std::string_view key) {
        return key == "classic_a" ? 1.f : 0.f;
    }, false, 0);
    pad.Send({0x17, 4, 0xA4, 0, 0xFA, 0, 6});
    CHECK(pad.Read(0xFA, 6) == Bytes({0, 0, 0xA4, 0x20, 1, 1}));
    pad.Send({0x12, 0, 0x32});
    pad.Expect({0x32, 0, 0, 0xA0, 0x20, 0x10, 0, 255, 0xEF, 0, 0});
    pad.Send({0x12, 0, 0x3D});
    CHECK(pad.Pop() && pad.report.size() == 22 && pad.report[1] == 0xA0 && pad.report[6] == 0xEF);
}

void TestMemoryAndReset() {
    Pad pad;
    pad.remote.Reset(Extension::None);
    pad.Send({0x16, 0, 0, 0x16, 0xFE, 2, 1, 2});
    pad.Send({0x16, 0, 0, 0x16, 0xFF, 2, 3, 4});
    pad.Send({0x17, 0, 0, 0x16, 0xFE, 0, 2});
    pad.Expect({0x22, 0, 0, 0x16, 0});
    pad.Expect({0x22, 0, 0, 0x16, 8});
    CHECK(pad.Read(0x16FE, 2) == Bytes({1, 2}));
    pad.Send({0x16, 4, 0xA4, 0, 0xF0, 1, 0x55});
    pad.Expect({0x22, 0, 0, 0x16, 7});
    pad.Send({0x17, 4, 0xA4, 0, 0xFA, 0, 6});
    CHECK(pad.Pop() && pad.report.size() == 22 && pad.report[3] == 0xF7);
    pad.Send({0x16, 0, 0, 0, 0x10, 2, 1});
    pad.Send({0x17, 0, 0, 0, 0x10, 0});
    pad.Send({0x12, 6, 0x38});
    CHECK(!pad.Pop());
    pad.Send({0x12, 6, 0x31});
    pad.remote.Reset(Extension::None);
    CHECK(!pad.Pop());
}

} // namespace

int main() {
    TestSetup();
    TestReporting();
    TestMemoryAndReset();
    std::printf("virtual remote tests passed\n");
    return EXIT_SUCCESS;
}
