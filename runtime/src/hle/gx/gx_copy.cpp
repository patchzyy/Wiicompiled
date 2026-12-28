// gx_copy.cpp - Framebuffer Copy Operations
#include "gx_internal.h"
#include "isa/big_endian.h"

#include "settings_overlay.h"

#include <dolphin/gx.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {
// Copy destinations stay GPU-only until an explicit/lazy readback. Track the
// guest ranges that own those results so a later data-cache flush over a reused
// allocation can retire the stale GPU texture before it is considered by a
// subsequent GXLoadTexObj. There is at most one live range per destination;
// rewriting the destination replaces its previous extent.
struct EfbCopyRange {
    uint32_t span;
    uint32_t stride = 0;
    uint32_t rowBytes = 0;

    bool Overlaps(uint64_t start, uint64_t dirtyStart, uint64_t dirtyEnd) const {
        if (dirtyEnd <= start || dirtyStart >= start + span) {
            return false;
        }
        if (!stride || dirtyStart <= start) {
            return true;
        }
        // a write starting in padding must reach the next tile row
        const auto column = (dirtyStart - start) % stride;
        return column < rowBytes || dirtyEnd - dirtyStart > stride - column;
    }
};

EfbCopyRange CopyRange(const TexCopyState& copy) {
    const auto fmt = copy.dstFormat;
    if ((fmt == GX_TF_RGB5A3 || fmt == GX_TF_RGB565 || fmt == GX_TF_RGBA8) &&
        copy.srcWidth && copy.srcHeight && copy.srcWidth < copy.dstWidth && copy.srcHeight <= copy.dstHeight) {
        // the destination width gives the pitch, even for a single tile
        const auto stride = GXGetTexBufferSize(copy.dstWidth, 1, fmt, GX_FALSE, 0);
        const auto rowBytes = GXGetTexBufferSize(copy.srcWidth, 1, fmt, GX_FALSE, 0);
        const auto padded = GXGetTexBufferSize(copy.dstWidth, copy.srcHeight, fmt, GX_FALSE, 0);
        return {padded - stride + rowBytes, stride, rowBytes};
    }
    return {GXGetTexBufferSize(copy.dstWidth, copy.dstHeight, fmt, GX_FALSE, 0)};
}

std::mutex g_efbCopyDestinationsMutex;
std::map<uint32_t, EfbCopyRange> g_efbCopyDestinations;
uint32_t g_largestEfbCopyDestination = 0;

// How many destinations touch each 64 KiB bucket of guest RAM. Nearly every DCStoreRange misses all
// destinations, and an empty bucket answers that without walking the map.
constexpr uint32_t kEfbCopyBucketShift = 16;
std::unordered_map<uint32_t, uint32_t> g_efbCopyBuckets;

void CountEfbCopyBucketsLocked(uint64_t start, uint32_t size, int32_t delta) {
    const uint64_t last = (start + size - 1u) >> kEfbCopyBucketShift;
    for (uint64_t bucket = start >> kEfbCopyBucketShift; bucket <= last; ++bucket) {
        g_efbCopyBuckets[static_cast<uint32_t>(bucket)] += static_cast<uint32_t>(delta);
    }
}

bool AnyEfbCopyBucketLocked(uint64_t start, uint32_t size) {
    const uint64_t first = start >> kEfbCopyBucketShift;
    const uint64_t last = (start + size - 1u) >> kEfbCopyBucketShift;
    if (last - first + 1u > g_efbCopyBuckets.size()) {
        return true; // wider than the index; the map walk answers
    }
    for (uint64_t bucket = first; bucket <= last; ++bucket) {
        const auto it = g_efbCopyBuckets.find(static_cast<uint32_t>(bucket));
        if (it != g_efbCopyBuckets.end() && it->second != 0) {
            return true;
        }
    }
    return false;
}

void RememberEfbCopyDestination(uint32_t addr, const TexCopyState& copy) {
    const EfbCopyRange range = CopyRange(copy);
    const uint32_t size = range.span;
    if (size == 0) {
        return;
    }
    std::unique_lock guard(g_efbCopyDestinationsMutex);
    const uint32_t canonical = CanonicalizeGxMainRamAddress(addr);
    const auto [it, inserted] = g_efbCopyDestinations.try_emplace(canonical, range);
    if (inserted) {
        CountEfbCopyBucketsLocked(canonical, size, +1);
    } else {
        if (it->second.span != size) {
            CountEfbCopyBucketsLocked(canonical, it->second.span, -1);
            CountEfbCopyBucketsLocked(canonical, size, +1);
        }
        it->second = range;
    }
    // A conservative monotonic maximum lets invalidation jump directly to
    // the only map interval that could overlap instead of walking every copy
    // destination on every DCStoreRange.
    g_largestEfbCopyDestination = std::max(g_largestEfbCopyDestination, size);

    // only a contiguous, unscaled color copy guarantees every tile in this span was written
    if (copy.dstMipmap || copy.dstFormat > GX_TF_RGBA8 ||
        copy.srcWidth != copy.dstWidth || copy.srcHeight != copy.dstHeight) {
        return;
    }
    const uint64_t end = uint64_t(canonical) + size;
    std::vector<uint32_t> retired;
    for (auto old = std::next(it); old != g_efbCopyDestinations.end() && old->first < end;) {
        if (old->second.span > end - old->first) {
            ++old;
            continue;
        }
        retired.push_back(old->first);
        CountEfbCopyBucketsLocked(old->first, old->second.span, -1);
        old = g_efbCopyDestinations.erase(old);
    }
    guard.unlock();
    for (const uint32_t copyAddr : retired) {
        GXDestroyCopyTex(GuestToHostPtr(copyAddr));
    }
}

} // namespace

