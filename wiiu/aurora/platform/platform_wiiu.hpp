#pragma once
// Internal to the Wii U platform layer (wiiu/aurora/platform).

#include <cstdint>

namespace aurora::wiiu {
// Records the calling thread as the main thread (SDL_IsMainThread).
void set_main_thread() noexcept;
} // namespace aurora::wiiu

namespace aurora::webgpu {
// Starts the GX2 backend and creates the frame buffers at the given render size.
bool initialize_wiiu(uint32_t renderWidth, uint32_t renderHeight);
void shutdown_wiiu();
} // namespace aurora::webgpu
