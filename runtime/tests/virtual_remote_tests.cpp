#include "virtual_remote.h"
#include "wiimote_extension.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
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

    void Send(const Bytes& data) { remote.Output(data.data(), data.size(), input); }
    bool Pop(uint64_t us = 0) { return remote.Pop(report, input, us); }
    void Expect(const Bytes& bytes) { CHECK(Pop() && report == bytes); }
    void CameraRegister(uint8_t address, uint8_t value) {
        Send({0x16, 4, 0xB0, 0, address, 1, value});
        CHECK(Pop() && report.size() == 5 && report[0] == 0x22 && report[3] == 0x16 && report[4] == 0);
    }
    Bytes Read(uint16_t address, size_t count, uint64_t us = 0) {
        CHECK(Pop(us) && report.size() == 22 && report[0] == 0x21);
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
    CHECK(Bytes(accel.begin(), accel.begin() + 9) == Bytes({128, 128, 128, 0, 154, 154, 154, 0, 0}));
    CHECK(accel[9] == std::accumulate(accel.begin(), accel.begin() + 9, uint8_t{0x55}));

    pad.Send({0x16, 4, 0xA4, 0, 0xF0, 1, 0x55});
    pad.Send({0x16, 4, 0xA4, 0, 0xFB, 1, 0});
    pad.Send({0x17, 4, 0xA4, 0, 0xFA, 0, 6});
    pad.Expect({0x22, 0, 0, 0x16, 0});
    pad.Expect({0x22, 0, 0, 0x16, 0});
    CHECK(pad.Read(0xFA, 6) == Bytes({0, 0, 0xA4, 0x20, 0, 0}));
    pad.Send({0x17, 4, 0xA4, 0, 0x20, 0, 32});
    const Bytes cal = pad.Read(0x20, 16);
    CHECK(pad.Read(0x30, 16, 10000) == cal);
    CHECK(cal[2] == 128 && cal[4] == 179 && cal[5] == 179 && cal[6] == 179);
    CHECK(cal[8] == 224 && cal[9] == 32 && cal[10] == 128);
    CHECK(cal[11] == 224 && cal[12] == 32 && cal[13] == 128);
    CHECK(cal[14] == std::accumulate(cal.begin(), cal.begin() + 14, uint8_t{0x55}));
    CHECK(cal[15] == static_cast<uint8_t>(cal[14] + 0x55));
}

void TestPartialCalibration() {
    Wiimote::ExtensionState extension;
    auto read = [&](uint8_t address, const Bytes& data) {
        const Bytes request{0x17, 4, 0xA4, 0, address, 0, static_cast<uint8_t>(data.size())};
        extension.ObserveOutput(request.data(), request.size());
        Bytes reply{0x21, 0, 0, static_cast<uint8_t>((data.size() - 1) << 4), 0, address};
        reply.insert(reply.end(), data.begin(), data.end());
        extension.ObserveInput(reply.data(), reply.size());
    };
    auto expectCenter = [&](uint8_t x, uint8_t y) {
        Bytes report{0x32, 0, 0, 20, 90, 55, 88, 111, 0xA0, 0, 0};
        extension.Neutralize(report);
        CHECK(report == Bytes({0x32, 0, 0, x, y, 55, 88, 111, 0xA3, 0, 0}));
    };
    const Bytes nunchuk{0, 0, 0xA4, 0x20, 0, 0};
    read(0xFA, nunchuk);
    read(0x20, {128, 128, 128, 0, 154, 154, 154, 0});
    expectCenter(128, 128);
    read(0x2A, {119});
    expectCenter(119, 128);
    const Bytes unplug{0x20, 0, 0, 0, 0, 0, 0};
    extension.ObserveInput(unplug.data(), unplug.size());
    read(0xFA, nunchuk);
    read(0x2D, {131});
    expectCenter(128, 131);

    read(0x20, Bytes(16, 0xFF));
    expectCenter(128, 128);
    Bytes backup{128, 128, 128, 0, 179, 179, 179, 0, 228, 28, 121, 228, 28, 135};
    backup.push_back(std::accumulate(backup.begin(), backup.end(), uint8_t{0x55}));
    backup.push_back(static_cast<uint8_t>(backup.back() + 0x55));
    read(0x30, backup);
    expectCenter(121, 135);
    backup.back() ^= 1;
    read(0x30, backup);
    expectCenter(128, 128);
}

