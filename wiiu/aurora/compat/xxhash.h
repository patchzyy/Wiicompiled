#pragma once
// xxHash replacement for the Wii U build of Aurora; see README.md.
//
// Provides the entry points Aurora calls with the same signatures, backed by our own
// hash (mkw_xxh below, and absl::hash_internal::MixBytes for streamed fields). The values differ from real xxHash; on
// Wii U they are only used as in-process cache keys, never persisted or compared with
// values from another platform.

#include "absl/hash/hash.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

typedef uint32_t XXH32_hash_t;
typedef uint64_t XXH64_hash_t;
typedef struct {
  XXH64_hash_t low64;
  XXH64_hash_t high64;
} XXH128_hash_t;

typedef enum { XXH_OK = 0, XXH_ERROR } XXH_errorcode;

namespace mkw_xxh {
// Bulk hashing for texture contents and other large buffers (several MiB a frame while a
// movie plays). The Espresso is a 32-bit CPU, so the input goes through four independent
// 32-bit lanes (the XXH32 round: one multiply, rotate and multiply per word), which keeps
// the multiplier busy; the 64-bit mixing only runs on the lane state and the tail.
constexpr uint32_t Prime1 = 0x9E3779B1u;
constexpr uint32_t Prime2 = 0x85EBCA77u;

inline uint32_t rotl(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }

struct Lanes {
  uint32_t v[4];
  const unsigned char* tail;
  size_t tailSize;
};

inline Lanes run_lanes(const void* input, size_t length, uint64_t seed) {
  const auto s = static_cast<uint32_t>(seed) ^ static_cast<uint32_t>(seed >> 32);
  uint32_t v0 = s + Prime1 + Prime2, v1 = s + Prime2, v2 = s, v3 = s - Prime1;
  const auto* p = static_cast<const unsigned char*>(input);
  size_t n = length;
  while (n >= 16) {
    uint32_t w[4];
    std::memcpy(w, p, sizeof(w));
    v0 = rotl(v0 + w[0] * Prime2, 13) * Prime1;
    v1 = rotl(v1 + w[1] * Prime2, 13) * Prime1;
    v2 = rotl(v2 + w[2] * Prime2, 13) * Prime1;
    v3 = rotl(v3 + w[3] * Prime2, 13) * Prime1;
    p += 16;
    n -= 16;
  }
  return {{v0, v1, v2, v3}, p, n};
}

inline uint64_t finish(const Lanes& lanes, size_t length, uint64_t seed) {
  using absl::hash_internal::Mix;
  uint64_t h = Mix(seed ^ 0x27D4EB2F165667C5ull, static_cast<uint64_t>(length));
  h = Mix(h, (static_cast<uint64_t>(lanes.v[0]) << 32) | lanes.v[1]);
  h = Mix(h, (static_cast<uint64_t>(lanes.v[2]) << 32) | lanes.v[3]);
  return absl::hash_internal::MixBytes(h, lanes.tail, lanes.tailSize);
}
} // namespace mkw_xxh

inline XXH64_hash_t XXH64(const void* input, size_t length, XXH64_hash_t seed) {
  return mkw_xxh::finish(mkw_xxh::run_lanes(input, length, seed), length, seed);
}

inline XXH64_hash_t XXH3_64bits(const void* input, size_t length) { return XXH64(input, length, 0); }

inline XXH64_hash_t XXH3_64bits_withSeed(const void* input, size_t length, XXH64_hash_t seed) {
  return XXH64(input, length, seed);
}

// One pass over the input; the two halves finish the same 128-bit lane state differently.
inline XXH128_hash_t XXH3_128bits_withSeed(const void* input, size_t length, XXH64_hash_t seed) {
  const auto lanes = mkw_xxh::run_lanes(input, length, seed);
  return {mkw_xxh::finish(lanes, length, seed ^ 0x9E3779B185EBCA87ull),
          mkw_xxh::finish(lanes, length, seed ^ 0xC2B2AE3D27D4EB4Full)};
}

inline XXH128_hash_t XXH3_128bits(const void* input, size_t length) { return XXH3_128bits_withSeed(input, length, 0); }

inline int XXH128_isEqual(XXH128_hash_t a, XXH128_hash_t b) { return a.low64 == b.low64 && a.high64 == b.high64; }

// Streaming XXH3-64: the state folds each update in, so the digest depends on how the
// input was split. Aurora always streams the same fields in the same order, so equal
// inputs still give equal digests.
typedef struct {
  uint64_t acc;
  uint64_t length;
} XXH3_state_t;

#define XXH3_INITSTATE(statePtr) ((statePtr)->acc = 0, (statePtr)->length = 0)

inline XXH_errorcode XXH3_64bits_reset_withSeed(XXH3_state_t* state, XXH64_hash_t seed) {
  state->acc = seed ^ 0x165667B19E3779F9ull;
  state->length = 0;
  return XXH_OK;
}

inline XXH_errorcode XXH3_64bits_reset(XXH3_state_t* state) { return XXH3_64bits_reset_withSeed(state, 0); }

inline XXH_errorcode XXH3_64bits_update(XXH3_state_t* state, const void* input, size_t length) {
  state->acc = absl::hash_internal::MixBytes(state->acc, input, length);
  state->length += length;
  return XXH_OK;
}

inline XXH64_hash_t XXH3_64bits_digest(const XXH3_state_t* state) {
  return absl::hash_internal::Mix(state->acc, state->length);
}
