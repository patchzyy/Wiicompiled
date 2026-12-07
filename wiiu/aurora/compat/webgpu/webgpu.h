#pragma once
// WebGPU C API subset for the Wii U build of Aurora; see ../README.md.
//
// Opaque handles plus the few C entry points Aurora calls directly on hot paths. The
// GX2 backend (wiiu/aurora/gx2) defines the *Impl structs and implements every function.
// The structure layouts follow webgpu.h so code written against Dawn compiles unchanged.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WGPU_WHOLE_SIZE (UINT64_MAX)
#define WGPU_WHOLE_MAP_SIZE (SIZE_MAX)
#define WGPU_STRLEN (SIZE_MAX)
#define WGPU_COPY_STRIDE_UNDEFINED (UINT32_MAX)
#define WGPU_MIP_LEVEL_COUNT_UNDEFINED (UINT32_MAX)
#define WGPU_ARRAY_LAYER_COUNT_UNDEFINED (UINT32_MAX)
#define WGPU_DEPTH_SLICE_UNDEFINED (UINT32_MAX)
#define WGPU_LIMIT_U32_UNDEFINED (UINT32_MAX)
#define WGPU_LIMIT_U64_UNDEFINED (UINT64_MAX)
#define WGPU_QUERY_SET_INDEX_UNDEFINED (UINT32_MAX)

typedef uint64_t WGPUFlags;
typedef uint32_t WGPUBool;

#define WGPU_MKW_HANDLE(Name) typedef struct WGPU##Name##Impl* WGPU##Name;
WGPU_MKW_HANDLE(Adapter)
WGPU_MKW_HANDLE(BindGroup)
WGPU_MKW_HANDLE(BindGroupLayout)
WGPU_MKW_HANDLE(Buffer)
WGPU_MKW_HANDLE(CommandBuffer)
WGPU_MKW_HANDLE(CommandEncoder)
WGPU_MKW_HANDLE(ComputePassEncoder)
WGPU_MKW_HANDLE(ComputePipeline)
WGPU_MKW_HANDLE(Device)
WGPU_MKW_HANDLE(Instance)
WGPU_MKW_HANDLE(PipelineLayout)
WGPU_MKW_HANDLE(QuerySet)
WGPU_MKW_HANDLE(Queue)
WGPU_MKW_HANDLE(RenderPassEncoder)
WGPU_MKW_HANDLE(RenderPipeline)
WGPU_MKW_HANDLE(Sampler)
WGPU_MKW_HANDLE(ShaderModule)
WGPU_MKW_HANDLE(SharedFence)
WGPU_MKW_HANDLE(SharedTextureMemory)
WGPU_MKW_HANDLE(Surface)
WGPU_MKW_HANDLE(Texture)
WGPU_MKW_HANDLE(TextureView)
#undef WGPU_MKW_HANDLE

typedef struct WGPUStringView {
  const char* data;
  size_t length;
} WGPUStringView;

typedef struct WGPUChainedStruct {
  struct WGPUChainedStruct const* next;
  uint32_t sType;
} WGPUChainedStruct;

typedef struct WGPUBindGroupEntry {
  WGPUChainedStruct const* nextInChain;
  uint32_t binding;
  WGPUBuffer buffer;
  uint64_t offset;
  uint64_t size;
  WGPUSampler sampler;
  WGPUTextureView textureView;
} WGPUBindGroupEntry;

typedef struct WGPUBindGroupDescriptor {
  WGPUChainedStruct const* nextInChain;
  WGPUStringView label;
  WGPUBindGroupLayout layout;
  size_t entryCount;
  WGPUBindGroupEntry const* entries;
} WGPUBindGroupDescriptor;

WGPUBindGroup wgpuDeviceCreateBindGroup(WGPUDevice device, WGPUBindGroupDescriptor const* descriptor);
void wgpuRenderPassEncoderSetBindGroup(WGPURenderPassEncoder encoder, uint32_t groupIndex, WGPUBindGroup group,
                                       size_t dynamicOffsetCount, uint32_t const* dynamicOffsets);

#define WGPU_MKW_REFCOUNT(Name)                                                                                        \
  void wgpu##Name##AddRef(WGPU##Name object);                                                                          \
  void wgpu##Name##Release(WGPU##Name object);
WGPU_MKW_REFCOUNT(Adapter)
WGPU_MKW_REFCOUNT(BindGroup)
WGPU_MKW_REFCOUNT(BindGroupLayout)
WGPU_MKW_REFCOUNT(Buffer)
WGPU_MKW_REFCOUNT(CommandBuffer)
WGPU_MKW_REFCOUNT(CommandEncoder)
WGPU_MKW_REFCOUNT(ComputePassEncoder)
WGPU_MKW_REFCOUNT(ComputePipeline)
WGPU_MKW_REFCOUNT(Device)
WGPU_MKW_REFCOUNT(Instance)
WGPU_MKW_REFCOUNT(PipelineLayout)
WGPU_MKW_REFCOUNT(QuerySet)
WGPU_MKW_REFCOUNT(Queue)
WGPU_MKW_REFCOUNT(RenderPassEncoder)
WGPU_MKW_REFCOUNT(RenderPipeline)
WGPU_MKW_REFCOUNT(Sampler)
WGPU_MKW_REFCOUNT(ShaderModule)
WGPU_MKW_REFCOUNT(SharedFence)
WGPU_MKW_REFCOUNT(SharedTextureMemory)
WGPU_MKW_REFCOUNT(Surface)
WGPU_MKW_REFCOUNT(Texture)
WGPU_MKW_REFCOUNT(TextureView)
#undef WGPU_MKW_REFCOUNT

#ifdef __cplusplus
} // extern "C"
#endif
