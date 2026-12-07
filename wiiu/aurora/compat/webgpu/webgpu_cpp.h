#pragma once
// WebGPU C++ API subset for the Wii U build of Aurora; see ../README.md.
//
// A declaration-only stand-in for Dawn's webgpu_cpp.h, covering the part of the API
// Aurora's GX/gfx layers use. Types, enums and descriptor structs mirror Dawn's (field
// order included, because Aurora builds descriptors with designated initializers).
// Handle methods are declared here and implemented by the GX2 backend
// (wiiu/aurora/gx2), so Aurora's renderer logic runs unchanged on top of GX2.

#include "webgpu.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace wgpu {

// ---------------------------------------------------------------------------------------
// Enums
// ---------------------------------------------------------------------------------------

#define WGPU_MKW_ENUM(Name) enum class Name : uint32_t

WGPU_MKW_ENUM(AdapterType){DiscreteGPU = 1, IntegratedGPU, CPU, Unknown};
WGPU_MKW_ENUM(AddressMode){Undefined = 0, ClampToEdge, Repeat, MirrorRepeat};
WGPU_MKW_ENUM(BackendType){Undefined = 0, Null, WebGPU, D3D11, D3D12, Metal, Vulkan, OpenGL, OpenGLES, GX2};
WGPU_MKW_ENUM(BlendFactor){Undefined = 0,  Zero,      One,      Src,      OneMinusSrc,      SrcAlpha,
                           OneMinusSrcAlpha, Dst,      OneMinusDst, DstAlpha, OneMinusDstAlpha, SrcAlphaSaturated,
                           Constant,        OneMinusConstant, Src1, OneMinusSrc1, Src1Alpha, OneMinusSrc1Alpha};
WGPU_MKW_ENUM(BlendOperation){Undefined = 0, Add, Subtract, ReverseSubtract, Min, Max};
WGPU_MKW_ENUM(BufferBindingType){BindingNotUsed = 0, Undefined, Uniform, Storage, ReadOnlyStorage};
WGPU_MKW_ENUM(CallbackMode){WaitAnyOnly = 1, AllowProcessEvents, AllowSpontaneous};
WGPU_MKW_ENUM(CompareFunction){Undefined = 0, Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always};
WGPU_MKW_ENUM(ComponentSwizzle){Undefined = 0, Zero, One, R, G, B, A};
WGPU_MKW_ENUM(CompositeAlphaMode){Auto = 0, Opaque, Premultiplied, Unpremultiplied, Inherit};
WGPU_MKW_ENUM(CullMode){Undefined = 0, None, Front, Back};
WGPU_MKW_ENUM(DeviceLostReason){Unknown = 1, Destroyed, CallbackCancelled, FailedCreation};
WGPU_MKW_ENUM(ErrorFilter){Validation = 1, OutOfMemory, Internal};
WGPU_MKW_ENUM(ErrorType){NoError = 1, Validation, OutOfMemory, Internal, Unknown};
WGPU_MKW_ENUM(FeatureLevel){Undefined = 0, Compatibility, Core};
WGPU_MKW_ENUM(FeatureName){CoreFeaturesAndLimits = 1,
                           DepthClipControl,
                           Depth32FloatStencil8,
                           TextureCompressionBC,
                           TextureCompressionETC2,
                           TextureCompressionASTC,
                           TimestampQuery,
                           DualSourceBlending,
                           TextureComponentSwizzle,
                           SharedTextureMemoryIOSurface,
                           SharedFenceMTLSharedEvent};
WGPU_MKW_ENUM(FilterMode){Undefined = 0, Nearest, Linear};
WGPU_MKW_ENUM(FrontFace){Undefined = 0, CCW, CW};
WGPU_MKW_ENUM(IndexFormat){Undefined = 0, Uint16, Uint32};
WGPU_MKW_ENUM(InstanceFeatureName){TimedWaitAny = 1, ShaderSourceSPIRV, MultipleDevicesPerAdapter};
WGPU_MKW_ENUM(LoadOp){Undefined = 0, Load, Clear};
WGPU_MKW_ENUM(LoggingType){Verbose = 1, Info, Warning, Error};
WGPU_MKW_ENUM(MapAsyncStatus){Success = 1, CallbackCancelled, Error, Aborted};
WGPU_MKW_ENUM(MipmapFilterMode){Undefined = 0, Nearest, Linear};
WGPU_MKW_ENUM(OptionalBool){False = 0, True, Undefined};
WGPU_MKW_ENUM(PopErrorScopeStatus){Success = 1, CallbackCancelled, Error};
WGPU_MKW_ENUM(PowerPreference){Undefined = 0, LowPower, HighPerformance};
WGPU_MKW_ENUM(PresentMode){Undefined = 0, Fifo, FifoRelaxed, Immediate, Mailbox};
WGPU_MKW_ENUM(PrimitiveTopology){Undefined = 0, PointList, LineList, LineStrip, TriangleList, TriangleStrip};
WGPU_MKW_ENUM(QueryType){Occlusion = 1, Timestamp};
WGPU_MKW_ENUM(QueueWorkDoneStatus){Success = 1, CallbackCancelled, Error};
WGPU_MKW_ENUM(RequestAdapterStatus){Success = 1, CallbackCancelled, Unavailable, Error};
WGPU_MKW_ENUM(RequestDeviceStatus){Success = 1, CallbackCancelled, Error};
WGPU_MKW_ENUM(SamplerBindingType){BindingNotUsed = 0, Undefined, Filtering, NonFiltering, Comparison};
WGPU_MKW_ENUM(SharedFenceType){VkSemaphoreOpaqueFD = 1, MTLSharedEvent};
WGPU_MKW_ENUM(Status){Success = 1, Error};
WGPU_MKW_ENUM(StencilOperation){Undefined = 0, Keep, Zero, Replace, Invert, IncrementClamp, DecrementClamp,
                                IncrementWrap, DecrementWrap};
