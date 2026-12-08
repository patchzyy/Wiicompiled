// GX2 backend self-test: draws with the WebGPU API and shows the result for a few seconds.
// It pins down what the shaders see of uniform buffers, storage buffers and immediates (byte
// order) and where NDC +y lands, without any game data. Cemu keeps render targets on the
// host GPU, so the CPU cannot read them back; the answer is on screen instead:
//   top half, seven strips (literal, uniform u32, uniform f32, storage u32, immediate, u32
//     division, u32 -> f32 -> u32), with varyings of four kinds: green when all is right, red
//     when not (blue says which varying), the value's top bytes below;
//   bottom half: a white triangle in its top-left corner when NDC +y is up.

#include "selftest.hpp"

#include "gx2_backend.hpp"
#include "gx2_internal.hpp"

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/log.h>

#include <cstdint>
#include <cstring>

namespace {

constexpr const char* Shader = R"(
struct U { a: u32, b: f32, c: u32, d: u32, m: array<mat3x4f, 2> };
@group(0) @binding(0) var<uniform> u: U;
@group(0) @binding(1) var<storage, read> s: array<u32>;
struct Imm { x: u32, sel: u32, z: u32, w: u32 };
var<immediate> imm: Imm;

struct VO {
  @builtin(position) pos: vec4f,
  @location(0) @interpolate(flat) v: u32,
  @location(1) @interpolate(flat) e: u32,
  @location(2) c: vec4f,
  @location(3) t: vec2f,
};

fn value() -> u32 {
  switch imm.sel {
    case 0u: { return 0x11223344u; }
    case 1u: { return u.a; }
    case 2u: { return bitcast<u32>(u.b); }
    case 3u: { return s[1]; }
    case 4u: { return imm.x; }
    case 6u: { return imm.x / 3u; }
    case 7u: { return u32(f32(imm.x >> 8u)); }
    case 8u: { return s[imm.z]; }
    case 9u: { return bitcast<u32>((vec4f(1.0, 2.0, 3.0, 1.0) * u.m[imm.z]).y); }
    case 10u: { return u32(i32(round(f32(imm.z) * 2.5))); }
    default: { return 0u; }
  }
}

// The '^ imm.w' (zero) keeps CafeGLSL from turning this switch of constants into a table,
// which it reads as zeros.
fn expected() -> u32 {
  switch imm.sel {
    case 0u: { return 0x11223344u ^ imm.w; }
    case 1u: { return 0x11223344u ^ imm.w; }
    case 2u: { return 0x3F800000u ^ imm.w; }
    case 3u: { return 0x55667788u ^ imm.w; }
    case 4u: { return 0xAABBCCDDu ^ imm.w; }
    case 6u: { return 0x38E94449u ^ imm.w; }
    case 7u: { return 0x00AABBCCu ^ imm.w; }
    case 8u: { return 0x55667788u ^ imm.w; }
    case 9u: { return 0x40000000u ^ imm.w; }
    case 10u: { return 2u ^ imm.w; }
    default: { return 0u; }
  }
}

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> VO {
  var p = vec2f(-1.0, -1.0);
  if (imm.sel == 5u) {
    p = vec2f(-1.0, 1.0);
    if (vi == 1u) { p = vec2f(0.0, 1.0); }
    if (vi == 2u) { p = vec2f(-1.0, 0.0); }
  } else {
    if (vi == 1u) { p = vec2f(3.0, -1.0); }
    if (vi == 2u) { p = vec2f(-1.0, 3.0); }
  }
  var o: VO;
  o.pos = vec4f(p, 0.5, 1.0);
  o.v = value();
  o.e = expected();
  o.c = vec4f(0.25, 0.5, 0.75, 1.0);
  o.t = vec2f(f32(imm.sel), 2.0);
  return o;
}

@fragment fn fs_main(in: VO) -> @location(0) vec4f {
  if (imm.sel == 5u) { return vec4f(1.0, 1.0, 1.0, 1.0); }
  // Upper part of the strip: green when every varying is right, else red with a bit per
  // wrong varying in blue (1 = v, 2 = e, 4 = c, 8 = t). Below: the top three bytes of v, then
  // of e, as RGB.
  if (in.pos.y < 180.0) {
    var bad = 0u;
    if (in.v != in.e) { bad |= 1u; }
    if (in.e != expected()) { bad |= 2u; }
    if (any(abs(in.c - vec4f(0.25, 0.5, 0.75, 1.0)) > vec4f(0.01))) { bad |= 4u; }
    if (any(abs(in.t - vec2f(f32(imm.sel), 2.0)) > vec2f(0.01))) { bad |= 8u; }
    if (bad == 0u) { return vec4f(0.0, 1.0, 0.0, 1.0); }
    return vec4f(1.0, 0.0, f32(bad) / 16.0, 1.0);
  }
  var w = in.v;
  if (in.pos.y > 270.0) { w = in.e; }
  return vec4f(f32(w >> 24u), f32((w >> 16u) & 0xffu), f32((w >> 8u) & 0xffu), 255.0) / 255.0;
}
)";

} // namespace

