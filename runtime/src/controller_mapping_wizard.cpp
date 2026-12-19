#include "controller_mapping_wizard.h"
#include "controller_mapping_rules.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "wheel_ffb.h"

#include <imgui.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_platform.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace controller_mapping_wizard {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int16_t kStickThreshold = 16000;
constexpr int16_t kPressThreshold = 10000;
constexpr int16_t kExtremeRestZone = 24000;
constexpr auto kCaptureDebounce = std::chrono::milliseconds(350);

enum class StepKind {
    Button,
    Trigger,
    Stick,
};

struct Step {
    const char* mappingKey;
    const char* prompt;
    StepKind kind;
};

// Prompts describe what the control does in-game; the SDL fields land on the
// right GC controls through pad.cpp's "standard" defaults (Z lives on
// rightshoulder, L/R on the trigger axes).
constexpr std::array<Step, 16> kSteps = {{
    {"a", "Press the button for A (accelerate / select)", StepKind::Button},
    {"b", "Press the button for B (brake / back)", StepKind::Button},
    {"x", "Press the button for X", StepKind::Button},
    {"y", "Press the button for Y", StepKind::Button},
    {"start", "Press the button for pause (Start)", StepKind::Button},
    {"rightshoulder", "Press the button for rear view (Z)", StepKind::Button},
    {"lefttrigger", "Press or pull the control for using items (L)", StepKind::Trigger},
    {"righttrigger", "Press or pull the control for hop / drift (R)", StepKind::Trigger},
    {"dpup", "Press D-pad Up", StepKind::Button},
    {"dpdown", "Press D-pad Down", StepKind::Button},
    {"dpleft", "Press D-pad Left", StepKind::Button},
    {"dpright", "Press D-pad Right", StepKind::Button},
    {"leftx", "Steer LEFT (Control Stick)", StepKind::Stick},
    {"lefty", "Move the Control Stick UP", StepKind::Stick},
    {"rightx", "Move the C-Stick LEFT (or Skip)", StepKind::Stick},
    {"righty", "Move the C-Stick UP (or Skip)", StepKind::Stick},
}};

struct WizardState {
    bool active = false;
    bool wheel = false;
    bool calibratingWheel = false;
    std::string originalMapping;
    SDL_JoystickID instance = 0;
    SDL_Joystick* joystick = nullptr;
    bool ownsJoystick = false;
    std::string deviceName;
    size_t stepIndex = 0;
    std::array<std::optional<std::string>, kSteps.size()> bindings{};
    std::vector<int16_t> axisBaseline;
    Clock::time_point acceptAfter{};
    std::string status;
};

WizardState g_wizard;

std::vector<std::string> g_userMappings;
std::vector<std::string> g_builtinMappedGuids;

constexpr const char* kWheelMappingFields =
    "a:b0,b:b2,x:b1,y:b3,rightshoulder:b7,lefttrigger:b5,righttrigger:b4,start:b9,back:b8,"
    "dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,leftx:a0,";
// Mappings SDL does not ship for this platform, from the community
// SDL_GameControllerDB. SDL only knows the raphnet Wii Classic adapter on
// Linux, so elsewhere it went through the wizard, which bound the analog L/R
// axes as triggers that read half pulled at rest.
constexpr const char* kBuiltinMappings[] = {
#if defined(_WIN32)
    "030000009b2800002b00000000000000,Raphnet Wii Classic Adapter,a:b1,b:b4,back:b2,dpdown:b13,dpleft:b14,dpright:b15,dpup:b12,guide:b10,leftshoulder:b6,lefttrigger:b8,leftx:a0,lefty:a1,rightshoulder:b7,righttrigger:b9,rightx:a3,righty:a4,start:b3,x:b0,y:b5,",
    "030000009b2800002c00000000000000,Raphnet Wii Classic Adapter,a:b1,b:b4,back:b2,dpdown:b13,dpleft:b14,dpright:b15,dpup:b12,guide:b10,leftshoulder:b6,lefttrigger:b8,leftx:a0,lefty:a1,rightshoulder:b7,righttrigger:b9,rightx:a3,righty:a4,start:b3,x:b0,y:b5,",
    "030000009b2800008000000000000000,Raphnet Wii Classic Adapter,a:b1,b:b4,back:b2,dpdown:b13,dpleft:b14,dpright:b15,dpup:b12,guide:b10,leftshoulder:b6,lefttrigger:b8,leftx:a0,lefty:a1,rightshoulder:b7,righttrigger:b9,rightx:a3,righty:a4,start:b3,x:b0,y:b5,",
#elif defined(__APPLE__)
    "030000009b2800008000000022020000,Raphnet Wii Classic Adapter,a:b1,b:b4,back:b2,dpdown:b13,dpleft:b14,dpright:b15,dpup:b12,guide:b10,leftshoulder:b6,lefttrigger:b8,leftx:a0,lefty:a1,rightshoulder:b7,righttrigger:b9,rightx:a3,righty:a4,start:b3,x:b0,y:b5,",
#endif
    nullptr,
};

