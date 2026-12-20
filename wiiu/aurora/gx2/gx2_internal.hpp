#pragma once
// Internals of the GX2 implementation of the WebGPU subset Aurora uses (see
// ../compat/webgpu/webgpu_cpp.h).
//
// Model:
//   * Every WebGPU object is a reference-counted *Impl struct. Members that refer to other
//     objects hold wgpu:: handles, so lifetimes follow the usual WebGPU rules.
//   * Buffers are plain MEM2 memory: the CPU and the GPU share it, so mapping is a pointer.
//   * Command encoders record into a list of commands. Queue::Submit hands command buffers
//     to one GX2 thread, pinned to a core, which owns the GX2 context and is the only
//     thread that calls GX2. Aurora's render worker records; the GX2 thread executes.
//   * Each submit gets a serial. It completes once the GX2 thread has executed it and the
//     GPU has retired the timestamp of its flush. Buffer mappings wait on those serials.

#include <webgpu/webgpu_cpp.h>

#include <gx2/context.h>
#include <gx2/enum.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/surface.h>
#include <gx2/texture.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <variant>
#include <vector>

namespace mkw::gx2 {

// Waits until pred() holds. In Cemu, a thread blocked in std::condition_variable::wait can
// miss a notify that races with it going to sleep (seen as frames taking exactly a timeout
// and as a "hung" shader compiler), so this re-checks every millisecond instead.
template <typename Pred>
void wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock, Pred pred) {
  while (!pred()) {
    cv.wait_for(lock, std::chrono::milliseconds{1});
  }
}

struct Object {
  std::atomic<int32_t> refs{1};
  virtual ~Object() = default;
};

void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// Logs `what` the first `limit` times only (unimplemented paths hit every frame).
void log_unimplemented(const char* what, uint32_t limit = 4);

void* alloc_gpu(size_t size, size_t alignment);
// Returns GPU-visible memory once all work submitted so far has completed.
void free_gpu(void* ptr);
// Returns it at once: only for memory the GPU no longer uses (shutdown).
void free_gpu_now(void* ptr);

// --- GX2 thread (gx2_system.cpp) ---------------------------------------------------------

struct Command;
using CommandList = std::vector<Command>;

// Starts the GX2 thread, which initialises GX2 and the TV/GamePad scan buffers.
bool start();
void stop();
// ProcUI hooks: the foreground was released (blocks until the GX2 thread is parked) or
// acquired again. Registered by register_procui_callbacks().
void on_foreground_release();
void on_foreground_acquire();

// Queues command lists for execution; returns the submit serial. `prepare` runs with the
// serial and the lists before the GX2 thread can see them.
uint64_t submit(std::vector<CommandList> lists, const std::function<void(uint64_t, const std::vector<CommandList>&)>& prepare = {});
uint64_t last_submit_serial() noexcept;
uint64_t completed_serial() noexcept;
// Runs `callback` once `serial` has completed: immediately on this thread when it already
// has, else on the GX2 thread (Dawn's AllowSpontaneous) or in process_events().
void when_complete(uint64_t serial, std::function<void()> callback);
void process_events();
// Blocks until every submit so far has completed.
void wait_idle();

struct Counters {
  std::atomic<uint64_t> submits{0}, presents{0}, renderPasses{0}, draws{0}, skippedDraws{0};
};
extern Counters g_counters;

// --- Format helpers (gx2_objects.cpp) ----------------------------------------------------

struct FormatInfo {
  GX2SurfaceFormat surface;
  uint32_t blockSize;  // texel block edge (4 for BCn, else 1)
  uint32_t blockBytes; // bytes per block
  bool depth;
  bool stencil;
  uint32_t compMap; // GX2_COMP_MAP for sampling
};
bool format_info(wgpu::TextureFormat format, FormatInfo& out) noexcept;

} // namespace mkw::gx2

// --- Objects -----------------------------------------------------------------------------

struct WGPUAdapterImpl : mkw::gx2::Object {};
struct WGPUInstanceImpl : mkw::gx2::Object {};
struct WGPUSurfaceImpl : mkw::gx2::Object {};
struct WGPUSharedFenceImpl : mkw::gx2::Object {};
struct WGPUSharedTextureMemoryImpl : mkw::gx2::Object {};
struct WGPUQuerySetImpl : mkw::gx2::Object {
  wgpu::QueryType type;
  uint32_t count = 0;
};
struct WGPUDeviceImpl : mkw::gx2::Object {};
struct WGPUQueueImpl : mkw::gx2::Object {};

