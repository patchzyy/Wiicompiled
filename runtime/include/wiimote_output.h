#pragma once

#include "controller_speakers.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace Wiimote::HostDetail {

using Report = std::vector<uint8_t>;
constexpr uint8_t kReportSpeakerData = 0x18;
constexpr uint8_t kReportSpeakerMute = 0x19;

// Speaker reports also carry the rumble bit. Keep changes even when muted.
inline bool PrepareSpeakerData(Report& report, bool previousRumble) {
    if (report.size() < 2) return false;
    if (ControllerSpeakers::Gain(ControllerSpeakers::WiiRemote) > 0) return true;
    const bool rumble = (report[1] & 1) != 0;
    if (rumble == previousRumble) return false;
    report = {0x10, static_cast<uint8_t>(rumble)};
    return true;
}

inline void QueueOutput(std::deque<Report>& writes, Report report) {
    // Bound audio latency even when a HID write stalls. Keep controls in order.
    if (report[0] == kReportSpeakerData && writes.size() >= 4) {
        const auto speaker = [](const Report& r) { return r[0] == kReportSpeakerData; };
        if (std::count_if(writes.begin(), writes.end(), speaker) >= 4) {
            writes.erase(std::find_if(writes.begin(), writes.end(), speaker));
        }
    }
    writes.push_back(std::move(report));
}

} // namespace Wiimote::HostDetail
