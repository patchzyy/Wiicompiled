#include "wiimote_host.h"

#include "controller_button_names.h"
#include "controller_mapping_rules.h"
#include "controller_speakers.h"
#include "input_bindings.h"
#include "netplay_clock.h"
#include "netplay_input.h"
#include "netplay_session.h"
#include "physical_remotes.h"
#include "remote_client.h"
#include "replay.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "settings_overlay.h"
#include "virtual_remote.h"
#include "wiimote_extension.h"

#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_video.h>
#include <aurora/aurora.h>
#include <xxhash.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" bool PAD_HLE_RumbleEnabled();

namespace aurora::window {
bool get_present_aspect_ratio(float& aspect) noexcept;
}

namespace aurora::gamepad {
bool get_mouse_pointer(float* x, float* y) noexcept;
Sint32 get_instance_for_player(uint32_t player) noexcept;
void set_session_gamepad(std::optional<SDL_JoystickID> instance) noexcept;
void controller_rumble(uint32_t instance, uint16_t low, uint16_t high, uint16_t duration_ms) noexcept;
}

namespace Wiimote {
namespace HostDetail {

using Clock = std::chrono::steady_clock;

bool g_enabled = false;
std::array<bool, Bluetooth::kRemoteSlots> g_useMouse{};
std::atomic<IrPointer> g_mouse{};
std::atomic<bool> g_autoPair{true};
RemoteBackend* client = nullptr;

using Source = Netplay::InputDetail::LocalController::Source;
Netplay::InputDetail::LocalController localController;
std::atomic<SDL_JoystickID> localPad{};
Netplay::InputDetail::PhysicalSource physicalSource;
std::atomic<bool> localRumble{false};

RemoteBackend& Backend() { return client ? *client : PhysicalRemotes(); }

// only the guest thread touches the sensor bar power
constexpr uint32_t kSensorBarPower = 1u << 8;
uint32_t g_sensorBar = 0;

IrPointer SensorBarPointer(IrPointer pointer) {
    return pointer.x >= 0 && (g_sensorBar & kSensorBarPower) ? pointer : IrPointer{};
}

IrPointer MousePointer() {
    auto* window = aurora_get_window();
    if (!window || InputBindings::InputBlocked() || SDL_GetMouseFocus() != window ||
        SDL_GetKeyboardFocus() != window || SDL_GetWindowRelativeMouseMode(window) ||
        (SDL_GetWindowFlags(window) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED))) return {};

    float x, y, aspect;
    // aurora's default pointer uses the source texture. a forced aspect overrides that fit.
    if (!aurora::window::get_present_aspect_ratio(aspect)) {
        return aurora::gamepad::get_mouse_pointer(&x, &y) ? IrPointer::FromScreen(x, y) : IrPointer{};
    }
    const auto size = aurora_get_window_size();
    if (!size.width || !size.height) return {};
    SDL_GetMouseState(&x, &y);
    return IrPointer::FromSurface(x * size.native_fb_width / size.width, y * size.native_fb_height / size.height,
                                  size.native_fb_width, size.native_fb_height, aspect);
}

controller_mapping_rules::GamepadIds gamepadIds;
controller_mapping_rules::NetplayGamepad netplayGamepad;
std::atomic<uint8_t> parkedPorts{};
bool trackGamepads = false;

std::string GamepadGuid(uint32_t instance) {
    char guid[33]{};
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(instance), guid, sizeof(guid));
    return guid;
}

void RefreshNetplayGamepad() {
    // include pads awaiting their SDL add event, even before aurora opens them.
    int count = 0;
    auto* ids = SDL_GetGamepads(&count);
    const auto& selector = localController.deviceId;
    netplayGamepad.Refresh(selector, ids, ids ? count : 0, [&](uint32_t instance) {
        auto key = GamepadGuid(instance);
        if (selector.find('@') != selector.npos) {
            if (const char* path = SDL_GetGamepadPathForID(instance); path && *path)
                key += "@" + std::to_string(XXH3_64bits(path, std::string_view(path).size()));
        }
        return key;
    });
    SDL_free(ids);
}

