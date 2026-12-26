#pragma once

#include <cstdint>
#include <span>
#include <string>

// what the runtime reads from the extracted disc itself; kGame holds what is compiled in.
namespace DiscInfo {

// what to call the game: the title in the disc header, or the game id when that can not be shown.
std::string Title();

std::span<const uint8_t> Tmd();
std::span<const uint8_t> Ticket();
uint64_t TitleId();

// the IOS the disc's TMD asks for, or 36 when the extracted folder has no TMD.
uint32_t IosNumber();

} // namespace DiscInfo
