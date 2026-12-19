#include "wheel_ffb.h"
#include "wheel_input.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_haptic.h>
#include <SDL3/SDL_joystick.h>
#include <dolphin/pad.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>

namespace wheel_ffb {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint16_t kLogitechVid = 0x046D;
constexpr uint16_t kUnlistedWheelPids[] = {0xC202, 0xC20E, 0xC293, 0xC29C, 0xCA04};
constexpr uint16_t kDrivingForcePids[] = {
    0xC202, 0xC20E, 0xC24F, 0xC260, 0xC293, 0xC294, 0xC295,
    0xC298, 0xC299, 0xC29A, 0xC29B, 0xC29C, 0xCA03, 0xCA04,
};

constexpr float kVibrationFloor = 2600.0f;
constexpr uint16_t kSpringDeadband = 0x0CCD;
constexpr auto kDutyWindow = std::chrono::milliseconds(100);
constexpr auto kReconcileInterval = std::chrono::seconds(1);
constexpr auto kRetryDelay = std::chrono::seconds(2);
constexpr int kMaxFailures = 8;
constexpr uint32_t kSineIterations = 4;
constexpr auto kSineRefresh = std::chrono::seconds(1);
constexpr auto kOpenBackoff = std::chrono::seconds(30);
constexpr uint16_t kWheelStickDeadZone = 600;
constexpr auto kSpringRefresh = std::chrono::seconds(10);
constexpr uint32_t kSpringLength = 30000;

struct Session {
    bool active = false;
    uint32_t port = 0;
    SDL_JoystickID instance = 0;
    SDL_Joystick* joystick = nullptr;
    SDL_Haptic* haptic = nullptr;
    uint32_t features = 0;
    SDL_HapticEffectID springId = -1;
    SDL_HapticEffectID sineId = -1;
    bool sineRunning = false;
    bool autocenter = false;
    int16_t sineMagnitude = 0;
    Clock::time_point sineRunStamp{};
    Clock::time_point springRunStamp{};
    bool motorOn = false;
    Clock::time_point motorStamp{};
    Clock::duration motorAccum{};
    Clock::time_point windowStart{};
    float level = 0.0f;
    int springFailures = 0;
    int sineFailures = 0;
};

Session g_session;
bool g_dirty = true;
Clock::time_point g_nextReconcile{};
struct Retry {
    Clock::time_point after;
    const char* reason;
};
std::map<SDL_JoystickID, Retry> g_retries;
std::optional<SDL_JoystickID> g_forcedInstance;
const char* g_status = "No force feedback device found";
int g_strength = RuntimeConfigFile::FfbStrength();
int g_spring = RuntimeConfigFile::FfbSpring();
int g_vibration = RuntimeConfigFile::FfbVibration();
int g_steering = RuntimeConfigFile::SteeringSensitivity();
struct InputState {
    SDL_JoystickID instance = 0;
    std::optional<WheelInput> wheelInput;
    bool bindingsChanged = false;
    Clock::time_point setupHintUntil{};
    uint32_t suppressedPedals = 0;
    bool suppressSteering = false;
};

std::array<InputState, PAD_CHANMAX> g_inputStates{};
bool g_inputBlocked = false;

InputState& StateForPort(uint32_t port, SDL_Joystick* joystick) {
    auto& state = g_inputStates[port];
    const SDL_JoystickID instance = SDL_GetJoystickID(joystick);
    if (state.instance != instance) {
        state = InputState{};
        state.instance = instance;
    }
    return state;
}

WheelInput& InputFor(InputState& state) {
    if (!state.wheelInput) {
        state.wheelInput.emplace(SDL_GetGamepadFromID(state.instance));
    } else if (state.bindingsChanged) {
        state.wheelInput->RefreshBindings(SDL_GetGamepadFromID(state.instance));
    }
    state.bindingsChanged = false;
    return *state.wheelInput;
}

bool IsKnownWheel(SDL_Joystick* joystick) {
    return IsWheelInstance(SDL_GetJoystickID(joystick));
}

SDL_Joystick* JoystickForPort(uint32_t port) {
    if (port >= PAD_CHANMAX) {
        return nullptr;
    }
    uint32_t keyCount = 0;
    if (PADGetKeyButtonBindings(port, &keyCount) != nullptr) {
        return nullptr;
    }
    const int32_t index = PADGetIndexForPort(port);
    if (index < 0) {
        return nullptr;
    }
    SDL_Gamepad* gamepad = PADGetSDLGamepadForIndex(static_cast<uint32_t>(index));
    return gamepad != nullptr ? SDL_GetGamepadJoystick(gamepad) : nullptr;
}

SDL_Joystick* WheelForPort(uint32_t port) {
    SDL_Joystick* joystick = JoystickForPort(port);
    if (joystick == nullptr) {
        return nullptr;
    }
    return IsKnownWheel(joystick) ? joystick : nullptr;
}

bool HasWheelEffects(SDL_Haptic* haptic) {
    return SDL_GetNumHapticAxes(haptic) >= 1 &&
           (SDL_GetHapticFeatures(haptic) &
            (SDL_HAPTIC_SPRING | SDL_HAPTIC_SINE | SDL_HAPTIC_AUTOCENTER)) != 0;
}

SDL_Haptic* OpenMatchingHaptic(SDL_Joystick* joystick) {
    // Prefer SDL's device association. On some Windows drivers the separate
    // DirectInput haptic interface is only visible through enumeration.
    if (SDL_Haptic* haptic = SDL_OpenHapticFromJoystick(joystick)) {
        if (HasWheelEffects(haptic)) {
            return haptic;
        }
        SDL_CloseHaptic(haptic);
    }
    const char* joystickName = SDL_GetJoystickName(joystick);
    if (joystickName == nullptr || *joystickName == '\0') {
        return nullptr;
    }
    // Two identical joysticks are ambiguous even with one haptic interface.
    int joystickCount = 0;
    SDL_JoystickID* joysticks = SDL_GetJoysticks(&joystickCount);
    if (joysticks == nullptr) {
        return nullptr;
    }
    int matchingJoysticks = 0;
    for (int i = 0; i < joystickCount; ++i) {
        const char* name = SDL_GetJoystickNameForID(joysticks[i]);
        if (name != nullptr && std::strcmp(joystickName, name) == 0) {
            ++matchingJoysticks;
        }
    }
    SDL_free(joysticks);
    if (matchingJoysticks != 1) {
        return nullptr;
    }
    int count = 0;
    SDL_HapticID* ids = SDL_GetHaptics(&count);
    if (ids == nullptr) {
        return nullptr;
    }
    SDL_Haptic* chosen = nullptr;
    bool ambiguous = false;
    for (int i = 0; i < count; ++i) {
        const char* name = SDL_GetHapticNameForID(ids[i]);
        if (name == nullptr || std::strcmp(joystickName, name) != 0) {
            continue;
        }
        SDL_Haptic* haptic = SDL_OpenHaptic(ids[i]);
        if (haptic == nullptr) {
            ambiguous = true;
            break;
        }
        const int axes = SDL_GetNumHapticAxes(haptic);
        const uint32_t features = SDL_GetHapticFeatures(haptic);
        if (axes < 0 || features == 0) {
            SDL_CloseHaptic(haptic);
            ambiguous = true;
            break;
        }
        if (axes == 0 ||
            (features & (SDL_HAPTIC_SPRING | SDL_HAPTIC_SINE | SDL_HAPTIC_AUTOCENTER)) == 0) {
            SDL_CloseHaptic(haptic);
            continue;
        }
        if (chosen != nullptr) {
            SDL_CloseHaptic(haptic);
            ambiguous = true;
            break;
        }
        chosen = haptic;
    }
    SDL_free(ids);
    if (ambiguous) {
        if (chosen != nullptr) {
            SDL_CloseHaptic(chosen);
        }
        return nullptr;
    }
    return chosen;
}

SDL_HapticEffect SpringEffect(int springPercent) {
    SDL_HapticEffect effect{};
    effect.type = SDL_HAPTIC_SPRING;
    effect.condition.direction.type = SDL_HAPTIC_STEERING_AXIS;
    effect.condition.length = kSpringLength;
    const int strength = (g_session.features & SDL_HAPTIC_GAIN) != 0 ? 100 : g_strength;
    const auto coeff = static_cast<int16_t>(springPercent * strength * 0x7FFF / 10000);
    effect.condition.right_sat[0] = 0xFFFF;
    effect.condition.left_sat[0] = 0xFFFF;
    effect.condition.right_coeff[0] = coeff;
    effect.condition.left_coeff[0] = coeff;
    effect.condition.deadband[0] = kSpringDeadband;
    return effect;
}

SDL_HapticEffect SineEffect() {
    SDL_HapticEffect effect{};
    effect.type = SDL_HAPTIC_SINE;
    effect.periodic.direction.type = SDL_HAPTIC_STEERING_AXIS;
    effect.periodic.period = 50;
    effect.periodic.length = 1000;
    effect.periodic.magnitude = 0;
    return effect;
}

void CloseSession(const char* status, Clock::duration retry = {}) {
    if (retry != Clock::duration{} && g_session.instance) {
        g_retries[g_session.instance] = {Clock::now() + retry, status};
    }
    if (g_session.haptic != nullptr) {
        SDL_StopHapticEffects(g_session.haptic);
        if ((g_session.features & SDL_HAPTIC_AUTOCENTER) != 0) {
            SDL_SetHapticAutocenter(g_session.haptic, 0);
        }
        if (g_session.sineId >= 0) {
            SDL_DestroyHapticEffect(g_session.haptic, g_session.sineId);
        }
        if (g_session.springId >= 0) {
            SDL_DestroyHapticEffect(g_session.haptic, g_session.springId);
        }
        SDL_CloseHaptic(g_session.haptic);
        RT_LOG(RT_TAG_CONFIG) << "wheel ffb: closed session on port " << g_session.port + 1
                              << std::endl;
    }
    if (g_session.joystick != nullptr) {
        SDL_CloseJoystick(g_session.joystick);
    }
    g_session = Session{};
    g_status = status;
}

bool Guard(bool ok, int& failures) {
    if (ok) {
        failures = 0;
        return true;
    }
    RT_LOG(RT_TAG_CONFIG) << "wheel ffb: effect call failed: " << SDL_GetError() << std::endl;
    if (++failures >= kMaxFailures) {
        CloseSession("Device error, retrying", kRetryDelay);
    }
    return false;
}

bool StartSpring() {
    if (!(g_session.features & SDL_HAPTIC_SPRING)) return false;
    g_session.springRunStamp = Clock::now();
    auto effect = SpringEffect(g_spring);
    auto* haptic = g_session.haptic;
    const auto id = SDL_CreateHapticEffect(haptic, &effect);
    if (id < 0) return false;
    if (!SDL_RunHapticEffect(haptic, id, SDL_HAPTIC_INFINITY)) {
        SDL_DestroyHapticEffect(haptic, id);
        return false;
    }
    g_session.springId = id;
    return true;
}

void StopVibration() {
    g_session.motorOn = false;
    g_session.motorAccum = {};
    g_session.windowStart = Clock::now();
    g_session.level = 0.0f;
    if (g_session.sineRunning && Guard(SDL_StopHapticEffect(g_session.haptic, g_session.sineId),
                                       g_session.sineFailures)) {
        g_session.sineRunning = false;
        g_session.sineMagnitude = 0;
    }
}

void OpenSession(uint32_t port, SDL_Joystick* joystick) {
    // Hold a joystick reference until after the haptic closes, even if Aurora
    // closes its gamepad during reassignment or removal.
    SDL_Joystick* retained = SDL_OpenJoystick(SDL_GetJoystickID(joystick));
    if (retained == nullptr) {
        g_retries[SDL_GetJoystickID(joystick)] = {Clock::now() + kRetryDelay, "Device unavailable, retrying"};
        return;
    }
    SDL_Haptic* haptic = OpenMatchingHaptic(joystick);
    if (haptic == nullptr) {
        SDL_CloseJoystick(retained);
        RT_LOG(RT_TAG_CONFIG) << "wheel ffb: no usable haptic device for "
                              << (SDL_GetJoystickName(joystick) != nullptr
                                      ? SDL_GetJoystickName(joystick)
                                      : "wheel")
                              << std::endl;
        g_retries[SDL_GetJoystickID(joystick)] = {Clock::now() + kOpenBackoff, "No force feedback device found"};
        return;
    }
    g_session.active = true;
    g_session.port = port;
    g_session.instance = SDL_GetJoystickID(joystick);
    g_session.joystick = retained;
    g_session.haptic = haptic;
    g_session.features = SDL_GetHapticFeatures(haptic);
    g_session.motorStamp = Clock::now();
    g_session.windowStart = g_session.motorStamp;
    if (SDL_Gamepad* gamepad = SDL_GetGamepadFromID(g_session.instance)) {
        SDL_RumbleGamepad(gamepad, 0, 0, 0);
    }
    if ((g_session.features & SDL_HAPTIC_GAIN) != 0 && !SDL_SetHapticGain(haptic, g_strength)) {
        CloseSession("Unable to set force strength, retrying", kRetryDelay);
        return;
    }
    const bool springRunning = StartSpring();
    bool autocenterRunning = false;
    if (!springRunning && (g_session.features & SDL_HAPTIC_AUTOCENTER) != 0) {
        const int strength = (g_session.features & SDL_HAPTIC_GAIN) != 0 ? 100 : g_strength;
        autocenterRunning = SDL_SetHapticAutocenter(haptic, g_spring * strength / 100);
    }
    if ((g_session.features & SDL_HAPTIC_SINE) != 0) {
        SDL_HapticEffect effect = SineEffect();
        g_session.sineId = SDL_CreateHapticEffect(haptic, &effect);
    }
    if (!springRunning && !autocenterRunning && g_session.sineId < 0) {
        CloseSession("No usable force feedback effects, retrying", kOpenBackoff);
        return;
    }
    g_session.autocenter = autocenterRunning;
    if (springRunning) {
        g_status = g_session.sineId >= 0 ? "Active" : "Active, no vibration support";
    } else if (autocenterRunning) {
        g_status = "Active, autocenter fallback";
    } else {
        g_status = "Active, no centering support";
    }
    const char* name = SDL_GetJoystickName(joystick);
    RT_LOG(RT_TAG_CONFIG) << "wheel ffb: opened " << (name != nullptr ? name : "wheel")
                          << " on port " << port + 1 << " (" << g_status << ")" << std::endl;
}

void RetireUnassigned() {
    if (!g_session.active) return;
    if (!RuntimeConfigFile::FfbEnabled()) {
        CloseSession("Force feedback off");
        return;
    }
    auto* current = WheelForPort(g_session.port);
    if (!current || SDL_GetJoystickID(current) != g_session.instance || !SDL_JoystickConnected(current)) {
        CloseSession("No force feedback device found");
    }
}

void Reconcile() {
    RetireUnassigned();
    if (!RuntimeConfigFile::FfbEnabled()) {
        g_status = "Force feedback off";
        return;
    }
    if (g_session.active) return;
    const auto now = Clock::now();
    std::erase_if(g_retries, [now](const auto& retry) { return now >= retry.second.after; });
    for (uint32_t port = 0; port < PAD_CHANMAX; ++port) {
        auto* wheel = WheelForPort(port);
        if (!wheel || g_retries.count(SDL_GetJoystickID(wheel))) continue;
        OpenSession(port, wheel);
        if (g_session.active) return;
    }
}

SDL_JoystickID UniqueInstance(const std::string& guid) {
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    SDL_JoystickID match = 0;
    for (int i = 0; ids && i < count; ++i) {
        char candidate[33] = {};
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(ids[i]), candidate, sizeof(candidate));
        if (guid != candidate) continue;
        if (match) {
            match = 0;
            break;
        }
        match = ids[i];
    }
    SDL_free(ids);
    return match;
}

} // namespace

