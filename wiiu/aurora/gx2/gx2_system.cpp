// The GX2 thread: owns the GX2 context, the TV/GamePad scan buffers and the GPU timeline.
// See gx2_internal.hpp for the model.

#include "gx2_backend.hpp"
#include "gx2_internal.hpp"

#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memfrmheap.h>
#include <coreinit/memheap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/context.h>
#include <gx2/display.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/state.h>
#include <gx2/swap.h>
#include <proc_ui/procui.h>
#include <whb/log.h>

#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <malloc.h>
#include <mutex>
#include <unordered_map>

namespace mkw::gx2 {
namespace {

// Core 2: the guest and its GX producer run on core 1, and ProcUI suspends user threads on
// cores 0 and 1 while HOME menu is open, which this thread must outlive to park GX2 cleanly.
constexpr OSThreadAttributes ThreadAffinity = OS_THREAD_ATTRIB_AFFINITY_CPU2;
constexpr int ThreadPriority = 15;
constexpr uint32_t StackSize = 256 * 1024;
constexpr uint32_t CommandPoolSize = GX2_COMMAND_BUFFER_SIZE;

constexpr GX2TVRenderMode TvMode = GX2_TV_RENDER_MODE_WIDE_720P;
constexpr GX2DrcRenderMode DrcMode = GX2_DRC_RENDER_MODE_SINGLE;
constexpr GX2SurfaceFormat ScanFormat = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
constexpr GX2BufferingMode ScanBuffering = GX2_BUFFERING_MODE_DOUBLE;

struct Item {
  uint64_t serial;
  std::vector<CommandList> lists;
};

struct InFlight {
  uint64_t serial;
  OSTime timestamp;
};

struct Waiter {
  uint64_t serial;
  std::function<void()> callback;
};

OSThread g_thread;
void* g_stack = nullptr;
bool g_started = false;

std::mutex g_mutex; // guards the queue and the state flags below
std::condition_variable g_wake;  // to the GX2 thread
std::condition_variable g_state; // from the GX2 thread
std::deque<Item> g_queue;
bool g_ready = false, g_initFailed = false;
bool g_stopRequested = false;
bool g_pauseRequested = false, g_paused = false;

std::atomic<uint64_t> g_lastSubmit{0};
std::atomic<uint64_t> g_completed{0};

std::mutex g_waiterMutex;
std::vector<Waiter> g_waiters;

// GX2 thread only.
std::deque<InFlight> g_inFlight;
GX2ContextState* g_context = nullptr;
void* g_commandPool = nullptr;
void* g_tvScan = nullptr;
void* g_drcScan = nullptr;
bool g_displayEnabled = false;

void fire_completed_waiters() {
  const uint64_t completed = g_completed.load(std::memory_order_acquire);
  std::vector<std::function<void()>> ready;
  {
    std::lock_guard lock{g_waiterMutex};
    for (auto it = g_waiters.begin(); it != g_waiters.end();) {
      if (it->serial <= completed) {
        ready.push_back(std::move(it->callback));
        it = g_waiters.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& callback : ready) {
    callback();
  }
}

// Moves g_completed past every flush the GPU has retired.
void retire() {
  if (g_inFlight.empty()) {
    return;
  }
  const OSTime retired = GX2GetRetiredTimeStamp();
  uint64_t completed = 0;
  while (!g_inFlight.empty() && g_inFlight.front().timestamp <= retired) {
    completed = g_inFlight.front().serial;
    g_inFlight.pop_front();
  }
  if (completed != 0) {
    {
      std::lock_guard lock{g_mutex};
      g_completed.store(completed, std::memory_order_release);
    }
    g_state.notify_all();
    fire_completed_waiters();
  }
}

bool allocate_scan_buffers() {
  const MEMHeapHandle foreground = MEMGetBaseHeapHandle(MEM_BASE_HEAP_FG);
  uint32_t tvSize = 0, drcSize = 0, unused = 0;
  GX2CalcTVSize(TvMode, ScanFormat, ScanBuffering, &tvSize, &unused);
  GX2CalcDRCSize(DrcMode, ScanFormat, ScanBuffering, &drcSize, &unused);
  g_tvScan = MEMAllocFromFrmHeapEx(foreground, tvSize, GX2_SCAN_BUFFER_ALIGNMENT);
  g_drcScan = MEMAllocFromFrmHeapEx(foreground, drcSize, GX2_SCAN_BUFFER_ALIGNMENT);
  if (g_tvScan == nullptr || g_drcScan == nullptr) {
    log("gx2: no foreground memory for the scan buffers (TV %u, DRC %u bytes)", tvSize, drcSize);
    return false;
  }
  GX2Invalidate(GX2_INVALIDATE_MODE_CPU, g_tvScan, tvSize);
  GX2Invalidate(GX2_INVALIDATE_MODE_CPU, g_drcScan, drcSize);
  GX2SetTVBuffer(g_tvScan, tvSize, TvMode, ScanFormat, ScanBuffering);
  GX2SetTVScale(TvWidth, TvHeight);
  GX2SetDRCBuffer(g_drcScan, drcSize, DrcMode, ScanFormat, ScanBuffering);
  GX2SetDRCScale(DrcWidth, DrcHeight);
  g_displayEnabled = false; // enabled by the first present, so no stale image shows
  return true;
}

void free_scan_buffers() {
  MEMFreeToFrmHeap(MEMGetBaseHeapHandle(MEM_BASE_HEAP_FG), MEM_FRM_HEAP_FREE_ALL);
  g_tvScan = g_drcScan = nullptr;
}

bool initialize_gx2() {
  g_commandPool = alloc_gpu(CommandPoolSize, GX2_COMMAND_BUFFER_ALIGNMENT);
  if (g_commandPool == nullptr) {
    log("gx2: no memory for the command buffer pool");
    return false;
  }
  uint32_t attributes[] = {
      GX2_INIT_CMD_BUF_BASE, reinterpret_cast<uintptr_t>(g_commandPool),
      GX2_INIT_CMD_BUF_POOL_SIZE, CommandPoolSize,
      GX2_INIT_END,
  };
  GX2Init(attributes);

  g_context = static_cast<GX2ContextState*>(alloc_gpu(sizeof(GX2ContextState), GX2_CONTEXT_STATE_ALIGNMENT));
  if (g_context == nullptr) {
    log("gx2: no memory for the context state");
    return false;
  }
  GX2SetupContextStateEx(g_context, TRUE);
  GX2SetContextState(g_context);
  GX2SetSwapInterval(1);
  return allocate_scan_buffers();
}

void shutdown_gx2() {
  GX2DrawDone();
  retire();
  GX2SetTVEnable(FALSE);
  GX2SetDRCEnable(FALSE);
  GX2Shutdown();
  free_scan_buffers();
  free_gpu_now(g_context);
  free_gpu_now(g_commandPool);
  g_context = nullptr;
  g_commandPool = nullptr;
}

// Holds the GX2 thread while HOME menu owns the GPU. Called with `lock` held.
void park(std::unique_lock<std::mutex>& lock) {
  lock.unlock();
  GX2DrawDone();
  retire();
  free_scan_buffers();
  lock.lock();
  g_paused = true;
  g_state.notify_all();
  log("gx2: parked for the HOME menu");
  wait_until(g_wake, lock, [] { return !g_pauseRequested || g_stopRequested; });
  if (g_stopRequested) {
    return;
  }
  lock.unlock();
  const bool ok = allocate_scan_buffers();
  GX2SetContextState(g_context);
  lock.lock();
  g_paused = false;
  log("gx2: back in the foreground%s", ok ? "" : " without scan buffers");
}

int thread_main(int, void*) {
  const bool ok = initialize_gx2();
  {
    std::lock_guard lock{g_mutex};
    g_ready = ok;
    g_initFailed = !ok;
  }
  g_state.notify_all();
  if (!ok) {
    return 1;
  }
  log("gx2: initialised (TV %ux%u, GamePad %ux%u)", TvWidth, TvHeight, DrcWidth, DrcHeight);

  std::unique_lock lock{g_mutex};
  while (true) {
    const auto pending = [] { return g_stopRequested || g_pauseRequested || !g_queue.empty(); };
    if (g_inFlight.empty()) {
      wait_until(g_wake, lock, pending);
    } else {
      g_wake.wait_for(lock, std::chrono::milliseconds{1}, pending);
    }
    if (g_stopRequested) {
      break;
    }
    if (g_pauseRequested) {
      park(lock);
      continue;
    }
    if (g_queue.empty()) {
      lock.unlock();
      retire();
      lock.lock();
      continue;
    }

    Item item = std::move(g_queue.front());
    g_queue.pop_front();
    lock.unlock();

    for (const auto& list : item.lists) {
      execute(list);
    }
    GX2Flush();
    g_inFlight.push_back({item.serial, GX2GetLastSubmittedTimeStamp()});
    g_counters.submits.fetch_add(1, std::memory_order_relaxed);
    retire();

    lock.lock();
  }
  lock.unlock();
  shutdown_gx2();
  return 0;
}

uint32_t procui_acquire(void*) {
  on_foreground_acquire();
  return 0;
}

uint32_t procui_release(void*) {
  on_foreground_release();
  return 0;
}

} // namespace

void log(const char* fmt, ...) {
  char buffer[512];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buffer, sizeof(buffer), fmt, args);
  va_end(args);
  WHBLogPrint(buffer);
  // stderr reaches the network console mirror (udp_log.txt); WHBLog does not.
  std::fprintf(stderr, "%s\n", buffer);
}

void log_unimplemented(const char* what, uint32_t limit) {
  static std::mutex mutex;
  static std::unordered_map<std::string, uint32_t> counts;
  std::lock_guard lock{mutex};
  auto& count = counts[what];
  if (count < limit) {
    log("gx2: not implemented yet: %s", what);
  }
  ++count;
}

void* alloc_gpu(size_t size, size_t alignment) {
  return MEMAllocFromDefaultHeapEx(static_cast<uint32_t>(size), static_cast<int>(alignment));
}

void free_gpu_now(void* ptr) {
  if (ptr != nullptr) {
    MEMFreeToDefaultHeap(ptr);
  }
}

// An object dies once no recorded command list holds it, but the GPU may still be reading
// its memory for work already flushed: the GX2 command buffer refers to it by address. Its
// memory is therefore returned only once everything submitted so far has completed;
// reusing it earlier showed up as garbage vertices and invalid fetch shaders.
void free_gpu(void* ptr) {
  if (ptr == nullptr) {
    return;
  }
  const uint64_t serial = last_submit_serial();
  if (serial <= completed_serial()) {
    MEMFreeToDefaultHeap(ptr);
    return;
  }
  when_complete(serial, [ptr] { MEMFreeToDefaultHeap(ptr); });
}

bool start() {
  if (g_started) {
    return true;
  }
  g_stack = alloc_gpu(StackSize, 16);
  if (g_stack == nullptr ||
      !OSCreateThread(&g_thread, thread_main, 0, nullptr, static_cast<uint8_t*>(g_stack) + StackSize, StackSize,
                      ThreadPriority, ThreadAffinity)) {
    log("gx2: cannot create the GX2 thread");
    return false;
  }
  OSSetThreadName(&g_thread, "GX2");
  OSResumeThread(&g_thread);
  g_started = true;

  std::unique_lock lock{g_mutex};
  wait_until(g_state, lock, [] { return g_ready || g_initFailed; });
  return g_ready;
}

void stop() {
  if (!g_started) {
    return;
  }
  {
    std::lock_guard lock{g_mutex};
    g_stopRequested = true;
  }
  g_wake.notify_all();
  int result = 0;
  OSJoinThread(&g_thread, &result);
  free_gpu_now(g_stack);
  g_stack = nullptr;
  g_started = false;
}

void on_foreground_release() {
  if (!g_started) {
    return;
  }
  std::unique_lock lock{g_mutex};
  g_pauseRequested = true;
  g_wake.notify_all();
  wait_until(g_state, lock, [] { return g_paused || g_stopRequested || !g_ready; });
}

void on_foreground_acquire() {
  if (!g_started) {
    return;
  }
  {
    std::lock_guard lock{g_mutex};
    g_pauseRequested = false;
  }
  g_wake.notify_all();
}

uint64_t submit(std::vector<CommandList> lists, const std::function<void(uint64_t, const std::vector<CommandList>&)>& prepare) {
  uint64_t serial;
  {
    std::lock_guard lock{g_mutex};
    serial = g_lastSubmit.load(std::memory_order_relaxed) + 1;
    if (prepare) {
      prepare(serial, lists);
    }
    g_lastSubmit.store(serial, std::memory_order_release);
    g_queue.push_back({serial, std::move(lists)});
  }
  g_wake.notify_all();
  return serial;
}

uint64_t last_submit_serial() noexcept { return g_lastSubmit.load(std::memory_order_acquire); }

uint64_t completed_serial() noexcept { return g_completed.load(std::memory_order_acquire); }

void when_complete(uint64_t serial, std::function<void()> callback) {
  if (serial <= completed_serial()) {
    callback();
    return;
  }
  {
    std::lock_guard lock{g_waiterMutex};
    g_waiters.push_back({serial, std::move(callback)});
  }
  // The GX2 thread may have completed `serial` between the check and the push.
  if (serial <= completed_serial()) {
    fire_completed_waiters();
  }
}

void process_events() { fire_completed_waiters(); }

void wait_idle() {
  const uint64_t target = last_submit_serial();
  std::unique_lock lock{g_mutex};
  wait_until(g_state, lock, [&] { return g_completed.load(std::memory_order_acquire) >= target || !g_ready; });
}

void restore_context_state() { GX2SetContextState(g_context); }

const GX2ContextState* context_state() { return g_context; }

void present_texture(const WGPUTextureImpl& texture) {
  if (g_tvScan == nullptr) {
    return;
  }
  GX2ColorBuffer buffer{};
  buffer.surface = texture.surface;
  buffer.viewMip = 0;
  buffer.viewFirstSlice = 0;
  buffer.viewNumSlices = 1;
  GX2InitColorBufferRegs(&buffer);

  // Keep at most one swap queued, so the producer runs at most a frame ahead of the display.
  uint32_t swapCount = 0, flipCount = 0;
  OSTime lastFlip = 0, lastVsync = 0;
  GX2GetSwapStatus(&swapCount, &flipCount, &lastFlip, &lastVsync);
  if (swapCount > flipCount + 1) {
    GX2WaitForFlip();
  }

  GX2CopyColorBufferToScanBuffer(&buffer, GX2_SCAN_TARGET_TV);
  GX2CopyColorBufferToScanBuffer(&buffer, GX2_SCAN_TARGET_DRC);
  GX2SwapScanBuffers();
  GX2SetContextState(g_context);
  if (!g_displayEnabled) {
    GX2SetTVEnable(TRUE);
    GX2SetDRCEnable(TRUE);
    g_displayEnabled = true;
  }
  g_counters.presents.fetch_add(1, std::memory_order_relaxed);
}

wgpu::Device create_device() {
  if (!start()) {
    return {};
  }
  return wgpu::Device::Acquire(new WGPUDeviceImpl);
}

wgpu::Instance create_instance() { return wgpu::Instance::Acquire(new WGPUInstanceImpl); }

void register_procui_callbacks() {
  ProcUIRegisterCallback(PROCUI_CALLBACK_ACQUIRE, procui_acquire, nullptr, 100);
  ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, procui_release, nullptr, 100);
}

void shutdown() {
  wait_idle();
  stop();
}

Counters g_counters;

Stats stats() noexcept {
  return {
      .submits = g_counters.submits.load(std::memory_order_relaxed),
      .presents = g_counters.presents.load(std::memory_order_relaxed),
      .renderPasses = g_counters.renderPasses.load(std::memory_order_relaxed),
      .draws = g_counters.draws.load(std::memory_order_relaxed),
      .skippedDraws = g_counters.skippedDraws.load(std::memory_order_relaxed),
  };
}

} // namespace mkw::gx2
