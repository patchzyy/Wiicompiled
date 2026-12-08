// Command recording (encoders, queue) and execution on the GX2 thread.
// See gx2_internal.hpp for the model.

#include "gx2_backend.hpp"
#include "gx2_internal.hpp"

#include <coreinit/cache.h>
#include <gx2/clear.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/state.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_set>

using namespace mkw::gx2;

WGPURenderPassEncoderImpl::~WGPURenderPassEncoderImpl() { wgpuCommandEncoderRelease(encoder); }
WGPUComputePassEncoderImpl::~WGPUComputePassEncoderImpl() { wgpuCommandEncoderRelease(encoder); }

namespace {

// Queue::WriteBuffer/WriteTexture calls since the last submit; they run first in the next one.
std::mutex g_pendingMutex;
CommandList g_pendingWrites;

void push(WGPURenderPassEncoderImpl* pass, Command command) { pass->encoder->commands.push_back(std::move(command)); }

// --- Execution state (GX2 thread only) ---------------------------------------------------

struct PassState {
  bool active = false;
  std::vector<wgpu::TextureView> colors;
  std::vector<wgpu::TextureView> resolveTargets;
  wgpu::TextureView depth;
  WGPURenderPipelineImpl* pipeline = nullptr;
};
PassState g_pass;
// GPU commands written since the last GX2Flush.
bool g_gpuDirty = false;

uint32_t mip_extent(uint32_t extent, uint32_t level) { return std::max(1u, extent >> level); }

// Before the CPU writes memory the GPU may still read: flush what is queued and wait for it.
void before_cpu_write() {
  if (g_gpuDirty) {
    GX2Flush();
    g_gpuDirty = false;
  }
  const OSTime submitted = GX2GetLastSubmittedTimeStamp();
  if (GX2GetRetiredTimeStamp() < submitted) {
    GX2WaitTimeStamp(submitted);
  }
}

void after_cpu_buffer_write(void* ptr, uint64_t size) {
  GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER |
                                               GX2_INVALIDATE_MODE_UNIFORM_BLOCK),
                ptr, static_cast<uint32_t>(size));
}

bool buffer_needs_sync(const WGPUBufferImpl& buffer) {
  using U = wgpu::BufferUsage;
  return (buffer.usage & (U::Vertex | U::Index | U::Uniform | U::Storage | U::Indirect)) != U::None;
}

void write_buffer(WGPUBufferImpl& dst, uint64_t offset, const void* data, uint64_t size) {
  if (offset + size > dst.size) {
    log("gx2: buffer write out of range ('%s', %llu + %llu > %llu)", dst.label.c_str(),
        static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size),
        static_cast<unsigned long long>(dst.size));
    return;
  }
  if (buffer_needs_sync(dst)) {
    before_cpu_write();
  }
  std::memcpy(dst.data + offset, data, size);
  after_cpu_buffer_write(dst.data + offset, size);
}

uint8_t* level_base(const GX2Surface& surface, uint32_t level) {
  auto* image = static_cast<uint8_t*>(surface.image);
  auto* mipmaps = static_cast<uint8_t*>(surface.mipmaps);
  if (level == 0) {
    return image;
  }
  if (level == 1) {
    return mipmaps;
  }
  return mipmaps + surface.mipLevelOffset[level - 1];
}

// Uploads tightly described texel rows into a linear texture (see CreateTexture).
void write_texture(const wgpu::TexelCopyTextureInfo& dst, const uint8_t* data, const wgpu::TexelCopyBufferLayout& layout,
                   const wgpu::Extent3D& size) {
  auto* texture = dst.texture.Get();
  if (texture == nullptr) {
    return;
  }
  const auto& surface = texture->surface;
  if (surface.tileMode != GX2_TILE_MODE_LINEAR_ALIGNED) {
    log_unimplemented("texture upload into a tiled (render target) texture");
    return;
  }
  if (dst.mipLevel != 0 || dst.origin.z != 0 || size.depthOrArrayLayers != 1) {
    log_unimplemented("texture upload into a mip level above 0 or an array layer");
    return;
  }
  const auto& info = texture->info;
  const uint32_t blockRows = (size.height + info.blockSize - 1) / info.blockSize;
  const uint32_t rowBytes = (size.width + info.blockSize - 1) / info.blockSize * info.blockBytes;
  const uint32_t srcStride = layout.bytesPerRow == WGPU_COPY_STRIDE_UNDEFINED ? rowBytes : layout.bytesPerRow;
  const uint32_t dstStride = surface.pitch * info.blockBytes; // pitch counts elements (blocks)
  uint8_t* base = level_base(surface, 0) + (dst.origin.y / info.blockSize) * dstStride +
                  (dst.origin.x / info.blockSize) * info.blockBytes;
  before_cpu_write();
  const uint8_t* src = data + layout.offset;
  for (uint32_t row = 0; row < blockRows; ++row) {
    std::memcpy(base + row * dstStride, src + row * srcStride, rowBytes);
  }
  const uint32_t touched = (blockRows - 1) * dstStride + rowBytes;
  GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, base, touched);
}

