#pragma once

// SDL-free pieces of the controller mapping wizard, kept separate so they can
// be unit tested.

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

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

inline bool PedalActivated(int32_t value, int32_t delta) {
    return delta < 0 ? value <= -16384 : value >= 16383;
}

// Keep SDL's original binding syntax, including inverted and half axes.
inline std::vector<std::string_view> MappingFields(std::string_view mapping) {
    std::vector<std::string_view> fields;
    for (int i = 0; i < 2; ++i) {
        const auto comma = mapping.find(',');
        if (comma == mapping.npos) return fields;
        mapping.remove_prefix(comma + 1);
    }
    while (!mapping.empty()) {
        const auto comma = mapping.find(',');
        const auto field = mapping.substr(0, comma);
        const auto colon = field.find(':');
        if (colon != field.npos && colon + 1 < field.size()) {
            const auto key = field.substr(0, colon);
            if (key != "platform" && key != "crc" && key != "hint") fields.push_back(field);
        }
        if (comma == mapping.npos) break;
        mapping.remove_prefix(comma + 1);
    }
    return fields;
}

inline std::string_view BindingKey(std::string_view field) {
    if (!field.empty() && (field.front() == '+' || field.front() == '-')) field.remove_prefix(1);
    return field.substr(0, field.find(':'));
}

inline bool InputsOverlap(std::string_view first, std::string_view second) {
    const auto input = [](std::string_view field) {
        auto value = field.substr(field.find(':') + 1);
        if (value.back() == '~') value.remove_suffix(1);
        return value;
    };
    auto a = input(first);
    auto b = input(second);
    const bool halfA = !a.empty() && (a.front() == '+' || a.front() == '-');
    const bool halfB = !b.empty() && (b.front() == '+' || b.front() == '-');
    if (halfA && halfB) return a == b;
    if (halfA) a.remove_prefix(1);
    if (halfB) b.remove_prefix(1);
    return a == b;
}

inline std::string KeepSkippedBindings(std::string mapping, std::string_view original) {
    const auto edits = MappingFields(mapping);
    std::string extra;
    for (const auto field : MappingFields(original)) {
        bool replaced = false;
        for (const auto edit : edits) {
            if (BindingKey(field) == BindingKey(edit) || InputsOverlap(field, edit)) {
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            extra += field;
            extra += ',';
        }
    }
    return mapping + extra;
}

struct PedalBindings {
    unsigned controls = 0;
    unsigned axes = 0;
};

inline PedalBindings GetPedalBindings(std::string_view mapping) {
    PedalBindings result;
    for (const auto field : MappingFields(mapping)) {
        const auto key = BindingKey(field);
        if (key != "a" && key != "b") continue;
        const unsigned bit = key == "a" ? 1u : 2u;
        result.controls |= bit;
        auto input = field.substr(field.find(':') + 1);
        if (input.front() == '+' || input.front() == '-') input.remove_prefix(1);
        if (!input.empty() && input.front() == 'a') result.axes |= bit;
    }
    return result;
}

// An SDL pedal binding takes over both pedals from the raw wheel reader.
inline bool IncompletePedals(std::string_view mapping, std::string_view original, bool boundBoth) {
    const auto current = GetPedalBindings(mapping);
    if (current.axes == 0 || current.axes == 3) return false;
    if (current.controls != 3) return true;
    if (boundBoth) return false;
    // Keep an existing mixed layout when the same control is still a pedal.
    const auto previous = GetPedalBindings(original);
    return previous.controls != 3 || previous.axes != current.axes;
}

inline bool HasSteering(std::string_view mapping) {
    for (const auto field : MappingFields(mapping)) {
        if (BindingKey(field) == "leftx") return true;
    }
    return false;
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