WGPU_MKW_ENUM(StorageTextureAccess){BindingNotUsed = 0, Undefined, WriteOnly, ReadOnly, ReadWrite};
WGPU_MKW_ENUM(StoreOp){Undefined = 0, Store, Discard};
WGPU_MKW_ENUM(SType){ShaderSourceSPIRV = 1, ShaderSourceWGSL, TextureComponentSwizzleDescriptor,
                     DawnTogglesDescriptor, DawnCacheDeviceDescriptor, CompatibilityModeLimits, Other};
WGPU_MKW_ENUM(SurfaceGetCurrentTextureStatus){SuccessOptimal = 1, SuccessSuboptimal, Timeout, Outdated, Lost, Error};
WGPU_MKW_ENUM(TextureAspect){Undefined = 0, All, StencilOnly, DepthOnly};
WGPU_MKW_ENUM(TextureDimension){Undefined = 0, e1D, e2D, e3D};
WGPU_MKW_ENUM(TextureFormat){Undefined = 0,
                             R8Unorm,
                             R8Snorm,
                             R8Uint,
                             R8Sint,
                             R16Uint,
                             R16Sint,
                             R16Float,
                             RG8Unorm,
                             RG8Snorm,
                             RG8Uint,
                             RG8Sint,
                             R32Float,
                             R32Uint,
                             R32Sint,
                             RG16Uint,
                             RG16Sint,
                             RG16Float,
                             RGBA8Unorm,
                             RGBA8UnormSrgb,
                             RGBA8Snorm,
                             RGBA8Uint,
                             RGBA8Sint,
                             BGRA8Unorm,
                             BGRA8UnormSrgb,
                             RGB10A2Uint,
                             RGB10A2Unorm,
                             RG11B10Ufloat,
                             RGB9E5Ufloat,
                             RG32Float,
                             RG32Uint,
                             RG32Sint,
                             RGBA16Uint,
                             RGBA16Sint,
                             RGBA16Float,
                             RGBA32Float,
                             RGBA32Uint,
                             RGBA32Sint,
                             Stencil8,
                             Depth16Unorm,
                             Depth24Plus,
                             Depth24PlusStencil8,
                             Depth32Float,
                             Depth32FloatStencil8,
                             BC1RGBAUnorm,
                             BC1RGBAUnormSrgb,
                             BC2RGBAUnorm,
                             BC2RGBAUnormSrgb,
                             BC3RGBAUnorm,
                             BC3RGBAUnormSrgb,
                             BC4RUnorm,
                             BC4RSnorm,
                             BC5RGUnorm,
                             BC5RGSnorm,
                             BC6HRGBUfloat,
                             BC6HRGBFloat,
                             BC7RGBAUnorm,
                             BC7RGBAUnormSrgb,
                             ETC2RGB8Unorm,
                             ETC2RGB8UnormSrgb,
                             ETC2RGB8A1Unorm,
                             ETC2RGB8A1UnormSrgb,
                             ETC2RGBA8Unorm,
                             ETC2RGBA8UnormSrgb,
                             EACR11Unorm,
                             EACR11Snorm,
                             EACRG11Unorm,
                             EACRG11Snorm,
                             ASTC4x4Unorm,
                             ASTC4x4UnormSrgb,
                             ASTC5x4Unorm,
                             ASTC5x4UnormSrgb,
                             ASTC5x5Unorm,
                             ASTC5x5UnormSrgb,
                             ASTC6x5Unorm,
                             ASTC6x5UnormSrgb,
                             ASTC6x6Unorm,
                             ASTC6x6UnormSrgb,
                             ASTC8x5Unorm,
                             ASTC8x5UnormSrgb,
                             ASTC8x6Unorm,
                             ASTC8x6UnormSrgb,
                             ASTC8x8Unorm,
                             ASTC8x8UnormSrgb,
                             ASTC10x5Unorm,
                             ASTC10x5UnormSrgb,
                             ASTC10x6Unorm,
                             ASTC10x6UnormSrgb,
                             ASTC10x8Unorm,
                             ASTC10x8UnormSrgb,
                             ASTC10x10Unorm,
                             ASTC10x10UnormSrgb,
                             ASTC12x10Unorm,
                             ASTC12x10UnormSrgb,
                             ASTC12x12Unorm,
                             ASTC12x12UnormSrgb};
WGPU_MKW_ENUM(TextureSampleType){BindingNotUsed = 0, Undefined, Float, UnfilterableFloat, Depth, Sint, Uint};
WGPU_MKW_ENUM(TextureViewDimension){Undefined = 0, e1D, e2D, e2DArray, Cube, CubeArray, e3D};
WGPU_MKW_ENUM(VertexFormat){Uint8 = 1,   Uint8x2,   Uint8x4,   Sint8,    Sint8x2,   Sint8x4,   Unorm8,
                            Unorm8x2,    Unorm8x4,  Snorm8,    Snorm8x2, Snorm8x4,  Uint16,    Uint16x2,
                            Uint16x4,    Sint16,    Sint16x2,  Sint16x4, Unorm16,   Unorm16x2, Unorm16x4,
                            Snorm16,     Snorm16x2, Snorm16x4, Float16,  Float16x2, Float16x4, Float32,
                            Float32x2,   Float32x3, Float32x4, Uint32,   Uint32x2,  Uint32x3,  Uint32x4,
                            Sint32,      Sint32x2,  Sint32x3,  Sint32x4, Unorm10_10_10_2, Unorm8x4BGRA};
WGPU_MKW_ENUM(VertexStepMode){Undefined = 0, Vertex, Instance};
WGPU_MKW_ENUM(WaitStatus){Success = 1, TimedOut, Error};

#undef WGPU_MKW_ENUM

