#include "mkwii.h"

#include "game_graphics_options.h"
#include "motion_trick.h"
#include "music_attenuation.h"
#include "runtime_config.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>

namespace {

struct VolumeSetting {
    const char* label;
    int percent;
    void (*apply)(float) noexcept;
    bool (*save)(float);
};

int VolumePercent(float volume) {
    return static_cast<int>(std::lround(volume * 100.0f));
}

VolumeSetting g_volumes[] = {
    {"Music", VolumePercent(RuntimeConfigFile::MusicVolume(1.0f)), MusicAttenuation::SetMusicVolume,
     RuntimeConfigFile::SetMusicVolume},
    {"Sound Effects", VolumePercent(RuntimeConfigFile::SoundEffectsVolume(1.0f)),
     MusicAttenuation::SetSoundEffectsVolume, RuntimeConfigFile::SetSoundEffectsVolume},
    {"UI", VolumePercent(RuntimeConfigFile::UiVolume(1.0f)), MusicAttenuation::SetUiVolume,
     RuntimeConfigFile::SetUiVolume},
    {"Voices", VolumePercent(RuntimeConfigFile::VoicesVolume(1.0f)), MusicAttenuation::SetVoicesVolume,
     RuntimeConfigFile::SetVoicesVolume},
};
bool g_muteMusicForMedia = RuntimeConfigFile::AttenuateMusicWhenMediaPlays(false);
uint32_t g_disabledPostProcessingPaths = RuntimeConfigFile::DisabledPostProcessingPaths(0);

void ApplyPostProcessing() {
    // depth of field is always off
    constexpr uint32_t kDepthOfField = 0x20u;
    RuntimeGameGraphicsOptions::SetDisabledPostProcessingPaths(g_disabledPostProcessingPaths | kDepthOfField);
}

const char* TrickDirectionLabel(MotionTrick::Direction direction) {
    switch (direction) {
    case MotionTrick::Direction::Up: return "up";
    case MotionTrick::Direction::Down: return "down";
    case MotionTrick::Direction::Left: return "left";
    case MotionTrick::Direction::Right: return "right";
    default: return "";
    }
}

} // namespace

namespace Mkwii {

void ApplySettings() {
    for (const VolumeSetting& volume : g_volumes) {
        volume.apply(static_cast<float>(volume.percent) / 100.0f);
    }
    MusicAttenuation::SetEnabled(g_muteMusicForMedia);
    ApplyPostProcessing();
}

void DrawControllerSettings(uint32_t port) {
    const MotionTrick::PortStatus status = MotionTrick::Status(port);
    const bool hasMotion = MotionTrick::PortHasMotion(port) && !status.sensorsUnavailable;
    bool enabled = MotionTrick::Enabled();
    ImGui::BeginDisabled(!hasMotion && !enabled);
    if (ImGui::Checkbox("Shake to trick", &enabled)) {
        MotionTrick::SetEnabled(enabled);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(hasMotion
            ? "Flick the controller to trick off ramps, or to wheelie on a bike, like shaking a Wii Remote.\n"
              "The flick direction picks the trick. The D-pad keeps working. Applies to every player."
            : "Steam Input can hide a controller's motion sensor; turn it off for this game to use it here.");
    }
    if (!hasMotion) {
        ImGui::SameLine();
        ImGui::TextDisabled("(no motion sensor)");
        return;
    }
    if (!enabled) {
        return;
    }

    const float width = 160.0f * ImGui::GetIO().FontGlobalScale;
    ImGui::Indent();
    int sensitivity = MotionTrick::Sensitivity();
    ImGui::SetNextItemWidth(width);
    if (ImGui::SliderInt("Sensitivity##motion", &sensitivity, MotionTrick::kMinSensitivity,
                         MotionTrick::kMaxSensitivity, "%d", ImGuiSliderFlags_AlwaysClamp)) {
        MotionTrick::SetSensitivity(sensitivity);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Higher reacts to smaller flicks. Lower it if you trick or wheelie by accident while steering.");
    }

    constexpr float kMeterScale = 1.5f;
    const ImVec2 meterPos = ImGui::GetCursorScreenPos();
    const ImVec2 meterSize(width, ImGui::GetFrameHeight() * 0.6f);
    ImGui::ProgressBar(std::min(status.intensity / kMeterScale, 1.0f), meterSize, "");
    const float thresholdX = meterPos.x + meterSize.x / kMeterScale;
    ImGui::GetWindowDrawList()->AddLine(ImVec2(thresholdX, meterPos.y), ImVec2(thresholdX, meterPos.y + meterSize.y),
                                        ImGui::GetColorU32(ImGuiCol_Text), 2.0f);
    ImGui::SameLine();
    const bool recent = status.lastTrick != MotionTrick::Direction::None &&
                        MotionTrick::NowUs() - status.lastTrickUs < 700'000;
    if (recent) {
        ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "Trick! (%s)", TrickDirectionLabel(status.lastTrick));
    } else {
        ImGui::TextDisabled("Flick to test");
    }
    ImGui::Unindent();
}

void DrawVolumeSettings() {
    for (VolumeSetting& setting : g_volumes) {
        if (ImGui::SliderInt(setting.label, &setting.percent, 0, 100, "%d%%")) {
            const float volume = static_cast<float>(setting.percent) / 100.0f;
            setting.apply(volume);
            setting.save(volume);
        }
    }
}

void DrawAudioSettings() {
    ImGui::Separator();
    if (ImGui::Checkbox("Mute game music while external media is playing", &g_muteMusicForMedia)) {
        MusicAttenuation::SetEnabled(g_muteMusicForMedia);
        RuntimeConfigFile::SetAttenuateMusicWhenMediaPlays(g_muteMusicForMedia);
    }
#if defined(__APPLE__)
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "Detects other apps with active audio output on macOS 14.2 or later. "
            "Apps that keep an output stream running silently may keep game music muted.");
    }
#endif
    if (g_muteMusicForMedia) {
        if (MusicAttenuation::IsExternalMediaPlaying()) {
            ImGui::TextDisabled("External media is playing; game music is muted.");
        } else if (!MusicAttenuation::IsMediaControlInitializationComplete()) {
            ImGui::TextDisabled("Checking external audio...");
        } else if (!MusicAttenuation::IsMediaControlAvailable()) {
#if defined(__APPLE__)
            ImGui::TextDisabled("External audio detection unavailable (requires macOS 14.2 or later).");
#else
            ImGui::TextDisabled("Media controls are unavailable.");
#endif
        } else {
            ImGui::TextDisabled("No external media is currently playing.");
        }
    }
}

void DrawGraphicsSettings() {
    constexpr uint32_t kBloom = 0x10u;
    bool disabled = (g_disabledPostProcessingPaths & kBloom) != 0;
    if (ImGui::Checkbox("Disable bloom", &disabled)) {
        g_disabledPostProcessingPaths ^= kBloom;
        ApplyPostProcessing();
        RuntimeConfigFile::SetDisabledPostProcessingPaths(g_disabledPostProcessingPaths);
    }
    ImGui::TextDisabled("Applied when the next scene renderer is created.");
    ImGui::Separator();
}

} // namespace Mkwii
