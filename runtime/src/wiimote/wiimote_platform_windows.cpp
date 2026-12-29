#if defined(_WIN32)

#include "wiimote_platform.h"

#include <iostream>

#include <SDL3/SDL_hidapi.h>

#include <windows.h>
#include <bluetoothapis.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace Wiimote::Platform {
namespace Detail {

// bthioctl.h IOCTL_BTH_DISCONNECT_DEVICE: CTL_CODE(FILE_DEVICE_BLUETOOTH, 0x03, METHOD_BUFFERED, FILE_ANY_ACCESS).
constexpr DWORD kIoctlBthDisconnectDevice = 0x0041000C;
const GUID kHidServiceClass = {0x00001124, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};
// Each inquiry lasts this many 1.28 s units.
constexpr UCHAR kInquiryUnits = 3;

struct Radio {
    HANDLE handle = nullptr;
    BLUETOOTH_RADIO_INFO info{};
};

class Radios {
public:
    Radios() {
        BLUETOOTH_FIND_RADIO_PARAMS params{sizeof(params)};
        HANDLE radio = nullptr;
        HBLUETOOTH_RADIO_FIND find = BluetoothFindFirstRadio(&params, &radio);
        if (find == nullptr) return;
        do {
            Radio entry;
            entry.handle = radio;
            entry.info.dwSize = sizeof(entry.info);
            if (BluetoothGetRadioInfo(radio, &entry.info) == ERROR_SUCCESS) {
                m_radios.push_back(entry);
            } else {
                CloseHandle(radio);
            }
        } while (BluetoothFindNextRadio(find, &radio));
        BluetoothFindRadioClose(find);
    }
    ~Radios() {
        for (const Radio& radio : m_radios) CloseHandle(radio.handle);
    }
    Radios(const Radios&) = delete;
    Radios& operator=(const Radios&) = delete;
    const std::vector<Radio>& All() const { return m_radios; }

private:
    std::vector<Radio> m_radios;
};

bool IsRemoteName(const WCHAR* name) {
    const std::wstring text = name;
    return text.rfind(L"Nintendo RVL-CNT-01", 0) == 0 && text.find(L"-UC") == std::wstring::npos;
}

std::string Hex(const BLUETOOTH_ADDRESS& address) {
    char text[13];
    std::snprintf(text, sizeof(text), "%012llx", static_cast<unsigned long long>(address.ullLong & 0xFFFFFFFFFFFFull));
    return text;
}

bool ParseHex(const std::string& text, BLUETOOTH_ADDRESS& address) {
    if (text.size() != 12) return false;
    address.ullLong = std::stoull(text, nullptr, 16);
    return true;
}

ULONGLONG FileTimeOf(const SYSTEMTIME& time) {
    FILETIME file{};
    if (!SystemTimeToFileTime(&time, &file)) return 0;
    return (static_cast<ULONGLONG>(file.dwHighDateTime) << 32) | file.dwLowDateTime;
}

bool SamePairing(const BLUETOOTH_DEVICE_INFO& a, const BLUETOOTH_DEVICE_INFO& b) {
    return bool(a.fRemembered) == bool(b.fRemembered) && bool(a.fAuthenticated) == bool(b.fAuthenticated);
}

// The remote takes the host's address as PIN after its SYNC button, its own
// address after 1+2; both as raw bytes, least significant first.
DWORD Authenticate(const Radio& radio, BLUETOOTH_DEVICE_INFO& device, const BLUETOOTH_ADDRESS& pinAddress) {
    WCHAR pin[7]{};
    for (int i = 0; i < 6; ++i) pin[i] = pinAddress.rgBytes[i];
    return BluetoothAuthenticateDevice(nullptr, radio.handle, &device, pin, 6);
}

DWORD EnableHid(const Radio& radio, BLUETOOTH_DEVICE_INFO& device) {
    // windows needs the service lookup to finish bonding before opening hid
    DWORD count = 0;
    const DWORD services = BluetoothEnumerateInstalledServices(radio.handle, &device, &count, nullptr);
    if (services != ERROR_SUCCESS && services != ERROR_MORE_DATA) return services;
    const DWORD refreshed = BluetoothGetDeviceInfo(radio.handle, &device);
    if (refreshed != ERROR_SUCCESS) return refreshed;
    if (!device.fAuthenticated) return ERROR_NOT_AUTHENTICATED;

    const DWORD enabled = BluetoothSetServiceState(radio.handle, &device, &kHidServiceClass, BLUETOOTH_SERVICE_ENABLE);
    // windows returns e_invalidarg when the service is already enabled
    return enabled == static_cast<DWORD>(E_INVALIDARG) ? ERROR_SUCCESS : enabled;
}

// A remote that was just paired needs a few seconds to connect its HID service;
// until then it must not be taken for a stale pairing.
constexpr auto kPairingSettleTime = std::chrono::seconds(30);
std::mutex g_recentMutex;
std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> g_recent;

bool RecentlyPaired(const std::string& address) {
    std::lock_guard<std::mutex> lock(g_recentMutex);
    const auto now = std::chrono::steady_clock::now();
    g_recent.erase(std::remove_if(g_recent.begin(), g_recent.end(),
                                  [&](const auto& entry) { return now - entry.second > kPairingSettleTime; }),
                   g_recent.end());
    return std::any_of(g_recent.begin(), g_recent.end(), [&](const auto& entry) { return entry.first == address; });
}

void MarkPaired(const std::string& address) {
    std::lock_guard<std::mutex> lock(g_recentMutex);
    g_recent.emplace_back(address, std::chrono::steady_clock::now());
}

std::vector<BLUETOOTH_DEVICE_INFO> Devices(const Radio& radio, bool inquiry) {
    std::vector<BLUETOOTH_DEVICE_INFO> devices;
    BLUETOOTH_DEVICE_SEARCH_PARAMS params{sizeof(params)};
    params.fReturnAuthenticated = TRUE;
    params.fReturnRemembered = TRUE;
    params.fReturnUnknown = TRUE;
    params.fReturnConnected = TRUE;
    params.fIssueInquiry = inquiry ? TRUE : FALSE;
    params.cTimeoutMultiplier = inquiry ? kInquiryUnits : 0;
    params.hRadio = radio.handle;
    BLUETOOTH_DEVICE_INFO device{sizeof(device)};
    HBLUETOOTH_DEVICE_FIND find = BluetoothFindFirstDevice(&params, &device);
    if (find == nullptr) return devices;
    do {
        devices.push_back(device);
        device = BLUETOOTH_DEVICE_INFO{sizeof(device)};
    } while (BluetoothFindNextDevice(find, &device));
    BluetoothFindDeviceClose(find);
    return devices;
}

} // namespace Detail

