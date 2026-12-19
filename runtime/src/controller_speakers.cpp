#include "controller_speakers.h"

#ifdef _WIN32
#include "guest_abi/guest_region.h"
#include "memory.h"
#include "runtime_log.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_hidapi.h>
#include <dolphin/pad.h>

#include <windows.h>
#include <audioclient.h>
#include <cfgmgr32.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>
#include <initguid.h>
#include <devpkey.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace ControllerSpeakers {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

struct Pad {
    SDL_JoystickID id = 0;
    Device type = PS4;
    std::string path;
    std::string serial;
};

// The HID and USB audio interfaces share a container, even when multiple
// controllers have the same friendly name.
bool Container(const std::string& path, GUID& guid) {
    DEVPROPTYPE type;
    WCHAR id[MAX_DEVICE_ID_LEN]{};
    ULONG size = sizeof(id);
    std::wstring wide(path.begin(), path.end());
    if (CM_Get_Device_Interface_PropertyW(wide.c_str(), &DEVPKEY_Device_InstanceId, &type,
                                         reinterpret_cast<BYTE*>(id), &size, 0) != CR_SUCCESS) return false;
    DEVINST node;
    if (CM_Locate_DevNodeW(&node, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return false;
    size = sizeof(guid);
    return CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_ContainerId, &type,
                                   reinterpret_cast<BYTE*>(&guid), &size, 0) == CR_SUCCESS &&
           type == DEVPROP_TYPE_GUID && guid != GUID_NULL;
}

ComPtr<IMMDevice> FindEndpoint(const GUID& container) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDeviceCollection> devices;
    UINT count;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
        FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices)) ||
        FAILED(devices->GetCount(&count))) return {};
    const PROPERTYKEY key{DEVPKEY_Device_ContainerId.fmtid, DEVPKEY_Device_ContainerId.pid};
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        ComPtr<IPropertyStore> properties;
        PROPVARIANT value{};
        if (FAILED(devices->Item(i, &device)) || FAILED(device->OpenPropertyStore(STGM_READ, &properties)) ||
            FAILED(properties->GetValue(key, &value))) continue;
        const bool match = value.vt == VT_CLSID && *value.puuid == container;
        PropVariantClear(&value);
        if (match) return device;
    }
    return {};
}

struct Output {
    SDL_hid_device* hid = nullptr;
    Device type = PS4;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    UINT32 capacity = 0;
    int previous = 0;
    bool routed = false;

    bool SelectSpeaker(bool enable) {
        // Set only the audio validity flags. SDL retains rumble and LED control.
        if (type == PS4) {
            if (enable) {
                uint8_t report[32]{0x05, 0x80};
                report[22] = 0x4f;
                report[23] = 0x85;
                if (SDL_hid_write(hid, report, sizeof(report)) < 0) return false;
            }
            const uint8_t route[]{0xe0, 0, static_cast<uint8_t>(enable ? 3 : 0)};
            return SDL_hid_send_feature_report(hid, route, sizeof(route)) >= 0;
        }
        uint8_t report[48]{0x02, 0x80};
        if (enable) {
            report[1] |= 0x20;
            report[6] = 100;
            report[8] = 0x30;
        }
        return SDL_hid_write(hid, report, sizeof(report)) >= 0;
    }

    bool Open(const Pad& pad) {
        GUID container;
        if (!Container(pad.path, container)) return false;
        auto device = FindEndpoint(container);
        if (!device || FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void**>(client.GetAddressOf())))) return false;
        WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0};
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 500000, 0, &format, nullptr)) ||
            FAILED(client->GetBufferSize(&capacity)) || FAILED(client->GetService(IID_PPV_ARGS(&render)))) return false;
        type = pad.type;
        hid = SDL_hid_open_path(pad.path.c_str());
        if (!hid) return false;
        const auto* info = SDL_hid_get_device_info(hid);
        return info && info->bus_type == SDL_HID_API_BUS_USB;
    }

    bool Start() {
        routed = SelectSpeaker(true);
        return routed && SUCCEEDED(client->Start());
    }

    ~Output() {
        if (client) client->Stop();
        if (routed) SelectSpeaker(false);
        if (hid) SDL_hid_close(hid);
    }

    bool Write(const Samples& samples) {
        UINT32 padding;
        if (FAILED(client->GetCurrentPadding(&padding))) return false;
        if (padding + kFrames > capacity) return true;
        BYTE* buffer;
        if (FAILED(render->GetBuffer(kFrames, &buffer))) return false;
        Render(samples, previous, Gain(type), reinterpret_cast<int16_t*>(buffer));
        return SUCCEEDED(render->ReleaseBuffer(kFrames, 0));
    }
};

