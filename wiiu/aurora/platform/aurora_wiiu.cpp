// Aurora's frame lifecycle on Wii U (see aurora_wiiu.hpp). Mirrors aurora.cpp's
// initialize/begin_frame_gx/end_frame_gx, minus SDL, ImGui, RmlUi and frame interpolation,
// and presents through the GX2 backend instead of a WebGPU surface.

#include "aurora_wiiu.hpp"

#include "../gx2/gx2_backend.hpp"
#include "platform_wiiu.hpp"

#include "gfx/depth_peek.hpp"
#include "gfx/frame.hpp"
#include "gfx/recording.hpp"
#include "gx/fifo.hpp"
#include "gx/gx.hpp"
#include "gx/texture.hpp"
#include "internal.hpp"
#include "webgpu/gpu.hpp"

namespace aurora::wiiu {
namespace {
Module Log("aurora::wiiu");
bool g_initialized = false;
} // namespace

bool initialize(const Config& config) noexcept {
  if (g_initialized) {
    return true;
  }
  g_config = AuroraConfig{};
  g_config.appName = "Wiicompiled";
  g_config.logCallback = config.logCallback;
  g_config.logLevel = config.logLevel;
  g_config.msaa = 1;
  g_config.maxTextureAnisotropy = 1;
  set_main_thread();

  if (!webgpu::initialize_wiiu(config.renderWidth, config.renderHeight)) {
    Log.error("GX2 backend failed to start");
    return false;
  }
  gfx::initialize();
  gx::fifo::init();
  g_initialized = true;
  Log.info("Aurora initialised on GX2, rendering at {}x{}", config.renderWidth, config.renderHeight);
  return true;
}

bool begin_frame() noexcept {
  gx::update();
  if (!gfx::begin_frame()) {
    return false;
  }
  gx::fifo::begin_frame();
  gx::flush_texture_destructions();
  return true;
}

void end_frame() noexcept {
  gx::flush_texture_destructions();
  gx::fifo::drain();
  gx::fifo::end_frame();
  gx::texture::end_frame();
  gfx::finish();

  // A display copy (the XFB) is what reaches the screen; post-copy EFB draws must not leak in.
  // A frame without a display copy shows the last one again, as the VI keeps scanning out the
  // last XFB; presenting the EFB instead flashed half-drawn or cleared frames in between (a
  // strong flicker on screens that copy to the XFB only every other frame). The EFB is shown
  // only until the game makes its first display copy.
  static bool s_hadDisplayCopy = false;
  static uint32_t s_frames = 0, s_repeated = 0;
  wgpu::Texture presentSource = webgpu::present_source().texture;
  gfx::TextureHandle displayCopy;
  if (gx::g_gxState.displayCopyTexture && (gx::g_gxState.displayCopyProduced || s_hadDisplayCopy)) {
    displayCopy = gx::g_gxState.displayCopyTexture;
    presentSource = displayCopy->texture;
    if (!gx::g_gxState.displayCopyProduced) {
      ++s_repeated;
    }
    s_hadDisplayCopy = true;
  }
  gx::g_gxState.displayCopyProduced = false;
  if (++s_frames == 600) {
    if (s_repeated != 0) {
      Log.info("{} of the last {} frames made no display copy; showed the previous one", s_repeated, s_frames);
    }
    s_frames = s_repeated = 0;
  }

  gfx::end_frame([presentSource, displayCopy = std::move(displayCopy)](
                     wgpu::CommandEncoder& encoder, std::vector<gfx::AfterSubmitCallback> afterSubmitCallbacks,
                     const gfx::InterpolationReplay&) {
    if (presentSource) {
      mkw::gx2::encode_present(encoder, presentSource);
    }
    const wgpu::CommandBufferDescriptor descriptor{.label = "Frame command buffer"};
    const auto commands = encoder.Finish(&descriptor);
    webgpu::g_queue.Submit(1, &commands);
    for (auto& callback : afterSubmitCallbacks) {
      if (callback) {
        callback();
      }
    }
    gfx::depth_peek::after_submit();
  });
}

void shutdown() noexcept {
  if (!g_initialized) {
    return;
  }
  gfx::shutdown();
  webgpu::shutdown_wiiu();
  g_initialized = false;
}

} // namespace aurora::wiiu
