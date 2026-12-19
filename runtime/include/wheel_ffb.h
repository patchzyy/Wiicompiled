#pragma once

#include <cstdint>
#include <optional>

namespace wheel_ffb {

bool IsWheelInstance(uint32_t instance);
bool HasBuiltinLayout(uint32_t instance);
uint32_t PedalButtons(uint32_t port);
bool UsesMappedPedals(uint32_t port);
bool AmbiguousPedals(uint32_t port);
bool CanSelectPedal(uint32_t port, int axis);
std::optional<bool> DetectPedalInversion(uint32_t port, int axis);
void CalibratePedals(uint32_t port);
void NotifyControllersChanged();
void SetInputBlocked(bool blocked);
void Tick();
void Shutdown();
bool OnMotorCommand(int32_t chan, uint32_t command);
bool IsWheelPort(uint32_t port);
const char* StatusText(uint32_t port);
float SteeringPosition(uint32_t port);
void ApplyStrength(int percent);
void ApplySpring(int percent);
void ApplyVibration(int percent);
void ApplySteeringSensitivity(int percent);
int32_t ShapeSteering(uint32_t port, int32_t stickX);

} // namespace wheel_ffb
