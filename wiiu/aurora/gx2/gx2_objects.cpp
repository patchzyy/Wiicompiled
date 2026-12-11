// WebGPU objects on GX2: reference counting, the device's Create* calls, buffers, textures,
// views and samplers. See gx2_internal.hpp for the model.

#include "gx2_internal.hpp"

#include <coreinit/cache.h>
#include <gx2/enum.h>
#include <gx2/mem.h>
#include <gx2/utils.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace mkw::gx2;

namespace {
// SD flag gpu_linear_bc: keep block-compressed textures LINEAR_ALIGNED as before (see CreateTexture).
bool linear_bc_enabled() {
  static const bool enabled = [] {
    FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_linear_bc", "rb");
    if (file != nullptr) {
      std::fclose(file);
      mkw::gx2::log("gx2: gpu_linear_bc: block-compressed textures stay linear");
    }
    return file != nullptr;
  }();
  return enabled;
}
} // namespace

// --- Reference counting ------------------------------------------------------------------

#define MKW_GX2_REFCOUNT(Name)                                                                                         \
  extern "C" void wgpu##Name##AddRef(WGPU##Name object) {                                                              \
    if (object != nullptr) object->refs.fetch_add(1, std::memory_order_relaxed);                                       \
  }                                                                                                                    \
  extern "C" void wgpu##Name##Release(WGPU##Name object) {                                                             \
    if (object != nullptr && object->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete object;                 \
  }
MKW_GX2_REFCOUNT(Adapter)
MKW_GX2_REFCOUNT(BindGroup)
MKW_GX2_REFCOUNT(BindGroupLayout)
MKW_GX2_REFCOUNT(Buffer)
MKW_GX2_REFCOUNT(CommandBuffer)
MKW_GX2_REFCOUNT(CommandEncoder)
MKW_GX2_REFCOUNT(ComputePassEncoder)
MKW_GX2_REFCOUNT(ComputePipeline)
MKW_GX2_REFCOUNT(Device)
MKW_GX2_REFCOUNT(Instance)
MKW_GX2_REFCOUNT(PipelineLayout)
MKW_GX2_REFCOUNT(QuerySet)
MKW_GX2_REFCOUNT(Queue)
MKW_GX2_REFCOUNT(RenderPassEncoder)
MKW_GX2_REFCOUNT(RenderPipeline)
MKW_GX2_REFCOUNT(Sampler)
MKW_GX2_REFCOUNT(ShaderModule)
MKW_GX2_REFCOUNT(SharedFence)
MKW_GX2_REFCOUNT(SharedTextureMemory)
MKW_GX2_REFCOUNT(Surface)
MKW_GX2_REFCOUNT(Texture)
MKW_GX2_REFCOUNT(TextureView)
#undef MKW_GX2_REFCOUNT

namespace {

template <typename Handle, typename Impl>
Handle wrap(Impl* impl) {
  return Handle::Acquire(impl);
}

std::string to_string(wgpu::StringView view) { return std::string(std::string_view(view)); }

constexpr uint32_t RGBA = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
constexpr uint32_t BGRA = GX2_COMP_MAP(GX2_SQ_SEL_B, GX2_SQ_SEL_G, GX2_SQ_SEL_R, GX2_SQ_SEL_A);
constexpr uint32_t R001 = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_0, GX2_SQ_SEL_0, GX2_SQ_SEL_1);
constexpr uint32_t RG01 = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_0, GX2_SQ_SEL_1);
constexpr uint32_t RGB1 = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_1);

GX2TexClampMode clamp_mode(wgpu::AddressMode mode) {
  switch (mode) {
  case wgpu::AddressMode::Repeat:
    return GX2_TEX_CLAMP_MODE_WRAP;
  case wgpu::AddressMode::MirrorRepeat:
    return GX2_TEX_CLAMP_MODE_MIRROR;
  default:
    return GX2_TEX_CLAMP_MODE_CLAMP;
  }
}

GX2TexXYFilterMode xy_filter(wgpu::FilterMode mode) {
  return mode == wgpu::FilterMode::Linear ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT;
}

