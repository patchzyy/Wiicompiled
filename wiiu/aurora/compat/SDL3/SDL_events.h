#pragma once
#include "SDL_stdinc.h"

// Opaque here: Aurora only stores SDL events inside AuroraEvent, and nothing on Wii U
// produces them.
typedef union SDL_Event {
  Uint32 type;
  Uint8 padding[128];
} SDL_Event;
