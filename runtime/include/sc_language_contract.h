#pragma once

#include <array>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RuntimeScLanguage {

inline constexpr uint32_t kJapanese = 0u;
inline constexpr uint32_t kEnglish = 1u;
inline constexpr uint32_t kGerman = 2u;
inline constexpr uint32_t kFrench = 3u;
inline constexpr uint32_t kSpanish = 4u;
inline constexpr uint32_t kItalian = 5u;
inline constexpr uint32_t kDutch = 6u;
inline constexpr uint32_t kMaxLanguageCode = kDutch;

inline std::string Normalize(std::string_view value) {
    size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    std::string out;
    out.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(value[i]))));
    }
    return out;
}

// Parses a normalized Wii SYSCONF language code (IPL.LNG).
// Returns std::nullopt for "auto", empty strings, or unknown values.
inline std::optional<uint32_t> Parse(std::string_view value) {
    struct Entry {
        std::string_view name;
        uint32_t code;
    };
    static constexpr std::array<Entry, 7> kTable{{
        {"ja", kJapanese},
        {"en", kEnglish},
        {"de", kGerman},
        {"fr", kFrench},
        {"es", kSpanish},
        {"it", kItalian},
        {"nl", kDutch},
    }};
    const std::string normalized = Normalize(value);
    for (const auto& entry : kTable) {
        if (normalized == entry.name) {
            return entry.code;
        }
    }
    return std::nullopt;
}

inline bool IsSupported(std::string_view value) {
    return Normalize(value) == "auto" || Parse(value).has_value();
}

// Matches the SDK default when unconfigured: Japanese for product area 0 (JPN),
// English for all other product areas.
inline uint32_t DefaultForProductArea(uint32_t productArea) {
    return productArea == 0u ? kJapanese : kEnglish;
}

inline uint32_t Resolve(std::string_view configured, uint32_t productArea) {
    if (const auto parsed = Parse(configured)) {
        return *parsed;
    }
    return DefaultForProductArea(productArea);
}

} // namespace RuntimeScLanguage
