#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "netplay_session.h"
#include "netplay_clock.h"
#include "netplay_input.h"
#include "netplay_probe.h"
#include "aurora_events.h"
#include "isa/big_endian.h"
#include "system_bridge.h"

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_init.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <span>
#include <string_view>

namespace Netplay {
namespace {

#if defined(_WIN32)
using LocalSocket = SOCKET;
constexpr LocalSocket kInvalid = INVALID_SOCKET;
#else
using LocalSocket = int;
constexpr LocalSocket kInvalid = -1;
#endif

// The native game only talks to its parent on loopback. WiiWizard owns all
// internet connections, seat allocation, buffering and retransmission.
class Bridge {
public:
    ~Bridge() {
#if defined(_WIN32)
        if (socket != kInvalid) closesocket(socket);
        if (wsa) WSACleanup();
#else
        if (socket != kInvalid) close(socket);
#endif
    }

    bool Connect(uint16_t port) {
#if defined(_WIN32)
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
        wsa = true;
        socket = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
#else
        socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#endif
        if (socket == kInvalid) return false;
        const int yes = 1;
#if defined(_WIN32)
        const DWORD timeout = 5000;
#else
        if (fcntl(socket, F_SETFD, FD_CLOEXEC) != 0) return false;
        const timeval timeout{5, 0};
#if defined(__APPLE__)
        if (setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)) != 0) return false;
#endif
#endif
        if (setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) ||
            setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&yes), sizeof(yes))) return false;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        return connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    }

    // the launcher sees the game leave now. the destructor still frees the socket.
    void Hangup() {
        if (socket == kInvalid) return;
#if defined(_WIN32)
        shutdown(socket, SD_BOTH);
#else
        shutdown(socket, SHUT_RDWR);
#endif
    }

    bool Send(std::span<const uint8_t> bytes) {
        while (!bytes.empty()) {
#ifdef MSG_NOSIGNAL
            constexpr int flags = MSG_NOSIGNAL;
#else
            constexpr int flags = 0;
#endif
            const auto sent = send(socket, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), flags);
#if !defined(_WIN32)
            if (sent < 0 && errno == EINTR) continue;
#endif
            if (sent <= 0) return false;
            bytes = bytes.subspan(sent);
        }
        return true;
    }

    bool Receive(std::span<uint8_t> bytes, bool boot) {
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + (boot ? 5s : 150s);
        while (!bytes.empty() && steady_clock::now() < deadline) {
#if defined(_WIN32)
            WSAPOLLFD request{socket, POLLRDNORM, 0};
            const int ready = WSAPoll(&request, 1, 40);
#else
            pollfd request{socket, POLLIN, 0};
            const int ready = poll(&request, 1, 40);
            if (ready < 0 && errno == EINTR) continue;
#endif
            if (ready < 0) return false;
            if (!ready) {
                // Keep the OS window responsive without advancing any guest callbacks.
                if (!boot && SDL_IsMainThread()) {
                    SDL_PumpEvents();
                    if (SDL_HasEvent(SDL_EVENT_QUIT) || SDL_HasEvent(SDL_EVENT_WINDOW_CLOSE_REQUESTED))
                        ExitForAuroraWindowClose();
                }
                continue;
            }
            const auto n = recv(socket, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
#if !defined(_WIN32)
            if (n < 0 && errno == EINTR) continue;
#endif
            if (n <= 0) return false;
            bytes = bytes.subspan(n);
        }
        return bytes.empty();
    }

private:
    LocalSocket socket = kInvalid;
#if defined(_WIN32)
    bool wsa = false;
#endif
};

Bridge bridge;
std::atomic_bool active{false};
unsigned localSlot = 0;
uint64_t frame = 0;
uint64_t history = Probe::Window::kOffset;
Probe::Window draws;
constexpr std::array<uint8_t, 4> kMagic{'W', 'W', 'N', '1'};

} // namespace

