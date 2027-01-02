#pragma once

#include <atomic>
#include <cstdint>

namespace Netplay {

// a failed guest read may be inside a page trap. end the session at the next safe boundary.
inline std::atomic<bool> invalidFrame{false};

// one launcher-owned session per process, established before guest startup
enum class Startup { Failed, Closed, Ready };
Startup Initialize();
bool Active() noexcept;
unsigned LocalSlot() noexcept;
uint64_t Frame() noexcept;
void Synchronize();

// stops the game with a message for the player. the others see this player leave.
[[noreturn]] void EndSession(const char* reason);

} // namespace Netplay
