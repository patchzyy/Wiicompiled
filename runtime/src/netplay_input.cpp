#include "netplay_input.h"

#include "netplay_clock.h"
#include "physical_remotes.h"
#include "virtual_remote.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <limits>
#include <utility>

namespace Netplay {
namespace InputDetail {

using Wiimote::Extension;
using Wiimote::RemoteInput;

// capture reads the accelerometer and extension without activating motionplus
Remote ReadPhysical(const uint8_t* data, Extension extension, bool mouse) {
    Remote remote{true, extension, {}, true};
    auto& input = remote.input;
    input.buttons = BigEndian::Read16(data + 1) & Wiimote::kButtonMask;
    input.accel[0] = (data[3] << 2) | ((data[1] >> 5) & 3);
    input.accel[1] = (data[4] << 2) | ((data[2] >> 4) & 2);
    input.accel[2] = (data[5] << 2) | ((data[2] >> 5) & 2);
    if (!mouse) {
        int x = 0, y = 0, count = 0;
        // basic ir packs the high bits of each pair into one byte
        for (size_t i = 0; i < 4; ++i) {
            const auto* pair = data + 6 + (i / 2) * 5;
            const auto* dot = pair + (i % 2) * 3;
            const int bits = pair[2] >> (i % 2 ? 0 : 4);
            const int dx = dot[0] | ((bits & 3) << 8), dy = dot[1] | ((bits & 12) << 6);
            if (dy >= 768) continue;
            x += dx;
            y += dy;
            ++count;
        }
        if (count >= 2) input.pointer = {static_cast<int16_t>(x / count), static_cast<int16_t>(y / count)};
    }
    if (extension == Extension::None) return remote;
    auto& ext = input.extension;
    std::copy_n(data + 16, ext.size(), ext.begin());
    if (extension == Extension::Classic) {
        // expand format 1 for games that subsequently switch to format 2 or 3
        const int rx = ((ext[0] >> 6) << 3) | ((ext[1] >> 6) << 1) | (ext[2] >> 7);
        const int lt = ((ext[2] & 0x60) >> 2) | (ext[3] >> 5);
        input.classicSticks8 = {static_cast<uint8_t>(ext[0] << 2), static_cast<uint8_t>(rx << 3),
                                static_cast<uint8_t>(ext[1] << 2), static_cast<uint8_t>(ext[2] << 3)};
        auto& analog = input.classicAnalog;
        std::copy_n(input.classicSticks8.begin(), 4, analog.begin());
        analog[5] = static_cast<uint8_t>(lt * 255 / 31);
        analog[6] = static_cast<uint8_t>((ext[3] & 31) * 255 / 31);
    }
    return remote;
}

void PhysicalSource::Release(Bluetooth::RemoteHost& device) {
    if (!linked) return;
    device.OnLinkStateChanged(slot, Bluetooth::LinkState::Down);
    *this = PhysicalSource(slot);
}

void PhysicalSource::Rumble(Bluetooth::RemoteHost& device, bool enabled) {
    if (!linked || rumble == enabled) return;
    rumble = enabled;
    const uint8_t report[]{0x10, static_cast<uint8_t>(enabled)};
    device.SendOutputReport(slot, report, sizeof(report));
}

Remote PhysicalSource::Capture(Bluetooth::RemoteHost& device, unsigned localSlot, bool mouse,
                               std::chrono::steady_clock::time_point now) {
    if (!device.IsAttached(slot) || localSlot >= Bluetooth::kRemoteSlots) {
        Release(device);
        return {};
    }
    auto send = [&](std::initializer_list<uint8_t> bytes) {
        std::array<uint8_t, 22> report{};
        std::copy(bytes.begin(), bytes.end(), report.begin());
        if (rumble) report[1] |= 1;
        device.SendOutputReport(slot, report.data(), report[0] == 0x16 ? report.size() : bytes.size());
    };
    if (device.ConsumeWake(slot)) Release(device);
    if (!linked) {
        linked = true;
        device.OnLinkStateChanged(slot, Bluetooth::LinkState::Ready);
        send({0x11, static_cast<uint8_t>(0x10u << localSlot)});
        if (!mouse) {
            // basic ir with the wii's level 3 sensitivity
            send({0x13, 4});
            send({0x1A, 4});
            send({0x16, 4, 0xB0, 0, 0x30, 1, 1});
            send({0x16, 4, 0xB0, 0, 0, 9, 2, 0, 0, 0x71, 1, 0, 0xAA, 0, 0x64});
            send({0x16, 4, 0xB0, 0, 0x1A, 2, 0x63, 3});
            send({0x16, 4, 0xB0, 0, 0x33, 1, 1});
            send({0x16, 4, 0xB0, 0, 0x30, 1, 8});
        }
    }
    constexpr unsigned retryFrames = 60, staleFrames = 6;
    // continuous input can arrive even if the status reply was lost
    if (silentFrames == 0 || (statusRetryFrames && --statusRetryFrames == 0)) {
        send({0x15, 0});
        statusRetryFrames = retryFrames;
    }
    if (silentFrames == 0) send({0x12, 4, 0x37});
    auto probeExtension = [&] {
        send({0x16, 4, 0xA4, 0, 0xF0, 1, 0x55});
        send({0x16, 4, 0xA4, 0, 0xFB, 1, 0});
        send({0x17, 4, 0xA4, 0, 0xFA, 0, 6});
        probeRetryFrames = retryFrames;
    };
    if (probeRetryFrames && --probeRetryFrames == 0) probeExtension();
    std::vector<uint8_t> report;
    for (size_t n = 0; n < 32 && device.PopInputReport(slot, report); ++n) {
        if (report.size() == 7 && report[0] == 0x20) {
            sample = {};
            statusRetryFrames = 0;
            extension = Extension::None;
            probeRetryFrames = 0;
            if (report[3] & 2) probeExtension();
            // plugging or unplugging an extension stops continuous reports
            send({0x12, 4, 0x37});
        } else if (probeRetryFrames && report.size() == 22 && report[0] == 0x21 && report[3] == 0x50 &&
                   report[4] == 0 && report[5] == 0xFA && report[7] == 0 && report[8] == 0xA4 && report[9] == 0x20) {
            probeRetryFrames = 0;
            if (report[6] == 0 && report[10] == 0 && report[11] == 0) extension = Extension::Nunchuk;
            if (report[6] <= 1 && report[10] == 1 && report[11] == 1) extension = Extension::Classic;
        } else if (report.size() == 22 && report[0] == 0x37) {
            // core buttons and motion remain valid while the extension id is pending
            silentFrames = 0;
            sample = ReadPhysical(report.data(), extension, mouse);
            sampleUntil = now + std::chrono::milliseconds(100);
        }
    }
    // a stalled frame can outlast the input deadline. keep the link while retrying.
    if (sample.connected && (silentFrames == staleFrames || now >= sampleUntil)) {
        sample.input = Wiimote::MapRemoteInput(sample.extension, [](const char*) { return 0.f; }, false, 0);
        sampleUntil = std::chrono::steady_clock::time_point::max();
    }
    if (++silentFrames >= retryFrames) {
        silentFrames = 0;
        sample = {};
    }
    return sample;
}

// byte 0 is pad presence/rumble, 1 is remote kind, 2..11 are the guest pad fields.
// remote buttons, accel, pointer, extension, classic analog, motion and measured accel flag follow.
// all multi-byte fields are big endian. absent devices and reserved bytes are zero.
constexpr uint8_t kPad = 1, kRumble = 2;
constexpr uint16_t kPadButtons = 0x1F7F;
constexpr size_t kMotion = 41;
constexpr size_t kMeasuredAccel = kMotion + 7 * sizeof(float);
constexpr size_t kEnd = kMeasuredAccel + 1;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559 && kEnd <= InputPacket{}.size());

InputPacket Encode(const Pad& pad, const Remote& remote) {
    InputPacket packet{};
    auto* out = packet.data();
    if (pad.status[10] == 0) {
        out[0] = kPad | (pad.rumble ? kRumble : 0);
        std::copy_n(pad.status.begin(), 10, out + 2);
        BigEndian::Write16(out + 2, BigEndian::Read16(out + 2) & kPadButtons);
    }
    if (!remote.connected) return packet;
    out[1] = remote.extension == Extension::Classic ? 3 : remote.extension == Extension::Nunchuk ? 2 : 1;
    const auto& input = remote.input;
    BigEndian::Write16(out + 12, input.buttons);
    for (size_t i = 0; i < 3; ++i) BigEndian::Write16(out + 14 + 2*i, input.accel[i]);
    BigEndian::Write16(out + 20, static_cast<uint16_t>(input.pointer.x));
    BigEndian::Write16(out + 22, static_cast<uint16_t>(input.pointer.y));
    std::copy(input.extension.begin(), input.extension.end(), out + 24);
    std::copy(input.classicAnalog.begin(), input.classicAnalog.end(), out + 30);
    std::copy(input.classicSticks8.begin(), input.classicSticks8.end(), out + 37);
    if (remote.measuredAccel) {
        out[kMeasuredAccel] = 1;
        return packet;
    }
    const auto& m = input.motion;
    size_t offset = kMotion;
    for (float v : {m.roll, m.pitch, m.swingLeft, m.swingUp, m.force[0], m.force[1], m.force[2]})
        BigEndian::AppendFloat32(out, offset, v);
    return packet;
}

struct Player {
    Pad pad;
    Remote remote;
};

Player Decode(const InputPacket& packet) {
    Player player;
    const auto* in = packet.data();
    auto zero = [&](size_t first, size_t end) {
        return std::all_of(in + first, in + end, [](uint8_t v) { return !v; });
    };
    if (!zero(kEnd, packet.size()) || in[1] > 3) return {};
    if (in[0] == kPad || in[0] == (kPad | kRumble)) {
        if (BigEndian::Read16(in + 2) & ~kPadButtons) return {};
        player.pad.status = {};
        std::copy_n(in + 2, 10, player.pad.status.begin());
        player.pad.rumble = (in[0] & kRumble) != 0;
    } else if (in[0] || !zero(2, 12)) return {};
    if (!in[1]) return zero(12, kEnd) ? player : Player{};

    auto& remote = player.remote;
    remote.connected = true;
    remote.extension = in[1] == 3 ? Extension::Classic : in[1] == 2 ? Extension::Nunchuk : Extension::None;
    auto& input = remote.input;
    input.buttons = BigEndian::Read16(in + 12);
    if (input.buttons & ~Wiimote::kButtonMask) return {};
    for (size_t i = 0; i < 3; ++i) {
        input.accel[i] = BigEndian::Read16(in + 14 + 2*i);
        if (input.accel[i] > 1023) return {};
    }
    const auto x = BigEndian::Read16(in + 20), y = BigEndian::Read16(in + 22);
    if (x != 0xffff || y != 0xffff) {
        if (x >= 1024 || y >= 768) return {};
        input.pointer = {static_cast<int16_t>(x), static_cast<int16_t>(y)};
    }
    if (remote.extension == Extension::None && !zero(24, 30)) return {};
    if (remote.extension != Extension::Classic && !zero(30, kMotion)) return {};
    std::copy_n(in + 24, 6, input.extension.begin());
    std::copy_n(in + 30, 7, input.classicAnalog.begin());
    std::copy_n(in + 37, 4, input.classicSticks8.begin());

    if (in[kMeasuredAccel]) {
        if (in[kMeasuredAccel] != 1 || !zero(kMotion, kMeasuredAccel)) return {};
        remote.measuredAccel = true;
        return player;
    }
    auto& m = input.motion;
    size_t offset = kMotion;
    for (auto* v : {&m.roll, &m.pitch, &m.swingLeft, &m.swingUp, &m.force[0], &m.force[1], &m.force[2]}) {
        // bound the ieee bits before loading even a signaling nan
        const float limit = offset < kMotion + 8 ? 2.f : offset < kMotion + 16 ? 1.f : 80.f;
        if ((BigEndian::Read32(in + offset) & 0x7fffffffu) > std::bit_cast<uint32_t>(limit)) return {};
        *v = BigEndian::ReadFloat32(in + offset);
        offset += 4;
    }
    return player;
}

// all guest bluetooth callbacks and input publication run on the guest thread.
// only capture and local feedback cross into the host device backends.
struct Slot {
    Pad pad;
    Remote remote;
    Wiimote::VirtualRemote protocol;
    Bluetooth::LinkState link = Bluetooth::LinkState::Down;
    bool wake = false, asleep = false, relinking = false;

