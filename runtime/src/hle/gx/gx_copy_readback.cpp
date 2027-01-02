// gx_copy_readback.cpp - gives copies back to the CPU when the game reads them
#include "recomp_mod_loader.h"
#include "gx_copy_readback.h"

#include "gx_internal.h"
#include "guest_flat_memory.h"
#include "guest_wait.h"
#include "netplay_clock.h"
#include "netplay_session.h"
#include "perf_stats.h"
#include "runtime_log.h"

#include <aurora/xfb.hpp>
#include <dolphin/gx/GXAurora.h>
#include <xxhash.h>

#include <algorithm>
#include <bitset>
#include <map>
#include <mutex>
#include <ranges>

namespace {
constexpr uint32_t kPageSize = MemoryInline::kWritableSubPageSize;
constexpr uint32_t kMegabytes = Memory::kMem2PhysicalEnd >> 20;
// how many untouched copies it takes to forget that the game reads a destination
constexpr uint8_t kReadMemory = 8;
// how many times only the neighbours may get in the way before a copy is no longer worth holding
constexpr uint8_t kUselessHolds = 60;

enum class PageState : uint8_t {
    Held,
    Open,    // something next to the copy uses the page
    Written, // the cpu's bytes replaced the copy's
};

struct CacheSpan {
    uint32_t start, end;
};

struct Page {
    uint64_t hash = 0;
    PageState state = PageState::Held;
    bool wasOpen = false;
    bool rearmed = false;
    std::vector<CacheSpan> requested, flushed, superseded;
};

// a partial invalidate can outlive the texture. keep only unclaimed cache lines.
constexpr uint32_t kLineSize = 32;
struct PendingLine {
    std::array<uint8_t, kLineSize> pixels, before;
    std::bitset<kLineSize> remaining;
};

struct GuestCopy {
    EfbCopyRange range;
    GxCopyReadback::Source source;
    uint64_t order = 0;
    std::vector<Page> pages; // hashes at copy time, until the copy is retired
    bool watching = false;   // page traps are active
    bool reused = false;
    bool touched = false;
    bool openEdges = false;
    bool invalidated = false;
    uint8_t cpuReads = 0;
    uint8_t uselessHolds = 0;
    AuroraReadbackStream displayStream = 0;
};

// keyed by physical address. a translated function on the host-call thread can touch a held page too.
std::mutex g_copyMutex;
std::map<uint32_t, GuestCopy> g_copies;
std::map<uint32_t, PendingLine> g_pendingPixels;
uint64_t g_order = 0;
// most cache operations are nowhere near a copy
std::array<uint32_t, kMegabytes> g_copiesPerMegabyte{};
struct {
    uint32_t start = 0, size = 0;
} g_lastInvalidate;

uint32_t FirstPage(uint32_t start) { return start / kPageSize; }
uint32_t EndPage(uint32_t start, uint32_t size) { return (start + size - 1u) / kPageSize + 1u; }

void CountMegabytes(uint32_t start, uint32_t size, int delta) {
    for (uint32_t mb = start >> 20; mb <= (start + size - 1u) >> 20; ++mb) {
        g_copiesPerMegabyte[mb] += delta;
    }
}

bool AnyCopyNear(uint32_t start, uint32_t size) {
    if (size == 0 || start >= Memory::kMem2PhysicalEnd || size > Memory::kMem2PhysicalEnd - start) return false;
    const auto* counts = g_copiesPerMegabyte.data();
    return std::any_of(counts + (start >> 20), counts + ((start + size - 1u) >> 20) + 1,
                       [](uint32_t count) { return count != 0; });
}

template <typename F>
void ForEachView(uint32_t page, uint32_t count, F&& fn) {
    for (const uint32_t view : {Memory::kMem1CachedBase, Memory::kMem1UncachedBase}) {
        fn(view + page * kPageSize, size_t{count} * kPageSize);
    }
}

uint64_t HashPage(uint32_t start, const GuestCopy& copy, uint32_t page) {
    const uint32_t first = std::max(start, page * kPageSize);
    const uint32_t end = std::min(start + copy.range.span, (page + 1u) * kPageSize);
    const auto* bytes = static_cast<const uint8_t*>(GuestToHostPtr(Memory::kMem1CachedBase + first, end - first));
    const auto& range = copy.range;
    if (range.stride <= range.rowBytes) return XXH3_64bits(bytes, end - first);

    // writes to the gaps between tile rows do not replace pixels
    uint64_t hash = 0;
    for (uint32_t row = first - (first - start) % range.stride; row < end; row += range.stride) {
        const uint32_t from = std::max(first, row);
        const uint32_t to = std::min(end, row + range.rowBytes);
        if (from < to) hash = XXH3_64bits_withSeed(bytes + (from - first), to - from, hash);
    }
    return hash;
}

bool HeldByOther(uint32_t start, uint32_t page) {
    return std::any_of(g_copies.begin(), g_copies.end(), [&](const auto& entry) {
        const auto& [other, copy] = entry;
        const uint32_t index = page - FirstPage(other);
        return other != start && page >= FirstPage(other) && index < copy.pages.size() &&
               copy.pages[index].state == PageState::Held;
    });
}

void DiscardPrefetch(GuestCopy& copy) {
    if (copy.displayStream) {
        AuroraReadbackDestroyStream(copy.displayStream);
        copy.displayStream = 0;
    }
}

// lets go of a copy without fetching it.
void Release(uint32_t start, GuestCopy& copy) {
    DiscardPrefetch(copy);
    const uint32_t first = FirstPage(start);
    const uint32_t count = static_cast<uint32_t>(copy.pages.size());
    for (uint32_t i = 0; i < count;) {
        uint32_t end = i;
        while (end < count && copy.pages[end].state == PageState::Held && !HeldByOther(start, first + end)) ++end;
        if (end > i) ForEachView(first + i, end - i, Memory::OpenPages);
        i = std::max(end, i + 1u);
    }
    copy.pages.clear();
    copy.watching = false;
}

void Erase(std::map<uint32_t, GuestCopy>::iterator it) {
    Release(it->first, it->second);
    CountMegabytes(it->first, it->second.range.span, -1);
    g_copies.erase(it);
}

void Snapshot(uint32_t start, GuestCopy& copy) {
    // an invalidate may come after the game has reused this allocation
    const uint32_t first = FirstPage(start);
    copy.pages.resize(EndPage(start, copy.range.span) - first);
    for (uint32_t i = 0; i < copy.pages.size(); ++i) {
        copy.pages[i] = {HashPage(start, copy, first + i), PageState::Open};
    }
    copy.touched = false;
    copy.reused = false;
}

bool LeaveEdgesOpen(const GuestCopy& copy) {
    // other data shares the outer pages. leave them open once it got in the way, unless that is all there is.
    return copy.source == GxCopyReadback::Source::Texture && copy.openEdges && !copy.cpuReads && copy.pages.size() > 2;
}

void Hold(uint32_t start, GuestCopy& copy) {
    const uint32_t count = static_cast<uint32_t>(copy.pages.size());
    const uint32_t edge = LeaveEdgesOpen(copy) ? 1 : 0;
    for (uint32_t i = edge; i < count - edge; ++i) copy.pages[i].state = PageState::Held;
    copy.watching = true;
    ForEachView(FirstPage(start) + edge, count - 2 * edge, Memory::HoldPages);
}

bool StillCopy(uint32_t start, const GuestCopy& copy, uint32_t index) {
    return copy.pages[index].state != PageState::Written &&
           copy.pages[index].hash == HashPage(start, copy, FirstPage(start) + index);
}

void Rearm(uint32_t start, GuestCopy& copy) {
    const bool wasWatching = copy.watching;
    const bool skipEdges = LeaveEdgesOpen(copy);
    if (!copy.watching) {
        const auto pages = std::views::iota(0u, static_cast<uint32_t>(copy.pages.size()));
        copy.reused = std::ranges::any_of(pages, [&](uint32_t i) { return !StillCopy(start, copy, i); });
    }
    copy.openEdges = false;
    copy.touched = true;
    copy.watching = true;
    for (uint32_t i = 0; i < copy.pages.size();) {
        const uint32_t first = i;
        while (i < copy.pages.size() && copy.pages[i].state == PageState::Open) {
            auto& page = copy.pages[i];
            // only pages held by an ordinary first hold can independently signal reuse
            page.rearmed = wasWatching || (skipEdges && (i == 0 || i + 1 == copy.pages.size()));
            page.wasOpen = wasWatching || copy.reused;
            page.state = PageState::Held;
            ++i;
        }
        if (i > first) ForEachView(FirstPage(start) + first, i - first, Memory::HoldPages);
        else ++i;
    }
}

// after a buffer is reused, only the bytes the game asked for are safe to fill on an unwatched page
void Remember(std::vector<CacheSpan>& spans, uint32_t start, uint32_t end) {
    auto first = std::lower_bound(spans.begin(), spans.end(), start,
                                  [](const CacheSpan& span, uint32_t at) { return span.end < at; });
    auto last = first;
    while (last != spans.end() && last->start <= end) {
        start = std::min(start, last->start);
        end = std::max(end, last->end);
        ++last;
    }
    spans.insert(spans.erase(first, last), CacheSpan{start, end});
}

template <typename F>
void ForUncovered(const std::vector<CacheSpan>& spans, uint32_t start, uint32_t end, F&& fn) {
    for (const auto& span : spans) {
        if (span.start >= end) break;
        if (span.end <= start) continue;
        if (span.start > start) fn(start, span.start);
        start = span.end;
        if (start >= end) return;
    }
    fn(start, end);
}

struct Fetch {
    uint32_t start;
    GuestCopy* copy;
    std::vector<uint8_t> bytes;
    std::vector<bool> fill;
    GXBool ok = GX_FALSE;
};

void StorePixels(uint32_t start, const uint8_t* pixels, uint32_t size) {
    std::memcpy(GuestToHostPtr(Memory::kMem1CachedBase + start, size), pixels, size);
    RecompMod::ValidateExecutableRange(Memory::kMem1CachedBase + start, size);
}

// only refresh hashes that matched before the gpu wrote to guest memory
struct CleanPage {
    uint32_t start, index;
    GuestCopy* copy;
};

std::vector<CleanPage> CleanPages(uint32_t from, uint32_t to, bool includeWatched) {
    std::vector<CleanPage> clean;
    for (auto& [start, copy] : g_copies) {
        if (start >= to) break;
        if (copy.pages.empty() || (copy.watching && !includeWatched) || !copy.range.Overlaps(start, from, to)) continue;
        const uint32_t first = FirstPage(start);
        const uint32_t end = std::min(EndPage(start, copy.range.span), EndPage(from, to - from));
        for (uint32_t page = std::max(first, FirstPage(from)); page < end; ++page) {
            if (StillCopy(start, copy, page - first)) clean.push_back({start, page - first, &copy});
        }
    }
    return clean;
}

void RefreshHashes(const std::vector<CleanPage>& clean) {
    for (const auto& [start, index, copy] : clean)
        copy->pages[index].hash = HashPage(start, *copy, FirstPage(start) + index);
}

void KeepPixels(uint32_t start, const uint8_t* data, uint32_t size) {
    for (uint32_t at = start; at < start + size;) {
        const uint32_t offset = at % kLineSize;
        const uint32_t count = std::min(kLineSize - offset, start + size - at);
        auto [it, added] = g_pendingPixels.try_emplace(at - offset);
        if (added) CountMegabytes(it->first, kLineSize, +1);
        auto& line = it->second;
        std::memcpy(line.before.data() + offset, GuestToHostPtr(Memory::kMem1CachedBase + at, count), count);
        std::memcpy(line.pixels.data() + offset, data + (at - start), count);
        for (uint32_t i = offset; i < offset + count; ++i) line.remaining.set(i);
        at += count;
    }
}

// a second invalidate can cover a different part of the same page. never replay the first part.
void ConsumePixels(uint32_t start, uint32_t end, bool invalidate) {
    auto it = g_pendingPixels.lower_bound(start - start % kLineSize);
    if (it == g_pendingPixels.end() || it->first >= end) return;
    // this invalidate may already have rearmed an overlapping copy
    std::vector<CleanPage> clean;
    if (invalidate) {
        clean = CleanPages(std::max(start, it->first), std::min(end, g_pendingPixels.rbegin()->first + kLineSize), true);
    }
    while (it != g_pendingPixels.end() && it->first < end) {
        auto& [base, line] = *it;
        uint32_t i = std::max(start, base) - base;
        const uint32_t limit = std::min(end - base, kLineSize);
        while (i < limit) {
            if (!line.remaining[i]) {
                ++i;
                continue;
            }
            const uint32_t first = i;
            while (i < limit && line.remaining[i]) line.remaining.reset(i++);
            const uint32_t count = i - first, at = base + first;
            if (invalidate && !std::memcmp(GuestToHostPtr(Memory::kMem1CachedBase + at, count),
                                           line.before.data() + first, count)) {
                StorePixels(at, line.pixels.data() + first, count);
                GxGuestWrite::NotifyWrite(at, count);
            }
        }
        if (line.remaining.none()) {
            CountMegabytes(base, kLineSize, -1);
            it = g_pendingPixels.erase(it);
        } else {
            ++it;
        }
    }
    RefreshHashes(clean);
}

template <typename F>
void ForEachRow(uint32_t start, const EfbCopyRange& range, F&& fn) {
    if (range.stride <= range.rowBytes) {
        fn(start, start + range.span);
        return;
    }
    for (uint32_t row = start; row < start + range.span; row += range.stride)
        fn(row, row + range.rowBytes);
}

void StoreRequested(const Page& page, uint32_t at, const uint8_t* from, uint32_t length) {
    uint32_t next = at;
    for (const auto& span : page.requested) {
        if (span.start >= at + length) break;
        if (span.end <= at) continue;
        const auto begin = std::max(span.start, at);
        KeepPixels(next, from + (next - at), begin - next);
        next = std::min(span.end, at + length);
        StorePixels(begin, from + (begin - at), next - begin);
    }
    KeepPixels(next, from + (next - at), at + length - next);
}

void StorePage(const Page& page, bool reused, uint32_t at, const uint8_t* from, uint32_t length) {
    ForUncovered(page.superseded, at, at + length, [&](uint32_t begin, uint32_t end) {
        if (!reused || (page.state != PageState::Open && !page.wasOpen)) {
            StorePixels(begin, from + (begin - at), end - begin);
            return;
        }
        ForUncovered(page.flushed, begin, end, [&](uint32_t first, uint32_t last) {
            StoreRequested(page, first, from + (first - at), last - first);
        });
    });
}

// writes one copy, skipping what the cpu put there since.
void Store(const Fetch& fetch) {
    if (Netplay::Clock::Enabled()) {
        static std::once_flag display, texture;
        const bool xfb = fetch.copy->source == GxCopyReadback::Source::Display;
        std::call_once(xfb ? display : texture, [xfb] {
            RT_LOGF(RT_TAG_GX, "netplay readback at gx frame %d: %s copy to ram\n", g_gxFrameCount,
                    xfb ? "display" : "texture");
        });
    }
    const auto& range = fetch.copy->range;
    const uint32_t rowBytes = range.stride ? range.rowBytes : range.span;
    const uint32_t stride = range.stride ? range.stride : range.span;
    const uint32_t firstPage = FirstPage(fetch.start);
    for (uint32_t row = 0; row * rowBytes < fetch.bytes.size(); ++row) {
        uint32_t at = fetch.start + row * stride;
        const uint32_t end = at + rowBytes;
        const uint8_t* from = fetch.bytes.data() + row * rowBytes;
        while (at < end) {
            const uint32_t length = std::min(end, (at / kPageSize + 1u) * kPageSize) - at;
            const uint32_t index = at / kPageSize - firstPage;
            if (fetch.fill[index]) {
                StorePage(fetch.copy->pages[index], fetch.copy->reused, at, from, length);
            }
            at += length;
            from += length;
        }
    }
    GxGuestWrite::NotifyWrite(fetch.start, range.span);
}

// fetch every copy on the opened pages and follow actual overlapping bytes.
// a disjoint buffer sharing a page at the far end stays held by its own copy.
void WriteBack(uint32_t firstPage, uint32_t endPage) {
    std::vector<Fetch> fetches;
    uint32_t from = firstPage * kPageSize;
    uint32_t to = endPage * kPageSize;
    for (bool grew = true; grew;) {
        grew = false;
        fetches.clear();
        for (auto& [start, copy] : g_copies) {
            if (!copy.watching) continue;
            const uint32_t end = start + copy.range.span;
            if (start >= to || end <= from) continue;
            grew |= start < from || end > to;
            from = std::min(from, start);
            to = std::max(to, end);
            fetches.push_back({start, &copy});
        }
    }
    std::sort(fetches.begin(), fetches.end(),
              [](const Fetch& a, const Fetch& b) { return a.copy->order < b.copy->order; });
    for (auto& fetch : fetches) {
        const auto& pages = fetch.copy->pages;
        for (uint32_t i = 0; i < pages.size(); ++i) {
            fetch.fill.push_back(StillCopy(fetch.start, *fetch.copy, i));
        }
        fetch.bytes.resize(fetch.copy->range.PackedSize());
    }

    // the game is in the middle of a load, so none of its code may run until this is done
    GuestWait::BlockCallbacks block;
    EnsureAuroraFrameActive();
    GxWorker::Run([&fetches] {
        for (auto& fetch : fetches) {
            const auto size = static_cast<u32>(fetch.bytes.size());
            PerfStats::WaitScope wait{PerfStats::WaitSite::GxReadback};
            if (const auto stream = fetch.copy->displayStream) {
                fetch.ok = AuroraReadbackWaitDisplay(stream, fetch.bytes.data(), size);
                if (fetch.ok) continue;
            }
            if (fetch.copy->source == GxCopyReadback::Source::Display) {
                fetch.ok = AuroraReadbackDisplayToRam(fetch.start, fetch.bytes.data(), size);
            } else {
                fetch.ok = AuroraReadbackCopyToRam(GuestToHostPtr(Memory::kMem1CachedBase + fetch.start),
                                                   fetch.bytes.data(), size);
            }
        }
    });
    GxWorker::Sync();

    // all watched copies in this range are being retired together
    const auto clean = CleanPages(from, to, false);
    for (const auto& fetch : fetches) {
        if (fetch.ok) {
            Store(fetch);
        } else {
            if (Netplay::Clock::Enabled()) Netplay::invalidFrame.store(true, std::memory_order_relaxed);
            RT_LOGF(RT_TAG_GX, "could not read back the %s copy at 0x%08X\n",
                    fetch.copy->source == GxCopyReadback::Source::Display ? "display" : "texture",
                    Memory::kMem1CachedBase + fetch.start);
        }
    }
    RefreshHashes(clean);
    for (const auto& fetch : fetches) Release(fetch.start, *fetch.copy);
}

void OnHeldAccess(uint32_t addr, bool write) {
    // the worker cannot wait for itself. without page traps it gets here just for sharing a page with a copy.
    if (GuestFlat::RequiresCheckedAccess() && GxWorker::OnWorker()) return;
    std::lock_guard lock{g_copyMutex};
    const uint32_t physical = CanonicalizeGxMainRamAddress(addr);
    const uint32_t page = physical / kPageSize;
    ForEachView(page, 1, Memory::OpenPages);
    // check every owner before opening any of them. a trap due only to rearming isn't evidence of reuse.
    const bool independentlyHeld = std::ranges::any_of(g_copies, [page](const auto& entry) {
        const auto& [start, copy] = entry;
        const uint32_t index = page - FirstPage(start);
        return index < copy.pages.size() && copy.pages[index].state == PageState::Held && !copy.pages[index].rearmed;
    });
    bool fetch = false;
    for (auto& [start, copy] : g_copies) {
        const uint32_t index = page - FirstPage(start);
        if (!copy.watching || page < FirstPage(start) || index >= copy.pages.size()) continue;
        auto& state = copy.pages[index].state;
        const bool inside = copy.range.Overlaps(start, physical, uint64_t{physical} + 1u);
        if (state == PageState::Written) {
            // a later hold by another copy can reveal reuse after a rearmed write
            copy.reused |= independentlyHeld && write && inside;
            continue;
        }
        copy.touched = true;
        if (copy.source != GxCopyReadback::Source::Texture) {
            // opening even the padding hides the next pixel load on the same page
            copy.cpuReads = kReadMemory;
            fetch = true;
        } else if ((write && inside && !copy.cpuReads) || !StillCopy(start, copy, index)) {
            state = PageState::Written;
            copy.reused |= independentlyHeld;
        } else if (inside && !write) {
            copy.cpuReads = kReadMemory;
            copy.uselessHolds = 0;
            fetch = true;
        } else if (copy.cpuReads) {
            // the read that follows would no longer be noticed. a game that reads its copies can also draw on them.
            --copy.cpuReads;
            fetch = true;
        } else {
            state = PageState::Open;
            copy.openEdges = true;
        }
        if (!GuestWait::t_runningGuest && state == PageState::Held) {
            state = PageState::Open;
            copy.openEdges = true;
        }
        if (state == PageState::Open) copy.pages[index].requested.clear();
    }
    // only the game's own thread can wait for the GX worker
    if (fetch && GuestWait::t_runningGuest) WriteBack(page, page + 1);
}
// spill the oldest pending image before the renderer reuses its texture
void ReserveDisplay(uint32_t start) {
    struct Destination {
        uint32_t address = UINT32_MAX;
    };
    static std::array<Destination, aurora::xfb::MaxCopies> recent;
    auto slot = aurora::xfb::slot_for(recent, start);
    if (slot->address != start && slot->address != UINT32_MAX) {
        auto it = g_copies.find(slot->address);
        if (it != g_copies.end() && it->second.source == GxCopyReadback::Source::Display) {
            if (it->second.watching) WriteBack(FirstPage(it->first), EndPage(it->first, it->second.range.span));
            Erase(it);
        }
    }
    std::rotate(slot, slot + 1, recent.end());
    recent.back().address = start;
}
} // namespace