using namespace Detail;

Capabilities Query() {
    // Cached: radios rarely change and this is asked often.
    static std::mutex mutex;
    static Capabilities cached;
    static std::chrono::steady_clock::time_point checked{};
    std::lock_guard<std::mutex> lock(mutex);
    const auto now = std::chrono::steady_clock::now();
    if (checked == std::chrono::steady_clock::time_point{} || now - checked > std::chrono::seconds(10)) {
        checked = now;
        const Radios radios;
        cached.pairing = cached.powerOff = !radios.All().empty();
    }
    return cached;
}

bool HasPairedRemote() {
    const Radios radios;
    for (const Radio& radio : radios.All()) {
        for (const auto& device : Devices(radio, false)) {
            if (device.fAuthenticated && IsRemoteName(device.szName)) return true;
        }
    }
    return false;
}

int DiscoverAndPair(const std::atomic<bool>& cancel, std::string& status, bool explicitPair) {
    const Radios radios;
    if (radios.All().empty()) {
        status = "No Bluetooth adapter found.";
        return 0;
    }
    int connected = 0;
    for (const Radio& radio : radios.All()) {
        if (cancel) return connected;
        const auto cached = Devices(radio, false);
        std::vector<ULONGLONG> seen;
        for (BLUETOOTH_DEVICE_INFO& found : Devices(radio, true)) {
            if (cancel) return connected;
            if (!IsRemoteName(found.szName) || std::find(seen.begin(), seen.end(), found.Address.ullLong) != seen.end()) {
                continue;
            }
            const std::string address = Hex(found.Address);
            if (RecentlyPaired(address)) continue;
            if (found.fConnected || (found.fAuthenticated && !explicitPair)) continue;
            // inquiry timestamps can be utc while cached timestamps are local.
            // compare the cache before and after the inquiry, never the two clocks.
            const auto prior = std::find_if(cached.begin(), cached.end(), [&](const auto& entry) {
                return entry.Address.ullLong == found.Address.ullLong;
            });
            BLUETOOTH_DEVICE_INFO device = found;
            const DWORD refreshed = BluetoothGetDeviceInfo(radio.handle, &device);
            if (device.fConnected || cancel || !SamePairing(found, device)) continue;
            if (prior != cached.end()) {
                if (prior->fConnected || !SamePairing(*prior, device)) continue;
                if (device.fRemembered && (FileTimeOf(device.stLastSeen) <= FileTimeOf(prior->stLastSeen) ||
                    FileTimeOf(device.stLastUsed) != FileTimeOf(prior->stLastUsed))) continue;
            } else if (device.fRemembered || device.fAuthenticated) {
                continue;
            }
            // a button wake can race the inquiry. only replace a stable, disconnected
            // bond after the user chose pair and the remote answered discovery.
            seen.push_back(found.Address.ullLong);
            if (device.fRemembered) {
                if (refreshed != ERROR_SUCCESS || BluetoothRemoveDevice(&device.Address) != ERROR_SUCCESS) continue;
                device.fRemembered = FALSE;
                device.fAuthenticated = FALSE;
            }
            DWORD result = Authenticate(radio, device, radio.info.address);
            bool temporary = false;
            if (result == ERROR_NOT_AUTHENTICATED) {
                result = Authenticate(radio, device, device.Address);
                temporary = result == ERROR_SUCCESS;
            }
            if (result == ERROR_SUCCESS || result == ERROR_NO_MORE_ITEMS) {
                result = EnableHid(radio, device);
                if (result != ERROR_SUCCESS && !cancel) {
                    // the adapter may still be publishing the bond and services
                    Sleep(250);
                    result = EnableHid(radio, device);
                }
            }
            if (result == ERROR_SUCCESS) {
                ++connected;
                if (!temporary) MarkPaired(address);
                status = temporary ? "Temporary pairing. Choose Pair Wii Remote and press red SYNC to save it."
                                   : "Wii Remote paired. Press A to reconnect after it turns off.";
                std::cerr << "[hle] Wii Remote " << address << (temporary ? " temporary" : " paired") << std::endl;
            } else {
                status = "Could not pair. Choose Pair Wii Remote and press its red SYNC button again.";
                std::cerr << "[hle] Wii Remote " << address << ": pairing failed (" << result << ")" << std::endl;
            }
        }
    }
    return connected;
}