bool HasBuiltinMapping(std::string_view guid) {
    for (const char* mapping : kBuiltinMappings) {
        if (mapping != nullptr &&
            controller_mapping_rules::SameDeviceGuid(controller_mapping_rules::MappingGuid(mapping), guid)) {
            return true;
        }
    }
    return false;
}

std::filesystem::path MappingDbPath() {
    return RuntimeConfigFile::ApplicationDataDirectory() / "gamecontrollerdb.txt";
}

std::string GuidString(SDL_JoystickID instance) {
    char buf[33] = {};
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(instance), buf, sizeof(buf));
    return buf;
}

bool BindingUsed(const std::string& value) {
    return std::any_of(g_wizard.bindings.begin(), g_wizard.bindings.end(),
                       [&](const std::optional<std::string>& b) { return b && *b == value; });
}

void SnapshotAxes() {
    g_wizard.axisBaseline.clear();
    const int axes = SDL_GetNumJoystickAxes(g_wizard.joystick);
    for (int i = 0; i < axes; ++i) {
        g_wizard.axisBaseline.push_back(SDL_GetJoystickAxis(g_wizard.joystick, i));
    }
}

void AdvanceStep(std::optional<std::string> value) {
    g_wizard.bindings[g_wizard.stepIndex] = std::move(value);
    ++g_wizard.stepIndex;
    g_wizard.acceptAfter = Clock::now() + kCaptureDebounce;
    if (!g_wizard.wheel) SnapshotAxes();
}

void StopWizard() {
    if (g_wizard.ownsJoystick && g_wizard.joystick != nullptr) {
        SDL_CloseJoystick(g_wizard.joystick);
    }
    g_wizard = WizardState{};
}

void StartWizard(SDL_JoystickID instance) {
    StopWizard();
    SDL_Joystick* joystick = nullptr;
    bool owns = false;
    if (SDL_Gamepad* gamepad = SDL_GetGamepadFromID(instance)) {
        joystick = SDL_GetGamepadJoystick(gamepad);
    } else {
        joystick = SDL_OpenJoystick(instance);
        owns = true;
    }
    if (joystick == nullptr) {
        RT_LOG(RT_TAG_CONFIG) << "controller wizard: failed to open joystick " << instance << ": "
                              << SDL_GetError() << std::endl;
        return;
    }
    g_wizard.active = true;
    g_wizard.instance = instance;
    g_wizard.joystick = joystick;
    g_wizard.ownsJoystick = owns;
    const char* name = SDL_GetJoystickNameForID(instance);
    g_wizard.deviceName = name != nullptr ? name : "Controller";
    g_wizard.acceptAfter = Clock::now() + kCaptureDebounce;
    // Keep the wheel calibration across steps so releasing a pedal cannot bind it again.
    g_wizard.wheel = wheel_ffb::IsWheelInstance(instance);
    g_wizard.calibratingWheel = g_wizard.wheel;
    if (g_wizard.wheel) {
        if (char* mapping = SDL_GetGamepadMappingForID(instance)) {
            g_wizard.originalMapping = mapping;
            SDL_free(mapping);
        }
    } else {
        SnapshotAxes();
    }
}

std::string BuildMappingString() {
    std::string name = g_wizard.deviceName;
    std::replace(name.begin(), name.end(), ',', ' ');
    std::string mapping = GuidString(g_wizard.instance) + "," + name + ",";
    for (size_t i = 0; i < kSteps.size(); ++i) {
        if (g_wizard.bindings[i]) {
            mapping += std::string(kSteps[i].mappingKey) + ":" + *g_wizard.bindings[i] + ",";
        }
    }
    if (g_wizard.wheel) {
        mapping = controller_mapping_rules::KeepSkippedBindings(std::move(mapping), g_wizard.originalMapping);
    }
    mapping += std::string("platform:") + SDL_GetPlatform() + ",";
    return mapping;
}

