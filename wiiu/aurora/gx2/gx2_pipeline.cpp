// Render pipelines on GX2: Aurora's WGSL goes through the translator (wgsl_glsl.hpp) and
// CafeGLSL, and the WebGPU fixed-function state becomes GX2 register state.
// See gx2_internal.hpp for the model.

#include "gx2_internal.hpp"
#include "wgsl_glsl.hpp"

#include <cafeglsl/CafeGLSLCompiler.h>
#include <coreinit/cache.h>
#include <coreinit/thread.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/shaders.h>
#include <gx2/utils.h>

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace mkw::gx2 {

// Latte fetches uniform blocks as little-endian words (checked on Cemu with gx-test's
// self-test), so data the CPU writes as host (big-endian) words must be stored byte-swapped:
// uniform buffers and immediates. Storage buffers stay as they are; the shaders read them
// as little-endian words like a desktop GPU does (see write_buffer in gx2_commands.cpp).
const bool UniformsByteSwapped = true;

namespace {

// --- Compiler thread ---------------------------------------------------------------------
//
// Mesa recurses deeply on large shaders, more than the stacks of Aurora's threads allow, so
// CafeGLSL runs on a thread of its own with a large stack. Calls are synchronous.

constexpr uint32_t CompilerStackSize = 1024 * 1024;
// Pinned to core 1 (elsewhere it hangs at random in Cemu), below the game threads' priority:
// pipelines are built in the background (pipeline_cache_wiiu.cpp), so the compiler runs when
// the game thread waits for the frame instead of taking time from it.
constexpr int32_t CompilerPriority = 20;

OSThread g_compilerThread;
void* g_compilerStack = nullptr;
std::mutex g_compilerMutex;
std::condition_variable g_compilerWake, g_compilerDone;
std::function<void()> g_compilerJob;
bool g_compilerJobDone = false;
std::mutex g_compilerCallMutex; // one caller at a time

// Compiles soon after InitGLSLCompiler can come back as an empty program pair, for about a
// dozen compiles (seen in Cemu; see build_render_pipeline). A small pair is compiled until it
// comes out right a few times in a row, so real shaders start after that stretch.
constexpr const char* WarmupVertex = R"(#version 400
#extension GL_ARB_separate_shader_objects : enable
layout(std140) uniform q_warm { vec4 q_scale; };
layout(location = 0) in vec4 q_pos;
layout(location = 0) out vec2 q_uv;
void main() { q_uv = q_pos.zw * q_scale.xy; gl_Position = vec4(q_pos.xy * q_scale.zw, 0.0, 1.0); }
)";
constexpr const char* WarmupFragment = R"(#version 400
#extension GL_ARB_separate_shader_objects : enable
uniform sampler2D q_tex;
layout(location = 0) in vec2 q_uv;
layout(location = 0) out vec4 q_color;
void main() { vec4 c = texture(q_tex, q_uv); q_color = vec4(c.rgb * 0.5, c.a); }
)";

void warm_up_compiler() {
  static char warmupLog[512];
  uint32_t good = 0, compiles = 0;
  while (good < 3 && compiles < 48) {
    GX2VertexShader* vs = nullptr;
    GX2PixelShader* ps = nullptr;
    const auto mode = CompileShaderPair(WarmupVertex, WarmupFragment, GLSL_COMPILE_BLOCK, &vs, &ps, warmupLog,
                                        sizeof(warmupLog), GLSL_COMPILER_FLAG_NONE);
    ++compiles;
    const bool ok = mode != GLSL_SHADER_MODE_ERROR && vs != nullptr && ps != nullptr && vs->size > 16 && ps->size > 8;
    good = ok ? good + 1 : 0;
    FreeShaders(vs, ps);
  }
  log("gx2: shader compiler warmed up after %u compiles%s", compiles, good < 3 ? " (still unreliable)" : "");
}

int compiler_main(int, void*) {
  InitGLSLCompiler();
  warm_up_compiler();
  std::unique_lock lock{g_compilerMutex};
  for (;;) {
    wait_until(g_compilerWake, lock, [] { return static_cast<bool>(g_compilerJob); });
    auto job = std::move(g_compilerJob);
    g_compilerJob = {};
    lock.unlock();
    job();
    lock.lock();
    g_compilerJobDone = true;
    g_compilerDone.notify_all();
  }
  return 0;
}

bool run_on_compiler_thread(std::function<void()> job) {
  std::lock_guard call{g_compilerCallMutex};
  if (g_compilerStack == nullptr) {
    g_compilerStack = alloc_gpu(CompilerStackSize, 16);
    if (g_compilerStack == nullptr ||
        !OSCreateThread(&g_compilerThread, compiler_main, 0, nullptr,
                        static_cast<uint8_t*>(g_compilerStack) + CompilerStackSize, CompilerStackSize,
                        CompilerPriority, OS_THREAD_ATTRIB_AFFINITY_CPU1)) {
      log("gx2: cannot create the shader compiler thread");
      return false;
    }
    OSSetThreadName(&g_compilerThread, "CafeGLSL");
    OSResumeThread(&g_compilerThread);
  }
  std::unique_lock lock{g_compilerMutex};
  g_compilerJobDone = false;
  g_compilerJob = std::move(job);
  g_compilerWake.notify_one();
  wait_until(g_compilerDone, lock, [] { return g_compilerJobDone; });
  return true;
}

// With MKW_GX2_DUMP_SHADERS, every shader goes to the SD card as WGSL and GLSL, for looking
// at what Cemu or CafeGLSL refuses.
void dump_shader(const std::string& label, const char* ext, const std::string& text) {
#ifdef MKW_GX2_DUMP_SHADERS
  static uint32_t counter = 0;
  char path[256];
  std::snprintf(path, sizeof(path), "fs:/vol/external01/wiicompiled_shaders/%03u_%s", counter++, ext);
  if (FILE* f = std::fopen(path, "wb")) {
    std::fprintf(f, "// %s\n%s", label.c_str(), text.c_str());
    std::fclose(f);
  }
#else
  (void)label, (void)ext, (void)text;
#endif
}

#ifdef MKW_GX2_DUMP_SHADERS
// A pipeline's name in file names: the hash of a GX pipeline, or any other label with spaces,
// parentheses and commas as '_'.
std::string pipeline_file_id(const std::string& label) {
  std::string id;
  if (label.rfind("GX Pipeline ", 0) == 0) {
    const size_t start = std::strlen("GX Pipeline ");
    return label.substr(start, label.find(' ', start) - start);
  }
  for (const char c : label) {
    id += (c == ' ' || c == '(' || c == ')' || c == ',') ? '_' : c;
  }
  return id;
}

std::string read_lab_file(const char* path) {
  std::string lab;
  if (FILE* f = std::fopen(path, "rb")) {
    char buffer[4096];
    size_t n;
    while ((n = std::fread(buffer, 1, sizeof(buffer), f)) > 0) {
      lab.append(buffer, n);
    }
    std::fclose(f);
  }
  return lab;
}
#endif

// With MKW_GX2_DUMP_SHADERS, the compiled Latte programs go to the SD card as bin_<id>.vs/.ps.
void dump_program(const std::string& label, const char* ext, const void* program, uint32_t size) {
#ifdef MKW_GX2_DUMP_SHADERS
  char path[160];
  std::snprintf(path, sizeof(path), "fs:/vol/external01/wiicompiled_shaders/bin_%s.%s", pipeline_file_id(label).c_str(),
                ext);
  if (FILE* f = std::fopen(path, "wb")) {
    std::fwrite(program, 1, size, f);
    std::fclose(f);
  }
#else
  (void)label, (void)ext, (void)program, (void)size;
#endif
}

