#pragma once

#include "remote_input.h"
#include "wiimote_ext_crypto.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <optional>
#include <utility>
#include <vector>

namespace Wiimote {

class ReportChanges {
public:
    ReportChanges() = default;
    ReportChanges(std::initializer_list<uint8_t> initial) : m_last(initial) {}
    bool Accept(const std::vector<uint8_t>& first, const std::vector<uint8_t>& second = {});
    bool PopPending(std::vector<uint8_t>& report);

private:
    std::vector<uint8_t> m_last, m_lastSecond;
    bool m_pending = false;
};

class MouseIrReports {
public:
    void ObserveOutput(const uint8_t* data, size_t size);
    uint8_t ReportFlags(uint8_t mode, uint8_t flags);
    bool Apply(std::vector<uint8_t>& report, IrPointer pointer);

    template<class Read>
    bool Pop(std::vector<uint8_t>& report, IrPointer pointer, Read read) {
        if (m_changes.PopPending(report)) return true;
        // drain up to one backend queue, even if the device keeps streaming
        for (size_t i = 0; i < 32 && read(report); ++i) {
            if (Apply(report, pointer)) return true;
        }
        return false;
    }

private:
    bool m_cameraEnabled = false;
    std::array<uint8_t, 256> m_camera{};
    bool m_changesOnly = false;
    std::vector<uint8_t> m_first;
    ReportChanges m_changes;
};

// a rotation from the player's axes to the remote's: left, toward the player and up
struct Attitude {
    float w = 1, x = 0, y = 0, z = 0;
};

class VirtualRemote {
public:
    VirtualRemote();
    void Reset(Extension extension);
    void SetSniffInterval(uint16_t slots);
    void Output(const uint8_t* data, size_t size, const RemoteInput& input);
    bool Pop(std::vector<uint8_t>& report, const RemoteInput& input, uint64_t nowUs, bool measuredAccel = false);
    // what the game played since the last call, 6 kHz mono
    std::vector<int16_t> TakeSound() { return std::exchange(m_sound, {}); }

private:
    void Speaker(const uint8_t* data, size_t size);
    void UpdateInput(const RemoteInput& input);
    void Memory(const uint8_t* data, size_t size, uint8_t hi, uint8_t lo);
    void Format(std::vector<uint8_t>& report, const RemoteInput& input);
    void PushStatus(uint8_t hi, uint8_t lo);
    void SwitchMotionPlus(uint8_t mode);
    void WriteMotionPlus(uint8_t reg, uint8_t value);
    void AdvanceMotionPlus(const RemoteInput& input, uint64_t nowUs);
    void FollowMotion(const RemoteInput& input, bool measuredAccel);
    void MotionPlusData(uint8_t* out, const RemoteInput& input) const;

    // yamaha adpcm
    struct SoundDecoder {
        int sample = 0, step = 127;
        int Next(int code);
    };

    bool m_speakerMuted = false;
    SoundDecoder m_decoder;
    std::vector<int16_t> m_sound;
    uint8_t m_status = 0;
    uint8_t m_mode = 0x30;
    bool m_continuous = false;
    static constexpr uint32_t kActiveIntervalUs = 10'000;
    uint32_t m_intervalUs = kActiveIntervalUs;
    uint64_t m_nextUs = 0;
    ReportChanges m_changes{0x30, 0, 0};
    std::deque<std::vector<uint8_t>> m_replies;
    std::optional<std::array<uint8_t, 7>> m_pendingRead;
    std::array<uint8_t, 0x1700> m_eeprom{};
    std::array<uint8_t, 256> m_speaker{}, m_camera{}, m_extension{};
    std::optional<ExtCrypto::Tables> m_tables;
    bool m_plugged = false;
    bool m_reporting = true;
    uint64_t m_nowUs = 0;

    // nothing answers on the extension bus while motionplus switches on or off
    bool m_switching = false;
    uint64_t m_switchUs = 0, m_challengeUs = 0;
    uint8_t m_motionMode = 0, m_nextMotionMode = 0; // zero while inactive
    std::array<uint8_t, 256> m_motionPlus{};
    bool m_gyroFrame = false;
    std::optional<Attitude> m_attitude;
    std::array<float, 3> m_rate{};
    std::array<uint16_t, 3> m_accel{};
    float m_swingLeft = 0, m_swingUp = 0;
    IrPointer m_aim = IrPointer::FromScreen(0, 0);
};

} // namespace Wiimote
