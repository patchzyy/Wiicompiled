#pragma once
// xxHash replacement for the Wii U build of Aurora; see README.md.
//
// Provides the entry points Aurora calls with the same signatures, backed by our own
// 64-bit hash (absl::hash_internal::MixBytes). The values differ from real xxHash; on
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

inline XXH64_hash_t XXH64(const void* input, size_t length, XXH64_hash_t seed) {
  return absl::hash_internal::MixBytes(seed ^ 0x27D4EB2F165667C5ull, input, length);
}

inline XXH64_hash_t XXH3_64bits(const void* input, size_t length) { return XXH64(input, length, 0); }

inline XXH64_hash_t XXH3_64bits_withSeed(const void* input, size_t length, XXH64_hash_t seed) {
  return XXH64(input, length, seed);
}

inline XXH128_hash_t XXH3_128bits(const void* input, size_t length) {
  return {XXH64(input, length, 0x9E3779B185EBCA87ull), XXH64(input, length, 0xC2B2AE3D27D4EB4Full)};
}

inline XXH128_hash_t XXH3_128bits_withSeed(const void* input, size_t length, XXH64_hash_t seed) {
  return {XXH64(input, length, seed ^ 0x9E3779B185EBCA87ull), XXH64(input, length, seed ^ 0xC2B2AE3D27D4EB4Full)};
}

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