// With MKW_GX2_DUMP_SHADERS, GLSL on the SD card replaces a pipeline's translated shader
// without rebuilding: lab_<id>.vert/.frag replace pipeline "GX Pipeline <id> ...", or any other
// pipeline whose label is <id> with spaces, parentheses and commas as '_'; and
// lab.vert/lab.frag replace the first GX pipeline (to bisect a shader Cemu refuses).
std::string lab_override(const std::string& label, const char* ext, std::string text) {
#ifdef MKW_GX2_DUMP_SHADERS
  char path[128];
  {
    const std::string id = pipeline_file_id(label);
    std::snprintf(path, sizeof(path), "fs:/vol/external01/wiicompiled_shaders/lab_%s.%s", id.c_str(), ext);
    std::string lab = read_lab_file(path);
    if (!lab.empty()) {
      log("gx2: lab: %s replaced by %s (%u bytes)", label.c_str(), path, static_cast<unsigned>(lab.size()));
      return lab;
    }
  }
  static bool usedVert = false, usedFrag = false;
  bool& used = ext[0] == 'v' ? usedVert : usedFrag;
  if (used || label.rfind("GX Pipeline", 0) != 0) {
    return text;
  }
  std::snprintf(path, sizeof(path), "fs:/vol/external01/wiicompiled_shaders/lab.%s", ext);
  if (std::string lab = read_lab_file(path); !lab.empty()) {
    used = true;
    log("gx2: lab: %s replaced by %s (%u bytes)", label.c_str(), path, static_cast<unsigned>(lab.size()));
    return lab;
  }
#else
  (void)label, (void)ext;
#endif
  return text;
}

// --- Conversions -------------------------------------------------------------------------

GX2BlendMode blend_mode(wgpu::BlendFactor factor) {
  using F = wgpu::BlendFactor;
  switch (factor) {
  case F::Zero:
    return GX2_BLEND_MODE_ZERO;
  case F::Src:
    return GX2_BLEND_MODE_SRC_COLOR;
  case F::OneMinusSrc:
    return GX2_BLEND_MODE_INV_SRC_COLOR;
  case F::SrcAlpha:
    return GX2_BLEND_MODE_SRC_ALPHA;
  case F::OneMinusSrcAlpha:
    return GX2_BLEND_MODE_INV_SRC_ALPHA;
  case F::Dst:
    return GX2_BLEND_MODE_DST_COLOR;
  case F::OneMinusDst:
    return GX2_BLEND_MODE_INV_DST_COLOR;
  case F::DstAlpha:
    return GX2_BLEND_MODE_DST_ALPHA;
  case F::OneMinusDstAlpha:
    return GX2_BLEND_MODE_INV_DST_ALPHA;
  case F::SrcAlphaSaturated:
    return GX2_BLEND_MODE_SRC_ALPHA_SAT;
  case F::Constant:
    return GX2_BLEND_MODE_BLEND_FACTOR;
  case F::OneMinusConstant:
    return GX2_BLEND_MODE_INV_BLEND_FACTOR;
  case F::Src1:
    return GX2_BLEND_MODE_SRC1_COLOR;
  case F::OneMinusSrc1:
    return GX2_BLEND_MODE_INV_SRC1_COLOR;
  case F::Src1Alpha:
    return GX2_BLEND_MODE_SRC1_ALPHA;
  case F::OneMinusSrc1Alpha:
    return GX2_BLEND_MODE_INV_SRC1_ALPHA;
  case F::One:
  default:
    return GX2_BLEND_MODE_ONE;
  }
}

GX2BlendCombineMode blend_op(wgpu::BlendOperation op) {
  switch (op) {
  case wgpu::BlendOperation::Subtract:
    return GX2_BLEND_COMBINE_MODE_SUB;
  case wgpu::BlendOperation::ReverseSubtract:
    return GX2_BLEND_COMBINE_MODE_REV_SUB;
  case wgpu::BlendOperation::Min:
    return GX2_BLEND_COMBINE_MODE_MIN;
  case wgpu::BlendOperation::Max:
    return GX2_BLEND_COMBINE_MODE_MAX;
  default:
    return GX2_BLEND_COMBINE_MODE_ADD;
  }
}

GX2CompareFunction compare_function(wgpu::CompareFunction function) {
  using C = wgpu::CompareFunction;
  switch (function) {
  case C::Never:
    return GX2_COMPARE_FUNC_NEVER;
  case C::Less:
    return GX2_COMPARE_FUNC_LESS;
  case C::Equal:
    return GX2_COMPARE_FUNC_EQUAL;
  case C::LessEqual:
    return GX2_COMPARE_FUNC_LEQUAL;
  case C::Greater:
    return GX2_COMPARE_FUNC_GREATER;
  case C::NotEqual:
    return GX2_COMPARE_FUNC_NOT_EQUAL;
  case C::GreaterEqual:
    return GX2_COMPARE_FUNC_GEQUAL;
  default:
    return GX2_COMPARE_FUNC_ALWAYS;
  }
}

GX2PrimitiveMode primitive_mode(wgpu::PrimitiveTopology topology) {
  switch (topology) {
  case wgpu::PrimitiveTopology::PointList:
    return GX2_PRIMITIVE_MODE_POINTS;
  case wgpu::PrimitiveTopology::LineList:
    return GX2_PRIMITIVE_MODE_LINES;
  case wgpu::PrimitiveTopology::LineStrip:
    return GX2_PRIMITIVE_MODE_LINE_STRIP;
  case wgpu::PrimitiveTopology::TriangleStrip:
    return GX2_PRIMITIVE_MODE_TRIANGLE_STRIP;
  default:
    return GX2_PRIMITIVE_MODE_TRIANGLES;
  }
}

GX2ChannelMask channel_mask(wgpu::ColorWriteMask mask) {
  using M = wgpu::ColorWriteMask;
  uint32_t out = 0;
  if ((mask & M::Red) != M::None) out |= GX2_CHANNEL_MASK_R;
  if ((mask & M::Green) != M::None) out |= GX2_CHANNEL_MASK_G;
  if ((mask & M::Blue) != M::None) out |= GX2_CHANNEL_MASK_B;
  if ((mask & M::Alpha) != M::None) out |= GX2_CHANNEL_MASK_A;
  return static_cast<GX2ChannelMask>(out);
}

struct AttribFormat {
  GX2AttribFormat format;
  uint32_t mask;
};

bool attrib_format(wgpu::VertexFormat format, AttribFormat& out) {
  using V = wgpu::VertexFormat;
  const auto set = [&](GX2AttribFormat f, uint32_t mask) {
    out = {f, mask};
    return true;
  };
  constexpr uint32_t X001 = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_0, GX2_SQ_SEL_0, GX2_SQ_SEL_1);
  constexpr uint32_t XY01 = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_0, GX2_SQ_SEL_1);
  constexpr uint32_t XYZ1 = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_1);
  constexpr uint32_t XYZW = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);
  switch (format) {
  case V::Float32:
    return set(GX2_ATTRIB_FORMAT_FLOAT_32, X001);
  case V::Float32x2:
    return set(GX2_ATTRIB_FORMAT_FLOAT_32_32, XY01);
  case V::Float32x3:
    return set(GX2_ATTRIB_FORMAT_FLOAT_32_32_32, XYZ1);
  case V::Float32x4:
    return set(GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32, XYZW);
  case V::Unorm8x4:
    return set(GX2_ATTRIB_FORMAT_UNORM_8_8_8_8, XYZW);
  case V::Uint8x4:
    return set(GX2_ATTRIB_FORMAT_UINT_8_8_8_8, XYZW);
  case V::Uint32:
    return set(static_cast<GX2AttribFormat>(GX2_ATTRIB_FLAG_INTEGER | GX2_ATTRIB_TYPE_32), X001);
  default:
    return false;
  }
}

