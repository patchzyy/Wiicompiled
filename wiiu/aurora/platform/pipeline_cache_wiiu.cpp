// Placeholders for the Wii U pipeline cache and shader generator (phase 2c), which replace
// gfx/pipeline_cache.cpp (async compile, SQLite) and gx/shader.cpp (WGSL).
//
// Until then no pipeline exists: get_pipeline() reports "not ready", and Aurora skips the
// draw, exactly as it does on desktop while a pipeline is still compiling. Clears, copies,
// EFB/XFB handling and presentation all run.

#include "gfx/pipeline_cache.hpp"
#include "gfx/texture_replacement.hpp"
#include "gx/gx.hpp"

namespace aurora::gfx {
namespace {
// Per thread on desktop; the GX producer is the only caller on Wii U.
bool g_requireReady = false;
} // namespace

void initialize_pipeline_cache() {}
void shutdown_pipeline_cache() {}
void begin_pipeline_frame() {}
void end_pipeline_frame() {}
void rebuild_pipeline_cache() {}

PipelineRef find_pipeline(const gx::PipelineConfig&, const RenderTargetLayout&, bool) { return 1; }
PipelineRef find_pipeline(const clear::PipelineConfig&, const RenderTargetLayout&, bool) { return 2; }

bool get_pipeline(PipelineRef, CompiledPipeline&) { return false; }

RequireReadyPipelinesScope::RequireReadyPipelinesScope(bool enabled) noexcept : m_previous(g_requireReady) {
  g_requireReady = enabled;
}
RequireReadyPipelinesScope::~RequireReadyPipelinesScope() noexcept { g_requireReady = m_previous; }

} // namespace aurora::gfx

namespace aurora::gx {
wgpu::ShaderModule build_shader(const ShaderConfig&, const gfx::RenderTargetLayout&, DstAlphaMode) noexcept {
  return {};
}
} // namespace aurora::gx

// Texture packs (libpng, worker threads) are not part of the Wii U build.
namespace aurora::gfx::texture_replacement {
void shutdown() noexcept {}
StreamingStats process_streaming() noexcept { return {}; }
std::optional<ReplacementResult> find_pointer_replacement(const GXTexObj_&) noexcept { return std::nullopt; }
std::optional<ReplacementResult> find_source_replacement(const GXTexObj_&, const texture::TextureSourceKey&) noexcept {
  return std::nullopt;
}
bool should_build_source_key() noexcept { return false; }
} // namespace aurora::gfx::texture_replacement
