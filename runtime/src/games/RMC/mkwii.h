#pragma once

#include <cstdint>

// Mario Kart Wii's side of GameHooks.
namespace Mkwii {

void FitCanvas(uint32_t width, uint32_t height, bool widescreen);
void KeepOffscreenScale();

void ApplySettings();
void DrawControllerSettings(uint32_t port);
void DrawVolumeSettings();
void DrawAudioSettings();
void DrawGraphicsSettings();

} // namespace Mkwii