// CafeGLSL allocates the programs itself; GX2 needs them 256-byte aligned in memory the
// GPU reads, so each pipeline keeps its own copy.
void* copy_program(const void* program, uint32_t size) {
  void* copy = alloc_gpu(size, GX2_SHADER_PROGRAM_ALIGNMENT);
  if (copy != nullptr) {
    std::memcpy(copy, program, size);
    // Pipelines are built on Aurora's worker threads; the GPU's shader cache is invalidated
    // when the GX2 thread first binds the pipeline (bind_render_pipeline).
    DCFlushRange(copy, size);
  }
  return copy;
}

// --- Shader cache --------------------------------------------------------------------------
//
// CafeGLSL takes a noticeable time per pipeline (on the console as well as in Cemu), and a
// new menu or scene can ask for a hundred pipelines at once. Compiled shaders are therefore
// kept in one file on the SD card, keyed by a hash of the GLSL text they were built from, and
// loaded from there on later runs. A record cut short (power off mid-write) ends the file;
// the file is rewritten without it.

constexpr const char* ShaderCachePath = "/vol/external01/wiiu/apps/Wiicompiled/shader_cache.bin";
constexpr char ShaderCacheMagic[8] = {'M', 'K', 'W', 'S', 'H', 'C', 'C', '1'};
// Bump when CafeGLSL or the record layout changes. The GLSL text is already part of the key.
constexpr uint32_t ShaderCacheVersion = 2;

struct BlobWriter {
  std::vector<uint8_t> data;
  void bytes(const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    data.insert(data.end(), b, b + n);
  }
  void u32(uint32_t v) { bytes(&v, sizeof(v)); }
  void str(const char* text) {
    const uint32_t n = text != nullptr ? static_cast<uint32_t>(std::strlen(text)) : 0;
    u32(n);
    bytes(text, n);
  }
};

struct BlobReader {
  const uint8_t* p;
  const uint8_t* end;
  bool ok = true;
  const uint8_t* take(size_t n) {
    if (!ok || static_cast<size_t>(end - p) < n) {
      ok = false;
      return nullptr;
    }
    const uint8_t* at = p;
    p += n;
    return at;
  }
  void bytes(void* out, size_t n) {
    if (const uint8_t* at = take(n)) {
      std::memcpy(out, at, n);
    }
  }
  uint32_t u32() {
    uint32_t v = 0;
    bytes(&v, sizeof(v));
    return v;
  }
  const char* str(ShaderStorage& storage) {
    const uint32_t n = u32();
    const uint8_t* at = take(n);
    return storage.names.emplace_back(at != nullptr ? reinterpret_cast<const char*>(at) : "", at != nullptr ? n : 0)
        .c_str();
  }
  uint32_t count(size_t elementSize) {
    const uint32_t n = u32();
    if (static_cast<size_t>(end - p) / std::max<size_t>(elementSize, 1) < n) {
      ok = false;
      return 0;
    }
    return n;
  }
};

template <typename Shader>
void write_stage(BlobWriter& w, const Shader& shader) {
  w.bytes(&shader.regs, sizeof(shader.regs));
  w.u32(shader.size);
  w.bytes(shader.program, shader.size);
  w.u32(shader.uniformBlockCount);
  for (uint32_t i = 0; i < shader.uniformBlockCount; ++i) {
    const auto& block = shader.uniformBlocks[i];
    w.str(block.name);
    w.u32(block.offset);
    w.u32(block.size);
  }
  // Uniform variables are left out: they only matter for uniform-register mode, and with
  // the storage buffer windows CafeGLSL lists one per array element (20000+ per shader).
  w.u32(shader.initialValueCount);
  w.bytes(shader.initialValues, shader.initialValueCount * sizeof(GX2UniformInitialValue));
  w.u32(shader.loopVarCount);
  w.bytes(shader.loopVars, shader.loopVarCount * sizeof(GX2LoopVar));
  w.u32(shader.samplerVarCount);
  for (uint32_t i = 0; i < shader.samplerVarCount; ++i) {
    const auto& var = shader.samplerVars[i];
    w.str(var.name);
    w.u32(var.type);
    w.u32(var.location);
  }
}

// Fills `shader` and `storage` from a record; the program bytes stay in the record and are
// returned for the caller to copy to aligned GPU memory.
template <typename Shader>
const uint8_t* read_stage(BlobReader& r, Shader& shader, ShaderStorage& storage) {
  r.bytes(&shader.regs, sizeof(shader.regs));
  shader.size = r.u32();
  const uint8_t* program = r.take(shader.size);
  for (uint32_t i = 0, n = r.count(12); i < n; ++i) {
    GX2UniformBlock block{};
    block.name = r.str(storage);
    block.offset = r.u32();
    block.size = r.u32();
    storage.uniformBlocks.push_back(block);
  }
  storage.initialValues.resize(r.count(sizeof(GX2UniformInitialValue)));
  r.bytes(storage.initialValues.data(), storage.initialValues.size() * sizeof(GX2UniformInitialValue));
  storage.loopVars.resize(r.count(sizeof(GX2LoopVar)));
  r.bytes(storage.loopVars.data(), storage.loopVars.size() * sizeof(GX2LoopVar));
  for (uint32_t i = 0, n = r.count(12); i < n; ++i) {
    GX2SamplerVar var{};
    var.name = r.str(storage);
    var.type = static_cast<GX2SamplerVarType>(r.u32());
    var.location = r.u32();
    storage.samplerVars.push_back(var);
  }
  shader.uniformBlockCount = static_cast<uint32_t>(storage.uniformBlocks.size());
  shader.uniformBlocks = storage.uniformBlocks.data();
  shader.uniformVarCount = 0;
  shader.uniformVars = nullptr;
  shader.initialValueCount = static_cast<uint32_t>(storage.initialValues.size());
  shader.initialValues = storage.initialValues.data();
  shader.loopVarCount = static_cast<uint32_t>(storage.loopVars.size());
  shader.loopVars = storage.loopVars.data();
  shader.samplerVarCount = static_cast<uint32_t>(storage.samplerVars.size());
  shader.samplerVars = storage.samplerVars.data();
  return program;
}

std::vector<uint8_t> write_record(GX2ShaderMode mode, const GX2VertexShader& vs, const GX2PixelShader& ps) {
  BlobWriter w;
  w.u32(mode);
  write_stage(w, vs);
  w.u32(vs.attribVarCount);
  for (uint32_t i = 0; i < vs.attribVarCount; ++i) {
    const auto& var = vs.attribVars[i];
    w.str(var.name);
    w.u32(var.type);
    w.u32(var.count);
    w.u32(var.location);
  }
  w.u32(vs.ringItemsize);
  w.u32(vs.hasStreamOut);
  w.bytes(vs.streamOutStride, sizeof(vs.streamOutStride));
  write_stage(w, ps);
  return std::move(w.data);
}