void RefreshGamepadIds() {
    static std::vector<uint32_t> instances;
    instances.clear();
    const auto count = PADCount();
    for (uint32_t i = 0; i < count; ++i)
        if (auto* pad = PADGetSDLGamepadForIndex(i)) instances.push_back(SDL_GetGamepadID(pad));
    if (gamepadIds.Refresh(instances, GamepadGuid) && Netplay::Active()) RefreshNetplayGamepad();
}

int GamepadIndex(size_t slot, const std::string& id, const std::string& name = {}) {
    if (id.empty() && name.empty()) {
        const int index = PADGetIndexForPort(slot);
        return index < 0 && slot < PADCount() ? static_cast<int>(slot) : index;
    }
    const auto count = PADCount();
    auto matches = [&](SDL_Gamepad* pad) {
        if (Netplay::Active()) return netplayGamepad.Matches(SDL_GetGamepadID(pad)) && SDL_GamepadConnected(pad);
        if (id.empty()) {
            const char* label = SDL_GetGamepadName(pad);
            return label && name == label;
        }
        return gamepadIds.Get(SDL_GetGamepadID(pad)) == id;
    };
    for (uint32_t i = 0; i < count; ++i) {
        auto* pad = PADGetSDLGamepadForIndex(i);
        if (pad && matches(pad)) return static_cast<int>(i);
    }
    return -1;
}

// sample on the event thread, so no borrowed sdl handle survives hotplug
struct MappedRemote {
    explicit MappedRemote(Extension type) : extension(type) { protocol.Reset(type); }

    void Sample(SDL_Gamepad* pad, bool useMouse) {
        const bool blocked = InputBindings::InputBlocked();
        auto value = [&](const char* key) {
            const auto it = bindings.find(key);
            if (blocked || it == bindings.end()) return 0.f;
            const auto& [first, second] = it->second;
            const auto v = std::max(InputBindings::ReadNative(pad, first), InputBindings::ReadNative(pad, second));
            return v < 0.12f ? 0.f : v;
        };
        auto next = MapRemoteInput(extension, value, pointer && !blocked && !useMouse, NowUs());
        if (useMouse && !blocked) next.pointer = g_mouse.load();
        const bool mouseOnly = useMouse && !g_enabled && !pad && device.empty() && deviceId.empty();
        if (mouseOnly && next.pointer.x >= 0) {
            const auto buttons = SDL_GetMouseState(nullptr, nullptr);
            if (buttons & SDL_BUTTON_LMASK) next.buttons |= 0x08;
            if (buttons & SDL_BUTTON_RMASK) next.buttons |= 0x04;
        }
        const bool pressed = AnyButtonDown(next, extension);
        const bool present = pad || mouseOnly;
        std::lock_guard lock(mutex);
        if (present && (!connected || (pressed && !held && asleep))) {
            asleep = false;
            wake = true;
        }
        connected = present;
        held = pressed;
        input = next;
    }

    static uint64_t NowUs() {
        return std::chrono::duration_cast<std::chrono::microseconds>(Netplay::Clock::Now().time_since_epoch()).count();
    }

    RemoteInput GuestInput() const {
        auto sample = input;
        sample.pointer = SensorBarPointer(input.pointer);
        return sample;
    }

    Extension extension;
    std::string device, deviceId;
    bool exclusive = false;
    bool preferPad = false;
    bool remotePlayed = false;
    std::atomic<bool> reserved{false};
    std::atomic<bool> active{false};
    std::atomic<int> exclusivePort{-1};
    bool pointer = false;
    std::map<std::string, std::array<uint32_t, 2>, std::less<>> bindings;
    std::mutex mutex;
    RemoteInput input;
    VirtualRemote protocol;
    Bluetooth::LinkState link = Bluetooth::LinkState::Down;
    bool connected = false, asleep = false, held = false, wake = false;
};

std::array<std::unique_ptr<MappedRemote>, Bluetooth::kRemoteSlots> mappings;

