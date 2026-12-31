#include "remote_client.h"

#include "remote_channel.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <mutex>
#include <thread>
#include <utility>

#if defined(_WIN32) && defined(_LIBCPP_VERSION)
#include <windows.h>
#endif

namespace Wiimote {
namespace ClientDetail {

using Bluetooth::LinkState;
using Ipc::Kind;
using Ipc::Packet;
using namespace std::chrono_literals;

constexpr size_t kMaxReport = 22;
constexpr size_t kInputLimit = 32;
constexpr size_t kOutputLimit = 256;

struct Remote {
    SlotInfo info;
    bool plus = false;
    bool wake = false;
    std::deque<Packet> input;

    void Update(const Packet& packet) {
        static constexpr const char* extensions[] = {
            "", "Nunchuk", "Classic Controller", "Classic Controller Pro", "Extension"};
        info.attached = (packet.value & 1) != 0;
        info.asleep = (packet.value & 2) != 0;
        plus = (packet.value & 4) != 0;
        if (!info.attached || info.asleep) {
            input.clear();
            wake = false;
        }
        if (!info.attached) {
            info = {};
            return;
        }
        info.model = plus ? "Wii Remote Plus" : "Wii Remote";
        info.battery = packet.data[0] <= 5 ? packet.data[0] - 1 : -1;
        info.extension = packet.data[1] < std::size(extensions) ? extensions[packet.data[1]] : "Extension";
    }

    void Push(const Packet& packet) {
        if (info.link != LinkState::Ready || !packet.size || packet.size > kMaxReport) return;
        if (input.size() == kInputLimit) {
            // keep status, read replies and acknowledgements ahead of streaming data
            auto stale = std::find_if(input.begin(), input.end(), [](const Packet& p) { return p.data[0] >= 0x30; });
            if (stale == input.end() && packet.data[0] >= 0x30) return;
            input.erase(stale == input.end() ? input.begin() : stale);
        }
        input.push_back(packet);
    }
};

class Client final : public RemoteBackend {
public:
    ~Client() override { Stop(); }

    bool Start(bool (*rumble)(), bool (*autoPair)()) {
        std::lock_guard lifecycle(m_lifecycle);
        if (m_worker.joinable()) return true;
        const char* session = std::getenv("WIICOMPILED_REMOTE_SESSION");
        if (!session || !*session) return false;
        std::unique_lock lock(m_mutex);
        m_notice.clear();
        m_state = State::Starting;
        m_worker = std::thread(&Client::Run, this, rumble, autoPair);
        m_changed.wait(lock, [this] { return m_state != State::Starting; });
        // only a launch without a session can take local ownership of the remotes.
        return true;
    }

    void Stop() {
        std::lock_guard lifecycle(m_lifecycle);
        if (!m_worker.joinable()) return;
        {
            std::lock_guard lock(m_mutex);
            m_state = State::Stopping;
            m_changed.notify_one();
        }
        m_worker.join();
    }

    void Reserve(uint8_t reserved) {
        std::lock_guard lock(m_mutex);
        if (m_state != State::Online || m_reserved == reserved) return;
        m_reserved = reserved;
        for (size_t i = 0; i < m_slots.size(); ++i)
            if (reserved & (1u << i)) m_slots[i] = {};
        // original v1 helpers interpret every nonzero value as a request for player one
        Queue({Kind::Reserve, 0, 0, static_cast<uint8_t>(m_supportsMask ? reserved : reserved & 1u)});
    }

    bool IsAttached(size_t slot) const override {
        std::lock_guard lock(m_mutex);
        return slot < m_slots.size() && m_slots[slot].info.attached && !m_slots[slot].info.asleep;
    }

    bool ConsumeWake(size_t slot) override {
        std::lock_guard lock(m_mutex);
        if (slot >= m_slots.size()) return false;
        auto& remote = m_slots[slot];
        return remote.info.attached && !remote.info.asleep && std::exchange(remote.wake, false);
    }

    bool PopInputReport(size_t slot, std::vector<uint8_t>& report) override {
        std::lock_guard lock(m_mutex);
        if (slot >= m_slots.size() || m_slots[slot].input.empty()) return false;
        auto& input = m_slots[slot].input;
        const Packet& packet = input.front();
        report.assign(packet.data.begin(), packet.data.begin() + packet.size);
        input.pop_front();
        return true;
    }

