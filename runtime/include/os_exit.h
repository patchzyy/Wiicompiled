#pragma once

// Remembers the game's command line so a guest request to reboot the console
// can start the same game again.
void RememberLaunchArguments(int argc, char** argv);