// The control-flow stack a program needs, in entries, counted the way Mesa's r600 driver
// counts it for R600/R700 (callstack_update_max_depth): a loop takes 4 elements, a push 1,
// and while any push is live 3 more (2 for the active and continue masks and 1 the hardware
// needs besides); an entry is 4 elements. CafeGLSL under-counts shaders with a branch inside
// a loop (it gave them 1 entry where they need 2), and the console's GPU then hangs on
// draws whose vertices take that branch apart; Cemu ignores the field.
uint32_t required_stack_entries(const uint8_t* program, uint32_t size) {
  uint32_t push = 0;
  uint32_t loop = 0;
  uint32_t maxElements = 0;
  for (uint32_t offset = 0; offset + 8 <= size; offset += 8) {
    uint32_t word1;
    std::memcpy(&word1, program + offset + 4, sizeof(word1)); // the program is little-endian
    word1 = __builtin_bswap32(word1);
    bool end = false;
    uint32_t pop = 0;
    if (((word1 >> 28) & 3) >= 2) { // ALU clause: CF_INST in bits 26-29
      switch ((word1 >> 26) & 0xf) {
      case 9: ++push; break;  // ALU_PUSH_BEFORE
      case 10: pop = 1; break; // ALU_POP_AFTER
      case 11: pop = 2; break; // ALU_POP2_AFTER
      default: break;
      }
    } else {
      end = (word1 >> 21) & 1;
      switch ((word1 >> 23) & 0x7f) {
      case 4: case 6: case 7: ++loop; break; // LOOP_START*
      case 5: pop = 0; if (loop > 0) { --loop; } break; // LOOP_END
      case 11: case 12: ++push; break; // PUSH, PUSH_ELSE
      case 14: pop = word1 & 7; break;  // POP
      default: break;
      }
    }
    maxElements = std::max(maxElements, loop * 4 + push + (push > 0 ? 3 : 0));
    push -= std::min(push, pop);
    if (end) {
      break;
    }
  }
  return (maxElements + 3) / 4;
}

// Gives a stage the stack it needs plus StackSpare entries (bits 8-15 of SQ_PGM_RESOURCES):
// with one spare entry the console still hung on one of the lit title-screen shaders.
constexpr uint32_t StackSpare = 4;
void fit_stack(const std::string& label, const char* stage, const uint8_t* program, uint32_t size,
               uint32_t& resources) {
  const uint32_t declared = (resources >> 8) & 0xff;
  const uint32_t required = required_stack_entries(program, size);
  const uint32_t stack = std::min<uint32_t>(std::max(declared, required) + StackSpare, 0xff);
  if (required > declared) {
    log("gx2: pipeline '%s': %s needs %u stack entries, CafeGLSL gave %u", label.c_str(), stage, required, declared);
  }
  resources = (resources & ~0xff00u) | (stack << 8);
}

// Mesa's r600 backend (CafeGLSL) gives ALU results that are only read through PV/PS the
// destination R123, its "dummy" register, and leaves it out of NUM_GPRS. Nothing documents that
// the console's GPU drops such writes. With sd:/wiiu/apps/Wiicompiled/gpu_dummy_gpr present,
// those writes go to R<NUM_GPRS> instead and NUM_GPRS grows by one, within the stage's share of
// the register file (GX2SetShaderMode's defaults: 48 for vertex, 200 for pixel shaders).
bool dummy_gpr_enabled() {
  static const bool enabled = [] {
    FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_dummy_gpr", "rb");
    if (file != nullptr) {
      std::fclose(file);
      log("gx2: gpu_dummy_gpr: writes to R123 go to a register within NUM_GPRS");
    }
    return file != nullptr;
  }();
  return enabled;
}

// Rewrites the ALU instructions of a little-endian program that write R123 to write `reg`;
// returns how many there were.
uint32_t redirect_dummy_gpr(uint8_t* program, uint32_t size, uint32_t reg) {
  const uint32_t count = size / 4;
  const auto get = [&](uint32_t i) {
    uint32_t v;
    std::memcpy(&v, program + i * 4, 4);
    return __builtin_bswap32(v);
  };
  uint32_t changed = 0;
  for (uint32_t cf = 0; 2 * cf + 1 < count; ++cf) {
    const uint32_t w0 = get(2 * cf), w1 = get(2 * cf + 1);
    if (((w1 >> 28) & 3) < 2) { // not an ALU clause
      if ((w1 >> 21) & 1) {
        break; // END_OF_PROGRAM
      }
      continue;
    }
    uint32_t slot = w0 & 0x3fffff;
    const uint32_t end = slot + ((w1 >> 18) & 0x7f) + 1;
    int literals = -1; // highest literal channel the current instruction group reads
    while (slot < end && 2 * slot + 1 < count) {
      const uint32_t a0 = get(2 * slot), a1 = get(2 * slot + 1);
      const bool op3 = ((a1 >> 15) & 7) != 0;
      const uint32_t sources[3][2] = {{a0 & 0x1ff, (a0 >> 10) & 3}, {(a0 >> 13) & 0x1ff, (a0 >> 23) & 3},
                                      {op3 ? a1 & 0x1ff : 0, (a1 >> 10) & 3}};
      for (const auto& src : sources) {
        if (src[0] == 253) { // ALU_SRC_LITERAL
          literals = std::max<int>(literals, static_cast<int>(src[1]));
        }
      }
      if ((op3 || ((a1 >> 4) & 1) != 0) && ((a1 >> 21) & 0x7f) == 123) {
        const uint32_t patched = __builtin_bswap32((a1 & ~(0x7fu << 21)) | (reg << 21));
        std::memcpy(program + (2 * slot + 1) * 4, &patched, 4);
        ++changed;
      }
      ++slot;
      if (a0 >> 31) { // last of its group: its literals follow, two per slot
        if (literals >= 0) {
          slot += static_cast<uint32_t>(literals) / 2 + 1;
        }
        literals = -1;
      }
    }
  }
  return changed;
}

void move_dummy_gpr(const std::string& label, const char* stage, void* program, uint32_t size, uint32_t& resources,
                    uint32_t limit) {
  const uint32_t gprs = resources & 0xff;
  if (program == nullptr || !dummy_gpr_enabled() || gprs >= 123) {
    return;
  }
  if (gprs + 1 > limit) {
    log("gx2: gpu_dummy_gpr: '%s' %s already uses %u GPRs, left as it is", label.c_str(), stage, gprs);
    return;
  }
  if (redirect_dummy_gpr(static_cast<uint8_t*>(program), size, gprs) != 0) {
    resources = (resources & ~0xffu) | (gprs + 1);
    DCFlushRange(program, size);
  }
}