// Bitmask enums: Dawn's operators, plus `HasZeroOrOneBits`.
#define WGPU_MKW_BITMASK(Name)                                                                                         \
  constexpr Name operator|(Name a, Name b) { return Name(uint64_t(a) | uint64_t(b)); }                                 \
  constexpr Name operator&(Name a, Name b) { return Name(uint64_t(a) & uint64_t(b)); }                                 \
  constexpr Name operator^(Name a, Name b) { return Name(uint64_t(a) ^ uint64_t(b)); }                                 \
  constexpr Name operator~(Name a) { return Name(~uint64_t(a)); }                                                      \
  constexpr Name& operator|=(Name& a, Name b) { return a = a | b; }                                                    \
  constexpr Name& operator&=(Name& a, Name b) { return a = a & b; }                                                    \
  constexpr Name& operator^=(Name& a, Name b) { return a = a ^ b; }

enum class BufferUsage : uint64_t {
  None = 0,
  MapRead = 1 << 0,
  MapWrite = 1 << 1,
  CopySrc = 1 << 2,
  CopyDst = 1 << 3,
  Index = 1 << 4,
  Vertex = 1 << 5,
  Uniform = 1 << 6,
  Storage = 1 << 7,
  Indirect = 1 << 8,
  QueryResolve = 1 << 9,
};
WGPU_MKW_BITMASK(BufferUsage)
enum class ColorWriteMask : uint64_t { None = 0, Red = 1, Green = 2, Blue = 4, Alpha = 8, All = 15 };
WGPU_MKW_BITMASK(ColorWriteMask)
enum class MapMode : uint64_t { None = 0, Read = 1, Write = 2 };
WGPU_MKW_BITMASK(MapMode)
enum class ShaderStage : uint64_t { None = 0, Vertex = 1, Fragment = 2, Compute = 4 };
WGPU_MKW_BITMASK(ShaderStage)
enum class TextureUsage : uint64_t {
  None = 0,
  CopySrc = 1 << 0,
  CopyDst = 1 << 1,
  TextureBinding = 1 << 2,
  StorageBinding = 1 << 3,
  RenderAttachment = 1 << 4,
};
WGPU_MKW_BITMASK(TextureUsage)
#undef WGPU_MKW_BITMASK

template <class T>
constexpr bool HasZeroOrOneBits(T value) {
  const uint64_t bits = uint64_t(value);
  return (bits & (bits - 1)) == 0;
}

// ---------------------------------------------------------------------------------------
// Basic value types
// ---------------------------------------------------------------------------------------

struct StringView {
  const char* data = nullptr;
  size_t length = WGPU_STRLEN;

  constexpr StringView() noexcept = default;
  constexpr StringView(const char* s, size_t len) noexcept : data(s), length(len) {}
  constexpr StringView(const char* s) noexcept : data(s), length(WGPU_STRLEN) {}
  constexpr StringView(std::nullptr_t) noexcept : data(nullptr), length(WGPU_STRLEN) {}
  constexpr StringView(std::string_view s) noexcept : data(s.data()), length(s.size()) {}
  StringView(const WGPUStringView& s) noexcept : data(s.data), length(s.length) {}

  bool IsUndefined() const noexcept { return data == nullptr && length == WGPU_STRLEN; }
  operator std::string_view() const noexcept {
    if (data == nullptr) return {};
    return length == WGPU_STRLEN ? std::string_view(data) : std::string_view(data, length);
  }
  operator WGPUStringView() const noexcept { return {data, length}; }
};

struct ChainedStruct {
  ChainedStruct const* nextInChain = nullptr;
  SType sType = SType::Other;
};

struct Extent3D {
  uint32_t width = 0;
  uint32_t height = 1;
  uint32_t depthOrArrayLayers = 1;
};

struct Origin3D {
  uint32_t x = 0;
  uint32_t y = 0;
  uint32_t z = 0;
};

struct Color {
  double r = 0;
  double g = 0;
  double b = 0;
  double a = 0;
};

struct Future {
  uint64_t id = 0;
};

struct FutureWaitInfo {
  Future future;
  bool completed = false;
};

// Dawn's ConvertibleStatus: the result of calls that return Status, usable as a bool.
struct ConvertibleStatus {
  constexpr ConvertibleStatus(Status status) noexcept : status(status) {}
  constexpr operator Status() const noexcept { return status; }
  Status status;
};

// ---------------------------------------------------------------------------------------
// Handles
// ---------------------------------------------------------------------------------------

template <typename Derived, typename CType>
class ObjectBase {
public:
  ObjectBase() = default;
  ObjectBase(CType handle) : mHandle(handle) {
    if (mHandle != nullptr) Derived::WGPUAddRef(mHandle);
  }
  ~ObjectBase() {
    if (mHandle != nullptr) Derived::WGPURelease(mHandle);
  }
  ObjectBase(const ObjectBase& other) : ObjectBase(other.mHandle) {}
  ObjectBase(ObjectBase&& other) noexcept : mHandle(other.mHandle) { other.mHandle = nullptr; }
  Derived& operator=(const ObjectBase& other) {
    if (&other != this) {
      if (other.mHandle != nullptr) Derived::WGPUAddRef(other.mHandle);
      if (mHandle != nullptr) Derived::WGPURelease(mHandle);
      mHandle = other.mHandle;
    }
    return static_cast<Derived&>(*this);
  }
  Derived& operator=(ObjectBase&& other) noexcept {
    if (&other != this) {
      if (mHandle != nullptr) Derived::WGPURelease(mHandle);
      mHandle = other.mHandle;
      other.mHandle = nullptr;
    }
    return static_cast<Derived&>(*this);
  }
  Derived& operator=(std::nullptr_t) {
    if (mHandle != nullptr) Derived::WGPURelease(mHandle);
    mHandle = nullptr;
    return static_cast<Derived&>(*this);
  }

  bool operator==(std::nullptr_t) const { return mHandle == nullptr; }
  bool operator!=(std::nullptr_t) const { return mHandle != nullptr; }
  bool operator==(const ObjectBase& other) const { return mHandle == other.mHandle; }
  bool operator!=(const ObjectBase& other) const { return mHandle != other.mHandle; }
  explicit operator bool() const { return mHandle != nullptr; }

  CType Get() const { return mHandle; }
  CType MoveToCHandle() {
    CType result = mHandle;
    mHandle = nullptr;
    return result;
  }
  static Derived Acquire(CType handle) {
    Derived result;
    result.mHandle = handle;
    return result;
  }

protected:
  CType mHandle = nullptr;
};

