// The console calls that leave the game: return to the Wii Menu, power off,
// reboot, and booting another title or disc. A PC build has no system menu or
// other titles, so returning to the menu or powering off closes the game and
// every reboot or title launch starts the game again. Without these, the
// launch paths fall into __OSReturnToMenuForError, which writes the video
// hardware registers directly and stops the game as a crash.

#include "aurora_events.h"
#include "hle_stubs.h"
#include "os_exit.h"
#include "platform/host_platform.h"
#include "ppc_runtime.h"
#include "runtime_log.h"
#if defined(__linux__)
#include "linux_graphics_retry.h"
#endif

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_stdinc.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

std::vector<std::string> g_launchArguments;

[[noreturn]] void EndProcess() noexcept {
    std::fflush(stdout);
    std::fflush(stderr);
#if defined(_WIN32)
    ::ExitProcess(0);
#else
    std::_Exit(EXIT_SUCCESS);
#endif
}

bool StartNewInstance() noexcept {
    const auto executable = RuntimePlatform::ExecutablePath();
    if (!executable) {
        RT_LOGF(RT_TAG_OS, "Could not find the game executable to start again\n");
        return false;
    }
    const auto utf8Path = executable->u8string();
    const std::string path(utf8Path.begin(), utf8Path.end());
    std::vector<const char*> args;
    args.reserve(g_launchArguments.size() + 2);
    args.push_back(path.c_str());
    for (const auto& argument : g_launchArguments) {
        args.push_back(argument.c_str());
    }
    args.push_back(nullptr);

    // Wheel Wizard sets this for the instance it launched and shows its own crash dialog once that
    // one exits. Nothing watches the new instance, so it keeps the game's own dialog.
    SDL_Environment* environment = SDL_CreateEnvironment(true);
    if (environment != nullptr) {
        SDL_UnsetEnvironmentVariable(environment, "WIICOMPILED_NO_FATAL_POPUP");
#if defined(__linux__)
        if (SDL_GetEnvironmentVariable(environment, LinuxGraphicsRetry::Marker)) {
            SDL_UnsetEnvironmentVariable(environment, LinuxGraphicsRetry::Marker);
            const auto key = LinuxGraphicsRetry::Layers;
            if (const char* layers = SDL_GetEnvironmentVariable(environment, key)) {
                const auto original = LinuxGraphicsRetry::OriginalLayers(layers);
                if (original.empty()) SDL_UnsetEnvironmentVariable(environment, key);
                else SDL_SetEnvironmentVariable(environment, key, original.c_str(), true);
            }
        }
#endif
    }
    const SDL_PropertiesID props = SDL_CreateProperties();
    if (props == 0) {
        RT_LOGF(RT_TAG_OS, "Could not start the game again: %s\n", SDL_GetError());
        SDL_DestroyEnvironment(environment);
        return false;
    }
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, args.data());
    if (environment != nullptr) {
        SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, environment);
    }
    // Detached, so the new instance outlives this one.
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process* process = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    SDL_DestroyEnvironment(environment);
    if (process == nullptr) {
        RT_LOGF(RT_TAG_OS, "Could not start the game again: %s\n", SDL_GetError());
        return false;
    }
    SDL_DestroyProcess(process);
    return true;
}

[[noreturn]] void CloseGame(const char* request) noexcept {
    RT_LOGF(RT_TAG_OS, "%s: closing the game\n", request);
    PrepareForAuroraWindowClose();
    EndProcess();
}

[[noreturn]] void RestartGame(const char* request) noexcept {
    RT_LOGF(RT_TAG_OS, "%s: starting the game again\n", request);
    // Waits for submitted save commits so the new instance reads them. A file still open for
    // writing is not published, like a window close; the game finishes its saves before it exits.
    PrepareForAuroraWindowClose();
    if (!StartNewInstance()) {
        RT_LOGF(RT_TAG_OS, "%s: closing the game instead\n", request);
    }
    EndProcess();
}

} // namespace

void RememberLaunchArguments(int argc, char** argv) {
    g_launchArguments.assign(argv + 1, argv + argc);
}

// 0x801A8858 -> OSReturnToMenu (HOME Menu "Wii Menu" and the game's exit-to-menu sections)
extern "C" void OSReturnToMenu_HLE() {
    CloseGame("OSReturnToMenu");
}

PPC_NATIVE_OVERRIDE_VOID(801A8858, OSReturnToMenu_HLE, (), ());

// 0x801A856C -> OSShutdownSystem (the power button)
extern "C" void OSShutdownSystem_HLE() {
    CloseGame("OSShutdownSystem");
}

PPC_NATIVE_OVERRIDE_VOID(801A856C, OSShutdownSystem_HLE, (), ());

// 0x801A8688 -> OSRestart(resetCode) (HOME Menu "Reset")
extern "C" void OSRestart_HLE(uint32_t resetCode) {
    RT_LOGF(RT_TAG_OS, "OSRestart(resetCode=0x%08X)\n", resetCode);
    RestartGame("OSRestart");
}

PPC_NATIVE_OVERRIDE_VOID(801A8688, OSRestart_HLE, (uint32_t resetCode), (resetCode));

// 0x801ADF60 -> OSLaunchTitlel(titleIdHigh, titleIdLow, launchCode, ...) (the channel installer)
extern "C" void OSLaunchTitlel_HLE(CpuContext* ctx) {
    RT_LOGF(RT_TAG_OS, "OSLaunchTitlel(title=%08X-%08X, launchCode=0x%08X)\n", ctx->gpr[3], ctx->gpr[4],
            ctx->gpr[5]);
    RestartGame("OSLaunchTitlel");
}

PPC_NATIVE_OVERRIDE_VOID(801ADF60, OSLaunchTitlel_HLE, (CpuContext* ctx), (ctx));

// 0x801A3CEC -> OSLaunchDiskl(diskId, launchCode, ...) (the channel installer)
extern "C" void OSLaunchDiskl_HLE(CpuContext* ctx) {
    RT_LOGF(RT_TAG_OS, "OSLaunchDiskl(launchCode=0x%08X)\n", ctx->gpr[4]);
    RestartGame("OSLaunchDiskl");
}

PPC_NATIVE_OVERRIDE_VOID(801A3CEC, OSLaunchDiskl_HLE, (CpuContext* ctx), (ctx));
