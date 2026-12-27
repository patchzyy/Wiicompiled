#include "remote_channel.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#include <aclapi.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace Wiimote::Ipc {
namespace {

std::string Endpoint() {
    const char* id = std::getenv("WIICOMPILED_REMOTE_SESSION");
    if (!id || std::strlen(id) != 32 || std::strspn(id, "0123456789abcdef") != 32) return {};
#if defined(_WIN32)
    return std::string(R"(\\.\pipe\wiicompiled-)") + id;
#else
    return std::string("/tmp/wiicompiled-") + id;
#endif
}

#if defined(_WIN32)

struct CurrentUser {
    alignas(TOKEN_USER) BYTE data[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];

    PSID Sid() {
        HANDLE token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return nullptr;
        DWORD size;
        const bool ok = GetTokenInformation(token, TokenUser, data, sizeof(data), &size);
        CloseHandle(token);
        return ok ? reinterpret_cast<TOKEN_USER*>(data)->User.Sid : nullptr;
    }
};

bool OwnedByCurrentUser(HANDLE pipe) {
    CurrentUser user;
    PSID sid = user.Sid();
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!sid || GetSecurityInfo(pipe, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                                nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS) return false;
    const bool match = owner && EqualSid(sid, owner);
    LocalFree(descriptor);
    return match;
}

void ResetPipe(HANDLE pipe) {
    DisconnectNamedPipe(pipe);
    // a disconnected instance must start listening again before the next open
    ConnectNamedPipe(pipe, nullptr);
}

#else

#if defined(__APPLE__)
constexpr int kSendFlags = 0;
#else
constexpr int kSendFlags = MSG_NOSIGNAL;
#endif

sockaddr_un Address(const std::string& directory) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
#if defined(__APPLE__)
    address.sun_len = sizeof(address);
#endif
    std::snprintf(address.sun_path, sizeof(address.sun_path), "%s/remote", directory.c_str());
    return address;
}

bool OwnedByCurrentUser(int fd) {
#if defined(__APPLE__)
    uid_t uid;
    gid_t gid;
    return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid();
#else
    ucred peer{};
    socklen_t size = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == geteuid();
#endif
}

bool Configure(int fd) {
    if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
        return false;
#if defined(__APPLE__)
    const int enabled = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0) return false;
    // a poll can deliver a burst of reports from all four remotes
    const int capacity = 65536;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity));
#endif
    return true;
}

#endif
} // namespace

Channel::~Channel() {
#if defined(_WIN32)
    if (m_pipe) CloseHandle(m_pipe);
#else
    Close();
    if (m_listener >= 0) {
        close(m_listener);
        unlink(Address(m_directory).sun_path);
        rmdir(m_directory.c_str());
    }
#endif
}

bool Channel::Listen() {
    const auto endpoint = Endpoint();
    if (endpoint.empty()) return false;
#if defined(_WIN32)
    if (m_pipe) return false;
    CurrentUser user;
    PSID sid = user.Sid();
    alignas(ACL) BYTE buffer[sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE];
    auto* acl = reinterpret_cast<ACL*>(buffer);
    SECURITY_DESCRIPTOR descriptor;
    if (!sid || !InitializeAcl(acl, sizeof(buffer), ACL_REVISION) ||
        !AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, sid) ||
        !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorOwner(&descriptor, sid, FALSE) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE)) return false;
    SECURITY_ATTRIBUTES security{sizeof(security), &descriptor, FALSE};
    HANDLE pipe = CreateNamedPipeA(endpoint.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 65536, 65536, 0, &security);
    if (pipe == INVALID_HANDLE_VALUE) return false;
    m_pipe = pipe;
    m_server = true;
#else
    if (m_listener >= 0 || m_peer >= 0 || mkdir(endpoint.c_str(), 0700) < 0) return false;
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    const auto address = Address(endpoint);
    const bool bound = Configure(fd) &&
        bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    if (!bound || listen(fd, 1) < 0) {
        if (fd >= 0) close(fd);
        if (bound) unlink(address.sun_path);
        rmdir(endpoint.c_str());
        return false;
    }
    m_listener = fd;
    m_directory = endpoint;
