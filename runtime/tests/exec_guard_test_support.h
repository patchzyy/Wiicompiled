#pragma once

#include "recomp_mod_loader.h"

#include <stdexcept>

// these tests run without a mod or any registered executable ranges.
namespace RecompMod {
std::atomic<bool> g_executableWriteGuardEnabled{false};
std::atomic<uint8_t> g_executableWriteGuardPages[kExecutableWriteGuardPageCount]{};
std::atomic<uint8_t> g_executableWriteGuardCoarsePages[kExecutableWriteGuardCoarsePageCount]{};
std::atomic<uint8_t> g_executableWriteGuardMidPages[kExecutableWriteGuardMidPageCount]{};
void CompareExecutableRange(uint32_t, size_t) { throw std::runtime_error("unexpected guarded write"); }
void ValidateAllExecutableCode() { throw std::runtime_error("unexpected code validation"); }
} // namespace RecompMod