MappedRemote* Mapped(size_t slot) {
    return slot < mappings.size() && mappings[slot] && mappings[slot]->active ? mappings[slot].get() : nullptr;
}

uint8_t ReservedSlots() {
    uint8_t mask = 0;
    for (size_t i = 0; i < mappings.size(); ++i)
        if (mappings[i] && mappings[i]->reserved) mask |= 1u << i;
    return mask;
}

class GameHost final : public Bluetooth::RemoteHost {
public:
    bool IsAttached(size_t slot) const override;
    bool ConsumeWake(size_t slot) override;
    bool PopInputReport(size_t slot, std::vector<uint8_t>& report) override;
    void SendOutputReport(size_t slot, const uint8_t* report, size_t size) override;
    void OnLinkStateChanged(size_t slot, Bluetooth::LinkState state) override;
    void OnSniffInterval(size_t slot, uint16_t slots) override;
    void OnGuestDisconnect(size_t slot) override;
    void OnGuestInquiry(bool active) override;
    const char* DeviceName(size_t slot) const override;

private:
    bool ReadPhysical(size_t slot, std::vector<uint8_t>& report);
    std::array<ExtensionState, Bluetooth::kRemoteSlots> m_extensions{};
    std::array<bool, Bluetooth::kRemoteSlots> m_rumble{};
    std::array<MouseIrReports, Bluetooth::kRemoteSlots> m_mouseReports{};
};

void SampleMapped(size_t slot) {
    const auto& mapped = mappings[slot];
    const int index = GamepadIndex(slot, mapped->deviceId, mapped->device);
    auto* pad = index < 0 ? nullptr : PADGetSDLGamepadForIndex(index);
    mapped->Sample(pad, g_useMouse[slot]);
    ControllerSpeakers::SetPad(slot, pad);
    if (localController.source == Source::Mapped) {
        // keep the slot reserved while the selected gamepad is unplugged.
        mapped->reserved = true;
        mapped->active = true;

        // keep the sdl handle on the event thread and bound rumble across hotplug
        static SDL_JoystickID vibrating = 0;
        static Clock::time_point refresh;
        const auto id = pad ? SDL_GetGamepadID(pad) : 0;
        if (!id) localRumble = false;
        const auto requested = id && localRumble && PAD_HLE_RumbleEnabled() ? id : 0;
        if (vibrating && vibrating != requested) aurora::gamepad::controller_rumble(vibrating, 0, 0, 0);
        if (requested) {
            const auto now = Clock::now();
            if (vibrating != requested || now >= refresh) {
                aurora::gamepad::controller_rumble(requested, 0x8000, 0x8000, 250);
                refresh = now + std::chrono::milliseconds(150);
            }
        }
        vibrating = requested;
        return;
    }
    int port = -1;
    if (mapped->exclusive && pad) {
        for (int i = 0; i < PAD_CHANMAX; ++i)
            if (PADGetIndexForPort(i) == index) port = i;
    }
    std::lock_guard lock(mapped->mutex);
    if (mapped->link == Bluetooth::LinkState::Down && mapped->connected != mapped->active) {
        // reserve before checking so the standalone scanner can't claim the slot in between
        mapped->reserved = mapped->connected;
        const auto remote = Backend().Slot(slot);
        // one that already slept before the game started can't play. the game can still wake one it put to sleep.
        const bool remotePlays = remote.attached && (!remote.asleep || mapped->remotePlayed);
        if (mapped->connected && !mapped->preferPad && remotePlays) {
            mapped->reserved = false;
        } else {
            mapped->active = mapped->connected;
        }
    }
    mapped->exclusivePort = mapped->active ? port : -1;
}

bool GameHost::IsAttached(size_t slot) const {
    if (auto* pad = Mapped(slot)) {
        std::lock_guard lock(pad->mutex);
        return pad->connected && !pad->asleep;
    }
    return Backend().IsAttached(slot);
}

bool GameHost::ConsumeWake(size_t slot) {
    if (auto* pad = Mapped(slot)) {
        std::lock_guard lock(pad->mutex);
        if (!pad->connected || pad->asleep || !pad->wake) return false;
        pad->wake = false;
        return true;
    }
    return Backend().ConsumeWake(slot);
}