    void SendOutputReport(size_t slot, const uint8_t* report, size_t size) override {
        std::lock_guard lock(m_mutex);
        if (slot >= m_slots.size() || m_slots[slot].info.link != LinkState::Ready || !size || size > kMaxReport)
            return;
        Packet packet{Kind::Output, static_cast<uint8_t>(slot), static_cast<uint8_t>(size)};
        std::copy_n(report, size, packet.data.begin());
        Queue(packet);
    }

    void OnLinkStateChanged(size_t slot, LinkState state) override {
        std::lock_guard lock(m_mutex);
        if (slot >= m_slots.size() || (m_reserved & (1u << slot)) || m_state != State::Online) return;
        auto& remote = m_slots[slot];
        remote.input.clear();
        remote.wake = false;
        remote.info.link = state;
        Queue({Kind::Link, static_cast<uint8_t>(slot), 0, static_cast<uint8_t>(state)});
    }

    const char* DeviceName(size_t slot) const override {
        std::lock_guard lock(m_mutex);
        return slot < m_slots.size() && m_slots[slot].plus ? "Nintendo RVL-CNT-01-TR" : "Nintendo RVL-CNT-01";
    }

    SlotInfo Slot(size_t slot) override {
        std::lock_guard lock(m_mutex);
        return slot < m_slots.size() ? m_slots[slot].info : SlotInfo{};
    }

    PairingInfo Pairing() override {
        std::lock_guard lock(m_mutex);
        return m_pairing;
    }

    size_t Waiting() override {
        std::lock_guard lock(m_mutex);
        return m_waiting;
    }

    std::string Notice() override {
        std::lock_guard lock(m_mutex);
        return m_notice;
    }

    void OnGuestDisconnect(size_t slot) override { RequestDisconnect(slot, Kind::GuestDisconnect); }
    void Disconnect(size_t slot) override { RequestDisconnect(slot, Kind::Disconnect); }

    void OnGuestInquiry(bool active) override {
        std::lock_guard lock(m_mutex);
        Queue({Kind::Inquiry, 0, 0, active});
    }

    void StartPairing() override {
        std::lock_guard lock(m_mutex);
        Queue({Kind::Pair});
    }

private:
    enum class State { Starting, Unavailable, Online, Detached, Stopping };

    void RequestDisconnect(size_t slot, Kind kind) {
        std::lock_guard lock(m_mutex);
        if (slot >= m_slots.size() || !m_slots[slot].info.attached) return;
        m_slots[slot].wake = false;
        m_slots[slot].input.clear();
        Queue({kind, static_cast<uint8_t>(slot)});
    }

    void Queue(const Packet& packet) {
        if (m_state != State::Online) return;
        if (m_output.size() == kOutputLimit) {
            // never silently skip a link transition or configuration write
            auto speaker = std::find_if(m_output.begin(), m_output.end(), [](const Packet& p) {
                return p.kind == Kind::Output && p.data[0] == 0x18;
            });
            if (speaker != m_output.end()) m_output.erase(speaker);
            else if (packet.kind == Kind::Output && packet.data[0] == 0x18) return;
            else m_state = State::Detached;
        }
        if (m_state == State::Online) m_output.push_back(packet);
        m_changed.notify_one();
    }

    void Receive(const Packet& packet) {
        if (packet.size > packet.data.size()) return;
        std::lock_guard lock(m_mutex);
        if (packet.kind == Kind::Pairing) {
            m_pairing.supported = (packet.value & 1) != 0;
            m_pairing.searching = (packet.value & 2) != 0;
            m_pairing.status.assign(reinterpret_cast<const char*>(packet.data.data()), packet.size);
            m_waiting = packet.slot;
        } else if (packet.kind == Kind::Notice) {
            m_notice.assign(reinterpret_cast<const char*>(packet.data.data()), packet.size);
        } else if (packet.slot < m_slots.size() && !(m_reserved & (1u << packet.slot))) {
            auto& remote = m_slots[packet.slot];
            if (packet.kind == Kind::Slot) remote.Update(packet);
            if (packet.kind == Kind::Wake) remote.wake = true;
            if (packet.kind == Kind::Input) remote.Push(packet);
        }
    }

