#pragma once
// Minimal SDL3 stand-in for the Wii U build of Aurora; see ../README.md.
// Only the types and the few calls Aurora's GX/gfx layers touch. The Wii U platform
// layer (wiiu/aurora/platform) implements the functions.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int8_t Sint8;
typedef uint8_t Uint8;
typedef int16_t Sint16;
typedef uint16_t Uint16;
typedef int32_t Sint32;
typedef uint32_t Uint32;
typedef int64_t Sint64;
typedef uint64_t Uint64;
