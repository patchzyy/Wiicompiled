#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

// Small host-services boundary for functionality that must not leak Win32
// assumptions into runtime or game code. Guest execution, virtual memory, and
// cooperative contexts remain outside this layer until dedicated macOS
// prototypes establish a safe abstraction.
namespace RuntimePlatform {

std::optional<std::filesystem::path> ExecutableDirectory() noexcept;

// Returns the platform's conventional per-user application-data directory.
// It does not create the directory, leaving that policy to the caller.
std::filesystem::path ApplicationDataDirectory(std::string_view applicationName);

// The root for per-run diagnostics. Keeping this here ensures log placement
// follows the same host convention as configuration and other user data.
std::filesystem::path LogDirectory(std::string_view applicationName);

uint64_t CurrentProcessId() noexcept;

// Names the calling thread for debuggers and profilers. `name` must outlive the thread.
void NameCurrentThread(const char* name) noexcept;

// While one lives, the threads the creating thread starts (std::thread included) begin on `core`
// with `priority`, on hosts where threads are placed by hand: on Wii U a thread cannot change
// cores once it runs, and std::thread would start it on any core at the default priority (16;
// 0 is the highest, 31 the lowest). A negative value keeps the default. Other hosts ignore it.
// Scopes on different threads take turns.
class ThreadPlacementScope {
public:
    explicit ThreadPlacementScope(int core, int priority = -1) noexcept;
    ~ThreadPlacementScope();
    ThreadPlacementScope(const ThreadPlacementScope&) = delete;
    ThreadPlacementScope& operator=(const ThreadPlacementScope&) = delete;
};

} // namespace RuntimePlatform
