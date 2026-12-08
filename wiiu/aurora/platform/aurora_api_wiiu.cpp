// Aurora's application C API (aurora/aurora.h) on Wii U, over the platform layer in
// aurora_wiiu.cpp. The runtime drives Aurora through these calls on every platform.
//
// There is one window (the TV and GamePad pair), no ImGui and no frame interpolation, and
// frames are recorded and submitted on the calling thread, so the window and GX halves of a
// frame collapse into one begin and one end. ProcUI (via WHBProc) is owned here: Cafe OS
// asks the foreground application to yield and to exit through it, and aurora_update turns
// an exit request into AURORA_EXIT like a closed window on the desktop. Present pacing and
// pipeline queries (aurora/gfx.h) come from Aurora's own gfx/presentation.cpp.
#include "aurora_wiiu.hpp"

#include <aurora/aurora.h>
#include <aurora/event.h>

#include <whb/log_cafe.h>
#include <whb/proc.h>

#include <atomic>

namespace {

constexpr uint32_t kRenderWidth = 854;
constexpr uint32_t kRenderHeight = 480;

std::atomic<bool> g_procInitialized{false};
bool g_exitRequested = false;

AuroraWindowSize WindowSize() {
  AuroraWindowSize size{};
  size.width = kRenderWidth;
  size.height = kRenderHeight;
  size.fb_width = kRenderWidth;
  size.fb_height = kRenderHeight;
  size.native_fb_width = kRenderWidth;
  size.native_fb_height = kRenderHeight;
  size.scale = 1.0f;
  return size;
}

} // namespace

extern "C" {

AuroraInfo aurora_initialize(int, char*[], const AuroraConfig* config) {
  if (!g_procInitialized.exchange(true)) {
    WHBProcInit();
    // The GX2 backend reports through WHBLogPrint; without a handler its messages
    // (refused shaders, unsupported formats) would go nowhere.
    WHBLogCafeInit();
  }
  aurora::wiiu::Config wiiuConfig;
  wiiuConfig.renderWidth = kRenderWidth;
  wiiuConfig.renderHeight = kRenderHeight;
  if (config != nullptr) {
    wiiuConfig.logCallback = config->logCallback;
    wiiuConfig.logLevel = config->logLevel;
  }

  AuroraInfo info{};
  info.backend = BACKEND_AUTO;
  info.userPath = config != nullptr ? config->userPath : nullptr;
  info.cachePath = config != nullptr ? config->cachePath : nullptr;
  info.window = nullptr;
  info.windowSize = WindowSize();
  if (aurora::wiiu::initialize(wiiuConfig)) {
    info.initializationStatus = AURORA_INITIALIZATION_SUCCESS;
  } else {
    info.initializationStatus = AURORA_INITIALIZATION_GRAPHICS_UNAVAILABLE;
    info.initializationError = "GX2 could not be initialised";
  }
  return info;
}

void aurora_shutdown() {
  aurora::wiiu::shutdown();
  if (g_procInitialized.exchange(false)) {
    WHBProcShutdown();
  }
}

const AuroraEvent* aurora_update() {
  static AuroraEvent events[2]{};
  size_t count = 0;
  if (!g_exitRequested && !WHBProcIsRunning()) {
    g_exitRequested = true;
    events[count++].type = AURORA_EXIT;
  }
  events[count].type = AURORA_NONE;
  return events;
}

bool aurora_begin_frame_window() { return true; }
bool aurora_begin_frame_gx() { return aurora::wiiu::begin_frame(); }
AuroraImguiFrame* aurora_end_frame_window() { return nullptr; }
void aurora_end_frame_gx(AuroraImguiFrame*) { aurora::wiiu::end_frame(); }
void aurora_release_imgui_frame(AuroraImguiFrame*) {}

bool aurora_begin_frame() { return aurora_begin_frame_gx(); }
void aurora_end_frame() { aurora_end_frame_gx(nullptr); }

void aurora_set_log_level(AuroraLogLevel) {}
void aurora_set_pause_on_focus_lost(bool) {}
void aurora_set_background_input(bool) {}
void aurora_set_display_mode(AuroraDisplayMode) {}
AuroraDisplayMode aurora_get_display_mode() { return AURORA_DISPLAY_MODE_EXCLUSIVE; }
double aurora_get_display_refresh_rate() { return 59.94; }

SDL_Window* aurora_get_window() { return nullptr; }
AuroraWindowSize aurora_get_window_size() { return WindowSize(); }
AuroraBackend aurora_get_backend() { return BACKEND_AUTO; }
const AuroraBackend* aurora_get_available_backends(size_t* count) {
  static constexpr AuroraBackend kBackends[] = {BACKEND_AUTO};
  if (count != nullptr) {
    *count = 1;
  }
  return kBackends;
}

} // extern "C"
