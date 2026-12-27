#pragma once

#include <array>
#include <cstdint>

namespace Wiimote::Ipc {

inline constexpr uint8_t kVersion = 1;

enum class Kind : uint8_t {
    Hello = 1, Output, Link, GuestDisconnect, Inquiry, Pair, Disconnect, Rumble, Reserve, AutoPair,
    Welcome = 32, Slot, Wake, Input, Pairing, Notice, Busy,
};

// every message has the same size, with no pointers, padding or endian-dependent fields
struct Packet {
    Kind kind{};
    uint8_t slot = 0;
    uint8_t size = 0;
    uint8_t value = 0;
    std::array<uint8_t, 128> data{};
};
static_assert(sizeof(Packet) == 132);

} // namespace Wiimote::Ipc
