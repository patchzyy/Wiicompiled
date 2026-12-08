// WGSL to GLSL translation for the GX2 backend.
//
// Aurora writes all its shaders in WGSL, and the Wii U compiles GLSL (CafeGLSL, Mesa's r600
// backend for Latte). This translates the subset of WGSL that Aurora generates into a GLSL
// vertex and pixel shader pair, so Aurora's shader generator stays unchanged.
//
// Latte has no storage buffers, only uniform blocks of at most 64 KiB, which GX2 can bind at
// any 256-byte aligned address. A read-only storage buffer therefore becomes one or more
// "windows": uniform blocks the backend binds per draw. Each access to a storage buffer is
// keyed by the immediate field its offset starts from (Aurora addresses vertex data as
// imm.vtx_start + ... and attribute arrays as imm.array_startN.c + ...), so every attribute
// array gets a window of its own and the backend rebases that immediate field to the window.
//
// Portable C++ without Cafe OS dependencies: it is also built for the host to test it.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mkw::wgsl {

// A var<uniform> binding, read through a uniform block of the same layout (std140 matches
// WGSL's uniform address space for everything Aurora declares).
struct UniformBinding {
  std::string block;
  uint32_t group = 0;
  uint32_t binding = 0;
  uint32_t size = 0; // Size of the declared type in bytes.
};

// A window on a read-only storage buffer, bound as a uniform block of at most 64 KiB.
struct StorageWindow {
  std::string block;
  uint32_t group = 0;
  uint32_t binding = 0;
  // Byte offset in the immediate data of the u32 the window starts from, or -1 to bind the
  // buffer from its start.
  int32_t immOffset = -1;
  // Bytes per unit of that immediate value: 1 for byte offsets, 4 for word indices.
  uint32_t immUnit = 1;
};

// A combined GLSL sampler for one texture and sampler pair.
struct SamplerBinding {
  std::string name;
  uint32_t textureGroup = 0;
  uint32_t textureBinding = 0;
  uint32_t samplerGroup = 0;
  uint32_t samplerBinding = 0;
};

struct StageReflection {
  std::vector<UniformBinding> uniforms;
  std::vector<StorageWindow> windows;
  std::vector<SamplerBinding> samplers;
  bool usesImmediates = false; // Read through the uniform block named ImmediateBlock.
};

struct VertexInput {
  uint32_t location = 0;
  uint32_t components = 0; // 1 to 4
  bool isFloat = true;
  bool isSigned = false;
};

inline constexpr const char* ImmediateBlock = "UB_imm";

struct Result {
  std::string error; // Empty on success.
  std::string vertex;
  std::string fragment; // Empty when no fragment entry point was asked for.
  StageReflection vertexReflection;
  StageReflection fragmentReflection;
  std::vector<VertexInput> vertexInputs;
  uint32_t immediateSize = 0;
  uint32_t colorOutputs = 0; // Number of fragment colour outputs (highest location + 1).
  bool writesDepth = false;
};

// Translates the given entry points of a WGSL module. An empty fragmentEntry translates the
// vertex stage only.
Result translate(std::string_view wgsl, std::string_view vertexEntry, std::string_view fragmentEntry);

} // namespace mkw::wgsl
