// The console calls that leave the game: return to the Wii Menu, power off,
// reboot, and booting another title or disc. A PC build has no system menu or
// other titles, so returning to the menu or powering off closes the game and
// offline reboots and title launches start the game again. Without these, the
// launch paths fall into __OSReturnToMenuForError.

#include "aurora_events.h"
#include "guest_function_imports.h"
#include "hle/storage/dvd.h"
#include "hle_stubs.h"
#include "memory.h"
#include "os_exit.h"
#include "platform/host_platform.h"
#include "ppc_runtime.h"
#include "program_state.h"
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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

std::vector<std::string> g_launchArguments;
constexpr char kSkippedProgram[] = "WIICOMPILED_SKIPPED_PROGRAM";
// the executable to go back to, only set for the disc's other programs
constexpr char kMainProgram[] = "WIICOMPILED_MAIN_PROGRAM";
constexpr char kProgramState[] = "WIICOMPILED_PROGRAM_STATE";
constexpr char kQuickSwitches[] = "WIICOMPILED_QUICK_SWITCHES";
uint32_t g_resetCode = 0;

struct Launch {
    std::filesystem::path executable;
    const char* skippedProgram = nullptr;
    std::string mainProgram;
    std::string stateFile;
    int quickSwitches = 0;
};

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

std::filesystem::path StatePath(const std::string& name) {
    return RuntimeConfigFile::ApplicationDataDirectory() / name;
}

const char* IncomingStateFile() {
    if (RuntimeConfigFile::IsolatedSession()) return nullptr;
    const char* file = SDL_GetEnvironmentVariable(SDL_GetEnvironment(), kProgramState);
    return file && ProgramState::IsStateFile(file) ? file : nullptr;
}

// empty when this is the main program
std::filesystem::path MainProgram() {
    const char* path = SDL_GetEnvironmentVariable(SDL_GetEnvironment(), kMainProgram);
    return path ? RuntimeConfigFile::PathFromUtf8(path) : std::filesystem::path{};
}

bool StartNewInstance(const Launch& launch) noexcept {
    if (launch.executable.empty()) {
        RT_LOGF(RT_TAG_OS, "Could not find the game executable to start again\n");
        return false;
    }
    const std::string path = RuntimeConfigFile::PathToUtf8(launch.executable);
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
        const auto set = [environment](const char* name, const char* value) {
            if (value && *value) SDL_SetEnvironmentVariable(environment, name, value, true);
            else SDL_UnsetEnvironmentVariable(environment, name);
        };
        set(kSkippedProgram, launch.skippedProgram);
        set(kMainProgram, launch.mainProgram.c_str());
        set(kProgramState, launch.stateFile.c_str());
        set(kQuickSwitches, launch.quickSwitches ? std::to_string(launch.quickSwitches).c_str() : nullptr);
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
    (void)Replay::Ending(Replay::End::Game, request, EXIT_SUCCESS);
    PrepareForAuroraWindowClose();
    EndProcess();
}

// returns the file to hand over, empty when it could not be written
std::string SaveState(const char* request, const ProgramState& state) {
    const auto file = "program-state-" + std::to_string(RuntimePlatform::CurrentProcessId()) + ".bin";
    if (state.Save(StatePath(file))) return file;
    RT_LOGF(RT_TAG_OS, "%s: could not save the state for the next program\n", request);
    return {};
}

[[noreturn]] void FinishLaunch(const char* request, const Launch& launch) noexcept {
    if (!StartNewInstance(launch)) {
        if (!launch.stateFile.empty()) {
            std::error_code ignored;
            std::filesystem::remove(StatePath(launch.stateFile), ignored);
        }
        RT_LOGF(RT_TAG_OS, "%s: closing the game instead\n", request);
    }
    EndProcess();
}

[[noreturn]] void RestartGame(const char* request, const char* skippedProgram = nullptr,
                              const ProgramState* state = nullptr) noexcept {
    // a new process cannot reuse the room's one-use connection or a replay's folder.
    if (RuntimeConfigFile::IsolatedSession()) CloseGame(request);
    RT_LOGF(RT_TAG_OS, "%s: starting the game again\n", request);
    // Waits for submitted save commits so the new instance reads them. A file still open for
    // writing is not published, like a window close; the game finishes its saves before it exits.
    PrepareForAuroraWindowClose();
    // a reboot always starts the disc's main program
    Launch launch{.executable = MainProgram(), .skippedProgram = skippedProgram};
    if (launch.executable.empty()) launch.executable = RuntimePlatform::ExecutablePath().value_or("");
    if (state) launch.stateFile = SaveState(request, *state);
    FinishLaunch(request, launch);
}

