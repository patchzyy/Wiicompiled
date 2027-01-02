#pragma once

#include "hle/controller_status_contract.h"
#include "remote_input.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Bluetooth { class RemoteHost; }

namespace Netplay {

using InputPacket = std::array<uint8_t, 128>;

// capture and apply run on the guest thread, once per retrace before guest callbacks
InputPacket CaptureInput();
void ApplyInputs(const std::array<InputPacket, 4>& inputs, unsigned localSlot, uint64_t frame);

namespace InputDetail {

struct LocalController {
    enum class Source { None, Physical, Mapped, GameCube };
    Source source = Source::None;
    std::string deviceId;

    bool UsesPad(uint32_t selected, uint32_t assigned) const {
        return source == Source::GameCube && selected && selected == assigned;
    }

    static LocalController Parse(std::string_view value) {
        if (value == "physical") return {Source::Physical, {}};
        const auto separator = value.find(':');
        if (separator == value.npos || separator + 1 == value.size()) return {};
        const auto type = value.substr(0, separator);
        const auto id = value.substr(separator + 1);
        if (type == "mapped") return {Source::Mapped, std::string(id)};
        if (type == "gamecube") return {Source::GameCube, std::string(id)};
        return {};
    }
};

bool LocalPadConnected();

struct Pad {
    PadStatusContract::GuestStatus status = PadStatusContract::Encode({.error = -1});
    bool rumble = false;
};

struct Remote {
    bool connected = false;
    Wiimote::Extension extension = Wiimote::Extension::None;
    Wiimote::RemoteInput input;
    bool measuredAccel = false;
};

Pad CapturePad();
Remote CaptureRemote();
// a recording takes everything that is plugged in, as an offline game would.
std::array<Pad, 4> CaptureLocalPads();
Remote CaptureLocalRemote(size_t slot);
InputPacket Encode(const Pad& pad, const Remote& remote);
const Pad& PadForSlot(size_t slot);
Bluetooth::RemoteHost& ReplayHost();

Wiimote::IrPointer SensorBarPointer(Wiimote::IrPointer pointer);
void LocalOutput(bool rumble, std::span<const int16_t> sound);
void LocalInquiry(bool active);

// only the local physical device sees these reports
class PhysicalSource {
public:
    explicit PhysicalSource(size_t slot = 0) : slot(slot) {}
    Remote Capture(Bluetooth::RemoteHost& device, unsigned localSlot, bool mouse,
                   std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void Release(Bluetooth::RemoteHost& device);
    void Rumble(Bluetooth::RemoteHost& device, bool enabled);
    bool Linked() const { return linked; }

private:
    size_t slot;
    bool linked = false;
    bool rumble = false;
    unsigned statusRetryFrames = 0;
    unsigned probeRetryFrames = 0;
    unsigned silentFrames = 0;
    std::chrono::steady_clock::time_point sampleUntil{};
    Wiimote::Extension extension = Wiimote::Extension::None;
    Remote sample;
};

} // namespace InputDetail
} // namespace Netplay
