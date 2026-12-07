#pragma once
#include "SDL_stdinc.h"

#ifdef __cplusplus
extern "C" {
#endif
// True on the thread that initialised the platform layer (the runtime's main thread).
bool SDL_IsMainThread(void);
#ifdef __cplusplus
}
#endif