wgpu::BindGroupLayout empty_bind_group_layout() { return wrap<wgpu::BindGroupLayout>(new WGPUBindGroupLayoutImpl); }

} // namespace

namespace mkw::gx2 {

bool format_info(wgpu::TextureFormat format, FormatInfo& out) noexcept {
  using F = wgpu::TextureFormat;
  const auto set = [&](GX2SurfaceFormat surface, uint32_t blockBytes, uint32_t compMap, uint32_t blockSize = 1,
                       bool depth = false, bool stencil = false) {
    out = {surface, blockSize, blockBytes, depth, stencil, compMap};
    return true;
  };
  switch (format) {
  case F::R8Unorm:
    return set(GX2_SURFACE_FORMAT_UNORM_R8, 1, R001);
  case F::R8Uint:
    return set(GX2_SURFACE_FORMAT_UINT_R8, 1, R001);
  case F::RG8Unorm:
    return set(GX2_SURFACE_FORMAT_UNORM_R8_G8, 2, RG01);
  case F::R16Uint:
    return set(GX2_SURFACE_FORMAT_UINT_R16, 2, R001);
  case F::R16Float:
    return set(GX2_SURFACE_FORMAT_FLOAT_R16, 2, R001);
  case F::R32Float:
    return set(GX2_SURFACE_FORMAT_FLOAT_R32, 4, R001);
  case F::R32Uint:
    return set(GX2_SURFACE_FORMAT_UINT_R32, 4, R001);
  case F::RG16Float:
    return set(GX2_SURFACE_FORMAT_FLOAT_R16_G16, 4, RG01);
  case F::RGBA8Unorm:
    return set(GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, 4, RGBA);
  case F::RGBA8UnormSrgb:
    return set(GX2_SURFACE_FORMAT_SRGB_R8_G8_B8_A8, 4, RGBA);
  case F::RGBA8Uint:
    return set(GX2_SURFACE_FORMAT_UINT_R8_G8_B8_A8, 4, RGBA);
  // Stored as RGBA8 with the channels swizzled on sampling; Aurora renders to RGBA8 only.
  case F::BGRA8Unorm:
    return set(GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, 4, BGRA);
  case F::BGRA8UnormSrgb:
    return set(GX2_SURFACE_FORMAT_SRGB_R8_G8_B8_A8, 4, BGRA);
  case F::RGB10A2Unorm:
    return set(GX2_SURFACE_FORMAT_UNORM_R10_G10_B10_A2, 4, RGBA);
  case F::RG11B10Ufloat:
    return set(GX2_SURFACE_FORMAT_FLOAT_R11_G11_B10, 4, RGB1);
  case F::RG32Float:
    return set(GX2_SURFACE_FORMAT_FLOAT_R32_G32, 8, RG01);
  case F::RGBA16Float:
    return set(GX2_SURFACE_FORMAT_FLOAT_R16_G16_B16_A16, 8, RGBA);
  case F::RGBA32Float:
    return set(GX2_SURFACE_FORMAT_FLOAT_R32_G32_B32_A32, 16, RGBA);
  case F::Depth16Unorm:
    return set(GX2_SURFACE_FORMAT_UNORM_R16, 2, R001, 1, true);
  case F::Depth24Plus:
    return set(GX2_SURFACE_FORMAT_UNORM_R24_X8, 4, R001, 1, true);
  case F::Depth24PlusStencil8:
    return set(GX2_SURFACE_FORMAT_UNORM_R24_X8, 4, R001, 1, true, true);
  case F::Depth32Float:
    return set(GX2_SURFACE_FORMAT_FLOAT_R32, 4, R001, 1, true);
  case F::Depth32FloatStencil8:
    return set(GX2_SURFACE_FORMAT_FLOAT_X8_X24, 8, R001, 1, true, true);
  case F::BC1RGBAUnorm:
    return set(GX2_SURFACE_FORMAT_UNORM_BC1, 8, RGBA, 4);
  case F::BC2RGBAUnorm:
    return set(GX2_SURFACE_FORMAT_UNORM_BC2, 16, RGBA, 4);
  case F::BC3RGBAUnorm:
    return set(GX2_SURFACE_FORMAT_UNORM_BC3, 16, RGBA, 4);
  default:
    return false;
  }
}

} // namespace mkw::gx2

