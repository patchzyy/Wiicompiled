// The Wii U pipeline cache, in place of gfx/pipeline_cache.cpp (worker threads, SQLite).
//
// Pipelines are built when first asked for, on the calling thread: the GX2 backend
// translates Aurora's WGSL and compiles it with CafeGLSL (about 120 ms a pipeline in Cemu),
// so a new pipeline stalls that frame once. Nothing persists between runs yet.

#include "gfx/pipeline_cache.hpp"
#include "gfx/clear.hpp"
#include "gfx/hash.hpp"
#include "gfx/texture_replacement.hpp"
#include "gx/gx.hpp"
#include "gx/pipeline.hpp"

#include <mutex>
#include <unordered_map>

namespace aurora::gfx {
namespace {
std::mutex g_mutex;
std::unordered_map<PipelineRef, CompiledPipeline> g_pipelines;

template <typename Config, typename Create>
PipelineRef resolve(ShaderType type, const Config& config, const RenderTargetLayout& layout, Create&& create) {
  const PipelineRef ref = xxh3_hash(layout.key, xxh3_hash(config, static_cast<HashType>(type)));
  std::lock_guard lock{g_mutex};
  if (!g_pipelines.contains(ref)) {
    // A failed build is remembered too (as an empty pipeline), so it is not retried per draw.
    g_pipelines.emplace(ref, create());
  }
  return ref;
}
} // namespace

void initialize_pipeline_cache() {}
void shutdown_pipeline_cache() {
  std::lock_guard lock{g_mutex};
  g_pipelines.clear();
}
void begin_pipeline_frame() {}
void end_pipeline_frame() {}
void rebuild_pipeline_cache() {}

PipelineRef find_pipeline(const gx::PipelineConfig& config, const RenderTargetLayout& layout, bool) {
  return resolve(ShaderType::GX, config, layout, [&] { return gx::create_pipeline(config, layout); });
}

PipelineRef find_pipeline(const clear::PipelineConfig& config, const RenderTargetLayout& layout, bool) {
  return resolve(ShaderType::Clear, config, layout,
                 [&] { return CompiledPipeline{.main = clear::create_pipeline(config, layout)}; });
}

bool get_pipeline(PipelineRef ref, CompiledPipeline& pipeline) {
  std::lock_guard lock{g_mutex};
  const auto it = g_pipelines.find(ref);
  if (it == g_pipelines.end() || !it->second.main) {
    return false;
  }
  pipeline = it->second;
  return true;
}

// Pipelines are always ready here, so there is nothing to wait for.
RequireReadyPipelinesScope::RequireReadyPipelinesScope(bool) noexcept : m_previous(false) {}
RequireReadyPipelinesScope::~RequireReadyPipelinesScope() noexcept {}

} // namespace aurora::gfx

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