bool run_gx2_selftest(uint32_t seconds) {
  wgpu::Device device = mkw::gx2::create_device();
  wgpu::Queue queue = device.GetQueue();

  wgpu::ShaderSourceWGSL wgsl;
  wgsl.code = Shader;
  wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain = &wgsl, .label = "selftest"};
  wgpu::ShaderModule module = device.CreateShaderModule(&moduleDesc);

  const wgpu::BindGroupLayoutEntry layoutEntries[] = {
      {.binding = 0,
       .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
       .buffer = {.type = wgpu::BufferBindingType::Uniform}},
      {.binding = 1,
       .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
       .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage}},
  };
  const wgpu::BindGroupLayoutDescriptor bglDesc{.entryCount = 2, .entries = layoutEntries};
  wgpu::BindGroupLayout bgl = device.CreateBindGroupLayout(&bglDesc);
  const wgpu::PipelineLayoutDescriptor plDesc{.bindGroupLayoutCount = 1, .bindGroupLayouts = &bgl, .immediateSize = 16};
  wgpu::PipelineLayout layout = device.CreatePipelineLayout(&plDesc);

  const wgpu::ColorTargetState target{.format = wgpu::TextureFormat::RGBA8Unorm};
  const wgpu::FragmentState fragment{.module = module, .entryPoint = "fs_main", .targetCount = 1, .targets = &target};
  wgpu::RenderPipelineDescriptor pipelineDesc{};
  pipelineDesc.label = "selftest";
  pipelineDesc.layout = layout;
  pipelineDesc.vertex.module = module;
  pipelineDesc.vertex.entryPoint = "vs_main";
  pipelineDesc.fragment = &fragment;
  wgpu::RenderPipeline pipeline = device.CreateRenderPipeline(&pipelineDesc);
  if (!pipeline.Get()->runnable) {
    WHBLogPrint("SELFTEST FAIL: pipeline did not compile");
    return false;
  }

  const wgpu::BufferDescriptor uniformDesc{.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = 256};
  wgpu::Buffer uniforms = device.CreateBuffer(&uniformDesc);
  const float one = 1.f;
  uint32_t uniformData[28] = {0x11223344u, 0, 0x99u, 0x98u};
  std::memcpy(&uniformData[1], &one, 4);
  // m[1], column 1 = (0, 1, 0, 0): (1, 2, 3, 1) * m[1] has y = 2.
  std::memcpy(&uniformData[4 + 12 + 4 + 1], &one, 4);
  queue.WriteBuffer(uniforms, 0, uniformData, sizeof(uniformData));

  const wgpu::BufferDescriptor storageDesc{.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, .size = 256};
  wgpu::Buffer storage = device.CreateBuffer(&storageDesc);
  const uint32_t storageData[4] = {0x01020304u, 0x55667788u, 0, 0};
  queue.WriteBuffer(storage, 0, storageData, sizeof(storageData));

  const wgpu::BindGroupEntry entries[] = {
      {.binding = 0, .buffer = uniforms, .size = sizeof(uniformData)},
      {.binding = 1, .buffer = storage, .size = 256},
  };
  const wgpu::BindGroupDescriptor bgDesc{.layout = bgl, .entryCount = 2, .entries = entries};
  wgpu::BindGroup group = device.CreateBindGroup(&bgDesc);

  constexpr uint32_t Width = mkw::gx2::TvWidth, Height = mkw::gx2::TvHeight;
  const wgpu::TextureDescriptor texDesc{
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc,
      .size = {Width, Height, 1},
      .format = wgpu::TextureFormat::RGBA8Unorm,
  };
  wgpu::Texture texture = device.CreateTexture(&texDesc);
  wgpu::TextureView view = texture.CreateView();

  const OSTime start = OSGetSystemTime();
  uint32_t frames = 0;
  while (OSGetSystemTime() - start < static_cast<OSTime>(OSSecondsToTicks(seconds))) {
    wgpu::CommandEncoder encoder = device.CreateCommandEncoder();
    const wgpu::RenderPassColorAttachment color{.view = view,
                                                .loadOp = wgpu::LoadOp::Clear,
                                                .storeOp = wgpu::StoreOp::Store,
                                                .clearValue = {0.2, 0.2, 0.2, 1.0}};
    const wgpu::RenderPassDescriptor passDesc{.colorAttachmentCount = 1, .colorAttachments = &color};
    wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&passDesc);
    pass.SetPipeline(pipeline);
    pass.SetBindGroup(0, group, 0, nullptr);
    for (uint32_t sel = 0; sel <= 10; ++sel) {
      if (sel != 5) {
        const uint32_t strip = sel < 5 ? sel : sel - 1;
        const float w = Width / 10.f;
        pass.SetViewport(strip * w + 4.f, 0.f, w - 8.f, Height / 2.f - 4.f, 0.f, 1.f);
      } else {
        pass.SetViewport(0.f, Height / 2.f + 4.f, static_cast<float>(Width), Height / 2.f - 4.f, 0.f, 1.f);
      }
      const uint32_t imm[4] = {0xAABBCCDDu, sel, 1, 0};
      pass.SetImmediates(0, imm, sizeof(imm));
      pass.Draw(3, 1, 0, 0);
    }
    pass.End();
    mkw::gx2::encode_present(encoder, texture);
    wgpu::CommandBuffer commands = encoder.Finish();
    queue.Submit(1, &commands);
    mkw::gx2::wait_idle();
    ++frames;
  }
  const auto stats = mkw::gx2::stats();
  WHBLogPrintf("SELFTEST done: %u frames, %llu draws, %llu skipped", frames, stats.draws, stats.skippedDraws);
  return stats.skippedDraws == 0;
}
