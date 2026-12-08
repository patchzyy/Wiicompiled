#pragma once
// Public side of the GX2 backend: what the Wii U platform layer calls besides WebGPU.

#include <webgpu/webgpu_cpp.h>

#include <cstdint>

namespace mkw::gx2 {

inline constexpr uint32_t TvWidth = 1280;
inline constexpr uint32_t TvHeight = 720;
inline constexpr uint32_t DrcWidth = 854;
inline constexpr uint32_t DrcHeight = 480;

// Starts the GX2 thread (GX2Init, scan buffers) and returns the device. Call once, from the
// main thread, after ProcUI is initialised.
wgpu::Device create_device();
wgpu::Instance create_instance();
// Registers the ProcUI acquire/release callbacks that park GX2 while HOME menu is open.
void register_procui_callbacks();
// Waits for the GPU, stops the GX2 thread and shuts GX2 down.
void shutdown();

// Records a present of `source` (a colour texture with RenderAttachment usage): it is
// scaled to the TV and the GamePad and the scan buffers are swapped, at vsync.
void encode_present(const wgpu::CommandEncoder& encoder, const wgpu::Texture& source);

struct Stats {
  uint64_t submits = 0;
  uint64_t presents = 0;
  uint64_t renderPasses = 0;
  uint64_t draws = 0;
  uint64_t skippedDraws = 0; // pipeline without GX2 shaders yet
};
Stats stats() noexcept;

} // namespace mkw::gx2