void InvalidateEfbCopyDestinationsForRange(uint32_t addr, uint32_t size) {
    if (size == 0) {
        return;
    }

    const uint64_t dirtyStart = CanonicalizeGxMainRamAddress(addr);
    const uint64_t dirtyEnd = dirtyStart + size;
    std::vector<uint32_t> retired;
    {
        std::lock_guard<std::mutex> guard(g_efbCopyDestinationsMutex);
        if (!AnyEfbCopyBucketLocked(dirtyStart, size)) {
            return;
        }
        const uint64_t earliestCandidate =
            dirtyStart > g_largestEfbCopyDestination ? dirtyStart - g_largestEfbCopyDestination : 0;
        for (auto it = g_efbCopyDestinations.lower_bound(static_cast<uint32_t>(earliestCandidate));
             it != g_efbCopyDestinations.end() && static_cast<uint64_t>(it->first) < dirtyEnd;) {
            const uint64_t copyStart = it->first;
            if (!it->second.Overlaps(copyStart, dirtyStart, dirtyEnd)) {
                ++it;
                continue;
            }
            retired.push_back(it->first);
            CountEfbCopyBucketsLocked(it->first, it->second.span, -1);
            it = g_efbCopyDestinations.erase(it);
        }
    }

    // Preserve FIFO ordering: the destroy command is emitted before any later
    // texture load that can consume the freshly flushed RAM bytes.
    for (const uint32_t copyAddr : retired) {
        GXDestroyCopyTex(GuestToHostPtr(copyAddr));
    }
}

extern "C" void GX__PeekZ(uint32_t x, uint32_t y, uint32_t out) {
    auto* dest = static_cast<uint8_t*>(GuestToHostPtr(out, sizeof(uint32_t)));
    if (!dest) return;
    // aurora returns the latest completed snapshot and requests the next one asynchronously
    uint32_t z = 0;
    GXPeekZ(x & 0x3ffu, y & 0x3ffu, &z);
    BigEndian::Write32(dest, z);
}
PPC_NATIVE_OVERRIDE_VOID(GXPeekZ, GX__PeekZ, (uint32_t x, uint32_t y, uint32_t out), (x, y, out));

// ============================================================================
// Display Copy Source/Destination
// ============================================================================

extern "C" void GX__SetDispCopySrc(uint32_t l, uint32_t t, uint32_t w, uint32_t h) {
    GX_DEFER_CALL(GX__SetDispCopySrc, l, t, w, h);
    GXSetDispCopySrc((u16)l, (u16)t, (u16)w, (u16)h);
}
PPC_NATIVE_OVERRIDE_VOID(GXSetDispCopySrc, GX__SetDispCopySrc, (uint32_t l, uint32_t t, uint32_t w, uint32_t h), (l, t, w, h));

