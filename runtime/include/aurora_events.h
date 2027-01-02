#pragma once

#include "game_hooks.h"
#include "settings_overlay.h"
#include "steam_input_layout.h"
#include "wiimote_host.h"
#include "runtime_config.h"
#include "volume_persistence.h"
#include "gx_worker.h"
#include "nand_commit.h"
#include "perf_stats.h"
#include "replay.h"

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <dolphin/gx/GXAurora.h>

#include <cstdlib>
#include <atomic>
#include <chrono>

#if defined(_WIN32)
#include <windows.h>
#endif

void ConfigureMkwDynamicAspect(bool widescreen, bool forceAspect, uint32_t surfaceWidth, uint32_t surfaceHeight);
void SetMkwForceAspect(bool enabled);
void UpdateMkwDynamicAspectSurface(uint32_t surfaceWidth, uint32_t surfaceHeight);
inline std::atomic_bool g_mkwDynamicAspectSurfacePending{false};

namespace OsHostCall {
void Shutdown();
}

namespace WindowPlacementPersistence {
inline bool sizeDirty = false;
inline bool positionDirty = false;
inline uint32_t width = 0;
inline uint32_t height = 0;
inline int32_t x = 0;
inline int32_t y = 0;
inline std::chrono::steady_clock::time_point changedAt{};

inline void Flush(bool force = false) {
    if (!sizeDirty && !positionDirty) {
        return;
    }
    constexpr auto kSaveDelay = std::chrono::milliseconds(300);
    if (!force && std::chrono::steady_clock::now() - changedAt < kSaveDelay) {
        return;
    }
    if (sizeDirty && width != 0 && height != 0) {
        RuntimeConfigFile::SetWindowSize(width, height);
    }
    if (positionDirty) {
        RuntimeConfigFile::SetWindowPosition(x, y);
    }
    sizeDirty = false;
    positionDirty = false;
}
} // namespace WindowPlacementPersistence

inline void FlushPendingSettings() {
    MasterVolumeSave().Flush(true);
    WindowPlacementPersistence::Flush(true);
}

// The close event can be consumed while execution is inside a guest fiber
// (for example, OSSleepThread).  Running normal C++/CRT shutdown from that
// fiber re-enters runtime teardown and can fault while the fiber machinery is
// still active.  A window close is an intentional successful exit, so end the
// process directly and do not run the crash/atexit paths.
// Saves what a successful exit must keep (window placement, traces, pending NAND
// writes) and lets go of the controllers, ahead of ending the process directly.
inline void PrepareForAuroraWindowClose() noexcept {
    settings_overlay::ReleaseControllers();
    SteamInputLayout::Release();
    FlushPendingSettings();
    PerfStats::FlushTrace();
    // a parked nand call can still be copying or publishing its file.
    OsHostCall::Shutdown();
    NandCommit::WaitForPendingCommits();
}

[[noreturn]] inline void ExitFromGameLoop(int status) noexcept {
    status = status == EXIT_SUCCESS ? Replay::Ending(Replay::End::Window, "the window was closed", status)
                                    : Replay::Ending(Replay::End::Error, "the game stopped on an error", status);
    PrepareForAuroraWindowClose();
#if defined(_WIN32)
    ::ExitProcess(static_cast<UINT>(status));
#else
    std::_Exit(status);
#endif
}

[[noreturn]] inline void ExitForAuroraWindowClose() noexcept {
    ExitFromGameLoop(EXIT_SUCCESS);
}

// Update cached Aurora window/framebuffer dimensions based on pending events.
inline void ProcessAuroraEvents(const AuroraEvent* events) {
    if (!events) {
        return;
    }

    bool surfaceChanged = false;
    for (const AuroraEvent* event = events; event->type != AURORA_NONE; ++event) {
        switch (event->type) {
        case AURORA_WINDOW_MOVED:
            if (aurora_get_display_mode() == AURORA_DISPLAY_MODE_WINDOWED) {
                WindowPlacementPersistence::x = event->windowPos.x;
                WindowPlacementPersistence::y = event->windowPos.y;
                WindowPlacementPersistence::positionDirty = true;
                WindowPlacementPersistence::changedAt = std::chrono::steady_clock::now();
            }
            break;
        case AURORA_WINDOW_RESIZED:
            if (aurora_get_display_mode() == AURORA_DISPLAY_MODE_WINDOWED &&
                event->windowSize.width != 0 && event->windowSize.height != 0) {
                WindowPlacementPersistence::width = event->windowSize.width;
                WindowPlacementPersistence::height = event->windowSize.height;
                WindowPlacementPersistence::sizeDirty = true;
                WindowPlacementPersistence::changedAt = std::chrono::steady_clock::now();
            }
            surfaceChanged = true;
            break;
        case AURORA_DISPLAY_SCALE_CHANGED:
            surfaceChanged = true;
            break;
        case AURORA_EXIT:
            ExitForAuroraWindowClose();
        default:
            break;
        }
    }

    WindowPlacementPersistence::Flush();

    if (surfaceChanged) {
        // Applying the viewport policy drains GX. Event dispatch can run
        // between asynchronous end_frame and the next begin_frame, while the
        // frame worker is intentionally waiting for begin permission. Joining
        // it here creates a circular wait. Record the newest native size and
        // apply it immediately after the next frame has been prepared.
        g_mkwDynamicAspectSurfacePending.store(true, std::memory_order_release);
    }
    settings_overlay::HandleEvents(events);
    if (g_gameHooks.handleEvents) {
        g_gameHooks.handleEvents(events);
    }
    SteamInputLayout::HandleEvents(events);
}

