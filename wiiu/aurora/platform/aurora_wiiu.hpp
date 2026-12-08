#pragma once
// Aurora's application layer on Wii U, in place of aurora.cpp/window.cpp (SDL3).
//
// The caller owns ProcUI (WHBProc or the runtime's own loop) and calls, from its main thread:
//   initialize() once, then per frame begin_frame(), the GX work, end_frame(); shutdown().

#include <aurora/aurora.h>

#include <cstdint>

namespace aurora::wiiu {

struct Config {
  // EFB render target size; the present scales it to the TV (720p) and the GamePad (480p).
  uint32_t renderWidth = 854;
  uint32_t renderHeight = 480;
  AuroraLogCallback logCallback = nullptr;
  AuroraLogLevel logLevel = LOG_INFO;
};

bool initialize(const Config& config) noexcept;
// False when no frame can be recorded now (the GPU is behind); skip the frame's GX work then.
bool begin_frame() noexcept;
void end_frame() noexcept;
void shutdown() noexcept;

} // namespace aurora::wiiu
