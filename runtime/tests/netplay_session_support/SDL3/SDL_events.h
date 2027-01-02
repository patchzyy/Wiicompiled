#pragma once

enum { SDL_EVENT_QUIT, SDL_EVENT_WINDOW_CLOSE_REQUESTED };
inline void SDL_PumpEvents() {}
inline bool SDL_HasEvent(int) { return false; }