bool IsWheelInstance(uint32_t instance) {
    if (SDL_GetJoystickTypeForID(instance) == SDL_JOYSTICK_TYPE_WHEEL) {
        return true;
    }
    if (RuntimeConfigFile::FfbForceWheel()) {
        if (!g_forcedInstance) g_forcedInstance = UniqueInstance(RuntimeConfigFile::FfbWheelGuid());
        if (instance && *g_forcedInstance == instance) return true;
    }
    if (SDL_GetJoystickVendorForID(instance) != kLogitechVid) {
        return false;
    }
    const uint16_t product = SDL_GetJoystickProductForID(instance);
    return std::find(std::begin(kUnlistedWheelPids), std::end(kUnlistedWheelPids), product) !=
           std::end(kUnlistedWheelPids);
}

bool HasBuiltinLayout(uint32_t instance) {
    if (SDL_GetJoystickVendorForID(instance) != kLogitechVid) {
        return false;
    }
    const uint16_t product = SDL_GetJoystickProductForID(instance);
    return std::find(std::begin(kDrivingForcePids), std::end(kDrivingForcePids), product) !=
           std::end(kDrivingForcePids);
}

void NotifyControllersChanged() {
    g_forcedInstance.reset();
    RetireUnassigned();
    g_dirty = true;
    // Preserve held-input suppression; only the mapping cache needs invalidation.
    for (auto& state : g_inputStates) {
        state.bindingsChanged = true;
    }
}