bool read_record(const std::vector<uint8_t>& record, WGPURenderPipelineImpl& pipeline) {
  BlobReader r{record.data(), record.data() + record.size()};
  auto& vs = pipeline.vertexShader;
  auto& ps = pipeline.pixelShader;
  pipeline.shaderMode = static_cast<GX2ShaderMode>(r.u32());
  const uint8_t* vsProgram = read_stage(r, vs, pipeline.vertexStorage);
  auto& storage = pipeline.vertexStorage;
  for (uint32_t i = 0, n = r.count(16); i < n; ++i) {
    GX2AttribVar var{};
    var.name = r.str(storage);
    var.type = static_cast<GX2ShaderVarType>(r.u32());
    var.count = r.u32();
    var.location = r.u32();
    storage.attribVars.push_back(var);
  }
  vs.attribVarCount = static_cast<uint32_t>(storage.attribVars.size());
  vs.attribVars = storage.attribVars.data();
  vs.ringItemsize = r.u32();
  vs.hasStreamOut = static_cast<BOOL>(r.u32());
  r.bytes(vs.streamOutStride, sizeof(vs.streamOutStride));
  const uint8_t* psProgram = read_stage(r, ps, pipeline.pixelStorage);
  if (!r.ok || r.p != r.end || vsProgram == nullptr || psProgram == nullptr) {
    return false;
  }
  vs.mode = pipeline.shaderMode;
  ps.mode = pipeline.shaderMode;
  fit_stack(pipeline.label, "vs", vsProgram, vs.size, vs.regs.sq_pgm_resources_vs);
  fit_stack(pipeline.label, "ps", psProgram, ps.size, ps.regs.sq_pgm_resources_ps);
  // With sd:/wiiu/apps/Wiicompiled/gpu_ps_gprs holding words <label part>=<n>, those
  // pipelines' pixel shaders declare n GPRs (bits 0-7) without changing their code, to tell
  // whether the GPR count itself makes the console's GPU hang.
  static const std::string psGprs = [] {
    std::string value;
    if (FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_ps_gprs", "rb")) {
      char buffer[256] = {};
      value.assign(buffer, std::fread(buffer, 1, sizeof(buffer) - 1, file));
      std::fclose(file);
    }
    return value;
  }();
  for (size_t at = 0; at < psGprs.size();) {
    size_t end = psGprs.find_first_of(" ,;\r\n", at);
    end = end == std::string::npos ? psGprs.size() : end;
    const std::string word = psGprs.substr(at, end - at);
    at = end + 1;
    const size_t eq = word.find('=');
    if (eq != std::string::npos && pipeline.label.find(word.substr(0, eq)) != std::string::npos) {
      const uint32_t gprs = static_cast<uint32_t>(std::strtoul(word.c_str() + eq + 1, nullptr, 10)) & 0xff;
      ps.regs.sq_pgm_resources_ps = (ps.regs.sq_pgm_resources_ps & ~0xffu) | gprs;
      log("gx2: gpu_ps_gprs: '%s' pixel shader declares %u GPRs", pipeline.label.c_str(), gprs);
    }
  }
  pipeline.vertexProgram = copy_program(vsProgram, vs.size);
  pipeline.pixelProgram = copy_program(psProgram, ps.size);
  move_dummy_gpr(pipeline.label, "vs", pipeline.vertexProgram, vs.size, vs.regs.sq_pgm_resources_vs, 48);
  move_dummy_gpr(pipeline.label, "ps", pipeline.pixelProgram, ps.size, ps.regs.sq_pgm_resources_ps, 200);
  vs.program = pipeline.vertexProgram;
  ps.program = pipeline.pixelProgram;
  return pipeline.vertexProgram != nullptr && pipeline.pixelProgram != nullptr;
}

uint64_t shader_key(const std::string& vertex, const std::string& fragment) {
  uint64_t hash = 0xcbf29ce484222325ull;
  const auto mix = [&](const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
      hash = (hash ^ b[i]) * 0x100000001b3ull;
    }
  };
  const uint32_t header[3] = {ShaderCacheVersion, static_cast<uint32_t>(vertex.size()),
                              static_cast<uint32_t>(fragment.size())};
  mix(header, sizeof(header));
  mix(vertex.data(), vertex.size());
  mix(fragment.data(), fragment.size());
  return hash;
}

constexpr uint32_t MaxCompileAttempts = 32;
constexpr uint32_t EmptyVertexProgramSize = 16;

std::mutex g_cacheMutex;
bool g_cacheLoaded = false;
std::unordered_map<uint64_t, std::vector<uint8_t>> g_cacheRecords;
std::FILE* g_cacheFile = nullptr; // open for appending
uint32_t g_cacheHits = 0, g_cacheMisses = 0;

void append_record_locked(uint64_t key, const std::vector<uint8_t>& record) {
  if (g_cacheFile == nullptr) {
    return;
  }
  const auto size = static_cast<uint32_t>(record.size());
  std::fwrite(&key, sizeof(key), 1, g_cacheFile);
  std::fwrite(&size, sizeof(size), 1, g_cacheFile);
  std::fwrite(record.data(), 1, record.size(), g_cacheFile);
  std::fflush(g_cacheFile);
}

void load_cache_locked() {
  g_cacheLoaded = true;
  std::vector<uint8_t> file;
  if (std::FILE* in = std::fopen(ShaderCachePath, "rb")) {
    std::fseek(in, 0, SEEK_END);
    const long size = std::ftell(in);
    std::fseek(in, 0, SEEK_SET);
    if (size > 0) {
      file.resize(static_cast<size_t>(size));
      file.resize(std::fread(file.data(), 1, file.size(), in));
    }
    std::fclose(in);
  }
  BlobReader r{file.data(), file.data() + file.size()};
  char magic[8]{};
  r.bytes(magic, sizeof(magic));
  bool whole = r.ok && std::memcmp(magic, ShaderCacheMagic, sizeof(magic)) == 0 && r.u32() == ShaderCacheVersion;
  while (whole && r.p != r.end) {
    uint64_t key = 0;
    r.bytes(&key, sizeof(key));
    const uint32_t size = r.u32();
    const uint8_t* at = r.take(size);
    if (!r.ok) {
      whole = false;
      break;
    }
    g_cacheRecords[key].assign(at, at + size);
  }
  if (whole) {
    g_cacheFile = std::fopen(ShaderCachePath, "ab");
  } else {
    // Missing, from another version, or cut short: start it again with what was readable.
    g_cacheFile = std::fopen(ShaderCachePath, "wb");
    if (g_cacheFile != nullptr) {
      std::fwrite(ShaderCacheMagic, 1, sizeof(ShaderCacheMagic), g_cacheFile);
      std::fwrite(&ShaderCacheVersion, sizeof(ShaderCacheVersion), 1, g_cacheFile);
      for (const auto& [key, record] : g_cacheRecords) {
        append_record_locked(key, record);
      }
    }
  }
  log("gx2: shader cache: %zu pipelines on SD%s", g_cacheRecords.size(),
      g_cacheFile == nullptr ? " (cannot write the cache file)" : "");
}

// Pipelines that differ only in fixed-function state share their shaders, so records stay
// in memory for the whole run.
std::vector<uint8_t> find_cached(uint64_t key) {
  std::lock_guard lock{g_cacheMutex};
  if (!g_cacheLoaded) {
    load_cache_locked();
  }
  std::vector<uint8_t> record;
  if (const auto it = g_cacheRecords.find(key); it != g_cacheRecords.end()) {
    record = it->second;
    ++g_cacheHits;
  } else {
    ++g_cacheMisses;
  }
  return record;
}

void store_cached(uint64_t key, const std::vector<uint8_t>& record) {
  std::lock_guard lock{g_cacheMutex};
  if (g_cacheRecords.emplace(key, record).second) {
    append_record_locked(key, record);
  }
}

int32_t find_block(const GX2UniformBlock* blocks, uint32_t count, const std::string& name) {
  for (uint32_t i = 0; i < count; ++i) {
    if (name == blocks[i].name) {
      return static_cast<int32_t>(blocks[i].offset);
    }
  }
  return -1;
}

int32_t find_sampler(const GX2SamplerVar* samplers, uint32_t count, const std::string& name) {
  for (uint32_t i = 0; i < count; ++i) {
    if (name == samplers[i].name) {
      return static_cast<int32_t>(samplers[i].location);
    }
  }
  return -1;
}

