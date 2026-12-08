// What aurora.cpp, window.cpp and thread.cpp provide on desktop, for Wii U: the config
// global, the main thread, thread naming/priorities and a fixed "window" (the TV picture).

#include "platform_wiiu.hpp"

#include "../gx2/gx2_backend.hpp"

#include "internal.hpp"
#include "thread.hpp"
#include "webgpu/gpu.hpp"
#include "window.hpp"

#include <SDL3/SDL_init.h>

#include <coreinit/thread.h>

#include <atomic>
#include <cstring>
#include <mutex>

namespace aurora {
AuroraConfig g_config;
} // namespace aurora

namespace {
std::atomic<OSThread*> g_mainThread{nullptr};
std::atomic<bool> g_forceAspect169{false};
std::atomic<bool> g_frameBufferAspectFit{false};
std::atomic<bool> g_presentSurfaceFill{false};
std::mutex g_aspectMutex;
float g_lockedAspect = 0.f;
} // namespace

namespace aurora::wiiu {
void set_main_thread() noexcept { g_mainThread.store(OSGetCurrentThread(), std::memory_order_release); }
} // namespace aurora::wiiu

extern "C" bool SDL_IsMainThread(void) {
  return OSGetCurrentThread() == g_mainThread.load(std::memory_order_acquire);
}

// --- aurora::thread ----------------------------------------------------------------------

namespace aurora::thread {

void set_current(const Options& options) noexcept {
  OSThread* self = OSGetCurrentThread();
  if (!options.name.empty()) {
    // OSSetThreadName keeps the pointer: the name must outlive the thread.
    OSSetThreadName(self, strdup(options.name.c_str()));
  }
  // Cafe OS: 0 is the highest priority, 16 the default.
  switch (options.priority) {
  case Priority::Low:
    OSSetThreadPriority(self, 20);
    break;
  case Priority::High:
    OSSetThreadPriority(self, 14);
    break;
  case Priority::Normal:
    break;
  }
}

void wait_once(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
               std::chrono::nanoseconds timeout) noexcept {
  cv.wait_for(lock, timeout);
}

} // namespace aurora::thread

// --- aurora::window ----------------------------------------------------------------------
// One fixed output: the GX2 backend scales the frame buffer to the TV and the GamePad.

namespace aurora::window {

SurfaceLock::SurfaceLock() noexcept = default;
SurfaceLock::~SurfaceLock() = default;

AuroraWindowSize get_window_size() {
  const auto& frameBuffer = webgpu::g_frameBuffer;
  const uint32_t fbWidth = frameBuffer.size.width != 0 ? frameBuffer.size.width : mkw::gx2::TvWidth;
  const uint32_t fbHeight = frameBuffer.size.height != 0 ? frameBuffer.size.height : mkw::gx2::TvHeight;
  return AuroraWindowSize{
      .width = mkw::gx2::TvWidth,
      .height = mkw::gx2::TvHeight,
      .fb_width = fbWidth,
      .fb_height = fbHeight,
      .native_fb_width = mkw::gx2::TvWidth,
      .native_fb_height = mkw::gx2::TvHeight,
      .scale = 1.f,
  };
}

bool is_paused() noexcept { return false; }
bool is_presentable() noexcept { return true; }
void set_surface_ready(bool) noexcept {}
void set_title(const char*) {}
void set_fullscreen(bool) {}
bool get_fullscreen() { return true; }
// 59.94 Hz, for both the TV and the GamePad.
uint64_t refresh_period_nanos() noexcept { return 16'683'333; }
void set_window_size(uint32_t, uint32_t) {}
void set_window_position(uint32_t, uint32_t) {}
void center_window() {}
// The render size is fixed at initialisation on Wii U.
void request_frame_buffer_resize() {}
void apply_pending_surface_changes() noexcept {}
void set_frame_buffer_scale(float) {}
void set_frame_buffer_aspect_fit(bool fit) { g_frameBufferAspectFit.store(fit, std::memory_order_relaxed); }
void set_force_aspect_16_9(bool force) { g_forceAspect169.store(force, std::memory_order_relaxed); }
void set_present_surface_fill(bool fill) { g_presentSurfaceFill.store(fill, std::memory_order_relaxed); }

void lock_present_aspect_ratio(int width, int height) {
  std::lock_guard lock{g_aspectMutex};
  g_lockedAspect = height != 0 ? static_cast<float>(width) / static_cast<float>(height) : 0.f;
}

void unlock_present_aspect_ratio() {
  std::lock_guard lock{g_aspectMutex};
  g_lockedAspect = 0.f;
}

bool get_present_aspect_ratio(float& aspect) noexcept {
  std::lock_guard lock{g_aspectMutex};
  if (g_lockedAspect == 0.f) {
    return false;
  }
  aspect = g_lockedAspect;
  return true;
}

void set_background_input(bool) {}

} // namespace aurora::window
