// Command recording (encoders, queue) and execution on the GX2 thread.
// See gx2_internal.hpp for the model.

#include "gx2_backend.hpp"
#include "gx2_internal.hpp"

#include <coreinit/cache.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/clear.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/texture.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

using namespace mkw::gx2;

WGPURenderPassEncoderImpl::~WGPURenderPassEncoderImpl() { wgpuCommandEncoderRelease(encoder); }
WGPUComputePassEncoderImpl::~WGPUComputePassEncoderImpl() { wgpuCommandEncoderRelease(encoder); }

namespace {

// Queue::WriteBuffer/WriteTexture calls since the last submit; they run first in the next one.
std::mutex g_pendingMutex;
CommandList g_pendingWrites;

void wait_gpu(OSTime timestamp);

void push(WGPURenderPassEncoderImpl* pass, Command command) { pass->encoder->commands.push_back(std::move(command)); }

// --- Execution state (GX2 thread only) ---------------------------------------------------

constexpr uint32_t MaxBindGroups = 4;
constexpr uint32_t MaxVertexBuffers = 8;
constexpr uint32_t MaxImmediateSize = 256;

struct PassState {
  bool active = false;
  std::vector<wgpu::TextureView> colors;
  std::vector<wgpu::TextureView> resolveTargets;
  wgpu::TextureView depth;
  WGPURenderPipelineImpl* pipeline = nullptr;
  // Pipeline whose shaders and state GX2 has; null after anything that changes GX2 state.
  const WGPURenderPipelineImpl* boundPipeline = nullptr;
  struct Group {
    wgpu::BindGroup group;
    std::vector<uint32_t> dynamicOffsets;
  } groups[MaxBindGroups];
  struct VertexBuffer {
    wgpu::Buffer buffer;
    uint64_t offset = 0, size = 0;
  } vertexBuffers[MaxVertexBuffers];
  wgpu::Buffer indexBuffer;
  wgpu::IndexFormat indexFormat = wgpu::IndexFormat::Uint16;
  uint64_t indexOffset = 0;
  alignas(4) uint8_t immediates[MaxImmediateSize]{};
};
PassState g_pass;
// GPU commands written since the last GX2Flush.
bool g_gpuDirty = false;

// --- Per-draw uniform data ---------------------------------------------------------------
//
// Immediates live in a ring the GPU reads from. Each draw takes 256 bytes (GX2's uniform
// block alignment); when the ring wraps, the CPU waits for the GPU to have read all of it.

constexpr uint32_t RingSize = 2 * 1024 * 1024;
uint8_t* g_ring = nullptr;
uint32_t g_ringPos = 0;

uint8_t* ring_alloc(uint32_t size) {
  size = (size + 255) & ~255u;
  if (g_ring == nullptr) {
    g_ring = static_cast<uint8_t*>(alloc_gpu(RingSize, GX2_UNIFORM_BLOCK_ALIGNMENT));
    if (g_ring == nullptr) {
      return nullptr;
    }
  }
  if (g_ringPos + size > RingSize) {
    GX2Flush();
    g_gpuDirty = false;
    wait_gpu(GX2GetLastSubmittedTimeStamp());
    g_ringPos = 0;
  }
  uint8_t* out = g_ring + g_ringPos;
  g_ringPos += size;
  return out;
}

void swap_words(uint8_t* dst, const uint8_t* src, uint64_t size) {
  for (uint64_t i = 0; i + 4 <= size; i += 4) {
    uint32_t word;
    std::memcpy(&word, src + i, 4);
    word = __builtin_bswap32(word);
    std::memcpy(dst + i, &word, 4);
  }
}

uint32_t mip_extent(uint32_t extent, uint32_t level) { return std::max(1u, extent >> level); }

// The last GPU commands, for finding what keeps the GPU busy when a wait for it takes seconds.
struct TraceEntry {
  const char* kind;
  const void* object;
  const char* label; // the pipeline's label; pipelines outlive a frame or two
  uint32_t a, b, c;
  OSTime submitted; // the timestamp submitted before this command
};
constexpr uint32_t TraceSize = 256;
TraceEntry g_trace[TraceSize];
uint32_t g_traceNext = 0;

void trace(const char* kind, const void* object, const char* label, uint32_t a, uint32_t b, uint32_t c) {
  g_trace[g_traceNext++ % TraceSize] = {kind, object, label, a, b, c, GX2GetLastSubmittedTimeStamp()};
}

void dump_trace(OSTime waitedFor) {
  log("gx2: GPU still busy after %lld ms: retired %lld, waiting for %lld; last %u commands:",
      static_cast<long long>(OSTicksToMilliseconds(OSGetTime())), static_cast<long long>(GX2GetRetiredTimeStamp()),
      static_cast<long long>(waitedFor), TraceSize);
  const uint32_t count = std::min(g_traceNext, TraceSize);
  for (uint32_t i = g_traceNext - count; i != g_traceNext; ++i) {
    const auto& e = g_trace[i % TraceSize];
    log("gx2:   [%lld] %s %p %s %u %u %u", static_cast<long long>(e.submitted), e.kind, e.object,
        e.label != nullptr ? e.label : "", e.a, e.b, e.c);
  }
}

// In gpu_sync mode: what the last draw bound, one line per binding, for the hang report.
std::vector<std::string> g_drawState;

void note_draw_state(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void note_draw_state(const char* fmt, ...) {
  char line[256];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  g_drawState.emplace_back(line);
}

// GX2WaitTimeStamp, but tells which commands were queued when the GPU takes seconds.
void wait_gpu(OSTime timestamp) {
  if (GX2GetRetiredTimeStamp() >= timestamp) {
    return;
  }
  const OSTime start = OSGetTime();
  bool dumped = false;
  while (GX2GetRetiredTimeStamp() < timestamp) {
    if (!dumped && OSGetTime() - start > OSMillisecondsToTicks(1500)) {
      dump_trace(timestamp);
      dumped = true;
    }
    OSSleepTicks(OSMicrosecondsToTicks(100));
  }
  if (dumped) {
    log("gx2: GPU caught up after %lld ms", static_cast<long long>(OSTicksToMilliseconds(OSGetTime() - start)));
  }
}

// With sd:/wiiu/apps/Wiicompiled/gpu_sync present, every draw and copy is flushed and waited
// for on its own, so when the GPU hangs the last traced command is the one it hangs on.
bool sync_each_command() {
  static const bool enabled = [] {
    FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_sync", "rb");
    if (file != nullptr) {
      std::fclose(file);
      log("gx2: gpu_sync: waiting for the GPU after every command");
    }
    return file != nullptr;
  }();
  return enabled;
}

// With sd:/wiiu/apps/Wiicompiled/gpu_trace_pipeline holding part of a pipeline label (say a
// GX pipeline hash), the bindings of that pipeline's first 64 draws are logged.
const std::string& traced_pipeline() {
  static const std::string text = [] {
    std::string value;
    if (FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_trace_pipeline", "rb")) {
      char buffer[64] = {};
      const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
      std::fclose(file);
      value.assign(buffer, n);
      while (!value.empty() && (value.back() == 10 || value.back() == 13 || value.back() == 32)) {
        value.pop_back();
      }
      log("gx2: gpu_trace_pipeline: logging the draws of '%s'", value.c_str());
    }
    return value;
  }();
  return text;
}

// With sd:/wiiu/apps/Wiicompiled/gpu_skip_pipeline holding part of a pipeline label, that
// pipeline's draws are skipped (for finding what hangs the GPU).
const std::string& skipped_pipeline() {
  static const std::string text = [] {
    std::string value;
    if (FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_skip_pipeline", "rb")) {
      char buffer[64] = {};
      const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
      std::fclose(file);
      value.assign(buffer, n);
      while (!value.empty() && (value.back() == 10 || value.back() == 13 || value.back() == 32)) {
        value.pop_back();
      }
      log("gx2: gpu_skip_pipeline: skipping the draws of '%s'", value.c_str());
    }
    return value;
  }();
  return text;
}

// --- Draw capture -----------------------------------------------------------------------------
//
// With sd:/wiiu/apps/Wiicompiled/gpu_capture holding "<label part> <index count>", the first
// indexed draw of a matching pipeline with that index count is written to capture.bin next to
// it: everything the GPU reads for it, as GX2 sees it (shader structs and programs, uniform
// blocks, textures with their data, samplers, indices, state). wiiu/gx2-repro replays it with
// bare GX2 calls. Chunks: 4-byte tag, u32 size, bytes.

struct DrawCapture {
  std::string label;
  uint32_t indexCount = 0;
  bool armed = false, active = false, done = false;
  std::vector<uint8_t> data;
  // "hang" mode (gpu_sync): every matching draw is captured, and the one the GPU hangs on is written.
  bool onHang = false, pendingFresh = false;
  std::vector<uint8_t> pending;
};

DrawCapture& draw_capture() {
  static DrawCapture capture = [] {
    DrawCapture c;
    if (FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_capture", "rb")) {
      char label[64] = {};
      unsigned count = 0;
      if (std::fscanf(file, "%63s %u", label, &count) == 2) {
        c.label = label;
        c.indexCount = count;
        c.armed = true;
        char mode[16] = {};
        c.onHang = std::fscanf(file, "%15s", mode) == 1 && std::strcmp(mode, "hang") == 0;
        log("gx2: gpu_capture: will capture %s draw of '%s' with %u indices", c.onHang ? "the hanging" : "a",
            label, count);
      }
      std::fclose(file);
    }
    return c;
  }();
  return capture;
}

size_t capture_begin(const char* tag) {
  auto& d = draw_capture().data;
  const size_t at = d.size();
  d.insert(d.end(), tag, tag + 4);
  d.resize(d.size() + 4);
  return at;
}
void capture_bytes(const void* p, size_t n) {
  auto& d = draw_capture().data;
  const auto* b = static_cast<const uint8_t*>(p);
  d.insert(d.end(), b, b + n);
}
void capture_u32(uint32_t v) { capture_bytes(&v, 4); }
void capture_end(size_t at) {
  auto& d = draw_capture().data;
  const uint32_t size = static_cast<uint32_t>(d.size() - at - 8);
  std::memcpy(d.data() + at + 4, &size, 4);
}

void capture_write() {
  auto& c = draw_capture();
  c.active = false;
  c.done = true;
  if (FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/capture.bin", "wb")) {
    std::fwrite(c.data.data(), 1, c.data.size(), file);
    std::fclose(file);
    log("gx2: gpu_capture: wrote capture.bin (%u bytes)", static_cast<unsigned>(c.data.size()));
  }
  c.data.clear();
  c.data.shrink_to_fit();
}

uint32_t g_nextIndexCount = 0; // set by DrawIndexed for prepare_draw

// gpu_relocate: "<label part> <words>" gives the matching pipelines' draws other memory to read.
// Words: ublk, tex, idx pick what; copy (fresh, flushed copies of the CPU's view, as the replay
// app reads) or flush (the same memory, flushed from the CPU cache). Needs gpu_sync, which waits
// for each draw, so one copy per binding can be reused.
struct Relocation {
  std::string label;
  bool ublk = false, tex = false, idx = false, copy = false, flush = false;
};

const Relocation& relocation() {
  static const Relocation r = [] {
    Relocation v;
    if (FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_relocate", "rb")) {
      char word[64] = {};
      if (std::fscanf(file, "%63s", word) == 1) {
        v.label = word;
      }
      while (std::fscanf(file, "%63s", word) == 1) {
        const std::string w = word;
        v.ublk |= w == "ublk";
        v.tex |= w == "tex";
        v.idx |= w == "idx";
        v.copy |= w == "copy";
        v.flush |= w == "flush";
      }
      std::fclose(file);
      log("gx2: gpu_relocate: '%s' ublk %d tex %d idx %d copy %d flush %d", v.label.c_str(), v.ublk, v.tex, v.idx,
          v.copy, v.flush);
    }
    return v;
  }();
  return r;
}

bool g_relocateDraw = false; // this draw's pipeline matches gpu_relocate

const void* relocated(const void* data, uint32_t size, uint32_t alignment, uint32_t slot, GX2InvalidateMode mode) {
  const auto& r = relocation();
  if (data == nullptr || size == 0) {
    return data;
  }
  if (r.flush) {
    DCFlushRange(const_cast<void*>(data), size);
    GX2Invalidate(mode, const_cast<void*>(data), size);
    return data;
  }
  if (!r.copy) {
    return data;
  }
  struct Slot {
    void* data = nullptr;
    uint32_t size = 0, alignment = 0;
  };
  static Slot slots[160];
  Slot& s = slots[slot % 160];
  alignment = std::max<uint32_t>(alignment, 256);
  if (s.data == nullptr || s.size < size || s.alignment < alignment) {
    free_gpu(s.data);
    s.data = alloc_gpu(size, alignment);
    s.size = size;
    s.alignment = alignment;
    if (s.data == nullptr) {
      return data;
    }
  }
  std::memcpy(s.data, data, size);
  DCFlushRange(s.data, size);
  GX2Invalidate(mode, s.data, size);
  return s.data;
}

bool g_noteDrawState = false; // this draw's bindings are being collected

void log_traced_draw() {
  static uint32_t logged = 0;
  if (!g_noteDrawState || sync_each_command() || logged >= 64) {
    return;
  }
  ++logged;
  for (const auto& line : g_drawState) {
    log("gx2: traced draw:   %s", line.c_str());
  }
}

// gpu_capture "hang" mode: keeps the capture of the draw just recorded until the GPU retires it.
void capture_keep_pending() {
  auto& c = draw_capture();
  c.active = false;
  c.pending.swap(c.data);
  c.data.clear();
  c.pendingFresh = true;
}

void capture_write_pending() {
  auto& c = draw_capture();
  if (!c.pendingFresh) {
    return;
  }
  c.pendingFresh = false;
  c.done = true;
  if (FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/capture.bin", "wb")) {
    std::fwrite(c.pending.data(), 1, c.pending.size(), file);
    std::fclose(file);
    log("gx2: gpu_capture: wrote the hanging draw to capture.bin (%u bytes)",
        static_cast<unsigned>(c.pending.size()));
  }
}

void sync_after_command() {
  if (!sync_each_command()) {
    return;
  }
  GX2Flush();
  g_gpuDirty = false;
  const OSTime timestamp = GX2GetLastSubmittedTimeStamp();
  const OSTime start = OSGetTime();
  bool reported = false;
  while (GX2GetRetiredTimeStamp() < timestamp) {
    if (!reported && OSGetTime() - start > OSMillisecondsToTicks(500)) {
      const auto& e = g_trace[(g_traceNext - 1) % TraceSize];
      log("gx2: gpu_sync: GPU HANGS on %s %p '%s' %u %u %u (command %u)", e.kind, e.object,
          e.label != nullptr ? e.label : "", e.a, e.b, e.c, g_traceNext - 1);
      for (const auto& line : g_drawState) {
        log("gx2: gpu_sync:   %s", line.c_str());
      }
      capture_write_pending();
      dump_trace(timestamp);
      reported = true;
    }
    OSSleepTicks(OSMicrosecondsToTicks(20));
  }
  draw_capture().pendingFresh = false;
}

// Before the CPU writes memory the GPU may still read: flush what is queued and wait for it.
void before_cpu_write() {
  if (g_gpuDirty) {
    GX2Flush();
    g_gpuDirty = false;
  }
  wait_gpu(GX2GetLastSubmittedTimeStamp());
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

// Shaders read storage and uniform buffers as uniform blocks of 32-bit words. Which of the two
// the CPU must store byte-swapped depends on how GX2 fetches uniform blocks (see
// UniformsByteSwapped): host-written uniforms must read back as the values the CPU wrote,
// storage buffers as the little-endian words of their bytes, as on desktop GPUs.
bool stored_byte_swapped(const WGPUBufferImpl& buffer) {
  using U = wgpu::BufferUsage;
  if (UniformsByteSwapped) {
    return (buffer.usage & U::Uniform) != U::None;
  }
  return (buffer.usage & U::Storage) != U::None;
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
  if (stored_byte_swapped(dst)) {
    swap_words(dst.data + offset, static_cast<const uint8_t*>(data), size);
  } else {
    std::memcpy(dst.data + offset, data, size);
  }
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

uint32_t next_pow2(uint32_t v) {
  uint32_t p = 1;
  while (p < v) {
    p <<= 1;
  }
  return p;
}

// Row pitch, in elements (texels or 4x4 blocks), of a mip level of a LINEAR_ALIGNED surface.
// GX2 keeps only level 0's pitch; the others follow its address library: a level above 0 has
// its width rounded up to a power of two, and every pitch is aligned to a 256-byte pipe
// interleave, but to no fewer than 64 elements.
uint32_t level_pitch(const GX2Surface& surface, const FormatInfo& info, uint32_t level) {
  if (level == 0) {
    return surface.pitch;
  }
  uint32_t width = std::max(surface.width >> level, 1u);
  if (info.blockSize > 1) {
    const uint32_t base = (surface.width + 3) & ~3u;
    width = std::max(next_pow2(std::max(base >> level, 1u)) / info.blockSize, 1u);
  } else {
    width = next_pow2(width);
  }
  const uint32_t align = std::max(64u, 256u / info.blockBytes);
  return (width + align - 1) / align * align;
}

// Linear staging for uploads into tiled textures. One buffer serves every upload: each upload
// first waits for the GPU, which has then finished copying out of it.
uint8_t* g_staging = nullptr;
uint32_t g_stagingSize = 0;
constexpr uint32_t StagingAlignment = 4096;

// Uploads into a tiled texture: the rows go into a linear surface of the copied size, and the
// GPU copies that into place, tiling it.
void write_tiled_texture(WGPUTextureImpl& texture, const wgpu::TexelCopyTextureInfo& dst, const uint8_t* data,
                         const wgpu::TexelCopyBufferLayout& layout, const wgpu::Extent3D& size) {
  auto& surface = texture.surface;
  if (texture.renderable || size.depthOrArrayLayers != 1 || dst.mipLevel >= std::max<uint32_t>(surface.mipLevels, 1) ||
      dst.origin.z >= std::max<uint32_t>(surface.depth, 1)) {
    log_unimplemented("texture upload into a render target, several layers at once, or out of range");
    return;
  }
  GX2Surface staging{};
  staging.dim = GX2_SURFACE_DIM_TEXTURE_2D;
  staging.width = size.width;
  staging.height = size.height;
  staging.depth = 1;
  staging.mipLevels = 1;
  staging.format = surface.format;
  staging.aa = GX2_AA_MODE1X;
  staging.use = GX2_SURFACE_USE_TEXTURE;
  staging.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
  GX2CalcSurfaceSizeAndAlignment(&staging);
  if (staging.alignment > StagingAlignment) {
    log_unimplemented("texture upload needing a staging alignment above 4096");
    return;
  }
  before_cpu_write();
  if (staging.imageSize > g_stagingSize) {
    if (g_staging != nullptr) {
      free_gpu_now(g_staging); // the GPU is idle (before_cpu_write)
    }
    g_staging = static_cast<uint8_t*>(alloc_gpu(staging.imageSize, StagingAlignment));
    g_stagingSize = g_staging != nullptr ? staging.imageSize : 0;
    if (g_staging == nullptr) {
      log("gx2: out of memory for a %u-byte texture staging surface", staging.imageSize);
      return;
    }
  }
  staging.image = g_staging;
  const auto& info = texture.info;
  const uint32_t blockRows = (size.height + info.blockSize - 1) / info.blockSize;
  const uint32_t rowBytes = (size.width + info.blockSize - 1) / info.blockSize * info.blockBytes;
  const uint32_t srcStride = layout.bytesPerRow == WGPU_COPY_STRIDE_UNDEFINED ? rowBytes : layout.bytesPerRow;
  const uint32_t dstStride = staging.pitch * info.blockBytes; // pitch counts elements
  const uint8_t* src = data + layout.offset;
  for (uint32_t row = 0; row < blockRows; ++row) {
    std::memcpy(g_staging + row * dstStride, src + row * srcStride, rowBytes);
  }
  GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, g_staging, staging.imageSize);
  trace("uploadTiled", &texture, nullptr, size.width, size.height, dst.mipLevel);
  const uint32_t levelWidth = mip_extent(surface.width, dst.mipLevel);
  const uint32_t levelHeight = mip_extent(surface.height, dst.mipLevel);
  if (dst.origin.x == 0 && dst.origin.y == 0 && size.width == levelWidth && size.height == levelHeight) {
    GX2CopySurface(&staging, 0, 0, &surface, dst.mipLevel, dst.origin.z);
  } else {
    GX2Rect rect{0, 0, static_cast<int32_t>(size.width), static_cast<int32_t>(size.height)};
    GX2Point point{static_cast<int32_t>(dst.origin.x), static_cast<int32_t>(dst.origin.y)};
    GX2CopySurfaceEx(&staging, 0, 0, &surface, dst.mipLevel, dst.origin.z, 1, &rect, &point);
  }
  GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, surface.image, surface.imageSize);
  if (surface.mipmaps != nullptr) {
    GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, surface.mipmaps, surface.mipmapSize);
  }
  g_gpuDirty = true;
  sync_after_command();
}

// Uploads tightly described texel rows into a texture (see CreateTexture).
void write_texture(const wgpu::TexelCopyTextureInfo& dst, const uint8_t* data, const wgpu::TexelCopyBufferLayout& layout,
                   const wgpu::Extent3D& size) {
  auto* texture = dst.texture.Get();
  if (texture == nullptr) {
    return;
  }
  const auto& surface = texture->surface;
  if (surface.tileMode != GX2_TILE_MODE_LINEAR_ALIGNED) {
    write_tiled_texture(*texture, dst, data, layout, size);
    return;
  }
  if (dst.mipLevel >= std::max<uint32_t>(surface.mipLevels, 1) || size.depthOrArrayLayers != 1 ||
      (dst.origin.z != 0 && dst.mipLevel != 0) || dst.origin.z >= std::max<uint32_t>(surface.depth, 1)) {
    log_unimplemented("texture upload into an array layer of a mip level above 0, or out of range");
    return;
  }
  const auto& info = texture->info;
  const uint32_t blockRows = (size.height + info.blockSize - 1) / info.blockSize;
  const uint32_t rowBytes = (size.width + info.blockSize - 1) / info.blockSize * info.blockBytes;
  const uint32_t srcStride = layout.bytesPerRow == WGPU_COPY_STRIDE_UNDEFINED ? rowBytes : layout.bytesPerRow;
  const uint32_t dstStride = level_pitch(surface, info, dst.mipLevel) * info.blockBytes; // pitch counts elements
  // Array layers of level 0 follow each other, each a pitch times the height in rows.
  const uint32_t layerBytes = surface.depth > 1 ? surface.imageSize / surface.depth : 0;
  uint8_t* base = level_base(surface, dst.mipLevel) + dst.origin.z * layerBytes +
                  (dst.origin.y / info.blockSize) * dstStride + (dst.origin.x / info.blockSize) * info.blockBytes;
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
  g_pass.boundPipeline = nullptr;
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
  trace("pass", command.colors.empty() ? nullptr : command.colors[0].view.Get(), nullptr, width, height,
        static_cast<uint32_t>(g_pass.colors.size()));
  g_gpuDirty = true;
  g_counters.renderPasses.fetch_add(1, std::memory_order_relaxed);
}

void copy_surface(const WGPUTextureImpl& src, uint32_t srcLevel, const wgpu::Origin3D& srcOrigin,
                  WGPUTextureImpl& dst, uint32_t dstLevel, const wgpu::Origin3D& dstOrigin,
                  const wgpu::Extent3D& size) {
  trace("copySurface", &dst, nullptr, size.width, size.height, size.depthOrArrayLayers);
  for (uint32_t layer = 0; layer < size.depthOrArrayLayers; ++layer) {
    GX2Rect rect{static_cast<int32_t>(srcOrigin.x), static_cast<int32_t>(srcOrigin.y),
                 static_cast<int32_t>(srcOrigin.x + size.width), static_cast<int32_t>(srcOrigin.y + size.height)};
    GX2Point point{static_cast<int32_t>(dstOrigin.x), static_cast<int32_t>(dstOrigin.y)};
    GX2CopySurfaceEx(&src.surface, srcLevel, srcOrigin.z + layer, &dst.surface, dstLevel, dstOrigin.z + layer, 1,
                     &rect, &point);
  }
  g_gpuDirty = true;
  sync_after_command();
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
  void operator()(const cmd::SetBindGroup& c) const {
    if (c.index < MaxBindGroups) {
      g_pass.groups[c.index] = {c.group, c.dynamicOffsets};
    }
  }
  void operator()(const cmd::SetVertexBuffer& c) const {
    if (c.slot < MaxVertexBuffers) {
      g_pass.vertexBuffers[c.slot] = {c.buffer, c.offset, c.size};
    }
  }
  void operator()(const cmd::SetIndexBuffer& c) const {
    g_pass.indexBuffer = c.buffer;
    g_pass.indexFormat = c.format;
    g_pass.indexOffset = c.offset;
  }
  void operator()(const cmd::SetImmediates& c) const {
    if (c.offset + c.data.size() <= MaxImmediateSize) {
      std::memcpy(g_pass.immediates + c.offset, c.data.data(), c.data.size());
    }
  }
  void operator()(const cmd::SetViewport& c) const {
    GX2SetViewport(c.x, c.y, c.width, c.height, c.minDepth, c.maxDepth);
  }
  void operator()(const cmd::SetScissor& c) const { GX2SetScissor(c.x, c.y, c.width, c.height); }
  void operator()(const cmd::SetBlendConstant& c) const {
    GX2SetBlendConstantColor(static_cast<float>(c.color.r), static_cast<float>(c.color.g),
                             static_cast<float>(c.color.b), static_cast<float>(c.color.a));
  }
  void operator()(const cmd::SetStencilReference&) const {}
  void operator()(const cmd::Draw& c) const {
    if (prepare_draw()) {
      trace("draw", g_pass.pipeline, g_pass.pipeline->label.c_str(), c.vertexCount, c.firstVertex, c.instanceCount);
      GX2DrawEx(g_pass.pipeline->primitive, c.vertexCount, c.firstVertex, c.instanceCount);
      log_traced_draw();
      sync_after_command();
    }
  }
  void operator()(const cmd::DrawIndexed& c) const {
    auto* indices = g_pass.indexBuffer.Get();
    g_nextIndexCount = c.indexCount;
    const bool ready = indices != nullptr && prepare_draw();
    g_nextIndexCount = 0;
    if (!ready) {
      if (draw_capture().active) {
        draw_capture().active = false;
        draw_capture().data.clear();
      }
      return;
    }
    const bool u32 = g_pass.indexFormat == wgpu::IndexFormat::Uint32;
    trace("drawIndexed", g_pass.pipeline, g_pass.pipeline->label.c_str(), c.indexCount, c.baseVertex, c.instanceCount);
    const uint8_t* base = indices->data + g_pass.indexOffset + uint64_t{c.firstIndex} * (u32 ? 4 : 2);
    if (g_noteDrawState) {
      note_draw_state("index buffer: %u %s indices at %p (buffer %p, %llu bytes), base vertex %d", c.indexCount,
                      u32 ? "u32" : "u16", static_cast<const void*>(base), static_cast<const void*>(indices->data),
                      static_cast<unsigned long long>(indices->size), c.baseVertex);
    }
    if (draw_capture().active) {
      size_t at = capture_begin("INDX");
      capture_u32(c.indexCount);
      capture_u32(u32 ? 1 : 0);
      capture_u32(static_cast<uint32_t>(c.baseVertex));
      capture_u32(c.instanceCount);
      capture_bytes(base, uint64_t{c.indexCount} * (u32 ? 4 : 2));
      capture_end(at);
      if (!g_pass.colors.empty()) {
        if (const auto* texture = g_pass.colors[0].Get()->texture.Get()) {
          at = capture_begin("PASS");
          capture_u32(texture->surface.width);
          capture_u32(texture->surface.height);
          capture_u32(static_cast<uint32_t>(texture->surface.format));
          capture_u32(g_pass.depth ? 1 : 0);
          capture_end(at);
        }
      }
      // Every register write so far reaches the GPU, which keeps the context state's shadow
      // up to date: that copy is the full register state this draw starts from.
      GX2Flush();
      GX2DrawDone();
      if (const GX2ContextState* context = context_state()) {
        DCInvalidateRange(const_cast<GX2ContextState*>(context), sizeof(GX2ShadowState));
        at = capture_begin("CTXS");
        capture_bytes(&context->shadowState, sizeof(GX2ShadowState));
        capture_end(at);
      }
      if (draw_capture().onHang) {
        capture_keep_pending();
      } else {
        capture_write();
      }
    }
    if (g_relocateDraw && relocation().idx) {
      base = static_cast<const uint8_t*>(relocated(base, c.indexCount * (u32 ? 4 : 2), 256, 128,
                                                   GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER));
    }
    // Index buffers hold host-endian (big-endian) indices.
    GX2DrawIndexedEx(g_pass.pipeline->primitive, c.indexCount, u32 ? GX2_INDEX_TYPE_U32 : GX2_INDEX_TYPE_U16, base,
                     static_cast<uint32_t>(c.baseVertex), c.instanceCount);
    log_traced_draw();
    sync_after_command();
  }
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

  static const WGPUBindGroupImpl::Entry* find_entry(uint32_t group, uint32_t binding, uint32_t& dynamicOffset) {
    dynamicOffset = 0;
    if (group >= MaxBindGroups) {
      return nullptr;
    }
    const auto& bound = g_pass.groups[group];
    const auto* impl = bound.group.Get();
    if (impl == nullptr) {
      return nullptr;
    }
    // Dynamic offsets come in binding order of the layout's dynamic entries.
    if (const auto* layout = impl->layout.Get()) {
      uint32_t index = 0;
      bool dynamic = false;
      for (const auto& entry : layout->entries) {
        if (!entry.buffer.hasDynamicOffset) {
          continue;
        }
        if (entry.binding < binding) {
          ++index;
        } else if (entry.binding == binding) {
          dynamic = true;
        }
      }
      if (dynamic && index < bound.dynamicOffsets.size()) {
        dynamicOffset = bound.dynamicOffsets[index];
      }
    }
    for (const auto& entry : impl->entries) {
      if (entry.binding == binding) {
        return &entry;
      }
    }
    return nullptr;
  }

  static const GX2Sampler& default_sampler() {
    static GX2Sampler sampler = [] {
      GX2Sampler s{};
      GX2InitSampler(&s, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
      return s;
    }();
    return sampler;
  }

  static void set_uniform_block(bool pixel, uint32_t location, uint32_t size, const void* data) {
    if (g_relocateDraw && relocation().ublk) {
      data = relocated(data, size, 256, (pixel ? 16 : 0) + location, GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
    }
    if (draw_capture().active) {
      const size_t at = capture_begin("UBLK");
      capture_u32(pixel ? 1 : 0);
      capture_u32(location);
      capture_u32(size);
      capture_bytes(data, size);
      capture_end(at);
    }
    if (g_noteDrawState) {
      note_draw_state("%s uniform block %u: %u bytes at %p", pixel ? "pixel" : "vertex", location, size, data);
    }
    if (pixel) {
      GX2SetPixelUniformBlock(location, size, data);
    } else {
      GX2SetVertexUniformBlock(location, size, data);
    }
  }

  // Binds what the current pipeline reads; false skips the draw.
  static bool prepare_draw() {
    g_counters.draws.fetch_add(1, std::memory_order_relaxed);
    auto* pipeline = g_pass.pipeline;
    if (pipeline == nullptr || !pipeline->runnable) {
      g_counters.skippedDraws.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (!skipped_pipeline().empty() && pipeline->label.find(skipped_pipeline()) != std::string::npos) {
      g_counters.skippedDraws.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    g_noteDrawState = sync_each_command() ||
                      (!traced_pipeline().empty() && pipeline->label.find(traced_pipeline()) != std::string::npos);
    if (g_noteDrawState) {
      g_drawState.clear();
      note_draw_state("pipeline '%s' vs %p (%u regs) ps %p", pipeline->label.c_str(), pipeline->vertexProgram,
                      pipeline->vertexShader.size, pipeline->pixelProgram);
      const auto& b = pipeline->targets[0];
      note_draw_state("pipeline state: primitive %u front %u cull %d/%d depth test %d write %d func %u targets %u "
                      "blend0 %d %u %u %u %u %u %u mask %x; immediates %08x %08x %08x %08x %08x %08x %08x %08x "
                      "%08x %08x %08x %08x %08x %08x %08x %08x",
                      static_cast<unsigned>(pipeline->primitive), static_cast<unsigned>(pipeline->frontFace),
                      pipeline->cullFront, pipeline->cullBack, pipeline->depthTest, pipeline->depthWrite,
                      static_cast<unsigned>(pipeline->depthCompare), pipeline->targetCount, b.enable,
                      static_cast<unsigned>(b.colorSrc), static_cast<unsigned>(b.colorDst),
                      static_cast<unsigned>(b.colorOp), static_cast<unsigned>(b.alphaSrc),
                      static_cast<unsigned>(b.alphaDst), static_cast<unsigned>(b.alphaOp), b.mask,
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[0],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[1],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[2],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[3],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[4],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[5],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[6],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[7],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[8],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[9],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[10],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[11],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[12],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[13],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[14],
                      reinterpret_cast<const uint32_t*>(g_pass.immediates)[15]);
    }
    if (g_pass.boundPipeline != pipeline) {
      bind_render_pipeline(*pipeline);
      g_pass.boundPipeline = pipeline;
    }
    g_relocateDraw = !relocation().label.empty() && pipeline->label.find(relocation().label) != std::string::npos;
    if (auto& c = draw_capture(); c.armed && !c.done && g_nextIndexCount != 0 &&
                                  (c.indexCount == 0 || g_nextIndexCount == c.indexCount) &&
                                  pipeline->label.find(c.label) != std::string::npos) {
      c.active = true;
      size_t at = capture_begin("MODE");
      capture_u32(static_cast<uint32_t>(pipeline->shaderMode));
      capture_end(at);
      at = capture_begin("VSH ");
      capture_bytes(&pipeline->vertexShader, sizeof(pipeline->vertexShader));
      capture_end(at);
      at = capture_begin("VSP ");
      capture_bytes(pipeline->vertexProgram, pipeline->vertexShader.size);
      capture_end(at);
      at = capture_begin("PSH ");
      capture_bytes(&pipeline->pixelShader, sizeof(pipeline->pixelShader));
      capture_end(at);
      at = capture_begin("PSP ");
      capture_bytes(pipeline->pixelProgram, pipeline->pixelShader.size);
      capture_end(at);
      at = capture_begin("FSH ");
      capture_bytes(&pipeline->fetchShader, sizeof(pipeline->fetchShader));
      capture_end(at);
      at = capture_begin("FSP ");
      capture_bytes(pipeline->fetchProgram, pipeline->fetchShader.size);
      capture_end(at);
      at = capture_begin("STAT");
      const auto& b = pipeline->targets[0];
      for (uint32_t v : {static_cast<uint32_t>(pipeline->primitive), static_cast<uint32_t>(pipeline->frontFace),
                         static_cast<uint32_t>(pipeline->cullFront), static_cast<uint32_t>(pipeline->cullBack),
                         static_cast<uint32_t>(pipeline->depthTest), static_cast<uint32_t>(pipeline->depthWrite),
                         static_cast<uint32_t>(pipeline->depthCompare), pipeline->targetCount,
                         static_cast<uint32_t>(b.enable), static_cast<uint32_t>(b.colorSrc),
                         static_cast<uint32_t>(b.colorDst), static_cast<uint32_t>(b.colorOp),
                         static_cast<uint32_t>(b.alphaSrc), static_cast<uint32_t>(b.alphaDst),
                         static_cast<uint32_t>(b.alphaOp), static_cast<uint32_t>(b.mask)}) {
        capture_u32(v);
      }
      capture_end(at);
    }

    // Windows rebase their immediate field; the shaders see the patched copy.
    alignas(4) uint8_t immediates[MaxImmediateSize];
    std::memcpy(immediates, g_pass.immediates, sizeof(immediates));
    for (const auto& block : pipeline->uniformBlocks) {
      using Source = UniformBlockBinding::Source;
      if (block.source == Source::Immediates) {
        continue;
      }
      uint32_t dynamicOffset = 0;
      const auto* entry = find_entry(block.group, block.binding, dynamicOffset);
      const auto* buffer = entry != nullptr ? entry->buffer.Get() : nullptr;
      if (buffer == nullptr) {
        log_unimplemented("draw with an unbound uniform or storage buffer");
        g_counters.skippedDraws.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      const uint64_t start = entry->offset + dynamicOffset;
      uint64_t available = std::min<uint64_t>(entry->size, buffer->size - std::min(buffer->size, start));
      const uint8_t* data = buffer->data + start;
      if (block.source == Source::Window && block.immOffset >= 0 &&
          static_cast<uint32_t>(block.immOffset) + 4 <= MaxImmediateSize) {
        uint32_t value;
        std::memcpy(&value, g_pass.immediates + block.immOffset, 4);
        const uint64_t base = (uint64_t{value} * block.immUnit) & ~uint64_t{255};
        const uint32_t patched = value - static_cast<uint32_t>(base / block.immUnit);
        std::memcpy(immediates + block.immOffset, &patched, 4);
        data += base;
        available = base < available ? available - base : 0;
      }
      const uint32_t size = static_cast<uint32_t>(std::min<uint64_t>(available, block.size)) & ~15u;
      if (size == 0) {
        g_counters.skippedDraws.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      set_uniform_block(block.pixel, block.location, size, data);
    }
    uint8_t* immediateBlock = nullptr;
    for (const auto& block : pipeline->uniformBlocks) {
      if (block.source != UniformBlockBinding::Source::Immediates) {
        continue;
      }
      if (immediateBlock == nullptr) {
        immediateBlock = ring_alloc(MaxImmediateSize);
        if (immediateBlock == nullptr) {
          return false;
        }
        if (UniformsByteSwapped) {
          swap_words(immediateBlock, immediates, MaxImmediateSize);
        } else {
          std::memcpy(immediateBlock, immediates, MaxImmediateSize);
        }
        // CPU flush and GPU invalidate; Cemu also only re-reads uniform memory it was told about.
        GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_UNIFORM_BLOCK),
                      immediateBlock, MaxImmediateSize);
      }
      set_uniform_block(block.pixel, block.location, std::max<uint32_t>(16, (pipeline->immediateSize + 15) & ~15u),
                        immediateBlock);
    }

    for (const auto& binding : pipeline->samplers) {
      uint32_t unused = 0;
      const auto* textureEntry = find_entry(binding.textureGroup, binding.textureBinding, unused);
      const auto* view = textureEntry != nullptr ? textureEntry->textureView.Get() : nullptr;
      if (view == nullptr || !view->hasTexture) {
        log_unimplemented("draw that samples a missing or depth texture");
        g_counters.skippedDraws.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      const GX2Sampler* sampler = &default_sampler();
      if (binding.samplerBinding != UINT32_MAX) {
        const auto* samplerEntry = find_entry(binding.samplerGroup, binding.samplerBinding, unused);
        if (samplerEntry != nullptr && samplerEntry->sampler) {
          sampler = &samplerEntry->sampler.Get()->sampler;
        }
      }
      if (g_noteDrawState) {
        const auto& t = view->gx2Texture;
        const auto& sf = t.surface;
        note_draw_state("%s texture %u: dim %u %ux%ux%u mips %u fmt 0x%x aa %u use 0x%x tile %u swizzle 0x%x "
                        "pitch %u align %u image %p (%u) mipmaps %p (%u) view mips %u+%u slices %u+%u comp 0x%x",
                        binding.pixel ? "pixel" : "vertex", binding.location, static_cast<unsigned>(sf.dim),
                        sf.width, sf.height, sf.depth, sf.mipLevels, static_cast<unsigned>(sf.format),
                        static_cast<unsigned>(sf.aa), static_cast<unsigned>(sf.use),
                        static_cast<unsigned>(sf.tileMode), sf.swizzle, sf.pitch, sf.alignment, sf.image,
                        sf.imageSize, sf.mipmaps, sf.mipmapSize, t.viewFirstMip, t.viewNumMips, t.viewFirstSlice,
                        t.viewNumSlices, t.compMap);
        note_draw_state("%s texture %u regs %08x %08x %08x %08x %08x, sampler regs %08x %08x %08x",
                        binding.pixel ? "pixel" : "vertex", binding.location, t.regs[0], t.regs[1], t.regs[2],
                        t.regs[3], t.regs[4], sampler->regs[0], sampler->regs[1], sampler->regs[2]);
      }
      if (auto* texture = view->texture.Get(); texture != nullptr && !texture->gpuCachesInvalidated) {
        const auto& surface = texture->surface;
        GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, surface.image, surface.imageSize);
        if (surface.mipmaps != nullptr) {
          GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, surface.mipmaps, surface.mipmapSize);
        }
        texture->gpuCachesInvalidated = true;
      }
      if (draw_capture().active) {
        const auto& t = view->gx2Texture;
        const size_t at = capture_begin("TEXT");
        capture_u32(binding.pixel ? 1 : 0);
        capture_u32(binding.location);
        capture_u32(sizeof(t));
        capture_bytes(&t, sizeof(t));
        capture_u32(sizeof(*sampler));
        capture_bytes(sampler, sizeof(*sampler));
        capture_u32(t.surface.imageSize);
        capture_bytes(t.surface.image, t.surface.imageSize);
        capture_u32(t.surface.mipmaps != nullptr ? t.surface.mipmapSize : 0);
        if (t.surface.mipmaps != nullptr) {
          capture_bytes(t.surface.mipmaps, t.surface.mipmapSize);
        }
        capture_end(at);
      }
      const GX2Texture* boundTexture = &view->gx2Texture;
      if (g_relocateDraw && relocation().tex) {
        static GX2Texture copies[32];
        GX2Texture& copy = copies[(binding.pixel ? 16 : 0) + binding.location % 16];
        copy = view->gx2Texture;
        auto& sf = copy.surface;
        sf.image = const_cast<void*>(relocated(sf.image, sf.imageSize, sf.alignment,
                                               32 + (binding.pixel ? 16 : 0) + binding.location % 16,
                                               GX2_INVALIDATE_MODE_TEXTURE));
        sf.mipmaps = const_cast<void*>(relocated(sf.mipmaps, sf.mipmapSize, sf.alignment,
                                                 64 + (binding.pixel ? 16 : 0) + binding.location % 16,
                                                 GX2_INVALIDATE_MODE_TEXTURE));
        boundTexture = &copy;
      }
      if (binding.pixel) {
        GX2SetPixelTexture(boundTexture, binding.location);
        GX2SetPixelSampler(sampler, binding.location);
      } else {
        GX2SetVertexTexture(boundTexture, binding.location);
        GX2SetVertexSampler(sampler, binding.location);
      }
    }

    for (const auto& vb : pipeline->vertexBuffers) {
      const auto& bound = g_pass.vertexBuffers[vb.slot];
      auto* buffer = bound.buffer.Get();
      if (buffer == nullptr) {
        g_counters.skippedDraws.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      const uint64_t size = bound.size == WGPU_WHOLE_SIZE ? buffer->size - bound.offset : bound.size;
      if (g_noteDrawState) {
        note_draw_state("attribute buffer %u: %llu bytes, stride %u, at %p (buffer %llu bytes)", vb.slot,
                        static_cast<unsigned long long>(size), vb.stride,
                        static_cast<const void*>(buffer->data + bound.offset),
                        static_cast<unsigned long long>(buffer->size));
      }
      GX2SetAttribBuffer(vb.slot, static_cast<uint32_t>(size), vb.stride, buffer->data + bound.offset);
    }
    g_gpuDirty = true;
    return true;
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

void RenderPassEncoder::SetImmediates(uint32_t offset, void const* data, size_t size) const {
  const auto* bytes = static_cast<const uint8_t*>(data);
  push(mHandle, cmd::SetImmediates{offset, std::vector<uint8_t>(bytes, bytes + size)});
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
