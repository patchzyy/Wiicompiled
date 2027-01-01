// gx_copy.cpp - Framebuffer Copy Operations
#include "gx_internal.h"
#include "netplay_probe.h"
#include "gx_copy_readback.h"
#include "gx_copy_regs.h"
#include "guest_wait.h"
#include "isa/big_endian.h"
#include "netplay_clock.h"
#include "netplay_session.h"
#include "perf_stats.h"
#include "runtime_log.h"
#include "vi_frame_cadence.h"
#include "../os/os_interrupt.h"

#include "settings_overlay.h"
#include <aurora/xfb.hpp>

#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
// what the sdk's setters last asked for, to put back after a raw copy used the same registers. recording thread only.
struct DispCopyState {
    uint16_t srcLeft = 0, srcTop = 0, srcWidth = 0, srcHeight = 0;
    uint16_t dstWidth = 0, dstHeight = 0;
    float yScale = 0;
} g_dispCopyState;

// offline, only a read following a batch of pixel writes needs a synchronous snapshot.
uint32_t g_pokesPending = 0;

void FlushPokesForPeek(uint32_t channel) {
    if (Netplay::Clock::Enabled()) {
        static std::once_flag depth, color;
        std::call_once(channel == AURORA_PEEK_DEPTH ? depth : color, [channel] {
            RT_LOGF(RT_TAG_GX, "netplay readback at gx frame %d: %s\n", g_gxFrameCount,
                    channel == AURORA_PEEK_DEPTH ? "GXPeekZ" : "GXPeekARGB");
        });
    }
    if (GxWorker::OnWorker() || (!Netplay::Clock::Enabled() && !(g_pokesPending & channel))) return;
    GuestWait::BlockCallbacks block;
    EnsureAuroraFrameActive();
    uint32_t captured = 0;
    GxWorker::Run([&captured] { captured = AuroraRefreshPokes(); });
    GxWorker::Sync();
    if (Netplay::Clock::Enabled() && !(captured & channel)) Netplay::invalidFrame.store(true, std::memory_order_relaxed);
    g_pokesPending &= ~captured;
}

constexpr uint16_t CopyExtent(uint32_t size) {
    return static_cast<uint16_t>(((size - 1u) & 0x3ffu) + 1u);
}

