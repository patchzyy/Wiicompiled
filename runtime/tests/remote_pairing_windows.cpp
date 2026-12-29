#include "wiimote_platform.h"

#include <windows.h>
#include <bluetoothapis.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>

#define CHECK(cond) do { if (!(cond)) { \
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    std::exit(EXIT_FAILURE); \
} } while (0)

namespace {
struct Adapter {
    BLUETOOTH_DEVICE_INFO cached{}, found{}, current{};
    DWORD auth = ERROR_SUCCESS, services = ERROR_MORE_DATA, hid = ERROR_SUCCESS;
    int removals = 0, attempts = 0, enables = 0, inquiries = 0;
    bool save = true;
} adapter;

void Reset(bool remembered = false, bool paired = false) {
    static ULONGLONG address = 0;
    adapter = {};
    auto& device = adapter.cached;
    device.dwSize = sizeof(device);
    device.Address.ullLong = ++address;
    std::wcscpy(device.szName, L"Nintendo RVL-CNT-01");
    device.fRemembered = remembered;
    device.fAuthenticated = paired;
    // a cached timestamp can be ahead of the host clock
    device.stLastSeen = {2090, 1, 0, 1, 12};
    adapter.found = adapter.current = device;
}

void Answer() {
    // the inquiry uses utc while the adapter's cached entries use local time
    adapter.current.stLastSeen.wSecond++;
    adapter.found = adapter.current;
    --adapter.found.stLastSeen.wHour;
}
}

// link the real windows pairing code to a single simulated bluetooth radio
HBLUETOOTH_RADIO_FIND WINAPI BluetoothFindFirstRadio(const BLUETOOTH_FIND_RADIO_PARAMS*, HANDLE* radio) {
    *radio = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return *radio;
}
BOOL WINAPI BluetoothFindNextRadio(HBLUETOOTH_RADIO_FIND, HANDLE*) { return FALSE; }
BOOL WINAPI BluetoothFindRadioClose(HBLUETOOTH_RADIO_FIND) { return TRUE; }
DWORD WINAPI BluetoothGetRadioInfo(HANDLE, BLUETOOTH_RADIO_INFO* info) {
    info->address.ullLong = 0x001122330055;
    return ERROR_SUCCESS;
}
HBLUETOOTH_DEVICE_FIND WINAPI BluetoothFindFirstDevice(const BLUETOOTH_DEVICE_SEARCH_PARAMS* search,
                                                       BLUETOOTH_DEVICE_INFO* device) {
    if (search->fIssueInquiry) ++adapter.inquiries;
    *device = search->fIssueInquiry ? adapter.found : adapter.cached;
    return &adapter;
}
BOOL WINAPI BluetoothFindNextDevice(HBLUETOOTH_DEVICE_FIND, BLUETOOTH_DEVICE_INFO*) { return FALSE; }
BOOL WINAPI BluetoothFindDeviceClose(HBLUETOOTH_DEVICE_FIND) { return TRUE; }
DWORD WINAPI BluetoothGetDeviceInfo(HANDLE, BLUETOOTH_DEVICE_INFO* device) {
    *device = adapter.current;
    return ERROR_SUCCESS;
}
DWORD WINAPI BluetoothRemoveDevice(const BLUETOOTH_ADDRESS*) {
    ++adapter.removals;
    adapter.current.fRemembered = adapter.current.fAuthenticated = FALSE;
    return ERROR_SUCCESS;
}
DWORD WINAPI BluetoothAuthenticateDevice(HWND, HANDLE, BLUETOOTH_DEVICE_INFO*, PWSTR pin, ULONG length) {
    ++adapter.attempts;
    CHECK(length == 6 && !pin[6]);
    if (adapter.auth == ERROR_NOT_AUTHENTICATED && adapter.attempts == 2) {
        CHECK(pin[0] == adapter.current.Address.rgBytes[0]);
        adapter.auth = ERROR_SUCCESS;
    } else {
        CHECK(pin[0] == 0x55 && !pin[1] && pin[2] == 0x33 && pin[3] == 0x22 && pin[4] == 0x11 && !pin[5]);
    }
    if (adapter.auth == ERROR_SUCCESS && adapter.save)
        adapter.current.fRemembered = adapter.current.fAuthenticated = TRUE;
    return adapter.auth;
}
DWORD WINAPI BluetoothEnumerateInstalledServices(HANDLE, const BLUETOOTH_DEVICE_INFO*, DWORD*, GUID*) {
    return adapter.services;
}
DWORD WINAPI BluetoothSetServiceState(HANDLE, const BLUETOOTH_DEVICE_INFO* device, const GUID* service, DWORD flags) {
    CHECK(device->fAuthenticated && service->Data1 == 0x1124 && flags == BLUETOOTH_SERVICE_ENABLE);
    ++adapter.enables;
    return adapter.hid;
}

