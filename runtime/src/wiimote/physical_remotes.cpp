#include "physical_remotes.h"

#include "wiimote_extension.h"
#include "wiimote_platform.h"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_hidapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Wiimote {
namespace PhysicalDetail {

using Clock = std::chrono::steady_clock;
using Report = std::vector<uint8_t>;

constexpr uint16_t kNintendoVendor = 0x057E;
constexpr uint16_t kProductRemote = 0x0306;
constexpr uint16_t kProductRemotePlus = 0x0330;

constexpr auto kScanInterval = std::chrono::milliseconds(500);
constexpr auto kEnumerateInterval = std::chrono::seconds(1);
constexpr auto kProbeCooldown = std::chrono::seconds(3);
constexpr auto kKeepAlive = std::chrono::seconds(1);
constexpr auto kBlinkInterval = std::chrono::milliseconds(500);
constexpr auto kStatusInterval = std::chrono::seconds(30);
constexpr auto kStatusTimeout = std::chrono::milliseconds(250);
constexpr auto kPairingWindow = std::chrono::seconds(60);
constexpr auto kGuestSearchTail = std::chrono::seconds(10);
constexpr auto kAutoPairPause = std::chrono::seconds(4);
constexpr int kReadTimeoutMs = 200;
constexpr size_t kInputQueueLimit = 32;
constexpr uint8_t kReportSpeakerData = 0x18;
constexpr int kSoundQueueLimit = 6;

enum class Phase : uint8_t {
    Waiting,    // available to the game
    Linked,     // the game's hid channels are open
    Asleep,     // parked until a button press or a new game
    PoweringOff,
};

// windows pads every report to the longest input size
size_t ReportSize(uint8_t id, size_t read) {
    size_t size = 0;
    switch (id) {
    case 0x20: size = 7; break;
    case 0x21: size = 22; break;
    case 0x22: size = 5; break;
    case 0x30: size = 3; break;
    case 0x31: size = 6; break;
    case 0x32: size = 11; break;
    case 0x33: size = 18; break;
    case 0x34: case 0x35: case 0x36: case 0x37: case 0x3D: case 0x3E: case 0x3F: size = 22; break;
    default: return 0;
    }
    return size <= read ? size : 0;
}

uint16_t Buttons(const Report& report) {
    if (report.size() < 3 || report[0] < 0x20 || report[0] == 0x3D) return 0;
    return static_cast<uint16_t>(((report[1] << 8) | report[2]) & kButtonMask);
}

struct ExtensionIdRead {
    ExtensionRead read;
    std::array<uint8_t, 6> id{};
    bool hasStart = false;

    void ObserveOutput(const Report& report) {
        if (!read.remaining) hasStart = false;
        read.ObserveOutput(report.data(), report.size());
    }

    const char* ObserveInput(const Report& report) {
        const size_t length = read.ObserveInput(report.data(), report.size());
        if (!length) return nullptr;
        // a block read can split the id across two replies
        for (size_t i = 0; i < length; ++i) {
            const size_t reg = report[5] + i;
            if (reg == 0xFA) hasStart = true;
            if (reg >= 0xFA && reg <= 0xFF) id[reg - 0xFA] = report[6 + i];
        }
        if (!hasStart || report[5] + length != 0x100) return nullptr;
        hasStart = false;
        if (id[1] != 0 || id[2] != 0xA4 || id[3] != 0x20) return nullptr;
        if (id[4] == 0 && id[5] == 0) return "Nunchuk";
        if (id[4] >= 1 && id[4] <= 3 && id[5] == 1) {
            if (id[0] == 0) return "Classic Controller";
            if (id[0] == 1) return "Classic Controller Pro";
        }
        return "Extension";
    }
};

// wpad status report thresholds
int BatteryBars(uint8_t level) {
    if (level < 0x03) return 0;
    if (level < 0x33) return 1;
    if (level < 0x44) return 2;
    if (level < 0x55) return 3;
    return 4;
}

// stop streaming, rumble, speaker and both ir enables before a new game
bool Park(SDL_hid_device* device, uint8_t leds, bool shared) {
    const auto write = [device](const Report& report) {
        return SDL_hid_write(device, report.data(), report.size()) >= 0;
    };
    if (!write({0x12, 0x00, 0x30}) || !write({0x11, leds})) return false;
    return !shared || (write({0x19, 0x04}) && write({0x14, 0x00}) &&
                       write({0x13, 0x00}) && write({0x1A, 0x00}));
}

struct Remote {
    std::string path;
    std::string address;
    uint32_t connection = 0;
    bool parked = false;
    bool plus = false;
    SDL_hid_device* device = nullptr;
    std::thread reader;
    std::thread writer;
    std::atomic<bool> alive{true};
    int battery = -1;
    const char* extension = "Extension";
    ExtensionIdRead extensionRead;
    bool extensionAttached = false;
    std::mutex mutex;
    std::condition_variable writeCv;
    std::deque<Report> writes;
    std::deque<Report> input;
    Phase phase = Phase::Waiting;
    bool wake = true;
    bool gameRumble = false;
    uint8_t leds = 0;
    bool park = true;
    bool resumeButtons = false;
    Clock::time_point statusUntil{};

