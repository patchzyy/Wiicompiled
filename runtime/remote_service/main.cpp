#include "physical_remotes.h"
#include "remote_channel.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <mmsystem.h>
#endif

namespace {
using namespace Wiimote;
using namespace Wiimote::Ipc;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

std::atomic<bool> rumble{true}, autoPair{true}, inGame{false};
std::atomic<uint8_t> reservedSlots{0};
std::mutex commandMutex;
std::vector<std::string> commands;
std::atomic<bool> launcher{true};

void ReadCommands() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.ends_with('\r')) line.pop_back();
        std::lock_guard lock(commandMutex);
        commands.push_back(line);
    }
    launcher = false;
}

uint8_t ExtensionId(const std::string& name) {
    if (name.empty()) return 0;
    if (name == "Nunchuk") return 1;
    if (name == "Classic Controller") return 2;
    if (name == "Classic Controller Pro") return 3;
    return 4;
}

// four connection numbers in player order. zero is empty and p keeps a remote parked.
bool AssignPlayers(std::string_view args, PlayerAssignment assignment) {
    PhysicalPlayers players;
    for (auto& player : players) {
        if (!args.starts_with(' ')) return false;
        args.remove_prefix(1);
        player.parked = args.starts_with('p');
        if (player.parked) args.remove_prefix(1);
        const auto [end, error] = std::from_chars(args.data(), args.data() + args.size(), player.connection);
        if (error != std::errc{} || (player.parked && !player.connection)) return false;
        args.remove_prefix(end - args.data());
    }
    return args.empty() && AssignPhysicalPlayers(players, assignment);
}

Packet Text(Kind kind, const std::string& message) {
    Packet packet{kind};
    packet.size = static_cast<uint8_t>(std::min(packet.data.size(), message.size()));
    std::copy_n(message.begin(), packet.size, packet.data.begin());
    return packet;
}

class Service {
    RemoteBackend& host = PhysicalRemotes();
    Channel channel;
    bool enabled = true, started = false, connected = false, playing = false, launched = false;
    Clock::time_point deadline{}, nextStatus{}, launchUntil{};
    std::string previous;

    void Enable(bool value, bool release = false) {
        enabled = value;
        if (value && !started) {
            StartPhysical(true, [] { return autoPair.load(); }, [] { return rumble.load(); },
                          [] { return reservedSlots.load(); }, &inGame);
            started = true;
        } else if (!value && started && !playing) {
            StopPhysical(release);
            started = false;
        }
        nextStatus = {};
    }

