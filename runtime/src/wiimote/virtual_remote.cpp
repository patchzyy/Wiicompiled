#include "virtual_remote.h"
#include "physical_remotes.h"

#include <algorithm>
#include <initializer_list>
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
}

void VirtualRemote::Reset(Extension extension) {
    using namespace VirtualDetail;
    // a reconnect resets the protocol but keeps the remote's eeprom
    const auto eeprom = m_eeprom;
    *this = {};
    m_eeprom = eeprom;
    if (extension == Extension::None) return;

    m_status = kAttached;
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
        break;
    case 0x13:
    case 0x14: {
        const uint8_t bit = data[0] == 0x13 ? kCamera : kSpeaker;
        if (flags & 4) m_status |= bit;
        else m_status &= ~bit;
        break;
    }
    case 0x15:
        m_replies.push_back({0x20, hi, lo, m_status, 0, 0, 0xC0});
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
    case 0x19:
    case 0x1A:
        break;
    default:
        return;
    }
    if (flags & 2) m_replies.push_back({0x22, hi, lo, data[0], 0});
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
        case 0xA4: if (m_status & kAttached) memory = m_extension; break;
        case 0xB0: if (m_status & kCamera) memory = m_camera; break;
        }
    }
    if (!error && offset >= memory.size()) error = 7;
    const bool extension = memory.data() == m_extension.data();
    if (write) {
        if (!error && offset + length > memory.size()) error = 7;
        if (!error) {
            std::copy_n(data + 6, length, memory.data() + offset);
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

void VirtualRemote::Format(std::vector<uint8_t>& report, const RemoteInput& input) {
    using namespace VirtualDetail;
    const uint8_t mode = m_mode;
    const uint8_t hi = static_cast<uint8_t>((input.buttons & kButtonMask) >> 8);
    const uint8_t lo = static_cast<uint8_t>(input.buttons & kButtonMask);
    report.assign({mode, hi, lo});
    if (mode == 0x3E || mode == 0x3F) {
        const bool second = mode == 0x3F;
        const auto axis = input.accel[second ? 1 : 0];
        const int z = input.accel[2] >> (second ? 2 : 6);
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
        report[1] |= (input.accel[0] & 3) << 5;
        report[2] |= ((input.accel[1] & 2) << 4) | ((input.accel[2] & 2) << 5);
        for (auto axis : input.accel) report.push_back(static_cast<uint8_t>(axis >> 2));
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
        std::copy_n(m_extension.data(), report.size() - offset, out);
        if (m_extension[0xF0] == 0xAA && m_tables) m_tables->Encrypt(out, 0, report.size() - offset);
    }
}

bool VirtualRemote::Pop(std::vector<uint8_t>& report, const RemoteInput& input, uint64_t nowUs) {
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
    if (nowUs < m_nextUs) return false;
    m_nextUs = nowUs + m_intervalUs;
    if (m_changes.PopPending(report)) return true;
    UpdateInput(input);
    Format(report, input);
    if (m_continuous) return true;
    if (report[0] == 0x3E || report[0] == 0x3F) {
        std::vector<uint8_t> second;
        Format(second, input);
        return m_changes.Accept(report, second);
    }
    return m_changes.Accept(report);
}

} // namespace Wiimote