    const std::string& Key() const { return address.empty() ? path : address; }
};

bool IsWaiting(const std::shared_ptr<Remote>& remote) {
    std::lock_guard lock(remote->mutex);
    return remote->alive && remote->phase == Phase::Waiting;
}

class Manager final : public RemoteBackend {
public:
    void Start(bool shared, bool (*autoPair)(), bool (*rumble)(), uint8_t (*reservedSlots)(),
               std::atomic<bool>* inGame, bool netplay);
    void Stop(bool releaseOnly);
    void ResetSession();
    bool AssignPlayers(const PhysicalPlayers& players, PlayerAssignment assignment);
    void ReleaseNetplayRemote();
    void DisconnectConnection(uint32_t connection);
    void AssignWaiting();

    bool IsAttached(size_t slot) const override;
    bool ConsumeWake(size_t slot) override;
    bool PopInputReport(size_t slot, std::vector<uint8_t>& report) override;
    void SendOutputReport(size_t slot, const uint8_t* report, size_t size) override;
    void OnLinkStateChanged(size_t slot, Bluetooth::LinkState state) override;
    void OnGuestDisconnect(size_t slot) override;
    void OnGuestInquiry(bool active) override;
    const char* DeviceName(size_t slot) const override;

    SlotInfo Slot(size_t slot) override;
    PairingInfo Pairing() override;
    void StartPairing() override;
    void Disconnect(size_t slot) override;
    size_t Waiting() override;
    std::string Notice() override { return Platform::Notice(); }

private:
    std::shared_ptr<Remote> At(size_t slot, bool includeParked = false) const;
    void ScanLoop();
    void DiscoveryLoop();
    void Enumerate();
    void Reap();
    bool BetweenGames() const { return m_inGame && !m_inGame->load(); }
    void Assign(size_t slot, const std::shared_ptr<Remote>& remote, bool parked = false);
    void VacateInactiveSlots();
    void UpdateReservations(uint8_t reserved);
    bool Displaced(const std::shared_ptr<Remote>& remote) const;
    void Open(const SDL_hid_device_info& info);
    static void SetPhase(Remote& remote, Phase phase);
    void PowerOff(const std::shared_ptr<Remote>& remote);
    static void ReadLoop(std::shared_ptr<Remote> remote);
    void WriteLoop(std::shared_ptr<Remote> remote);

    bool m_shared = false;
    bool (*m_autoPair)() = nullptr;
    bool (*m_rumble)() = nullptr;
    uint8_t (*m_reservedSlots)() = nullptr;
    std::atomic<bool>* m_inGame = nullptr;
    std::array<std::weak_ptr<Remote>, Bluetooth::kRemoteSlots> m_displaced;

    mutable std::mutex m_mutex;
    std::array<std::shared_ptr<Remote>, Bluetooth::kRemoteSlots> m_slots;
    std::array<Bluetooth::LinkState, Bluetooth::kRemoteSlots> m_links{};
    std::vector<std::shared_ptr<Remote>> m_waiting;
    std::map<std::string, size_t> m_lastSlot;
    // standalone netplay starts with an empty key until player one connects
    std::optional<std::string> m_netplayKey;
    uint32_t m_connections = 0;
    std::map<std::string, Clock::time_point> m_cooldown;
    std::set<std::string> m_refusedLogged;
    // devices paired but switched off when last seen
    std::map<std::string, std::string> m_dormant;
    Clock::time_point m_lastEnumerate{};
    uint32_t m_deviceChanges = 0;

    std::atomic<bool> m_running{false};
    std::thread m_scanner;
    std::mutex m_scanMutex;
    std::condition_variable m_scanCv;

    std::thread m_discovery;
    std::mutex m_discoveryMutex;
    std::condition_variable m_discoveryCv;
    std::atomic<bool> m_cancelDiscovery{false};
    std::atomic<bool> m_searching{false};
    bool m_guestSearching = false;
    Clock::time_point m_guestSearchUntil{};
    Clock::time_point m_pairingUntil{};
    std::string m_pairingStatus;
};

// a standalone inquiry can outlive static destruction
Manager& TheManager() {
    static Manager* manager = new Manager();
    return *manager;
}

std::shared_ptr<Remote> Manager::At(size_t slot, bool includeParked) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (slot >= m_slots.size() || !m_slots[slot] || (m_slots[slot]->parked && !includeParked)) return nullptr;
    return m_slots[slot];
}

bool Manager::IsAttached(size_t slot) const {
    const auto remote = At(slot);
    if (!remote || !remote->alive) return false;
    std::lock_guard lock(remote->mutex);
    return remote->phase == Phase::Waiting || remote->phase == Phase::Linked;
}

bool Manager::ConsumeWake(size_t slot) {
    const auto remote = At(slot);
    if (!remote || !remote->alive) return false;
    std::lock_guard lock(remote->mutex);
    if (remote->phase != Phase::Waiting || !remote->wake) return false;
    remote->wake = false;
    return true;
}

bool Manager::PopInputReport(size_t slot, Report& report) {
    const auto remote = At(slot);
    if (!remote || !remote->alive) return false;
    std::lock_guard lock(remote->mutex);
    if (remote->input.empty()) return false;
    report = std::move(remote->input.front());
    remote->input.pop_front();
    return true;
}

