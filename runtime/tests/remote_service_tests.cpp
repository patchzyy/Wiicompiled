#ifdef REMOTE_SERVICE_FIXTURE
#include "physical_remotes.h"
#else
#include "remote_client.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#define CHECK(cond) do { if (!(cond)) { \
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    std::_Exit(EXIT_FAILURE); \
} } while (0)

using Bluetooth::LinkState;
using Bytes = std::vector<uint8_t>;

static const Bytes ids[] = {
    {0, 0, 0xA4, 0x20, 0, 0}, {0, 0, 0xA4, 0x20, 1, 1},
    {1, 0, 0xA4, 0x20, 3, 1}, {0, 0, 0xA4, 0x20, 1, 3},
};

#ifdef REMOTE_SERVICE_FIXTURE

#include "wiimote_platform.h"
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_hidapi.h>

#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>

namespace {
std::mutex mutex;
std::condition_variable ready;
std::deque<Bytes> reports;
bool opened = false, closed = false;
const bool reconnect = std::getenv("TEST_REMOTE_RECONNECT") != nullptr;
std::atomic<bool> asleep{false};
std::atomic<bool> listening{false};

// two remotes, where only the second one comes back after it turns off
struct {
    char name[2];
    std::atomic<bool> off;
    std::atomic<int> leds{-1};
} two[] = {{"a", false}, {"b", false}};
const bool useTwo = std::getenv("TEST_REMOTE_TWO") != nullptr;
const bool staysOn = std::getenv("TEST_REMOTE_STAYS_ON") != nullptr;
const bool showLeds = std::getenv("TEST_REMOTE_LEDS") != nullptr;
auto& Named(std::string_view name) { return two[name == "b"]; }
}

namespace Wiimote::Platform {
Capabilities Query() { return {reconnect, !staysOn}; }
bool HasPairedRemote() { listening = true; return true; }
bool PowerOff(const std::string& address) {
    if (useTwo) {
        Named(address).off = true;
        return true;
    }
    if (reconnect) asleep = true;
    else CHECK(closed);
    return true;
}
bool MaybeConnected(const std::string& address) {
    if (useTwo) return address == "b" ? !Named(address).off.exchange(false) : !Named(address).off;
    // simulate a button wake on the same hid path with no device change notification
    return !reconnect || (listening && !asleep.exchange(false));
}
bool Usable(const SDL_hid_device_info&) { return true; }
std::string NameFor(const std::string&, const SDL_hid_device_info&) { return "Nintendo RVL-CNT-01-TR"; }
std::string AddressFor(const SDL_hid_device_info& info) { return useTwo ? info.path : "001122334455"; }
std::string Notice() {
    if (!showLeds) return {};
    // expose the last actual hid light report for each device, independently of its slot
    return std::to_string(two[0].leds.load()) + "," + std::to_string(two[1].leds.load());
}
int DiscoverAndPair(const std::atomic<bool>&, std::string&, bool) { CHECK(false); return 0; }
}

int SDLCALL SDL_hid_init() { return 0; }
int SDLCALL SDL_hid_exit() { CHECK(closed || useTwo); return 0; }
const char* SDLCALL SDL_GetError() { return ""; }
Uint32 SDLCALL SDL_hid_device_change_count() { return 1; }
void SDLCALL SDL_hid_free_enumeration(SDL_hid_device_info*) {}
SDL_hid_device_info* SDLCALL SDL_hid_enumerate(unsigned short, unsigned short) {
    static char path[] = "remote";
    static SDL_hid_device_info info{}, second{};
    if (useTwo) {
        info.path = two[0].name;
        second.path = two[1].name;
        info.product_id = second.product_id = 0x0306;
        info.next = &second;
        return &info;
    }
    info.path = path;
    info.product_id = 0x0330;
    return &info;
}

SDL_hid_device* SDLCALL SDL_hid_open_path(const char* path) {
    if (useTwo) return reinterpret_cast<SDL_hid_device*>(&Named(path));
    // one physical connection across every game
    if (reconnect && closed) opened = closed = false;
    CHECK(!std::exchange(opened, true));
    return reinterpret_cast<SDL_hid_device*>(&opened);
}

int SDLCALL SDL_hid_close(SDL_hid_device*) {
    if (useTwo) return 0;
    CHECK(opened && !std::exchange(closed, true));
    return 0;
}

