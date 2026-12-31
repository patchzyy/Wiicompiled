#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

struct SDL_Gamepad;

// plays the sound a game sends to an emulated wii remote on the pad that is mapped to it
namespace ControllerSpeakers {

enum Device { PS4, PS5, Count };
inline constexpr std::array<const char*, Count> kKeys{"ps4_speaker_volume", "ps5_speaker_volume"};
inline std::array<std::atomic<float>, Count> volume{1.0f, 1.0f};
inline std::atomic<bool> muted{false};

inline float Gain(Device device) {
    return muted.load() ? 0.0f : volume[device].load();
}

inline constexpr size_t kFramesPerSample = 8; // 6 kHz mono to 48 kHz stereo

inline void Render(std::span<const int16_t> samples, int& previous, float gain, int16_t* dst) {
    // the internal speaker takes front right. the headset and the dualsense's haptics stay silent.
    for (int sample : samples) {
        for (int i = 1; i <= 8; ++i) {
            *dst++ = 0;
            *dst++ = static_cast<int16_t>((previous * (8 - i) + sample * i) * (gain / 8));
        }
        previous = sample;
    }
}

void SetPad(size_t slot, SDL_Gamepad* gamepad);
void Submit(size_t slot, std::span<const int16_t> samples);
void Shutdown();

} // namespace ControllerSpeakers