void Manager::SendOutputReport(size_t slot, const uint8_t* report, size_t size) {
    const auto remote = At(slot);
    if (!remote || !remote->alive || size < 2) return;
    std::lock_guard lock(remote->mutex);
    if (remote->phase != Phase::Linked) return;
    remote->gameRumble = (report[1] & 0x01) != 0;
    // a stalled link drops the oldest sound, everything else stays in order
    const auto isSound = [](const Report& queued) { return queued[0] == kReportSpeakerData; };
    auto& writes = remote->writes;
    if (report[0] == kReportSpeakerData && std::count_if(writes.begin(), writes.end(), isSound) >= kSoundQueueLimit) {
        writes.erase(std::find_if(writes.begin(), writes.end(), isSound));
    }
    writes.emplace_back(report, report + size);
    remote->writeCv.notify_one();
}

// caller holds the remote mutex
void Manager::SetPhase(Remote& remote, Phase phase) {
    remote.phase = phase;
    remote.resumeButtons = false;
    remote.wake = phase == Phase::Waiting;
    remote.gameRumble = false;
    remote.extensionRead = {};
    remote.input.clear();
    remote.writes.clear();
    if (phase != Phase::Linked) remote.park = phase != Phase::PoweringOff;
    remote.writeCv.notify_one();
}

void Manager::OnLinkStateChanged(size_t slot, Bluetooth::LinkState state) {
    std::lock_guard lock(m_mutex);
    if (slot >= m_slots.size() || (m_slots[slot] && m_slots[slot]->parked)) return;
    m_links[slot] = state;
    const auto& remote = m_slots[slot];
    if (!remote) return;
    std::lock_guard remoteLock(remote->mutex);
    if (state == Bluetooth::LinkState::Ready && remote->phase == Phase::Waiting) {
        SetPhase(*remote, Phase::Linked);
        std::cerr << "Wii Remote " << (slot + 1) << " connected to the game" << std::endl;
    } else if (state == Bluetooth::LinkState::Down && remote->phase == Phase::Linked) {
        SetPhase(*remote, Phase::Waiting);
    }
}

void Manager::OnGuestDisconnect(size_t slot) {
    const auto remote = At(slot);
    if (!remote) return;
    std::cerr << "Wii Remote " << (slot + 1) << " disconnected by the game" << std::endl;
    if (!m_shared) return PowerOff(remote);
    std::lock_guard lock(remote->mutex);
    if (remote->phase != Phase::PoweringOff) SetPhase(*remote, Phase::Asleep);
}

void Manager::PowerOff(const std::shared_ptr<Remote>& remote) {
    const bool supported = !remote->address.empty() && Platform::Query().powerOff;
    std::lock_guard lock(remote->mutex);
    if (!remote->alive || remote->phase == Phase::PoweringOff) return;
    SetPhase(*remote, supported ? Phase::PoweringOff : Phase::Asleep);
}

void Manager::OnGuestInquiry(bool active) {
    {
        std::lock_guard lock(m_discoveryMutex);
        m_guestSearching = active;
        if (!active) m_guestSearchUntil = Clock::now() + kGuestSearchTail;
    }
    m_discoveryCv.notify_all();
}

const char* Manager::DeviceName(size_t slot) const {
    const auto remote = At(slot);
    return remote && remote->plus ? "Nintendo RVL-CNT-01-TR" : "Nintendo RVL-CNT-01";
}

void Manager::Start(bool shared, bool (*autoPair)(), bool (*rumble)(), uint8_t (*reservedSlots)(),
                    std::atomic<bool>* inGame, bool netplay) {
    if (m_running.exchange(true)) return;
    m_shared = shared;
    m_autoPair = autoPair;
    m_rumble = rumble;
    m_reservedSlots = reservedSlots;
    m_inGame = inGame;
    m_cancelDiscovery = false;
    if (SDL_hid_init() != 0) {
        std::cerr << "Wii Remotes: HID access unavailable: " << SDL_GetError() << std::endl;
        m_running = false;
        return;
    }
    if (netplay) m_netplayKey.emplace();
    m_scanner = std::thread([this] { ScanLoop(); });
    m_discovery = std::thread([this] { DiscoveryLoop(); });
    const std::string notice = Platform::Notice();
    if (!notice.empty()) {
        std::cerr << "Wii Remotes: " << notice << std::endl;
    }
}

void Manager::Stop(bool releaseOnly) {
    if (!m_running.exchange(false)) return;
    m_cancelDiscovery = true;
    m_scanCv.notify_all();
    m_discoveryCv.notify_all();
    if (m_scanner.joinable()) m_scanner.join();
    if (m_discovery.joinable()) {
        // a shared host may restart after another process releases the remotes
        if (m_shared) m_discovery.join();
        else m_discovery.detach();
    }
    if (m_shared) {
        std::lock_guard lock(m_discoveryMutex);
        m_guestSearching = false;
        m_guestSearchUntil = {};
        m_pairingUntil = {};
        m_pairingStatus.clear();
    }

    std::vector<std::shared_ptr<Remote>> remotes;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& remote : m_slots) {
            if (remote) remotes.push_back(remote);
            remote.reset();
        }
        remotes.insert(remotes.end(), m_waiting.begin(), m_waiting.end());
        m_waiting.clear();
        m_netplayKey.reset();
        m_displaced = {};
        m_links.fill(Bluetooth::LinkState::Down);
        m_lastEnumerate = {};
        m_cooldown.clear();
        m_dormant.clear();
    }
    for (const auto& remote : remotes) {
        std::lock_guard lock(remote->mutex);
        remote->alive = false;
        remote->writeCv.notify_all();
    }
    for (const auto& remote : remotes) {
        if (remote->writer.joinable()) remote->writer.join();
        if (remote->reader.joinable()) remote->reader.join();
        if (remote->device != nullptr) {
            Park(remote->device, 0, m_shared);
            SDL_hid_close(remote->device);
            remote->device = nullptr;
        }
        if (!releaseOnly && Platform::Query().powerOff && !remote->address.empty()) {
            Platform::PowerOff(remote->address);
        }
    }
    if (m_shared) SDL_hid_exit();
}