Startup Initialize() {
    const char* raw = std::getenv("WIICOMPILED_NETPLAY_V1");
    if (!raw || Active()) return Startup::Failed;
    const std::string_view value(raw);
    const auto separator = value.find(':');
    if (separator == 0 || separator > 5 || value.size() != separator + 65) return Startup::Failed;
    uint16_t port = 0;
    const auto result = std::from_chars(raw, raw + separator, port);
    if (result.ec != std::errc{} || result.ptr != raw + separator || port < 1024) return Startup::Failed;
    std::array<uint8_t, 36> hello{};
    std::copy(kMagic.begin(), kMagic.end(), hello.begin());
    for (size_t i = 0; i < 32; ++i) {
        const auto* begin = raw + separator + 1 + i * 2;
        const auto parsed = std::from_chars(begin, begin + 2, hello[i + 4], 16);
        if (parsed.ec != std::errc{} || parsed.ptr != begin + 2) return Startup::Failed;
    }
#if defined(_WIN32)
    _putenv_s("WIICOMPILED_NETPLAY_V1", "");
#else
    unsetenv("WIICOMPILED_NETPLAY_V1");
#endif
    std::array<uint8_t, 5> response{};
    if (!bridge.Connect(port) || !bridge.Send(hello) || !bridge.Receive(response, true) ||
        !std::equal(kMagic.begin(), kMagic.end(), response.begin())) return Startup::Failed;
    if (response[4] == 0xff) return Startup::Closed;
    if (response[4] >= 4) return Startup::Failed;

    localSlot = response[4];
    Probe::current = &draws;
    Clock::Start();
    active.store(true, std::memory_order_release);
    return Startup::Ready;
}

bool Active() noexcept { return active.load(std::memory_order_acquire); }
unsigned LocalSlot() noexcept { return localSlot; }
uint64_t Frame() noexcept { return frame; }

void EndSession(const char* reason) {
    // the logs and the popup take time, and the other players are waiting for this one
    bridge.Hangup();
    RuntimeCrash::WriteCrashArtifacts("netplay", reason);
    SetRuntimeExitCode(EXIT_FAILURE);
    ShowRuntimeFatalPopup("netplay stopped", reason);
    MarkFatalErrorReported();
    ExitFromGameLoop(EXIT_FAILURE);
}

void Synchronize() {
    if (invalidFrame.load(std::memory_order_relaxed))
        EndSession("A picture the game needs could not be read back from the graphics card.");
    const auto local = CaptureInput();
    std::array<uint8_t, 24 + sizeof(InputPacket)> request{};
    BigEndian::Write64(request.data(), frame);
    BigEndian::Write64(request.data() + 8, history);
    if (frame % 60 == 0) {
        const auto ticks = Clock::Peek();
        draws.Add(static_cast<uint32_t>(ticks));
        draws.Add(static_cast<uint32_t>(ticks >> 32));
        BigEndian::Write64(request.data() + 16, draws.Finish());
    }
    std::copy(local.begin(), local.end(), request.begin() + 24);

    std::array<uint8_t, 8 + 4 * sizeof(InputPacket)> response{};
    if (!bridge.Send(request) || !bridge.Receive(response, false)) ExitFromGameLoop(EXIT_FAILURE);
    if (!std::equal(request.begin(), request.begin() + 8, response.begin())) {
        // only an explicit end from the launcher is a successful close.
        if (std::all_of(response.begin(), response.begin() + 8, [](uint8_t b) { return b == 0xff; }) &&
            std::all_of(response.begin() + 8, response.end(), [](uint8_t b) { return b == 0; })) {
            ExitForAuroraWindowClose();
        }
        ExitFromGameLoop(EXIT_FAILURE);
    }

    std::array<InputPacket, 4> inputs{};
    auto source = response.begin() + 8;
    for (auto& input : inputs) {
        std::copy_n(source, input.size(), input.begin());
        source += input.size();
        for (auto byte : input) history = (history ^ byte) * Probe::Window::kPrime;
    }
    ApplyInputs(inputs, localSlot, frame);
    ++frame;
}

} // namespace Netplay