void begin_render_pass(const cmd::BeginRenderPass& command) {
  g_pass = {};
  g_pass.active = true;
  uint32_t width = 0, height = 0;
  bool cleared = false;
  for (const auto& color : command.colors) {
    auto* view = color.view.Get();
    if (view == nullptr || !view->hasColor) {
      log_unimplemented("render pass colour attachment that is not a GX2 colour buffer");
      continue;
    }
    if (color.loadOp == wgpu::LoadOp::Clear) {
      GX2ClearColor(&view->color, static_cast<float>(color.clear.r), static_cast<float>(color.clear.g),
                    static_cast<float>(color.clear.b), static_cast<float>(color.clear.a));
      cleared = true;
    }
    width = mip_extent(view->texture.Get()->desc.size.width, view->baseMipLevel);
    height = mip_extent(view->texture.Get()->desc.size.height, view->baseMipLevel);
    g_pass.colors.push_back(color.view);
    g_pass.resolveTargets.push_back(color.resolveTarget);
  }
  if (auto* view = command.depthView.Get()) {
    if (!view->hasDepth) {
      log_unimplemented("render pass depth attachment that is not a GX2 depth buffer");
    } else {
      uint32_t flags = 0;
      if (command.depthLoadOp == wgpu::LoadOp::Clear) {
        flags |= GX2_CLEAR_FLAGS_DEPTH;
      }
      if (command.stencilLoadOp == wgpu::LoadOp::Clear && view->texture.Get()->info.stencil) {
        flags |= GX2_CLEAR_FLAGS_STENCIL;
      }
      if (flags != 0) {
        GX2ClearDepthStencilEx(&view->depth, command.depthClear, static_cast<uint8_t>(command.stencilClear),
                               static_cast<GX2ClearFlags>(flags));
        cleared = true;
      }
      if (width == 0) {
        width = mip_extent(view->texture.Get()->desc.size.width, view->baseMipLevel);
        height = mip_extent(view->texture.Get()->desc.size.height, view->baseMipLevel);
      }
      g_pass.depth = command.depthView;
    }
  }
  if (cleared) {
    // GX2's clears draw with their own state.
    restore_context_state();
  }
  for (size_t i = 0; i < g_pass.colors.size(); ++i) {
    GX2SetColorBuffer(&g_pass.colors[i].Get()->color, static_cast<GX2RenderTarget>(GX2_RENDER_TARGET_0 + i));
  }
  if (g_pass.depth) {
    GX2SetDepthBuffer(&g_pass.depth.Get()->depth);
  }
  if (width != 0) {
    GX2SetViewport(0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f);
    GX2SetScissor(0, 0, width, height);
  }
  g_gpuDirty = true;
  g_counters.renderPasses.fetch_add(1, std::memory_order_relaxed);
}

void copy_surface(const WGPUTextureImpl& src, uint32_t srcLevel, const wgpu::Origin3D& srcOrigin,
                  WGPUTextureImpl& dst, uint32_t dstLevel, const wgpu::Origin3D& dstOrigin,
                  const wgpu::Extent3D& size) {
  for (uint32_t layer = 0; layer < size.depthOrArrayLayers; ++layer) {
    GX2Rect rect{static_cast<int32_t>(srcOrigin.x), static_cast<int32_t>(srcOrigin.y),
                 static_cast<int32_t>(srcOrigin.x + size.width), static_cast<int32_t>(srcOrigin.y + size.height)};
    GX2Point point{static_cast<int32_t>(dstOrigin.x), static_cast<int32_t>(dstOrigin.y)};
    GX2CopySurfaceEx(&src.surface, srcLevel, srcOrigin.z + layer, &dst.surface, dstLevel, dstOrigin.z + layer, 1,
                     &rect, &point);
  }
  g_gpuDirty = true;
}

