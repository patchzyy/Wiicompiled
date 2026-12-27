#ifdef REMOTE_SERVICE_FIXTURE
#include "physical_remotes.h"
#else
#include "remote_client.h"
#endif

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

#ifdef REMOTE_SERVICE_FIXTURE

#include "wiimote_platform.h"
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_hidapi.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>

namespace {
std::mutex mutex;
std::condition_variable ready;
std::deque<Bytes> reports;
bool opened = false, closed = false;
}

namespace Wiimote::Platform {
Capabilities Query() { return {false, true}; }
bool PowerOff(const std::string&) { CHECK(closed); return true; }
bool MaybeConnected(const std::string&) { return true; }
bool Usable(const SDL_hid_device_info&) { return true; }
std::string NameFor(const std::string&, const SDL_hid_device_info&) { return "Nintendo RVL-CNT-01-TR"; }
std::string AddressFor(const SDL_hid_device_info&) { return "001122334455"; }
std::string Notice() { return {}; }
int DiscoverAndPair(const std::atomic<bool>&, std::string&) { CHECK(false); return 0; }
}

int SDLCALL SDL_hid_init() { return 0; }
int SDLCALL SDL_hid_exit() { CHECK(closed); return 0; }
const char* SDLCALL SDL_GetError() { return ""; }
Uint32 SDLCALL SDL_hid_device_change_count() { return 1; }
void SDLCALL SDL_hid_free_enumeration(SDL_hid_device_info*) {}
SDL_hid_device_info* SDLCALL SDL_hid_enumerate(unsigned short, unsigned short) {
    static char path[] = "remote";
    static SDL_hid_device_info info{};
    info.path = path;
    info.product_id = 0x0330;
    return &info;
}

SDL_hid_device* SDLCALL SDL_hid_open_path(const char*) {
    // one physical connection across every game
    CHECK(!std::exchange(opened, true));
    return reinterpret_cast<SDL_hid_device*>(&opened);
}

int SDLCALL SDL_hid_close(SDL_hid_device*) {
    CHECK(opened && !std::exchange(closed, true));
    return 0;
}

int SDLCALL SDL_hid_write(SDL_hid_device*, const unsigned char* data, size_t size) {
    std::lock_guard lock(mutex);
    static const Bytes ids[] = {
        {0, 0, 0xA4, 0x20, 0, 0}, {0, 0, 0xA4, 0x20, 1, 1},
        {1, 0, 0xA4, 0x20, 3, 1}, {0, 0, 0xA4, 0x20, 1, 3},
    };
    static size_t nextId = 0;
    static bool unplug = false, stopped = false;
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
    } else if (data[0] == 0x17) {
        CHECK(nextId < std::size(ids));
        const auto& id = ids[nextId++];
        Bytes extension(22);
        extension[0] = 0x21;
        CHECK(size >= 7 && (data[6] == 6 || data[6] == 16));
        extension[3] = static_cast<uint8_t>((data[6] - 1) << 4);
        extension[5] = data[4];
        std::copy(id.begin(), id.end(), extension.begin() + data[6]);
        reports.push_back(std::move(extension));
    }
    ready.notify_one();
    return static_cast<int>(size);
}

int SDLCALL SDL_hid_read_timeout(SDL_hid_device*, unsigned char* data, size_t size, int ms) {
    std::unique_lock lock(mutex);
    if (!ready.wait_for(lock, std::chrono::milliseconds(ms), [] { return !reports.empty(); })) return 0;
    const auto packet = std::move(reports.front());
    reports.pop_front();
    CHECK(packet.size() <= size);
    std::copy(packet.begin(), packet.end(), data);
    return static_cast<int>(packet.size());
}

#else

static bool WaitUntil(auto ready) {
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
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
    auto expectExtension = [&](std::string_view name, uint8_t length = 6) {
        const uint8_t readId[] = {0x17, 4, 0xA4, 0, static_cast<uint8_t>(0x100 - length), 0, length};
        client->SendOutputReport(0, readId, sizeof(readId));
        CHECK(WaitUntil([&] { return client->Slot(0).extension == name; }));
    };
    exchangeReport();
    expectExtension("Nunchuk");
    CHECK(std::getchar() == '\n');
    if (mode == "crash") std::_Exit(0);
    if (mode == "launcher-exit") exchangeReport();
    if (mode == "close") {
        expectExtension("Classic Controller");
        expectExtension("Classic Controller Pro", 16);
        expectExtension("Extension");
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