constexpr std::string_view kWheelLayoutMarker = "# wiicompiled wheel ";

bool PersistMapping(const std::string& guid, const std::string& mapping) {
    const std::string marker = std::string(kWheelLayoutMarker) + guid;
    const std::filesystem::path path = MappingDbPath();
    std::string contents;
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind(guid + ",", 0) != 0 && RuntimeConfigFile::Trim(line) != marker) {
                contents += line;
                contents += '\n';
            }
        }
        if (in.bad() || !in.eof()) return false;
    }
    if (ec) return false;
    if (g_wizard.wheel && HasBuiltinMapping(guid)) contents += marker + '\n';
    contents += mapping;
    contents += '\n';
    return RuntimeHostFile::WriteAtomically(path, contents);
}

void FinishWizard() {
    const std::string guid = GuidString(g_wizard.instance);
    const std::string mapping = BuildMappingString();
    if (SDL_AddGamepadMapping(mapping.c_str()) < 0) {
        g_wizard.status = std::string("Failed to apply mapping: ") + SDL_GetError();
        RT_LOG(RT_TAG_CONFIG) << "controller wizard: " << g_wizard.status << " (" << mapping << ")"
                              << std::endl;
        return;
    }
    if (std::find(g_userMappings.begin(), g_userMappings.end(), mapping) == g_userMappings.end()) {
        g_userMappings.push_back(mapping);
    }
    // The SDL remapped event may arrive next frame; discard cached pedal bindings now.
    wheel_ffb::NotifyControllersChanged();
    if (!PersistMapping(guid, mapping)) {
        const auto path = MappingDbPath();
        g_wizard.status = "Failed to save mapping to " + RuntimeConfigFile::PathToUtf8(path);
#ifdef _WIN32
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) && !ec && RuntimeHostFile::HasRecoveryBackup(path, ec)) {
            g_wizard.status += ". Check for a gamecontrollerdb.txt.tmp-*.bak backup and restore your mappings before retrying.";
        }
#endif
        RT_LOG(RT_TAG_CONFIG) << "controller wizard: " << g_wizard.status << std::endl;
        return;
    }
    RT_LOG(RT_TAG_CONFIG) << "controller wizard: applied mapping " << mapping << std::endl;
    StopWizard();
}

struct SetupCandidate {
    SDL_JoystickID id;
    std::string name;
    bool incompleteMapping;
    bool wheelLayout = false;
};

// A device needs setup when SDL has no gamepad mapping for it at all, or when
// the mapping it matched lacks the required stick axes even though the hardware
// reports them (SDL's built-in raphnet WUSBMote entry is button-only). Wheels only
// need a steering axis; all of their layouts remain available to customize.
std::vector<SetupCandidate> CollectCandidates() {
    std::vector<SetupCandidate> candidates;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    if (ids == nullptr) {
        return candidates;
    }
    for (int i = 0; i < count; ++i) {
        const SDL_JoystickID id = ids[i];
        const char* rawName = SDL_GetJoystickNameForID(id);
        const std::string name = rawName != nullptr ? rawName : "Unknown controller";
        if (!SDL_IsGamepad(id)) {
            candidates.push_back({id, name, false});
            continue;
        }
        const bool isWheel = wheel_ffb::IsWheelInstance(id);
        char* mapping = SDL_GetGamepadMappingForID(id);
        if (mapping == nullptr) {
            if (isWheel) {
                candidates.push_back({id, name, true});
            }
            continue;
        }
        const std::string mappingStr = mapping;
        SDL_free(mapping);
        const bool hasStick = mappingStr.find("leftx:") != std::string::npos &&
                              (isWheel || mappingStr.find("lefty:") != std::string::npos);
        if (isWheel) {
            candidates.push_back({id, name, !hasStick, hasStick});
            continue;
        }
        SDL_Gamepad* gamepad = SDL_GetGamepadFromID(id);
        SDL_Joystick* joystick = gamepad != nullptr ? SDL_GetGamepadJoystick(gamepad) : nullptr;
        if (!hasStick && joystick != nullptr && SDL_GetNumJoystickAxes(joystick) >= 2) {
            candidates.push_back({id, name, true});
        }
    }
    SDL_free(ids);
    return candidates;
}

void HandleButtonDown(const SDL_JoyButtonEvent& event) {
    const Step& step = kSteps[g_wizard.stepIndex];
    if (step.kind == StepKind::Stick) {
        return;
    }
    const std::string value = "b" + std::to_string(event.button);
    if (BindingUsed(value)) {
        g_wizard.status = "That button is already bound";
        return;
    }
    g_wizard.status.clear();
    AdvanceStep(value);
}