    State Handshake(Ipc::Channel& channel) {
        if (!channel.Connect() || !channel.Send({Kind::Hello, 0, 0, Ipc::kVersion})) return State::Unavailable;
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        while (std::chrono::steady_clock::now() < deadline) {
            Packet packet;
            const int result = channel.Receive(packet);
            if (result < 0) break;
            if (result == 0) {
                std::this_thread::sleep_for(1ms);
                continue;
            }
            if (packet.kind == Kind::Busy) return State::Detached;
            if (packet.kind == Kind::Welcome) {
                m_supportsMask = (packet.data[0] & 1) != 0;
                return packet.value == Ipc::kVersion ? State::Online : State::Unavailable;
            }
            Receive(packet);
        }
        return State::Unavailable;
    }

    void Pump(Ipc::Channel& channel, bool (*rumble)(), bool (*autoPair)()) {
        std::deque<Packet> batch;
        bool initial = true;
        bool lastRumble = false, lastAutoPair = false;
        for (;;) {
            {
                std::unique_lock lock(m_mutex);
                if (!initial && m_output.empty() && m_state == State::Online) {
#if defined(_WIN32) && defined(_LIBCPP_VERSION)
                    // libc++ rounds the remaining fraction of a millisecond down to a zero-time wait.
                    SleepConditionVariableSRW(reinterpret_cast<PCONDITION_VARIABLE>(m_changed.native_handle()),
                                              reinterpret_cast<PSRWLOCK>(m_mutex.native_handle()), 1, 0);
#else
                    m_changed.wait_for(lock, 1ms);
#endif
                }
                if (m_state != State::Online) return;
                batch.swap(m_output);
            }
            const bool vibration = !rumble || rumble();
            const bool automatic = autoPair && autoPair();
            if ((initial || vibration != lastRumble) && !channel.Send({Kind::Rumble, 0, 0, vibration})) return;
            if ((initial || automatic != lastAutoPair) && !channel.Send({Kind::AutoPair, 0, 0, automatic})) return;
            initial = false;
            lastRumble = vibration;
            lastAutoPair = automatic;
            for (const Packet& packet : batch)
                if (!channel.Send(packet)) return;
            batch.clear();
            for (int i = 0; i < 64; ++i) {
                Packet packet;
                const int result = channel.Receive(packet);
                if (result < 0) return;
                if (result == 0) break;
                Receive(packet);
            }
        }
    }

    void Run(bool (*rumble)(), bool (*autoPair)()) {
        Ipc::Channel channel;
        const State start = Handshake(channel);
        if (start == State::Online) {
            {
                std::lock_guard lock(m_mutex);
                m_state = State::Online;
                m_changed.notify_one();
            }
            Pump(channel, rumble, autoPair);
        }
        channel.Close();
        std::lock_guard lock(m_mutex);
        m_slots = {};
        m_pairing = {};
        m_reserved = 0;
        m_waiting = 0;
        m_output.clear();
        m_notice.clear();
        if (start == State::Unavailable) m_notice = "Could not connect to the Wii Remote service. Restart the game to retry.";
        if (start == State::Detached) m_notice = "Another game is using the Wii Remotes.";
        if (start == State::Online && m_state != State::Stopping)
            m_notice = "Lost connection to the Wii Remote service.";
        m_state = State::Detached;
        m_changed.notify_one();
    }

    std::mutex m_lifecycle;
    std::thread m_worker;
    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    State m_state = State::Unavailable;
    std::array<Remote, Bluetooth::kRemoteSlots> m_slots;
    std::deque<Packet> m_output;
    PairingInfo m_pairing;
    size_t m_waiting = 0;
    std::string m_notice;
    uint8_t m_reserved = 0;
    bool m_supportsMask = false;
};

Client& Service() {
    static Client client;
    return client;
}

} // namespace ClientDetail

RemoteBackend* ConnectRemoteService(bool (*rumble)(), bool (*autoPair)()) {
    auto& client = ClientDetail::Service();
    return client.Start(rumble, autoPair) ? &client : nullptr;
}

void ReserveRemoteSlots(uint8_t mask) {
    ClientDetail::Service().Reserve(mask);
}

void DisconnectRemoteService() {
    ClientDetail::Service().Stop();
}

} // namespace Wiimote