void TestExtensionReadTracking() {
    Wiimote::ExtensionState extension;
    auto send = [&](const Bytes& data) { extension.ObserveOutput(data.data(), data.size()); };
    auto receive = [&](const Bytes& data) { extension.ObserveInput(data.data(), data.size()); };
    const Bytes held{0x32, 0, 0, 8, 24, 55, 88, 111, 0xA0, 0, 0};
    auto blocked = [&] {
        Bytes report = held;
        extension.Neutralize(report);
        return report;
    };
    const Bytes busy{0x22, 0, 0, 0x17, 4};
    const Bytes id{0x21, 0, 0, 0x50, 0, 0xFA, 0, 0, 0xA4, 0x20, 0, 0};
    Bytes first{0x21, 0, 0, 0xF0, 0, 0xEA};
    first.resize(22);

    // a busy read must not claim the rest of the preceding transfer
    send({0x17, 0, 0, 0, 0xEA, 0, 22});
    receive(first);
    send({0x17, 4, 0xA4, 0, 0xFA, 0, 6});
    receive(busy);
    receive(id);
    CHECK(blocked() == held);

    // a truncated reply or a failed read must leave the next request usable
    send({0x17, 4, 0xA4, 0, 0xFA, 0, 7});
    Bytes truncated = id;
    truncated[3] = 0x60;
    receive(truncated);
    CHECK(blocked() == held);
    send({0x17, 0, 0, 0, 0x16, 0, 8});
    receive({0x22, 0, 0, 0x17, 7});
    send({0x17, 4, 0xA4, 0, 0xFA, 0, 6});
    receive({0x21, 0, 0, 0xF7, 0, 0xFA});

    send({0x17, 8, 0xA5, 0x12, 0xEA, 0, 22});
    first[4] = 0x12;
    receive(first);
    send({0x17, 0, 0, 0, 0xFA, 0, 6});
    receive(busy);
    receive(id);
    CHECK(blocked() == held);
    Bytes tail = id;
    tail[4] = 0x12;
    receive(tail);
    CHECK(blocked() == Bytes({0x32, 0, 0, 128, 128, 55, 88, 111, 0xA3, 0, 0}));
    receive({0x21, 0, 0, 0, 0, 0x2A, 42});
    CHECK(blocked()[3] == 128);

    auto calibrate = [&](Bytes data) {
        data.push_back(std::accumulate(data.begin(), data.end(), uint8_t{0x55}));
        data.push_back(static_cast<uint8_t>(data.back() + 0x55));
        Bytes reply{0x21, 0, 0, 0xF0, 0, 0x20};
        reply.insert(reply.end(), data.begin(), data.end());
        send({0x17, 4, 0xA4, 0, 0x20, 0, 16});
        receive(reply);
    };
    // a valid checksum can still cover unusable endpoints on one axis
    calibrate({128, 128, 128, 0, 179, 179, 179, 0, 0, 0, 121, 228, 28, 135});
    CHECK(blocked() == Bytes({0x32, 0, 0, 128, 128, 55, 88, 111, 0xA3, 0, 0}));

    receive({0x20, 0, 0, 0, 0, 0, 0});
    send({0x17, 4, 0xA4, 0, 0xFA, 0, 6});
    receive({0x21, 0, 0, 0x50, 0, 0xFA, 1, 0, 0xA4, 0x20, 3, 1});
    calibrate({225, 31, 31, 225, 31, 131, 225, 31, 124, 31, 225, 140, 0, 0});
    send({0x16, 4, 0xA4, 0, 0xFE, 2, 1}); // truncated format write
    CHECK(blocked() == Bytes({0x32, 0, 0, 128, 124, 128, 140, 0, 0, 255, 255}));
}

