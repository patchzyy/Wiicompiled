#pragma once

#include "remote_input.h"
#include "wiimote_ext_crypto.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace Wiimote {

class VirtualRemote {
public:
    void Reset(Extension extension);
    void Output(const uint8_t* data, size_t size);
    bool Pop(std::vector<uint8_t>& report, const RemoteInput& input, uint64_t nowUs);

private:
    void Memory(const uint8_t* data, size_t size);
    void Format(std::vector<uint8_t>& report, const RemoteInput& input);

    uint8_t m_status = 0;
    uint8_t m_mode = 0x30;
    bool m_continuous = false;
    uint64_t m_nextUs = 0;
    std::vector<uint8_t> m_last{0x30, 0, 0};
    std::deque<std::vector<uint8_t>> m_replies;
    std::array<uint8_t, 0x1700> m_eeprom{};
    std::array<uint8_t, 256> m_speaker{}, m_camera{}, m_extension{};
    std::optional<ExtCrypto::Tables> m_tables;
};

} // namespace Wiimote