// Uniform blocks and samplers of one stage, by the slots CafeGLSL assigned. Blocks and
// samplers the compiler optimised out are not listed and need no binding.
void collect_bindings(WGPURenderPipelineImpl& pipeline, const wgsl::StageReflection& reflection, bool pixel,
                      const GX2UniformBlock* blocks, uint32_t blockCount, const GX2SamplerVar* samplers,
                      uint32_t samplerCount) {
  for (const auto& uniform : reflection.uniforms) {
    const int32_t slot = find_block(blocks, blockCount, uniform.block);
    if (slot >= 0) {
      pipeline.uniformBlocks.push_back({UniformBlockBinding::Source::Uniform, pixel, static_cast<uint32_t>(slot),
                                        uniform.group, uniform.binding, -1, 1, uniform.size});
    }
  }
  for (const auto& window : reflection.windows) {
    const int32_t slot = find_block(blocks, blockCount, window.block);
    if (slot >= 0) {
      pipeline.uniformBlocks.push_back({UniformBlockBinding::Source::Window, pixel, static_cast<uint32_t>(slot),
                                        window.group, window.binding, window.immOffset, window.immUnit, 65536});
    }
  }
  if (reflection.usesImmediates) {
    const int32_t slot = find_block(blocks, blockCount, wgsl::ImmediateBlock);
    if (slot >= 0) {
      pipeline.uniformBlocks.push_back(
          {UniformBlockBinding::Source::Immediates, pixel, static_cast<uint32_t>(slot), 0, 0, -1, 1, 0});
    }
  }
  for (const auto& sampler : reflection.samplers) {
    const int32_t location = find_sampler(samplers, samplerCount, sampler.name);
    if (location >= 0) {
      pipeline.samplers.push_back({pixel, static_cast<uint32_t>(location), sampler.textureGroup, sampler.textureBinding,
                                   sampler.samplerGroup, sampler.samplerBinding});
    }
  }
}