void TestSwingDirections() {
    auto swing = [](std::string_view binding) {
        return Wiimote::MapRemoteInput(Extension::None, [binding](std::string_view key) {
            return key == binding ? 1.f : 0.f;
        }, false, 0).accel;
    };
    const auto rest = swing("");
    CHECK(swing("swing_left")[0] > rest[0] && swing("swing_right")[0] < rest[0]);
    CHECK(swing("swing_back")[1] > rest[1] && swing("swing_forward")[1] < rest[1]);
    CHECK(swing("swing_up")[2] > rest[2] && swing("swing_down")[2] < rest[2]);
}

void TestAcceleration() {
    Pad pad;
    pad.input = Wiimote::MapRemoteInput(Extension::None, [](std::string_view key) {
        if (key == "tilt_right") return 0.25f;
        if (key == "tilt_up") return 0.125f;
        if (key == "swing_up") return 0.5f;
        return key == "left" || key == "a" ? 1.f : 0.f;
    }, false, 0);
    pad.Send({0x12, 2, 0x31});
    pad.Expect({0x22, 1, 8, 0x12, 0});
    pad.Expect({0x31, 0x61, 0x68, 148, 138, 181});
    pad.Send({0x12, 0, 0x30});
    pad.Expect({0x30, 1, 8});

    // full pitch and roll are independent 85 degree rotations
    const auto diagonal = Wiimote::MapRemoteInput(Extension::None, [](std::string_view key) {
        return key == "tilt_right" || key == "tilt_up" ? 1.f : 0.f;
    }, false, 0);
    CHECK(diagonal.accel[0] == 521 && diagonal.accel[1] == 616 && diagonal.accel[2] == 513);

    // half a g of shake uses the low z bits alongside the active-low buttons
    const auto nunchuk = Wiimote::MapRemoteInput(Extension::Nunchuk, [](std::string_view key) {
        if (key == "nunchuk_shake") return 13.f / 80.f;
        return key == "nunchuk_z" ? 1.f : 0.f;
    }, false, 50000);
    CHECK(nunchuk.extension[4] == 204 && nunchuk.extension[5] == 0x82);
}