int SDLCALL SDL_hid_write(SDL_hid_device* device, const unsigned char* data, size_t size) {
    if (useTwo) {
        auto& remote = device == reinterpret_cast<SDL_hid_device*>(&two[1]) ? two[1] : two[0];
        if (data[0] == 0x11) remote.leds = data[1];
        return static_cast<int>(size);
    }
    std::lock_guard lock(mutex);
    static size_t nextId = 0;
    static bool unplug = false, stopped = false;
    if (data[0] == 0x18) {
        // an adapter that rejects sound must not cost the connection
        if (data[2] == 0xFF) return -1;
        reports.push_back({0x22, 0, 0, 0x18, data[2]});
    }
    if (data[0] == 0x10 && (data[1] & 1)) reports.push_back({0x22, 0, 0, 0x10, 1});
    if (data[0] == 0x15) {
        unplug = nextId == std::size(ids);
        reports.push_back({0x20, 0, 0, static_cast<uint8_t>(unplug ? 2 : 0), 0, 0, 0x60});
    } else if (data[0] == 0x10 && std::exchange(unplug, false)) {
        // unplug while asleep. the next button press needs a fresh reporting mode.
        reports.push_back({0x20, 0, 0, 0, 0, 0, 0x60});
        stopped = true;
        nextId = 0;
    } else if (data[0] == 0x12 && size >= 3 && data[2] == 0x30 && std::exchange(stopped, false)) {
        reports.push_back({0x30, 0, 8});
    } else if (data[0] == 0x11 && data[1] == 0x12) {
        // acknowledge the game, then report an extension and lower battery
        reports.push_back({0x22, 0x10, 0x08, 0x11, 0});
        reports.push_back({0x20, 0, 0, 2, 0, 0, 0x46});
        nextId = 0;
    } else if (data[0] == 0x17 && data[1] == 0) {
        // eeprom data resembling a nunchuk id must not change the attached device
        reports.push_back({0x21, 0, 0, 0x50, 0, 0xFA, 0, 0, 0xA4, 0x20, 0, 0});
        reports.back().resize(22);
        reports.push_back({0x20, 0, 0, 2, 0, 0, 0x40});
    } else if (data[0] == 0x17) {
        CHECK(nextId < std::size(ids));
        const auto& id = ids[nextId++];
        CHECK(size >= 7 && data[6] >= id.size() && data[4] + data[6] == 0x100);
        Bytes payload(data[6] - id.size(), 0);
        payload.insert(payload.end(), id.begin(), id.end());
        for (size_t offset = 0; offset < payload.size(); offset += 16) {
            const auto count = std::min<size_t>(16, payload.size() - offset);
            auto& reply = reports.emplace_back(22);
            reply[0] = 0x21;
            reply[3] = static_cast<uint8_t>((count - 1) << 4);
            reply[4] = data[3];
            reply[5] = static_cast<uint8_t>(data[4] + offset);
            std::copy_n(payload.begin() + offset, count, reply.begin() + 6);
        }
    }
    ready.notify_one();
    return static_cast<int>(size);
}

int SDLCALL SDL_hid_read_timeout(SDL_hid_device* device, unsigned char* data, size_t size, int ms) {
    if (useTwo) {
        const auto& remote = device == reinterpret_cast<SDL_hid_device*>(&two[1]) ? two[1] : two[0];
        if (remote.off) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(ms, 20)));
        // press a on the second remote once the first one's player light goes out
        if (!staysOn || &remote == &two[0] || two[0].leds != 0) return 0;
        const uint8_t press[] = {0x30, 0, 8};
        CHECK(size >= sizeof(press));
        std::copy(std::begin(press), std::end(press), data);
        return sizeof(press);
    }
    std::unique_lock lock(mutex);
    if (asleep) return -1;
    if (!ready.wait_for(lock, std::chrono::milliseconds(ms), [] { return !reports.empty(); })) return 0;
    const auto packet = std::move(reports.front());
    reports.pop_front();
    CHECK(packet.size() <= size);
    std::copy(packet.begin(), packet.end(), data);
    return static_cast<int>(packet.size());
}

#else

