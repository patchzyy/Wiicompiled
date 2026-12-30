// The console calls that leave the game: return to the Wii Menu, power off,
// reboot, and booting another title or disc. A PC build has no system menu or
// other titles, so returning to the menu or powering off closes the game and
// every reboot or title launch starts the game again. Without these, the
// launch paths fall into __OSReturnToMenuForError.

#include "aurora_events.h"
#include "hle_stubs.h"
#include "memory.h"
#include "os_exit.h"
#include "platform/host_platform.h"
#include "ppc_runtime.h"
#include "runtime_config.h"
#include "runtime_log.h"
#if defined(__linux__)
#include "linux_graphics_retry.h"
#endif

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

std::vector<std::string> g_launchArguments;
constexpr char kSkippedProgram[] = "WIICOMPILED_SKIPPED_PROGRAM";

[[noreturn]] void EndProcess() noexcept {
    std::fflush(stdout);
    std::fflush(stderr);
#if defined(_WIN32)
    ::ExitProcess(0);
#else
    std::_Exit(EXIT_SUCCESS);
#endif
}

bool ReportRestart(const char* session, SDL_Process* process, int64_t started) noexcept {
    try {
        const auto pid = SDL_GetNumberProperty(SDL_GetProcessProperties(process), SDL_PROP_PROCESS_PID_NUMBER, 0);
        if (pid <= 0) return false;
        const auto root = RuntimeConfigFile::ApplicationDataDirectory();
        const auto temporary = root / (std::string(session) + ".restart");
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out << "{\"token\":\"" << session << "\",\"pid\":" << pid << ",\"started\":" << started << "}\n";
        out.close();
        if (!out) return false;
        std::filesystem::rename(temporary, root / "wiiwizard-restart.json");
        return true;
    } catch (...) {
        RT_LOGF(RT_TAG_OS, "Could not report the new game process to the launcher\n");
    }
    return false;
}

bool StartNewInstance(const char* skippedProgram) noexcept {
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

    // only a launcher following the new instance can report its crashes
    const char* session = std::getenv("WIICOMPILED_PLAY_SESSION");
    const bool managed = session && std::strlen(session) == 32 && std::strspn(session, "0123456789abcdef") == 32;
    SDL_Environment* environment = SDL_CreateEnvironment(true);
    if (environment != nullptr) {
        if (!managed) SDL_UnsetEnvironmentVariable(environment, "WIICOMPILED_NO_FATAL_POPUP");
        if (skippedProgram) SDL_SetEnvironmentVariable(environment, kSkippedProgram, skippedProgram, true);
        else SDL_UnsetEnvironmentVariable(environment, kSkippedProgram);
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
    // background spawning can lose the child's pid across fork on macos
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, !managed);
    const auto started = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    SDL_Process* process = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    SDL_DestroyEnvironment(environment);
    if (process == nullptr) {
        RT_LOGF(RT_TAG_OS, "Could not start the game again: %s\n", SDL_GetError());
        return false;
    }
    if (managed && !ReportRestart(session, process, started)) {
        // retain the launcher lease if the new pid could not be published
        int code = 1;
        SDL_WaitProcess(process, true, &code);
        SDL_DestroyProcess(process);
        std::_Exit(code);
    }
    SDL_DestroyProcess(process);
    return true;
}

[[noreturn]] void CloseGame(const char* request) noexcept {
    RT_LOGF(RT_TAG_OS, "%s: closing the game\n", request);
    PrepareForAuroraWindowClose();
    EndProcess();
}

[[noreturn]] void RestartGame(const char* request, const char* skippedProgram = nullptr) noexcept {
    RT_LOGF(RT_TAG_OS, "%s: starting the game again\n", request);
    // Waits for submitted save commits so the new instance reads them. A file still open for
    // writing is not published, like a window close; the game finishes its saves before it exits.
    PrepareForAuroraWindowClose();
    if (!StartNewInstance(skippedProgram)) {
        RT_LOGF(RT_TAG_OS, "%s: closing the game instead\n", request);
    }
    EndProcess();
}

// only the disc's main program is compiled. any other one counts as finished
// right away, and those hand back by starting the main program again.
[[noreturn]] void StartProgram(const char* request, uint32_t pathAddress) noexcept {
    std::string path;
    while (path.size() < 256 && Memory::Contains(pathAddress, 1)) {
        const char c = static_cast<char>(*Memory::GetPointer(pathAddress++, 1));
        if (!c) break;
        path += c;
    }
    // an empty path is the main program itself
    if (path.empty()) RestartGame(request);
    const char* skipped = std::getenv(kSkippedProgram);
    if (skipped && path == skipped && SDL_GetTicks() < 60'000) {
        RT_LOGF(RT_TAG_OS, "%s: the game can't continue without '%s', which isn't compiled\n", request, path.c_str());
        CloseGame(request);
    }
    RT_LOGF(RT_TAG_OS, "%s: '%s' is a separate program on the disc and isn't compiled, continuing as if it had finished\n",
            request, path.c_str());
    RestartGame(request, path.c_str());
}

} // namespace