struct Queue {
    std::array<Samples, 12> blocks;
    size_t size = 0;
    unsigned channel = 0;
};

struct State {
    std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    bool stopping = false;
    bool pending = false;
    std::array<Pad, 4> pads;
    std::array<Queue, 4> queues{};
    unsigned ready = 0;
    Ports routes = kUnused;
    std::array<LineOwner, 4> owners;
    std::unordered_map<uint32_t, uint32_t> soundLines;
    std::atomic<uint32_t> lines{0};

    Route RouteFor(unsigned channel) const {
        const int port = routes[channel];
        if (port < 0 || !(ready & (1u << port)) || stopping) return {};
        return {port, pads[port].id};
    }
};

State& Speakers() {
    static auto* state = new State;
    return *state;
}

void Run(State& state) {
    std::array<std::unique_ptr<Output>, 4> outputs;
    std::array<Clock::time_point, 4> retry{};
    std::array<Pad, 4> pads;
    while (true) {
        std::unique_lock lock(state.mutex);
        state.wake.wait_for(lock, std::chrono::seconds(1), [&] { return state.pending || state.stopping; });
        if (state.stopping) return;
        state.pending = false;
        const auto queues = state.queues;
        for (auto& queue : state.queues) queue.size = 0;
        unsigned changed = 0;
        for (int i = 0; i < 4; ++i) {
            if (pads[i].id != state.pads[i].id) {
                pads[i] = state.pads[i];
                changed |= 1u << i;
            }
        }
        lock.unlock();

        // Release all old routes before reopening a pad on another port.
        for (int i = 0; i < 4; ++i) {
            if (changed & (1u << i)) {
                outputs[i].reset();
                retry[i] = {};
            }
        }
        for (int i = 0; i < 4; ++i) {
            auto& output = outputs[i];
            const auto& queue = queues[i];
            if (pads[i].id && !output && Clock::now() >= retry[i]) {
                const auto stillAssigned = [&] {
                    std::lock_guard check(state.mutex);
                    return !state.stopping && state.pads[i].id == pads[i].id;
                };
                output = std::make_unique<Output>();
                if (!output->Open(pads[i]) || !stillAssigned() || !output->Start()) {
                    output.reset();
                    retry[i] = Clock::now() + std::chrono::seconds(3);
                } else {
                    RT_LOGF(RT_TAG_AUDIO, "PS controller speaker ready on PAD port %d\n", i + 1);
                }
            }
            for (size_t j = 0; output && j < queue.size; ++j) {
                {
                    // Keep device I/O off the input lock. One 3 ms write can finish after a change.
                    std::lock_guard check(state.mutex);
                    if (state.RouteFor(queue.channel).port != i) break;
                }
                if (!output->Write(queue.blocks[j])) output.reset();
            }
            std::lock_guard publish(state.mutex);
            if (pads[i].id != state.pads[i].id) continue;
            if (output) {
                state.ready |= 1u << i;
            } else {
                state.ready &= ~(1u << i);
                state.queues[i].size = 0;
            }
        }
    }
}

} // namespace

