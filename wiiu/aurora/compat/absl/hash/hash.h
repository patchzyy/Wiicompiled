#pragma once
// Abseil hash replacement for the Wii U build of Aurora; see ../../README.md.
//
// absl::Hash<T> honours a type's `AbslHashValue(H, const T&)` friend (Aurora's cache keys
// define those), falls back to std::hash otherwise, and absl::HashOf hashes a tuple of
// values. The mixing is our own; values only need to be stable within one process.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace absl {

class HashState;

namespace hash_internal {
inline uint64_t Mix(uint64_t state, uint64_t value) noexcept {
  // 64-bit finaliser in the style of splitmix64, folded into a running state.
  uint64_t x = state ^ (value + 0x9E3779B97F4A7C15ull + (state << 6) + (state >> 2));
  x ^= x >> 30;
  x *= 0xBF58476D1CE4E5B9ull;
  x ^= x >> 27;
  x *= 0x94D049BB133111EBull;
  x ^= x >> 31;
  return x;
}

inline uint64_t MixBytes(uint64_t state, const void* data, size_t size) noexcept {
  const auto* bytes = static_cast<const unsigned char*>(data);
  while (size >= 8) {
    uint64_t word;
    std::memcpy(&word, bytes, 8);
    state = Mix(state, word);
    bytes += 8;
    size -= 8;
  }
  uint64_t tail = 0;
  std::memcpy(&tail, bytes, size);
  return Mix(state, tail ^ (static_cast<uint64_t>(size) << 56));
}

template <class T>
concept HasAbslHashValue = requires(HashState state, const T& value) {
  { AbslHashValue(std::move(state), value) } -> std::same_as<HashState>;
};
} // namespace hash_internal

class HashState {
public:
  explicit HashState(uint64_t state = 0x84222325CBF29CE4ull) noexcept : state_(state) {}

  template <class... Ts>
  static HashState combine(HashState state, const Ts&... values) noexcept {
    (state.Add(values), ...);
    return state;
  }

  template <class It>
  static HashState combine_contiguous(HashState state, const It* data, size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) state.Add(data[i]);
    return state;
  }

  uint64_t value() const noexcept { return state_; }

private:
  template <class T>
  void Add(const T& value) noexcept {
    if constexpr (hash_internal::HasAbslHashValue<T>) {
      state_ = AbslHashValue(HashState(state_), value).state_;
    } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T> || std::is_pointer_v<T>) {
      uint64_t bits = 0;
      std::memcpy(&bits, &value, sizeof(T) < 8 ? sizeof(T) : 8);
      state_ = hash_internal::Mix(state_, bits);
    } else if constexpr (std::is_floating_point_v<T>) {
      const T normalized = value == T(0) ? T(0) : value; // +0 and -0 hash alike
      state_ = hash_internal::MixBytes(state_, &normalized, sizeof(T));
    } else if constexpr (std::is_convertible_v<const T&, std::string_view>) {
      const std::string_view text = value;
      state_ = hash_internal::MixBytes(state_, text.data(), text.size());
    } else if constexpr (requires { value.first; value.second; }) {
      Add(value.first);
      Add(value.second);
    } else if constexpr (requires { std::begin(value); std::end(value); }) {
      size_t count = 0;
      for (const auto& element : value) {
        Add(element);
        ++count;
      }
      state_ = hash_internal::Mix(state_, count);
    } else {
      state_ = hash_internal::Mix(state_, std::hash<T>{}(value));
    }
  }

  template <class T>
  friend class Hash;

  uint64_t state_;
};

template <class T>
class Hash {
public:
  size_t operator()(const T& value) const noexcept {
    return static_cast<size_t>(HashState::combine(HashState(), value).value());
  }
};

template <class... Ts>
size_t HashOf(const Ts&... values) noexcept {
  return static_cast<size_t>(HashState::combine(HashState(), values...).value());
}

} // namespace absl
