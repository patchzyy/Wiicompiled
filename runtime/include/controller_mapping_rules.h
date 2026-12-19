#pragma once

// SDL-free pieces of the controller mapping wizard, kept separate so they can
// be unit tested.

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace controller_mapping_rules {

// A raw axis reading closer to centre than this is treated as a centred rest.
constexpr int32_t kCentredRestLimit = 16384;

// SDL binding for a pulled trigger axis. A trigger that rests at one end of
// its range is a full axis ("a5", or "a5~" when pulling lowers it). One that
// rests at centre only travels one way, so it needs a half axis ("+a5" or
// "-a5"); a full axis there would make SDL report it as half pulled at rest.
inline std::string TriggerAxisBinding(int axis, int32_t baseline, int32_t delta) {
    const std::string name = "a" + std::to_string(axis);
    if (std::abs(baseline) < kCentredRestLimit) {
        return (delta < 0 ? "-" : "+") + name;
    }
    return delta < 0 ? name + "~" : name;
}

// A wheel pedal bound to a button must also be released before its first
// axis event, when some drivers report zero instead of the resting extreme.
inline std::string PedalBinding(int axis, int32_t delta) {
    return (delta < 0 ? "-a" : "+a") + std::to_string(axis);
}

// The GUID field of an SDL mapping line.
inline std::string_view MappingGuid(std::string_view mapping) {
    return mapping.substr(0, mapping.find(','));
}

// Whether two SDL GUID strings name the same device, ignoring the name CRC and
// the device version the way SDL does when it looks up a mapping.
inline bool SameDeviceGuid(std::string_view lhs, std::string_view rhs) {
    constexpr size_t kGuidLength = 32;
    if (lhs.size() != kGuidLength || rhs.size() != kGuidLength) {
        return false;
    }
    const auto ignored = [](size_t i) { return (i >= 4 && i < 8) || (i >= 24 && i < 28); };
    for (size_t i = 0; i < kGuidLength; ++i) {
        if (ignored(i)) {
            continue;
        }
        if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
            std::tolower(static_cast<unsigned char>(rhs[i]))) {
            return false;
        }
    }
    return true;
}

} // namespace controller_mapping_rules
