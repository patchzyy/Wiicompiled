#pragma once
// SDL3 audio types for the Wii U build; see ../README.md. The runtime's AudioBackend keeps
// SDL members in its header; on Wii U it is implemented over AX instead and these stay unused.
#include "SDL_stdinc.h"

typedef struct SDL_AudioStream SDL_AudioStream;
typedef Uint16 SDL_AudioFormat;

typedef struct SDL_AudioSpec {
  SDL_AudioFormat format;
  int channels;
  int freq;
} SDL_AudioSpec;