// --- Buffer ------------------------------------------------------------------------------

WGPUBufferImpl::~WGPUBufferImpl() { free_gpu(data); }

namespace wgpu {

Future Buffer::MapAsyncImpl(MapMode mode, size_t offset, size_t size, CallbackMode, BufferMapCallback callback) const {
  if (mHandle == nullptr) {
    callback(MapAsyncStatus::Error, StringView{"null buffer"});
    return {};
  }
  Buffer self = *this;
  const uint64_t serial = mHandle->lastSubmit.load(std::memory_order_acquire);
  mkw::gx2::when_complete(serial, [self, mode, offset, size, callback = std::move(callback)] {
    auto* impl = self.Get();
    if ((mode & MapMode::Read) != MapMode::None) {
      // The GPU wrote this memory; drop any stale lines before the CPU reads it.
      const size_t length = size == WGPU_WHOLE_MAP_SIZE ? impl->size - offset : size;
      DCInvalidateRange(impl->data + offset, static_cast<uint32_t>(length));
    }
    impl->mapped.store(true, std::memory_order_release);
    callback(MapAsyncStatus::Success, StringView{});
  });
  return {};
}

void* Buffer::GetMappedRange(size_t offset, size_t) const { return mHandle->data + offset; }

const void* Buffer::GetConstMappedRange(size_t offset, size_t) const { return mHandle->data + offset; }

// Mapped buffers are only ever copy sources or destinations, which the GX2 thread copies on
// the CPU (cores are cache coherent), so unmapping needs no cache maintenance.
void Buffer::Unmap() const { mHandle->mapped.store(false, std::memory_order_release); }

void Buffer::Destroy() const {}

uint64_t Buffer::GetSize() const { return mHandle->size; }

BufferUsage Buffer::GetUsage() const { return mHandle->usage; }

// --- Texture -----------------------------------------------------------------------------

TextureView Texture::CreateView(TextureViewDescriptor const* descriptor) const {
  const TextureViewDescriptor defaults{};
  const auto& desc = descriptor != nullptr ? *descriptor : defaults;
  const auto& texture = *mHandle;
  auto* view = new WGPUTextureViewImpl;
  view->texture = *this;
  view->format = desc.format == TextureFormat::Undefined ? texture.desc.format : desc.format;
  view->dimension = desc.dimension;
  if (view->dimension == TextureViewDimension::Undefined) {
    view->dimension = texture.desc.dimension == TextureDimension::e3D ? TextureViewDimension::e3D
                      : texture.desc.size.depthOrArrayLayers > 1     ? TextureViewDimension::e2DArray
                                                                     : TextureViewDimension::e2D;
  }
  view->aspect = desc.aspect;
  view->baseMipLevel = desc.baseMipLevel;
  view->mipLevelCount = desc.mipLevelCount == WGPU_MIP_LEVEL_COUNT_UNDEFINED
                            ? texture.desc.mipLevelCount - desc.baseMipLevel
                            : desc.mipLevelCount;
  const uint32_t layers = texture.desc.dimension == TextureDimension::e3D ? 1 : texture.desc.size.depthOrArrayLayers;
  view->baseArrayLayer = desc.baseArrayLayer;
  view->arrayLayerCount =
      desc.arrayLayerCount == WGPU_ARRAY_LAYER_COUNT_UNDEFINED ? layers - desc.baseArrayLayer : desc.arrayLayerCount;

  if (texture.renderable && !texture.info.depth) {
    view->hasColor = true;
    view->color.surface = texture.surface;
    view->color.viewMip = view->baseMipLevel;
    view->color.viewFirstSlice = view->baseArrayLayer;
    view->color.viewNumSlices = view->arrayLayerCount;
    GX2InitColorBufferRegs(&view->color);
  }
  if (texture.renderable && texture.info.depth) {
    view->hasDepth = true;
    view->depth.surface = texture.surface;
    view->depth.viewMip = view->baseMipLevel;
    view->depth.viewFirstSlice = view->baseArrayLayer;
    view->depth.viewNumSlices = view->arrayLayerCount;
    view->depth.depthClear = 1.f;
    GX2InitDepthBufferRegs(&view->depth);
  }
  if ((texture.desc.usage & TextureUsage::TextureBinding) != TextureUsage::None && !texture.info.depth) {
    // Depth textures are sampled through a converted copy (later step).
    view->hasTexture = true;
    view->gx2Texture.surface = texture.surface;
    view->gx2Texture.viewFirstMip = view->baseMipLevel;
    view->gx2Texture.viewNumMips = view->mipLevelCount;
    view->gx2Texture.viewFirstSlice = view->baseArrayLayer;
    view->gx2Texture.viewNumSlices = view->arrayLayerCount;
    mkw::gx2::FormatInfo viewInfo{};
    view->gx2Texture.compMap = mkw::gx2::format_info(view->format, viewInfo) ? viewInfo.compMap : texture.info.compMap;
    GX2InitTextureRegs(&view->gx2Texture);
  }
  return TextureView::Acquire(view);
}

void Texture::Destroy() const {}
uint32_t Texture::GetWidth() const { return mHandle->desc.size.width; }
uint32_t Texture::GetHeight() const { return mHandle->desc.size.height; }
uint32_t Texture::GetDepthOrArrayLayers() const { return mHandle->desc.size.depthOrArrayLayers; }
uint32_t Texture::GetMipLevelCount() const { return mHandle->desc.mipLevelCount; }
uint32_t Texture::GetSampleCount() const { return mHandle->desc.sampleCount; }
TextureFormat Texture::GetFormat() const { return mHandle->desc.format; }
TextureUsage Texture::GetUsage() const { return mHandle->desc.usage; }
TextureDimension Texture::GetDimension() const { return mHandle->desc.dimension; }

// --- Pipelines ---------------------------------------------------------------------------

BindGroupLayout RenderPipeline::GetBindGroupLayout(uint32_t groupIndex) const {
  const auto& layout = mHandle->layout;
  if (layout && groupIndex < layout.Get()->bindGroupLayouts.size()) {
    return layout.Get()->bindGroupLayouts[groupIndex];
  }
  mkw::gx2::log_unimplemented("RenderPipeline::GetBindGroupLayout with an automatic layout");
  return empty_bind_group_layout();
}

BindGroupLayout ComputePipeline::GetBindGroupLayout(uint32_t) const {
  mkw::gx2::log_unimplemented("ComputePipeline::GetBindGroupLayout");
  return empty_bind_group_layout();
}

void QuerySet::Destroy() const {}

// --- Device ------------------------------------------------------------------------------

BindGroup Device::CreateBindGroup(BindGroupDescriptor const* descriptor) const {
  auto* group = new WGPUBindGroupImpl;
  group->layout = descriptor->layout;
  group->entries.reserve(descriptor->entryCount);
  for (size_t i = 0; i < descriptor->entryCount; ++i) {
    const auto& entry = descriptor->entries[i];
    uint64_t size = entry.size;
    if (entry.buffer && size == WGPU_WHOLE_SIZE) {
      size = entry.buffer.Get()->size - entry.offset;
    }
    group->entries.push_back({entry.binding, entry.buffer, entry.offset, size, entry.sampler, entry.textureView});
  }
  return BindGroup::Acquire(group);
}

BindGroupLayout Device::CreateBindGroupLayout(BindGroupLayoutDescriptor const* descriptor) const {
  auto* layout = new WGPUBindGroupLayoutImpl;
  layout->entries.assign(descriptor->entries, descriptor->entries + descriptor->entryCount);
  for (auto& entry : layout->entries) {
    entry.nextInChain = nullptr;
  }
  return BindGroupLayout::Acquire(layout);
}

Buffer Device::CreateBuffer(BufferDescriptor const* descriptor) const {
  // 256 bytes: GX2's uniform block alignment, which also covers vertex and index buffers.
  const uint64_t size = (descriptor->size + 3) & ~uint64_t{3};
  auto* buffer = new WGPUBufferImpl;
  buffer->size = descriptor->size;
  buffer->usage = descriptor->usage;
  buffer->label = to_string(descriptor->label);
  buffer->data = static_cast<uint8_t*>(mkw::gx2::alloc_gpu(std::max<uint64_t>(size, 4), 256));
  if (buffer->data == nullptr) {
    mkw::gx2::log("gx2: out of memory for buffer '%s' (%llu bytes)", buffer->label.c_str(),
                  static_cast<unsigned long long>(size));
    delete buffer;
    return {};
  }
  std::memset(buffer->data, 0, size);
  DCFlushRange(buffer->data, static_cast<uint32_t>(size));
  buffer->mapped.store(descriptor->mappedAtCreation, std::memory_order_relaxed);
  return Buffer::Acquire(buffer);
}

ComputePipeline Device::CreateComputePipeline(ComputePipelineDescriptor const* descriptor) const {
  auto* pipeline = new WGPUComputePipelineImpl;
  pipeline->label = to_string(descriptor->label);
  return ComputePipeline::Acquire(pipeline);
}

PipelineLayout Device::CreatePipelineLayout(PipelineLayoutDescriptor const* descriptor) const {
  auto* layout = new WGPUPipelineLayoutImpl;
  layout->bindGroupLayouts.assign(descriptor->bindGroupLayouts,
                                  descriptor->bindGroupLayouts + descriptor->bindGroupLayoutCount);
  return PipelineLayout::Acquire(layout);
}

QuerySet Device::CreateQuerySet(QuerySetDescriptor const* descriptor) const {
  auto* set = new WGPUQuerySetImpl;
  set->type = descriptor->type;
  set->count = descriptor->count;
  return QuerySet::Acquire(set);
}

RenderPipeline Device::CreateRenderPipeline(RenderPipelineDescriptor const* descriptor) const {
  auto* pipeline = new WGPURenderPipelineImpl;
  pipeline->label = to_string(descriptor->label);
  pipeline->layout = descriptor->layout;
  mkw::gx2::build_render_pipeline(*pipeline, *descriptor);
  return RenderPipeline::Acquire(pipeline);
}

Sampler Device::CreateSampler(SamplerDescriptor const* descriptor) const {
  const SamplerDescriptor defaults{};
  auto* sampler = new WGPUSamplerImpl;
  sampler->desc = descriptor != nullptr ? *descriptor : defaults;
  sampler->desc.nextInChain = nullptr;
  sampler->desc.label = {};
  const auto& desc = sampler->desc;
  GX2InitSampler(&sampler->sampler, GX2_TEX_CLAMP_MODE_CLAMP, xy_filter(desc.minFilter));
  GX2InitSamplerClamping(&sampler->sampler, clamp_mode(desc.addressModeU), clamp_mode(desc.addressModeV),
                         clamp_mode(desc.addressModeW));
  const GX2TexAnisoRatio aniso = desc.maxAnisotropy >= 16 ? GX2_TEX_ANISO_RATIO_16_TO_1
                                 : desc.maxAnisotropy >= 8 ? GX2_TEX_ANISO_RATIO_8_TO_1
                                 : desc.maxAnisotropy >= 4 ? GX2_TEX_ANISO_RATIO_4_TO_1
                                 : desc.maxAnisotropy >= 2 ? GX2_TEX_ANISO_RATIO_2_TO_1
                                                           : GX2_TEX_ANISO_RATIO_NONE;
  GX2InitSamplerXYFilter(&sampler->sampler, xy_filter(desc.magFilter), xy_filter(desc.minFilter), aniso);
  GX2InitSamplerZMFilter(&sampler->sampler, GX2_TEX_Z_FILTER_MODE_POINT,
                         desc.mipmapFilter == MipmapFilterMode::Linear ? GX2_TEX_MIP_FILTER_MODE_LINEAR
                                                                       : GX2_TEX_MIP_FILTER_MODE_POINT);
  GX2InitSamplerLOD(&sampler->sampler, desc.lodMinClamp, std::min(desc.lodMaxClamp, 16.f), 0.f);
  return Sampler::Acquire(sampler);
}

ShaderModule Device::CreateShaderModule(ShaderModuleDescriptor const* descriptor) const {
  auto* module = new WGPUShaderModuleImpl;
  module->label = to_string(descriptor->label);
  for (const ChainedStruct* chain = descriptor->nextInChain; chain != nullptr; chain = chain->nextInChain) {
    if (chain->sType == SType::ShaderSourceWGSL) {
      module->wgsl = std::string(std::string_view(static_cast<const ShaderSourceWGSL*>(chain)->code));
    }
  }
  return ShaderModule::Acquire(module);
}

Texture Device::CreateTexture(TextureDescriptor const* descriptor) const {
  auto* texture = new WGPUTextureImpl;
  texture->desc = *descriptor;
  texture->desc.nextInChain = nullptr;
  texture->desc.label = {};
  texture->desc.viewFormatCount = 0;
  texture->desc.viewFormats = nullptr;
  texture->label = to_string(descriptor->label);
  if (!mkw::gx2::format_info(descriptor->format, texture->info)) {
    mkw::gx2::log("gx2: texture '%s' has unsupported format %u", texture->label.c_str(),
                  static_cast<unsigned>(descriptor->format));
    delete texture;
    return {};
  }
  if (descriptor->sampleCount > 1) {
    mkw::gx2::log_unimplemented("multisampled textures (created single-sampled)");
    texture->desc.sampleCount = 1;
  }

  const bool renderAttachment = (descriptor->usage & TextureUsage::RenderAttachment) != TextureUsage::None;
  texture->renderable = renderAttachment;
  auto& surface = texture->surface;
  surface.dim = descriptor->dimension == TextureDimension::e3D ? GX2_SURFACE_DIM_TEXTURE_3D
                : descriptor->size.depthOrArrayLayers > 1     ? GX2_SURFACE_DIM_TEXTURE_2D_ARRAY
                                                              : GX2_SURFACE_DIM_TEXTURE_2D;
  surface.width = descriptor->size.width;
  surface.height = descriptor->size.height;
  surface.depth = descriptor->size.depthOrArrayLayers;
  surface.mipLevels = descriptor->mipLevelCount;
  surface.format = texture->info.surface;
  surface.aa = GX2_AA_MODE1X;
  uint32_t use = 0;
  if ((descriptor->usage & (TextureUsage::TextureBinding | TextureUsage::CopySrc | TextureUsage::CopyDst)) !=
      TextureUsage::None) {
    use |= GX2_SURFACE_USE_TEXTURE;
  }
  if (renderAttachment) {
    use |= texture->info.depth ? GX2_SURFACE_USE_DEPTH_BUFFER : GX2_SURFACE_USE_COLOR_BUFFER;
  }
  surface.use = static_cast<GX2SurfaceUse>(use);
  // Render targets are tiled for the GPU. Other textures stay linear, so the CPU can upload
  // them row by row, except block-compressed ones: the GPU hangs sampling a LINEAR_ALIGNED BC1
  // texture whatever its contents (seen on hardware, not in Cemu), while the same texture tiled
  // is fine. Those are tiled and filled through a linear staging surface (write_texture).
  const bool tiled = renderAttachment || (texture->info.blockSize > 1 && !linear_bc_enabled());
  surface.tileMode = tiled ? GX2_TILE_MODE_DEFAULT : GX2_TILE_MODE_LINEAR_ALIGNED;
  GX2CalcSurfaceSizeAndAlignment(&surface);

  const uint64_t total64 = uint64_t{surface.imageSize} + surface.mipmapSize;
  if (total64 == 0 || total64 > 64u * 1024u * 1024u) {
    mkw::gx2::log("gx2: refusing texture '%s': %ux%ux%u, %u mips, format %u -> %llu bytes",
                  texture->label.c_str(), surface.width, surface.height, surface.depth, surface.mipLevels,
                  static_cast<unsigned>(descriptor->format), static_cast<unsigned long long>(total64));
    delete texture;
    return {};
  }
  const uint32_t total = static_cast<uint32_t>(total64);
  auto* memory = static_cast<uint8_t*>(mkw::gx2::alloc_gpu(total, surface.alignment));
  if (total >= 4u * 1024u * 1024u || reinterpret_cast<uintptr_t>(memory) >= 0x60000000u) {
    mkw::gx2::log("gx2: large texture '%s': %ux%u, %u mips, format %u, %u bytes at %p (align %u)",
                  texture->label.c_str(), surface.width, surface.height, surface.mipLevels,
                  static_cast<unsigned>(descriptor->format), total, static_cast<void*>(memory),
                  surface.alignment);
  }
  if (memory == nullptr) {
    mkw::gx2::log("gx2: out of memory for texture '%s' (%u bytes)", texture->label.c_str(), total);
    delete texture;
    return {};
  }
  std::memset(memory, 0, total);
  surface.image = memory;
  surface.mipmaps = surface.mipmapSize != 0 ? memory + surface.imageSize : nullptr;
  DCFlushRange(memory, total);
  // Textures are made on Aurora's worker threads, so only the CPU side here: GX2Invalidate
  // also writes to the command buffer, which only the GX2 thread may do. That thread
  // invalidates the GPU's view before it first samples the texture.
  return Texture::Acquire(texture);
}

namespace {
Queue g_queueSingleton;
}

Queue Device::GetQueue() const {
  if (!g_queueSingleton) {
    g_queueSingleton = Queue::Acquire(new WGPUQueueImpl);
  }
  return g_queueSingleton;
}

bool Device::HasFeature(FeatureName) const { return false; }

ConvertibleStatus Device::GetLimits(Limits* limits) const {
  *limits = Limits{};
  limits->maxTextureDimension2D = 8192;
  limits->maxColorAttachments = 8;
  limits->minUniformBufferOffsetAlignment = 256;
  limits->minStorageBufferOffsetAlignment = 256;
  return Status::Success;
}

ConvertibleStatus Device::GetAdapterInfo(AdapterInfo* info) const {
  *info = AdapterInfo{};
  info->vendor = "AMD";
  info->architecture = "R700 (Latte)";
  info->device = "Wii U GPU7";
  info->description = "GX2";
  info->backendType = BackendType::GX2;
  info->adapterType = AdapterType::IntegratedGPU;
  return Status::Success;
}

void Device::Tick() const { mkw::gx2::process_events(); }

void Device::Destroy() const {}

// --- Instance ----------------------------------------------------------------------------

WaitStatus Instance::WaitAny(Future, uint64_t) const {
  mkw::gx2::process_events();
  return WaitStatus::Success;
}

WaitStatus Instance::WaitAny(size_t futureCount, FutureWaitInfo* futures, uint64_t) const {
  mkw::gx2::process_events();
  for (size_t i = 0; i < futureCount; ++i) {
    futures[i].completed = true;
  }
  return WaitStatus::Success;
}

void Instance::ProcessEvents() const { mkw::gx2::process_events(); }

} // namespace wgpu

WGPUTextureImpl::~WGPUTextureImpl() { free_gpu(surface.image); }

// The C entry points Aurora uses on hot paths.
extern "C" WGPUBindGroup wgpuDeviceCreateBindGroup(WGPUDevice device, WGPUBindGroupDescriptor const* descriptor) {
  auto* group = new WGPUBindGroupImpl;
  group->layout = wgpu::BindGroupLayout(descriptor->layout);
  group->entries.reserve(descriptor->entryCount);
  for (size_t i = 0; i < descriptor->entryCount; ++i) {
    const auto& entry = descriptor->entries[i];
    uint64_t size = entry.size;
    if (entry.buffer != nullptr && size == WGPU_WHOLE_SIZE) {
      size = entry.buffer->size - entry.offset;
    }
    group->entries.push_back({entry.binding, wgpu::Buffer(entry.buffer), entry.offset, size,
                              wgpu::Sampler(entry.sampler), wgpu::TextureView(entry.textureView)});
  }
  (void)device;
  return group;
}