void TestReporting() {
    Pad pad;
    pad.remote.Reset(Extension::Nunchuk);
    pad.input = Wiimote::MapRemoteInput(Extension::Nunchuk, [](std::string_view key) {
        return key == "left" || key == "a" || key == "nunchuk_up" || key == "nunchuk_z" ? 1.f : 0.f;
    }, true, 0);
    pad.Send({0x13, 4});
    pad.CameraRegister(0x30, 8);
    pad.CameraRegister(0x33, 1);
    pad.Send({0x12, 6, 0x37});
    pad.Expect({0x22, 1, 8, 0x12, 0});
    pad.Expect({0x37, 1, 8, 128, 128, 154, 0xAC, 0x80, 0x56, 0x54, 0x80,
                255, 255, 255, 255, 255, 128, 224, 128, 128, 179, 2});
    CHECK(!pad.Pop(9999));
    CHECK(pad.Pop(10000));
    pad.CameraRegister(0x33, 3);
    pad.Send({0x12, 0, 0x33});
    pad.Expect({0x33, 1, 8, 128, 128, 154, 0xAC, 0x80, 0x53, 0x54, 0x80, 0x63,
                255, 255, 255, 255, 255, 255});
    CHECK(!pad.Pop(10000));
    pad.input.buttons = 0;
    CHECK(pad.Pop(20000) && pad.report[1] == 0 && pad.report[2] == 0);
    pad.CameraRegister(0x33, 5);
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

void TestReportBits() {
    Pad pad;
    pad.input.buttons = 0xF1E8;
    pad.input.accel = {0x157, 0x2A9, 0x25B};
    pad.Send({0x12, 0, 0x30});
    pad.Expect({0x30, 0x11, 0x88});
    for (uint8_t mode : {0x31, 0x33, 0x35, 0x37}) {
        pad.Send({0x12, 0, mode});
        const Bytes prefix{mode, 0x71, 0xC8, 0x55, 0xAA, 0x96};
        CHECK(pad.Pop() && pad.report.size() >= prefix.size());
        CHECK(std::equal(prefix.begin(), prefix.end(), pad.report.begin()));
    }

    pad.Send({0x12, 6, 0x3F});
    pad.Expect({0x22, 0x11, 0x88, 0x12, 0});
    Bytes y{0x3F, 0x51, 0xA8, 0xAA};
    Bytes x{0x3E, 0xB1, 0xC8, 0x55};
    y.resize(22, 0xFF);
    x.resize(22, 0xFF);
    pad.Expect(y);
    pad.Send({0x12, 2, 0x38});
    CHECK(pad.Pop(10000) && pad.report == x);
    pad.input.accel[1] ^= 2;
    y[1] |= 0x80;
    CHECK(pad.Pop(20000) && pad.report == y);
}

void TestReadReports() {
    Pad pad;
    pad.remote.Reset(Extension::Nunchuk);
    pad.remote.SetSniffInterval(8);
    pad.Send({0x12, 4, 0x30});
    pad.Expect({0x30, 0, 0});
    pad.input.buttons = 0xF1E8;
    pad.Send({0x17, 8, 0xA5, 0x12, 0xF0, 0, 33});
    pad.Send({0x17, 0, 0, 0, 0x16, 0, 4});
    pad.Send({0x15, 2});
    pad.input.buttons = 0;
    const auto first = pad.Read(0x12F0, 16);
    CHECK(first[12] == 0xA4 && pad.report[1] == 0x11 && pad.report[2] == 0x88);
    pad.Expect({0x22, 0x11, 0x88, 0x17, 4});
    pad.Expect({0x20, 0x11, 0x88, 2, 0, 0, 0xC0});
    CHECK(!pad.Pop(4999));
    pad.input.extension[0] = 77;
    pad.input.buttons = 8;
    CHECK(pad.Read(0x1300, 16, 5000)[0] == 77 && pad.report[2] == 8);
    pad.Send({0x12, 6, 0x31});
    CHECK(pad.Pop(5001) && pad.report == Bytes({0x22, 0, 8, 0x12, 0}));
    CHECK(!pad.Pop(9999));
    CHECK(pad.Read(0x1310, 1, 10000) == Bytes({0}));
    CHECK(!pad.Pop(14999));
    CHECK(pad.Pop(15000) && pad.report == Bytes({0x31, 0, 8, 128, 128, 154}));

    pad.Send({0x17, 4, 0xA4, 0, 0xE8, 0, 32});
    CHECK(pad.Read(0xE8, 16, 15000) == Bytes(16, 0));
    Bytes partial{0x21, 0, 8, 0xF7, 0, 0xF8, 0, 0, 0, 0, 0xA4, 0x20, 0, 0};
    partial.resize(22, 0);
    CHECK(pad.Pop(20000) && pad.report == partial);

    // a range error on eeprom rejects the entire read, even if the first chunk fits
    pad.Send({0x17, 0, 0, 0x16, 0xF0, 0, 17});
    CHECK(pad.Pop() && pad.report[0] == 0x21 && pad.report[3] == 0xF8);
    pad.Send({0x17, 0, 0, 0, 0, 0, 32});
    pad.remote.Reset(Extension::None);
    pad.input.buttons = 0;
    CHECK(!pad.Pop(20000));
}

void TestExtensionRounding() {
    // a half step and the adjacent float must produce different stick bytes
    auto right = [](float amount) {
        return Wiimote::MapRemoteInput(Extension::Nunchuk, [amount](std::string_view key) {
            return key == "nunchuk_right" ? amount : 0.f;
        }, false, 0).extension[0];
    };
    CHECK(right(9.f / 64) == 142 && right(std::nextafter(9.f / 64, 0.f)) == 141);

    const auto full = Wiimote::MapRemoteInput(Extension::Nunchuk, [](std::string_view key) {
        return key == "nunchuk_left" || key == "nunchuk_shake" || key == "nunchuk_c" ? 1.f : 0.f;
    }, false, 50000);
    CHECK(full.extension[0] == 31 && full.extension[1] == 128);
    CHECK(full.extension[4] == 255 && full.extension[5] == 0xC1);

    const auto classic = Wiimote::MapRemoteInput(Extension::Classic, [](std::string_view key) {
        if (key == "classic_lxleft") return 0.5f;
        if (key == "classic_ryup") return 1.f;
        if (key == "classic_l") return 0.15f;
        if (key == "classic_r") return 0.88f;
        return 0.f;
    }, false, 0);
    CHECK((classic.extension[0] & 63) == 20 && (classic.extension[2] & 31) == 27);
    // five-bit triggers round to 5 and 27 independently of the eight-bit values
    CHECK(classic.extension[3] == (5 << 5 | 27) && classic.extension[4] == 0xFF);
    CHECK(classic.classicAnalog[5] == 38 && classic.classicAnalog[6] == 224);

    // 0.9f is just below the double-precision click threshold
    const auto click = Wiimote::MapRemoteInput(Extension::Classic, [](std::string_view key) {
        if (key == "classic_l") return std::nextafter(0.9f, 1.f);
        if (key == "classic_r") return 0.9f;
        return 0.f;
    }, false, 0);
    CHECK(click.extension[2] == 0x70 && click.extension[3] == 0xFC && click.extension[4] == 0xDF);
    CHECK(click.classicAnalog[5] == 255 && click.classicAnalog[6] == 229);
}

void TestClassicFormats() {
    Pad pad;
    pad.remote.Reset(Extension::Classic);
    pad.Send({0x17, 4, 0xA4, 0, 0x20, 0, 32});
    const Bytes cal{225, 31, 128, 225, 31, 128, 225, 31, 128, 225, 31, 128, 0, 0, 0x55, 0xAA};
    CHECK(pad.Read(0x20, 16) == cal && pad.Read(0x30, 16, 10000) == cal);
    pad.input = Wiimote::MapRemoteInput(Extension::Classic, [](std::string_view key) {
        if (key == "classic_lxright") return 0.125f;
        if (key == "classic_rxleft") return 0.25f;
        if (key == "classic_lyup") return 0.75f;
        if (key == "classic_l") return 0.5f;
        return key == "classic_rydown" || key == "classic_r" || key == "classic_a" ? 1.f : 0.f;
    }, false, 0);
    Wiimote::ExtensionState overlay;
    // both register selectors and either i2c direction bit address the same extension
    const Bytes request{0x17, 8, 0xA5, 0, 0xFA, 0, 6};
    overlay.ObserveOutput(request.data(), request.size());
    pad.Send(request);
    CHECK(pad.Pop());
    overlay.ObserveInput(pad.report.data(), pad.report.size());
    auto check = [&](uint8_t format, const Bytes& data, const Bytes& neutral) {
        const Bytes set{0x16, 8, 0xA4, 0, 0xFE, 1, format};
        pad.Send(set);
        pad.Expect({0x22, 0, 0, 0x16, 0});
        overlay.ObserveOutput(set.data(), set.size());
        pad.Send({0x17, 4, 0xA4, 0, 0, 0, 9});
        CHECK(pad.Read(0, 9) == data);
        pad.Send({0x12, 0, 0x36});
        CHECK(pad.Pop() && pad.report.size() == 22 && std::equal(data.begin(), data.end(), pad.report.begin() + 13));
        overlay.Neutralize(pad.report);
        CHECK(std::equal(neutral.begin(), neutral.end(), pad.report.begin() + 13));
    };
    check(2, {140, 103, 201, 30, 0x59, 128, 255, 0xFD, 0xEF}, {128, 128, 128, 128, 0, 0, 0, 255, 255});
    check(3, {140, 104, 201, 30, 128, 255, 0xFD, 0xEF, 0}, {128, 128, 128, 128, 0, 0, 255, 255, 0});
    check(1, {0x63, 0xB2, 0xC4, 31, 0xFD, 0xEF, 0, 0, 0}, {0xA0, 0x20, 0x10, 0, 255, 255, 0, 0, 0});
    pad.input = Wiimote::MapRemoteInput(Extension::Classic, [](std::string_view key) {
        return key == "classic_lxright" ? 0.5f : 0.f;
    }, false, 0);
    check(2, {176, 128, 128, 128, 3, 0, 0, 255, 255}, {128, 128, 128, 128, 0, 0, 0, 255, 255});
    check(3, {177, 128, 128, 128, 0, 0, 255, 255, 0}, {128, 128, 128, 128, 0, 0, 255, 255, 0});
}

void TestButtonWake() {
    auto down = [](Extension extension, std::string_view held) {
        return AnyButtonDown(Wiimote::MapRemoteInput(extension, [held](std::string_view key) {
            return key == held ? 1.f : 0.f;
        }, false, 0), extension);
    };
    for (auto extension : {Extension::None, Extension::Nunchuk, Extension::Classic}) {
        CHECK(down(extension, "a"));
        CHECK(!down(extension, "") && !down(extension, "tilt_up"));
    }
    CHECK(down(Extension::Nunchuk, "nunchuk_z") && down(Extension::Nunchuk, "nunchuk_c"));
    CHECK(!down(Extension::Nunchuk, "nunchuk_up") && !down(Extension::Nunchuk, "nunchuk_shake"));
    for (auto key : {"classic_a", "classic_zl", "classic_plus", "classic_right", "classic_l"})
        CHECK(down(Extension::Classic, key));
    CHECK(!down(Extension::Classic, "classic_lxright"));
}

void TestSniffInterval() {
    Pad pad;
    pad.remote.Reset(Extension::None);
    pad.Send({0x12, 4, 0x31});
    CHECK(pad.Pop());
    pad.remote.SetSniffInterval(8);
    CHECK(!pad.Pop(4999));
    CHECK(pad.Pop(5000));
    pad.Send({0x15, 0});
    CHECK(pad.Pop(5001) && pad.report[0] == 0x20);
    CHECK(!pad.Pop(9999));
    CHECK(pad.Pop(10000) && pad.report[0] == 0x31);
    pad.remote.SetSniffInterval(0);
    CHECK(!pad.Pop(19999));
    CHECK(pad.Pop(20000));
    pad.remote.SetSniffInterval(8);
    pad.remote.Reset(Extension::None);
    pad.Send({0x12, 4, 0x31});
    CHECK(pad.Pop() && !pad.Pop(5000));
}

void TestCameraRegisters() {
    Pad pad;
    pad.remote.Reset(Extension::Nunchuk);
    pad.input.pointer = Wiimote::IrPointer::FromScreen(0, 0);
    pad.input.extension = {9, 8, 7, 6, 5, 4};
    pad.Send({0x17, 4, 0xA4, 0, 0, 0, 6});
    CHECK(pad.Read(0, 6) == Bytes({9, 8, 7, 6, 5, 4}));
    pad.Send({0x12, 4, 0x37});
    auto noDots = [&](uint64_t us) {
        CHECK(pad.Pop(us) && pad.report.size() == 22 && pad.report[0] == 0x37);
        CHECK(std::all_of(pad.report.begin() + 6, pad.report.begin() + 16, [](uint8_t b) { return b == 0xFF; }));
        CHECK(std::equal(pad.input.extension.begin(), pad.input.extension.end(), pad.report.begin() + 16));
    };
    noDots(0);
    pad.Send({0x13, 4});
    pad.CameraRegister(0x33, 3);
    noDots(10000);
    pad.CameraRegister(0x30, 8);
    auto readDots = [&](uint8_t count) {
        pad.Send({0x17, 4, 0xB0, 0, 0x37, 0, count});
        return pad.Read(0x37, count);
    };
    const auto dots = readDots(12);
    CHECK(dots == Bytes({0xAC, 0x80, 0x53, 0x54, 0x80, 0x63, 255, 255, 255, 255, 255, 255}));
    // a basic-length report reads ten bytes even when the camera is in extended mode
    CHECK(pad.Pop(20000) && std::equal(dots.begin(), dots.begin() + 10, pad.report.begin() + 6));

    // a light keeps its slot when the other one leaves the camera
    pad.input.pointer = {83, 767};
    CHECK(readDots(6) == Bytes({255, 255, 255, 167, 255, 0x83}));
    pad.CameraRegister(0x33, 1);
    CHECK(readDots(5) == Bytes({255, 255, 0xF8, 167, 255}));
    pad.input.pointer = {940, 767};
    CHECK(readDots(5) == Bytes({0x58, 255, 0xBF, 255, 255}));
    pad.CameraRegister(0x33, 5);
    CHECK(readDots(8) == Bytes({0x58, 255, 0xB3, 106, 94, 108, 95, 0}));
    pad.input.pointer.y = 768;
    CHECK(readDots(9) == Bytes(9, 0xFF));
    pad.input.pointer = Wiimote::IrPointer::FromScreen(0, 0);
    pad.CameraRegister(0x30, 1);
    noDots(30000);
    pad.CameraRegister(0x30, 8);
    pad.Send({0x13, 0});
    noDots(40000);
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
    pad.Send({0x17, 0, 0, 0x16, 0xFE, 0, 2});
    CHECK(pad.Read(0x16FE, 2) == Bytes({1, 2}));
    Pad other;
    other.Send({0x17, 0, 0, 0x16, 0xFE, 0, 2});
    CHECK(other.Read(0x16FE, 2) == Bytes({0, 0}));
}

void ConfigureMouseCamera(Wiimote::MouseIrReports& mouse, uint8_t format) {
    const uint8_t power[]{0x13, 4};
    const uint8_t settings[]{0x16, 4, 0xB0, 0, 0x30, 4, 8, 0, 0, format};
    mouse.ObserveOutput(power, sizeof(power));
    mouse.ObserveOutput(settings, sizeof(settings));
}

void TestPointer() {
    using Wiimote::IrPointer;
    const auto center = IrPointer::FromSurface(960, 540, 1920, 1080, 4.f / 3.f);
    CHECK(center.x == 512 && center.y == 384);
    const auto upperRight = IrPointer::FromSurface(520, 276, 1024, 768, 16.f / 9.f);
    CHECK(upperRight.x == 505 && upperRight.y == 252);
    const auto lowerLeft = IrPointer::FromScreen(-1.f / 32, 0.25f);
    CHECK(lowerLeft.x == 524 && lowerLeft.y == 471);
    CHECK(IrPointer::FromScreen(std::numeric_limits<float>::quiet_NaN(), 0).x < 0);
    CHECK(IrPointer::FromScreen(-1.25f, 0).x < 0);
    CHECK(IrPointer::FromScreen(0, 1.25f).x < 0);
    CHECK(IrPointer::FromSurface(239, 540, 1920, 1080, 4.f / 3.f).x < 0);
    CHECK(IrPointer::FromSurface(1680, 540, 1920, 1080, 4.f / 3.f).x < 0);
    const auto corner = IrPointer::FromSurface(0, 96, 1024, 768, 16.f / 9.f);
    CHECK(corner.x == 912 && corner.y == 34);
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
    Bytes disabled(18);
    disabled[0] = 0x33;
    CHECK(mouse.Apply(disabled, center));
    CHECK(std::all_of(disabled.begin() + 6, disabled.end(), [](uint8_t b) { return b == 0xFF; }));
    ConfigureMouseCamera(mouse, 3);
    for (auto edge : {corner, IrPointer::FromScreen(1, 1)}) {
        Bytes dots(18);
        dots[0] = 0x33;
        CHECK(mouse.Apply(dots, edge));
        for (int i : {6, 9}) {
            const int x = dots[i] | ((dots[i + 2] & 0x30) << 4);
            const int y = dots[i + 1] | ((dots[i + 2] & 0xC0) << 2);
            CHECK(std::abs(x - 511.5f) < 0.95f * 512);
            CHECK(std::abs(y - 383.5f) < 0.70f * 512);
        }
    }
    Pad pad;
    pad.remote.Reset(Extension::Nunchuk);
    pad.input.buttons = 0x1088;
    pad.input.extension = {1, 2, 3, 4, 5, 6};
    pad.input.pointer = center;
    pad.Send({0x13, 4});
    pad.CameraRegister(0x30, 8);
    for (uint8_t mode : {0x33, 0x36, 0x37, 0x3E, 0x3F}) {
        const uint8_t format = mode == 0x33 ? 3 : mode >= 0x3E ? 5 : 1;
        pad.CameraRegister(0x33, format);
        ConfigureMouseCamera(mouse, format);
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
    ConfigureMouseCamera(mouse, 3);
    CHECK(mouse.ReportFlags(0x33, 3) == 7);
    Bytes report(18, 0);
    report[0] = 0x33;
    CHECK(mouse.Apply(report, center));
    CHECK(!mouse.Apply(report, center));
    CHECK(mouse.ReportFlags(0x38, 2) == 2);
    CHECK(!mouse.Apply(report, center));
    CHECK(mouse.Apply(report, corner));
    report[1] = 8;
    CHECK(mouse.Apply(report, corner) && report[1] == 8);
    const uint8_t powerOff[]{0x13, 0};
    mouse.ObserveOutput(powerOff, sizeof(powerOff));
    CHECK(mouse.Apply(report, corner) && std::equal(report.begin() + 6, report.end(), disabled.begin() + 6));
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
    ConfigureMouseCamera(mouse, 5);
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
    ConfigureMouseCamera(mouse, 3);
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
    pad.input.accel[1] = 77 << 2;
    CHECK(pad.Pop(30000) && pad.report[0] == 0x3E);
    CHECK(pad.Pop(40000) && pad.report[0] == 0x3F && pad.report[3] == 77);
    CHECK(!pad.Pop(50000));
}

void CoreAccel() {
    using Accel = std::array<uint16_t, 3>;
    auto sample = [](std::string_view binding, float amount) {
        return Wiimote::MapRemoteInput(Extension::None, [=](std::string_view key) {
            return key == binding ? amount : 0.f;
        }, false, 0);
    };
    CHECK(sample("a", std::nextafter(0.5f, 0.f)).buttons == 0);
    CHECK(sample("a", 0.5f).buttons == 8);
    auto heldTilt = [](float button) {
        return Wiimote::MapRemoteInput(Extension::Nunchuk, [=](std::string_view key) {
            if (key == "left") return button;
            return key == "tilt_up" || key == "nunchuk_c" ? 1.f : 0.f;
        }, false, 0);
    };
    CHECK(heldTilt(0.f).buttons == 0);
    CHECK(heldTilt(0.5f).buttons == 0x0100);

    CHECK((sample("", 0.f).accel == Accel{512, 512, 616}));
    CHECK((sample("tilt_left", 0.5f).accel == Accel{442, 512, 589}));
    CHECK((sample("tilt_down", 1.f).accel == Accel{512, 408, 521}));

    // round half counts after adding the zero-g offset
    CHECK(sample("swing_left", 0.125f).accel[0] == 545);
    CHECK(sample("swing_right", 0.125f).accel[0] == 480);
    CHECK(sample("swing_left", 0.124f).accel[0] == 544);
    CHECK(sample("swing_right", 0.126f).accel[0] == 479);

    auto paired = [](uint64_t us) {
        return Wiimote::MapRemoteInput(Extension::Nunchuk, [](std::string_view key) {
            return key == "shake" || key == "nunchuk_shake" ? 13.f / 80.f : 0.f;
        }, false, us);
    };
    const auto first = paired(49999);
    const auto second = paired(50000);
    CHECK(first.accel[2] == 668 && first.extension[4] == 153 && first.extension[5] == 0x83);
    CHECK(second.accel[2] == 564 && second.extension[4] == 204 && second.extension[5] == 0x83);

    auto combined = [](std::string_view swing, uint64_t us) {
        return Wiimote::MapRemoteInput(Extension::None, [=](std::string_view key) {
            return key == "tilt_right" || key == swing || key == "shake" ? 1.f : 0.f;
        }, false, us).accel;
    };
    CHECK((combined("swing_right", 0) == Accel{593, 512, 1023}));
    CHECK((combined("swing_left", 50000) == Accel{638, 512, 0}));
}

} // namespace

int main() {
    TestSetup();
    TestPartialCalibration();
    TestExtensionReadTracking();
    TestSwingDirections();
    TestAcceleration();
    TestReporting();
    TestReportBits();
    TestReadReports();
    TestExtensionRounding();
    TestClassicFormats();
    TestButtonWake();
    TestSniffInterval();
    TestCameraRegisters();
    TestMemoryAndReset();
    TestPointer();
    TestMouseReportQueue();
    CoreAccel();
    std::printf("virtual remote tests passed\n");
    return EXIT_SUCCESS;
}