void Manager::ScanLoop() {
    while (m_running) {
        Reap();
        Enumerate();
        AssignWaiting();
        std::unique_lock<std::mutex> lock(m_scanMutex);
        m_scanCv.wait_for(lock, kScanInterval, [this] { return !m_running; });
    }
}

void Manager::Reap() {
    std::vector<std::shared_ptr<Remote>> dead;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& remote : m_slots) {
            if (remote && !remote->alive) {
                dead.push_back(remote);
                remote.reset();
            }
        }
        for (auto it = m_waiting.begin(); it != m_waiting.end();) {
            if (!(*it)->alive) {
                dead.push_back(*it);
                it = m_waiting.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto& remote : dead) {
        remote->writeCv.notify_all();
        if (remote->writer.joinable()) remote->writer.join();
        if (remote->reader.joinable()) remote->reader.join();
        if (remote->device != nullptr) SDL_hid_close(remote->device);
        remote->device = nullptr;
        std::cerr << "Wii Remote " << (remote->address.empty() ? remote->path : remote->address)
                  << " disconnected from the PC" << std::endl;
        m_cooldown[remote->path] = Clock::now() + std::chrono::seconds(1);
        if (!remote->address.empty()) m_dormant[remote->path] = remote->address;
    }
}

void Manager::Enumerate() {
    const Uint32 changes = SDL_hid_device_change_count();
    const auto now = Clock::now();
    bool fullSlots = false;
    bool anyRemote = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto reserved = m_reservedSlots();
        fullSlots = true;
        for (size_t i = 0; i < m_slots.size(); ++i) {
            if (!m_slots[i] && !(reserved & (1u << i))) fullSlots = false;
        }
        anyRemote = !m_waiting.empty() ||
                    std::any_of(m_slots.begin(), m_slots.end(), [](const auto& remote) { return remote != nullptr; });
    }
    bool pairing = false;
    {
        std::lock_guard<std::mutex> lock(m_discoveryMutex);
        pairing = m_guestSearching || now < m_guestSearchUntil || now < m_pairingUntil;
    }
    if (fullSlots) return;
    if (changes == m_deviceChanges) {
        if (now - m_lastEnumerate < kEnumerateInterval) return;
        // a second remote can return without a device change or a visible dormant path
        if (anyRemote && !pairing && now - m_lastEnumerate < kProbeCooldown &&
            std::none_of(m_dormant.begin(), m_dormant.end(),
                         [](const auto& entry) { return Platform::MaybeConnected(entry.second); })) {
            return;
        }
    }
    m_deviceChanges = changes;
    m_lastEnumerate = now;

    std::set<std::string> open;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& remote : m_slots) {
            if (remote) open.insert(remote->path);
        }
        for (const auto& remote : m_waiting) open.insert(remote->path);
    }
    std::set<std::string> listed;
    SDL_hid_device_info* list = SDL_hid_enumerate(kNintendoVendor, 0);
    for (const SDL_hid_device_info* info = list; info != nullptr; info = info->next) {
        if (info->path == nullptr || (info->product_id != kProductRemote && info->product_id != kProductRemotePlus)) {
            continue;
        }
        listed.insert(info->path);
        if (open.count(info->path) != 0) continue;
        const auto cooldown = m_cooldown.find(info->path);
        if (cooldown != m_cooldown.end() && now < cooldown->second) continue;
        open.insert(info->path);
        Open(*info);
    }
    SDL_hid_free_enumeration(list);
    for (auto it = m_dormant.begin(); it != m_dormant.end();) {
        it = listed.count(it->first) != 0 ? std::next(it) : m_dormant.erase(it);
    }
}

