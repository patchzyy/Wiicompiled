#pragma once

#include <cstdint>

// Remembers the game's command line so a guest request to reboot the console
// can start the same game again.
void RememberLaunchArguments(int argc, char** argv);

// A disc can hold several programs, each its own executable here. When one started
// this one, or the game restarted itself, this puts the memory it kept back before the game's startup code runs.
void RestoreProgramState();
// a start that failed before this is tried again and needs it as well
void ForgetProgramState();

// What OSGetResetCode reports: 0, or the code OSRestart or another program started this one with.
uint32_t ProgramResetCode();