#define WGPU_MKW_HANDLE_CLASS(Name)                                                                                    \
  class Name;                                                                                                          \
  using Name##CType = WGPU##Name;

WGPU_MKW_HANDLE_CLASS(Adapter)
WGPU_MKW_HANDLE_CLASS(BindGroup)
WGPU_MKW_HANDLE_CLASS(BindGroupLayout)
WGPU_MKW_HANDLE_CLASS(Buffer)
WGPU_MKW_HANDLE_CLASS(CommandBuffer)
WGPU_MKW_HANDLE_CLASS(CommandEncoder)
WGPU_MKW_HANDLE_CLASS(ComputePassEncoder)
WGPU_MKW_HANDLE_CLASS(ComputePipeline)
WGPU_MKW_HANDLE_CLASS(Device)
WGPU_MKW_HANDLE_CLASS(Instance)
WGPU_MKW_HANDLE_CLASS(PipelineLayout)
WGPU_MKW_HANDLE_CLASS(QuerySet)
WGPU_MKW_HANDLE_CLASS(Queue)
WGPU_MKW_HANDLE_CLASS(RenderPassEncoder)
WGPU_MKW_HANDLE_CLASS(RenderPipeline)
WGPU_MKW_HANDLE_CLASS(Sampler)
WGPU_MKW_HANDLE_CLASS(ShaderModule)
WGPU_MKW_HANDLE_CLASS(SharedFence)
WGPU_MKW_HANDLE_CLASS(SharedTextureMemory)
WGPU_MKW_HANDLE_CLASS(Surface)
WGPU_MKW_HANDLE_CLASS(Texture)
WGPU_MKW_HANDLE_CLASS(TextureView)
#undef WGPU_MKW_HANDLE_CLASS

#define WGPU_MKW_HANDLE_BODY(Name)                                                                                     \
public:                                                                                                                \
  using ObjectBase::ObjectBase;                                                                                        \
  using ObjectBase::operator=;                                                                                         \
                                                                                                                       \