    bool Attached() const { return remote.connected && !asleep && !relinking; }

    RemoteInput Sample() const {
        auto input = remote.input;
        input.pointer = SensorBarPointer(input.pointer);
        return input;
    }

    void Apply(const Player& player) {
        pad = player.pad;
        const auto& next = player.remote;
        if (next.connected != remote.connected || next.extension != remote.extension) {
            // an extension swap needs a new handshake before sending its data
            relinking = link != Bluetooth::LinkState::Down;
            if (!relinking) protocol.Reset(next.extension);
            asleep = false;
            wake = next.connected;
        } else if (asleep && Wiimote::AnyButtonDown(next.input, next.extension) &&
                   !Wiimote::AnyButtonDown(remote.input, remote.extension)) {
            asleep = false;
            wake = true;
        }
        remote = next;
    }
};

class InputHost final : public Bluetooth::RemoteHost {
public:
    std::array<Slot, Bluetooth::kRemoteSlots> slots;
    unsigned local = Bluetooth::kRemoteSlots;

    bool IsAttached(size_t slot) const override {
        return slot < slots.size() && slots[slot].Attached();
    }

    bool ConsumeWake(size_t slot) override {
        return IsAttached(slot) && std::exchange(slots[slot].wake, false);
    }

    bool PopInputReport(size_t slot, std::vector<uint8_t>& report) override {
        if (!IsAttached(slot)) return false;
        auto& s = slots[slot];
        if (s.link != Bluetooth::LinkState::Ready) return false;
        const auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(Clock::Now().time_since_epoch()).count();
        return s.protocol.Pop(report, s.Sample(), nowUs, s.remote.measuredAccel);
    }

