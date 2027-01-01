#pragma once

// SDL-free pieces of the controller mapping wizard, kept separate so they can
// be unit tested.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <map>
#include <vector>

namespace controller_mapping_rules {

// match the launcher's guid ordinals at startup, then keep each surviving connection's name
class GamepadIds {
    std::map<uint32_t, std::string> ids;
    bool initialized = false;

public:
    template <class Guid>
    bool Refresh(const std::vector<uint32_t>& instances, Guid guid) {
        // even an empty first snapshot must pin a pathless netplay selection.
        if (initialized && instances.size() == ids.size() && std::all_of(instances.begin(), instances.end(),
                [&](uint32_t id) { return ids.count(id); })) return false;
        initialized = true;
        std::map<uint32_t, std::string> next;
        for (auto instance : instances) {
            if (!instance) continue;
            const auto old = ids.find(instance);
            next[instance] = old == ids.end() ? std::string{} : old->second;
        }
        for (auto& [instance, id] : next) {
            if (!id.empty()) continue;
            const std::string base = guid(instance);
            auto candidate = base;
            for (int n = 2; std::any_of(next.begin(), next.end(),
                     [&](const auto& pair) { return pair.second == candidate; }); ++n)
                candidate = base + ":" + std::to_string(n);
            id = std::move(candidate);
        }
        ids.swap(next);
        return true;
    }

    std::string_view Get(uint32_t instance) const {
        const auto it = ids.find(instance);
        return it == ids.end() ? std::string_view{} : std::string_view(it->second);
    }
};

// only a unique path can identify the same pad across SDL connections.
class NetplayGamepad {
    uint32_t selected = 0;
    bool pinned = false;

public:
    template <class Identity>
    void Refresh(std::string_view selector, const uint32_t* instances, int count, Identity identity) {
        if (pinned) return;
        uint32_t match = 0;
        for (int i = 0; i < count; ++i) {
            if (identity(instances[i]) != selector) continue;
            if (match) {
                // a shared path must never transfer control to the surviving twin.
                pinned = true;
                return;
            }
            match = instances[i];
        }
        selected = match;
        pinned = selector.find('@') == selector.npos;
    }

    bool Matches(uint32_t instance) const { return instance && selected == instance; }
};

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
