// The Wii U pipeline cache, in place of gfx/pipeline_cache.cpp (worker threads, SQLite).
//
// A pipeline asked for the first time is built on a worker thread on core 0: the GX2 backend
// translates Aurora's WGSL and compiles it with CafeGLSL, or loads the compiled shaders from
// the SD card cache (gx2_pipeline.cpp). Until it is ready, draws with it are skipped, so a new
// menu or scene shows up a little late instead of freezing the game. Passes that must be
// complete (offscreen renders, copies kept for later frames) wait for their pipelines, as
// does a draw the game marks as blocking.

#include "gfx/pipeline_cache.hpp"
#include "gfx/clear.hpp"
#include "gfx/hash.hpp"
#include "gfx/texture_replacement.hpp"
#include "gx/gx.hpp"
#include "gx/pipeline.hpp"

#include <coreinit/debug.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/thread.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace aurora::gfx {
namespace {
constexpr uint32_t WorkerStackSize = 512 * 1024;
constexpr int32_t WorkerPriority = 20; // below the game threads (16)

struct Job {
  PipelineRef ref;
  std::function<CompiledPipeline()> create;
};

std::mutex g_mutex;
std::condition_variable g_queueCv, g_readyCv;
std::unordered_map<PipelineRef, CompiledPipeline> g_pipelines; // built (a failed build is kept empty)
std::unordered_set<PipelineRef> g_pending;                     // queued or being built
std::deque<Job> g_queue;
bool g_stop = false;
OSThread g_worker;
void* g_workerStack = nullptr;
// Set by the render worker around passes that must be complete. Only that thread reads it
// (thread_local is compiled out on the Wii U, see aurora_wiiu.cmake).
bool t_requireReady = false;

// In Cemu a waiter can miss a notify that races with it going to sleep (see
// mkw::gx2::wait_until), so waits re-check every millisecond.
template <typename Pred>
void wait_for(std::condition_variable& cv, std::unique_lock<std::mutex>& lock, Pred pred) {
  while (!pred()) {
    cv.wait_for(lock, std::chrono::milliseconds{1});
  }
}

int worker_main(int, void*) {
  std::unique_lock lock{g_mutex};
  for (;;) {
    wait_for(g_queueCv, lock, [] { return g_stop || !g_queue.empty(); });
    if (g_stop) {
      return 0;
    }
    Job job = std::move(g_queue.front());
    g_queue.pop_front();
    lock.unlock();
    CompiledPipeline pipeline = job.create();
    lock.lock();
    g_pipelines.emplace(job.ref, std::move(pipeline));
    g_pending.erase(job.ref);
    g_readyCv.notify_all();
  }
}

void start_worker_locked() {
  if (g_workerStack != nullptr) {
    return;
  }
  g_workerStack = MEMAllocFromDefaultHeapEx(WorkerStackSize, 16);
  if (g_workerStack == nullptr ||
      !OSCreateThread(&g_worker, worker_main, 0, nullptr, static_cast<uint8_t*>(g_workerStack) + WorkerStackSize,
                      WorkerStackSize, WorkerPriority, OS_THREAD_ATTRIB_AFFINITY_CPU0)) {
    OSFatal("Aurora: cannot start the pipeline worker thread");
  }
  OSSetThreadName(&g_worker, "Aurora pipeline worker");
  OSResumeThread(&g_worker);
}

void move_to_front_locked(PipelineRef ref) {
  for (auto it = g_queue.begin(); it != g_queue.end(); ++it) {
    if (it->ref == ref) {
      if (it != g_queue.begin()) {
        Job job = std::move(*it);
        g_queue.erase(it);
        g_queue.push_front(std::move(job));
      }
      return;
    }
  }
}

void wait_ready_locked(std::unique_lock<std::mutex>& lock, PipelineRef ref) {
  move_to_front_locked(ref);
  g_queueCv.notify_one();
  wait_for(g_readyCv, lock, [ref] { return !g_pending.contains(ref); });
}

PipelineRef resolve(ShaderType type, HashType configHash, const RenderTargetLayout& layout, bool blocking,
                    std::function<CompiledPipeline()> create) {
  const PipelineRef ref = xxh3_hash(layout.key, configHash);
  (void)type;
  std::unique_lock lock{g_mutex};
  if (g_pipelines.contains(ref)) {
    return ref;
  }
  if (!g_pending.contains(ref)) {
    start_worker_locked();
    g_pending.insert(ref);
    g_queue.push_back({ref, std::move(create)});
    g_queueCv.notify_one();
  }
  if (blocking) {
    wait_ready_locked(lock, ref);
  }
  return ref;
}
} // namespace

void initialize_pipeline_cache() {}
void shutdown_pipeline_cache() {
  std::unique_lock lock{g_mutex};
  if (g_workerStack != nullptr) {
    g_stop = true;
    g_queueCv.notify_all();
    lock.unlock();
    int result = 0;
    OSJoinThread(&g_worker, &result);
    lock.lock();
    MEMFreeToDefaultHeap(g_workerStack);
    g_workerStack = nullptr;
    g_stop = false;
  }
  g_queue.clear();
  g_pending.clear();
  g_pipelines.clear();
}
void begin_pipeline_frame() {}
void end_pipeline_frame() {}
void rebuild_pipeline_cache() {}

PipelineRef find_pipeline(const gx::PipelineConfig& config, const RenderTargetLayout& layout, bool blocking) {
  const HashType hash = xxh3_hash(config, static_cast<HashType>(ShaderType::GX));
  return resolve(ShaderType::GX, hash, layout, blocking,
                 [config, layout] { return gx::create_pipeline(config, layout); });
}

PipelineRef find_pipeline(const clear::PipelineConfig& config, const RenderTargetLayout& layout, bool blocking) {
  const HashType hash = xxh3_hash(config, static_cast<HashType>(ShaderType::Clear));
  return resolve(ShaderType::Clear, hash, layout, blocking,
                 [config, layout] { return CompiledPipeline{.main = clear::create_pipeline(config, layout)}; });
}

bool get_pipeline(PipelineRef ref, CompiledPipeline& pipeline) {
  std::unique_lock lock{g_mutex};
  if (t_requireReady && g_pending.contains(ref)) {
    wait_ready_locked(lock, ref);
  }
  const auto it = g_pipelines.find(ref);
  if (it == g_pipelines.end() || !it->second.main) {
    return false;
  }
  pipeline = it->second;
  return true;
}

RequireReadyPipelinesScope::RequireReadyPipelinesScope(bool enabled) noexcept : m_previous(t_requireReady) {
  t_requireReady = enabled;
}
RequireReadyPipelinesScope::~RequireReadyPipelinesScope() noexcept { t_requireReady = m_previous; }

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