struct WGPUBufferImpl : mkw::gx2::Object {
  ~WGPUBufferImpl() override;
  uint8_t* data = nullptr;
  uint64_t size = 0;
  wgpu::BufferUsage usage = wgpu::BufferUsage::None;
  // Serial of the last submit that reads or writes this buffer.
  std::atomic<uint64_t> lastSubmit{0};
  std::atomic<bool> mapped{false};
  std::string label;
};

struct WGPUTextureImpl : mkw::gx2::Object {
  ~WGPUTextureImpl() override;
  wgpu::TextureDescriptor desc; // label and viewFormats not kept
  mkw::gx2::FormatInfo info{};
  // One allocation, shared by every GX2 view of the texture.
  GX2Surface surface{};
  bool renderable = false;
  std::string label;
  // Set by the GX2 thread once it invalidated the GPU caches for this memory (see
  // bind_render_pipeline): GX2Invalidate writes to the command buffer, so only that thread
  // may call it.
  bool gpuCachesInvalidated = false;
};

struct WGPUTextureViewImpl : mkw::gx2::Object {
  wgpu::Texture texture;
  wgpu::TextureFormat format = wgpu::TextureFormat::Undefined;
  wgpu::TextureViewDimension dimension = wgpu::TextureViewDimension::e2D;
  wgpu::TextureAspect aspect = wgpu::TextureAspect::All;
  uint32_t baseMipLevel = 0;
  uint32_t mipLevelCount = 1;
  uint32_t baseArrayLayer = 0;
  uint32_t arrayLayerCount = 1;
  // Present when the texture has the matching usage.
  bool hasColor = false, hasDepth = false, hasTexture = false;
  GX2ColorBuffer color{};
  GX2DepthBuffer depth{};
  GX2Texture gx2Texture{};
};

struct WGPUSamplerImpl : mkw::gx2::Object {
  wgpu::SamplerDescriptor desc;
  GX2Sampler sampler{};
};

struct WGPUBindGroupLayoutImpl : mkw::gx2::Object {
  std::vector<wgpu::BindGroupLayoutEntry> entries;
};

struct WGPUBindGroupImpl : mkw::gx2::Object {
  struct Entry {
    uint32_t binding = 0;
    wgpu::Buffer buffer;
    uint64_t offset = 0;
    uint64_t size = 0;
    wgpu::Sampler sampler;
    wgpu::TextureView textureView;
  };
  wgpu::BindGroupLayout layout;
  std::vector<Entry> entries;
};

struct WGPUPipelineLayoutImpl : mkw::gx2::Object {
  std::vector<wgpu::BindGroupLayout> bindGroupLayouts;
};

struct WGPUShaderModuleImpl : mkw::gx2::Object {
  std::string label;
  std::string wgsl; // translated to GLSL per pipeline (see gx2_pipeline.cpp)
};

namespace mkw::gx2 {
// A uniform block a pipeline's shaders read, and where its data comes from at draw time.
struct UniformBlockBinding {
  enum class Source : uint8_t {
    Uniform,    // a var<uniform> buffer binding (with its dynamic offset)
    Window,     // a window on a storage buffer binding, rebased per draw
    Immediates, // the pipeline's immediate data
  };
  Source source = Source::Uniform;
  bool pixel = false;    // pixel shader, else vertex shader
  uint32_t location = 0; // GX2 uniform block slot
  uint32_t group = 0, binding = 0;
  int32_t immOffset = -1; // Window: immediate field it starts from, -1 = buffer start
  uint32_t immUnit = 1;
  uint32_t size = 0; // bytes the shader declares
};
struct SamplerBinding {
  bool pixel = false;
  uint32_t location = 0;
  uint32_t textureGroup = 0, textureBinding = 0;
  uint32_t samplerGroup = 0, samplerBinding = UINT32_MAX; // UINT32_MAX: default sampler
};
struct VertexBufferBinding {
  uint32_t slot = 0;
  uint32_t stride = 0;
};
// The arrays and names a GX2 shader struct points at, owned by the pipeline. Filled from the
// shader cache (gx2_pipeline.cpp), whether the shaders were just compiled or loaded from SD.
struct ShaderStorage {
  std::deque<std::string> names;
  std::vector<GX2UniformBlock> uniformBlocks;
  std::vector<GX2UniformInitialValue> initialValues;
  std::vector<GX2LoopVar> loopVars;
  std::vector<GX2SamplerVar> samplerVars;
  std::vector<GX2AttribVar> attribVars;
};
struct BlendTarget {
  bool enable = false;
  GX2BlendMode colorSrc = GX2_BLEND_MODE_ONE, colorDst = GX2_BLEND_MODE_ZERO;
  GX2BlendCombineMode colorOp = GX2_BLEND_COMBINE_MODE_ADD;
  GX2BlendMode alphaSrc = GX2_BLEND_MODE_ONE, alphaDst = GX2_BLEND_MODE_ZERO;
  GX2BlendCombineMode alphaOp = GX2_BLEND_COMBINE_MODE_ADD;
  GX2ChannelMask mask = GX2_CHANNEL_MASK_RGBA;
};
} // namespace mkw::gx2

