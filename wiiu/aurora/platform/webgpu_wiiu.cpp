// aurora::webgpu on Wii U: the globals of webgpu/gpu.cpp and the part of its API the GX
// and gfx layers use, over the GX2 backend instead of Dawn and a window surface.

#include "platform_wiiu.hpp"

#include "../gx2/gx2_backend.hpp"

#include "internal.hpp"
#include "webgpu/gpu.hpp"
#include "webgpu/gpu_prof.hpp"

namespace aurora::webgpu {
namespace {
Module Log("aurora::gpu");

TextureWithSampler create_texture(uint32_t width, uint32_t height, wgpu::TextureFormat format,
                                  wgpu::TextureUsage usage, const char* label) {
  const wgpu::Extent3D size{width, height, 1};
  const wgpu::TextureDescriptor textureDescriptor{
      .label = label,
      .usage = usage,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = format,
  };
  auto texture = g_device.CreateTexture(&textureDescriptor);
  const wgpu::TextureViewDescriptor viewDescriptor{.dimension = wgpu::TextureViewDimension::e2D};
  auto view = texture.CreateView(&viewDescriptor);
  constexpr wgpu::SamplerDescriptor samplerDescriptor{
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
  };
  auto sampler = g_device.CreateSampler(&samplerDescriptor);
  return {
      .texture = std::move(texture),
      .view = std::move(view),
      .size = size,
      .format = format,
      .sampler = std::move(sampler),
  };
}
} // namespace

wgpu::Device g_device;
wgpu::Queue g_queue;
wgpu::Surface g_surface;
wgpu::BackendType g_backendType = wgpu::BackendType::GX2;
GraphicsConfig g_graphicsConfig;
TextureWithSampler g_frameBuffer;
TextureWithSampler g_frameBufferResolved;
TextureWithSampler g_depthBuffer;
TextureWithSampler g_normalBuffer;
wgpu::RenderPipeline g_CopyPipeline;
wgpu::RenderPipeline g_CopyDimmedPipeline;
wgpu::RenderPipeline g_CopyPremultipliedAlphaPipeline;
wgpu::BindGroup g_CopyBindGroup;
wgpu::Instance g_instance;
wgpu::AdapterInfo g_adapterInfo;
// Core features need storage buffers in vertex shaders, which Latte does not have.
bool g_hasCoreFeatures = false;
// Latte samples BC1 natively: CMPR textures are repacked to it (see compat/cmpr_bc1.hpp).
// Channel swizzles exist on GX2 but are not wired up yet; dual-source blending does not exist.
bool g_bcTexturesSupported = true;
bool g_astcTexturesSupported = false;
bool g_textureComponentSwizzleSupported = false;
bool g_dualSourceBlendingSupported = false;

bool initialize_wiiu(uint32_t renderWidth, uint32_t renderHeight) {
  g_device = mkw::gx2::create_device();
  if (!g_device) {
    return false;
  }
  g_instance = mkw::gx2::create_instance();
  g_queue = g_device.GetQueue();
  g_device.GetAdapterInfo(&g_adapterInfo);
  g_graphicsConfig = GraphicsConfig{
      .surfaceConfiguration =
          wgpu::SurfaceConfiguration{
              .format = wgpu::TextureFormat::RGBA8Unorm,
              .usage = wgpu::TextureUsage::RenderAttachment,
              .width = mkw::gx2::TvWidth,
              .height = mkw::gx2::TvHeight,
              .presentMode = wgpu::PresentMode::Fifo,
          },
      .depthFormat = wgpu::TextureFormat::Depth32Float,
      .msaaSamples = 1,
      .textureAnisotropy = g_config.maxTextureAnisotropy,
  };
  constexpr auto colorUsage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding |
                              wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst;
  g_frameBuffer = create_texture(renderWidth, renderHeight, wgpu::TextureFormat::RGBA8Unorm, colorUsage, "EFB");
  g_frameBufferResolved = g_frameBuffer; // single-sampled: nothing to resolve
  g_depthBuffer = create_texture(renderWidth, renderHeight, g_graphicsConfig.depthFormat,
                                 wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
                                 "EFB depth");
  if (!g_frameBuffer.texture || !g_depthBuffer.texture) {
    Log.error("Cannot create the {}x{} frame buffers", renderWidth, renderHeight);
    return false;
  }
  Log.info("GX2 device ready: {}", std::string_view(g_adapterInfo.description));
  return true;
}

void shutdown_wiiu() {
  g_frameBuffer = {};
  g_frameBufferResolved = {};
  g_depthBuffer = {};
  g_normalBuffer = {};
  g_queue = {};
  g_instance = {};
  g_device = {};
  mkw::gx2::shutdown();
}

const TextureWithSampler& present_source() noexcept { return g_frameBuffer; }

// The normal buffer needs core features (see g_hasCoreFeatures).
bool enable_normal_buffer() { return false; }

} // namespace aurora::webgpu

// GPU timestamp profiling: Latte has no timestamp queries Aurora could read.
namespace aurora::webgpu::gpu_prof {
void initialize() {}
void shutdown() {}
void frame_begin(const wgpu::CommandEncoder&) {}
void frame_end(const wgpu::CommandEncoder&) {}
void after_submit() {}
const wgpu::PassTimestampWrites* pass_writes(std::string_view) { return nullptr; }
Zone::Zone(const wgpu::CommandEncoder&, std::string_view) {}
Zone::~Zone() = default;
} // namespace aurora::webgpu::gpu_prof
