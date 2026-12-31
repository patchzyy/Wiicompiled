#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace RuntimeScSerial {

// the sdk reads SERNO into an 11-byte buffer, including the terminator.
inline constexpr unsigned kMaxDigits = 10;

inline std::optional<uint32_t> Parse(std::string_view serial) {
    if (serial.empty() || serial.size() > kMaxDigits) return std::nullopt;
    uint32_t number = 0;
    const auto parsed = std::from_chars(serial.data(), serial.data() + serial.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != serial.data() + serial.size()) return std::nullopt;
    return number;
}

// SCGetProductSN's output is a u32, not a character buffer. DWC loads
// that word and formats it with the product code to construct csnum.
template <typename RangeValidator, typename WordWriter>
uint32_t Write(std::string_view serial, uint32_t address,
               RangeValidator&& contains, WordWriter&& write32) {
    const auto number = Parse(serial);
    if (!number || !address || !contains(address, sizeof(uint32_t))) return 0;
    write32(address, *number);
    return 1;
}

} // namespace RuntimeScSerial