struct WGPURenderPipelineImpl : mkw::gx2::Object {
  ~WGPURenderPipelineImpl() override;
  std::string label;
  wgpu::PipelineLayout layout;
  wgpu::PrimitiveTopology topology = wgpu::PrimitiveTopology::TriangleList;
  // Set once CafeGLSL compiled the shaders; draws with a pipeline that failed are skipped.
  bool runnable = false;
  // See WGPUTextureImpl::gpuCachesInvalidated.
  mutable bool gpuCachesInvalidated = false;

  GX2ShaderMode shaderMode = GX2_SHADER_MODE_UNIFORM_BLOCK;
  GX2VertexShader vertexShader{}; // program points at vertexProgram
  GX2PixelShader pixelShader{};
  mkw::gx2::ShaderStorage vertexStorage, pixelStorage;
  void* vertexProgram = nullptr; // 256-byte aligned MEM2 copies of the shader programs
  void* pixelProgram = nullptr;
  GX2FetchShader fetchShader{};
  void* fetchProgram = nullptr;
  std::vector<mkw::gx2::UniformBlockBinding> uniformBlocks;
  std::vector<mkw::gx2::SamplerBinding> samplers;
  std::vector<mkw::gx2::VertexBufferBinding> vertexBuffers;
  uint32_t immediateSize = 0;

  GX2PrimitiveMode primitive = GX2_PRIMITIVE_MODE_TRIANGLES;
  GX2FrontFace frontFace = GX2_FRONT_FACE_CCW;
  bool cullFront = false, cullBack = false;
  bool depthTest = false, depthWrite = false;
  GX2CompareFunction depthCompare = GX2_COMPARE_FUNC_ALWAYS;
  uint32_t targetCount = 0;
  mkw::gx2::BlendTarget targets[8];
};

struct WGPUComputePipelineImpl : mkw::gx2::Object {
  std::string label;
};

struct WGPUCommandBufferImpl : mkw::gx2::Object {
  mkw::gx2::CommandList commands;
};

struct WGPUCommandEncoderImpl : mkw::gx2::Object {
  mkw::gx2::CommandList commands;
  bool finished = false;
};

struct WGPURenderPassEncoderImpl : mkw::gx2::Object {
  WGPUCommandEncoderImpl* encoder = nullptr; // holds a reference
  ~WGPURenderPassEncoderImpl() override;
};

struct WGPUComputePassEncoderImpl : mkw::gx2::Object {
  WGPUCommandEncoderImpl* encoder = nullptr; // holds a reference
  ~WGPUComputePassEncoderImpl() override;
};

// --- Commands ----------------------------------------------------------------------------