void UpdatePads() {
    State& state = Speakers();
    std::lock_guard lock(state.mutex);
    if (state.stopping) return;
    unsigned retrying = 0;
    for (int port = 0; port < 4; ++port) {
        const auto index = PADGetIndexForPort(port);
        auto* gamepad = index < 0 ? nullptr : PADGetSDLGamepadForIndex(index);
        SDL_JoystickID id = gamepad ? SDL_GetGamepadID(gamepad) : 0;
        // Keep an open pad on its line at zero gain. Render applies the live volume.
        if (state.pads[port].id == id) {
            if (id && !(state.ready & (1u << port))) retrying |= 1u << port;
            continue;
        }
        const int pid = gamepad ? SDL_GetGamepadProduct(gamepad) : 0;
        const Device type = pid == 0x09cc ? PS4 : PS5;
        const char* path = gamepad ? SDL_GetGamepadPath(gamepad) : nullptr;
        if (!path || volume[type].load() == 0 || SDL_GetGamepadVendor(gamepad) != 0x054c ||
            (pid != 0x09cc && pid != 0x0ce6 && pid != 0x0df2) ||
            SDL_GetGamepadConnectionState(gamepad) == SDL_JOYSTICK_CONNECTION_WIRELESS) id = 0;
        if (state.pads[port].id == id) continue;
        const char* serial = id ? SDL_GetGamepadSerial(gamepad) : nullptr;
        state.pads[port] = id ? Pad{id, type, path, serial ? serial : ""} : Pad{};
        state.ready &= ~(1u << port);
        state.queues[port].size = 0;
        if (!state.worker.joinable()) {
            state.worker = std::thread([&state] {
                if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
                    Run(state);
                    CoUninitialize();
                }
            });
        }
        state.pending = true;
        state.wake.notify_one();
    }
    if (!state.ready && state.routes == kUnused) return;

    // WPADProbe's per-channel status. A Bluetooth slot need not have the
    // same index as the channel WPAD assigned to it.
    unsigned wpad = 0;
    for (int i = 0; i < 4; ++i) {
        const uint32_t work = Memory::Read32(MKW_GADDR(80350930) + 4 * i);
        if (work && Memory::Read32(work + 0x8bc) != UINT32_MAX) wpad |= 1u << i;
    }
    // A BasicSound keeps its output line until it is rerouted or stopped.
    uint32_t playing = 0;
    for (const auto& sound : state.soundLines) playing |= sound.second;
    for (unsigned channel = 0; channel < state.routes.size(); ++channel) {
        auto& owner = state.owners[channel];
        const int port = owner.route.port;
        if (port < 0) continue;
        if (!(playing & (2u << channel))) {
            owner = {};
            continue;
        }
        if (state.routes[channel] >= 0 || !(state.ready & (1u << port)) || (wpad & (1u << channel))) continue;
        const auto& pad = state.pads[port];
        if (owner.Matches({port, pad.id}, pad.type, pad.serial)) owner.Restore(state.routes, channel, playing);
    }
    state.routes = AssignChannels(state.routes, state.ready, wpad, playing >> 1, retrying);
    state.lines = LineMask(state.routes, state.ready);
}

uint32_t ActiveLines() {
    return Speakers().lines;
}

uint32_t OutputLine(uint32_t port) {
    if (port >= 4) return 0;
    auto& state = Speakers();
    std::lock_guard lock(state.mutex);
    if (!(state.ready & (1u << port))) return 0;
    for (int channel = 0; channel < 4; ++channel) {
        if (state.routes[channel] == static_cast<int>(port)) return 2u << channel;
    }
    return 0;
}

void SetSoundLines(uint32_t sound, uint32_t lines) {
    auto& state = Speakers();
    std::lock_guard lock(state.mutex);
    const auto it = state.soundLines.find(sound);
    const uint32_t previous = it == state.soundLines.end() ? 0 : it->second;
    const uint32_t reserved = ReservedLines(previous, state.lines, lines);
    if (!reserved) {
        if (it != state.soundLines.end()) state.soundLines.erase(it);
        return;
    }
    state.soundLines[sound] = reserved;
    // Remember the owner before a disconnect or a Wii Remote displaces the line.
    for (unsigned channel = 0; channel < state.routes.size(); ++channel) {
        const int port = state.routes[channel];
        if (port < 0 || !(reserved & (2u << channel))) continue;
        const auto& pad = state.pads[port];
        state.owners[channel] = {{port, pad.id}, pad.type, pad.serial};
    }
}

Routes CaptureRoutes() {
    Routes routes{};
    if (!ActiveLines()) return routes;
    auto& state = Speakers();
    std::lock_guard lock(state.mutex);
    for (unsigned i = 0; i < routes.size(); ++i) routes[i] = state.RouteFor(i);
    return routes;
}

void Submit(unsigned channel, Route route, const Samples& samples) {
    if (route.port < 0) return;
    auto& state = Speakers();
    std::lock_guard lock(state.mutex);
    if (!route.Matches(state.RouteFor(channel))) return;
    auto& queue = state.queues[route.port];
    if (queue.channel != channel || queue.size == queue.blocks.size()) queue.size = 0;
    queue.channel = channel;
    queue.blocks[queue.size++] = samples;
    state.pending = true;
    state.wake.notify_one();
}

void Shutdown() {
    auto& state = Speakers();
    {
        std::lock_guard lock(state.mutex);
        state.stopping = true;
        state.lines = 0;
        state.wake.notify_one();
    }
    if (state.worker.joinable()) state.worker.join();
}

} // namespace ControllerSpeakers
#else
namespace ControllerSpeakers {
void UpdatePads() {}
uint32_t ActiveLines() { return 0; }
uint32_t OutputLine(uint32_t) { return 0; }
void SetSoundLines(uint32_t, uint32_t) {}
Routes CaptureRoutes() { return {}; }
void Submit(unsigned, Route, const Samples&) {}
void Shutdown() {}
} // namespace ControllerSpeakers
#endif