void HandleHatMotion(const SDL_JoyHatEvent& event) {
    const Step& step = kSteps[g_wizard.stepIndex];
    if (step.kind == StepKind::Stick) {
        return;
    }
    // Only single-direction presses bind cleanly; diagonals are ignored.
    if (event.value != SDL_HAT_UP && event.value != SDL_HAT_RIGHT && event.value != SDL_HAT_DOWN &&
        event.value != SDL_HAT_LEFT) {
        return;
    }
    const std::string value =
        "h" + std::to_string(event.hat) + "." + std::to_string(static_cast<int>(event.value));
    if (BindingUsed(value)) {
        g_wizard.status = "That direction is already bound";
        return;
    }
    g_wizard.status.clear();
    AdvanceStep(value);
}

bool AxisBindingConflicts(const std::string& value, const std::string& axis, bool allowSplit) {
    if (allowSplit && (value[0] == '+' || value[0] == '-')) {
        return BindingUsed(value) || BindingUsed(axis) || BindingUsed(axis + "~");
    }
    return BindingUsed(axis) || BindingUsed(axis + "~") || BindingUsed("+" + axis) ||
           BindingUsed("-" + axis);
}

void HandleAxisMotion(const SDL_JoyAxisEvent& event) {
    const Step& step = kSteps[g_wizard.stepIndex];
    const bool wheel = g_wizard.wheel;
    if (step.kind == StepKind::Button && !wheel) return;
    if (event.axis >= g_wizard.axisBaseline.size()) {
        return;
    }
    const int16_t baseline = g_wizard.axisBaseline[event.axis];
    const int32_t delta = static_cast<int32_t>(event.value) - static_cast<int32_t>(baseline);
    const int16_t threshold = step.kind == StepKind::Stick ? kStickThreshold : kPressThreshold;
    if (std::abs(delta) < threshold) {
        return;
    }
    const bool restsAtExtreme = std::abs(static_cast<int32_t>(baseline)) > kExtremeRestZone;
    if (wheel && step.kind == StepKind::Stick && restsAtExtreme) {
        g_wizard.status = "That control rests at an extreme, like a pedal; use the wheel or a stick";
        return;
    }
    const std::string axis = "a" + std::to_string(event.axis);
    std::string value;
    if (step.kind == StepKind::Stick) {
        value = delta > 0 ? axis + "~" : axis;
    } else if (step.kind == StepKind::Trigger) {
        value = controller_mapping_rules::TriggerAxisBinding(event.axis, baseline, delta);
    } else {
        if (!controller_mapping_rules::PedalActivated(event.value, delta)) {
            g_wizard.status = "Press fully. If it does not register, recalibrate the pedal.";
            return;
        }
        value = controller_mapping_rules::PedalBinding(event.axis, delta);
    }
    if (AxisBindingConflicts(value, axis, wheel && !restsAtExtreme)) {
        g_wizard.status = "That axis is already bound";
        return;
    }
    g_wizard.status.clear();
    AdvanceStep(value);
}

} // namespace

void LoadPersistedMappings() {
    for (const char* mapping : kBuiltinMappings) {
        if (mapping != nullptr && SDL_AddGamepadMapping(mapping) < 0) {
            RT_LOG(RT_TAG_CONFIG) << "controller: rejected built-in mapping: " << mapping << " ("
                                  << SDL_GetError() << ")" << std::endl;
        }
    }
    std::ifstream in(MappingDbPath());
    if (!in) {
        return;
    }
    std::string line;
    int added = 0;
    std::string wheelGuid;
    while (std::getline(in, line)) {
        const std::string trimmed = RuntimeConfigFile::Trim(line);
        const auto guid = controller_mapping_rules::MappingGuid(trimmed);
        const bool customized = !wheelGuid.empty() && guid == wheelGuid;
        wheelGuid.clear();
        if (trimmed.starts_with(kWheelLayoutMarker)) {
            wheelGuid = trimmed.substr(kWheelLayoutMarker.size());
            continue;
        }
        if (trimmed.empty() || trimmed[0] == '#') continue;
        // Keep old adapter mappings suppressed unless saved by the wheel wizard.
        if (!customized && HasBuiltinMapping(guid)) {
            RT_LOG(RT_TAG_CONFIG) << "gamecontrollerdb.txt: using the built-in mapping instead of: "
                                  << trimmed << std::endl;
            continue;
        }
        if (SDL_AddGamepadMapping(trimmed.c_str()) >= 0) {
            g_userMappings.push_back(trimmed);
            ++added;
        } else {
            RT_LOG(RT_TAG_CONFIG) << "gamecontrollerdb.txt: rejected mapping: " << trimmed
                                  << " (" << SDL_GetError() << ")" << std::endl;
        }
    }
    if (added > 0) {
        RT_LOG(RT_TAG_CONFIG) << "gamecontrollerdb.txt: applied " << added << " custom mapping"
                              << (added == 1 ? "" : "s") << std::endl;
    }
}