extern "C" void GX__SetDispCopyDst(uint32_t w, uint32_t h) {
    GxWorker::Run([w, h] { GXSetDispCopyDst((u16)w, (u16)h); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetDispCopyDst, GX__SetDispCopyDst, (uint32_t w, uint32_t h), (w, h));

extern "C" uint32_t GX__SetDispCopyYScale(float scale) {
    // the return value uses the source height set by the preceding fifo commands
    GX_SYNC_INLINE();
    return GXSetDispCopyYScale(scale);
}
PPC_NATIVE_OVERRIDE(GXSetDispCopyYScale, GX__SetDispCopyYScale, uint32_t, (float scale), (scale));

// ============================================================================
// Texture Copy Source/Destination
// ============================================================================

extern "C" void GX__SetTexCopySrc(uint32_t l, uint32_t t, uint32_t w, uint32_t h) {
    GxWorker::Run([l, t, w, h] { GXSetTexCopySrc((u16)l, (u16)t, (u16)w, (u16)h); });
    g_texCopyState.srcLeft=(u16)l; g_texCopyState.srcTop=(u16)t;
    g_texCopyState.srcWidth=(u16)w; g_texCopyState.srcHeight=(u16)h;
}
PPC_NATIVE_OVERRIDE_VOID(GXSetTexCopySrc, GX__SetTexCopySrc, (uint32_t l, uint32_t t, uint32_t w, uint32_t h), (l, t, w, h));

extern "C" void GX__SetTexCopyDst(uint32_t w, uint32_t h, uint32_t f, uint32_t m) {
    GxWorker::Run([w, h, f, m] { GXSetTexCopyDst((u16)w, (u16)h, (GXTexFmt)f, (GXBool)m); });
    g_texCopyState.dstWidth=(u16)w; g_texCopyState.dstHeight=(u16)h;
    g_texCopyState.dstFormat=f; g_texCopyState.dstMipmap=m;
}
PPC_NATIVE_OVERRIDE_VOID(GXSetTexCopyDst, GX__SetTexCopyDst, (uint32_t w, uint32_t h, uint32_t f, uint32_t m), (w, h, f, m));

extern "C" void GX__SetCopyFilter(uint32_t aa, uint32_t spa, uint32_t vf, uint32_t vfa) {
    u8 samples[12][2]{}, taps[7]{};
    const auto* pattern = aa && spa ? GuestToHostPtr(spa, sizeof(samples)) : nullptr;
    const auto* filter = vf && vfa ? GuestToHostPtr(vfa, sizeof(taps)) : nullptr;
    if (pattern) std::memcpy(samples, pattern, sizeof(samples));
    if (filter) std::memcpy(taps, filter, sizeof(taps));
    GxWorker::Run([samples, taps, useSamples = pattern != nullptr, useTaps = filter != nullptr]() mutable {
        GXSetCopyFilter(useSamples, samples, useTaps, taps);
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetCopyFilter, GX__SetCopyFilter, (uint32_t aa, uint32_t spa, uint32_t vf, uint32_t vfa), (aa, spa, vf, vfa));

extern "C" void GX__SetDispCopyGamma(uint32_t g) {
    GxWorker::Run([g] { GXSetDispCopyGamma((GXGamma)g); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetDispCopyGamma, GX__SetDispCopyGamma, (uint32_t g), (g));

// ============================================================================
// Copy Execution
// ============================================================================

extern "C" void GX__CopyDisp(uint32_t da, uint32_t c) {
    const bool present = VI_HLE_SetXfbReady(da);
    EnsureAuroraFrameActive();
    if (GxWorker::ShouldDefer()) {
        // The copy is ordered with draws in Aurora's FIFO; frame end drains it.
        GxWorker::Submit([da, c] {
            GXCopyDisp(GuestToHostPtr(da), (GXBool)c);
        });
    } else {
        GXCopyDisp(GuestToHostPtr(da), (GXBool)c);
        // ImGui draw lists remain owned by the render worker until encoding completes.
        aurora_wait_for_frame_worker();
    }
    if (present) {
        GX_HLE_PresentDisplayCopy();
    }
}

void GX_HLE_PresentDisplayCopy() {
    ++g_gxFrameCount;
    settings_overlay::Draw();
    // Seal, pace to the VI retrace boundary (Aurora renders the sealed frame
    // during the wait), and pre-warm the next frame.
    VI_HLE_PresentFrame(/*presentedXfb=*/true, /*paceToRetrace=*/true);
}

PPC_NATIVE_OVERRIDE_VOID(GXCopyDisp, GX__CopyDisp, (uint32_t da, uint32_t c), (da, c));


namespace {
void ExecuteCopyTex(uint32_t da, uint32_t c, const TexCopyState& copy) {
    // Flush dirty state without inserting a completion token before the ordered copy.
    GXFlush();
    // Keep the source in guest EFB coordinates. Aurora maps it to the scaled
    // EFB exactly once, matching Dolphin's ConvertEFBRectangle path.
    GXSetTexCopySrc(copy.srcLeft, copy.srcTop, copy.srcWidth, copy.srcHeight);
    // EFB copies stay GPU-only except probe-sized ones (e.g. the 4x4 lens-flare depth probe),
    // which Aurora reads back asynchronously via efb_ram::schedule and land in guest RAM a frame
    // later. RISK: copies above the probe threshold, or on the offscreen list, are not
    // auto-downloaded, so guest reads see stale RAM; call aurora_flush_efb_copies_to_ram if a
    // copy needs reading back.
    GXCopyTex(GuestToHostPtr(da), (GXBool)c);
    RememberEfbCopyDestination(da, copy);
    GXSetTexCopySrc(copy.srcLeft, copy.srcTop, copy.srcWidth, copy.srcHeight);
}
} // namespace

extern "C" void GX__CopyTex(uint32_t da, uint32_t c) {
    // Begin the frame first so a deferred begin reaches the worker before the copy.
    EnsureAuroraFrameActive();
    // Nothing on the game thread reads the copy back, so it is recorded like a draw: the worker
    // runs it in order with the draws before it, and with the destination bookkeeping that
    // GxNotifyGuestRamDmaWrite also orders there. g_texCopyState is the game thread's copy of
    // the source/destination setters, so it is captured now.
    const TexCopyState copy = g_texCopyState;
    GxWorker::Run([da, c, copy] { ExecuteCopyTex(da, c, copy); });
}
PPC_NATIVE_OVERRIDE_VOID(GXCopyTex, GX__CopyTex, (uint32_t da, uint32_t c), (da, c));