bool PowerOff(const std::string& address) {
    BLUETOOTH_ADDRESS target{};
    if (!ParseHex(address, target)) return false;
    const Radios radios;
    for (const Radio& radio : radios.All()) {
        ULONGLONG raw = target.ullLong;
        DWORD returned = 0;
        if (DeviceIoControl(radio.handle, kIoctlBthDisconnectDevice, &raw, sizeof(raw), nullptr, 0, &returned,
                            nullptr)) {
            return true;
        }
    }
    return false;
}

std::string AddressFor(const SDL_hid_device_info& info) {
    // Bluetooth HID devices report the remote's address as their serial number.
    std::string hex;
    if (info.serial_number != nullptr) {
        for (const wchar_t* c = info.serial_number; *c != L'\0'; ++c) {
            if (*c < 128 && std::isxdigit(static_cast<int>(*c))) hex += static_cast<char>(std::tolower(*c));
        }
    }
    return hex.size() == 12 && hex != "000000000000" ? hex : std::string();
}

std::string NameFor(const std::string& address, const SDL_hid_device_info& info) {
    BLUETOOTH_ADDRESS target{};
    if (ParseHex(address, target)) {
        const Radios radios;
        for (const Radio& radio : radios.All()) {
            BLUETOOTH_DEVICE_INFO device{sizeof(device)};
            device.Address = target;
            if (BluetoothGetDeviceInfo(radio.handle, &device) == ERROR_SUCCESS && device.szName[0] != L'\0') {
                std::string name;
                for (const WCHAR* c = device.szName; *c != L'\0'; ++c) name += static_cast<char>(*c < 128 ? *c : '?');
                return name;
            }
        }
    }
    std::string name;
    if (info.product_string != nullptr) {
        for (const wchar_t* c = info.product_string; *c != L'\0'; ++c) name += static_cast<char>(*c < 128 ? *c : '?');
    }
    return name;
}

bool MaybeConnected(const std::string& address) {
    BLUETOOTH_ADDRESS target{};
    if (!ParseHex(address, target)) return true;
    const Radios radios;
    for (const Radio& radio : radios.All()) {
        BLUETOOTH_DEVICE_INFO device{sizeof(device)};
        device.Address = target;
        if (BluetoothGetDeviceInfo(radio.handle, &device) == ERROR_SUCCESS) {
            return device.fConnected != FALSE;
        }
    }
    return true;
}

bool Usable(const SDL_hid_device_info&) {
    return true;
}

std::string Notice() {
    return Query().pairing ? std::string() : std::string("No Bluetooth adapter found.");
}

} // namespace Wiimote::Platform

#endif