void ApplyBuiltinWheelMappings() {
    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    if (ids == nullptr) {
        return;
    }
    for (int i = 0; i < count; ++i) {
        if (!wheel_ffb::HasBuiltinLayout(ids[i])) {
            continue;
        }
        const std::string guid = GuidString(ids[i]);
        if (std::find(g_builtinMappedGuids.begin(), g_builtinMappedGuids.end(), guid) !=
            g_builtinMappedGuids.end()) continue;
        if (char* active = SDL_GetGamepadMappingForID(ids[i])) {
            using namespace controller_mapping_rules;
            const auto fields = MappingFields(active);
            const bool customized = std::any_of(g_userMappings.begin(), g_userMappings.end(),
                [&](const auto& saved) {
                    return SameDeviceGuid(MappingGuid(saved), guid) && MappingFields(saved) == fields;
                });
            SDL_free(active);
            if (customized) continue;
        }
        const char* rawName = SDL_GetJoystickNameForID(ids[i]);
        std::string name = rawName != nullptr ? rawName : "Racing Wheel";
        std::replace(name.begin(), name.end(), ',', ' ');
        const std::string mapping = guid + "," + name + "," + kWheelMappingFields +
                                    "platform:" + SDL_GetPlatform() + ",";
        if (SDL_AddGamepadMapping(mapping.c_str()) < 0) {
            RT_LOG(RT_TAG_CONFIG) << "wheel profile: rejected for " << name << ": " << SDL_GetError()
                                  << std::endl;
            continue;
        }
        g_builtinMappedGuids.push_back(guid);
        RT_LOG(RT_TAG_CONFIG) << "wheel profile: applied built-in layout for " << name << std::endl;
    }
    SDL_free(ids);
}

void HandleSdlEvent(const SDL_Event& event) {
    if (event.type == SDL_EVENT_JOYSTICK_ADDED) {
        ApplyBuiltinWheelMappings();
    }
    if (!g_wizard.active) {
        return;
    }
    if (event.type == SDL_EVENT_JOYSTICK_REMOVED && event.jdevice.which == g_wizard.instance) {
        StopWizard();
        return;
    }
    if (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode == SDL_SCANCODE_ESCAPE) {
        StopWizard();
        return;
    }
    if (g_wizard.stepIndex >= kSteps.size()) {
        return;
    }
    if (g_wizard.calibratingWheel || Clock::now() < g_wizard.acceptAfter) {
        return;
    }
    switch (event.type) {
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
        if (event.jbutton.which == g_wizard.instance) {
            HandleButtonDown(event.jbutton);
        }
        break;
    case SDL_EVENT_JOYSTICK_HAT_MOTION:
        if (event.jhat.which == g_wizard.instance) {
            HandleHatMotion(event.jhat);
        }
        break;
    case SDL_EVENT_JOYSTICK_AXIS_MOTION:
        if (event.jaxis.which == g_wizard.instance) {
            HandleAxisMotion(event.jaxis);
        }
        break;
    default:
        break;
    }
}