namespace mkw::gx2 {

namespace cmd {
struct BeginRenderPass {
  struct Color {
    wgpu::TextureView view;
    wgpu::TextureView resolveTarget;
    wgpu::LoadOp loadOp;
    wgpu::Color clear;
  };
  std::vector<Color> colors;
  wgpu::TextureView depthView;
  wgpu::LoadOp depthLoadOp = wgpu::LoadOp::Undefined;
  float depthClear = 1.f;
  wgpu::LoadOp stencilLoadOp = wgpu::LoadOp::Undefined;
  uint32_t stencilClear = 0;
};
struct EndRenderPass {};
struct SetPipeline {
  wgpu::RenderPipeline pipeline;
};
struct SetBindGroup {
  uint32_t index;
  wgpu::BindGroup group;
  std::vector<uint32_t> dynamicOffsets;
};
struct SetVertexBuffer {
  uint32_t slot;
  wgpu::Buffer buffer;
  uint64_t offset, size;
};
struct SetIndexBuffer {
  wgpu::Buffer buffer;
  wgpu::IndexFormat format;
  uint64_t offset, size;
};
struct SetViewport {
  float x, y, width, height, minDepth, maxDepth;
};
struct SetScissor {
  uint32_t x, y, width, height;
};
struct SetBlendConstant {
  wgpu::Color color;
};
struct SetStencilReference {
  uint32_t reference;
};
struct SetImmediates {
  uint32_t offset;
  std::vector<uint8_t> data;
};
struct Draw {
  uint32_t vertexCount, instanceCount, firstVertex, firstInstance;
};
struct DrawIndexed {
  uint32_t indexCount, instanceCount, firstIndex;
  int32_t baseVertex;
  uint32_t firstInstance;
};
struct Dispatch {
  uint32_t x, y, z;
};
struct CopyBufferToBuffer {
  wgpu::Buffer src;
  uint64_t srcOffset;
  wgpu::Buffer dst;
  uint64_t dstOffset;
  uint64_t size;
};
struct WriteBuffer { // Queue::WriteBuffer: the data travels with the command
  wgpu::Buffer dst;
  uint64_t offset;
  std::vector<uint8_t> data;
};
struct CopyBufferToTexture {
  wgpu::TexelCopyBufferInfo src;
  wgpu::TexelCopyTextureInfo dst;
  wgpu::Extent3D size;
};
struct WriteTexture { // Queue::WriteTexture
  wgpu::TexelCopyTextureInfo dst;
  wgpu::TexelCopyBufferLayout layout;
  wgpu::Extent3D size;
  std::vector<uint8_t> data;
};
struct CopyTextureToBuffer {
  wgpu::TexelCopyTextureInfo src;
  wgpu::TexelCopyBufferInfo dst;
  wgpu::Extent3D size;
};
struct CopyTextureToTexture {
  wgpu::TexelCopyTextureInfo src;
  wgpu::TexelCopyTextureInfo dst;
  wgpu::Extent3D size;
};
struct ClearBuffer {
  wgpu::Buffer buffer;
  uint64_t offset, size;
};
// Our own: show a colour texture on the TV and the GamePad (see present.hpp).
struct Present {
  wgpu::Texture source;
};
} // namespace cmd

struct Command
    : std::variant<cmd::BeginRenderPass, cmd::EndRenderPass, cmd::SetPipeline, cmd::SetBindGroup,
                   cmd::SetVertexBuffer, cmd::SetIndexBuffer, cmd::SetViewport, cmd::SetScissor,
                   cmd::SetBlendConstant, cmd::SetStencilReference, cmd::SetImmediates, cmd::Draw, cmd::DrawIndexed, cmd::Dispatch,
                   cmd::CopyBufferToBuffer, cmd::WriteBuffer, cmd::CopyBufferToTexture, cmd::WriteTexture,
                   cmd::CopyTextureToBuffer, cmd::CopyTextureToTexture, cmd::ClearBuffer, cmd::Present> {
  using variant::variant;
};

// Executes one command list on the GX2 thread (gx2_commands.cpp).
void execute(const CommandList& list);

// --- Pipelines (gx2_pipeline.cpp) ----------------------------------------------------------

// Compiles the pipeline's WGSL through the translator and CafeGLSL; sets `runnable`.
void build_render_pipeline(WGPURenderPipelineImpl& pipeline, const wgpu::RenderPipelineDescriptor& descriptor);
// Binds the shaders and the fixed-function state of a pipeline (GX2 thread).
void bind_render_pipeline(const WGPURenderPipelineImpl& pipeline);
// Whether uniform buffers must be stored byte-swapped for the GPU (see gx2_pipeline.cpp).
extern const bool UniformsByteSwapped;
// GX2 thread state the executor needs from gx2_system.cpp.
void restore_context_state();
// The GX2 thread's context state, whose shadow the GPU keeps up to date (draw captures).
const GX2ContextState* context_state();
void present_texture(const WGPUTextureImpl& texture);

} // namespace mkw::gx2
