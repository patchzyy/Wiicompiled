#include "virtual_remote.h"
#include "physical_remotes.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <numbers>
#include <numeric>
#include <span>
#include <utility>

namespace Wiimote {
namespace VirtualDetail {

constexpr uint8_t kAttached = 0x02;
constexpr uint8_t kSpeaker = 0x04;
constexpr uint8_t kCamera = 0x08;
constexpr uint8_t kCameraData = 0x37;
constexpr uint8_t kBasic = 1, kExtended = 3, kFull = 5;

// wpad checks the sum and falls back to the second copy.
void Calibration(uint8_t* dst, std::initializer_list<uint8_t> data, bool extension = false) {
    auto* checksum = std::copy(data.begin(), data.end(), dst);
    *checksum = static_cast<uint8_t>(std::accumulate(data.begin(), data.end(), 0x55));
    if (extension) checksum[1] = static_cast<uint8_t>(*checksum + 0x55);
    const size_t size = data.size() + (extension ? 2 : 1);
    std::copy_n(dst, size, dst + size);
}

void BasicIr(uint8_t* out, const uint8_t* ir) {
    for (int pair = 0; pair < 2; ++pair, out += 5, ir += 6) {
        out[0] = ir[0];
        out[1] = ir[1];
        out[2] = static_cast<uint8_t>((ir[2] & 0xF0) | (ir[5] >> 4));
        out[3] = ir[3];
        out[4] = ir[4];
    }
}

// full reports include a bounding box in the camera's 128 x 96 pixel grid.
void FullIr(uint8_t* out, const uint8_t* ir) {
    if (ir[2] == 0xFF) return;
    std::copy_n(ir, 3, out);
    const int x = (ir[0] | ((ir[2] & 0x30) << 4)) >> 3;
    const int y = (ir[1] | ((ir[2] & 0xC0) << 2)) >> 3;
    const int radius = (ir[2] & 15) / 2;
    out[3] = static_cast<uint8_t>(std::max(0, x - radius));
    out[4] = static_cast<uint8_t>(std::max(0, y - radius));
    out[5] = static_cast<uint8_t>(std::min(127, x + radius));
    out[6] = static_cast<uint8_t>(std::min(95, y + radius));
    out[7] = 0;
    out[8] = (ir[2] & 15) * 17;
}

bool ValidMode(uint8_t mode) {
    return (mode >= 0x30 && mode <= 0x37) || (mode >= 0x3D && mode <= 0x3F);
}

bool HasIr(uint8_t mode) {
    return mode == 0x33 || mode == 0x36 || mode == 0x37 || mode == 0x3E || mode == 0x3F;
}

void EncodeIr(std::array<uint8_t, 256>& camera, bool enabled, IrPointer pointer) {
    auto* data = camera.data() + kCameraData;
    std::fill_n(data, 36, 0xFF);
    if (!enabled || camera[0x30] != 0x08 || pointer.x < 0) return;
    std::array<uint8_t, 12> dots;
    dots.fill(0xFF);
    for (int i = 0; i < 2; ++i) {
        const int light = pointer.x + (i ? 84 : -84);
        if (light < 0 || light >= 1024 || pointer.y < 0 || pointer.y >= 768) continue;
        dots[i*3] = static_cast<uint8_t>(light);
        dots[i*3+1] = static_cast<uint8_t>(pointer.y);
        dots[i*3+2] = static_cast<uint8_t>(((pointer.y >> 8) << 6) | ((light >> 8) << 4) | 3);
    }
    // the camera chooses the format, the report id selects a slice
    switch (camera[0x33]) {
    case kBasic: BasicIr(data, dots.data()); break;
    case kExtended: std::copy(dots.begin(), dots.end(), data); break;
    case kFull:
        FullIr(data, dots.data());
        FullIr(data + 9, dots.data() + 3);
        break;
    }
}

void CopyIr(std::vector<uint8_t>& report, const uint8_t* data) {
    switch (report[0]) {
    case 0x33:
        std::copy_n(data, 12, report.begin() + 6);
        break;
    case 0x36:
    case 0x37:
        std::copy_n(data, 10, report.begin() + (report[0] == 0x36 ? 3 : 6));
        break;
    case 0x3E:
    case 0x3F:
        std::copy_n(data + (report[0] == 0x3F ? 18 : 0), 18, report.begin() + 4);
        break;
    }
}

constexpr bool IsMotionMode(uint8_t mode) { return mode == 4 || mode == 5 || mode == 7; }

// zero, scale and range of the fast then the slow gyro, with a crc32 over both blocks
constexpr std::array<uint8_t, 32> kMotionCalibration{
    0x7C, 0xB0, 0x7C, 0xB0, 0x7C, 0xB0, 0x34, 0x12, 0xCB, 0xEE, 0x34, 0x12, 0xC8, 0x00, 0xF9, 0x20,
    0x7C, 0xB0, 0x7C, 0xB0, 0x7C, 0xB0, 0x36, 0xB0, 0xC9, 0x50, 0x36, 0xB0, 0x2D, 0x00, 0x5F, 0xC3};
constexpr int kGyroZero = 8192, kGyroLimit = 8000;
constexpr float kDegree = std::numbers::pi_v<float> / 180;
constexpr float kSlowLimit = 400 * kDegree;
constexpr float kSlowCounts = 5400 / (270 * kDegree), kFastCounts = 5333 / (1200 * kDegree);

// answers to a challenge of four: its root, and its root times the root of the public v
constexpr std::array<uint8_t, 64> kChallengeRoot{2};
constexpr std::array<uint8_t, 64> kChallengeProduct{
    0x40, 0x2D, 0x73, 0x76, 0xAE, 0xB7, 0x12, 0x17, 0x0A, 0x2B, 0xDD, 0x10, 0x9D, 0x0B, 0xBC, 0xC7,
    0xD1, 0x15, 0x1F, 0xE0, 0x3D, 0x44, 0x25, 0x2A, 0xCC, 0x09, 0x9B, 0x74, 0x69, 0xC8, 0x9F, 0x1F,
    0xBF, 0x9E, 0xB7, 0x68, 0xEF, 0xDD, 0x4A, 0xB4, 0xCC, 0xAC, 0x87, 0xBF, 0x5B, 0x08, 0x54, 0x7E,
    0x42, 0x0B, 0x76, 0x93, 0x57, 0xDB, 0x93, 0xF1, 0xF2, 0xFD, 0x85, 0x20, 0xE6, 0x44, 0x47, 0x55};
constexpr uint8_t kChallenge = 0x50, kProgress = 0xF7;
constexpr uint8_t kPreparing = 0x02, kChallengeReady = 0x0E, kAnswering = 0x14, kAnswerReady = 0x1A;

Attitude operator*(const Attitude& a, const Attitude& b) {
    return {a.w*b.w - a.x*b.x - a.y*b.y - a.z*b.z, a.w*b.x + a.x*b.w + a.y*b.z - a.z*b.y,
            a.w*b.y - a.x*b.z + a.y*b.w + a.z*b.x, a.w*b.z + a.x*b.y - a.y*b.x + a.z*b.w};
}

// turning the remote moves the player's axes the other way in its view
Attitude Turn(float x, float y, float z) {
    const float angle = std::hypot(x, y, z);
    if (angle == 0) return {};
    const float scale = -std::sin(angle / 2) / angle;
    return {std::cos(angle / 2), x * scale, y * scale, z * scale};
}

Attitude Aim(const RemoteMotion& motion, float swingLeft, float swingUp, IrPointer aim) {
    // the camera sees 42 degrees across its 1024 columns
    constexpr float kColumn = 42 * kDegree / 1024;
    constexpr float kSwingTurn = 60 * kDegree;
    const float pitch = motion.pitch + (aim.y - 384) * kColumn;
    const float left = kSwingTurn * swingLeft, up = kSwingTurn * swingUp;
    // a swing sweeps the tip toward its direction, wherever the tip points
    return Turn(0, -motion.roll, 0) * Turn(pitch, 0, 0) *
        Turn(-std::cos(pitch) * up, -std::sin(pitch) * left, std::cos(pitch) * left) *
        Turn(0, 0, (aim.x - 512) * kColumn);
}

} // namespace VirtualDetail

IrPointer IrPointer::FromSurface(float x, float y, uint32_t width, uint32_t height, float aspect) {
    if (!width || !height || !(aspect > 0)) return {};
    // match aurora's pixel rounding and centered presentation, including odd-sized borders
    auto fit = [](double pixels, uint32_t limit) {
        return static_cast<uint32_t>(std::clamp(std::round(pixels), 1., static_cast<double>(limit)));
    };
    const auto h = fit(static_cast<double>(width) / aspect, height);
    const auto w = h == height ? fit(static_cast<double>(height) * aspect, width) : width;
    x -= (width - w) / 2;
    y -= (height - h) / 2;
    if (!(x >= 0 && x < w && y >= 0 && y < h)) return {};
    return FromScreen(2 * x / w - 1, 2 * y / h - 1);
}

bool ReportChanges::Accept(const std::vector<uint8_t>& first, const std::vector<uint8_t>& second) {
    if (first == m_last && second == m_lastSecond) return false;
    m_last = first;
    m_lastSecond = second;
    m_pending = !second.empty();
    return true;
}

bool ReportChanges::PopPending(std::vector<uint8_t>& report) {
    if (!m_pending) return false;
    m_pending = false;
    report = m_lastSecond;
    return true;
}

void MouseIrReports::ObserveOutput(const uint8_t* data, size_t size) {
    if (size < 2) return;
    if (data[0] == 0x13) m_cameraEnabled = (data[1] & 4) != 0;
    if (!m_cameraEnabled || data[0] != 0x16 || size < 7) return;
    const auto space = data[1] & 0x0C;
    if ((space != 4 && space != 8) || (data[2] & 0xFE) != 0xB0) return;
    const size_t length = data[5];
    if (length > 16 || length > size - 6 || data[4] + length > m_camera.size()) return;
    std::copy_n(data + 6, length, m_camera.begin() + data[4]);
}

uint8_t MouseIrReports::ReportFlags(uint8_t mode, uint8_t flags) {
    if (!VirtualDetail::ValidMode(mode)) return flags;
    // a stationary remote can't detect mouse movement. request a stream, then filter it for the game.
    m_first.clear();
    m_changes = {};
    m_changesOnly = VirtualDetail::HasIr(mode) && !(flags & 4);
    return m_changesOnly ? flags | 4 : flags;
}

bool MouseIrReports::Apply(std::vector<uint8_t>& report, IrPointer pointer) {
    using namespace VirtualDetail;
    if (report.empty() || !HasIr(report[0]) || report.size() < (report[0] == 0x33 ? 18 : 22))
        return true;
    EncodeIr(m_camera, m_cameraEnabled, pointer);
    CopyIr(report, m_camera.data() + kCameraData);
    if (!m_changesOnly) return true;
    if (report[0] == 0x3E || report[0] == 0x3F) {
        // either half can change. publish the pair together, including the unchanged half.
        if (m_first.empty() || m_first[0] == report[0]) {
            m_first = report;
            return false;
        }
        const bool changed = m_changes.Accept(m_first, report);
        report.swap(m_first);
        m_first.clear();
        return changed;
    }
    return m_changes.Accept(report);
}

VirtualRemote::VirtualRemote() {
    using namespace VirtualDetail;
    Calibration(m_eeprom.data(), {127, 93, 0x03, 128, 93, 128, 162, 0xB8, 127, 162});
    Calibration(m_eeprom.data() + 0x16, {128, 128, 128, 0, 154, 154, 154, 0, 0});
    m_motionPlus.fill(0xFF);
    std::copy(kMotionCalibration.begin(), kMotionCalibration.end(), m_motionPlus.begin() + 0x20);
    std::copy_n(std::array<uint8_t, 6>{0, 0, 0xA6, 0x20, 0, 5}.begin(), 6, m_motionPlus.begin() + 0xFA);
}

void VirtualRemote::Reset(Extension extension) {
    using namespace VirtualDetail;
    // a reconnect resets the protocol but keeps the remote's eeprom
    const auto eeprom = m_eeprom;
    *this = {};
    m_eeprom = eeprom;
    if (extension == Extension::None) return;

    m_status = kAttached;
    m_plugged = true;
    m_extension[0xFC] = 0xA4;
    m_extension[0xFD] = 0x20;
    auto* cal = m_extension.data() + 0x20;
    const auto radius = extension == Extension::Nunchuk ? kNunchukStickRadius : kClassicStickRadius;
    const uint8_t high = 128 + radius, low = 128 - radius;
    if (extension == Extension::Nunchuk) {
        Calibration(cal, {128, 128, 128, 0, kNunchukOneG, kNunchukOneG, kNunchukOneG, 0,
                          high, low, 128, high, low, 128}, true);
    } else {
        m_extension[0xFE] = m_extension[0xFF] = 1;
        Calibration(cal, {high, low, 128, high, low, 128, high, low, 128, high, low, 128, 0, 0}, true);
    }
}

void VirtualRemote::SetSniffInterval(uint16_t slots) {
    // wud requests eight 625 us slots for 200 hz input
    const auto interval = slots ? std::max(5'000u, slots * 625u) : kActiveIntervalUs;
    if (m_nextUs) m_nextUs = m_nextUs - m_intervalUs + interval;
    m_intervalUs = interval;
}

void VirtualRemote::UpdateInput(const RemoteInput& input) {
    using namespace VirtualDetail;
    const auto format = m_extension[0xFE];
    if (m_extension[0xFF] == 1 && (format == 2 || format == 3)) {
        auto next = format == 2
            ? std::copy_n(input.classicAnalog.begin(), 5, m_extension.begin())
            : std::copy(input.classicSticks8.begin(), input.classicSticks8.end(), m_extension.begin());
        next = std::copy_n(input.classicAnalog.begin() + 5, 2, next);
        next = std::copy_n(input.extension.begin() + 4, 2, next);
        std::fill(next, m_extension.begin() + 9, 0);
    } else {
        std::copy(input.extension.begin(), input.extension.end(), m_extension.begin());
        std::fill(m_extension.begin() + 6, m_extension.begin() + 9, 0);
    }
    EncodeIr(m_camera, (m_status & kCamera) != 0, input.pointer);
}

void VirtualRemote::Output(const uint8_t* data, size_t size, const RemoteInput& input) {
    using namespace VirtualDetail;
    if (size < 2) return;
    const uint8_t hi = static_cast<uint8_t>((input.buttons & kButtonMask) >> 8);
    const uint8_t lo = static_cast<uint8_t>(input.buttons & kButtonMask);
    const uint8_t flags = data[1];
    switch (data[0]) {
    case 0x11:
        m_status = (m_status & 0x0F) | (flags & 0xF0);
        break;
    case 0x12:
        if (size < 3 || !ValidMode(data[2])) return;
        m_mode = data[2];
        m_continuous = (flags & 4) != 0;
        if (!m_pendingRead) m_nextUs = 0;
        m_changes = {};
        m_reporting = true;
        break;
    case 0x13:
    case 0x14: {
        const uint8_t bit = data[0] == 0x13 ? kCamera : kSpeaker;
        if (flags & 4) m_status |= bit;
        else m_status &= ~bit;
        if (bit == kSpeaker) m_decoder = {};
        break;
    }
    case 0x15:
        PushStatus(hi, lo);
        return;
    case 0x16:
    case 0x17:
        if (size < 7) return;
        if (data[0] == 0x17) {
            if (m_pendingRead) {
                m_replies.push_back({0x22, hi, lo, 0x17, 4});
                return;
            }
            UpdateInput(input);
        }
        Memory(data, size, hi, lo);
        return;
    case 0x18:
        Speaker(data, size);
        return;
    case 0x19:
        m_speakerMuted = (flags & 4) != 0;
        break;
    case 0x1A:
        break;
    default:
        return;
    }
    if (flags & 2) m_replies.push_back({0x22, hi, lo, data[0], 0});
}

int VirtualRemote::SoundDecoder::Next(int code) {
    static constexpr std::array<int, 8> scale{230, 230, 230, 230, 307, 409, 512, 614};
    const int change = step * (2 * (code & 7) + 1) / 8;
    sample = std::clamp(sample + (code & 8 ? -change : change), -32768, 32767);
    step = std::clamp(step * scale[code & 7] >> 8, 127, 24576);
    return sample;
}

void VirtualRemote::Speaker(const uint8_t* data, size_t size) {
    // the sdk only ever sends 4-bit adpcm, which is format zero
    if (!(m_status & VirtualDetail::kSpeaker) || m_speakerMuted || m_speaker[2] != 0) return;
    const int volume = std::min<int>(m_speaker[5], 127);
    for (const uint8_t codes : std::span(data + 2, std::min<size_t>(data[1] >> 3, size - 2))) {
        for (const int code : {codes >> 4, codes & 15})
            m_sound.push_back(static_cast<int16_t>(m_decoder.Next(code) * volume / 127));
    }
}

void VirtualRemote::Memory(const uint8_t* data, size_t size, uint8_t hi, uint8_t lo) {
    using namespace VirtualDetail;
    const bool write = data[0] == 0x16;
    const size_t length = write ? data[5] : (data[5] << 8) | data[6];
    if (!length || (write && (length > 16 || length > size - 6))) return;
    const uint8_t space = data[1] & 0x0C;
    const uint16_t address = (data[3] << 8) | data[4];
    const size_t offset = space ? data[4] : address;
    std::span<uint8_t> memory;
    uint8_t error = 0;
    if (space == 0) {
        memory = m_eeprom;
        if (offset + length > memory.size()) error = 8;
    } else if (space == 0x0C) {
        error = 6;
    } else {
        switch (data[2] & 0xFE) {
        case 0xA0: error = 8; break;
        case 0xA2: memory = m_speaker; break;
        case 0xA4:
            if (m_switching) break;
            if (m_motionMode) memory = m_motionPlus;
            else if (m_plugged) memory = m_extension;
            break;
        case 0xA6: if (!m_switching && !m_motionMode) memory = m_motionPlus; break;
        case 0xB0: if (m_status & kCamera) memory = m_camera; break;
        }
    }
    if (!error && offset >= memory.size()) error = 7;
    const bool extension = memory.data() == m_extension.data();
    if (write) {
        if (!error && offset + length > memory.size()) error = 7;
        if (!error && memory.data() == m_motionPlus.data()) {
            for (size_t i = 0; i < length; ++i) WriteMotionPlus(static_cast<uint8_t>(offset + i), data[6 + i]);
        } else if (!error) {
            std::copy_n(data + 6, length, memory.data() + offset);
            if (memory.data() == m_speaker.data()) m_decoder = {};
            if (extension && offset < 0x50 && offset + length > 0x40) {
                std::array<uint8_t, 16> key;
                std::copy_n(memory.data() + 0x40, key.size(), key.begin());
                m_tables = ExtCrypto::FromKey(key);
            }
        }
        m_replies.push_back({0x22, hi, lo, 0x16, error});
        return;
    }
    auto& reply = m_replies.emplace_back(22, 0);
    reply[0] = 0x21;
    reply[1] = hi;
    reply[2] = lo;
    reply[4] = data[3];
    reply[5] = data[4];
    const size_t count = std::min<size_t>(16, length);
    if (!error) {
        // a short i2c read keeps the bytes returned before the nack
        const auto received = std::min(count, memory.size() - offset);
        std::copy_n(memory.data() + offset, received, reply.data() + 6);
        if (extension && m_extension[0xF0] == 0xAA && m_tables)
            m_tables->Encrypt(reply.data() + 6, static_cast<uint32_t>(offset), count);
        if (received < count) error = 7;
    }
    if (error) {
        reply[3] = 0xF0 | error;
        return;
    }
    reply[3] = static_cast<uint8_t>((count - 1) << 4);
    if (length > count) {
        // keep the next request in wire order so each chunk samples the live registers
        const auto next = address + count;
        const auto remaining = length - count;
        m_pendingRead = std::array<uint8_t, 7>{
            0x17, data[1], data[2], static_cast<uint8_t>(next >> 8), static_cast<uint8_t>(next),
            static_cast<uint8_t>(remaining >> 8), static_cast<uint8_t>(remaining)};
    }
}

void VirtualRemote::PushStatus(uint8_t hi, uint8_t lo) {
    m_replies.push_back({0x20, hi, lo, m_status, 0, 0, 0xC0});
}

void VirtualRemote::SwitchMotionPlus(uint8_t mode) {
    // the status reports drop the game's queued commands, so give it no input to act on until then
    m_nextMotionMode = mode;
    m_switching = true;
    m_switchUs = m_nowUs + 10'000;
    m_reporting = false;
}

void VirtualRemote::WriteMotionPlus(uint8_t reg, uint8_t value) {
    using namespace VirtualDetail;
    if (m_switching) return;
    if (!m_motionMode) {
        if (reg == 0xFE && IsMotionMode(value)) SwitchMotionPlus(value);
    } else if (reg == 0xFE && IsMotionMode(value)) {
        m_motionMode = m_motionPlus[0xFE] = value;
    } else if (reg == 0xFE || reg == 0xF0) {
        SwitchMotionPlus(0);
    } else if (reg == 0xF1 && m_motionPlus[kProgress] >= kChallengeReady) {
        m_motionPlus[0xF1] = value;
        m_motionPlus[kProgress] = kAnswering;
        m_challengeUs = m_nowUs + (value ? 1'200'000 : 30'000);
    }
}

void VirtualRemote::AdvanceMotionPlus(const RemoteInput& input, uint64_t nowUs) {
    using namespace VirtualDetail;
    m_nowUs = nowUs;
    auto& progress = m_motionPlus[kProgress];
    if (m_motionMode && nowUs >= m_challengeUs && (progress == kPreparing || progress == kAnswering)) {
        auto* value = m_motionPlus.data() + kChallenge;
        if (progress == kPreparing) {
            std::fill_n(value, 64, 0);
            value[0] = 4;
            progress = kChallengeReady;
        } else {
            const auto& answer = m_motionPlus[0xF1] ? kChallengeProduct : kChallengeRoot;
            std::copy(answer.begin(), answer.end(), value);
            progress = kAnswerReady;
        }
    }
    if (!m_switching || nowUs < m_switchUs) return;

    m_switching = false;
    m_motionMode = m_nextMotionMode;
    auto plug = [&](bool attached) {
        if (attached == ((m_status & kAttached) != 0)) return;
        m_status ^= kAttached;
        PushStatus(static_cast<uint8_t>((input.buttons & kButtonMask) >> 8),
                   static_cast<uint8_t>(input.buttons & kButtonMask));
        // the game has to pick a report again after an extension change
        m_reporting = false;
    };
    plug(false);
    // the extension restarts without encryption and in its first format
    m_extension[0xF0] = 0x55;
    m_extension[0xFE] = m_extension[0xFF];
    auto* data = m_motionPlus.data();
    data[0xFC] = m_motionMode ? 0xA4 : 0xA6;
    data[0xFE] = m_motionMode;
    if (m_motionMode) {
        std::fill_n(data + 0xF0, 10, 0);
        progress = kPreparing;
        m_challengeUs = nowUs + 1'500'000;
        if (m_plugged) {
            std::copy_n(m_extension.begin() + 0x20, 16, data + 0x40);
            data[0xF6] = m_extension[0xFE];
            data[0xF8] = m_extension[0xFA];
            data[0xF9] = m_extension[0xFF];
        }
        m_attitude.reset();
        m_rate = {};
        m_gyroFrame = false;
    }
    plug(m_motionMode || m_plugged);
}

void VirtualRemote::FollowMotion(const RemoteInput& input, bool measuredAccel) {
    using namespace VirtualDetail;
    const float seconds = m_intervalUs * 1e-6f;
    const bool alternate = m_plugged && m_motionMode != 4;
    m_gyroFrame = !alternate || !m_gyroFrame;
    if (input.pointer.x >= 0) m_aim = input.pointer;

    // swing out at once, then ease back so the return isn't a second swing
    auto swing = [&](float& turned, float target) {
        const float back = std::abs(turned) - 3 * seconds;
        const bool easing = turned * target >= 0 && std::abs(target) < back;
        turned = easing ? std::copysign(back, turned) : target;
    };
    swing(m_swingLeft, input.motion.swingLeft);
    swing(m_swingUp, input.motion.swingUp);
    const auto target = Aim(input.motion, m_swingLeft, m_swingUp, m_aim);
    if (!m_attitude) m_attitude = target;

    auto& now = *m_attitude;
    if (m_gyroFrame) {
        // report whole counts and follow only what was reported, so the game's sum never drifts
        auto left = target * Attitude{now.w, -now.x, -now.y, -now.z};
        const float sine = std::hypot(left.x, left.y, left.z);
        const float angle = 2 * std::atan2(sine, std::abs(left.w));
        const float scale = sine > 0 ? std::copysign(angle / sine, -left.w) / 0.05f : 0.f;
        const std::array error{left.x * scale, left.y * scale, left.z * scale};
        auto* data = m_motionPlus.data();
        std::fill_n(data, 6, 0);
        // yaw, roll and pitch
        constexpr int kAxis[]{2, 1, 0};
        for (int i = 0; i < 3; ++i) {
            const float rate = error[kAxis[i]];
            const bool slow = std::abs(rate) <= kSlowLimit;
            const float counts = slow ? kSlowCounts : kFastCounts;
            const int value = static_cast<int>(std::clamp<long>(std::lround(rate * counts), -kGyroLimit, kGyroLimit));
            m_rate[kAxis[i]] = value / counts;
            const int raw = kGyroZero + value;
            data[i] = static_cast<uint8_t>(raw);
            data[3 + i] |= static_cast<uint8_t>((raw >> 8) << 2);
            if (slow) data[i == 1 ? 4 : 3] |= i == 2 ? 1 : 2;
        }
        data[4] |= m_plugged;
        data[5] |= 2;
    }
    now = Turn(m_rate[0] * seconds, m_rate[1] * seconds, m_rate[2] * seconds) * now;
    const float length = std::sqrt(now.w*now.w + now.x*now.x + now.y*now.y + now.z*now.z);
    now = {now.w / length, now.x / length, now.y / length, now.z / length};

    // a physical accelerometer already includes gravity, even when the gyro is virtual
    if (measuredAccel) {
        m_accel = input.accel;
        return;
    }

    // gravity follows the turn the game has seen
    const std::array up{2 * (now.x*now.z + now.w*now.y), 2 * (now.y*now.z - now.w*now.x),
                        1 - 2 * (now.x*now.x + now.y*now.y)};
    for (int i = 0; i < 3; ++i) m_accel[i] = AccelSample(input.motion.force[i] + kGravity * up[i]);
}

void VirtualRemote::MotionPlusData(uint8_t* out, const RemoteInput& input) const {
    if (m_gyroFrame) {
        std::copy_n(m_motionPlus.begin(), 6, out);
        return;
    }
    // passthrough gives up a few low bits to make room for the frame flags
    const auto& data = input.extension;
    std::copy(data.begin(), data.end(), out);
    out[4] = static_cast<uint8_t>((data[4] & 0xFE) | 1);
    if (m_motionMode == 5) {
        out[5] = static_cast<uint8_t>(((data[4] & 1) << 7) | ((data[5] & 0x80) >> 1) | (data[5] & 0x20) |
                                      ((data[5] & 8) << 1) | ((data[5] & 3) << 2));
    } else {
        out[0] = static_cast<uint8_t>((data[0] & 0xFE) | (data[5] & 1));
        out[1] = static_cast<uint8_t>((data[1] & 0xFE) | ((data[5] >> 1) & 1));
        out[5] = data[5] & 0xFC;
    }
}

void VirtualRemote::Format(std::vector<uint8_t>& report, const RemoteInput& input) {
    using namespace VirtualDetail;
    const uint8_t mode = m_mode;
    const auto& accel = m_motionMode ? m_accel : input.accel;
    const uint8_t hi = static_cast<uint8_t>((input.buttons & kButtonMask) >> 8);
    const uint8_t lo = static_cast<uint8_t>(input.buttons & kButtonMask);
    report.assign({mode, hi, lo});
    if (mode == 0x3E || mode == 0x3F) {
        const bool second = mode == 0x3F;
        const auto axis = accel[second ? 1 : 0];
        const int z = accel[2] >> (second ? 2 : 6);
        // wpad reads the ninth x or y bit above the two z bits
        report[1] |= ((axis & 2) << 6) | ((z & 3) << 5);
        report[2] |= (z & 12) << 3;
        report.push_back(static_cast<uint8_t>(axis >> 2));
        report.resize(22, 0xFF);
        CopyIr(report, m_camera.data() + kCameraData);
        m_mode ^= 1;
        return;
    }
    if (mode == 0x3D) report.resize(1);
    else if (mode & 1) {
        // core buttons carry two extra bits of x and one each of y and z
        report[1] |= (accel[0] & 3) << 5;
        report[2] |= ((accel[1] & 2) << 4) | ((accel[2] & 2) << 5);
        for (auto axis : accel) report.push_back(static_cast<uint8_t>(axis >> 2));
    }
    if (mode == 0x30 || mode == 0x31) return;
    if (HasIr(mode)) {
        report.resize(report.size() + (mode == 0x33 ? 12 : 10));
        CopyIr(report, m_camera.data() + kCameraData);
        if (mode == 0x33) return;
    }
    const size_t offset = report.size();
    report.resize(mode == 0x32 ? 11 : 22, 0xFF);
    if (m_status & kAttached) {
        auto* out = report.data() + offset;
        if (m_motionMode) {
            std::fill(report.begin() + offset, report.end(), 0);
            MotionPlusData(out, input);
            return;
        }
        std::copy_n(m_extension.data(), report.size() - offset, out);
        if (m_extension[0xF0] == 0xAA && m_tables) m_tables->Encrypt(out, 0, report.size() - offset);
    }
}

bool VirtualRemote::Pop(std::vector<uint8_t>& report, const RemoteInput& input, uint64_t nowUs, bool measuredAccel) {
    AdvanceMotionPlus(input, nowUs);
    if (m_replies.empty() && m_pendingRead && nowUs >= m_nextUs) {
        // the first chunk is immediate. each continuation takes one input slot.
        const auto next = *m_pendingRead;
        m_pendingRead.reset();
        Output(next.data(), next.size(), input);
        m_nextUs = nowUs + m_intervalUs;
    }
    if (!m_replies.empty()) {
        report = std::move(m_replies.front());
        m_replies.pop_front();
        return true;
    }
    if (!m_reporting || nowUs < m_nextUs) return false;
    m_nextUs = nowUs + m_intervalUs;
    if (m_changes.PopPending(report)) return true;
    UpdateInput(input);
    if (m_motionMode) FollowMotion(input, measuredAccel);
    Format(report, input);
    // a gyroscope never holds still, so its reports never stop
    if (m_continuous || m_motionMode) return true;
    if (report[0] == 0x3E || report[0] == 0x3F) {
        std::vector<uint8_t> second;
        Format(second, input);
        return m_changes.Accept(report, second);
    }
    return m_changes.Accept(report);
}

} // namespace Wiimote