inline void ApplyPendingMkwDynamicAspectSurface() {
    // The OS can adjust a window without a resize event reaching the queue
    // (observed with hidden windows clamped to the work area), so re-read the
    // surface at every frame boundary instead of only on queued events.
    // UpdateMkwDynamicAspectSurface is idempotent and cheap for a stable size.
    (void)g_mkwDynamicAspectSurfacePending.exchange(false, std::memory_order_acq_rel);
    uint32_t surfaceWidth = 0;
    uint32_t surfaceHeight = 0;
    AuroraGetSurfaceSize(&surfaceWidth, &surfaceHeight);
    UpdateMkwDynamicAspectSurface(surfaceWidth, surfaceHeight);
}

extern std::atomic_bool g_auroraFrameActive;
void GxWorkerBeginFrame();
void GxWorkerEndFrame(AuroraImguiFrame* imgui);
void SetAuroraFrameGxBegun(bool begun);
bool RetryNetplayAuroraFrame();

// Set by a frame end that left the GX worker finishing the frame: the next frame begins (and joins
// the worker) only once the game records GX work, calls GXDrawDone, or idles with the worker done.
// The surface policy was already applied at the frame end. Game thread only.
inline bool g_auroraFrameBeginDeferred = false;
// Begins the deferred frame, if any.
void BeginDeferredAuroraFrame();
// The same, from inside the GX call about to record the frame's first work.
void BeginDeferredAuroraFrameBeforeRecord();
// Begins a deferred frame only if that cannot wait on the worker.
inline void BeginDeferredAuroraFrameIfCaughtUp() {
    if (GxWorker::ShouldDefer() && g_auroraFrameBeginDeferred && GxWorker::CaughtUp()) {
        BeginDeferredAuroraFrame();
    }
}

inline bool BeginAuroraFrame() {
    // Any begin resumes a deferred one, whose frame end already applied the surface policy.
    const bool applySurface = !g_auroraFrameBeginDeferred;
    const bool deferredWorker = GxWorker::ShouldDefer();
    if (deferredWorker) {
        // A guest callback can start the deferred frame during this wait.
        GxWorker::Sync(PerfStats::WaitSite::BeginFrameSync);
        if (g_auroraFrameActive.load(std::memory_order_acquire)) {
            return true;
        }
    }
    if (g_auroraFrameBeginDeferred) {
        g_auroraFrameBeginDeferred = false;
        GxWorker::SetBeforeNextRecord(nullptr);
    }
    if (deferredWorker) {
        bool begun = false;
        {
            PerfStats::WaitScope wait;
            begun = aurora_begin_frame_window();
        }
        if (!begun) {
            return false;
        }
        GxWorker::Submit([] { GxWorkerBeginFrame(); });
        g_auroraFrameActive.store(true, std::memory_order_release);
        if (applySurface) {
            ApplyPendingMkwDynamicAspectSurface();
        }
        return true;
    }
    {
        PerfStats::WaitScope wait{PerfStats::WaitSite::InlineBegin};
        if (!aurora_begin_frame() && !RetryNetplayAuroraFrame()) {
            return false;
        }
    }
    SetAuroraFrameGxBegun(true);
    g_auroraFrameActive.store(true, std::memory_order_release);
    if (applySurface) {
        ApplyPendingMkwDynamicAspectSurface();
    }
    return true;
}

// Ends the frame. With the GX worker, the game thread joins it here so the next frame never overlaps
// guest memory the worker may still read, unless deferSync: the worker then finishes the frame while
// the game runs, the way the GPU still drains the FIFO after GXCopyDisp until the guest's next
// GXDrawDone. The caller must then defer the next begin (DeferAuroraFrameBegin). Returns whether the
// join was deferred.
inline bool EndAuroraFrame(bool deferSync = false) {
    GxWorker::ResetDrawWaits();
    if (GxWorker::ShouldDefer()) {
        AuroraImguiFrame* imgui = aurora_end_frame_window();
        GxWorker::Submit([imgui] { GxWorkerEndFrame(imgui); });
        if (deferSync) {
            GxWorker::Kick();
            return true;
        }
        GxWorker::Sync(PerfStats::WaitSite::EndFrameSync);
        return false;
    }
    aurora_end_frame();
    SetAuroraFrameGxBegun(false);
    return false;
}

// Leaves the next begin to the first GX work recorded, BeginDeferredAuroraFrame, or any other begin.
inline void DeferAuroraFrameBegin() {
    g_auroraFrameBeginDeferred = true;
    GxWorker::SetBeforeNextRecord(BeginDeferredAuroraFrameBeforeRecord);
}

// Poll Aurora events and update cached window/framebuffer dimensions.
inline void UpdateAuroraAndProcessEvents() {
    PerfStats::WaitScope events{PerfStats::WaitSite::Events};
    ProcessAuroraEvents(aurora_update());
    Wiimote::SampleGamepad();
}