void Manager::Open(const SDL_hid_device_info& info) {
    const std::string path = info.path;
    const std::string address = Platform::AddressFor(info);
    const std::string name = Platform::NameFor(address, info);
    // other devices can share the same product id
    if (name.find("-UC") != std::string::npos || name.find("RVL-WBC") != std::string::npos) {
        m_cooldown[path] = Clock::time_point::max();
        return;
    }
    if (!address.empty() && !Platform::MaybeConnected(address)) {
        // a button press can reconnect this device
        m_cooldown[path] = Clock::now() + kScanInterval;
        m_dormant[path] = address;
        return;
    }
    if (!Platform::Usable(info)) {
        if (m_refusedLogged.insert(path).second) {
            std::cerr << "Wii Remote " << address << " is held by the system driver: " << Platform::Notice()
                      << std::endl;
        }
        m_cooldown[path] = Clock::now() + std::chrono::seconds(10);
        return;
    }
    SDL_hid_device* device = SDL_hid_open_path(path.c_str());
    if (device == nullptr) {
        m_cooldown[path] = Clock::now() + kProbeCooldown;
        return;
    }
    // a paired device can have a hid handle even when powered off
    const uint8_t status[] = {0x15, 0x00};
    if (SDL_hid_write(device, status, sizeof(status)) < 0) {
        SDL_hid_close(device);
        m_cooldown[path] = Clock::now() + kProbeCooldown;
        if (!address.empty()) m_dormant[path] = address;
        return;
    }
    m_dormant.erase(path);

    auto remote = std::make_shared<Remote>();
    remote->path = path;
    remote->address = address;
    // the launcher reads a signed 32-bit number and reserves zero for old helpers
    if (m_connections == INT32_MAX) m_connections = 0;
    remote->connection = ++m_connections;
    remote->plus = info.product_id == kProductRemotePlus;
    remote->device = device;
    remote->reader = std::thread(ReadLoop, remote);
    std::cerr << (remote->plus ? "Wii Remote Plus " : "Wii Remote ")
              << (address.empty() ? path : address) << " connected to the PC" << std::endl;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_waiting.push_back(remote);
    }
    // between games the scan first opens every remote, to know if this one is alone
    if (!BetweenGames()) AssignWaiting();
    remote->writer = std::thread(&Manager::WriteLoop, this, remote);
}

void Manager::Assign(size_t slot, const std::shared_ptr<Remote>& remote, bool parked) {
    m_slots[slot] = remote;
    if (slot == 0 && m_netplayKey && m_netplayKey->empty()) *m_netplayKey = remote->Key();
    if (m_shared) {
        std::lock_guard lock(remote->mutex);
        remote->parked = parked;
        remote->leds = parked ? 0 : static_cast<uint8_t>(0x10 << slot);
        // changing players must not wake a remote the guest disconnected
        if (remote->phase != Phase::PoweringOff) SetPhase(*remote, remote->phase);
    }
}

bool Manager::AssignPlayers(const PhysicalPlayers& players, PlayerAssignment assignment) {
    std::lock_guard lock(m_mutex);
    if (!m_shared || !BetweenGames() || m_reservedSlots()) return false;
    const bool launch = assignment != PlayerAssignment::Update;
    const bool netplay = assignment == PlayerAssignment::LaunchNetplay;
    if (netplay && (!players[0].connection || players[0].parked)) return false;
    VacateInactiveSlots();
    if (launch && std::find(m_slots.begin(), m_slots.end(), nullptr) != m_slots.end() &&
        std::any_of(m_waiting.begin(), m_waiting.end(), IsWaiting)) return false;

    // validate the whole permutation before touching a slot or signalling any writer
    auto remaining = m_slots;
    decltype(m_slots) next{};
    for (size_t i = 0; i < players.size(); ++i) {
        if (m_links[i] != Bluetooth::LinkState::Down) return false;
        if (!players[i].connection) continue;
        auto it = std::find_if(remaining.begin(), remaining.end(), [&](const auto& remote) {
            return remote && remote->connection == players[i].connection;
        });
        if (it == remaining.end() || !IsWaiting(*it)) return false;
        next[i] = std::move(*it);
    }
    if (std::any_of(remaining.begin(), remaining.end(), [](const auto& remote) { return remote != nullptr; })) return false;

    for (size_t i = 0; i < next.size(); ++i) {
        const auto& remote = next[i];
        if (!remote) m_slots[i].reset();
        else if (remote != m_slots[i] || remote->parked != players[i].parked) {
            Assign(i, remote, players[i].parked);
            m_lastSlot[remote->Key()] = i;
        }
    }
    // commit the handoff under the same lock as the connection check
    if (netplay) m_netplayKey = m_slots[0]->Key();
    if (launch) *m_inGame = true;
    return true;
}

void Manager::ReleaseNetplayRemote() {
    std::lock_guard lock(m_mutex);
    m_netplayKey.reset();
}

bool Manager::Displaced(const std::shared_ptr<Remote>& remote) const {
    return std::any_of(m_displaced.begin(), m_displaced.end(), [&](const auto& original) {
        return original.lock() == remote;
    });
}

// called with the slot mutex held. preserve the original player through successive mask changes.
void Manager::UpdateReservations(uint8_t reserved) {
    for (size_t i = m_slots.size(); i-- > 0;) {
        if (!(reserved & (1u << i)) || m_links[i] != Bluetooth::LinkState::Down ||
            !m_slots[i] || m_slots[i]->parked) continue;
        auto remote = std::move(m_slots[i]);
        if (!Displaced(remote)) m_displaced[i] = remote;
        m_waiting.insert(m_waiting.begin(), remote);
        if (m_shared) {
            std::lock_guard lock(remote->mutex);
            remote->leds = 0;
            if (remote->phase != Phase::PoweringOff) SetPhase(*remote, remote->phase);
        }
    }
    for (size_t i = 0; i < m_slots.size(); ++i) {
        if ((reserved & (1u << i)) || m_links[i] != Bluetooth::LinkState::Down || m_slots[i]) continue;
        const auto remote = m_displaced[i].lock();
        if (!remote || !remote->alive) continue;
        auto slot = std::find(m_slots.begin(), m_slots.end(), remote);
        if (slot != m_slots.end()) {
            if (m_links[slot - m_slots.begin()] != Bluetooth::LinkState::Down) continue;
            slot->reset();
        } else {
            auto waiting = std::find(m_waiting.begin(), m_waiting.end(), remote);
            if (waiting == m_waiting.end()) continue;
            m_waiting.erase(waiting);
        }
        Assign(i, remote);
        m_displaced[i].reset();
    }
}

