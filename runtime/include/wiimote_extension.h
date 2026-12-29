#pragma once

// Follows the game's conversation with a remote's extension (type, calibration,
// encryption key) so its data can be put at rest while the overlay owns input.

#include "wiimote_ext_crypto.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace Wiimote {

struct ExtensionRead {
    uint16_t address = 0;
    uint16_t remaining = 0;
    bool extension = false;

    static bool IsExtension(const uint8_t* report) {
        const auto space = report[1] & 0x0C;
        return (space == 4 || space == 8) && (report[2] & 0xFE) == 0xA4;
    }

    void ObserveOutput(const uint8_t* report, size_t size) {
        // another read during a transfer gets a busy ack
        if (remaining || size < 7 || report[0] != 0x17) return;
        address = (report[3] << 8) | report[4];
        remaining = (report[5] << 8) | report[6];
        extension = IsExtension(report);
    }

    size_t ObserveInput(const uint8_t* report, size_t size) {
        if (!remaining) return 0;
        if (size >= 5 && report[0] == 0x22 && report[3] == 0x17 && report[4] && report[4] != 4)
            remaining = 0;
        if (size < 6 || report[0] != 0x21) return 0;
        // the bus uses the low byte, but replies echo the full address
        if (((report[4] << 8) | report[5]) != address) return 0;
        const uint16_t count = (report[3] >> 4) + 1;
        if ((report[3] & 0x0F) || count > size - 6 || count > remaining) {
            remaining = 0;
            return 0;
        }
        address += count;
        remaining -= count;
        return extension ? count : 0;
    }
};

class ExtensionState {
public:
    void ObserveOutput(const uint8_t* report, size_t size);
    void ObserveInput(const uint8_t* report, size_t size);
    // Centres the sticks and releases the buttons of the extension data in a
    // data report, leaving its motion data alone.
    void Neutralize(std::vector<uint8_t>& report) const;

private:
    enum class Type : uint8_t { Unknown, Nunchuk, Classic };

    void Reset();
    uint8_t Calibration(size_t index, uint8_t fallback) const;

    Type m_type = Type::Unknown;
    uint8_t m_format = 0;
    bool m_encrypted = false;
    std::array<uint8_t, 16> m_key{};
    std::optional<ExtCrypto::Tables> m_tables;
    std::array<std::optional<uint8_t>, 32> m_calibration{};
    ExtensionRead m_read;
};

} // namespace Wiimote