void RememberLaunchArguments(int argc, char** argv) {
    g_launchArguments.assign(argv + 1, argv + argc);
}

// OSReturnToMenu (HOME Menu "Wii Menu" and the game's exit-to-menu sections)
extern "C" void OSReturnToMenu_HLE() {
    CloseGame("OSReturnToMenu");
}

PPC_NATIVE_OVERRIDE_VOID(OSReturnToMenu, OSReturnToMenu_HLE, (), ());

// OSShutdownSystem (the power button)
extern "C" void OSShutdownSystem_HLE() {
    CloseGame("OSShutdownSystem");
}

PPC_NATIVE_OVERRIDE_VOID(OSShutdownSystem, OSShutdownSystem_HLE, (), ());

// OSRestart(resetCode) (HOME Menu "Reset")
extern "C" void OSRestart_HLE(uint32_t resetCode) {
    RT_LOGF(RT_TAG_OS, "OSRestart(resetCode=0x%08X)\n", resetCode);
    RestartGame("OSRestart");
}

PPC_NATIVE_OVERRIDE_VOID(OSRestart, OSRestart_HLE, (uint32_t resetCode), (resetCode));

// OSLaunchTitlel(titleIdHigh, titleIdLow, launchCode, ...) (the channel installer)
extern "C" void OSLaunchTitlel_HLE(CpuContext* ctx) {
    RT_LOGF(RT_TAG_OS, "OSLaunchTitlel(title=%08X-%08X, launchCode=0x%08X)\n", ctx->gpr[3], ctx->gpr[4],
            ctx->gpr[5]);
    RestartGame("OSLaunchTitlel");
}

PPC_NATIVE_OVERRIDE_VOID(OSLaunchTitlel, OSLaunchTitlel_HLE, (CpuContext* ctx), (ctx));

// OSLaunchDiskl(diskId, launchCode, ...) (the channel installer)
extern "C" void OSLaunchDiskl_HLE(CpuContext* ctx) {
    RT_LOGF(RT_TAG_OS, "OSLaunchDiskl(launchCode=0x%08X)\n", ctx->gpr[4]);
    RestartGame("OSLaunchDiskl");
}

PPC_NATIVE_OVERRIDE_VOID(OSLaunchDiskl, OSLaunchDiskl_HLE, (CpuContext* ctx), (ctx));

// OSExecl(path, arg0, ...) and OSExecv(path, argv) (another program on the same disc)
extern "C" void OSExecl_HLE(CpuContext* ctx) {
    StartProgram("OSExecl", ctx->gpr[3]);
}

PPC_NATIVE_OVERRIDE_VOID(OSExecl, OSExecl_HLE, (CpuContext* ctx), (ctx));

extern "C" void OSExecv_HLE(CpuContext* ctx) {
    StartProgram("OSExecv", ctx->gpr[3]);
}

PPC_NATIVE_OVERRIDE_VOID(OSExecv, OSExecv_HLE, (CpuContext* ctx), (ctx));

// what sdk code without one of the calls above ends in
extern "C" void OS_LeaveGame_HLE() {
    CloseGame("The game handed the console over");
}

PPC_NATIVE_OVERRIDE_VOID(__OSReturnToMenuForError, OS_LeaveGame_HLE, (), ());
PPC_NATIVE_OVERRIDE_VOID(__OSLaunchMenu, OS_LeaveGame_HLE, (), ());
PPC_NATIVE_OVERRIDE_VOID(__OSShutdownToSBY, OS_LeaveGame_HLE, (), ());

extern "C" void OS_HotReset_HLE() {
    RestartGame("The game reset the console");
}

PPC_NATIVE_OVERRIDE_VOID(__OSHotReset, OS_HotReset_HLE, (), ());
// only launches titles
PPC_NATIVE_OVERRIDE_VOID(IOSIoctlvReboot, OS_HotReset_HLE, (), ());
PPC_NATIVE_OVERRIDE_VOID(__OSBootDolSimple, OS_HotReset_HLE, (), ());

// SCGetMplsMoviePlay() (whether this console has shown the MotionPlus introduction)
// that introduction is such a separate program, and leaves this setting on when it finishes
extern "C" uint32_t SCGetMplsMoviePlay_HLE() {
    static bool logged = false;
    if (!logged) {
        RT_LOGF(RT_TAG_OS, "The MotionPlus introduction is a separate program on the disc, treating it as already watched\n");
        logged = true;
    }
    return 1;
}

PPC_NATIVE_OVERRIDE(SCGetMplsMoviePlay, SCGetMplsMoviePlay_HLE, uint32_t, (), ());