private:                                                                                                               \
  friend ObjectBase<Name, WGPU##Name>;                                                                                 \
  static void WGPUAddRef(WGPU##Name handle) { wgpu##Name##AddRef(handle); }                                            \
  static void WGPURelease(WGPU##Name handle) { wgpu##Name##Release(handle); }                                          \
                                                                                                                       \
public:

// Descriptor types are taken by pointer in the handle methods below.
struct BindGroupDescriptor;
struct BindGroupLayoutDescriptor;
struct BufferDescriptor;
struct CommandBufferDescriptor;
struct CommandEncoderDescriptor;
struct ComputePassDescriptor;
struct ComputePipelineDescriptor;
struct Limits;
struct AdapterInfo;
struct PipelineLayoutDescriptor;
struct QuerySetDescriptor;
struct RenderPassDescriptor;
struct RenderPipelineDescriptor;
struct SamplerDescriptor;
struct ShaderModuleDescriptor;
struct TexelCopyBufferInfo;
struct TexelCopyBufferLayout;
struct TexelCopyTextureInfo;
struct TextureDescriptor;
struct TextureViewDescriptor;

// ---------------------------------------------------------------------------------------
// Handles (methods implemented by the GX2 backend)
// ---------------------------------------------------------------------------------------

class BindGroup : public ObjectBase<BindGroup, WGPUBindGroup> {
  WGPU_MKW_HANDLE_BODY(BindGroup)
};
class BindGroupLayout : public ObjectBase<BindGroupLayout, WGPUBindGroupLayout> {
  WGPU_MKW_HANDLE_BODY(BindGroupLayout)
};
class CommandBuffer : public ObjectBase<CommandBuffer, WGPUCommandBuffer> {
  WGPU_MKW_HANDLE_BODY(CommandBuffer)
};
class PipelineLayout : public ObjectBase<PipelineLayout, WGPUPipelineLayout> {
  WGPU_MKW_HANDLE_BODY(PipelineLayout)
};
class QuerySet : public ObjectBase<QuerySet, WGPUQuerySet> {
  WGPU_MKW_HANDLE_BODY(QuerySet)
  void Destroy() const;
};
class Sampler : public ObjectBase<Sampler, WGPUSampler> {
  WGPU_MKW_HANDLE_BODY(Sampler)
};
class ShaderModule : public ObjectBase<ShaderModule, WGPUShaderModule> {
  WGPU_MKW_HANDLE_BODY(ShaderModule)
};
class SharedFence : public ObjectBase<SharedFence, WGPUSharedFence> {
  WGPU_MKW_HANDLE_BODY(SharedFence)
};
class TextureView : public ObjectBase<TextureView, WGPUTextureView> {
  WGPU_MKW_HANDLE_BODY(TextureView)
};


using BufferMapCallback = std::function<void(MapAsyncStatus, StringView)>;
using QueueWorkDoneCallback = std::function<void(QueueWorkDoneStatus, StringView)>;

class Buffer : public ObjectBase<Buffer, WGPUBuffer> {
  WGPU_MKW_HANDLE_BODY(Buffer)

  template <typename F>
  Future MapAsync(MapMode mode, size_t offset, size_t size, CallbackMode callbackMode, F callback) const {
    return MapAsyncImpl(mode, offset, size, callbackMode, BufferMapCallback(std::move(callback)));
  }
  Future MapAsyncImpl(MapMode mode, size_t offset, size_t size, CallbackMode callbackMode,
                      BufferMapCallback callback) const;
  void* GetMappedRange(size_t offset = 0, size_t size = WGPU_WHOLE_MAP_SIZE) const;
  const void* GetConstMappedRange(size_t offset = 0, size_t size = WGPU_WHOLE_MAP_SIZE) const;
  void Unmap() const;
  void Destroy() const;
  uint64_t GetSize() const;
  BufferUsage GetUsage() const;
};

class Texture : public ObjectBase<Texture, WGPUTexture> {
  WGPU_MKW_HANDLE_BODY(Texture)

  TextureView CreateView(TextureViewDescriptor const* descriptor = nullptr) const;
  void Destroy() const;
  uint32_t GetWidth() const;
  uint32_t GetHeight() const;
  uint32_t GetDepthOrArrayLayers() const;
  uint32_t GetMipLevelCount() const;
  uint32_t GetSampleCount() const;
  TextureFormat GetFormat() const;
  TextureUsage GetUsage() const;
  TextureDimension GetDimension() const;
};

class RenderPipeline : public ObjectBase<RenderPipeline, WGPURenderPipeline> {
  WGPU_MKW_HANDLE_BODY(RenderPipeline)
  BindGroupLayout GetBindGroupLayout(uint32_t groupIndex) const;
};

class ComputePipeline : public ObjectBase<ComputePipeline, WGPUComputePipeline> {
  WGPU_MKW_HANDLE_BODY(ComputePipeline)
  BindGroupLayout GetBindGroupLayout(uint32_t groupIndex) const;
};

class RenderPassEncoder : public ObjectBase<RenderPassEncoder, WGPURenderPassEncoder> {
  WGPU_MKW_HANDLE_BODY(RenderPassEncoder)

  void SetPipeline(RenderPipeline const& pipeline) const;
  void SetBindGroup(uint32_t groupIndex, BindGroup const& group = nullptr, size_t dynamicOffsetCount = 0,
                    uint32_t const* dynamicOffsets = nullptr) const;
  void SetVertexBuffer(uint32_t slot, Buffer const& buffer, uint64_t offset = 0,
                       uint64_t size = WGPU_WHOLE_SIZE) const;
  void SetIndexBuffer(Buffer const& buffer, IndexFormat format, uint64_t offset = 0,
                      uint64_t size = WGPU_WHOLE_SIZE) const;
  void SetViewport(float x, float y, float width, float height, float minDepth, float maxDepth) const;
  void SetScissorRect(uint32_t x, uint32_t y, uint32_t width, uint32_t height) const;
  void SetBlendConstant(Color const* color) const;
  void SetStencilReference(uint32_t reference) const;
  void SetImmediates(uint32_t offset, void const* data, size_t size) const;
  void Draw(uint32_t vertexCount, uint32_t instanceCount = 1, uint32_t firstVertex = 0,
            uint32_t firstInstance = 0) const;
  void DrawIndexed(uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0,
                   int32_t baseVertex = 0, uint32_t firstInstance = 0) const;
  void PushDebugGroup(StringView label) const;
  void PopDebugGroup() const;
  void InsertDebugMarker(StringView label) const;
  void WriteTimestamp(QuerySet const& querySet, uint32_t queryIndex) const;
  void End() const;
};

class ComputePassEncoder : public ObjectBase<ComputePassEncoder, WGPUComputePassEncoder> {
  WGPU_MKW_HANDLE_BODY(ComputePassEncoder)

  void SetPipeline(ComputePipeline const& pipeline) const;
  void SetBindGroup(uint32_t groupIndex, BindGroup const& group = nullptr, size_t dynamicOffsetCount = 0,
                    uint32_t const* dynamicOffsets = nullptr) const;
  void SetImmediates(uint32_t offset, void const* data, size_t size) const;
  void DispatchWorkgroups(uint32_t x, uint32_t y = 1, uint32_t z = 1) const;
  void PushDebugGroup(StringView label) const;
  void PopDebugGroup() const;
  void InsertDebugMarker(StringView label) const;
  void End() const;
};

class CommandEncoder : public ObjectBase<CommandEncoder, WGPUCommandEncoder> {
  WGPU_MKW_HANDLE_BODY(CommandEncoder)

  RenderPassEncoder BeginRenderPass(RenderPassDescriptor const* descriptor) const;
  ComputePassEncoder BeginComputePass(ComputePassDescriptor const* descriptor = nullptr) const;
  void CopyBufferToBuffer(Buffer const& source, uint64_t sourceOffset, Buffer const& destination,
                          uint64_t destinationOffset, uint64_t size = WGPU_WHOLE_SIZE) const;
  void CopyBufferToTexture(TexelCopyBufferInfo const* source, TexelCopyTextureInfo const* destination,
                           Extent3D const* copySize) const;
  void CopyTextureToBuffer(TexelCopyTextureInfo const* source, TexelCopyBufferInfo const* destination,
                           Extent3D const* copySize) const;
  void CopyTextureToTexture(TexelCopyTextureInfo const* source, TexelCopyTextureInfo const* destination,
                            Extent3D const* copySize) const;
  void ClearBuffer(Buffer const& buffer, uint64_t offset = 0, uint64_t size = WGPU_WHOLE_SIZE) const;
  void ResolveQuerySet(QuerySet const& querySet, uint32_t firstQuery, uint32_t queryCount,
                       Buffer const& destination, uint64_t destinationOffset) const;
  void WriteTimestamp(QuerySet const& querySet, uint32_t queryIndex) const;
  void PushDebugGroup(StringView label) const;
  void PopDebugGroup() const;
  void InsertDebugMarker(StringView label) const;
  CommandBuffer Finish(CommandBufferDescriptor const* descriptor = nullptr) const;
};

class Queue : public ObjectBase<Queue, WGPUQueue> {
  WGPU_MKW_HANDLE_BODY(Queue)

  void Submit(size_t commandCount, CommandBuffer const* commands) const;
  void WriteBuffer(Buffer const& buffer, uint64_t bufferOffset, void const* data, size_t size) const;
  void WriteTexture(TexelCopyTextureInfo const* destination, void const* data, size_t dataSize,
                    TexelCopyBufferLayout const* dataLayout, Extent3D const* writeSize) const;
  template <typename F>
  Future OnSubmittedWorkDone(CallbackMode callbackMode, F callback) const {
    return OnSubmittedWorkDoneImpl(callbackMode, QueueWorkDoneCallback(std::move(callback)));
  }
  Future OnSubmittedWorkDoneImpl(CallbackMode callbackMode, QueueWorkDoneCallback callback) const;
};

class Device : public ObjectBase<Device, WGPUDevice> {
  WGPU_MKW_HANDLE_BODY(Device)

  BindGroup CreateBindGroup(BindGroupDescriptor const* descriptor) const;
  BindGroupLayout CreateBindGroupLayout(BindGroupLayoutDescriptor const* descriptor) const;
  Buffer CreateBuffer(BufferDescriptor const* descriptor) const;
  CommandEncoder CreateCommandEncoder(CommandEncoderDescriptor const* descriptor = nullptr) const;
  ComputePipeline CreateComputePipeline(ComputePipelineDescriptor const* descriptor) const;
  PipelineLayout CreatePipelineLayout(PipelineLayoutDescriptor const* descriptor) const;
  QuerySet CreateQuerySet(QuerySetDescriptor const* descriptor) const;
  RenderPipeline CreateRenderPipeline(RenderPipelineDescriptor const* descriptor) const;
  Sampler CreateSampler(SamplerDescriptor const* descriptor = nullptr) const;
  ShaderModule CreateShaderModule(ShaderModuleDescriptor const* descriptor) const;
  Texture CreateTexture(TextureDescriptor const* descriptor) const;
  Queue GetQueue() const;
  bool HasFeature(FeatureName feature) const;
  ConvertibleStatus GetLimits(Limits* limits) const;
  ConvertibleStatus GetAdapterInfo(AdapterInfo* info) const;
  void Tick() const;
  void Destroy() const;
};

class Instance : public ObjectBase<Instance, WGPUInstance> {
  WGPU_MKW_HANDLE_BODY(Instance)

  WaitStatus WaitAny(Future future, uint64_t timeoutNS) const;
  WaitStatus WaitAny(size_t futureCount, FutureWaitInfo* futures, uint64_t timeoutNS) const;
  void ProcessEvents() const;
};

class Adapter : public ObjectBase<Adapter, WGPUAdapter> {
  WGPU_MKW_HANDLE_BODY(Adapter)
};
class Surface : public ObjectBase<Surface, WGPUSurface> {
  WGPU_MKW_HANDLE_BODY(Surface)
};
class SharedTextureMemory : public ObjectBase<SharedTextureMemory, WGPUSharedTextureMemory> {
  WGPU_MKW_HANDLE_BODY(SharedTextureMemory)
};

#undef WGPU_MKW_HANDLE_BODY

// ---------------------------------------------------------------------------------------
// Descriptors (need the handle declarations above; handle members are complete below)
// ---------------------------------------------------------------------------------------

struct TextureComponentSwizzle {
  ComponentSwizzle r = ComponentSwizzle::Undefined;
  ComponentSwizzle g = ComponentSwizzle::Undefined;
  ComponentSwizzle b = ComponentSwizzle::Undefined;
  ComponentSwizzle a = ComponentSwizzle::Undefined;
};

struct TextureComponentSwizzleDescriptor : ChainedStruct {
  TextureComponentSwizzleDescriptor() { sType = SType::TextureComponentSwizzleDescriptor; }
  TextureComponentSwizzle swizzle;
};

struct ShaderSourceWGSL : ChainedStruct {
  struct Init {
    ChainedStruct const* nextInChain = nullptr;
    StringView code;
  };
  ShaderSourceWGSL() { sType = SType::ShaderSourceWGSL; }
  ShaderSourceWGSL(Init&& init) : code(init.code) {
    sType = SType::ShaderSourceWGSL;
    nextInChain = init.nextInChain;
  }
  StringView code;
};

// Our own chained source: a CafeGLSL-compatible GLSL program, which the GX2 backend
// compiles. Aurora's WGSL generators get GLSL siblings that fill this in instead.
struct ShaderSourceGLSL : ChainedStruct {
  ShaderSourceGLSL() { sType = SType::Other; }
  StringView vertexCode;
  StringView fragmentCode;
};

struct TextureDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  TextureUsage usage = TextureUsage::None;
  TextureDimension dimension = TextureDimension::e2D;
  Extent3D size;
  TextureFormat format = TextureFormat::Undefined;
  uint32_t mipLevelCount = 1;
  uint32_t sampleCount = 1;
  size_t viewFormatCount = 0;
  TextureFormat const* viewFormats = nullptr;
};

struct TextureViewDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  TextureFormat format = TextureFormat::Undefined;
  TextureViewDimension dimension = TextureViewDimension::Undefined;
  uint32_t baseMipLevel = 0;
  uint32_t mipLevelCount = WGPU_MIP_LEVEL_COUNT_UNDEFINED;
  uint32_t baseArrayLayer = 0;
  uint32_t arrayLayerCount = WGPU_ARRAY_LAYER_COUNT_UNDEFINED;
  TextureAspect aspect = TextureAspect::All;
  TextureUsage usage = TextureUsage::None;
};