void Tick() {
    const auto now = Clock::now();
    if (g_dirty || now >= g_nextReconcile) {
        g_dirty = false;
        g_nextReconcile = now + kReconcileInterval;
        Reconcile();
    }
    if (!g_session.active) {
        return;
    }
    if (g_session.springId < 0 && !g_session.autocenter &&
        now - g_session.springRunStamp >= kSpringRefresh && StartSpring()) {
        g_status = "Active";
    }
    if (g_session.springId >= 0 && now - g_session.springRunStamp >= kSpringRefresh) {
        g_session.springRunStamp = now;
        SDL_HapticEffect effect = SpringEffect(g_spring);
        // Count a refresh as successful only when every operation succeeds.
        const bool gainOk = (g_session.features & SDL_HAPTIC_GAIN) == 0 ||
                            SDL_SetHapticGain(g_session.haptic, g_strength);
        Guard(gainOk && SDL_UpdateHapticEffect(g_session.haptic, g_session.springId, &effect) &&
              SDL_RunHapticEffect(g_session.haptic, g_session.springId, SDL_HAPTIC_INFINITY),
              g_session.springFailures);
        if (!g_session.active) {
            return;
        }
    }
    if (g_session.motorOn) {
        g_session.motorAccum += now - g_session.motorStamp;
        g_session.motorStamp = now;
    }
    const auto elapsed = now - g_session.windowStart;
    if (elapsed < kDutyWindow) {
        return;
    }
    const float duty =
        std::clamp(std::chrono::duration<float>(g_session.motorAccum).count() /
                       std::chrono::duration<float>(elapsed).count(),
                   0.0f, 1.0f);
    g_session.motorAccum = {};
    g_session.windowStart = now;
    g_session.level += (duty - g_session.level) * 0.3f;
    if (g_session.sineId < 0) {
        return;
    }
    int target = 0;
    if (g_session.level >= 0.02f) {
        const float base = kVibrationFloor + g_session.level * (32767.0f - kVibrationFloor);
        const int strength = (g_session.features & SDL_HAPTIC_GAIN) != 0 ? 100 : g_strength;
        target = static_cast<int>(base * static_cast<float>(g_vibration * strength) / 10000.0f);
    }
    if (target == 0) {
        if (g_session.sineRunning && Guard(SDL_StopHapticEffect(g_session.haptic, g_session.sineId), g_session.sineFailures)) {
            g_session.sineRunning = false;
            g_session.sineMagnitude = 0;
        }
        return;
    }
    const bool stale = now - g_session.sineRunStamp >= kSineRefresh;
    bool attempted = false;
    bool ok = true;
    if (UpdateMagnitude(g_session.sineMagnitude, target)) {
        SDL_HapticEffect effect = SineEffect();
        effect.periodic.magnitude = static_cast<int16_t>(target);
        attempted = true;
        ok = SDL_UpdateHapticEffect(g_session.haptic, g_session.sineId, &effect);
        if (ok) {
            g_session.sineMagnitude = static_cast<int16_t>(target);
        }
    }
    if (ok && (!g_session.sineRunning || stale)) {
        attempted = true;
        ok = SDL_RunHapticEffect(g_session.haptic, g_session.sineId, kSineIterations);
        if (ok) {
            g_session.sineRunning = true;
            g_session.sineRunStamp = now;
        }
    }
    if (attempted) {
        Guard(ok, g_session.sineFailures);
    }
}

