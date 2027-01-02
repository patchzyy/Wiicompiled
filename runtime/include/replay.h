#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

struct CpuContext;

// records the inputs, network answers and starting nand of a game, and plays them back. a developer
// option, started with WIICOMPILED_REPLAY. all of it runs on the guest thread.
namespace Replay {

enum class Mode { Off, Record, Play };
inline std::atomic<Mode> mode{Mode::Off};
inline std::atomic<uint64_t> frame{0};

inline bool Active() noexcept { return mode.load(std::memory_order_relaxed) != Mode::Off; }
inline bool Playing() noexcept { return mode.load(std::memory_order_relaxed) == Mode::Play; }
// retraces started so far, so 0 until the first one is done with its inputs.
inline uint64_t Frame() noexcept { return frame.load(std::memory_order_relaxed); }

// both throw with a reason, before the guest starts. Begin wants the finished starting nand, what
// identifies the mod (empty without one) and the overlay folders in the order they are searched.
void Initialize();
void Begin(const std::filesystem::path& nand, const std::string& mod, const std::vector<std::filesystem::path>& overlays);
// nobody is waiting for this run, so a virtual clock can go as fast as it likes.
bool Unthrottled() noexcept;
// once per retrace, before its guest callbacks.
void Synchronize();
// the game asked for something the recording doesn't have.
[[noreturn]] void Diverged(const std::string& reason);
void RequestDiffers() noexcept;
// the console's date. empty outside a replay.
std::optional<int64_t> UnixMilliseconds();

// sees what the guest does between two frames. only set while something is being observed.
class Observer {
public:
    virtual ~Observer() = default;
    virtual void Switch(uint32_t from, uint32_t to, const CpuContext& registers) = 0;
    virtual void Audio(const void* samples, size_t bytes) = 0;
    virtual void SaveWrite(const std::filesystem::path& file, int64_t position, const void* data, size_t bytes) = 0;
};
inline Observer* observer = nullptr;

// how the process is about to end. returns the exit code to use.
enum class End { Window, Game, Error };
inline int (*ending)(End, const char* reason) = nullptr;
inline int Ending(End end, const char* reason, int status) noexcept {
    return ending ? ending(end, reason) : status;
}

} // namespace Replay
