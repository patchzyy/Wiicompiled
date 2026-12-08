#pragma once
// SDL3 keyboard stand-in for the Wii U build; see ../README.md. There is no window to focus.
#include "SDL_stdinc.h"

typedef struct SDL_Window SDL_Window;

#ifdef __cplusplus
extern "C" {
#endif
SDL_Window* SDL_GetKeyboardFocus(void);
#ifdef __cplusplus
}
#endif