int main() {
    using namespace Wiimote::Platform;
    std::string status;
    const std::atomic<bool> cancel{false};
    auto scan = [&](bool manual = false) { return DiscoverAndPair(cancel, status, manual); };
    Reset(true, true);
    CHECK(HasPairedRemote() && !adapter.inquiries);
    adapter.found.stLastSeen.wHour++;
    CHECK(!scan() && !scan(true));
    CHECK(!adapter.removals && !adapter.attempts && !adapter.enables);
    Answer();
    adapter.current.fConnected = TRUE;
    CHECK(!scan(true));
    CHECK(!adapter.removals && !adapter.attempts && !adapter.enables);
    adapter.current.fConnected = FALSE;
    CHECK(!scan());
    adapter.current.stLastUsed = adapter.current.stLastSeen;
    CHECK(!scan(true));
    CHECK(!adapter.removals && !adapter.attempts);

    Reset(true, true);
    Answer();
    adapter.found.fAuthenticated = 8;
    adapter.found.fRemembered = 16;
    CHECK(scan(true) == 1 && adapter.removals == 1);

    Reset(true);
    CHECK(!HasPairedRemote());
    CHECK(!scan() && !adapter.removals);
    Answer();
    CHECK(scan() == 1);
    CHECK(adapter.removals == 1 && adapter.attempts == 1 && adapter.enables == 1);
    CHECK(!scan() && adapter.removals == 1);

    // a temporary pairing can look authenticated to windows. allow an immediate sync.
    Reset();
    Answer();
    adapter.auth = ERROR_NOT_AUTHENTICATED;
    CHECK(scan() == 1 && status.starts_with("Temporary"));
    adapter.cached = adapter.found = adapter.current;
    Answer();
    CHECK(!scan() && !adapter.removals);
    CHECK(scan(true) == 1 && adapter.removals == 1 && adapter.attempts == 3);
    CHECK(!status.starts_with("Temporary"));

    Reset();
    Answer();
    adapter.auth = ERROR_GEN_FAILURE;
    CHECK(!scan() && !adapter.enables && adapter.attempts == 1);
    adapter.auth = ERROR_SUCCESS;
    adapter.save = false;
    CHECK(!scan() && !adapter.enables);
    adapter.save = true;
    adapter.services = ERROR_GEN_FAILURE;
    CHECK(!scan() && !adapter.enables);
    Reset();
    Answer();
    adapter.services = ERROR_SUCCESS;
    adapter.hid = ERROR_SERVICE_DOES_NOT_EXIST;
    CHECK(!scan() && adapter.enables == 2);
    adapter.cached = adapter.found = adapter.current;
    Answer();
    CHECK(HasPairedRemote() && !scan() && !adapter.removals);
    adapter.hid = static_cast<DWORD>(E_INVALIDARG);
    CHECK(scan(true) == 1 && adapter.enables == 3 && adapter.removals == 1);
}
