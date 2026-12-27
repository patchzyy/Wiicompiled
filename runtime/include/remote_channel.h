#pragma once

#include "remote_protocol.h"

#include <cstddef>
#include <string>

namespace Wiimote::Ipc {

class Channel final {
public:
    Channel() = default;
    ~Channel();
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    bool Listen();
    bool Accept();
    bool Connect();

    // a stalled or broken peer is disconnected on failure
    bool Send(const Packet& packet);
    int Receive(Packet& packet); // 1 packet, 0 pending, -1 disconnected
    void Close(); // keep listening for the next game

private:
#if defined(_WIN32)
    void* m_pipe = nullptr;
    bool m_server = false;
    bool m_connected = false;
#else
    int m_listener = -1;
    int m_peer = -1;
    std::string m_directory;
#endif
    Packet m_incoming{};
    std::size_t m_received = 0;
};

} // namespace Wiimote::Ipc
