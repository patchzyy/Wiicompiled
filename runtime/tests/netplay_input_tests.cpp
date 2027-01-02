#include "netplay_clock.h"
#include "netplay_input.h"
#include "physical_remotes.h"
#include "virtual_remote.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (0)

namespace Netplay::InputDetail {

Pad localPad;
Remote localRemote;
bool rumbling = false;
unsigned outputs = 0;
bool sensorBar = true;

Pad CapturePad() { return localPad; }
Remote CaptureRemote() { return localRemote; }
Wiimote::IrPointer SensorBarPointer(Wiimote::IrPointer p) { return sensorBar ? p : Wiimote::IrPointer{}; }
void LocalOutput(bool rumble, std::span<const int16_t>) {
    ++outputs;
    rumbling = rumble;
}
void LocalInquiry(bool) {}

} // namespace Netplay::InputDetail

namespace {

using namespace Netplay;
using namespace Netplay::InputDetail;
using Bluetooth::LinkState;
using Wiimote::Extension;
using Bytes = std::vector<uint8_t>;
using Inputs = std::array<InputPacket, 4>;

void Send(size_t slot, const Bytes& report) {
    ReplayHost().SendOutputReport(slot, report.data(), report.size());
}

void TestReplay() {
    auto& host = ReplayHost();
    CHECK(CaptureInput() == InputPacket{});
    Inputs inputs{};
    for (size_t i = 0; i < inputs.size(); ++i) {
        CHECK(!host.IsAttached(i) && !host.ConsumeWake(i));
        CHECK(PadForSlot(i).status[10] == 0xff && !PadForSlot(i).rumble);
        localPad = {PadStatusContract::Encode({static_cast<uint16_t>(0x100u << i), -127, 123, 42, -55,
                                               123, 234, 56, 78, 0}), i == 2};
        const auto ext = i == 1 ? Extension::Nunchuk : i == 2 ? Extension::Classic : Extension::None;
        auto value = [](std::string_view key) {
            return key == "classic_a" || key == "nunchuk_c" || key == "point_center" ? 1.f : 0.f;
        };
        localRemote = {true, ext, Wiimote::MapRemoteInput(ext, value, true, 0)};
        localRemote.input.buttons = static_cast<uint16_t>(1u << i);
        localRemote.input.motion.roll = -0.5f;
        inputs[i] = CaptureInput();
        CHECK(inputs[i][2] == (1 << i) && inputs[i][3] == 0 && inputs[i][4] == 0x81);
        CHECK(inputs[i][41] == 0xbf && inputs[i][42] == 0);
    }
    ApplyInputs(inputs, 2, 0);
    Bytes report;
    for (size_t i = 0; i < inputs.size(); ++i) {
        CHECK(PadForSlot(i).status[0] == (1 << i) && PadForSlot(i).rumble == (i == 2));
        CHECK(PadForSlot(i).status[6] == 123 && PadForSlot(i).status[9] == 78);
        CHECK(host.IsAttached(i) && host.ConsumeWake(i) && !host.ConsumeWake(i));
        CHECK(!host.PopInputReport(i, report));
        host.OnLinkStateChanged(i, LinkState::Ready);
        host.OnSniffInterval(i, 8);
        Send(i, {0x12, 5, 0x35});
        CHECK(host.PopInputReport(i, report) && report.size() == 22 && report[0] == 0x35);
        CHECK(report[2] == (1 << i) && report[5] == 154);
        if (i == 1) CHECK((report[11] & 3) == 1);
        if (i == 2) CHECK(!(report[11] & 0x10));
        CHECK(!host.PopInputReport(i, report));
    }
    CHECK(outputs == 1 && rumbling);
    Send(0, {0x10, 0});
    CHECK(outputs == 1 && rumbling);
    Send(2, {0x10, 0});
    CHECK(outputs == 2 && !rumbling);

    Clock::AdvanceTo(Clock::Peek() + 4 * Clock::kMillisecond);
    CHECK(!host.PopInputReport(0, report));
    Clock::AdvanceTo(Clock::Peek() + Clock::kMillisecond);
    CHECK(host.PopInputReport(0, report));
    Send(0, {0x13, 4});
    Send(0, {0x16, 4, 0xB0, 0, 0x30, 4, 8, 0, 0, 1});
    CHECK(host.PopInputReport(0, report) && report[0] == 0x22);
    Send(0, {0x12, 4, 0x37});
    CHECK(host.PopInputReport(0, report) && report[6] == 0xac && report[9] == 0x54);
    sensorBar = false;
    Send(0, {0x12, 4, 0x37});
    CHECK(host.PopInputReport(0, report) && report[6] == 0xff && report[9] == 0xff);

    host.OnGuestDisconnect(3);
    host.OnLinkStateChanged(3, LinkState::Down);
    ApplyInputs(inputs, 2, 1);
    CHECK(!host.IsAttached(3));
    inputs[3][13] = 0;
    ApplyInputs(inputs, 2, 2);
    inputs[3][13] = 8;
    ApplyInputs(inputs, 2, 3);
    CHECK(host.ConsumeWake(3));
    inputs[0] = inputs[1];
    ApplyInputs(inputs, 2, 4);
    CHECK(!host.IsAttached(0));
    host.OnLinkStateChanged(0, LinkState::Down);
    CHECK(host.ConsumeWake(0));
    ApplyInputs({}, 2, 5);
    for (size_t i = 0; i < inputs.size(); ++i) {
        host.OnLinkStateChanged(i, LinkState::Down);
        CHECK(!host.IsAttached(i) && PadForSlot(i).status[10] == 0xff);
    }
}

void TestValidation() {
    localPad = {PadStatusContract::Encode({.buttons = 0x0100}), true};
    localRemote = {true, Extension::None, {}};
    localRemote.input.pointer = Wiimote::IrPointer::FromScreen(0, 0);
    const auto good = CaptureInput();
    for (const size_t index : {0, 1, 2, 3, 12, 13, 14, 16, 18, 20, 22, 24, 30, 41, 49, 57, 69, 70, 127}) {
        Inputs inputs{good, good, {}, {}};
        inputs[0][index] = 0xff;
        ApplyInputs(inputs, 0, 6);
        CHECK(!ReplayHost().IsAttached(0) && PadForSlot(0).status[10] == 0xff);
        CHECK(ReplayHost().IsAttached(1) && PadForSlot(1).status[10] == 0);
    }
    Inputs inputs{good};
    BigEndian::Write32(inputs[0].data() + 41, 0x7fc00000);
    ApplyInputs(inputs, 0, 7);
    CHECK(!ReplayHost().IsAttached(0));
    inputs[0] = good;
    inputs[0][69] = 1;
    BigEndian::Write32(inputs[0].data() + 41, 0x3f800000);
    inputs[1][69] = 1;
    ApplyInputs(inputs, 0, 8);
    CHECK(!ReplayHost().IsAttached(0) && !ReplayHost().IsAttached(1));
}

// use the real hid implementation as a local physical device
struct Device final : Bluetooth::RemoteHost {
    size_t slot = 0;
    bool attached = true, ready = false;
    Wiimote::VirtualRemote protocol;
    Wiimote::RemoteInput input;
    Bytes last;
    uint64_t nowUs = 0;
    unsigned statusReplies = 0, dropStatusReplies = 0;
    bool delayId = false, dropStream = false;
    Bytes pendingId;
    uint8_t leds = 0;
    bool IsAttached(size_t index) const override { return index == slot && attached; }
    bool ConsumeWake(size_t) override { return false; }
    bool PopInputReport(size_t index, Bytes& report) override {
        CHECK(ready && index == slot);
        if (!delayId && !pendingId.empty()) {
            report = std::exchange(pendingId, {});
            return true;
        }
        while (protocol.Pop(report, input, nowUs)) {
            if (report[0] == 0x20 && ++statusReplies <= dropStatusReplies) continue;
            if (report[0] == 0x37 && dropStream) continue;
            if (!delayId || report[0] != 0x21) return true;
            pendingId = report;
        }
        return false;
    }
    void SendOutputReport(size_t index, const uint8_t* data, size_t size) override {
        CHECK(ready && index == slot && size >= 2 && size <= 22);
        last.assign(data, data + size);
        if (data[0] == 0x11) leds = data[1];
        protocol.Output(data, size, input);
    }
    void OnLinkStateChanged(size_t index, LinkState state) override {
        CHECK(index == slot);
        ready = state == LinkState::Ready;
    }
    void OnGuestDisconnect(size_t) override {}
    void OnGuestInquiry(bool) override {}
    const char* DeviceName(size_t) const override { return "Nintendo RVL-CNT-01"; }
};

void TestPhysical() {
    PhysicalSource source;
    for (auto ext : {Extension::None, Extension::Nunchuk, Extension::Classic}) {
        Device device;
        device.protocol.Reset(ext);
        auto value = [](std::string_view key) { return key == "classic_l" || key == "nunchuk_z" ? 1.f : 0.f; };
        device.input = Wiimote::MapRemoteInput(ext, value, true, 0);
        device.input.buttons = 0x1008;
        device.input.accel = {515, 514, 618};
        const auto remote = source.Capture(device, 3, false);
        CHECK(device.leds == 0x80 && remote.connected && remote.extension == ext);
        CHECK(remote.input.buttons == 0x1008 && remote.input.accel == device.input.accel);
        CHECK(remote.input.pointer.x == 512 && remote.input.pointer.y == 384);
        CHECK(remote.input.extension == device.input.extension);
        if (ext == Extension::Classic) CHECK(remote.input.classicAnalog[5] == 255);
        source.Rumble(device, true);
        CHECK(device.last == Bytes({0x10, 1}));
        for (int i = 0; i < 58; ++i) source.Capture(device, 3, false);
        CHECK(!source.Capture(device, 3, false).connected);
        CHECK(source.Capture(device, 3, false).connected);
        device.attached = false;
        CHECK(!source.Capture(device, 3, false).connected && !device.ready);
    }
}

// a recording has one of these for every remote
void TestPhysicalSlots() {
    for (size_t slot = 0; slot < 4; ++slot) {
        PhysicalSource source(slot);
        Device device;
        device.slot = slot;
        device.input.buttons = 0x0800;
        const auto remote = source.Capture(device, static_cast<unsigned>(slot), true);
        CHECK(remote.connected && remote.input.buttons == 0x0800 && device.leds == 0x10 << slot);
        source.Rumble(device, true);
        CHECK(device.last == Bytes({0x10, 1}));
        device.attached = false;
        CHECK(!source.Capture(device, static_cast<unsigned>(slot), true).connected && !device.ready);
        // the slot survives a reconnect
        device.attached = true;
        device.nowUs += 16'667;
        CHECK(source.Capture(device, static_cast<unsigned>(slot), true).connected && device.ready);
    }
}

void TestStalePhysicalInput() {
    using namespace std::chrono_literals;
    for (auto ext : {Extension::None, Extension::Nunchuk, Extension::Classic}) {
        PhysicalSource source;
        Device device;
        device.protocol.Reset(ext);
        device.input = Wiimote::MapRemoteInput(ext, [](const char*) { return 1.f; }, true, 0);
        auto now = std::chrono::steady_clock::time_point{};
        auto capture = [&] { return source.Capture(device, 0, false, now); };
        auto neutral = [&](const Remote& remote) {
            CHECK(remote.connected && remote.extension == ext && remote.measuredAccel);
            CHECK(!Wiimote::AnyButtonDown(remote.input, ext));
            const auto resting = Wiimote::MapRemoteInput(ext, [](const char*) { return 0.f; }, false, 0);
            CHECK(remote.input.accel == resting.accel && remote.input.pointer.x == -1);
            CHECK(remote.input.extension == resting.extension && remote.input.classicAnalog == resting.classicAnalog);
        };
        CHECK(capture().input.buttons == device.input.buttons);
        for (int i = 0; i < 5; ++i) CHECK(capture().input.buttons == device.input.buttons);
        neutral(capture());
        device.nowUs += 16'667;
        CHECK(capture().input.buttons == device.input.buttons);
        now += 100ms;
        neutral(capture());
        CHECK(device.statusReplies == 1 && source.Linked());

        device.nowUs += 16'667;
        CHECK(capture().input.buttons == device.input.buttons);
        device.protocol.Reset(Extension::Classic);
        device.delayId = device.dropStream = true;
        const uint8_t status[]{0x15, 0};
        device.SendOutputReport(0, status, sizeof(status));
        const auto changing = capture();
        CHECK(!changing.input.buttons && changing.extension == Extension::None);
        CHECK(changing.input.pointer.x == -1 && changing.input.extension == Wiimote::RemoteInput{}.extension);
        device.dropStream = false;
        for (int i = 0; i < 12; ++i) {
            device.nowUs += 16'667;
            device.input.buttons = i % 2 ? 0x1008 : 0;
            const auto core = capture();
            CHECK(core.connected && core.extension == Extension::None && core.input.buttons == device.input.buttons);
        }
    }
}

void TestPhysicalMotionPlus() {
    PhysicalSource source;
    Device device;
    device.input.accel = {767, 302, 422};
    localPad = {};
    localRemote = source.Capture(device, 0, true);
    Inputs inputs{CaptureInput()};
    CHECK(inputs[0].size() == 128 && inputs[0][69] == 1);
    ApplyInputs(inputs, 0, 9);
    auto& host = ReplayHost();
    host.OnLinkStateChanged(0, LinkState::Ready);
    Bytes report;
    Send(0, {0x16, 4, 0xA6, 0, 0xFE, 1, 4});
    CHECK(host.PopInputReport(0, report) && report == Bytes({0x22, 0, 0, 0x16, 0}));
    Clock::AdvanceTo(Clock::Peek() + 10 * Clock::kMillisecond);
    CHECK(host.PopInputReport(0, report) && report[0] == 0x20 && (report[3] & 2));
    Send(0, {0x12, 4, 0x35});
    CHECK(host.PopInputReport(0, report) && report.size() == 22 && report[0] == 0x35 && (report[11] & 2));
    CHECK(report[1] == 0x60 && report[2] == 0x60);
    CHECK(report[3] == 191 && report[4] == 75 && report[5] == 105);

    // mapped input still synthesizes acceleration on the same link
    localRemote.measuredAccel = false;
    localRemote.input.motion.force[0] = Wiimote::kGravity;
    inputs[0] = CaptureInput();
    ApplyInputs(inputs, 0, 10);
    Clock::AdvanceTo(Clock::Peek() + 10 * Clock::kMillisecond);
    CHECK(host.PopInputReport(0, report) && report[0] == 0x35);
    CHECK(report[3] == 154 && report[4] == 128 && report[5] == 154);
    ApplyInputs({}, 0, 11);
    host.OnLinkStateChanged(0, LinkState::Down);
}

void TestLostPhysicalStatus() {
    constexpr unsigned retryFrames = 60;
    for (auto ext : {Extension::None, Extension::Nunchuk, Extension::Classic}) {
        PhysicalSource source;
        Device device;
        device.protocol.Reset(ext);
        device.input = Wiimote::MapRemoteInput(ext, [](const char*) { return 0.f; }, false, 0);
        device.input.accel = {515, 514, 618};
        device.dropStatusReplies = 2;
        const auto recoveryFrame = device.dropStatusReplies * retryFrames;
        for (unsigned frame = 0; frame <= recoveryFrame + retryFrames; ++frame) {
            device.nowUs += 16'667;
            device.input.buttons = frame % 2 ? 8 : 4;
            const auto remote = source.Capture(device, 0, true);
            CHECK(remote.connected && remote.input.buttons == device.input.buttons);
            CHECK(remote.measuredAccel && remote.input.accel == device.input.accel);
            if (frame < recoveryFrame) {
                CHECK(remote.extension == Extension::None);
                CHECK(remote.input.extension == Wiimote::RemoteInput{}.extension);
            } else {
                CHECK(remote.extension == ext && remote.input.extension == device.input.extension);
            }
        }
        CHECK(device.statusReplies == device.dropStatusReplies + 1);
    }
}

void TestExtensionProbe() {
    for (auto ext : {Extension::Nunchuk, Extension::Classic, Extension::None}) {
        PhysicalSource source;
        Device device;
        const auto initial = ext == Extension::None ? Extension::Nunchuk : ext;
        device.protocol.Reset(initial);
        device.input = Wiimote::MapRemoteInput(initial, [](const char*) { return 0.f; }, false, 0);
        device.delayId = true;
        auto capture = [&] {
            device.nowUs += 16'667;
            return source.Capture(device, 0, true);
        };
        for (int i = 0; i < 16; ++i) capture();
        CHECK(!device.pendingId.empty());
        device.input.buttons = 8;
        const auto core = capture();
        CHECK(core.connected && core.extension == Extension::None && core.input.buttons == 8);
        CHECK(core.input.extension == Wiimote::RemoteInput{}.extension);
        if (ext == Extension::Classic) {
            // lose the first reply entirely while continuous input keeps arriving
            device.pendingId.clear();
        } else if (ext == Extension::None) {
            // unplug before the delayed id arrives
            device.protocol.Reset(Extension::None);
            const uint8_t status[]{0x15, 0};
            device.SendOutputReport(0, status, sizeof(status));
            capture();
        }
        device.delayId = false;
        auto remote = capture();
        if (ext == Extension::Nunchuk) CHECK(remote.extension == ext);
        for (int i = 0; i < 65; ++i) {
            remote = capture();
            CHECK(remote.connected && remote.input.buttons == 8);
        }
        CHECK(remote.extension == ext);
        if (ext != Extension::None) CHECK(remote.input.extension == device.input.extension);
    }
}

} // namespace

int main() {
    Netplay::Clock::Start();
    TestReplay();
    TestValidation();
    TestPhysical();
    TestPhysicalSlots();
    TestStalePhysicalInput();
    TestPhysicalMotionPlus();
    TestLostPhysicalStatus();
    TestExtensionProbe();
}
