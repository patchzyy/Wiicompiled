#pragma once

#include "wheel_rules.h"

#include <cstdint>
#include <optional>
#include <string>

namespace wheel_ffb {

bool IsWheelInstance(uint32_t instance);
bool HasBuiltinLayout(uint32_t instance);
uint32_t PedalButtons(uint32_t port);
bool UsesMappedPedals(uint32_t port);
bool AmbiguousPedals(uint32_t port);
struct PedalSample {
    uint32_t instance;
    std::string key;
    int value;
    int axis;
    bool hasSpareAxis = false;
};
std::string PedalDeviceKey(uint32_t port);
std::optional<PedalSample> SinglePedalSample(uint32_t port);
int PedalSetupPort();
bool CanSelectPedal(uint32_t port, int axis);
std::optional<bool> DetectPedalInversion(uint32_t port, int axis);
PedalAxes CalibratePedals(uint32_t port, PedalAxes axes);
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