struct SamplerDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  AddressMode addressModeU = AddressMode::ClampToEdge;
  AddressMode addressModeV = AddressMode::ClampToEdge;
  AddressMode addressModeW = AddressMode::ClampToEdge;
  FilterMode magFilter = FilterMode::Nearest;
  FilterMode minFilter = FilterMode::Nearest;
  MipmapFilterMode mipmapFilter = MipmapFilterMode::Nearest;
  float lodMinClamp = 0.f;
  float lodMaxClamp = 32.f;
  CompareFunction compare = CompareFunction::Undefined;
  uint16_t maxAnisotropy = 1;
};

struct BufferDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  BufferUsage usage = BufferUsage::None;
  uint64_t size = 0;
  bool mappedAtCreation = false;
};

struct BufferBindingLayout {
  ChainedStruct const* nextInChain = nullptr;
  BufferBindingType type = BufferBindingType::Undefined;
  bool hasDynamicOffset = false;
  uint64_t minBindingSize = 0;
};

struct SamplerBindingLayout {
  ChainedStruct const* nextInChain = nullptr;
  SamplerBindingType type = SamplerBindingType::Undefined;
};

struct TextureBindingLayout {
  ChainedStruct const* nextInChain = nullptr;
  TextureSampleType sampleType = TextureSampleType::Undefined;
  TextureViewDimension viewDimension = TextureViewDimension::Undefined;
  bool multisampled = false;
};