static bool WaitUntil(auto ready, std::chrono::seconds timeout = std::chrono::seconds(2)) {
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (ready()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string_view mode = argv[1];
    auto* client = Wiimote::ConnectRemoteService([] { return true; }, [] { return false; });
    if (mode == "standalone") {
        CHECK(!client);
        return 0;
    }
    CHECK(client);
    if (mode == "unavailable") {
        CHECK(!client->IsAttached(0) && !client->Notice().empty());
        Wiimote::DisconnectRemoteService();
        return 0;
    }
    if (mode == "only-first") {
        CHECK(client->IsAttached(0) && !client->IsAttached(1) && client->Waiting() == 0);
        Wiimote::DisconnectRemoteService();
        return 0;
    }
    if (mode == "netplay-reconnect") {
        CHECK(client->IsAttached(1) && WaitUntil([&] { return client->ConsumeWake(0); }));
        client->OnLinkStateChanged(0, LinkState::Ready);
        client->Disconnect(0);
        // the guest stalls until the same device has already reconnected
        CHECK(WaitUntil([&] { return !client->IsAttached(0) && client->Waiting() == 1; }, std::chrono::seconds(6)));
        CHECK(!client->IsAttached(2) && !client->IsAttached(3));
        client->OnLinkStateChanged(0, LinkState::Down);
        CHECK(WaitUntil([&] { return client->ConsumeWake(0); }));
        CHECK(client->IsAttached(1));
        Wiimote::DisconnectRemoteService();
        return 0;
    }
    if (mode == "netplay-reserved" || mode == "normal-reuse") {
        CHECK(!client->IsAttached(0) && client->IsAttached(1));
        Wiimote::ReserveRemoteSlots(0b0010);
        const bool pinned = mode == "netplay-reserved";
        CHECK(WaitUntil([&] { return client->IsAttached(pinned ? 2 : 0); }));
        CHECK(!client->IsAttached(pinned ? 0 : 2));
        Wiimote::DisconnectRemoteService();
        return 0;
    }
    if (mode == "assigned" || mode == "parked" || mode == "hotplug") {
        const auto attached = [&](unsigned mask) {
            for (size_t i = 0; i < Bluetooth::kRemoteSlots; ++i) {
                if (client->IsAttached(i) != bool(mask & (1u << i))) return false;
            }
            return true;
        };
        if (mode == "parked") {
            CHECK(attached(0b1000));
            CHECK(WaitUntil([&] { return client->ConsumeWake(3); }));
            CHECK(!client->ConsumeWake(1));
        } else if (mode == "hotplug") {
            CHECK(attached(0b1010));
            Wiimote::ReserveRemoteSlots(0b1000);
            CHECK(WaitUntil([&] { return attached(0b0011); }));
            std::puts("reserved");
            std::fflush(stdout);
            CHECK(std::getchar() == '\n');
            CHECK(WaitUntil([&] { return attached(0b0011); }));
        } else {
            CHECK(attached(0b1010));
            CHECK(WaitUntil([&] { return client->ConsumeWake(1); }));
            CHECK(WaitUntil([&] { return client->ConsumeWake(3); }));
            CHECK(std::getchar() == '\n');
            CHECK(attached(0b1010));
            Wiimote::ReserveRemoteSlots(0b1010);
            CHECK(WaitUntil([&] { return attached(0b0101); }));
            // a game using the old player-one reservation must not move a linked remote
            client->OnLinkStateChanged(2, LinkState::Ready);
            Wiimote::ReserveRemoteSlots(1);
            CHECK(WaitUntil([&] { return attached(0b0110); }));
            client->OnLinkStateChanged(2, LinkState::Down);
            CHECK(WaitUntil([&] { return attached(0b1010); }));
            Wiimote::ReserveRemoteSlots(0b1010);
            CHECK(WaitUntil([&] { return attached(0b0101); }));
            Wiimote::ReserveRemoteSlots(0b1111);
            CHECK(WaitUntil([&] { return attached(0) && client->Waiting() == 2; }));
            Wiimote::ReserveRemoteSlots(0);
            CHECK(WaitUntil([&] { return attached(0b1010) && client->Waiting() == 0; }));
            Wiimote::ReserveRemoteSlots(0b1010);
            CHECK(WaitUntil([&] { return attached(0b0101); }));
            client->OnLinkStateChanged(2, LinkState::Ready);
            Wiimote::ReserveRemoteSlots(0);
            CHECK(WaitUntil([&] { return attached(0b0110); }));
            client->OnGuestDisconnect(2);
            client->OnLinkStateChanged(2, LinkState::Down);
            CHECK(WaitUntil([&] { return client->Slot(3).asleep && !client->Slot(2).attached; }));
            CHECK(!client->ConsumeWake(3));
        }
        Wiimote::DisconnectRemoteService();
        return 0;
    }
    CHECK(WaitUntil([&] { return client->ConsumeWake(0); }));
    CHECK(client->IsAttached(0) && !client->IsAttached(1));
    CHECK(std::string_view(client->DeviceName(0)) == "Nintendo RVL-CNT-01-TR");
    const auto slot = client->Slot(0);
    CHECK(slot.model == "Wii Remote Plus" && slot.extension.empty() && slot.battery == 4);
    client->OnLinkStateChanged(0, LinkState::Ready);
    auto exchangeReport = [&] {
        const uint8_t leds[] = {0x11, 0x12};
        client->SendOutputReport(0, leds, sizeof(leds));
        Bytes input;
        CHECK(WaitUntil([&] { return client->PopInputReport(0, input) && input[0] == 0x22; }));
        CHECK(input == Bytes({0x22, 0x10, 0x08, 0x11, 0}));
    };
    size_t nextId = 0;
    auto expectExtension = [&](std::string_view name, const Bytes& readId) {
        client->SendOutputReport(0, readId.data(), readId.size());
        Bytes payload;
        for (int offset = 0; offset < readId[6]; offset += 16) {
            Bytes input;
            CHECK(WaitUntil([&] { return client->PopInputReport(0, input) && input[0] == 0x21; }));
            const int count = std::min(16, readId[6] - offset);
            CHECK(input.size() == 22 && input[3] == ((count - 1) << 4));
            CHECK(input[4] == readId[3] && input[5] == readId[4] + offset);
            payload.insert(payload.end(), input.begin() + 6, input.begin() + 6 + count);
        }
        const auto& id = ids[nextId++];
        CHECK(payload.size() >= id.size() && std::equal(id.rbegin(), id.rend(), payload.rbegin()));
        CHECK(WaitUntil([&] { return client->Slot(0).extension == name; }));
    };
    exchangeReport();
    auto playSound = [&](uint8_t first, uint8_t rumble = 0) {
        Bytes sound(22);
        sound[0] = 0x18;
        sound[1] = 20 << 3 | rumble;
        sound[2] = first;
        client->SendOutputReport(0, sound.data(), sound.size());
    };
    // a burst outruns the 150 packets a second a remote can play
    for (int i = 0; i < 40; ++i) playSound(static_cast<uint8_t>(i));
    playSound(0xFF);
    const uint8_t leds[] = {0x11, 0x12};
    client->SendOutputReport(0, leds, sizeof(leds));
    Bytes played, input;
    CHECK(WaitUntil([&] {
        while (client->PopInputReport(0, input)) {
            if (input[0] != 0x22) continue;
            if (input[3] == 0x11) return true;
            played.push_back(input[4]);
        }
        return false;
    }));
    CHECK(played.size() >= 3 && played.size() < 20 && played.back() == 39);
    CHECK(std::is_sorted(played.begin(), played.end()));
    // a rejected sound still passes on its rumble
    playSound(0xFF, 1);
    playSound(0xFF);
    CHECK(WaitUntil([&] { return client->PopInputReport(0, input) && input[0] == 0x22 && input[3] == 0x10; }));
    expectExtension("Nunchuk", {0x17, 4, 0xA4, 0, 0xFA, 0, 6});
    CHECK(std::getchar() == '\n');
    if (mode == "crash") std::_Exit(0);
    if (mode == "launcher-exit") exchangeReport();
    if (mode == "close") {
        expectExtension("Classic Controller", {0x17, 8, 0xA5, 0x12, 0xFA, 0, 6});
        expectExtension("Classic Controller Pro", {0x17, 4, 0xA4, 0, 0xEE, 0, 18});
        expectExtension("Extension", {0x17, 4, 0xA4, 0, 0xF0, 0, 16});
        const uint8_t eeprom[] = {0x17, 0, 0, 0, 0xFA, 0, 6};
        client->SendOutputReport(0, eeprom, sizeof(eeprom));
        CHECK(WaitUntil([&] { return client->Slot(0).battery == 2; }));
        CHECK(client->Slot(0).extension == "Extension");
        client->OnGuestDisconnect(0);
        CHECK(WaitUntil([&] { return client->Slot(0).asleep; }));
        CHECK(WaitUntil([&] { return client->ConsumeWake(0); }));
        CHECK(client->Slot(0).extension.empty());
    }
    Wiimote::DisconnectRemoteService();
    CHECK(!client->IsAttached(0));
    return 0;
}

#endif
