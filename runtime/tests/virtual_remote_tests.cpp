#include "virtual_remote.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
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

void TestPointer() {
    using Wiimote::IrPointer;
    const auto center = IrPointer::FromSurface(960, 540, 1920, 1080, 4.f / 3.f);
    CHECK(center.x == 512 && center.y == 384);
    CHECK(IrPointer::FromSurface(239, 540, 1920, 1080, 4.f / 3.f).x < 0);
    CHECK(IrPointer::FromSurface(1680, 540, 1920, 1080, 4.f / 3.f).x < 0);
    const auto corner = IrPointer::FromSurface(0, 96, 1024, 768, 16.f / 9.f);
    CHECK(corner.x == 922 && corner.y == 34);
    const auto bottom = IrPointer::FromSurface(0, 671, 1024, 768, 16.f / 9.f);
    CHECK(bottom.y > center.y && center.y > corner.y);
    CHECK(IrPointer::FromScreen(0, 1).y == 734);
    CHECK(IrPointer::FromSurface(512, 95, 1024, 768, 16.f / 9.f).x < 0);
    CHECK(IrPointer::FromSurface(512, 672, 1024, 768, 16.f / 9.f).x < 0);
    CHECK(IrPointer::FromSurface(512, 100, 1024, 0, 1).x < 0);
    const auto stick = Wiimote::MapRemoteInput(Extension::None, [](std::string_view key) {
        return key == "point_left" || key == "point_up" ? 1.f : 0.f;
    }, true, 0);
    CHECK(stick.pointer.x == corner.x && stick.pointer.y == corner.y);

    Wiimote::MouseIrReports mouse;
    Pad pad;
    pad.remote.Reset(Extension::Nunchuk);
    pad.input.buttons = 0x1088;
    pad.input.extension = {1, 2, 3, 4, 5, 6};
    pad.input.pointer = center;
    for (uint8_t mode : {0x33, 0x36, 0x37, 0x3E, 0x3F}) {
        pad.Send({0x12, 4, mode});
        CHECK(pad.Pop());
        const auto start = mode == 0x36 ? 3 : mode >= 0x3E ? 4 : 6;
        const auto end = mode == 0x36 || mode == 0x37 ? start + 10 : pad.report.size();
        Bytes physical = pad.report;
        std::fill(physical.begin() + start, physical.begin() + end, 0x42);
        CHECK(mouse.ReportFlags(mode, 7) == 7);
        CHECK(mouse.Apply(physical, center) && physical == pad.report);
        CHECK(mouse.Apply(physical, center));
        CHECK(mouse.Apply(physical, {}));
        std::fill(pad.report.begin() + start, pad.report.begin() + end, 0xFF);
        CHECK(physical == pad.report);
    }
    CHECK(mouse.ReportFlags(0x33, 3) == 7);
    Bytes report(18, 0);
    report[0] = 0x33;
    CHECK(mouse.Apply(report, center));
    CHECK(!mouse.Apply(report, center));
    CHECK(mouse.Apply(report, corner));
    report[1] = 8;
    CHECK(mouse.Apply(report, corner) && report[1] == 8);
    CHECK(mouse.ReportFlags(0x35, 3) == 3);
    for (const Bytes& original : {Bytes{}, Bytes{0x20, 0xA1}, Bytes{0x37, 0x30}, Bytes(22, 0x35)}) {
        auto copy = original;
        CHECK(mouse.Apply(copy, center) && copy == original);
    }
}

void TestMouseReportQueue() {
    using Wiimote::IrPointer;
    const auto center = IrPointer::FromScreen(0, 0);
    const auto left = IrPointer::FromScreen(-1, 0);
    Wiimote::MouseIrReports mouse;
    Bytes first(22), second(22), report;
    first[0] = 0x3E;
    second[0] = 0x3F;
    std::deque<Bytes> queue{first, second, first, second};
    auto read = [&](Bytes& next) {
        if (queue.empty()) return false;
        next = queue.front();
        queue.pop_front();
        return true;
    };
    CHECK(mouse.ReportFlags(0x3E, 0) == 4);
    CHECK(mouse.Pop(report, center, read) && report[0] == 0x3E);
    const auto atCenter = report;
    CHECK(mouse.Pop(report, center, read) && report[0] == 0x3F);
    const auto tail = report;
    CHECK(!mouse.Pop(report, center, read) && queue.empty());
    queue = {first, second};
    CHECK(mouse.Pop(report, left, read) && report[0] == 0x3E && report != atCenter);
    const auto atLeft = report;
    CHECK(mouse.Pop(report, left, read) && report == tail);

    // a change in the second accelerometer sample still needs the first half
    second[3] = 128;
    queue = {first, second};
    CHECK(mouse.Pop(report, left, read) && report == atLeft);
    CHECK(mouse.Pop(report, left, read) && report[0] == 0x3F && report[3] == 128);

    const Bytes ack{0x22, 0, 0, 0x12, 0};
    queue = {first, second, ack};
    CHECK(mouse.Pop(report, left, read) && report == ack && queue.empty());
    CHECK(mouse.ReportFlags(0x33, 0) == 4);
    Bytes sample(18);
    sample[0] = 0x33;
    queue = {sample, sample, ack, sample, sample};
    queue.back()[2] = 8;
    CHECK(mouse.Pop(report, center, read) && report[0] == 0x33);
    CHECK(mouse.Pop(report, center, read) && report == ack);
    CHECK(mouse.Pop(report, center, read) && report[2] == 8 && queue.empty());
    queue.assign(40, report);
    CHECK(!mouse.Pop(report, center, read) && queue.size() == 8);

    Pad pad;
    pad.remote.Reset(Extension::None);
    pad.input.pointer = center;
    pad.Send({0x12, 0, 0x3E});
    CHECK(pad.Pop() && pad.report[0] == 0x3E);
    CHECK(pad.Pop(10000) && pad.report[0] == 0x3F);
    CHECK(!pad.Pop(20000));
    pad.input.accel[1] = 77;
    CHECK(pad.Pop(30000) && pad.report[0] == 0x3E);
    CHECK(pad.Pop(40000) && pad.report[0] == 0x3F && pad.report[3] == 77);
    CHECK(!pad.Pop(50000));
}

} // namespace

int main() {
    TestSetup();
    TestReporting();
    TestMemoryAndReset();
    TestPointer();
    TestMouseReportQueue();
    std::printf("virtual remote tests passed\n");
    return EXIT_SUCCESS;
}