void end_render_pass() {
  for (size_t i = 0; i < g_pass.colors.size(); ++i) {
    auto* view = g_pass.colors[i].Get();
    const auto& surface = view->texture.Get()->surface;
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, surface.image, surface.imageSize);
    if (auto* resolve = g_pass.resolveTargets[i].Get()) {
      const auto& texture = *view->texture.Get();
      const wgpu::Extent3D size{mip_extent(texture.desc.size.width, view->baseMipLevel),
                                mip_extent(texture.desc.size.height, view->baseMipLevel), 1};
      copy_surface(texture, view->baseMipLevel, {0, 0, view->baseArrayLayer}, *resolve->texture.Get(),
                   resolve->baseMipLevel, {0, 0, resolve->baseArrayLayer}, size);
    }
  }
  if (g_pass.depth) {
    const auto& surface = g_pass.depth.Get()->texture.Get()->surface;
    GX2Invalidate(GX2_INVALIDATE_MODE_DEPTH_BUFFER, surface.image, surface.imageSize);
  }
  g_pass = {};
}

struct Executor {
  void operator()(const cmd::BeginRenderPass& c) const { begin_render_pass(c); }
  void operator()(const cmd::EndRenderPass&) const { end_render_pass(); }
  void operator()(const cmd::SetPipeline& c) const { g_pass.pipeline = c.pipeline.Get(); }
  void operator()(const cmd::SetBindGroup&) const {}
  void operator()(const cmd::SetVertexBuffer&) const {}
  void operator()(const cmd::SetIndexBuffer&) const {}
  void operator()(const cmd::SetViewport& c) const {
    GX2SetViewport(c.x, c.y, c.width, c.height, c.minDepth, c.maxDepth);
  }
  void operator()(const cmd::SetScissor& c) const { GX2SetScissor(c.x, c.y, c.width, c.height); }
  void operator()(const cmd::SetBlendConstant& c) const {
    GX2SetBlendConstantColor(static_cast<float>(c.color.r), static_cast<float>(c.color.g),
                             static_cast<float>(c.color.b), static_cast<float>(c.color.a));
  }
  void operator()(const cmd::SetStencilReference&) const {}
  void operator()(const cmd::Draw&) const { draw(); }
  void operator()(const cmd::DrawIndexed&) const { draw(); }
  void operator()(const cmd::Dispatch&) const { log_unimplemented("compute dispatch"); }
  void operator()(const cmd::CopyBufferToBuffer& c) const {
    auto* src = c.src.Get();
    auto* dst = c.dst.Get();
    if (src == nullptr || dst == nullptr || c.srcOffset + c.size > src->size) {
      return;
    }
    write_buffer(*dst, c.dstOffset, src->data + c.srcOffset, c.size);
  }
  void operator()(const cmd::WriteBuffer& c) const {
    if (auto* dst = c.dst.Get()) {
      write_buffer(*dst, c.offset, c.data.data(), c.data.size());
    }
  }
  void operator()(const cmd::CopyBufferToTexture& c) const {
    if (auto* src = c.src.buffer.Get()) {
      write_texture(c.dst, src->data, c.src.layout, c.size);
    }
  }
  void operator()(const cmd::WriteTexture& c) const { write_texture(c.dst, c.data.data(), c.layout, c.size); }
  void operator()(const cmd::CopyTextureToBuffer&) const { log_unimplemented("texture to buffer copy (readback)"); }
  void operator()(const cmd::CopyTextureToTexture& c) const {
    auto* src = c.src.texture.Get();
    auto* dst = c.dst.texture.Get();
    if (src == nullptr || dst == nullptr) {
      return;
    }
    if (src->info.surface != dst->info.surface) {
      log_unimplemented("texture copy between different formats");
      return;
    }
    copy_surface(*src, c.src.mipLevel, c.src.origin, *dst, c.dst.mipLevel, c.dst.origin, c.size);
  }
  void operator()(const cmd::ClearBuffer& c) const {
    auto* buffer = c.buffer.Get();
    if (buffer == nullptr) {
      return;
    }
    const uint64_t size = c.size == WGPU_WHOLE_SIZE ? buffer->size - c.offset : c.size;
    if (buffer_needs_sync(*buffer)) {
      before_cpu_write();
    }
    std::memset(buffer->data + c.offset, 0, size);
    after_cpu_buffer_write(buffer->data + c.offset, size);
  }
  void operator()(const cmd::Present& c) const {
    if (auto* texture = c.source.Get()) {
      present_texture(*texture);
      g_gpuDirty = true;
    }
  }

