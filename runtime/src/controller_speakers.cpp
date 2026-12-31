#include "controller_speakers.h"

#ifdef _WIN32
#include "runtime_log.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_hidapi.h>

#include <windows.h>
#include <audioclient.h>
#include <cfgmgr32.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>
#include <initguid.h>
#include <devpkey.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ControllerSpeakers {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

struct Pad {
    SDL_JoystickID id = 0;
    Device type = PS4;
    std::string path;
};

// the hid and usb audio interfaces share a container, even when several pads have the same name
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
        // only the audio flags are valid, so sdl keeps rumble and leds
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

    bool Write(std::span<const int16_t> samples) {
        UINT32 padding;
        if (FAILED(client->GetCurrentPadding(&padding))) return false;
        BYTE* buffer;
        if (padding == 0) {
            // games send a few packets at a time, so start with a little room between them
            constexpr UINT32 kLead = 48 * 15;
            if (FAILED(render->GetBuffer(kLead, &buffer)) ||
                FAILED(render->ReleaseBuffer(kLead, AUDCLNT_BUFFERFLAGS_SILENT))) return false;
            padding = kLead;
            previous = 0;
        }
        samples = samples.first(std::min<size_t>(samples.size(), (capacity - padding) / kFramesPerSample));
        const auto frames = static_cast<UINT32>(samples.size() * kFramesPerSample);
        if (frames == 0) return true;
        if (FAILED(render->GetBuffer(frames, &buffer))) return false;
        Render(samples, previous, Gain(type), reinterpret_cast<int16_t*>(buffer));
        return SUCCEEDED(render->ReleaseBuffer(frames, 0));
    }
};

struct State {
    std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    bool stopping = false;
    bool ready = false;
    Pad pad;
    std::vector<int16_t> samples;
};

auto& Speakers() {
    static auto* states = new std::array<State, 4>;
    return *states;
}

void Run(State& state) {
    std::unique_ptr<Output> output;
    Pad pad;
    Clock::time_point retry{};
    std::unique_lock lock(state.mutex);
    while (true) {
        state.wake.wait_for(lock, std::chrono::seconds(1), [&] {
            return state.stopping || state.pad.id != pad.id || !state.samples.empty();
        });
        if (state.stopping) return;
        const auto samples = std::exchange(state.samples, {});
        const bool changed = pad.id != state.pad.id;
        pad = state.pad;
        lock.unlock();

        // device I/O stays off the input lock
        if (changed) {
            output.reset();
            retry = {};
        }
        if (pad.id && !output && Clock::now() >= retry) {
            output = std::make_unique<Output>();
            if (output->Open(pad) && output->Start()) {
                RT_LOGF(RT_TAG_AUDIO, "PS controller speaker ready\n");
            } else {
                output.reset();
                retry = Clock::now() + std::chrono::seconds(3);
            }
        }
        if (output && !samples.empty() && !output->Write(samples)) output.reset();
        lock.lock();
        state.ready = output && pad.id == state.pad.id;
    }
}

} // namespace

void SetPad(size_t slot, SDL_Gamepad* gamepad) {
    auto& state = Speakers()[slot];
    std::lock_guard lock(state.mutex);
    if (state.stopping) return;
    SDL_JoystickID id = gamepad ? SDL_GetGamepadID(gamepad) : 0;
    // an open pad stays open at zero gain, so the volume can come back
    if (state.pad.id == id) return;
    const int pid = gamepad ? SDL_GetGamepadProduct(gamepad) : 0;
    const Device type = pid == 0x09cc ? PS4 : PS5;
    const char* path = gamepad ? SDL_GetGamepadPath(gamepad) : nullptr;
    if (!path || Gain(type) == 0 || SDL_GetGamepadVendor(gamepad) != 0x054c ||
        (pid != 0x09cc && pid != 0x0ce6 && pid != 0x0df2) ||
        SDL_GetGamepadConnectionState(gamepad) == SDL_JOYSTICK_CONNECTION_WIRELESS) id = 0;
    if (state.pad.id == id) return;
    state.pad = id ? Pad{id, type, path} : Pad{};
    state.ready = false;
    state.samples.clear();
    if (!state.worker.joinable()) {
        state.worker = std::thread([&state] {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
                Run(state);
                CoUninitialize();
            }
        });
    }
    state.wake.notify_one();
}

void Submit(size_t slot, std::span<const int16_t> samples) {
    auto& state = Speakers()[slot];
    std::lock_guard lock(state.mutex);
    if (!state.ready) return;
    // never fall more than 40 ms behind
    if (state.samples.size() + samples.size() > 240) state.samples.clear();
    state.samples.insert(state.samples.end(), samples.begin(), samples.end());
    state.wake.notify_one();
}

void Shutdown() {
    for (auto& state : Speakers()) {
        std::lock_guard lock(state.mutex);
        state.stopping = true;
        state.wake.notify_one();
    }
    for (auto& state : Speakers())
        if (state.worker.joinable()) state.worker.join();
}

} // namespace ControllerSpeakers
#else
namespace ControllerSpeakers {
void SetPad(size_t, SDL_Gamepad*) {}
void Submit(size_t, std::span<const int16_t>) {}
void Shutdown() {}
} // namespace ControllerSpeakers
#endif
