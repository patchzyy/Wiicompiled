#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace Netplay::Probe {

// compare guest scheduling and draws before host scaling and interpolation.
// independent windows let a transient difference clear.
struct Window {
    static constexpr uint64_t kOffset = 14695981039346656037ull;
    static constexpr uint64_t kPrime = 1099511628211ull;
    uint64_t hash = kOffset;
    uint64_t draws = 0;
    // a replay runs on one architecture, where nothing may differ.
    bool exact = false;

    void Add(uint32_t value) noexcept {
        hash = (hash ^ value) * kPrime;
    }

    void Draw(uint32_t value) noexcept {
        Add(value);
        ++draws;
    }

    void List(uint32_t address, uint32_t size) noexcept {
        if (!exact) return;
        Add(address);
        Add(size);
    }

    void Position(const std::array<float, 12>& mtx) noexcept {
        if (exact) {
            for (const float value : mtx) {
                uint32_t bits;
                std::memcpy(&bits, &value, sizeof(bits));
                Add(bits);
            }
            return;
        }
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
