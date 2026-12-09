// stdout and stderr on Cafe OS. newlib's console devices write nowhere by default; these
// send whole lines to OSConsoleWrite, which reaches the system log on hardware and Cemu's
// log.txt (with OS console logging on). The runtime's transcript and RT_LOG output go there.
//
// With udp_log.txt next to the app, every line is also broadcast on the local network (UDP port
// 4405, as wut's WHBLogUdp), so a PC on the same network can follow a run on real hardware.
#include <coreinit/debug.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/iosupport.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <mutex>

namespace {

constexpr uint16_t kUdpLogPort = 4405;
std::atomic<int> g_udpSocket{-1};
sockaddr_in g_udpTarget{};

void SendUdp(const char* text, size_t length) {
    const int socketFd = g_udpSocket.load(std::memory_order_acquire);
    if (socketFd >= 0) {
        sendto(socketFd, text, length, 0, reinterpret_cast<const sockaddr*>(&g_udpTarget),
               sizeof(g_udpTarget));
    }
}

struct LineBuffer {
    std::mutex mutex;
    char text[512];
    size_t length = 0;

    void Flush() {
        if (length != 0) {
            OSConsoleWrite(text, length);
            SendUdp(text, length);
            length = 0;
        }
    }

    void Write(const char* data, size_t size) {
        std::lock_guard lock(mutex);
        for (size_t i = 0; i < size; ++i) {
            text[length++] = data[i];
            if (data[i] == '\n' || length == sizeof(text)) {
                Flush();
            }
        }
    }
};

LineBuffer g_stdout;
LineBuffer g_stderr;

ssize_t WriteStdout(struct _reent*, void*, const char* ptr, size_t len) {
    g_stdout.Write(ptr, len);
    return static_cast<ssize_t>(len);
}

ssize_t WriteStderr(struct _reent*, void*, const char* ptr, size_t len) {
    g_stderr.Write(ptr, len);
    return static_cast<ssize_t>(len);
}

// Constant-initialised, so they exist before any constructor runs.
constexpr devoptab_t g_stdoutDevice{.name = "stdout", .structSize = 0, .open_r = nullptr, .close_r = nullptr,
                                    .write_r = WriteStdout};
constexpr devoptab_t g_stderrDevice{.name = "stderr", .structSize = 0, .open_r = nullptr, .close_r = nullptr,
                                    .write_r = WriteStderr};

// Installed by a static constructor. wut runs constructors from the end of the list, so a
// prioritised one runs late and output from a few earlier initialisers is lost; everything
// from main() on reaches the log.
__attribute__((constructor)) void InstallConsole() {
    devoptab_list[STD_OUT] = &g_stdoutDevice;
    devoptab_list[STD_ERR] = &g_stderrDevice;
}

} // namespace

// Called early in main(). A no-op unless udp_log.txt exists next to the app.
void EnableUdpConsoleMirror() {
    // The file may hold the PC's IPv4 address; without one the lines are broadcast.
    char target[64] = {};
    if (std::FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/udp_log.txt", "rb")) {
        std::fread(target, 1, sizeof(target) - 1, file);
        std::fclose(file);
    } else {
        return;
    }
    for (char& c : target) {
        if (c == 13 || c == 10 || c == 32 || c == 9) {
            c = 0; // an editor's trailing newline (CR, LF, space, tab) ends the address
        }
    }
    in_addr address{};
    const bool unicast = inet_aton(target, &address) != 0;
    const int socketFd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socketFd < 0) {
        return;
    }
    const int enable = 1;
    setsockopt(socketFd, SOL_SOCKET, SO_BROADCAST, &enable, sizeof(enable));
    g_udpTarget.sin_family = AF_INET;
    g_udpTarget.sin_port = htons(kUdpLogPort);
    g_udpTarget.sin_addr.s_addr = unicast ? address.s_addr : htonl(INADDR_BROADCAST);
    g_udpSocket.store(socketFd, std::memory_order_release);
    static const char kHello[] = "[udp-log] Wiicompiled console mirror on\n";
    SendUdp(kHello, sizeof(kHello) - 1);
}
