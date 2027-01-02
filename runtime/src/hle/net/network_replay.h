#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

// keeps what the network answered, or answers from such a recording without opening a socket.
namespace NetworkReplay {

void Record(const std::filesystem::path& file);
// exact wants every call in the recorded order.
void Play(const std::filesystem::path& file, bool exact);
// saves what was recorded so far.
void Flush();
// what an exact playback should have asked for by this frame but didn't.
std::optional<std::string> Missed(uint64_t frame);

} // namespace NetworkReplay