bool OnMotorCommand(int32_t chan, uint32_t command) {
    if (!g_session.active || g_session.sineId < 0 ||
        static_cast<uint32_t>(chan) != g_session.port) {
        return false;
    }
    RetireUnassigned();
    if (!g_session.active) return false;
    if (command == PAD_MOTOR_STOP_HARD) {
        StopVibration();
        return true;
    }
    const auto now = Clock::now();
    if (g_session.motorOn) {
        g_session.motorAccum += now - g_session.motorStamp;
    }
    g_session.motorStamp = now;
    g_session.motorOn = !g_inputBlocked && command == PAD_MOTOR_RUMBLE;
    return true;
}

bool IsWheelPort(uint32_t port) { return WheelForPort(port) != nullptr; }

const char* StatusText(uint32_t port) {
    if (!RuntimeConfigFile::FfbEnabled()) return "Force feedback off";
    if (g_session.active) return port == g_session.port ? g_status : "Force feedback is active on another wheel";
    if (auto* wheel = WheelForPort(port)) {
        const auto retry = g_retries.find(SDL_GetJoystickID(wheel));
        if (retry != g_retries.end()) return retry->second.reason;
    }
    return "Checking for force feedback";
}

float SteeringPosition(uint32_t port) {
    SDL_Joystick* joystick = WheelForPort(port);
    SDL_Gamepad* gamepad = joystick != nullptr ? SDL_GetGamepadFromID(SDL_GetJoystickID(joystick)) : nullptr;
    if (gamepad == nullptr) {
        return 0.0f;
    }
    const int32_t raw = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX);
    return static_cast<float>(raw) / (raw < 0 ? 32768.0f : 32767.0f);
}