    void SendOutputReport(size_t slot, const uint8_t* report, size_t size) override {
        if (!IsAttached(slot) || !report || size < 2 || size > 22) return;
        auto& s = slots[slot];
        if (s.link != Bluetooth::LinkState::Ready) return;
        s.protocol.Output(report, size, s.Sample());
        const auto sound = s.protocol.TakeSound();
        if (slot == local) LocalOutput((report[1] & 1) != 0, sound);
    }

    void OnLinkStateChanged(size_t slot, Bluetooth::LinkState state) override {
        if (slot >= slots.size()) return;
        auto& s = slots[slot];
        s.link = state;
        if (state == Bluetooth::LinkState::Down) {
            if (slot == local) LocalOutput(false, {});
            s.protocol.Reset(s.remote.extension);
            s.relinking = false;
            s.wake = s.Attached();
        }
    }

    void OnSniffInterval(size_t slot, uint16_t interval) override {
        if (slot < slots.size()) slots[slot].protocol.SetSniffInterval(interval);
    }

    void OnGuestDisconnect(size_t slot) override {
        if (slot >= slots.size()) return;
        slots[slot].asleep = true;
        slots[slot].wake = false;
    }

    void OnGuestInquiry(bool active) override { LocalInquiry(active); }
    const char* DeviceName(size_t) const override { return "Nintendo RVL-CNT-01"; }
};

InputHost& Host() {
    static InputHost host;
    return host;
}

Bluetooth::RemoteHost& ReplayHost() { return Host(); }
const Pad& PadForSlot(size_t slot) { return Host().slots.at(slot).pad; }

} // namespace InputDetail

InputPacket CaptureInput() {
    const auto pad = InputDetail::CapturePad();
    return InputDetail::Encode(pad, InputDetail::CaptureRemote());
}

void ApplyInputs(const std::array<InputPacket, 4>& inputs, unsigned localSlot, uint64_t /*frame*/) {
    auto& host = InputDetail::Host();
    host.local = localSlot;
    for (size_t slot = 0; slot < inputs.size(); ++slot) host.slots[slot].Apply(InputDetail::Decode(inputs[slot]));
}

} // namespace Netplay