    void Command(const std::string& line) {
        constexpr std::string_view netplayLaunch = "launch-netplay";
        const bool netplay = line == netplayLaunch || line.starts_with("launch-netplay ");
        if (netplay || line == "launch" || line.starts_with("launch ")) {
            const bool withPlayers = line != "launch";
            const auto assignment = netplay ? PlayerAssignment::LaunchNetplay : PlayerAssignment::Launch;
            const auto args = std::string_view(line).substr(netplay ? netplayLaunch.size() : 6);
            if (playing || (withPlayers && launched)) {
                std::cout << "busy" << std::endl;
            } else if (withPlayers && (!started || !AssignPlayers(args, assignment))) {
                std::cout << "stale" << std::endl;
            } else {
                // stays set while the game restarts
                inGame = launched = true;
                Enable(true);
                // the launcher can exit while the game is still starting
                launchUntil = Clock::now() + 20s;
                std::cout << "launched" << std::endl;
            }
        } else if (line == "ended") {
            launchUntil = {};
            launched = false;
            if (!playing) ReleaseNetplayRemote();
            inGame = playing;
        } else if (line == "release") {
            if (!playing) Enable(false, true);
            std::cout << (playing ? "busy" : "released") << std::endl;
        } else if (line == "enabled 0" || line == "enabled 1") {
            Enable(line.back() == '1');
        } else if (line == "pair" && started) {
            host.StartPairing();
        } else if (started && !inGame && line.starts_with("assign ")) {
            AssignPlayers(std::string_view(line).substr(6), PlayerAssignment::Update);
        } else if (started && !inGame && line.starts_with("disconnect-id ")) {
            const auto id = std::string_view(line).substr(14);
            uint32_t connection = 0;
            const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), connection);
            if (error == std::errc{} && end == id.data() + id.size()) DisconnectPhysicalConnection(connection);
        } else if (started && line.size() == 12 && line.starts_with("disconnect ") &&
                   line.back() >= '0' && line.back() <= '3') {
            host.Disconnect(line.back() - '0');
        }
        nextStatus = {};
    }

    bool Status() {
        const auto info = started ? host.Pairing() : PairingInfo{};
        const auto notice = started ? host.Notice() : std::string{};
        auto message = notice.empty() ? info.status : notice;
        for (auto& ch : message) if (ch == '\t' || ch == '\r' || ch == '\n') ch = ' ';
        std::ostringstream line;
        line << "v1\t" << info.supported << '\t' << info.searching << '\t' << playing << '\t' << message;
        for (uint8_t i = 0; i < Bluetooth::kRemoteSlots; ++i) {
            const SlotInfo slot = started ? host.Slot(i) : SlotInfo{};
            const bool plus = slot.model == "Wii Remote Plus";
            const uint8_t extension = ExtensionId(slot.extension);
            // a game can put a remote to sleep and wake it again, but a new one won't find it
            if (!slot.attached || (slot.asleep && !playing)) line << "\t-";
            else {
                line << '\t' << plus << ',' << slot.battery << ',' << int(extension) << ',' << slot.connection;
                if (slot.parked) line << ",p";
            }
            if (playing) {
                Packet p{Kind::Slot, i};
                if (!slot.parked) {
                    p.value = slot.attached | (slot.asleep << 1) | (plus << 2);
                    p.data[0] = static_cast<uint8_t>(slot.battery + 1);
                    p.data[1] = extension;
                }
                if (!channel.Send(p)) return false;
            }
        }
        if (launcher && previous != line.str()) {
            previous = line.str();
            std::cout << previous << std::endl;
        }
        if (!playing) return true;
        Packet pairing = Text(Kind::Pairing, info.status);
        pairing.slot = static_cast<uint8_t>(std::min<size_t>(255, host.Waiting()));
        pairing.value = info.supported | (info.searching << 1);
        return channel.Send(pairing) && channel.Send(Text(Kind::Notice, notice));
    }

    bool Handle(const Packet& p) {
        if (!playing) {
            if (p.kind != Kind::Hello || p.value != kVersion ||
                (!launcher && Clock::now() >= launchUntil)) return false;
            launchUntil = {};
            inGame = true;
            Enable(true);
            playing = true;
#if defined(_WIN32)
            timeBeginPeriod(1);
#endif
            Packet welcome{Kind::Welcome, 0, 0, kVersion};
            welcome.data[0] = 1; // reserve accepts a mask for all four players
            return Status() && channel.Send(welcome);
        }
        if (p.slot >= Bluetooth::kRemoteSlots) return false;
        switch (p.kind) {
        case Kind::Output:
            if (p.size < 1 || p.size > 22) return false;
            host.SendOutputReport(p.slot, p.data.data(), p.size);
            break;
        case Kind::Link:
            if (p.value > static_cast<uint8_t>(Bluetooth::LinkState::Ready)) return false;
            host.OnLinkStateChanged(p.slot, static_cast<Bluetooth::LinkState>(p.value));
            break;
        case Kind::GuestDisconnect: host.OnGuestDisconnect(p.slot); break;
        case Kind::Inquiry: host.OnGuestInquiry(p.value != 0); break;
        case Kind::Pair: host.StartPairing(); break;
        case Kind::Disconnect: host.Disconnect(p.slot); break;
        case Kind::Rumble: rumble = p.value != 0; break;
        case Kind::AutoPair: autoPair = p.value != 0; break;
        case Kind::Reserve:
            if (p.value >= (1u << Bluetooth::kRemoteSlots)) return false;
            reservedSlots = p.value;
            RefreshPhysicalReservation();
            break;
        default: return false;
        }
        if (p.kind != Kind::Output) nextStatus = {};
        return true;
    }

    bool Pump() {
        const auto now = Clock::now();
        if (!connected && (connected = channel.Accept())) deadline = now + 2s;
        if (connected) {
            if (!playing && now >= deadline) return false;
            for (int i = 0; i < 128; ++i) {
                Packet p;
                int read = channel.Receive(p);
                if (!read) break;
                if (read < 0 || !Handle(p)) return false;
            }
        }
        if (now >= nextStatus) {
            nextStatus = now + (playing ? 50ms : 200ms);
            if (!Status()) return false;
        }
        if (!playing) return true;
        std::vector<uint8_t> report;
        for (uint8_t i = 0; i < Bluetooth::kRemoteSlots; ++i) {
            if (host.ConsumeWake(i) && (!Status() || !channel.Send({Kind::Wake, i}))) return false;
            for (int n = 0; n < 32 && host.PopInputReport(i, report); ++n) {
                if (report.empty() || report.size() > 22) continue;
                Packet p{Kind::Input, i, static_cast<uint8_t>(report.size())};
                std::copy(report.begin(), report.end(), p.data.begin());
                if (!channel.Send(p)) return false;
            }
        }
        return true;
    }

    void Release() {
        channel.Close();
        connected = false;
        if (!playing) return;
        playing = false;
        // a game can reboot after the launcher has closed
        if (!launcher) launchUntil = Clock::now() + 3s;
#if defined(_WIN32)
        timeEndPeriod(1);
#endif
        reservedSlots = 0;
        rumble = autoPair = true;
        if (!launched) ReleaseNetplayRemote();
        ResetPhysicalSession();
        inGame = launched;
        Enable(enabled);
    }

public:
    int Run() {
        if (!channel.Listen()) return 1;
        // older launchers ignore unrecognized lines and keep using the v1 snapshots
        std::cout << "players-v1" << std::endl;
        std::cout << "netplay-v1" << std::endl;
        Enable(true);
        std::thread reader(ReadCommands);
        for (;;) {
            const bool alive = launcher.load();
            std::vector<std::string> pending;
            {
                std::lock_guard lock(commandMutex);
                pending.swap(commands);
            }
            for (const auto& line : pending) Command(line);
            if (!alive && !playing && Clock::now() >= launchUntil) break;
            if (!Pump()) Release();
            std::this_thread::sleep_for(connected ? 1ms : 16ms);
        }
        reader.join();
        Enable(false);
        return 0;
    }
};
} // namespace

int main() {
#if !defined(_WIN32)
    std::signal(SIGPIPE, SIG_IGN);
#endif
    std::cin.tie(nullptr);
    return Service().Run();
}