#endif
    return true;
}

bool Channel::Accept() {
#if defined(_WIN32)
    if (!m_server || m_connected) return false;
    // after a disconnect, success only means the pipe is listening again
    if (ConnectNamedPipe(m_pipe, nullptr)) return false;
    const DWORD error = GetLastError();
    if (error == ERROR_NO_DATA) ResetPipe(m_pipe);
    if (error != ERROR_PIPE_CONNECTED) return false;
    m_connected = true;
#else
    if (m_listener < 0 || m_peer >= 0) return false;
    const int fd = accept(m_listener, nullptr, nullptr);
    if (fd < 0) return false;
    if (!Configure(fd) || !OwnedByCurrentUser(fd)) {
        close(fd);
        return false;
    }
    m_peer = fd;
#endif
    return true;
}

bool Channel::Connect() {
    using namespace std::chrono;
    const auto endpoint = Endpoint();
    if (endpoint.empty()) return false;
    const auto deadline = steady_clock::now() + seconds(1);
    do {
#if defined(_WIN32)
        if (m_pipe) return false;
        HANDLE pipe = CreateFileA(endpoint.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
            if (!OwnedByCurrentUser(pipe) || !SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) {
                CloseHandle(pipe);
                return false;
            }
            m_pipe = pipe;
            m_connected = true;
            return true;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PIPE_BUSY) return false;
#else
        if (m_listener >= 0 || m_peer >= 0) return false;
        struct stat info{};
        if (lstat(endpoint.c_str(), &info) == 0) {
            if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 0077)) return false;
            const auto address = Address(endpoint);
            const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
            if (Configure(fd) && connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
                OwnedByCurrentUser(fd)) {
                m_peer = fd;
                return true;
            }
            if (fd >= 0) close(fd);
        }
#endif
        std::this_thread::sleep_for(milliseconds(10));
    } while (steady_clock::now() < deadline);
    return false;
}

bool Channel::Send(const Packet& packet) {
    const auto* data = reinterpret_cast<const unsigned char*>(&packet);
    std::size_t remaining = sizeof(packet);
    while (remaining) {
#if defined(_WIN32)
        DWORD written;
        if (!m_connected || !WriteFile(m_pipe, data, static_cast<DWORD>(remaining), &written, nullptr) ||
            !written) break;
#else
        if (m_peer < 0) return false;
        const auto written = send(m_peer, data, remaining, kSendFlags);
        if (written <= 0) break;
#endif
        remaining -= written;
        data += written;
    }
    if (!remaining) return true;
    Close();
    return false;
}

int Channel::Receive(Packet& packet) {
    auto* data = reinterpret_cast<unsigned char*>(&m_incoming) + m_received;
    const auto remaining = sizeof(packet) - m_received;
#if defined(_WIN32)
    if (!m_connected) return -1;
    DWORD available;
    DWORD count;
    if (PeekNamedPipe(m_pipe, nullptr, 0, nullptr, &available, nullptr) && available == 0) return 0;
    if (!ReadFile(m_pipe, data, static_cast<DWORD>(remaining), &count, nullptr) || !count) {
#else
    if (m_peer < 0) return -1;
    const auto count = recv(m_peer, data, remaining, 0);
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (count <= 0) {
#endif
        Close();
        return -1;
    }
    m_received += count;
    if (m_received != sizeof(packet)) return 0;
    packet = m_incoming;
    m_received = 0;
    return 1;
}

void Channel::Close() {
    m_received = 0;
#if defined(_WIN32)
    if (!m_connected) return;
    if (m_server) {
        ResetPipe(m_pipe);
    } else {
        CloseHandle(m_pipe);
        m_pipe = nullptr;
    }
    m_connected = false;
#else
    if (m_peer >= 0) close(m_peer);
    m_peer = -1;
#endif
}

} // namespace Wiimote::Ipc