void ApplyStrength(int percent) {
    g_strength = std::clamp(percent, 0, 100);
    if (g_session.active && (g_session.features & SDL_HAPTIC_GAIN) != 0) {
        if (!SDL_SetHapticGain(g_session.haptic, g_strength)) {
            CloseSession("Unable to set force strength, retrying", kRetryDelay);
        }
    } else if (g_session.active) {
        ApplySpring(g_spring);
    }
}

void ApplySpring(int percent) {
    g_spring = std::clamp(percent, 0, 100);
    if (!g_session.active) {
        return;
    }
    if (g_session.springId >= 0) {
        SDL_HapticEffect effect = SpringEffect(g_spring);
        if (!SDL_UpdateHapticEffect(g_session.haptic, g_session.springId, &effect) ||
            !SDL_RunHapticEffect(g_session.haptic, g_session.springId, SDL_HAPTIC_INFINITY)) {
            CloseSession("Unable to set centering, retrying", kRetryDelay);
        }
    } else if ((g_session.features & SDL_HAPTIC_AUTOCENTER) != 0) {
        const int strength = (g_session.features & SDL_HAPTIC_GAIN) != 0 ? 100 : g_strength;
        g_session.autocenter = SDL_SetHapticAutocenter(g_session.haptic, g_spring * strength / 100);
        if (!g_session.autocenter) {
            CloseSession("Unable to set centering, retrying", kRetryDelay);
        }
    }
}