bool build_fetch_shader(WGPURenderPipelineImpl& pipeline, const wgpu::VertexState& vertex) {
  std::vector<GX2AttribStream> streams;
  for (size_t b = 0; b < vertex.bufferCount; ++b) {
    const auto& layout = vertex.buffers[b];
    if (layout.attributeCount == 0) {
      continue;
    }
    pipeline.vertexBuffers.push_back({static_cast<uint32_t>(b), static_cast<uint32_t>(layout.arrayStride)});
    for (size_t a = 0; a < layout.attributeCount; ++a) {
      const auto& attribute = layout.attributes[a];
      AttribFormat format{};
      if (!attrib_format(attribute.format, format)) {
        log("gx2: pipeline '%s': vertex format %u not supported", pipeline.label.c_str(),
            static_cast<unsigned>(attribute.format));
        return false;
      }
      GX2AttribStream stream{};
      stream.location = attribute.shaderLocation;
      stream.buffer = static_cast<uint32_t>(b);
      stream.offset = static_cast<uint32_t>(attribute.offset);
      stream.format = format.format;
      stream.type = layout.stepMode == wgpu::VertexStepMode::Instance ? GX2_ATTRIB_INDEX_PER_INSTANCE
                                                                       : GX2_ATTRIB_INDEX_PER_VERTEX;
      stream.aluDivisor = 0;
      stream.mask = format.mask;
      stream.endianSwap = GX2_ENDIAN_SWAP_DEFAULT;
      streams.push_back(stream);
    }
  }
  const auto count = static_cast<uint32_t>(streams.size());
  const uint32_t size =
      GX2CalcFetchShaderSizeEx(count, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
  pipeline.fetchProgram = alloc_gpu(size, GX2_SHADER_PROGRAM_ALIGNMENT);
  if (pipeline.fetchProgram == nullptr) {
    return false;
  }
  // GX2InitFetchShaderEx leaves the padding after its instructions as it was. Without
  // attributes the program is a lone RETURN in 16 bytes, and Cemu, not recognising that as
  // a CF program, scans every word of it for vertex fetches: whatever an earlier allocation
  // left in the padding became attributes of format 0, and Cemu crashed building the
  // pipeline. Zeroed padding holds no instruction.
  std::memset(pipeline.fetchProgram, 0, size);
  GX2InitFetchShaderEx(&pipeline.fetchShader, static_cast<uint8_t*>(pipeline.fetchProgram), count, streams.data(),
                       GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
  DCFlushRange(pipeline.fetchProgram, size); // GPU side: bind_render_pipeline
  return true;
}

void set_fixed_function_state(WGPURenderPipelineImpl& pipeline, const wgpu::RenderPipelineDescriptor& descriptor) {
  pipeline.primitive = primitive_mode(descriptor.primitive.topology);
  pipeline.frontFace = descriptor.primitive.frontFace == wgpu::FrontFace::CW ? GX2_FRONT_FACE_CW : GX2_FRONT_FACE_CCW;
  pipeline.cullFront = descriptor.primitive.cullMode == wgpu::CullMode::Front;
  pipeline.cullBack = descriptor.primitive.cullMode == wgpu::CullMode::Back;
  if (const auto* depth = descriptor.depthStencil) {
    const auto compare = depth->depthCompare == wgpu::CompareFunction::Undefined ? wgpu::CompareFunction::Always
                                                                                   : depth->depthCompare;
    pipeline.depthWrite = static_cast<wgpu::OptionalBool>(depth->depthWriteEnabled) == wgpu::OptionalBool::True;
    pipeline.depthTest = compare != wgpu::CompareFunction::Always || pipeline.depthWrite;
    pipeline.depthCompare = compare_function(compare);
    if (depth->depthBias != 0 || depth->depthBiasSlopeScale != 0.f) {
      log_unimplemented("depth bias");
    }
  }
  if (const auto* fragment = descriptor.fragment) {
    pipeline.targetCount = static_cast<uint32_t>(std::min<size_t>(fragment->targetCount, 8));
    for (uint32_t i = 0; i < pipeline.targetCount; ++i) {
      const auto& target = fragment->targets[i];
      auto& out = pipeline.targets[i];
      out.mask = target.format == wgpu::TextureFormat::Undefined ? static_cast<GX2ChannelMask>(0) : channel_mask(target.writeMask);
      if (const auto* blend = target.blend) {
        const bool passThrough = blend->color.operation == wgpu::BlendOperation::Add &&
                                 blend->color.srcFactor == wgpu::BlendFactor::One &&
                                 blend->color.dstFactor == wgpu::BlendFactor::Zero &&
                                 blend->alpha.operation == wgpu::BlendOperation::Add &&
                                 blend->alpha.srcFactor == wgpu::BlendFactor::One &&
                                 blend->alpha.dstFactor == wgpu::BlendFactor::Zero;
        out.enable = !passThrough;
        out.colorSrc = blend_mode(blend->color.srcFactor);
        out.colorDst = blend_mode(blend->color.dstFactor);
        out.colorOp = blend_op(blend->color.operation);
        out.alphaSrc = blend_mode(blend->alpha.srcFactor);
        out.alphaDst = blend_mode(blend->alpha.dstFactor);
        out.alphaOp = blend_op(blend->alpha.operation);
      }
    }
  }
}

std::string entry_name(wgpu::StringView view, const char* fallback) {
  const std::string_view name(view);
  return name.empty() ? std::string(fallback) : std::string(name);
}

} // namespace

void build_render_pipeline(WGPURenderPipelineImpl& pipeline, const wgpu::RenderPipelineDescriptor& descriptor) {
  pipeline.topology = descriptor.primitive.topology;
  set_fixed_function_state(pipeline, descriptor);

  const auto* vertexModule = descriptor.vertex.module.Get();
  const auto* fragmentModule = descriptor.fragment != nullptr ? descriptor.fragment->module.Get() : nullptr;
  if (vertexModule == nullptr || vertexModule->wgsl.empty()) {
    log("gx2: pipeline '%s' has no WGSL vertex module", pipeline.label.c_str());
    return;
  }
  if (fragmentModule == nullptr) {
    log_unimplemented("render pipeline without a fragment stage");
    return;
  }
  if (fragmentModule != vertexModule && fragmentModule->wgsl != vertexModule->wgsl) {
    log_unimplemented("render pipeline with different vertex and fragment modules");
    return;
  }

  const auto translated = wgsl::translate(vertexModule->wgsl, entry_name(descriptor.vertex.entryPoint, "vs_main"),
                                          entry_name(descriptor.fragment->entryPoint, "fs_main"));
  dump_shader(pipeline.label, "wgsl", vertexModule->wgsl);
  dump_shader(pipeline.label, "vert", translated.vertex);
  dump_shader(pipeline.label, "frag", translated.fragment);
  if (!translated.error.empty()) {
    log("gx2: pipeline '%s': WGSL translation failed: %s", pipeline.label.c_str(), translated.error.c_str());
    return;
  }

  const std::string vertexSource = lab_override(pipeline.label, "vert", translated.vertex);
  std::string fragmentSource = lab_override(pipeline.label, "frag", translated.fragment);
  // With sd:/wiiu/apps/Wiicompiled/gpu_frag_test, the fragment shaders of the pipelines it
  // names (parts of their labels) are changed, to find what in them hangs the console's GPU.
  // Words in the file: flat (a flat magenta shader that samples nothing), rt (sample the
  // first non-render-target texture in place of every other one), nodiscard, noproj (no
  // projective division) and nobias (no LOD bias); every other word names pipelines.
  static const std::vector<std::string> fragTest = [] {
    std::vector<std::string> words;
    if (FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_frag_test", "rb")) {
      char buffer[256] = {};
      const std::string text(buffer, std::fread(buffer, 1, sizeof(buffer) - 1, file));
      std::fclose(file);
      for (size_t at = 0; at < text.size();) {
        size_t end = text.find_first_of(" ,;\r\n", at);
        end = end == std::string::npos ? text.size() : end;
        if (end > at) {
          words.push_back(text.substr(at, end - at));
        }
        at = end + 1;
      }
    }
    return words;
  }();
  const auto fragTestHas = [&](const char* word) {
    return std::find(fragTest.begin(), fragTest.end(), word) != fragTest.end();
  };
  bool fragTestPipeline = false;
  for (const std::string& word : fragTest) {
    if (word != "flat" && word != "rt" && word != "nodiscard" && word != "noproj" && word != "nobias" && word.find('=') == std::string::npos &&
        pipeline.label.find(word) != std::string::npos) {
      fragTestPipeline = true;
    }
  }
  const auto replace_all = [](std::string& text, const std::string& from, const std::string& to) {
    for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size()) {
      text.replace(at, from.size(), to);
    }
  };
  if (fragTestPipeline) {
    if (fragTestHas("flat")) {
      fragmentSource = "#version 400\n#extension GL_ARB_separate_shader_objects : enable\n"
                       "layout(location = 0) out vec4 q_o0;\nvoid main() { q_o0 = vec4(1.0, 0.0, 1.0, 1.0); }\n";
    }
    if (fragTestHas("rt")) {
      // Every texture() call samples sampler q_t1_*, the plain texture of these shaders.
      const size_t decl = fragmentSource.find("uniform sampler2D q_t1_");
      if (decl != std::string::npos) {
        const size_t nameAt = decl + std::strlen("uniform sampler2D ");
        const std::string plain = fragmentSource.substr(nameAt, fragmentSource.find(';', nameAt) - nameAt);
        for (size_t at = 0; (at = fragmentSource.find("texture(q_t", at)) != std::string::npos;) {
          const size_t nameStart = at + std::strlen("texture(");
          const size_t nameEnd = fragmentSource.find(',', nameStart);
          fragmentSource.replace(nameStart, nameEnd - nameStart, plain);
          at = nameStart + plain.size();
        }
      }
    }
    if (fragTestHas("nodiscard")) {
      replace_all(fragmentSource, "discard;", "q_o0 = vec4(0.0);");
    }
    if (fragTestHas("noproj")) {
      replace_all(fragmentSource, "_uvw.z != 0.0)", "_uvw.z != 0.0 && false)");
    }
    if (fragTestHas("nobias")) {
      for (int n = 0; n < 8; ++n) {
        replace_all(fragmentSource, ", ubuf.tex" + std::to_string(n) + "_size_bias.z)", ")");
      }
    }
    log("gx2: gpu_frag_test: changed the fragment shader of '%s'", pipeline.label.c_str());
  }
  // gpu_frag_test words of the form <label part>=<variant> give that pipeline a reduced
  // fragment shader built from its own declarations, from parts joined by '+': varyings
  // (reads the varyings), tex (samples its textures at a constant coordinate), uv (samples
  // them at the first two- or three-component varying) and ubo (reads its uniform block).
  // Each pipeline can get its own variant, so one run tests several.
  for (const std::string& word : fragTest) {
    const size_t eq = word.find('=');
    if (eq == std::string::npos || pipeline.label.find(word.substr(0, eq)) == std::string::npos) {
      continue;
    }
    const std::string variant = word.substr(eq + 1);
    const auto part = [&](const char* name) {
      return ("+" + variant + "+").find(std::string("+") + name + "+") != std::string::npos;
    };
    const bool wantTex = part("tex") || part("uv");
    std::string coordinate = "vec2(0.5)"; // the uv part replaces it with a varying
    std::vector<std::string> samplers;
    const std::string& source = translated.fragment;
    std::string decls;
    std::string body;
    // Copy the struct, uniform block, sampler and input declarations line by line.
    bool inBlock = false;
    for (size_t at = 0; at < source.size();) {
      size_t end = source.find('\n', at);
      end = end == std::string::npos ? source.size() : end;
      const std::string line = source.substr(at, end - at);
      at = end + 1;
      if (line.rfind("void main", 0) == 0) {
        break;
      }
      const bool starts = line.rfind("struct ", 0) == 0 || line.rfind("layout(std140)", 0) == 0;
      if (starts || inBlock) {
        decls += line + "\n";
        inBlock = line != "};";
        if (starts && line.back() == ';') {
          inBlock = false;
        }
        continue;
      }
      if (line.rfind("uniform sampler", 0) == 0 && wantTex) {
        const size_t name = line.rfind(' ') + 1;
        samplers.push_back(line.substr(name, line.size() - name - 1));
        decls += line + "\n";
      }
      if (line.rfind("layout(location = ", 0) == 0 && line.find(") in ") != std::string::npos &&
          (part("varyings") || part("uv"))) {
        const size_t name = line.rfind(' ') + 1;
        const std::string input = line.substr(name, line.size() - name - 1);
        decls += line + "\n";
        if (part("varyings")) {
          body += "  q_o0 += vec4(" + input + ".x);\n";
        }
        if (part("uv") && coordinate == "vec2(0.5)" && line.find(" in float ") == std::string::npos &&
            line.find(" in vec4 ") == std::string::npos) {
          coordinate = input + ".xy";
        }
      }
    }
    for (const std::string& sampler : samplers) {
      body += "  q_o0 += texture(" + sampler + ", " + coordinate + ");\n";
    }
    if (part("ubo")) {
      body += "  q_o0 += ubuf.tevreg1 + ubuf.tex0_size_bias;\n";
    }
    fragmentSource = "#version 400\n#extension GL_ARB_separate_shader_objects : enable\n" + decls +
                     "layout(location = 0) out vec4 q_o0;\nvoid main() {\n  q_o0 = vec4(0.0);\n" + body + "}\n";
    log("gx2: gpu_frag_test: '%s' gets the '%s' fragment shader", pipeline.label.c_str(), variant.c_str());
  }
  const uint64_t key = shader_key(vertexSource, fragmentSource);
  std::vector<uint8_t> record = find_cached(key);
  if (record.empty()) {
    GX2VertexShader* vs = nullptr;
    GX2PixelShader* ps = nullptr;
    GX2ShaderMode mode = GLSL_SHADER_MODE_ERROR;
    static char infoLog[4096]; // one compile at a time (the compiler thread)
    uint32_t attempts = 0;
    run_on_compiler_thread([&] {
      // Some compiles soon after start-up come back as an empty program pair (a 16-byte
      // vertex shader that exports nothing, seen in Cemu for compiles 2 to ~13 of a run,
      // whatever the shader). No real vertex shader is that small, so such a result is
      // compiled again; the compiler recovers after a few more compiles.
      for (attempts = 1; attempts <= MaxCompileAttempts; ++attempts) {
        infoLog[0] = '\0';
        vs = nullptr;
        ps = nullptr;
        mode = CompileShaderPair(vertexSource.c_str(), fragmentSource.c_str(), GLSL_COMPILE_BLOCK, &vs, &ps,
                                 infoLog, sizeof(infoLog), GLSL_COMPILER_FLAG_NONE);
        const bool compiled = mode != GLSL_SHADER_MODE_ERROR && vs != nullptr && ps != nullptr;
        if (compiled && vs->size > EmptyVertexProgramSize) {
          record = write_record(mode, *vs, *ps);
        }
        FreeShaders(vs, ps);
        if (!compiled || !record.empty()) {
          break;
        }
      }
    });
    if (attempts > 1) {
      log("gx2: pipeline '%s': compiled %u times before CafeGLSL gave a non-empty program", pipeline.label.c_str(),
          attempts);
    }
    if (record.empty()) {
      log("gx2: pipeline '%s': CafeGLSL failed: %s", pipeline.label.c_str(), infoLog);
      return;
    }
    store_cached(key, record);
  }
  if (!read_record(record, pipeline)) {
    log("gx2: pipeline '%s': unreadable shader cache record or out of memory", pipeline.label.c_str());
    return;
  }
  const auto& vs = pipeline.vertexShader;
  const auto& ps = pipeline.pixelShader;
  dump_program(pipeline.label, "vs", pipeline.vertexProgram, vs.size);
  dump_program(pipeline.label, "ps", pipeline.pixelProgram, ps.size);
  pipeline.immediateSize = translated.immediateSize;
  collect_bindings(pipeline, translated.vertexReflection, false, vs.uniformBlocks, vs.uniformBlockCount,
                   vs.samplerVars, vs.samplerVarCount);
  collect_bindings(pipeline, translated.fragmentReflection, true, ps.uniformBlocks, ps.uniformBlockCount,
                   ps.samplerVars, ps.samplerVarCount);
  if (!build_fetch_shader(pipeline, descriptor.vertex)) {
    return;
  }
  pipeline.runnable = true;
}

