#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>

namespace ControllerSpeakers {

enum Device { WiiRemote, PS4, PS5, Count };
inline constexpr std::array<const char*, Count> kKeys{
    "wii_remote_volume", "ps4_speaker_volume", "ps5_speaker_volume"};
inline std::array<std::atomic<float>, Count> volume{1.0f, 1.0f, 1.0f};

inline std::atomic<bool> muted{false};

inline float Gain(Device device) {
    return muted.load() ? 0.0f : volume[device].load();
}

using Ports = std::array<int, 4>;
constexpr Ports kUnused{-1, -1, -1, -1};

// PAD ports and WPAD channels are independent. Keep existing assignments
// stable and leave the lower channels free for newly connected Wii Remotes.
inline Ports AssignChannels(Ports previous, unsigned ready, unsigned wpad, unsigned playing = 0,
                            unsigned retrying = 0) {
    Ports result = kUnused;
    for (int channel = 0; channel < 4; ++channel) {
        const int port = previous[channel];
        if (port < 0 || (wpad & (1u << channel))) continue;
        // A retry can keep a playing line, but cannot claim a new one.
        const bool keep = (retrying & (1u << port)) && (playing & (1u << channel));
        if ((ready & (1u << port)) || keep) {
            result[channel] = port;
            ready &= ~(1u << port);
        }
    }
    for (int port = 0; port < 4; ++port) {
        if (!(ready & (1u << port))) continue;
        for (int channel = 3; channel >= 0; --channel) {
            if (result[channel] < 0 && !((wpad | playing) & (1u << channel))) {
                result[channel] = port;
                break;
            }
        }
    }
    return result;
}

inline uint32_t LineMask(const Ports& routes, unsigned ready = 0xf) {
    uint32_t lines = 0;
    for (int channel = 0; channel < 4; ++channel) {
        if (routes[channel] >= 0 && (ready & (1u << routes[channel]))) lines |= 2u << channel;
    }
    return lines;
}

// Keep disconnected lines reserved only while the sound still targets them.
inline uint32_t ReservedLines(uint32_t previous, uint32_t active, uint32_t output) {
    return output & (previous | active);
}

using Samples = std::array<int16_t, 18>; // 3 ms at 6 kHz
inline constexpr unsigned kFrames = Samples{}.size() * 8; // 48 kHz stereo

struct Route {
    int port = -1;
    uint32_t device = 0;
    bool Matches(Route current) const {
        return port >= 0 && port == current.port && device == current.device;
    }
};
using Routes = std::array<Route, 4>;

struct LineOwner {
    Route route;
    Device type = PS4;
    std::string serial;

    bool Matches(Route current, Device device, const std::string& currentSerial) const {
        if (!current.device || route.port != current.port || type != device) return false;
        // A USB reconnect gets a new SDL instance ID. A port alone is not an identity.
        return route.Matches(current) ||
               (!serial.empty() && serial != "00-00-00-00-00-00" && serial == currentSerial);
    }

    bool Restore(Ports& routes, unsigned channel, uint32_t playing) const {
        if (route.port < 0 || routes[channel] >= 0 || !(playing & (2u << channel))) return false;
        for (unsigned i = 0; i < routes.size(); ++i) {
            if (routes[i] != route.port) continue;
            // Let a sound on the temporary line finish before moving the pad back.
            if (playing & (2u << i)) return false;
            routes[i] = -1;
            break;
        }
        routes[channel] = route.port;
        return true;
    }
};

inline void Render(const Samples& samples, int& previous, float gain, int16_t* dst) {
    // The internal speaker takes front right. Leave the headset and
    // DualSense's rear haptic channels silent.
    for (int sample : samples) {
        for (int i = 1; i <= 8; ++i) {
            *dst++ = 0;
            *dst++ = static_cast<int16_t>((previous * (8 - i) + sample * i) * (gain / 8));
        }
        previous = sample;
    }
}

void UpdatePads();
uint32_t ActiveLines();
uint32_t OutputLine(uint32_t port);
void SetSoundLines(uint32_t sound, uint32_t lines);
Routes CaptureRoutes();
void Submit(unsigned channel, Route route, const Samples& samples);
void Shutdown();

} // namespace ControllerSpeakers