bool GameHost::PopInputReport(size_t slot, std::vector<uint8_t>& report) {
    if (auto* pad = Mapped(slot)) {
        std::lock_guard lock(pad->mutex);
        return pad->link == Bluetooth::LinkState::Ready && pad->connected && !pad->asleep &&
               pad->protocol.Pop(report, pad->GuestInput(), MappedRemote::NowUs());
    }
    if (slot >= m_extensions.size()) return false;
    if (!g_useMouse[slot]) return ReadPhysical(slot, report);
    auto read = [this, slot](std::vector<uint8_t>& next) { return ReadPhysical(slot, next); };
    return m_mouseReports[slot].Pop(report, InputBindings::InputBlocked() ? IrPointer{} : SensorBarPointer(g_mouse.load()), read);
}

bool GameHost::ReadPhysical(size_t slot, std::vector<uint8_t>& report) {
    if (!Backend().PopInputReport(slot, report)) return false;
    auto& extension = m_extensions[slot];
    extension.ObserveInput(report.data(), report.size());
    if (InputBindings::InputBlocked()) {
        // clear core buttons while preserving acceleration bits
        if (report.size() >= 3 && report[0] >= 0x20 && report[0] != 0x3D) {
            report[1] &= static_cast<uint8_t>(~(kButtonMask >> 8));
            report[2] &= static_cast<uint8_t>(~kButtonMask);
        }
        extension.Neutralize(report);
    }
    return true;
}

void GameHost::SendOutputReport(size_t slot, const uint8_t* report, size_t size) {
    if (auto* pad = Mapped(slot)) {
        std::lock_guard lock(pad->mutex);
        if (pad->link != Bluetooth::LinkState::Ready) return;
        pad->protocol.Output(report, size, pad->GuestInput());
        if (const auto sound = pad->protocol.TakeSound(); !sound.empty()) ControllerSpeakers::Submit(slot, sound);
        return;
    }
    if (slot >= m_extensions.size() || size == 0) return;
    m_extensions[slot].ObserveOutput(report, size);
    const uint8_t rumble = size >= 2 ? report[1] & 1 : 0;
    const bool rumbleChanged = std::exchange(m_rumble[slot], rumble != 0) != (rumble != 0);
    if (report[0] == 0x18 && ControllerSpeakers::muted) {
        // speaker data can carry the only rumble change
        const uint8_t change[]{0x10, rumble};
        if (rumbleChanged) Backend().SendOutputReport(slot, change, sizeof(change));
        return;
    }
    if (g_useMouse[slot]) {
        m_mouseReports[slot].ObserveOutput(report, size);
        if (size >= 3 && report[0] == 0x12) {
            std::vector<uint8_t> mode(report, report + size);
            mode[1] = m_mouseReports[slot].ReportFlags(mode[2], mode[1]);
            return Backend().SendOutputReport(slot, mode.data(), size);
        }
    }
    Backend().SendOutputReport(slot, report, size);
}

void GameHost::OnLinkStateChanged(size_t slot, Bluetooth::LinkState state) {
    if (slot >= m_extensions.size()) return;
    std::unique_lock<std::mutex> ownership;
    if (const auto& mapped = mappings[slot]) {
        // keep ownership until the backend receives the link change
        ownership = std::unique_lock(mapped->mutex);
        mapped->link = state;
        if (mapped->active) {
            if (state == Bluetooth::LinkState::Down) {
                mapped->protocol.Reset(mapped->extension);
                mapped->wake = !mapped->asleep;
            } else if (state == Bluetooth::LinkState::Ready) {
                RT_LOG(RT_TAG_HLE) << "Mapped Wii Remote connected to the game" << std::endl;
            }
            return;
        }
        mapped->remotePlayed |= state == Bluetooth::LinkState::Ready;
    }
    if (state == Bluetooth::LinkState::Down) {
        m_extensions[slot] = {};
        m_rumble[slot] = false;
        m_mouseReports[slot] = {};
    }
    Backend().OnLinkStateChanged(slot, state);
}