  static void draw() {
    g_counters.draws.fetch_add(1, std::memory_order_relaxed);
    if (g_pass.pipeline == nullptr || !g_pass.pipeline->runnable) {
      g_counters.skippedDraws.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    // GX2 draws arrive with the shader generator (CafeGLSL) in the next step.
  }
};

// Marks every buffer a submitted list copies from or to, for MapAsync.
void mark_buffers(const std::vector<CommandList>& lists, uint64_t serial) {
  const auto mark = [serial](const wgpu::Buffer& buffer) {
    if (auto* impl = buffer.Get()) {
      impl->lastSubmit.store(serial, std::memory_order_release);
    }
  };
  for (const auto& list : lists) {
    for (const auto& command : list) {
      if (const auto* c = std::get_if<cmd::CopyBufferToBuffer>(&command)) {
        mark(c->src);
        mark(c->dst);
      } else if (const auto* c = std::get_if<cmd::WriteBuffer>(&command)) {
        mark(c->dst);
      } else if (const auto* c = std::get_if<cmd::CopyBufferToTexture>(&command)) {
        mark(c->src.buffer);
      } else if (const auto* c = std::get_if<cmd::CopyTextureToBuffer>(&command)) {
        mark(c->dst.buffer);
      } else if (const auto* c = std::get_if<cmd::ClearBuffer>(&command)) {
        mark(c->buffer);
      }
    }
  }
}

uint64_t submit_with_pending(std::vector<CommandList> lists) {
  {
    std::lock_guard lock{g_pendingMutex};
    if (!g_pendingWrites.empty()) {
      lists.insert(lists.begin(), std::move(g_pendingWrites));
      g_pendingWrites = {};
    }
  }
  return submit(std::move(lists), [](uint64_t serial, const std::vector<CommandList>& submitted) {
    mark_buffers(submitted, serial);
  });
}

} // namespace

namespace mkw::gx2 {

void execute(const CommandList& list) {
  for (const auto& command : list) {
    std::visit(Executor{}, static_cast<const Command::variant&>(command));
  }
  if (g_pass.active) {
    log("gx2: command list ended inside a render pass");
    end_render_pass();
  }
  g_gpuDirty = false; // the caller flushes
}

void encode_present(const wgpu::CommandEncoder& encoder, const wgpu::Texture& source) {
  encoder.Get()->commands.push_back(cmd::Present{source});
}

} // namespace mkw::gx2