void Manager::ResetSession() {
    {
        std::lock_guard lock(m_discoveryMutex);
        m_guestSearching = false;
        m_guestSearchUntil = {};
    }
    {
        std::lock_guard lock(m_mutex);
        m_links.fill(Bluetooth::LinkState::Down);
        const auto reset = [](const std::shared_ptr<Remote>& remote) {
            if (!remote) return;
            std::lock_guard remoteLock(remote->mutex);
            if (remote->phase != Phase::PoweringOff) SetPhase(*remote, Phase::Waiting);
        };
        for (const auto& remote : m_slots) reset(remote);
        // a remote put to sleep by the launcher never belonged to this game
        for (const auto& remote : m_waiting) {
            if (IsWaiting(remote) || Displaced(remote)) reset(remote);
        }
    }
    AssignWaiting();
}

// a disconnect is already visible to the launcher before the next scan closes the handle
void Manager::VacateInactiveSlots() {
    for (auto& remote : m_slots) {
        if (!remote) continue;
        std::lock_guard remoteLock(remote->mutex);
        if (remote->alive && remote->phase != Phase::Asleep && remote->phase != Phase::PoweringOff) continue;
        remote->leds = 0;
        remote->park = true;
        remote->writeCv.notify_one();
        m_waiting.push_back(std::exchange(remote, nullptr));
    }
}

void Manager::AssignWaiting() {
    std::lock_guard<std::mutex> lock(m_mutex);
    uint8_t reserved = m_reservedSlots();
    if (m_netplayKey) reserved &= 0xfe;
    UpdateReservations(reserved);
    const bool betweenGames = BetweenGames();
    if (betweenGames) VacateInactiveSlots();
    const bool alone = betweenGames && std::count_if(m_waiting.begin(), m_waiting.end(), IsWaiting) == 1 &&
                       std::none_of(m_slots.begin(), m_slots.end(), [](const auto& remote) { return remote != nullptr; });
    for (auto it = m_waiting.begin(); it != m_waiting.end();) {
        const std::shared_ptr<Remote>& remote = *it;
        if (!IsWaiting(remote)) {
            ++it;
            continue;
        }
        const auto& key = remote->Key();
        size_t slot = Bluetooth::kRemoteSlots;
        const auto last = m_lastSlot.find(key);
        // keep both the slot and the key reserved until the guest drops the old link
        const auto free = [&](size_t i) {
            if (m_netplayKey && !m_netplayKey->empty() && (i == 0) != (key == *m_netplayKey)) return false;
            return !(reserved & (1u << i)) && !m_slots[i] && m_displaced[i].expired() &&
                   m_links[i] == Bluetooth::LinkState::Down;
        };
        if (alone && free(0)) {
            slot = 0;
        } else if (last != m_lastSlot.end() && free(last->second)) {
            slot = last->second;
        } else {
            for (size_t i = 0; i < m_slots.size(); ++i) {
                if (free(i)) {
                    slot = i;
                    break;
                }
            }
        }
        // the connection may have changed while a gamepad held the original slot
        if (last != m_lastSlot.end() && (reserved & (1u << last->second)) && !m_slots[last->second] &&
            m_displaced[last->second].expired()) m_displaced[last->second] = remote;
        if (slot == Bluetooth::kRemoteSlots) {
            // a later device may be the only one allowed in the remaining slot
            if (!m_netplayKey) return;
            ++it;
            continue;
        }
        Assign(slot, remote);
        if (!Displaced(remote)) m_lastSlot[key] = slot;
        it = m_waiting.erase(it);
    }
}

void Manager::ReadLoop(std::shared_ptr<Remote> remote) {
    std::array<uint8_t, 32> buffer{};
    while (remote->alive) {
        const int read = SDL_hid_read_timeout(remote->device, buffer.data(), buffer.size(), kReadTimeoutMs);
        if (read < 0) {
            std::lock_guard lock(remote->mutex);
            remote->alive = false;
            remote->writeCv.notify_all();
            break;
        }
        if (read == 0) continue;
        const size_t size = ReportSize(buffer[0], static_cast<size_t>(read));
        if (size == 0) continue;
        Report report(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(size));

        std::lock_guard lock(remote->mutex);
        if (report[0] == 0x20) {
            remote->battery = BatteryBars(report[6]);
            const bool attached = (report[3] & 0x02) != 0;
            // extension changes stop data reports. only the guest sets the mode while linked.
            if (attached != remote->extensionAttached &&
                (remote->phase == Phase::Waiting || remote->phase == Phase::Asleep)) {
                remote->resumeButtons = true;
                remote->writeCv.notify_one();
            }
            remote->extensionAttached = attached;
            if (!attached) {
                remote->extension = "Extension";
                remote->extensionRead = {};
            }
        }
        // drain reports from the previous game through the host's status request
        if (remote->park || remote->statusUntil == Clock::time_point::max()) continue;
        if (Clock::now() < remote->statusUntil) {
            if (report[0] == 0x20) {
                remote->statusUntil = {};
                remote->writeCv.notify_one();
            }
            continue;
        }
        if (remote->phase == Phase::Linked) {
            if (const auto* name = remote->extensionRead.ObserveInput(report)) remote->extension = name;
            if (remote->input.size() >= kInputQueueLimit) {
                auto stale = std::find_if(remote->input.begin(), remote->input.end(),
                                          [](const Report& r) { return r[0] >= 0x30; });
                if (stale == remote->input.end() && report[0] >= 0x30) continue;
                remote->input.erase(stale != remote->input.end() ? stale : remote->input.begin());
            }
            remote->input.push_back(std::move(report));
        } else if (Buttons(report) != 0) {
            if (remote->phase == Phase::Asleep) SetPhase(*remote, Phase::Waiting);
            if (remote->phase == Phase::Waiting) remote->wake = true;
        }
    }
}

