#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "aurora_events.h"
#include "netplay_input.h"
#include "netplay_session.h"
#include "system_bridge.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Exit {
    int status;
};

std::vector<std::string> events;
std::string details;
int exitCode = 0;
std::future<bool> hungUp;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

#if defined(_WIN32)
using Socket = SOCKET;
void Close(Socket socket) { closesocket(socket); }
#else
using Socket = int;
void Close(Socket socket) { close(socket); }
#endif

bool Receive(Socket socket, void* data, size_t size) {
    for (size_t done = 0; done < size;) {
        const auto count = recv(socket, static_cast<char*>(data) + done, static_cast<int>(size - done), 0);
        if (count <= 0) return false;
        done += static_cast<size_t>(count);
    }
    return true;
}

// accepts the game, answers one frame and then waits for it to leave
bool Launcher(Socket listener) {
    const Socket game = accept(listener, nullptr, nullptr);
    std::array<char, 36> hello{};
    std::array<char, 24 + sizeof(Netplay::InputPacket)> request{};
    std::array<char, 8 + 4 * sizeof(Netplay::InputPacket)> response{};
    const char welcome[] = {'W', 'W', 'N', '1', 0};
    bool closed = false;
    if (Receive(game, hello.data(), hello.size()) && send(game, welcome, sizeof(welcome), 0) == sizeof(welcome) &&
        Receive(game, request.data(), request.size()) &&
        send(game, response.data(), static_cast<int>(response.size()), 0) == static_cast<int>(response.size())) {
        char extra;
        closed = recv(game, &extra, 1, 0) == 0;
    }
    Close(game);
    return closed;
}

void SetSession(const std::string& value) {
#if defined(_WIN32)
    _putenv_s("WIICOMPILED_NETPLAY_V1", value.c_str());
#else
    setenv("WIICOMPILED_NETPLAY_V1", value.c_str(), 1);
#endif
}

void FailedReadbackTellsThePlayerAndLeavesFirst() {
    const Socket listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    Require(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener, 1) == 0 &&
            getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0, "no local port");
    hungUp = std::async(std::launch::async, Launcher, listener);

    SetSession(std::to_string(ntohs(address.sin_port)) + ":" + std::string(64, 'a'));
    Require(Netplay::Initialize() == Netplay::Startup::Ready && Netplay::Active(), "the launcher was not reached");
    Netplay::Synchronize();
    Require(Netplay::Frame() == 1 && events.empty(), "a good frame ended the session");

    Netplay::invalidFrame = true;
    int status = EXIT_SUCCESS;
    try {
        Netplay::Synchronize();
    } catch (const Exit& exit) {
        status = exit.status;
    }
    Close(listener);
    Require(status == EXIT_FAILURE && exitCode == EXIT_FAILURE, "a failed readback did not end the game");
    Require(events == std::vector<std::string>{"log netplay", "popup after leaving", "reported"},
            "the other players waited for the popup, or there was none");
    Require(details.find("graphics card") != std::string::npos, "the player got no reason");
}

} // namespace

void ExitFromGameLoop(int status) { throw Exit{status}; }
void ExitForAuroraWindowClose() { throw Exit{EXIT_SUCCESS}; }
void SetRuntimeExitCode(int code) { exitCode = code; }
void MarkFatalErrorReported() { events.emplace_back("reported"); }

void ShowRuntimeFatalPopup(std::string_view, std::string_view text) noexcept {
    // a real popup blocks here until the player closes it
    const bool left = hungUp.wait_for(std::chrono::seconds(5)) == std::future_status::ready && hungUp.get();
    events.emplace_back(left ? "popup after leaving" : "popup while connected");
    details = text;
}

void RuntimeCrash::WriteCrashArtifacts(std::string_view reason, std::string_view text) noexcept {
    events.push_back("log " + std::string(reason));
    if (text.empty()) events.emplace_back("no reason logged");
}

namespace Netplay {
InputPacket CaptureInput() { return {}; }
void ApplyInputs(const std::array<InputPacket, 4>&, unsigned, uint64_t) {}
}

int main() {
#if defined(_WIN32)
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 1;
#endif
    try {
        FailedReadbackTellsThePlayerAndLeavesFirst();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        // the launcher thread may still wait for a game that never came
        std::_Exit(1);
    }
    std::puts("netplay session tests passed");
    return 0;
}