namespace wgpu {

// --- Device / CommandEncoder -------------------------------------------------------------

CommandEncoder Device::CreateCommandEncoder(CommandEncoderDescriptor const*) const {
  return CommandEncoder::Acquire(new WGPUCommandEncoderImpl);
}

RenderPassEncoder CommandEncoder::BeginRenderPass(RenderPassDescriptor const* descriptor) const {
  cmd::BeginRenderPass begin;
  for (size_t i = 0; i < descriptor->colorAttachmentCount; ++i) {
    const auto& attachment = descriptor->colorAttachments[i];
    begin.colors.push_back({attachment.view, attachment.resolveTarget, attachment.loadOp, attachment.clearValue});
  }
  if (const auto* depth = descriptor->depthStencilAttachment) {
    begin.depthView = depth->view;
    begin.depthLoadOp = depth->depthLoadOp;
    begin.depthClear = depth->depthClearValue;
    begin.stencilLoadOp = depth->stencilLoadOp;
    begin.stencilClear = depth->stencilClearValue;
  }
  mHandle->commands.push_back(std::move(begin));
  auto* pass = new WGPURenderPassEncoderImpl;
  wgpuCommandEncoderAddRef(mHandle);
  pass->encoder = mHandle;
  return RenderPassEncoder::Acquire(pass);
}

ComputePassEncoder CommandEncoder::BeginComputePass(ComputePassDescriptor const*) const {
  auto* pass = new WGPUComputePassEncoderImpl;
  wgpuCommandEncoderAddRef(mHandle);
  pass->encoder = mHandle;
  return ComputePassEncoder::Acquire(pass);
}

void CommandEncoder::CopyBufferToBuffer(Buffer const& source, uint64_t sourceOffset, Buffer const& destination,
                                        uint64_t destinationOffset, uint64_t size) const {
  if (size == WGPU_WHOLE_SIZE) {
    size = source.GetSize() - sourceOffset;
  }
  mHandle->commands.push_back(cmd::CopyBufferToBuffer{source, sourceOffset, destination, destinationOffset, size});
}

void CommandEncoder::CopyBufferToTexture(TexelCopyBufferInfo const* source, TexelCopyTextureInfo const* destination,
                                         Extent3D const* copySize) const {
  mHandle->commands.push_back(cmd::CopyBufferToTexture{*source, *destination, *copySize});
}

void CommandEncoder::CopyTextureToBuffer(TexelCopyTextureInfo const* source, TexelCopyBufferInfo const* destination,
                                         Extent3D const* copySize) const {
  mHandle->commands.push_back(cmd::CopyTextureToBuffer{*source, *destination, *copySize});
}

void CommandEncoder::CopyTextureToTexture(TexelCopyTextureInfo const* source, TexelCopyTextureInfo const* destination,
                                          Extent3D const* copySize) const {
  mHandle->commands.push_back(cmd::CopyTextureToTexture{*source, *destination, *copySize});
}

void CommandEncoder::ClearBuffer(Buffer const& buffer, uint64_t offset, uint64_t size) const {
  mHandle->commands.push_back(cmd::ClearBuffer{buffer, offset, size});
}

void CommandEncoder::ResolveQuerySet(QuerySet const&, uint32_t, uint32_t, Buffer const&, uint64_t) const {}
void CommandEncoder::WriteTimestamp(QuerySet const&, uint32_t) const {}
void CommandEncoder::PushDebugGroup(StringView) const {}
void CommandEncoder::PopDebugGroup() const {}
void CommandEncoder::InsertDebugMarker(StringView) const {}

CommandBuffer CommandEncoder::Finish(CommandBufferDescriptor const*) const {
  auto* buffer = new WGPUCommandBufferImpl;
  buffer->commands = std::move(mHandle->commands);
  mHandle->commands = {};
  mHandle->finished = true;
  return CommandBuffer::Acquire(buffer);
}

// --- RenderPassEncoder -------------------------------------------------------------------

void RenderPassEncoder::SetPipeline(RenderPipeline const& pipeline) const { push(mHandle, cmd::SetPipeline{pipeline}); }

void RenderPassEncoder::SetBindGroup(uint32_t groupIndex, BindGroup const& group, size_t dynamicOffsetCount,
                                     uint32_t const* dynamicOffsets) const {
  push(mHandle, cmd::SetBindGroup{groupIndex, group,
                                  std::vector<uint32_t>(dynamicOffsets, dynamicOffsets + dynamicOffsetCount)});
}

void RenderPassEncoder::SetVertexBuffer(uint32_t slot, Buffer const& buffer, uint64_t offset, uint64_t size) const {
  push(mHandle, cmd::SetVertexBuffer{slot, buffer, offset, size});
}

void RenderPassEncoder::SetIndexBuffer(Buffer const& buffer, IndexFormat format, uint64_t offset,
                                       uint64_t size) const {
  push(mHandle, cmd::SetIndexBuffer{buffer, format, offset, size});
}

void RenderPassEncoder::SetViewport(float x, float y, float width, float height, float minDepth,
                                    float maxDepth) const {
  push(mHandle, cmd::SetViewport{x, y, width, height, minDepth, maxDepth});
}

void RenderPassEncoder::SetScissorRect(uint32_t x, uint32_t y, uint32_t width, uint32_t height) const {
  push(mHandle, cmd::SetScissor{x, y, width, height});
}

void RenderPassEncoder::SetBlendConstant(Color const* color) const { push(mHandle, cmd::SetBlendConstant{*color}); }

void RenderPassEncoder::SetStencilReference(uint32_t reference) const {
  push(mHandle, cmd::SetStencilReference{reference});
}

void RenderPassEncoder::SetImmediates(uint32_t, void const*, size_t) const {
  log_unimplemented("RenderPassEncoder::SetImmediates");
}

void RenderPassEncoder::Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                             uint32_t firstInstance) const {
  push(mHandle, cmd::Draw{vertexCount, instanceCount, firstVertex, firstInstance});
}