// Copy destinations stay GPU-only until an explicit/lazy readback. Track the
// guest ranges that own those results so a later data-cache flush over a reused
// allocation can retire the stale GPU texture before it is considered by a
// subsequent GXLoadTexObj. There is at most one live range per destination;
// rewriting the destination replaces its previous extent.
EfbCopyRange CopyRange(const TexCopyState& copy, uint16_t width, uint16_t height) {
    const auto fmt = copy.dstFormat;
    if (width == copy.dstWidth) {
        return {GXGetTexBufferSize(width, height, fmt, GX_FALSE, 0)};
    }
    // bp 0x4d sets the pitch. the scaled source determines the tiles written per row.
    const auto stride = GXGetTexBufferSize(copy.dstWidth, 1, fmt, GX_FALSE, 0) & (0x3ffu << 5);
    if (!stride) return {};
    const auto rowBytes = GXGetTexBufferSize(width, 1, fmt, GX_FALSE, 0);
    const auto rows = GXGetTexBufferSize(width, height, fmt, GX_FALSE, 0) / rowBytes;
    return {(rows - 1u) * stride + rowBytes, stride, rowBytes};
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

void RememberEfbCopyDestination(uint32_t addr, const TexCopyState& copy, EfbCopyRange range) {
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
    if (copy.dstMipmap || copy.dstFormat > GX_TF_RGBA8 || range.stride) {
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

void InvalidateEfbCopyDestinationsForRange(uint32_t addr, uint32_t size, std::span<const uint32_t> keep) {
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
            if (!it->second.Overlaps(copyStart, dirtyStart, dirtyEnd) ||
                std::ranges::find(keep, it->first) != keep.end()) {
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
    FlushPokesForPeek(AURORA_PEEK_DEPTH);
    uint32_t z = 0;
    GXPeekZ(x & 0x3ffu, y & 0x3ffu, &z);
    BigEndian::Write32(dest, z);
}
PPC_NATIVE_OVERRIDE_VOID(GXPeekZ, GX__PeekZ, (uint32_t x, uint32_t y, uint32_t out), (x, y, out));

extern "C" void GX__PeekARGB(uint32_t x, uint32_t y, uint32_t out) {
    auto* dest = static_cast<uint8_t*>(GuestToHostPtr(out, sizeof(uint32_t)));
    if (!dest) return;
    FlushPokesForPeek(AURORA_PEEK_COLOR);
    uint32_t color = 0;
    GXPeekARGB(x & 0x3ffu, y & 0x3ffu, &color);
    BigEndian::Write32(dest, color);
}
PPC_NATIVE_OVERRIDE_VOID(GXPeekARGB, GX__PeekARGB, (uint32_t x, uint32_t y, uint32_t out), (x, y, out));

extern "C" void GX__PokeARGB(uint32_t x, uint32_t y, uint32_t color) {
    EnsureAuroraFrameActive();
    GxWorker::Run([=] { GXPokeARGB(x & 0x3ffu, y & 0x3ffu, color); });
    g_pokesPending = AURORA_PEEK_COLOR | AURORA_PEEK_DEPTH;
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeARGB, GX__PokeARGB, (uint32_t x, uint32_t y, uint32_t color), (x, y, color));

extern "C" void GX__PokeZ(uint32_t x, uint32_t y, uint32_t z) {
    EnsureAuroraFrameActive();
    GxWorker::Run([=] { GXPokeZ(x & 0x3ffu, y & 0x3ffu, z); });
    g_pokesPending = AURORA_PEEK_COLOR | AURORA_PEEK_DEPTH;
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeZ, GX__PokeZ, (uint32_t x, uint32_t y, uint32_t z), (x, y, z));

extern "C" void GX__PokeColorUpdate(uint32_t en) {
    GxWorker::Run([en] { GXPokeColorUpdate(en & 1u); });
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeColorUpdate, GX__PokeColorUpdate, (uint32_t en), (en));

extern "C" void GX__PokeAlphaUpdate(uint32_t en) {
    GxWorker::Run([en] { GXPokeAlphaUpdate(en & 1u); });
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeAlphaUpdate, GX__PokeAlphaUpdate, (uint32_t en), (en));

extern "C" void GX__PokeAlphaMode(uint32_t func, uint32_t threshold) {
    GxWorker::Run([=] { GXPokeAlphaMode(static_cast<GXCompare>(func & 7u), static_cast<u8>(threshold)); });
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeAlphaMode, GX__PokeAlphaMode, (uint32_t func, uint32_t threshold), (func, threshold));

extern "C" void GX__PokeDither(uint32_t en) {
    GxWorker::Run([en] { GXPokeDither(en & 1u); });
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeDither, GX__PokeDither, (uint32_t en), (en));

extern "C" void GX__PokeBlendMode(uint32_t mode, uint32_t src, uint32_t dst, uint32_t op) {
    GxWorker::Run([=] {
        GXPokeBlendMode(static_cast<GXBlendMode>(mode & 3u), static_cast<GXBlendFactor>(src & 7u),
                        static_cast<GXBlendFactor>(dst & 7u), static_cast<GXLogicOp>(op & 15u));
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeBlendMode, GX__PokeBlendMode,
                         (uint32_t mode, uint32_t src, uint32_t dst, uint32_t op), (mode, src, dst, op));

extern "C" void GX__PokeZMode(uint32_t compare, uint32_t func, uint32_t update) {
    GxWorker::Run([=] { GXPokeZMode(compare & 1u, static_cast<GXCompare>(func & 7u), update & 1u); });
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeZMode, GX__PokeZMode,
                         (uint32_t compare, uint32_t func, uint32_t update), (compare, func, update));

extern "C" void GX__PokeDstAlpha(uint32_t en, uint32_t alpha) {
    GxWorker::Run([=] { GXPokeDstAlpha(en & 1u, static_cast<u8>(alpha)); });
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeDstAlpha, GX__PokeDstAlpha, (uint32_t en, uint32_t alpha), (en, alpha));

extern "C" void GX__PokeAlphaRead(uint32_t mode) {
    GXPokeAlphaRead(static_cast<GXAlphaReadMode>(mode));
}
PPC_NATIVE_OVERRIDE_VOID(GXPokeAlphaRead, GX__PokeAlphaRead, (uint32_t mode), (mode));

// ============================================================================
// Display Copy Source/Destination
// ============================================================================

extern "C" void GX__SetDispCopySrc(uint32_t l, uint32_t t, uint32_t w, uint32_t h) {
    g_dispCopyState.srcLeft = l & 0x3ffu;
    g_dispCopyState.srcTop = t & 0x3ffu;
    g_dispCopyState.srcWidth = CopyExtent(w);
    g_dispCopyState.srcHeight = CopyExtent(h);
    GxWorker::Run([copy = g_dispCopyState] {
        GXSetDispCopySrc(copy.srcLeft, copy.srcTop, copy.srcWidth, copy.srcHeight);
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetDispCopySrc, GX__SetDispCopySrc, (uint32_t l, uint32_t t, uint32_t w, uint32_t h), (l, t, w, h));

extern "C" void GX__SetDispCopyDst(uint32_t w, uint32_t h) {
    g_dispCopyState.dstWidth = (u16)w;
    g_dispCopyState.dstHeight = (u16)h;
    GxWorker::Run([w, h] { GXSetDispCopyDst((u16)w, (u16)h); });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetDispCopyDst, GX__SetDispCopyDst, (uint32_t w, uint32_t h), (w, h));

extern "C" uint32_t GX__SetDispCopyYScale(float scale) {
    // the return value uses the source height set by the preceding fifo commands
    GX_SYNC_INLINE();
    g_dispCopyState.yScale = scale;
    return GXSetDispCopyYScale(scale);
}
PPC_NATIVE_OVERRIDE(GXSetDispCopyYScale, GX__SetDispCopyYScale, uint32_t, (float scale), (scale));

// ============================================================================
// Texture Copy Source/Destination
// ============================================================================

extern "C" void GX__SetTexCopySrc(uint32_t l, uint32_t t, uint32_t w, uint32_t h) {
    g_texCopyState.srcLeft = l & 0x3ffu;
    g_texCopyState.srcTop = t & 0x3ffu;
    g_texCopyState.srcWidth = CopyExtent(w);
    g_texCopyState.srcHeight = CopyExtent(h);
    GxWorker::Run([copy = g_texCopyState] {
        GXSetTexCopySrc(copy.srcLeft, copy.srcTop, copy.srcWidth, copy.srcHeight);
    });
}
PPC_NATIVE_OVERRIDE_VOID(GXSetTexCopySrc, GX__SetTexCopySrc, (uint32_t l, uint32_t t, uint32_t w, uint32_t h), (l, t, w, h));

extern "C" void GX__SetTexCopyDst(uint32_t w, uint32_t h, uint32_t f, uint32_t m) {
    g_texCopyState.dstWidth = std::max<uint16_t>(static_cast<uint16_t>(w), 1);
    g_texCopyState.dstHeight = std::max<uint16_t>(static_cast<uint16_t>(h), 1);
    g_texCopyState.dstFormat = f;
    g_texCopyState.dstMipmap = m & 1u;
    GxWorker::Run([copy = g_texCopyState] {
        GXSetTexCopyDst(copy.dstWidth, copy.dstHeight, static_cast<GXTexFmt>(copy.dstFormat), copy.dstMipmap);
    });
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

static XfbCopy XfbCopyFrom(uint32_t da, const DispCopyState& copy) {
    XfbCopy xfb{da, (copy.dstWidth & 0x3ff0u) * 2u, copy.srcHeight};
    xfb.lines = aurora::xfb::num_lines(copy.srcHeight, aurora::xfb::y_scale_to_integer(copy.yScale));
    xfb.antialiased = xfb.stride && xfb.lines && (g_copyRegs[GxCopyRegs::kPixelControl] & 7u) == GX_PF_RGB565_Z16;
    return xfb;
}

// aurora tells the parts of a picture by where they go
static void SetDisplayCopyAddress(uint32_t da) {
    GXApplyBPReg(GxCopyRegs::kDestination, CanonicalizeGxMainRamAddress(da) >> 5);
}

template <typename Copy>
static void CopyDisplay(uint32_t da, const DispCopyState& state, bool clear, Copy copy) {
    if (Netplay::Probe::current) Netplay::Probe::current->Add(0x1000000 | unsigned(clear));
    const XfbCopy xfb = XfbCopyFrom(da, state);
    const auto present = VI_HLE_SetXfbReady(xfb, clear);
    EnsureAuroraFrameActive();
    // a YUYV word holds two pixels. the destination pitch can include padding.
    const uint32_t rowBytes = std::min(((state.srcWidth + 1u) & ~1u) * 2u, xfb.stride);
    EfbCopyRange range{};
    if (rowBytes && xfb.lines) {
        range.span = (xfb.lines - 1u) * xfb.stride + rowBytes;
        if (rowBytes != xfb.stride) {
            range.stride = xfb.stride;
            range.rowBytes = rowBytes;
        }
    }
    if (!GxWorker::OnWorker()) GxCopyReadback::Defer(da & ~31u, range, GxCopyReadback::Source::Display);
    if (GxWorker::ShouldDefer()) {
        // The copy is ordered with draws in Aurora's FIFO; frame end drains it.
        GxWorker::Submit(copy);
    } else {
        copy();
        if (Netplay::Clock::Enabled() && !GxWorker::OnWorker()) {
            // the inline fifo has consumed guest memory. the frozen frame owns its remaining draws.
            GxCopyReadback::PrefetchDisplay(da & ~31u);
        } else {
            PerfStats::WaitScope wait{PerfStats::WaitSite::DisplayCopy};
            aurora_wait_for_frame_worker();
        }
    }
    if (present != XfbPresent::Wait) GX_HLE_PresentDisplayCopy(present == XfbPresent::Paced);
}

extern "C" void GX__CopyDisp(uint32_t da, uint32_t c) {
    CopyDisplay(da, g_dispCopyState, c & 1u, [da, c] {
        SetDisplayCopyAddress(da);
        GXCopyDisp(GuestToHostPtr(da), c & 1u);
    });
}

void GX_HLE_PresentDisplayCopy(bool paced) {
    ++g_gxFrameCount;
    // vi can present a latched copy without going through CopyDisplay again.
    if (Netplay::Clock::Enabled()) EnsureAuroraFrameActive();
    if (!g_auroraFrameActive.load(std::memory_order_acquire)) {
        // drain the guest commands without drawing the overlay or ending an unopened frame.
        GxWorker::ResetDrawWaits();
        GxWorker::Run([] { AuroraGXSync(); });
        GxWorker::Kick();
        return;
    }
    settings_overlay::Draw();
    VI_HLE_PresentFrame(true, paced);
}

PPC_NATIVE_OVERRIDE_VOID(GXCopyDisp, GX__CopyDisp, (uint32_t da, uint32_t c), (da, c));


namespace {
// what a copy really reads and writes. an empty range means nothing.
struct CopyExtents {
    uint16_t srcWidth = 0, srcHeight = 0, width = 0, height = 0;
    EfbCopyRange range;
};

CopyExtents ExtentsOf(const TexCopyState& copy) {
    constexpr uint16_t efbWidth = 640, efbHeight = 528;
    if (copy.srcLeft >= efbWidth || copy.srcTop >= efbHeight || !copy.dstWidth) return {};
    CopyExtents out;
    out.srcWidth = std::min<uint16_t>(copy.srcWidth, efbWidth - copy.srcLeft);
    out.srcHeight = std::min<uint16_t>(copy.srcHeight, efbHeight - copy.srcTop);
    out.width = static_cast<uint16_t>(out.srcWidth >> copy.dstMipmap);
    out.height = static_cast<uint16_t>(out.srcHeight >> copy.dstMipmap);
    if (out.width && out.height) out.range = CopyRange(copy, out.width, out.height);
    return out;
}

// offline, aurora writes the smallest depth copies back by itself a few frames late.
bool HasDepthProbe(const TexCopyState& copy, const EfbCopyRange& range) {
    constexpr uint32_t kDepthProbeBytes = 256;
    return (copy.dstFormat & _GX_TF_ZTF) && range.PackedSize() <= kDepthProbeBytes;
}

void ExecuteCopyTex(uint32_t da, uint32_t c, const TexCopyState& copy, std::optional<uint32_t> trigger = {}) {
    // Flush dirty state without inserting a completion token before the ordered copy.
    GXFlush();
    const auto [srcWidth, srcHeight, width, height, range] = ExtentsOf(copy);
    if (!range.span) return;

    // aurora consumes a texture size and only recognizes pitch on unscaled rgb subrectangles.
    const auto format = static_cast<GXTexFmt>(copy.dstFormat);
    const bool partial = !copy.dstMipmap && width < copy.dstWidth &&
        (format == GX_TF_RGB5A3 || format == GX_TF_RGB565 || format == GX_TF_RGBA8);
    const auto targetWidth = partial ? copy.dstWidth : width;
    // a packed depth probe would write through the guest's row padding.
    const bool stridedProbe = !Netplay::Clock::Enabled() && HasDepthProbe(copy, range) && range.stride &&
        range.stride != range.rowBytes && range.span != range.rowBytes;
    const bool adjust = !stridedProbe && (targetWidth != copy.dstWidth || height != copy.dstHeight);
    GXSetTexCopySrc(copy.srcLeft, copy.srcTop, srcWidth, srcHeight);
    if (adjust) GXSetTexCopyDst(targetWidth, height, format, copy.dstMipmap);
    if (trigger) AuroraCopyTexWithControl(GuestToHostPtr(da), *trigger);
    else GXCopyTex(GuestToHostPtr(da), c & 1u);
    RememberEfbCopyDestination(da, copy, range);
    if (adjust) GXSetTexCopyDst(copy.dstWidth, copy.dstHeight, format, copy.dstMipmap);
    GXSetTexCopySrc(copy.srcLeft, copy.srcTop, copy.srcWidth, copy.srcHeight);
}

// memory gets the copy once the game looks at it.
void DeferCopyToMemory(uint32_t da, const TexCopyState& copy) {
    const auto range = ExtentsOf(copy).range;
    if (!range.span || GxWorker::OnWorker()) return;
    if (!HasDepthProbe(copy, range)) {
        GxCopyReadback::Defer(da, range);
    } else if (Netplay::Clock::Enabled()) {
        GxCopyReadback::Defer(da, range, GxCopyReadback::Source::DepthProbe);
    }
}
} // namespace

extern "C" void GX__CopyTex(uint32_t da, uint32_t c) {
    // Begin the frame first so a deferred begin reaches the worker before the copy.
    EnsureAuroraFrameActive();
    const TexCopyState copy = g_texCopyState;
    GxWorker::Run([da, c, copy] { ExecuteCopyTex(da, c, copy); });
    DeferCopyToMemory(da, copy);
}
PPC_NATIVE_OVERRIDE_VOID(GXCopyTex, GX__CopyTex, (uint32_t da, uint32_t c), (da, c));

// ============================================================================
// Copies Started By A Register Write
// ============================================================================

namespace {
uint32_t CopyFormatFromTrigger(uint32_t trigger, bool depth) {
    const uint32_t format = (trigger & 8u) | ((trigger >> 4) & 7u);
    if (depth) {
        switch (format) {
        case 1: case 8: return GX_TF_Z8;
        case 3: case 0xb: return GX_TF_Z16;
        case 6: return GX_TF_Z24X8;
        default: return format | _GX_TF_ZTF | _GX_TF_CTF;
        }
    }
    // without the conversion to intensity the small formats take the color channels as they are
    const bool intensity = (trigger & (1u << 15)) != 0;
    // a converted rgba8 copy still uses the same two-plane tile layout.
    if (format == GX_TF_RGB565 || format == GX_TF_RGB5A3 || format == GX_TF_RGBA8 ||
        (format <= GX_TF_IA8 && intensity)) {
        return format;
    }
    return format == 1 ? GX_CTF_R8 : format | _GX_TF_CTF;
}

TexCopyState TexCopyFromRegisters(const GxCopyRegs& regs) {
    const uint32_t source = regs[GxCopyRegs::kSource];
    const uint32_t size = regs[GxCopyRegs::kSourceSize];
    const uint32_t trigger = regs[GxCopyRegs::kTrigger];
    TexCopyState copy;
    copy.srcLeft = source & 0x3ffu;
    copy.srcTop = (source >> 10) & 0x3ffu;
    copy.srcWidth = (size & 0x3ffu) + 1u;
    copy.srcHeight = ((size >> 10) & 0x3ffu) + 1u;
    copy.dstFormat = CopyFormatFromTrigger(trigger, (regs[GxCopyRegs::kPixelControl] & 7u) == GX_PF_Z24);
    copy.dstMipmap = (trigger >> 9) & 1u;
    copy.dstHeight = std::max(copy.srcHeight >> copy.dstMipmap, 1);

    // the register has the bytes in a row of tiles, the sdk's setter takes pixels
    const auto rowBytes = [&](uint16_t width) {
        return GXGetTexBufferSize(width, 1, copy.dstFormat, GX_FALSE, 0);
    };
    const uint16_t width = std::max(copy.srcWidth >> copy.dstMipmap, 1);
    const uint32_t stride = (regs[GxCopyRegs::kStride] & 0x3ffu) << 5;
    const uint32_t tileWidth = rowBytes(8) == rowBytes(1) ? 8 : 4;
    copy.dstWidth = stride == rowBytes(width) ? width : stride / rowBytes(1) * tileWidth;
    return copy;
}

void RestoreSdkCopyState(const TexCopyState& tex, const DispCopyState& disp) {
    if (tex.srcWidth) GXSetTexCopySrc(tex.srcLeft, tex.srcTop, tex.srcWidth, tex.srcHeight);
    if (tex.dstWidth) {
        GXSetTexCopyDst(tex.dstWidth, tex.dstHeight, static_cast<GXTexFmt>(tex.dstFormat), tex.dstMipmap);
    }
    if (disp.srcWidth) GXSetDispCopySrc(disp.srcLeft, disp.srcTop, disp.srcWidth, disp.srcHeight);
    if (disp.dstWidth) GXSetDispCopyDst(disp.dstWidth, disp.dstHeight);
    if (disp.yScale > 0) GXSetDispCopyYScale(disp.yScale);
}

// a fifo store does not publish the guest's stack pointer, so nothing may run guest code until it returns.
class BlockGuestCode {
public:
    BlockGuestCode() { OS_HLE_RestoreInterruptMirror(false); }
    ~BlockGuestCode() { OS_HLE_RestoreInterruptMirror(m_interrupts); }
    BlockGuestCode(const BlockGuestCode&) = delete;
    BlockGuestCode& operator=(const BlockGuestCode&) = delete;

private:
    GuestWait::BlockCallbacks m_callbacks;
    bool m_interrupts = OS_HLE_InterruptsEnabled();
};
} // namespace

void GxCopyFromRegisters(const GxCopyRegs& regs) {
    BlockGuestCode block;
    const uint32_t trigger = regs[GxCopyRegs::kTrigger];
    const uint32_t dest = 0x80000000u | (regs[GxCopyRegs::kDestination] << 5);
    const bool clear = (trigger & (1u << 11)) != 0;
    if ((trigger & (1u << 14)) != 0) {
        DispCopyState raw = g_dispCopyState;
        if (regs.Seen(GxCopyRegs::kSourceSize)) {
            raw.srcWidth = (regs[GxCopyRegs::kSourceSize] & 0x3ffu) + 1u;
            raw.srcHeight = ((regs[GxCopyRegs::kSourceSize] >> 10) & 0x3ffu) + 1u;
        }
        if (regs.Seen(GxCopyRegs::kStride)) raw.dstWidth = (regs[GxCopyRegs::kStride] & 0x3ffu) << 4;
        // the scale is 256 divided by the register. the half keeps it from rounding down.
        if (regs.Seen(GxCopyRegs::kYScale)) raw.yScale = 256.0f / ((regs[GxCopyRegs::kYScale] & 0x1ffu) + 0.5f);
        CopyDisplay(dest, raw, clear, [dest, regs, trigger, tex = g_texCopyState, disp = g_dispCopyState] {
            // a raw copy between these writes and this one may have put the sdk's values back
            for (const uint8_t reg : {GxCopyRegs::kSource, GxCopyRegs::kSourceSize, GxCopyRegs::kStride,
                                      GxCopyRegs::kYScale}) {
                if (regs.Seen(reg)) GXApplyBPReg(reg, regs[reg]);
            }
            SetDisplayCopyAddress(dest);
            uint8_t packet[5]{0x61};
            BigEndian::Write32(packet + 1, (uint32_t{GxCopyRegs::kTrigger} << 24) | trigger);
            GXCallDisplayList(packet, sizeof(packet));
            RestoreSdkCopyState(tex, disp);
        });
        return;
    }
    EnsureAuroraFrameActive();
    const TexCopyState copy = TexCopyFromRegisters(regs);
    GxWorker::Run([dest, clear, trigger, copy, tex = g_texCopyState, disp = g_dispCopyState] {
        GXSetTexCopyDst(copy.dstWidth, copy.dstHeight, static_cast<GXTexFmt>(copy.dstFormat), copy.dstMipmap);
        ExecuteCopyTex(dest, clear, copy, trigger);
        RestoreSdkCopyState(tex, disp);
    });
    DeferCopyToMemory(dest, copy);
}
