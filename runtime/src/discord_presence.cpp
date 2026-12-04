#include "discord_presence.h"
#include "discord_presence_protocol.h"

#include "runtime_log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace DiscordPresence {
namespace {

constexpr uint32_t kHandshakeOpcode = 0;
constexpr uint32_t kFrameOpcode = 1;
constexpr uint32_t kCloseOpcode = 2;
constexpr uint32_t kPingOpcode = 3;
constexpr uint32_t kPongOpcode = 4;
constexpr uint32_t kMaxFrameSize = 1024 * 1024;
constexpr size_t kMaxClientIdLength = 32;
constexpr auto kConnectionRetryCooldown = std::chrono::seconds(1);

// Wheel Wizard sets this when Discord launched it to accept an invite, so the boot-time join
// query may wait for Discord to deliver the invite instead of finding nothing yet.
constexpr const char* kLaunchedForJoinVariable = "WIICOMPILED_DISCORD_JOIN";
constexpr auto kJoinPollInterval = std::chrono::milliseconds(25);

long CurrentProcessId() {
#if defined(_WIN32)
    return static_cast<long>(::GetCurrentProcessId());
#else
    return static_cast<long>(::getpid());
#endif
}

bool LaunchedForJoin() {
    const char* value = std::getenv(kLaunchedForJoinVariable);
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

bool IsClientId(std::string_view value) {
    return !value.empty() && value.size() <= kMaxClientIdLength &&
           std::all_of(value.begin(), value.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; });
}

class Client {
public:
    void Initialize(const std::string& clientId, const std::string& title) {
        std::lock_guard<std::mutex> lock(mutex_);
        basicClientId_ = IsClientId(clientId) ? clientId : std::string{};
        basicActivity_ = {};
        basicActivity_.details = title;
        basicActivity_.startTimestamp = UnixSeconds();
        customClient_ = false;
        activity_ = basicActivity_;
        launchedForJoin_ = LaunchedForJoin();
        ReconnectAndSendLocked();
    }