void RenderPassEncoder::DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
                                    int32_t baseVertex, uint32_t firstInstance) const {
  push(mHandle, cmd::DrawIndexed{indexCount, instanceCount, firstIndex, baseVertex, firstInstance});
}

void RenderPassEncoder::PushDebugGroup(StringView) const {}
void RenderPassEncoder::PopDebugGroup() const {}
void RenderPassEncoder::InsertDebugMarker(StringView) const {}
void RenderPassEncoder::WriteTimestamp(QuerySet const&, uint32_t) const {}
void RenderPassEncoder::End() const { push(mHandle, cmd::EndRenderPass{}); }

// --- ComputePassEncoder ------------------------------------------------------------------

void ComputePassEncoder::SetPipeline(ComputePipeline const&) const {}
void ComputePassEncoder::SetBindGroup(uint32_t, BindGroup const&, size_t, uint32_t const*) const {}
void ComputePassEncoder::SetImmediates(uint32_t, void const*, size_t) const {}
void ComputePassEncoder::DispatchWorkgroups(uint32_t x, uint32_t y, uint32_t z) const {
  mHandle->encoder->commands.push_back(cmd::Dispatch{x, y, z});
}
void ComputePassEncoder::PushDebugGroup(StringView) const {}
void ComputePassEncoder::PopDebugGroup() const {}
void ComputePassEncoder::InsertDebugMarker(StringView) const {}
void ComputePassEncoder::End() const {}

// --- Queue -------------------------------------------------------------------------------

void Queue::Submit(size_t commandCount, CommandBuffer const* commands) const {
  std::vector<CommandList> lists;
  lists.reserve(commandCount);
  for (size_t i = 0; i < commandCount; ++i) {
    if (auto* buffer = commands[i].Get()) {
      lists.push_back(std::move(buffer->commands));
      buffer->commands = {};
    }
  }
  submit_with_pending(std::move(lists));
}

void Queue::WriteBuffer(Buffer const& buffer, uint64_t bufferOffset, void const* data, size_t size) const {
  const auto* bytes = static_cast<const uint8_t*>(data);
  std::lock_guard lock{g_pendingMutex};
  g_pendingWrites.push_back(cmd::WriteBuffer{buffer, bufferOffset, std::vector<uint8_t>(bytes, bytes + size)});
}

void Queue::WriteTexture(TexelCopyTextureInfo const* destination, void const* data, size_t dataSize,
                         TexelCopyBufferLayout const* dataLayout, Extent3D const* writeSize) const {
  const auto* bytes = static_cast<const uint8_t*>(data);
  std::lock_guard lock{g_pendingMutex};
  g_pendingWrites.push_back(
      cmd::WriteTexture{*destination, *dataLayout, *writeSize, std::vector<uint8_t>(bytes, bytes + dataSize)});
}

Future Queue::OnSubmittedWorkDoneImpl(CallbackMode, QueueWorkDoneCallback callback) const {
  bool pending;
  {
    std::lock_guard lock{g_pendingMutex};
    pending = !g_pendingWrites.empty();
  }
  if (pending) {
    submit_with_pending({});
  }
  mkw::gx2::when_complete(last_submit_serial(),
                          [callback = std::move(callback)] { callback(QueueWorkDoneStatus::Success, StringView{}); });
  return {};
}

} // namespace wgpu

extern "C" void wgpuRenderPassEncoderSetBindGroup(WGPURenderPassEncoder encoder, uint32_t groupIndex,
                                                  WGPUBindGroup group, size_t dynamicOffsetCount,
                                                  uint32_t const* dynamicOffsets) {
  push(encoder, cmd::SetBindGroup{groupIndex, wgpu::BindGroup(group),
                                  std::vector<uint32_t>(dynamicOffsets, dynamicOffsets + dynamicOffsetCount)});
}
