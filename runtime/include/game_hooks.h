#pragma once

#include <cstdint>
#include <string_view>

struct AuroraEvent;
struct PADStatus;

// what a game's folder under src/games plugs into the runtime. only the game being built has its
// folder compiled in, which fills this in during static initialization; a game without one runs on
// the defaults.
struct GameHooks {
    // used instead of the title on the disc.
    const char* title = nullptr;

    // how the log folders start instead of with the game id, and what the window shows instead of the title.
    const char* logName = nullptr;
    std::string_view windowTitle;

    // texts in the settings menu.
    const char* frameInterpolationLabel = "Enhanced Frame Interpolation";
    const char* keyboardDefaults = "Default: WASD for the stick, mouse left for A, Space for B.";

    // command-line options of the game: how they are listed in an error, whether an argument was
    // one of them, and whether they start the game without a player (what --headless needs).
    const char* options = nullptr;
    bool (*parseOption)(std::string_view argument) = nullptr;
    bool (*startsUnattended)() = nullptr;

    // makes the game draw for a window of this shape; without it the picture keeps its aspect ratio.
    void (*fitCanvas)(uint32_t width, uint32_t height, bool widescreen) = nullptr;

    // runs once a frame, before the first offscreen picture is drawn.
    void (*beforeOffscreenDraw)() = nullptr;

    bool paneHandover = false;
    uint32_t (*modelOfMatrices)(uint32_t address) = nullptr;

    // window events, the pad statuses the game is about to read, and a tick on the audio path.
    void (*handleEvents)(const AuroraEvent* events) = nullptr;
    void (*adjustPads)(PADStatus* statuses) = nullptr;
    void (*tickAudio)() = nullptr;

    // the game calls settings_overlay::NotifyStrapInputAccepted; the startup screen stays up until then.
    bool endsStartupScreen = false;

    // the game's own entries in the settings menu.
    void (*applySettings)() = nullptr;
    void (*drawControllerSettings)(uint32_t port) = nullptr;
    void (*drawVolumeSettings)() = nullptr;
    void (*drawAudioSettings)() = nullptr;
    void (*drawGraphicsSettings)() = nullptr;

    // a guest-owned drive queue may need to hold a read interrupt until its caller sleeps
    bool (*deferDiscCompletion)(uint32_t block) = nullptr;
    // a post-retrace callback can wait for the next buffer swap
    bool pollSwapDuringPostRetrace = false;
};

inline GameHooks g_gameHooks;