void Shutdown() {
    CloseSession("Force feedback off");
}

void ApplyVibration(int percent) {
    g_vibration = std::clamp(percent, 0, 100);
}

void ApplySteeringSensitivity(int percent) {
    g_steering = std::clamp(percent, 100, 900);
}

bool UsesMappedPedals(uint32_t port) {
    SDL_Joystick* joystick = WheelForPort(port);
    return joystick != nullptr && InputFor(StateForPort(port, joystick)).mappedPedals;
}

bool AmbiguousPedals(uint32_t port) {
    auto* joystick = WheelForPort(port);
    return joystick && InputFor(StateForPort(port, joystick)).ambiguous;
}

std::string PedalDeviceKey(uint32_t port) {
    auto* joystick = WheelForPort(port);
    if (!joystick) return {};
    return InputFor(StateForPort(port, joystick)).layoutKey;
}

std::optional<PedalSample> SinglePedalSample(uint32_t port) {
    auto* joystick = WheelForPort(port);
    if (!joystick || !SDL_JoystickConnected(joystick)) return std::nullopt;
    auto& state = StateForPort(port, joystick);
    const auto& input = InputFor(state);
    const auto axis = input.CalibrationAxis(RuntimeConfigFile::PedalsForWheel(input.layoutKey));
    if (!axis || *axis < 0) return std::nullopt;
    bool spare = false;
    for (int i = 0; i < kMaxTrackedAxes; ++i) {
        if (i != *axis && input.CanSelect(i)) spare = true;
    }
    return PedalSample{state.instance, input.layoutKey, SDL_GetJoystickAxis(joystick, *axis), *axis, spare};
}

