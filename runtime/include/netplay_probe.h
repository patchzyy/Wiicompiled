#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace Netplay::Probe {

// compare guest scheduling and draws before host scaling and interpolation.
// independent windows let a transient difference clear.
struct Window {
    static constexpr uint64_t kOffset = 14695981039346656037ull;
    static constexpr uint64_t kPrime = 1099511628211ull;
    uint64_t hash = kOffset;

    void Add(uint32_t value) noexcept {
        hash = (hash ^ value) * kPrime;
    }

    void Position(const std::array<float, 12>& mtx) noexcept {
        for (auto i : {3, 7, 11}) {
            const float x = mtx[i];
            // ignore small differences in fp rounding across host architectures
            Add(std::isfinite(x) && std::abs(x) < 1.0e8f ? static_cast<uint32_t>(static_cast<int>(x * 4)) : 0);
        }
    }

    uint64_t Finish() noexcept {
        const auto result = hash;
        hash = kOffset;
        return result;
    }
};

inline thread_local Window* current = nullptr;

} // namespace Netplay::Probe