void GameHost::OnSniffInterval(size_t slot, uint16_t slots) {
    if (auto* pad = Mapped(slot)) {
        std::lock_guard lock(pad->mutex);
        pad->protocol.SetSniffInterval(slots);
    }
}

void GameHost::OnGuestDisconnect(size_t slot) {
    if (Mapped(slot)) return Disconnect(slot);
    Backend().OnGuestDisconnect(slot);
}

void GameHost::OnGuestInquiry(bool active) {
    Backend().OnGuestInquiry(active);
}

const char* GameHost::DeviceName(size_t slot) const {
    return Mapped(slot) ? "Nintendo RVL-CNT-01" : Backend().DeviceName(slot);
}

} // namespace HostDetail

using namespace HostDetail;

void ConfigureSdlHints(bool enabled) {
    g_enabled = enabled;
    // a launcher-managed remote stays with the service even if this game opts out
    const char* managed = std::getenv("WIICOMPILED_REMOTE_MANAGED");
    const bool ignore = enabled || (managed && std::string_view(managed) == "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_WII, ignore ? "0" : "1");
    if (ignore) {
        std::string ignored = "0x057e/0x0306,0x057e/0x0330";
        if (const char* existing = SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES); existing && *existing) {
            ignored = std::string(existing) + "," + ignored;
        }
        SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, ignored.c_str());
    }
}

static void AssignGameCubePads() {
    if (Netplay::Active()) {
        if (localController.source != Source::GameCube) return;
        const int index = GamepadIndex(0, localController.deviceId);
        auto* pad = index < 0 ? nullptr : PADGetSDLGamepadForIndex(index);
        const auto id = pad ? SDL_GetGamepadID(pad) : 0;
        if (localPad != id) aurora::gamepad::set_session_gamepad(id);
        // the first capture after hotplug can precede the next overlay draw.
        if (id) settings_overlay::ApplyConfiguredMappings();
        localPad = id;
        return;
    }
    const auto& devices = RuntimeConfigFile::Get().gamecubeDevices;
    static std::array<SDL_JoystickID, PAD_CHANMAX> previous{};
    for (size_t slot = 0; slot < devices.size(); ++slot) {
        const auto& gamecube = devices[slot];
        if (!gamecube || gamecube->empty()) continue;
        // apply the preference on connect, leaving later in-game changes alone
        const int index = GamepadIndex(slot, *gamecube);
        auto* pad = index < 0 ? nullptr : PADGetSDLGamepadForIndex(index);
        const auto id = pad ? SDL_GetGamepadID(pad) : 0;
        if (id && id != previous[slot] && PADGetIndexForPort(slot) != index) PADSetPortForIndex(index, slot);
        previous[slot] = id;
    }
    const auto& unassigned = RuntimeConfigFile::Get().unassignedGamepads;
    if (!unassigned.empty()) {
        uint8_t parked = 0;
        for (int port = 0; port < PAD_CHANMAX; ++port) {
            const auto index = PADGetIndexForPort(port);
            if (index < 0) continue;
            auto* pad = PADGetSDLGamepadForIndex(index);
            if (pad && std::find(unassigned.begin(), unassigned.end(), gamepadIds.Get(SDL_GetGamepadID(pad))) != unassigned.end())
                parked |= 1u << port;
        }
        parkedPorts = parked;
    }
}

void SampleGamepad() {
    if (std::any_of(g_useMouse.begin(), g_useMouse.end(), [](bool enabled) { return enabled; })) g_mouse = MousePointer();
    g_autoPair = RuntimeConfigFile::WiiAutoPairEnabled();
    if (trackGamepads) RefreshGamepadIds();
    AssignGameCubePads();
    const auto before = ReservedSlots();
    for (size_t i = 0; i < mappings.size(); ++i)
        if (mappings[i]) SampleMapped(i);
    const auto after = ReservedSlots();
    if (client && before != after) ReserveRemoteSlots(after);
}