namespace GxCopyReadback {
void Defer(uint32_t addr, const EfbCopyRange& range, Source source) {
    const uint32_t start = CanonicalizeGxMainRamAddress(addr);
    std::lock_guard lock{g_copyMutex};
    if (source == Source::Display) ReserveDisplay(start);
    if (!range.span || start >= Memory::kMem2PhysicalEnd || !GuestToHostPtr(addr, range.span)) return;
    Memory::SetHeldAccessHandler(OnHeldAccess);
    if (!g_pendingPixels.empty()) {
        ForEachRow(start, range, [](uint32_t from, uint32_t to) { ConsumePixels(from, to, false); });
    }
    for (auto it = g_copies.lower_bound(start); it != g_copies.end() && it->first - start < range.span;) {
        const auto next = std::next(it);
        const bool replaced = it->first == start
            ? it->second.range != range || it->second.source != source
            : !range.stride && it->first - start + it->second.range.span <= range.span;
        if (replaced) Erase(it);
        it = next;
    }
    // newer rows keep ownership even if an older copy is downloaded last
    for (auto& [other, older] : g_copies) {
        if (other >= start + range.span) break;
        if (other == start || older.pages.empty() || !older.range.Overlaps(other, start, start + range.span)) continue;
        ForEachRow(start, range, [&](uint32_t from, uint32_t to) {
            from = std::max(from, other);
            to = std::min(to, other + older.range.span);
            if (from >= to) return;
            for (uint32_t page = FirstPage(from); page <= FirstPage(to - 1); ++page)
                Remember(older.pages[page - FirstPage(other)].superseded, from, to);
        });
    }
    const auto [it, added] = g_copies.try_emplace(start);
    auto& copy = it->second;
    if (added) {
        copy.range = range;
        copy.source = source;
        CountMegabytes(start, range.span, +1);
        copy.invalidated = start - g_lastInvalidate.start < g_lastInvalidate.size;
    }
    copy.order = ++g_order;
    // a result from the previous use of this address is never valid for the new copy.
    DiscardPrefetch(copy);
    if (copy.watching && !copy.touched && !copy.openEdges) {
        for (auto& page : copy.pages) page.superseded.clear();
        return;
    }
    if (copy.touched && copy.uselessHolds < kUselessHolds) ++copy.uselessHolds;
    // without page traps, holding a copy slows down a whole megabyte. an invalidate says the game means to read it.
    const bool costly = GuestFlat::RequiresCheckedAccess() || copy.uselessHolds == kUselessHolds;
    // a game can read the displayed xfb or a small depth probe without invalidating it first.
    const bool watch = source != Source::Texture || !costly || copy.invalidated;
    // a hit on one edge can leave the other held, even though the next copy skips both
    if (copy.watching && (!watch || copy.openEdges)) Release(start, copy);
    Snapshot(start, copy);
    if (watch) Hold(start, copy);
}

void PrefetchDisplay(uint32_t addr) {
    const uint32_t start = CanonicalizeGxMainRamAddress(addr);
    AuroraReadbackStream stream;
    uint32_t size;
    {
        std::lock_guard lock{g_copyMutex};
        const auto it = g_copies.find(start);
        if (it == g_copies.end()) return;
        auto& copy = it->second;
        if (!copy.watching || copy.source != Source::Display || !copy.cpuReads || copy.displayStream) return;
        --copy.cpuReads;
        size = copy.range.PackedSize();
        stream = copy.displayStream = AuroraReadbackCreateStream();
    }
    // a busy neighbour can repeatedly hit the first or last page of the xfb.
    // capture with the draw. an early load still takes the synchronous path.
    if (stream && !AuroraReadbackCaptureDisplay(stream, start, size)) {
        std::lock_guard lock{g_copyMutex};
        const auto it = g_copies.find(start);
        if (it != g_copies.end() && it->second.displayStream == stream) DiscardPrefetch(it->second);
    }
}

std::vector<uint32_t> CacheOp(uint32_t addr, uint32_t size, bool invalidate) {
    const uint32_t start = CanonicalizeGxMainRamAddress(addr);
    std::lock_guard lock{g_copyMutex};
    if (invalidate) g_lastInvalidate = {start, size};
    std::vector<uint32_t> untouched;
    if (!AnyCopyNear(start, size)) return untouched;
    for (auto it = g_copies.begin(); it != g_copies.end() && it->first < start + size;) {
        const auto entry = it++;
        auto& [copyStart, copy] = *entry;
        if (!copy.range.Overlaps(copyStart, start, uint64_t{start} + size)) continue;
        if (copy.pages.empty()) continue;
        if (invalidate) {
            copy.invalidated = true;
            if (!copy.watching || copy.openEdges) Rearm(copyStart, copy);
        }
        if (!copy.watching) {
            copy.pages.clear();
            continue;
        }
        const uint32_t first = FirstPage(copyStart);
        const uint32_t from = std::max(FirstPage(start), first) - first;
        const uint32_t to = std::min<uint32_t>(EndPage(start, size) - first, static_cast<uint32_t>(copy.pages.size()));
        const auto clean = [&](uint32_t i) { return StillCopy(copyStart, copy, i); };
        const auto range = std::views::iota(from, to);
        const auto all = std::views::iota(0u, static_cast<uint32_t>(copy.pages.size()));
        for (auto i : range) {
            auto& page = copy.pages[i];
            if (!page.wasOpen && page.state != PageState::Open) continue;
            if (invalidate) {
                Remember(page.requested, start, start + size);
            } else {
                // opening a page clears its requests. until then a flush cannot cancel them.
                ForUncovered(page.requested, start, start + size, [&](uint32_t begin, uint32_t end) {
                    Remember(page.flushed, begin, end);
                });
            }
        }
        if (std::ranges::all_of(range, clean)) {
            if (copy.source != Source::Display) untouched.push_back(copyStart);
        } else if (GuestWait::t_runningGuest && std::ranges::any_of(all, clean)) {
            // the game wrote over a part of the copy and wants the gpu to see both
            WriteBack(first, first + static_cast<uint32_t>(copy.pages.size()));
        } else {
            Erase(entry);
        }
    }
    // include pixels deferred by any writeback above, even for copies we already visited
    ConsumePixels(start, start + size, invalidate);
    return untouched;
}

void Overwritten(uint32_t addr, uint32_t size) {
    const uint32_t start = CanonicalizeGxMainRamAddress(addr);
    std::lock_guard lock{g_copyMutex};
    if (!AnyCopyNear(start, size)) return;
    ConsumePixels(start, start + size, false);
    for (auto it = g_copies.begin(); it != g_copies.end() && it->first < start + size;) {
        const auto entry = it++;
        auto& [address, copy] = *entry;
        if (!copy.range.Overlaps(address, start, uint64_t{start} + size)) continue;
        Erase(entry);
    }
}
} // namespace GxCopyReadback
