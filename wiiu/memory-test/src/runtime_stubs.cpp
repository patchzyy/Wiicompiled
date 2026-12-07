// Minimal stand-ins for the runtime pieces memory.cpp links against, so the memory
// system can run on its own. Each one records what reached it; main.cpp checks them.
#include "guest_abi/exec_guard.h"
#include "hle/hollywood_gpio.h"
#include "recomp_mod_loader.h"
#include "system_bridge.h"

#include <cstdint>

uint32_t g_testFifoWrites = 0;

extern "C" {
void GX_HLE_FIFO_WriteFloat(float) { ++g_testFifoWrites; }
void GX_HLE_FIFO_Write32(uint32_t) { ++g_testFifoWrites; }
void GX_HLE_FIFO_Write16(uint16_t) { ++g_testFifoWrites; }
void GX_HLE_FIFO_Write8(uint8_t) { ++g_testFifoWrites; }
void GX_HLE_FIFO_WriteBurst(const uint8_t*, uint32_t) { ++g_testFifoWrites; }
}

bool HollywoodGpio_Read32(uint32_t, uint32_t&) { return false; }
bool HollywoodGpio_Write32(uint32_t, uint32_t) { return false; }

namespace RecompMod {
std::atomic<bool> g_executableWriteGuardEnabled{false};
std::atomic<uint8_t> g_executableWriteGuardPages[kExecutableWriteGuardPageCount]{};
std::atomic<uint8_t> g_executableWriteGuardCoarsePages[kExecutableWriteGuardCoarsePageCount]{};
std::atomic<uint8_t> g_executableWriteGuardMidPages[kExecutableWriteGuardMidPageCount]{};
uint32_t CurrentTranslatedExecutionAddress() noexcept { return g_currentTranslatedExecutionAddress; }
bool HandleExecutableWrite(uint32_t, size_t, uint64_t) { return false; }
} // namespace RecompMod

void SystemBridge::DumpCpuState(const CpuContext*) {}
