#pragma once

#include <span>
#include <string_view>

namespace RuntimeProduct {

// mod_data.bin holds these numbers
enum class Kind {
    BaseGame,
    RetroRewind,
};

struct Descriptor {
    Kind kind;
    std::string_view displayName;
    std::span<const std::string_view> requiredDiscFiles{};
};

// the mod data names the product, so the native runtime is compiled once and shared by all of them.
const Descriptor& Active() noexcept;

#if defined(__linux__)
// linked next to the game data
extern "C" const unsigned char kProductIcon[];
extern "C" const unsigned char kProductIconEnd[];

inline std::span<const unsigned char> IconPng() noexcept {
    return {kProductIcon, kProductIconEnd};
}
#endif

inline bool IsRetroRewind() noexcept {
    return Active().kind == Kind::RetroRewind;
}

} // namespace RuntimeProduct