bool OwnsGamepad(uint32_t port) {
    if (port < PAD_CHANMAX && (parkedPorts.load() & (1u << port))) return true;
    for (const auto& mapped : mappings)
        if (mapped && mapped->exclusivePort == static_cast<int>(port)) return true;
    return false;
}

static void ConfigurePlayer(size_t slot) {
    const auto& config = RuntimeConfigFile::Get().virtualRemotes[slot];
    const auto pointer = config.find("pointer");
    g_useMouse[slot] = pointer != config.end() && pointer->second == "mouse";
    if (Netplay::Active() && localController.source != Source::Mapped) return;
    auto type = config.find("extension");
    const bool physical = !Netplay::Active() && pointer != config.end() && pointer->second == "bar";
    if (!physical && type != config.end() && (type->second == "remote" || type->second == "nunchuk" || type->second == "classic")) {
        const auto extension = type->second == "classic" ? Extension::Classic :
                               type->second == "nunchuk" ? Extension::Nunchuk : Extension::None;
        auto& mapped = mappings[slot];
        mapped = std::make_unique<MappedRemote>(extension);
        const auto padFirst = config.find("pad_first");
        mapped->preferPad = (padFirst != config.end() && padFirst->second == "true") ||
                            (pointer != config.end() && pointer->second == "stick");
        for (const auto& [key, sources] : config) {
            if (key == "extension" || key == "pointer" || key == "pad_first") continue;
            if (key == "device_id") { mapped->deviceId = sources; continue; }
            if (key == "exclusive") { mapped->exclusive = sources == "true"; continue; }
            if (key == "device") { mapped->device = sources; continue; }
            const auto comma = sources.find(',');
            auto button = [](std::string_view name) {
                const auto* entry = ControllerNames::FindNativeButton(name);
                return entry ? entry->nativeButton : uint32_t(PAD_NATIVE_BUTTON_INVALID);
            };
            const std::string_view names(sources);
            mapped->bindings[key] = {button(names.substr(0, comma)),
                                     button(comma == std::string::npos ? "" : names.substr(comma + 1))};
            mapped->pointer |= key.starts_with("point_");
        }
        if (localController.source == Source::Mapped) mapped->deviceId = localController.deviceId;
    }
}

void Initialize() {
    const auto& config = RuntimeConfigFile::Get();
    if (Netplay::Active()) {
        if (const char* input = std::getenv("WIICOMPILED_NETPLAY_INPUT"))
            localController = Netplay::InputDetail::LocalController::Parse(input);
        trackGamepads = !localController.deviceId.empty();
        aurora::gamepad::set_session_gamepad(0);
        ConfigurePlayer(0);
    } else {
        trackGamepads = !config.unassignedGamepads.empty();
        for (size_t i = 0; i < mappings.size(); ++i) {
            ConfigurePlayer(i);
            trackGamepads |= config.gamecubeDevices[i].has_value() || (mappings[i] && !mappings[i]->deviceId.empty());
        }
    }
    const auto autoPair = [] { return g_autoPair.load(); };
    if (g_enabled) {
        g_autoPair = RuntimeConfigFile::WiiAutoPairEnabled();
        client = ConnectRemoteService(PAD_HLE_RumbleEnabled, autoPair);
    }
    SampleGamepad();
    if (g_enabled && !client) {
        StartPhysical(false, autoPair, PAD_HLE_RumbleEnabled, ReservedSlots, nullptr,
                      Netplay::Active() && localController.source == Source::Physical);
    }
}

void Shutdown() {
    aurora::gamepad::set_session_gamepad(std::nullopt);
    ControllerSpeakers::Shutdown();
    if (client) DisconnectRemoteService();
    else if (g_enabled) StopPhysical();
}

Bluetooth::RemoteHost& Host() {
    if (Netplay::Active() || Replay::Active()) return Netplay::InputDetail::ReplayHost();
    static GameHost host;
    return host;
}

SlotInfo Slot(size_t slot) {
    if (auto* pad = Mapped(slot)) {
        SlotInfo info;
        std::lock_guard lock(pad->mutex);
        info.attached = pad->connected;
        info.asleep = pad->asleep;
        info.link = pad->link;
        info.model = "Mapped Wii Remote";
        if (pad->extension == Extension::Nunchuk) info.extension = "Nunchuk";
        if (pad->extension == Extension::Classic) info.extension = "Classic Controller";
        return info;
    }
    return Backend().Slot(slot);
}