void bind_render_pipeline(const WGPURenderPipelineImpl& pipeline) {
  // GX2Invalidate puts a cache flush into the command buffer, so it belongs on the GX2 thread:
  // called from the worker that built the pipeline it raced the GX2 thread's own commands, and
  // the console's GPU hung (Cemu did not mind).
  if (!pipeline.gpuCachesInvalidated) {
    // With sd:/wiiu/apps/Wiicompiled/gpu_log_shaders present, each pipeline's register and
    // stack needs are logged when it is first bound.
    static const bool logShaders = [] {
      FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/gpu_log_shaders", "rb");
      if (file != nullptr) {
        std::fclose(file);
      }
      return file != nullptr;
    }();
    if (logShaders) {
      const uint32_t vs = pipeline.vertexShader.regs.sq_pgm_resources_vs;
      const uint32_t ps = pipeline.pixelShader.regs.sq_pgm_resources_ps;
      log("gx2: shader '%s': mode %u, vs %u GPRs stack %u (%u bytes), ps %u GPRs stack %u (%u bytes)",
          pipeline.label.c_str(), static_cast<unsigned>(pipeline.shaderMode), vs & 0xff, (vs >> 8) & 0xff,
          pipeline.vertexShader.size, ps & 0xff, (ps >> 8) & 0xff, pipeline.pixelShader.size);
      const auto& v = pipeline.vertexShader.regs;
      const auto& p = pipeline.pixelShader.regs;
      char ids[160] = {};
      size_t used = 0;
      for (uint32_t i = 0; i < std::min<uint32_t>(v.num_spi_vs_out_id, 10) && used + 12 < sizeof(ids); ++i) {
        used += std::snprintf(ids + used, sizeof(ids) - used, " %08x", v.spi_vs_out_id[i]);
      }
      char cntls[400] = {};
      used = 0;
      for (uint32_t i = 0; i < std::min<uint32_t>(p.num_spi_ps_input_cntl, 32) && used + 12 < sizeof(cntls); ++i) {
        used += std::snprintf(cntls + used, sizeof(cntls) - used, " %08x", p.spi_ps_input_cntls[i]);
      }
      log("gx2: shader '%s': vs out_config %08x ids%s; ps in_control %08x %08x exports %08x z %08x cntls%s",
          pipeline.label.c_str(), v.spi_vs_out_config, ids, p.spi_ps_in_control_0, p.spi_ps_in_control_1,
          p.sq_pgm_exports_ps, p.spi_input_z, cntls);
    }
    GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, pipeline.fetchProgram, pipeline.fetchShader.size);
    GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, pipeline.vertexProgram, pipeline.vertexShader.size);
    GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, pipeline.pixelProgram, pipeline.pixelShader.size);
    pipeline.gpuCachesInvalidated = true;
  }
  GX2SetShaderMode(pipeline.shaderMode);
  GX2SetFetchShader(&pipeline.fetchShader);
  GX2SetVertexShader(&pipeline.vertexShader);
  GX2SetPixelShader(&pipeline.pixelShader);

  GX2SetCullOnlyControl(pipeline.frontFace, pipeline.cullFront ? TRUE : FALSE, pipeline.cullBack ? TRUE : FALSE);
  GX2SetDepthOnlyControl(pipeline.depthTest ? TRUE : FALSE, pipeline.depthWrite ? TRUE : FALSE,
                         pipeline.depthCompare);
  uint8_t blendMask = 0;
  GX2ChannelMask masks[8]{};
  for (uint32_t i = 0; i < pipeline.targetCount; ++i) {
    const auto& target = pipeline.targets[i];
    masks[i] = target.mask;
    if (target.enable) {
      blendMask |= static_cast<uint8_t>(1u << i);
      GX2SetBlendControl(static_cast<GX2RenderTarget>(GX2_RENDER_TARGET_0 + i), target.colorSrc, target.colorDst,
                         target.colorOp, TRUE, target.alphaSrc, target.alphaDst, target.alphaOp);
    }
  }
  GX2SetTargetChannelMasks(masks[0], masks[1], masks[2], masks[3], masks[4], masks[5], masks[6], masks[7]);
  GX2SetColorControl(GX2_LOGIC_OP_COPY, blendMask, FALSE, pipeline.targetCount != 0 ? TRUE : FALSE);
  GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.f);
}

} // namespace mkw::gx2

WGPURenderPipelineImpl::~WGPURenderPipelineImpl() {
  mkw::gx2::free_gpu(vertexProgram);
  mkw::gx2::free_gpu(pixelProgram);
  mkw::gx2::free_gpu(fetchProgram);
}