void Manager::WriteLoop(std::shared_ptr<Remote> remote) {
    auto lastWrite = Clock::now();
    auto lastBlink = Clock::time_point{};
    auto lastStatus = Clock::time_point{};
    bool blinkOn = false;
    bool appliedRumble = false;
    auto nextSound = Clock::time_point{};
    const auto write = [&](const Report& report) {
        const bool sound = report[0] == kReportSpeakerData;
        if (sound) {
            // the remote plays two samples per byte at 6 kHz and hardly buffers any
            std::this_thread::sleep_until(nextSound);
            nextSound = std::max(nextSound, Clock::now() - std::chrono::milliseconds(3)) +
                        std::chrono::microseconds((report[1] >> 3) * 1'000'000 / 3'000);
        }
        bool written = SDL_hid_write(remote->device, report.data(), report.size()) >= 0;
        if (!written && sound) {
            // some adapters reject the sound even when everything else works
            const uint8_t rumble[]{0x10, static_cast<uint8_t>(report[1] & 0x01)};
            if ((rumble[1] != 0) == appliedRumble && Clock::now() - lastWrite < kKeepAlive) return true;
            written = SDL_hid_write(remote->device, rumble, sizeof(rumble)) >= 0;
        }
        if (!written) {
            remote->alive = false;
            return false;
        }
        lastWrite = Clock::now();
        appliedRumble = (report[1] & 0x01) != 0;
        return true;
    };
    std::unique_lock lock(remote->mutex);
    while (remote->alive) {
        remote->writeCv.wait_for(lock, std::chrono::milliseconds(100), [&] {
            return !remote->alive || remote->phase == Phase::PoweringOff || remote->park || remote->resumeButtons ||
                   (!remote->writes.empty() && Clock::now() >= remote->statusUntil);
        });
        if (!remote->alive) break;
        const auto phase = remote->phase;
        if (phase == Phase::PoweringOff) {
            lock.unlock();
            const bool requested = Platform::PowerOff(remote->address);
            lock.lock();
            if (requested) {
                remote->writeCv.wait_for(lock, std::chrono::seconds(5), [&] { return !remote->alive; });
            }
            // if the os couldn't disconnect it, a button press can wake it
            if (remote->alive) SetPhase(*remote, Phase::Asleep);
            continue;
        }

        const auto now = Clock::now();
        if (remote->park) {
            const uint8_t leds = remote->leds;
            remote->park = false;
            if (m_shared) remote->statusUntil = Clock::time_point::max();
            lock.unlock();
            if (!Park(remote->device, leds, m_shared)) {
                remote->alive = false;
                break;
            }
            appliedRumble = false;
            lastWrite = Clock::now();
            if (m_shared) {
                lock.lock();
                remote->statusUntil = Clock::now() + kStatusTimeout;
                lock.unlock();
                if (!write({0x15, 0x00})) break;
                lastStatus = now;
            }
            blinkOn = false;
            lastBlink = now;
            lock.lock();
            continue;
        }

        Report report;
        if (phase == Phase::Linked) {
            if (now < remote->statusUntil) continue;
            const bool rumbleAllowed = m_rumble();
            if (!remote->writes.empty()) {
                report = std::move(remote->writes.front());
                remote->writes.pop_front();
                remote->extensionRead.ObserveOutput(report);
                if (!rumbleAllowed) report[1] &= 0xFE;
            } else {
                const bool wanted = remote->gameRumble && rumbleAllowed;
                if (wanted != appliedRumble || now - lastWrite >= kKeepAlive) {
                    report = {0x10, static_cast<uint8_t>(wanted ? 0x01 : 0x00)};
                }
            }
        } else if (std::exchange(remote->resumeButtons, false)) {
            report = {0x12, 0x00, 0x30};
        } else if (!m_shared && phase == Phase::Waiting && now - lastBlink >= kBlinkInterval) {
            blinkOn = !blinkOn;
            lastBlink = now;
            report = {0x11, static_cast<uint8_t>(blinkOn ? 0xF0 : 0x00)};
        } else if (m_shared && now - lastStatus >= kStatusInterval) {
            lastStatus = now;
            remote->statusUntil = now + kStatusTimeout;
            report = {0x15, 0x00};
        } else if (now - lastWrite >= kKeepAlive) {
            // also how windows notices a remote that went away
            report = {0x10, 0x00};
        }
        if (!report.empty()) {
            lock.unlock();
            if (!write(report)) break;
            lock.lock();
        }
    }
    remote->writeCv.notify_all();
}

void Manager::DiscoveryLoop() {
    while (m_running) {
        const bool available = Platform::Query().pairing;
        bool automatic = false;
        bool explicitPair = false;
        {
            std::unique_lock<std::mutex> lock(m_discoveryMutex);
            const auto now = Clock::now();
            bool anyRemote = false;
            {
                std::lock_guard<std::mutex> slotLock(m_mutex);
                for (const auto& remote : m_slots) anyRemote |= remote != nullptr;
                anyRemote |= !m_waiting.empty();
            }
            explicitPair = now < m_pairingUntil;
            if (!explicitPair && m_pairingUntil != Clock::time_point{}) {
                m_pairingUntil = {};
                m_pairingStatus.clear();
            }
            const bool requested = m_guestSearching || now < m_guestSearchUntil || explicitPair;
            automatic = !requested && !anyRemote && m_autoPair();
            if (!available || !(requested || automatic)) {
                m_searching = false;
                m_discoveryCv.wait_for(lock, std::chrono::seconds(1));
                continue;
            }
        }
        // keep the radio free for incoming connections from sleeping remotes
        m_searching = !automatic || !Platform::HasPairedRemote();
        if (m_searching) {
            std::string status;
            const int connected = Platform::DiscoverAndPair(m_cancelDiscovery, status, explicitPair);
            std::lock_guard<std::mutex> lock(m_discoveryMutex);
            if (!status.empty()) m_pairingStatus = status;
            if (connected > 0) {
                if (explicitPair) m_pairingUntil = {};
                m_scanCv.notify_all();
                continue;
            }
        }
        if (automatic) {
            std::unique_lock<std::mutex> lock(m_discoveryMutex);
            m_discoveryCv.wait_for(lock, kAutoPairPause, [this] {
                return !m_running || m_guestSearching || Clock::now() < m_guestSearchUntil ||
                       Clock::now() < m_pairingUntil;
            });
        }
    }
    m_searching = false;
}

SlotInfo Manager::Slot(size_t slot) {
    SlotInfo info;
    std::lock_guard lock(m_mutex);
    if (slot >= m_slots.size()) return info;
    info.link = m_links[slot];
    const auto& remote = m_slots[slot];
    if (!remote || !remote->alive) return info;
    std::lock_guard remoteLock(remote->mutex);
    if (remote->phase == Phase::PoweringOff) return info;
    info.attached = true;
    info.asleep = remote->phase == Phase::Asleep;
    info.model = remote->plus ? "Wii Remote Plus" : "Wii Remote";
    if (remote->extensionAttached) info.extension = remote->extension;
    info.battery = remote->battery;
    info.connection = remote->connection;
    info.parked = remote->parked;
    return info;
}

PairingInfo Manager::Pairing() {
    PairingInfo info;
    info.supported = Platform::Query().pairing && m_running;
    info.searching = m_searching;
    std::lock_guard<std::mutex> lock(m_discoveryMutex);
    info.status = m_pairingStatus;
    return info;
}

void Manager::StartPairing() {
    {
        std::lock_guard<std::mutex> lock(m_discoveryMutex);
        m_pairingUntil = Clock::now() + kPairingWindow;
        m_pairingStatus = "Press the red SYNC button once to save this Wii Remote.";
    }
    m_discoveryCv.notify_all();
}

void Manager::Disconnect(size_t slot) {
    if (const auto remote = At(slot, BetweenGames())) {
        PowerOff(remote);
        if (BetweenGames()) AssignWaiting();
    }
}

void Manager::DisconnectConnection(uint32_t connection) {
    {
        std::lock_guard lock(m_mutex);
        if (!connection || !BetweenGames()) return;
        const auto it = std::find_if(m_slots.begin(), m_slots.end(), [connection](const auto& remote) {
            return remote && remote->connection == connection;
        });
        if (it == m_slots.end()) return;
        PowerOff(*it);
    }
    AssignWaiting();
}

size_t Manager::Waiting() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::count_if(m_waiting.begin(), m_waiting.end(), IsWaiting);
}

} // namespace PhysicalDetail

RemoteBackend& PhysicalRemotes() {
    return PhysicalDetail::TheManager();
}

void StartPhysical(bool shared, bool (*autoPair)(), bool (*rumble)(), uint8_t (*reservedSlots)(),
                   std::atomic<bool>* inGame, bool netplay) {
    PhysicalDetail::TheManager().Start(shared, autoPair, rumble, reservedSlots, inGame, netplay);
}

bool AssignPhysicalPlayers(const PhysicalPlayers& players, PlayerAssignment assignment) {
    return PhysicalDetail::TheManager().AssignPlayers(players, assignment);
}

void ReleaseNetplayRemote() {
    PhysicalDetail::TheManager().ReleaseNetplayRemote();
}

void DisconnectPhysicalConnection(uint32_t connection) {
    PhysicalDetail::TheManager().DisconnectConnection(connection);
}

void StopPhysical(bool releaseOnly) {
    PhysicalDetail::TheManager().Stop(releaseOnly);
}

void ResetPhysicalSession() {
    PhysicalDetail::TheManager().ResetSession();
}

void RefreshPhysicalReservation() {
    PhysicalDetail::TheManager().AssignWaiting();
}

} // namespace Wiimote
