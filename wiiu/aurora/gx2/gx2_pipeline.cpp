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

#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>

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

OSThread g_compilerThread;
void* g_compilerStack = nullptr;
std::mutex g_compilerMutex;
std::condition_variable g_compilerWake, g_compilerDone;
std::function<void()> g_compilerJob;
bool g_compilerJobDone = false;
std::mutex g_compilerCallMutex; // one caller at a time

int compiler_main(int, void*) {
  InitGLSLCompiler();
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
                        static_cast<uint8_t*>(g_compilerStack) + CompilerStackSize, CompilerStackSize, 16,
                        OS_THREAD_ATTRIB_AFFINITY_CPU1)) {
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
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, copy, size);
  }
  return copy;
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
  GX2InitFetchShaderEx(&pipeline.fetchShader, static_cast<uint8_t*>(pipeline.fetchProgram), count, streams.data(),
                       GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
  GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, pipeline.fetchProgram, size);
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

  GX2VertexShader* vs = nullptr;
  GX2PixelShader* ps = nullptr;
  GX2ShaderMode mode = GLSL_SHADER_MODE_ERROR;
  static char infoLog[4096];
  const std::string vertexSource = lab_override(pipeline.label, "vert", translated.vertex);
  const std::string fragmentSource = lab_override(pipeline.label, "frag", translated.fragment);
  run_on_compiler_thread([&] {
    infoLog[0] = '\0';
    mode = CompileShaderPair(vertexSource.c_str(), fragmentSource.c_str(), GLSL_COMPILE_BLOCK, &vs, &ps,
                             infoLog, sizeof(infoLog), GLSL_COMPILER_FLAG_NONE);
  });
  if (mode == GLSL_SHADER_MODE_ERROR || vs == nullptr || ps == nullptr) {
    log("gx2: pipeline '%s': CafeGLSL failed: %s", pipeline.label.c_str(), infoLog);
    FreeShaders(vs, ps);
    return;
  }

  pipeline.shaderMode = mode;
  pipeline.vertexShader = vs;
  pipeline.pixelShader = ps;
  pipeline.vertexProgram = copy_program(vs->program, vs->size);
  pipeline.pixelProgram = copy_program(ps->program, ps->size);
  if (pipeline.vertexProgram == nullptr || pipeline.pixelProgram == nullptr) {
    log("gx2: pipeline '%s': out of memory for shader programs", pipeline.label.c_str());
    return;
  }
  dump_program(pipeline.label, "vs", pipeline.vertexProgram, vs->size);
  dump_program(pipeline.label, "ps", pipeline.pixelProgram, ps->size);
  pipeline.immediateSize = translated.immediateSize;
  collect_bindings(pipeline, translated.vertexReflection, false, vs->uniformBlocks, vs->uniformBlockCount,
                   vs->samplerVars, vs->samplerVarCount);
  collect_bindings(pipeline, translated.fragmentReflection, true, ps->uniformBlocks, ps->uniformBlockCount,
                   ps->samplerVars, ps->samplerVarCount);
  if (!build_fetch_shader(pipeline, descriptor.vertex)) {
    return;
  }
  pipeline.runnable = true;
}

void bind_render_pipeline(const WGPURenderPipelineImpl& pipeline) {
  GX2SetShaderMode(pipeline.shaderMode);
  GX2SetFetchShader(&pipeline.fetchShader);
  // The GX2 shader structs point at CafeGLSL's copy of the program; bind ours.
  GX2VertexShader vs = *pipeline.vertexShader;
  vs.program = pipeline.vertexProgram;
  GX2SetVertexShader(&vs);
  GX2PixelShader ps = *pipeline.pixelShader;
  ps.program = pipeline.pixelProgram;
  GX2SetPixelShader(&ps);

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
  FreeShaders(vertexShader, pixelShader);
  mkw::gx2::free_gpu(vertexProgram);
  mkw::gx2::free_gpu(pixelProgram);
  mkw::gx2::free_gpu(fetchProgram);
}