struct StorageTextureBindingLayout {
  ChainedStruct const* nextInChain = nullptr;
  StorageTextureAccess access = StorageTextureAccess::Undefined;
  TextureFormat format = TextureFormat::Undefined;
  TextureViewDimension viewDimension = TextureViewDimension::Undefined;
};

struct BindGroupLayoutEntry {
  ChainedStruct const* nextInChain = nullptr;
  uint32_t binding = 0;
  ShaderStage visibility = ShaderStage::None;
  uint32_t bindingArraySize = 0;
  BufferBindingLayout buffer = {nullptr, BufferBindingType::BindingNotUsed, false, 0};
  SamplerBindingLayout sampler = {nullptr, SamplerBindingType::BindingNotUsed};
  TextureBindingLayout texture = {nullptr, TextureSampleType::BindingNotUsed, TextureViewDimension::Undefined, false};
  StorageTextureBindingLayout storageTexture = {nullptr, StorageTextureAccess::BindingNotUsed,
                                                TextureFormat::Undefined, TextureViewDimension::Undefined};
};

struct BindGroupLayoutDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  size_t entryCount = 0;
  BindGroupLayoutEntry const* entries = nullptr;
};

struct BindGroupEntry {
  ChainedStruct const* nextInChain = nullptr;
  uint32_t binding = 0;
  Buffer buffer;
  uint64_t offset = 0;
  uint64_t size = WGPU_WHOLE_SIZE;
  Sampler sampler;
  TextureView textureView;
};

struct BindGroupDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  BindGroupLayout layout;
  size_t entryCount = 0;
  BindGroupEntry const* entries = nullptr;
};

struct PipelineLayoutDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  size_t bindGroupLayoutCount = 0;
  BindGroupLayout const* bindGroupLayouts = nullptr;
  uint32_t immediateSize = 0;
};

struct ShaderModuleDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
};

struct ConstantEntry {
  ChainedStruct const* nextInChain = nullptr;
  StringView key;
  double value = 0;
};

struct VertexAttribute {
  ChainedStruct const* nextInChain = nullptr;
  VertexFormat format = {};
  uint64_t offset = 0;
  uint32_t shaderLocation = 0;
};

struct VertexBufferLayout {
  ChainedStruct const* nextInChain = nullptr;
  VertexStepMode stepMode = VertexStepMode::Undefined;
  uint64_t arrayStride = 0;
  size_t attributeCount = 0;
  VertexAttribute const* attributes = nullptr;
};

struct VertexState {
  ChainedStruct const* nextInChain = nullptr;
  ShaderModule module;
  StringView entryPoint;
  size_t constantCount = 0;
  ConstantEntry const* constants = nullptr;
  size_t bufferCount = 0;
  VertexBufferLayout const* buffers = nullptr;
};

struct PrimitiveState {
  ChainedStruct const* nextInChain = nullptr;
  PrimitiveTopology topology = PrimitiveTopology::TriangleList;
  IndexFormat stripIndexFormat = IndexFormat::Undefined;
  FrontFace frontFace = FrontFace::CCW;
  CullMode cullMode = CullMode::None;
  bool unclippedDepth = false;
};

struct StencilFaceState {
  CompareFunction compare = CompareFunction::Always;
  StencilOperation failOp = StencilOperation::Keep;
  StencilOperation depthFailOp = StencilOperation::Keep;
  StencilOperation passOp = StencilOperation::Keep;
};

// Dawn's OptionalBool member type accepts plain bools.
struct OptionalBoolValue {
  constexpr OptionalBoolValue() noexcept = default;
  constexpr OptionalBoolValue(bool value) noexcept : value(value ? OptionalBool::True : OptionalBool::False) {}
  constexpr OptionalBoolValue(OptionalBool value) noexcept : value(value) {}
  constexpr operator OptionalBool() const noexcept { return value; }
  OptionalBool value = OptionalBool::Undefined;
};

struct DepthStencilState {
  ChainedStruct const* nextInChain = nullptr;
  TextureFormat format = TextureFormat::Undefined;
  OptionalBoolValue depthWriteEnabled;
  CompareFunction depthCompare = CompareFunction::Undefined;
  StencilFaceState stencilFront;
  StencilFaceState stencilBack;
  uint32_t stencilReadMask = 0xFFFFFFFF;
  uint32_t stencilWriteMask = 0xFFFFFFFF;
  int32_t depthBias = 0;
  float depthBiasSlopeScale = 0.f;
  float depthBiasClamp = 0.f;
};

struct MultisampleState {
  ChainedStruct const* nextInChain = nullptr;
  uint32_t count = 1;
  uint32_t mask = 0xFFFFFFFF;
  bool alphaToCoverageEnabled = false;
};

struct BlendComponent {
  BlendOperation operation = BlendOperation::Add;
  BlendFactor srcFactor = BlendFactor::One;
  BlendFactor dstFactor = BlendFactor::Zero;
};

struct BlendState {
  BlendComponent color;
  BlendComponent alpha;
};

struct ColorTargetState {
  ChainedStruct const* nextInChain = nullptr;
  TextureFormat format = TextureFormat::Undefined;
  BlendState const* blend = nullptr;
  ColorWriteMask writeMask = ColorWriteMask::All;
};

struct FragmentState {
  ChainedStruct const* nextInChain = nullptr;
  ShaderModule module;
  StringView entryPoint;
  size_t constantCount = 0;
  ConstantEntry const* constants = nullptr;
  size_t targetCount = 0;
  ColorTargetState const* targets = nullptr;
};

struct RenderPipelineDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  PipelineLayout layout;
  VertexState vertex;
  PrimitiveState primitive;
  DepthStencilState const* depthStencil = nullptr;
  MultisampleState multisample;
  FragmentState const* fragment = nullptr;
};