    void SetClient(const std::string& clientId) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!IsClientId(clientId)) {
            RT_LOG(RT_TAG_RUNTIME) << "Ignoring invalid Discord client ID from /dev/dolphin" << std::endl;
            return;
        }
        if (clientId_ == clientId && connected_) {
            return;
        }
        if (clientId_ != clientId) {
            // Invites belong to one Discord application.
            join_ = {};
            pendingJoinSecret_.clear();
        }
        customClient_ = true;
        clientId_ = clientId;
        CloseLocked();
        ReconnectAndSendLocked();
    }

    void SetActivity(Activity activity) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!customClient_) {
            return;
        }
        activity_ = std::move(activity);
        SendActivityLocked();
    }

    void SetJoin(JoinInfo join) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!join.IsJoinable()) {
            join = {};
        }
        if (!customClient_ || join == join_) {
            return;
        }
        join_ = std::move(join);
        // Never reconnect for an invite change: the next presence update reconnects and carries it.
        if (connected_) {
            SendActivityLocked();
        }
    }

    std::string TakeJoinSecret(uint32_t waitMilliseconds) {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool wait = waitMilliseconds != 0 && launchedForJoin_;
        // Only the first query after a Discord launch may wait; later polls never stall the game.
        if (waitMilliseconds != 0) {
            launchedForJoin_ = false;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMilliseconds);
        for (;;) {
            // Only the Discord-launched boot query reconnects; plain polls leave that to the
            // presence updates so a slow Discord restart never stalls gameplay.
            if (wait && customClient_ && !connected_) {
                ReconnectAndSendLocked();
            }
            PumpLocked();
            if (!pendingJoinSecret_.empty() || !wait || std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            lock.unlock();
            std::this_thread::sleep_for(kJoinPollInterval);
            lock.lock();
        }
        return std::exchange(pendingJoinSecret_, std::string{});
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        customClient_ = false;
        clientId_.clear();
        join_ = {};
        activity_ = basicActivity_;
        CloseLocked();
        ReconnectAndSendLocked();
    }

    void Shutdown() {
        std::lock_guard<std::mutex> lock(mutex_);
        CloseLocked();
    }

private:
    static int64_t UnixSeconds() {
        return std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }

    std::string ActiveClientIdLocked() const {
        return customClient_ ? clientId_ : basicClientId_;
    }

    bool WriteFrameLocked(uint32_t opcode, std::string_view payload) {
        std::array<uint8_t, 8> header{};
        const uint32_t size = static_cast<uint32_t>(payload.size());
        for (size_t i = 0; i < 4; ++i) {
            header[i] = static_cast<uint8_t>(opcode >> (i * 8));
            header[4 + i] = static_cast<uint8_t>(size >> (i * 8));
        }
        return WriteAllLocked(header.data(), header.size()) &&
               WriteAllLocked(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    }

    void ReconnectAndSendLocked() {
        const std::string clientId = ActiveClientIdLocked();
        if (clientId.empty() || !ConnectLocked()) {
            return;
        }
        const std::string handshake = "{\"v\":1,\"client_id\":\"" + clientId + "\"}";
        if (!WriteFrameLocked(kHandshakeOpcode, handshake)) {
            RecordFailedConnectionLocked();
            CloseLocked();
            return;
        }
        if (!ReadReadyLocked()) {
            RecordFailedConnectionLocked();
            CloseLocked();
            return;
        }
        // Discord delivers an accepted invite (including the one it launched the game for) only to
        // a connection of the game's own application that subscribed to it.
        if (customClient_ &&
            !WriteFrameLocked(kFrameOpcode, Protocol::BuildSubscribePayload("ACTIVITY_JOIN"))) {
            RecordFailedConnectionLocked();
            CloseLocked();
            return;
        }
        SendActivityLocked();
    }

    void SendActivityLocked() {
        if (!connected_) {
            ReconnectAndSendLocked();
            return;
        }
        if (ActiveClientIdLocked().empty()) {
            return;
        }
        // Discord answers every command; draining here keeps those replies from filling the pipe.
        PumpLocked();
        if (!connected_) {
            return;
        }
        const JoinInfo noJoin;
        const JoinInfo& join = customClient_ ? join_ : noJoin;
        if (!WriteFrameLocked(kFrameOpcode, Protocol::BuildActivityPayload(activity_, join, CurrentProcessId()))) {
            RecordFailedConnectionLocked();
            CloseLocked();
        }
    }

    bool ConnectionRetryAllowedLocked() const {
        return !lastFailedConnectionAttempt_ ||
               std::chrono::steady_clock::now() - *lastFailedConnectionAttempt_ >= kConnectionRetryCooldown;
    }

    void RecordFailedConnectionLocked() {
        lastFailedConnectionAttempt_ = std::chrono::steady_clock::now();
    }

    // Polls only read a frame once all of it is buffered, so a sender stalling mid-frame never
    // blocks the game thread. An oversized frame is let through for ReadFrameLocked to reject.
    static bool WholeFrameBuffered(const std::array<uint8_t, 8>& header, size_t available) {
        uint32_t size = 0;
        for (size_t i = 0; i < 4; ++i) {
            size |= static_cast<uint32_t>(header[4 + i]) << (i * 8);
        }
        return size > kMaxFrameSize || available >= header.size() + size;
    }

#if defined(_WIN32)
    bool ConnectLocked() {
        if (connected_) {
            return true;
        }
        if (!ConnectionRetryAllowedLocked()) {
            return false;
        }
        for (unsigned int index = 0; index < 10; ++index) {
            const std::string name = "\\\\.\\pipe\\discord-ipc-" + std::to_string(index);
            handle_ = ::CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) {
                DWORD mode = PIPE_READMODE_BYTE;
                ::SetNamedPipeHandleState(handle_, &mode, nullptr, nullptr);
                connected_ = true;
                lastFailedConnectionAttempt_.reset();
                return true;
            }
        }
        RecordFailedConnectionLocked();
        return false;
    }

    bool WriteAllLocked(const uint8_t* data, size_t size) {
        while (size != 0) {
            DWORD written = 0;
            if (!::WriteFile(handle_, data, static_cast<DWORD>(size), &written, nullptr) || written == 0) {
                return false;
            }
            data += written;
            size -= written;
        }
        return true;
    }

    bool ReadAllLocked(uint8_t* data, size_t size) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (size != 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            DWORD available = 0;
            if (!::PeekNamedPipe(handle_, nullptr, 0, nullptr, &available, nullptr)) {
                return false;
            }
            if (available == 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                ::Sleep(10);
                continue;
            }
            DWORD read = 0;
            const DWORD requested = static_cast<DWORD>(std::min<size_t>(size, available));
            if (!::ReadFile(handle_, data, requested, &read, nullptr) || read == 0) {
                return false;
            }
            data += read;
            size -= read;
        }
        return true;
    }

    // True when a whole frame header is waiting; a broken pipe closes the connection.
    bool FrameAvailableLocked() {
        std::array<uint8_t, 8> header{};
        DWORD peeked = 0;
        DWORD available = 0;
        if (!::PeekNamedPipe(handle_, header.data(), static_cast<DWORD>(header.size()), &peeked, &available, nullptr)) {
            CloseLocked();
            return false;
        }
        return peeked == header.size() && WholeFrameBuffered(header, available);
    }

    void CloseLocked() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
        connected_ = false;
    }

    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    bool ConnectLocked() {
        if (connected_) {
            return true;
        }
        if (!ConnectionRetryAllowedLocked()) {
            return false;
        }
        std::array<std::string, 5> roots{};
        size_t rootCount = 0;
        if (const char* runtimeDir = std::getenv("XDG_RUNTIME_DIR"); runtimeDir && *runtimeDir) {
            roots[rootCount++] = runtimeDir;
        }
        if (const char* tempDir = std::getenv("TMPDIR"); tempDir && *tempDir) {
            roots[rootCount++] = tempDir;
        }
        if (const char* tempDir = std::getenv("TMP"); tempDir && *tempDir && rootCount < roots.size()) {
            roots[rootCount++] = tempDir;
        }
        if (const char* tempDir = std::getenv("TEMP"); tempDir && *tempDir && rootCount < roots.size()) {
            roots[rootCount++] = tempDir;
        }
        roots[rootCount++] = "/tmp";
        for (size_t rootIndex = 0; rootIndex < rootCount; ++rootIndex) {
            for (unsigned int index = 0; index < 10; ++index) {
                const std::string path = roots[rootIndex] + "/discord-ipc-" + std::to_string(index);
                if (path.size() >= sizeof(sockaddr_un::sun_path)) {
                    continue;
                }
                const int socketFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
                if (socketFd < 0) {
                    continue;
                }
                sockaddr_un address{};
                address.sun_family = AF_UNIX;
                std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
                if (::connect(socketFd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
                    timeval timeout{};
                    timeout.tv_sec = 1;
                    ::setsockopt(socketFd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                    fd_ = socketFd;
                    connected_ = true;
                    lastFailedConnectionAttempt_.reset();
                    return true;
                }
                ::close(socketFd);
            }
        }
        RecordFailedConnectionLocked();
        return false;
    }

    bool WriteAllLocked(const uint8_t* data, size_t size) {
        while (size != 0) {
            const ssize_t written = ::send(fd_, data, size, MSG_NOSIGNAL);
            if (written <= 0) {
                return false;
            }
            data += written;
            size -= static_cast<size_t>(written);
        }
        return true;
    }

    bool ReadAllLocked(uint8_t* data, size_t size) {
        while (size != 0) {
            const ssize_t read = ::recv(fd_, data, size, 0);
            if (read <= 0) {
                return false;
            }
            data += read;
            size -= static_cast<size_t>(read);
        }
        return true;
    }

    // True when a whole frame is queued, judged by peeking the frame itself. A hung-up socket,
    // including one that hung up mid-frame, closes the connection.
    bool FrameAvailableLocked() {
        pollfd descriptor{};
        descriptor.fd = fd_;
        short hangUpEvents = POLLHUP | POLLERR;
#if defined(POLLRDHUP)
        hangUpEvents |= POLLRDHUP;  // the peer shut down its write side
#endif
        descriptor.events = static_cast<short>(POLLIN | (hangUpEvents & ~(POLLHUP | POLLERR)));
        if (::poll(&descriptor, 1, 0) <= 0) {
            return false;
        }
        const bool hungUp = (descriptor.revents & hangUpEvents) != 0;
        if ((descriptor.revents & POLLIN) == 0) {
            CloseLocked();
            return false;
        }
        std::array<uint8_t, 8> header{};
        const ssize_t peekedHeader = ::recv(fd_, header.data(), header.size(), MSG_PEEK | MSG_DONTWAIT);
        bool whole = false;
        if (peekedHeader == static_cast<ssize_t>(header.size())) {
            if (WholeFrameBuffered(header, 0)) {
                whole = true;  // oversized: ReadFrameLocked rejects it
            } else {
                uint32_t size = 0;
                for (size_t i = 0; i < 4; ++i) {
                    size |= static_cast<uint32_t>(header[4 + i]) << (i * 8);
                }
                peekBuffer_.resize(header.size() + size);
                const ssize_t peeked = ::recv(fd_, peekBuffer_.data(), peekBuffer_.size(), MSG_PEEK | MSG_DONTWAIT);
                whole = peeked == static_cast<ssize_t>(peekBuffer_.size());
            }
        }
        if (!whole && (hungUp || peekedHeader == 0)) {
            CloseLocked();
        }
        return whole;
    }

    std::vector<uint8_t> peekBuffer_;

    void CloseLocked() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        connected_ = false;
    }

    int fd_ = -1;
#endif

    bool ReadFrameLocked(uint32_t& opcode, std::string& payload) {
        std::array<uint8_t, 8> header{};
        if (!ReadAllLocked(header.data(), header.size())) {
            return false;
        }
        opcode = 0;
        uint32_t size = 0;
        for (size_t i = 0; i < 4; ++i) {
            opcode |= static_cast<uint32_t>(header[i]) << (i * 8);
            size |= static_cast<uint32_t>(header[4 + i]) << (i * 8);
        }
        if (size > kMaxFrameSize) {
            return false;
        }
        payload.assign(size, '\0');
        return ReadAllLocked(reinterpret_cast<uint8_t*>(payload.data()), payload.size());
    }

    bool ReadReadyLocked() {
        uint32_t opcode = 0;
        std::string payload;
        return ReadFrameLocked(opcode, payload) && opcode == kFrameOpcode &&
               payload.find("\"evt\":\"READY\"") != std::string::npos;
    }

    // Handles everything Discord sent since the last call: command replies, pings, a close and
    // accepted invites. Never blocks waiting for a frame that has not started arriving.
    void PumpLocked() {
        while (connected_ && FrameAvailableLocked()) {
            uint32_t opcode = 0;
            std::string payload;
            if (!ReadFrameLocked(opcode, payload)) {
                CloseLocked();
                return;
            }
            switch (opcode) {
            case kFrameOpcode:
                if (auto secret = Protocol::ExtractActivityJoinSecret(payload)) {
                    RT_LOG(RT_TAG_RUNTIME) << "Discord invite accepted" << std::endl;
                    pendingJoinSecret_ = std::move(*secret);
                } else if (payload.find("\"evt\":\"ERROR\"") != std::string::npos) {
                    RT_LOG(RT_TAG_RUNTIME) << "Discord RPC error: " << payload.substr(0, 512) << std::endl;
                }
                break;
            case kPingOpcode:
                if (!WriteFrameLocked(kPongOpcode, payload)) {
                    CloseLocked();
                    return;
                }
                break;
            case kCloseOpcode:
                RT_LOG(RT_TAG_RUNTIME) << "Discord closed the RPC connection: " << payload.substr(0, 512) << std::endl;
                RecordFailedConnectionLocked();
                CloseLocked();
                return;
            default:
                break;
            }
        }
    }

    std::mutex mutex_;
    bool connected_ = false;
    bool customClient_ = false;
    std::optional<std::chrono::steady_clock::time_point> lastFailedConnectionAttempt_;
    std::string basicClientId_;
    std::string clientId_;
    Activity basicActivity_;
    Activity activity_;
    JoinInfo join_;
    std::string pendingJoinSecret_;
    bool launchedForJoin_ = false;
};

Client g_client;

} // namespace

void Initialize(const std::string& basicClientId, const std::string& basicTitle) {
    g_client.Initialize(basicClientId, basicTitle);
}

void SetClient(const std::string& clientId) {
    g_client.SetClient(clientId);
}

void SetActivity(Activity activity) {
    g_client.SetActivity(std::move(activity));
}

void SetJoin(JoinInfo join) {
    g_client.SetJoin(std::move(join));
}

std::string TakeJoinSecret(uint32_t waitMilliseconds) {
    return g_client.TakeJoinSecret(waitMilliseconds);
}

void Reset() {
    g_client.Reset();
}

void Shutdown() {
    g_client.Shutdown();
}

} // namespace DiscordPresence