static void DrawSetupCandidate(const SetupCandidate& candidate, const char* action, const char* hint) {
    ImGui::PushID(static_cast<int>(candidate.id));
    ImGui::TextUnformatted(candidate.name.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton(action)) StartWizard(candidate.id);
    if (hint && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", hint);
    ImGui::PopID();
}

void DrawSetupList() {
    const std::vector<SetupCandidate> candidates = CollectCandidates();
    if (candidates.empty()) {
        return;
    }
    bool hasWheels = false;
    bool needsSetup = false;
    for (const auto& candidate : candidates) {
        if (!candidate.wheelLayout) {
            needsSetup = true;
            continue;
        }
        if (!hasWheels) ImGui::SeparatorText("Racing wheels");
        hasWheels = true;
        DrawSetupCandidate(candidate, "Customize", "Center the wheel and release all pedals and buttons before starting.");
    }
    if (!needsSetup) return;

    ImGui::SeparatorText("Unrecognized controllers");
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 380.0f);
    ImGui::TextDisabled(
        "Set up devices without a usable mapping by pressing each control when asked. "
        "Center sticks and steering, and release buttons and pedals before starting.");
    ImGui::PopTextWrapPos();
    for (const auto& candidate : candidates) {
        if (candidate.wheelLayout) continue;
        DrawSetupCandidate(candidate, candidate.incompleteMapping ? "Fix mapping" : "Set up",
                           candidate.incompleteMapping ? "SDL matched a mapping without all required stick axes" : nullptr);
    }
}

void Draw() {
    if (!g_wizard.active) {
        return;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x + viewport->Size.x * 0.5f,
                                   viewport->Pos.y + viewport->Size.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_Appearing);
    bool open = true;
    if (ImGui::Begin("Controller setup", &open,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::TextUnformatted(g_wizard.deviceName.c_str());
        ImGui::Separator();
        if (g_wizard.calibratingWheel) {
            ImGui::TextWrapped("Press and release each pedal. Center the wheel and leave the pedals released.");
            if (ImGui::Button("Continue")) {
                SnapshotAxes();
                g_wizard.calibratingWheel = false;
                g_wizard.acceptAfter = Clock::now() + kCaptureDebounce;
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) open = false;
        } else if (g_wizard.stepIndex < kSteps.size()) {
            ImGui::Text("Step %d of %d", static_cast<int>(g_wizard.stepIndex + 1),
                        static_cast<int>(kSteps.size()));
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 400.0f);
            ImGui::TextUnformatted(kSteps[g_wizard.stepIndex].prompt);
            ImGui::PopTextWrapPos();
            if (g_wizard.wheel && kSteps[g_wizard.stepIndex].kind == StepKind::Button) {
                ImGui::TextDisabled("You can also press a pedal for this step.");
            }
            ImGui::Spacing();
            if (ImGui::Button("Skip")) {
                g_wizard.status.clear();
                AdvanceStep(std::nullopt);
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(g_wizard.stepIndex == 0);
            if (ImGui::Button("Back")) {
                --g_wizard.stepIndex;
                g_wizard.bindings[g_wizard.stepIndex].reset();
                g_wizard.status.clear();
                g_wizard.acceptAfter = Clock::now() + kCaptureDebounce;
                if (!g_wizard.wheel) SnapshotAxes();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                open = false;
            }
        } else {
            const size_t boundCount =
                std::count_if(g_wizard.bindings.begin(), g_wizard.bindings.end(),
                              [](const std::optional<std::string>& b) { return b.has_value(); });
            ImGui::Text("Captured %d of %d controls.", static_cast<int>(boundCount),
                        static_cast<int>(kSteps.size()));
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 400.0f);
            ImGui::TextDisabled("Save applies the mapping now and remembers it for future launches.");
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            const auto mapping = g_wizard.wheel ? BuildMappingString() : std::string{};
            const bool needsSteering = g_wizard.wheel && !controller_mapping_rules::HasSteering(mapping);
            const bool needsPedals = g_wizard.wheel && controller_mapping_rules::IncompletePedals(
                mapping, g_wizard.originalMapping, g_wizard.bindings[0] && g_wizard.bindings[1]);
            if (needsSteering) ImGui::TextDisabled("Go back and bind steering before saving.");
            if (needsPedals) ImGui::TextWrapped("Pedal bindings replace automatic pedals. Go back and bind both A and B.");
            ImGui::BeginDisabled(boundCount == 0 || needsSteering || needsPedals);
            if (ImGui::Button("Save")) {
                FinishWizard();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Back")) {
                --g_wizard.stepIndex;
                g_wizard.bindings[g_wizard.stepIndex].reset();
                g_wizard.acceptAfter = Clock::now() + kCaptureDebounce;
                if (!g_wizard.wheel) SnapshotAxes();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                open = false;
            }
        }
        if (!g_wizard.status.empty()) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 400.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.3f, 1.0f), "%s", g_wizard.status.c_str());
            ImGui::PopTextWrapPos();
        }
    }
    ImGui::End();
    if (!open && g_wizard.active) {
        StopWizard();
    }
}

bool IsActive() { return g_wizard.active; }

} // namespace controller_mapping_wizard
