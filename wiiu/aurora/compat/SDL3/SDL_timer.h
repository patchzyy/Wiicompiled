#pragma once
// SDL3 timer stand-in for the Wii U build; see ../README.md.
#include "SDL_stdinc.h"

#ifdef __cplusplus
extern "C" {
#endif
Uint64 SDL_GetTicksNS(void);
#ifdef __cplusplus
}
#endif