PairingInfo Pairing() {
    return Backend().Pairing();
}

void StartPairing() {
    Backend().StartPairing();
}

void Disconnect(size_t slot) {
    if (auto* pad = Mapped(slot)) {
        std::lock_guard lock(pad->mutex);
        pad->asleep = true;
        pad->wake = false;
        return;
    }
    Backend().Disconnect(slot);
}

std::string PlatformNotice() {
    return g_enabled ? Backend().Notice() : std::string();
}

size_t WaitingRemotes() {
    return Backend().Waiting();
}

} // namespace Wiimote

namespace Netplay::InputDetail {

bool LocalPadConnected() {
    using namespace Wiimote::HostDetail;
    const auto id = localPad.load();
    return id && localController.UsesPad(id, aurora::gamepad::get_instance_for_player(0));
}

static Remote CaptureMapped(Wiimote::HostDetail::MappedRemote* pad) {
    if (!pad) return {};
    std::lock_guard lock(pad->mutex);
    if (!pad->connected || pad->asleep) return {};
    return {true, pad->extension, pad->input};
}

static Remote CapturePhysical(PhysicalSource& source, unsigned player, bool mouse) {
    using namespace Wiimote::HostDetail;
    if (!g_enabled) return {};
    auto remote = source.Capture(Backend(), player, mouse);
    if (!remote.connected) return {};
    if (InputBindings::InputBlocked()) {
        remote.input = Wiimote::MapRemoteInput(remote.extension, [](const char*) { return 0.f; }, false, 0);
    } else if (mouse) {
        remote.input.pointer = g_mouse.load();
    }
    return remote;
}

Remote CaptureRemote() {
    using namespace Wiimote::HostDetail;
    if (localController.source == Source::Mapped) return CaptureMapped(mappings[0].get());
    if (localController.source != Source::Physical) return {};
    return CapturePhysical(physicalSource, LocalSlot(), g_useMouse[0]);
}

Remote CaptureLocalRemote(size_t slot) {
    using namespace Wiimote::HostDetail;
    static std::array<PhysicalSource, Bluetooth::kRemoteSlots> sources{
        PhysicalSource(0), PhysicalSource(1), PhysicalSource(2), PhysicalSource(3)};
    if (auto* mapped = Mapped(slot)) {
        sources[slot].Release(Backend());
        return CaptureMapped(mapped);
    }
    return CapturePhysical(sources[slot], static_cast<unsigned>(slot), g_useMouse[slot]);
}

Wiimote::IrPointer SensorBarPointer(Wiimote::IrPointer pointer) {
    return Wiimote::HostDetail::SensorBarPointer(pointer);
}

void LocalOutput(bool rumble, std::span<const int16_t> sound) {
    using namespace Wiimote::HostDetail;
    if (Mapped(0)) {
        localRumble = rumble;
        if (!sound.empty()) ControllerSpeakers::Submit(0, sound);
    } else if (localController.source == Source::Physical && g_enabled) {
        physicalSource.Rumble(Backend(), rumble);
    }
}

void LocalInquiry(bool active) {
    using namespace Wiimote::HostDetail;
    if ((localController.source == Source::Physical || Replay::Active()) && g_enabled) Backend().OnGuestInquiry(active);
}

} // namespace Netplay::InputDetail

extern "C" uint32_t WPAD_HLE_ReadSensorBar() {
    return Wiimote::HostDetail::g_sensorBar;
}

extern "C" void WPAD_HLE_WriteSensorBar(uint32_t value) {
    using namespace Wiimote::HostDetail;
    if ((g_sensorBar ^ value) & kSensorBarPower) {
        RT_LOG(RT_TAG_HLE) << "Sensor bar power " << ((value & kSensorBarPower) ? "on" : "off") << std::endl;
    }
    g_sensorBar = value;
}