// the disc's other programs sit next to this executable, named after their dol
std::filesystem::path BuiltProgram(const std::string& path) {
    const auto executable = RuntimePlatform::ExecutablePath();
    std::string name = path.substr(path.find_last_of('/') + 1);
    name.resize(std::min(name.size(), name.find_last_of('.')));
    for (char& c : name) c = SDL_tolower(static_cast<unsigned char>(c));
    if (!executable || name.empty() ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-.") != std::string::npos) return {};
#if defined(_WIN32)
    name += ".exe";
#endif
    const auto program = executable->parent_path() / name;
    std::error_code error;
    return std::filesystem::is_regular_file(program, error) ? program : std::filesystem::path{};
}

ProgramState TakeState(CpuContext* ctx, std::vector<std::string> arguments) {
    ProgramState state{.arguments = std::move(arguments)};
    if (!IsGuestSymbolKnown(GUEST_ADDRESS(OSGetSaveRegion))) {
        RT_LOGF(RT_TAG_OS, "MAP.txt does not name OSGetSaveRegion, the next program starts without the game's state\n");
        return state;
    }
    const uint32_t result = (ctx->gpr[1] - 0x20u) & ~7u;
    ctx->gpr[3] = result;
    ctx->gpr[4] = result + 4;
    GUEST_FUNC(OSGetSaveRegion)(ctx);
    const uint32_t start = Memory::Read32(result);
    const uint32_t end = Memory::Read32(result + 4);
    if (start < end && Memory::Contains(start, end - start)) {
        const uint8_t* bytes = Memory::GetPointer(start, end - start);
        state.regionStart = start;
        state.region.assign(bytes, bytes + (end - start));
    }
    return state;
}

[[noreturn]] void SwitchProgram(const char* request, const std::string& path, Launch launch,
                                const ProgramState& state) noexcept {
    RT_LOGF(RT_TAG_OS, "%s: '%s' continues in %s with %zu bytes of state\n", request, path.c_str(),
            RuntimeConfigFile::PathToUtf8(launch.executable.filename()).c_str(), state.region.size());
    // two programs that only start each other would go on forever
    const char* quick = std::getenv(kQuickSwitches);
    if (SDL_GetTicks() < 10'000) launch.quickSwitches = (quick ? std::atoi(quick) : 0) + 1;
    if (launch.quickSwitches > 8) {
        RT_LOGF(RT_TAG_OS, "%s: the game keeps switching between its programs\n", request);
        CloseGame(request);
    }
    launch.stateFile = SaveState(request, state);
    PrepareForAuroraWindowClose();
    FinishLaunch(request, launch);
}

// a program that isn't built counts as finished right away, and those hand
// back by starting the main program again.
void StartProgram(const char* request, CpuContext* ctx, std::vector<std::string> arguments) noexcept {
    const std::string path = ProgramState::ReadGuestText(ctx->gpr[3], 256);
    const auto lookup = [ctx](const std::string& name) { return Dvd::FileOffsetWords(name, *ctx); };
    if (!ProgramState::PrepareExecArguments(path, arguments, lookup)) {
        RT_LOGF(RT_TAG_OS, "%s: could not open '%s' on the disc\n", request, path.c_str());
        return;
    }
    if (RuntimeConfigFile::IsolatedSession()) CloseGame(request);
    const auto mainProgram = MainProgram();
    const auto program = BuiltProgram(path);
    if (path.empty() || !program.empty() || !mainProgram.empty()) {
        Launch launch{.executable = program.empty() ? mainProgram : program};
        if (launch.executable.empty()) launch.executable = RuntimePlatform::ExecutablePath().value_or("");
        if (!program.empty())
            launch.mainProgram = RuntimeConfigFile::PathToUtf8(
                mainProgram.empty() ? *RuntimePlatform::ExecutablePath() : mainProgram);
        SwitchProgram(request, path, std::move(launch), TakeState(ctx, std::move(arguments)));
    }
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

void RestoreProgramState() {
    const char* file = IncomingStateFile();
    if (!file) return;
    const auto state = ProgramState::Load(StatePath(file));
    const bool empty = state && state->arguments.empty() && state->region.empty();
    if (!state || (!empty && !state->Place(Memory::Read32(0x80003110u)))) {
        RT_LOGF(RT_TAG_OS, "Could not restore the state of the previous program\n");
        return;
    }
    g_resetCode = state->resetCode;
    RT_LOGF(RT_TAG_OS, "Restored %zu bytes of state at 0x%08X from the previous program\n",
            state->region.size(), state->regionStart);
}

void ForgetProgramState() {
    const char* file = IncomingStateFile();
    if (!file) return;
    std::error_code ignored;
    std::filesystem::remove(StatePath(file), ignored);
}

uint32_t ProgramResetCode() { return g_resetCode; }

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
extern "C" void OSRestart_HLE(CpuContext* ctx) {
    const uint32_t resetCode = ctx->gpr[3];
    RT_LOGF(RT_TAG_OS, "OSRestart(resetCode=0x%08X)\n", resetCode);
    if (RuntimeConfigFile::IsolatedSession()) CloseGame("OSRestart");
    ProgramState state = TakeState(ctx, {"0"});
    state.resetCode = resetCode | 0x80000000u;
    RestartGame("OSRestart", nullptr, &state);
}

PPC_NATIVE_OVERRIDE_VOID(OSRestart, OSRestart_HLE, (CpuContext* ctx), (ctx));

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
    StartProgram("OSExecl", ctx, ProgramState::ReadArguments([ctx](uint32_t i) {
        // r4 to r10, then the caller's stack
        return i < 7 ? ctx->gpr[4 + i] : Memory::Read32(ctx->gpr[1] + 8 + (i - 7) * 4);
    }));
}

PPC_NATIVE_OVERRIDE_VOID(OSExecl, OSExecl_HLE, (CpuContext* ctx), (ctx));

extern "C" void OSExecv_HLE(CpuContext* ctx) {
    const uint32_t list = ctx->gpr[4];
    StartProgram("OSExecv", ctx, ProgramState::ReadArguments([list](uint32_t i) {
        return list ? Memory::Read32(list + i * 4) : 0u;
    }));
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