struct ComputeState {
  ChainedStruct const* nextInChain = nullptr;
  ShaderModule module;
  StringView entryPoint;
  size_t constantCount = 0;
  ConstantEntry const* constants = nullptr;
};

struct ComputePipelineDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  PipelineLayout layout;
  ComputeState compute;
};

struct RenderPassColorAttachment {
  ChainedStruct const* nextInChain = nullptr;
  TextureView view;
  uint32_t depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
  TextureView resolveTarget;
  LoadOp loadOp = LoadOp::Undefined;
  StoreOp storeOp = StoreOp::Undefined;
  Color clearValue;
};

struct RenderPassDepthStencilAttachment {
  ChainedStruct const* nextInChain = nullptr;
  TextureView view;
  LoadOp depthLoadOp = LoadOp::Undefined;
  StoreOp depthStoreOp = StoreOp::Undefined;
  float depthClearValue = NAN;
  bool depthReadOnly = false;
  LoadOp stencilLoadOp = LoadOp::Undefined;
  StoreOp stencilStoreOp = StoreOp::Undefined;
  uint32_t stencilClearValue = 0;
  bool stencilReadOnly = false;
};

struct PassTimestampWrites {
  ChainedStruct const* nextInChain = nullptr;
  QuerySet querySet;
  uint32_t beginningOfPassWriteIndex = WGPU_QUERY_SET_INDEX_UNDEFINED;
  uint32_t endOfPassWriteIndex = WGPU_QUERY_SET_INDEX_UNDEFINED;
};

struct RenderPassDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  size_t colorAttachmentCount = 0;
  RenderPassColorAttachment const* colorAttachments = nullptr;
  RenderPassDepthStencilAttachment const* depthStencilAttachment = nullptr;
  QuerySet occlusionQuerySet;
  PassTimestampWrites const* timestampWrites = nullptr;
};

struct ComputePassDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  PassTimestampWrites const* timestampWrites = nullptr;
};

struct TexelCopyBufferLayout {
  uint64_t offset = 0;
  uint32_t bytesPerRow = WGPU_COPY_STRIDE_UNDEFINED;
  uint32_t rowsPerImage = WGPU_COPY_STRIDE_UNDEFINED;
};

struct TexelCopyBufferInfo {
  TexelCopyBufferLayout layout;
  Buffer buffer;
};

struct TexelCopyTextureInfo {
  Texture texture;
  uint32_t mipLevel = 0;
  Origin3D origin;
  TextureAspect aspect = TextureAspect::All;
};

struct CommandEncoderDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
};

struct CommandBufferDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
};

struct QuerySetDescriptor {
  ChainedStruct const* nextInChain = nullptr;
  StringView label;
  QueryType type = QueryType::Timestamp;
  uint32_t count = 0;
};

struct Limits {
  ChainedStruct const* nextInChain = nullptr;
  uint32_t maxTextureDimension1D = 8192;
  uint32_t maxTextureDimension2D = 8192;
  uint32_t maxTextureDimension3D = 2048;
  uint32_t maxTextureArrayLayers = 256;
  uint32_t maxBindGroups = 4;
  uint32_t maxBindGroupsPlusVertexBuffers = 24;
  uint32_t maxBindingsPerBindGroup = 1000;
  uint32_t maxDynamicUniformBuffersPerPipelineLayout = 8;
  uint32_t maxDynamicStorageBuffersPerPipelineLayout = 4;
  uint32_t maxSampledTexturesPerShaderStage = 16;
  uint32_t maxSamplersPerShaderStage = 16;
  uint32_t maxStorageBuffersPerShaderStage = 8;
  uint32_t maxStorageTexturesPerShaderStage = 4;
  uint32_t maxUniformBuffersPerShaderStage = 12;
  uint64_t maxUniformBufferBindingSize = 65536;
  uint64_t maxStorageBufferBindingSize = 134217728;
  uint32_t minUniformBufferOffsetAlignment = 256;
  uint32_t minStorageBufferOffsetAlignment = 256;
  uint32_t maxVertexBuffers = 8;
  uint64_t maxBufferSize = 268435456;
  uint32_t maxVertexAttributes = 16;
  uint32_t maxVertexBufferArrayStride = 2048;
  uint32_t maxInterStageShaderVariables = 16;
  uint32_t maxColorAttachments = 8;
  uint32_t maxColorAttachmentBytesPerSample = 32;
  uint32_t maxComputeWorkgroupStorageSize = 16384;
  uint32_t maxComputeInvocationsPerWorkgroup = 256;
  uint32_t maxComputeWorkgroupSizeX = 256;
  uint32_t maxComputeWorkgroupSizeY = 256;
  uint32_t maxComputeWorkgroupSizeZ = 64;
  uint32_t maxComputeWorkgroupsPerDimension = 65535;
  uint32_t maxImmediateSize = 0;
};

struct AdapterInfo {
  ChainedStruct const* nextInChain = nullptr;
  StringView vendor;
  StringView architecture;
  StringView device;
  StringView description;
  BackendType backendType = BackendType::Undefined;
  AdapterType adapterType = AdapterType::Unknown;
  uint32_t vendorID = 0;
  uint32_t deviceID = 0;
  uint32_t subgroupMinSize = 0;
  uint32_t subgroupMaxSize = 0;
};


// Presentation-side types Aurora keeps in shared headers; the GX2 backend presents on its own.
struct SurfaceConfiguration {
  ChainedStruct const* nextInChain = nullptr;
  Device device;
  TextureFormat format = TextureFormat::Undefined;
  TextureUsage usage = TextureUsage::RenderAttachment;
  uint32_t width = 0;
  uint32_t height = 0;
  size_t viewFormatCount = 0;
  TextureFormat const* viewFormats = nullptr;
  CompositeAlphaMode alphaMode = CompositeAlphaMode::Auto;
  PresentMode presentMode = PresentMode::Undefined;
};

} // namespace wgpu