int PedalSetupPort() {
    const auto now = Clock::now();
    for (int port = 0; port < PAD_CHANMAX; ++port) {
        const auto& state = g_inputStates[port];
        if (now >= state.setupHintUntil) continue;
        auto* joystick = WheelForPort(port);
        if (joystick && SDL_GetJoystickID(joystick) == state.instance) return port;
    }
    return -1;
}

bool CanSelectPedal(uint32_t port, int axis) {
    SDL_Joystick* joystick = WheelForPort(port);
    return joystick && axis < SDL_GetNumJoystickAxes(joystick) &&
           InputFor(StateForPort(port, joystick)).CanSelect(axis);
}

std::optional<bool> DetectPedalInversion(uint32_t port, int axis) {
    SDL_Joystick* joystick = WheelForPort(port);
    if (!joystick) return std::nullopt;
    return InputFor(StateForPort(port, joystick)).DetectInversion(axis);
}

PedalAxes CalibratePedals(uint32_t port, PedalAxes axes) {
    if (SDL_Joystick* joystick = WheelForPort(port)) {
        return InputFor(StateForPort(port, joystick)).Calibrate(joystick, axes);
    }
    return axes;
}

uint32_t PedalButtons(uint32_t port) {
    SDL_Joystick* joystick = WheelForPort(port);
    if (joystick == nullptr) {
        if (port < PAD_CHANMAX) {
            g_inputStates[port] = InputState{};
        }
        return 0;
    }
    auto& state = StateForPort(port, joystick);
    auto& input = InputFor(state);
    const auto axes = RuntimeConfigFile::PedalsForWheel(input.layoutKey);
    const auto pedals = input.ReadPedals(joystick, axes);
    if (!input.ambiguous) {
        state.setupHintUntil = {};
    } else if (!g_inputBlocked && state.setupHintUntil == Clock::time_point{}) {
        state.setupHintUntil = Clock::now() + std::chrono::seconds(12);
    }
    const uint32_t pressed = (pedals.accelerator ? PAD_BUTTON_A : 0) | (pedals.brake ? PAD_BUTTON_B : 0);
    if (g_inputBlocked) {
        state.suppressedPedals = pressed;
        return 0;
    }
    state.suppressedPedals &= pressed;
    return pressed & ~state.suppressedPedals;
}

int32_t ShapeSteering(uint32_t port, int32_t stickX) {
    SDL_Joystick* joystick = WheelForPort(port);
    if (joystick == nullptr) {
        return stickX;
    }
    SDL_Gamepad* gamepad = SDL_GetGamepadFromID(SDL_GetJoystickID(joystick));
    if (gamepad == nullptr) {
        return stickX;
    }
    int32_t raw = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX);
    auto& state = StateForPort(port, joystick);
    const bool centered = std::abs(raw) <= kWheelStickDeadZone;
    if (g_inputBlocked) {
        state.suppressSteering = !centered;
        return 0;
    }
    if (centered) {
        state.suppressSteering = false;
        return 0;
    }
    if (state.suppressSteering) {
        return 0;
    }
    const int32_t range = (raw > 0 ? 32767 : 32768) - kWheelStickDeadZone;
    raw = raw > 0 ? raw - kWheelStickDeadZone : raw + kWheelStickDeadZone;
    const int64_t scaled = static_cast<int64_t>(raw) * g_steering * 127 / (100 * range);
    return static_cast<int32_t>(std::clamp<int64_t>(scaled, -127, 127));
}

void SetInputBlocked(bool blocked) {
    // Snapshot held raw inputs at both transitions, including when no guest
    // PADRead happened while the overlay was open. Require release to re-arm.
    if (blocked || g_inputBlocked) {
        g_inputBlocked = true;
        for (uint32_t port = 0; port < PAD_CHANMAX; ++port) {
            PedalButtons(port);
            ShapeSteering(port, 0);
        }
    }
    g_inputBlocked = blocked;
    if (blocked && g_session.active) StopVibration();
}

} // namespace wheel_ffb
