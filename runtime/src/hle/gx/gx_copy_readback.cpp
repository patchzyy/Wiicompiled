// gx_copy_readback.cpp - gives copies back to the CPU when the game reads them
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

struct Page {
    uint64_t hash = 0;
    PageState state = PageState::Held;
};

struct GuestCopy {
    EfbCopyRange range;
    GxCopyReadback::Source source;
    uint64_t order = 0;
    std::vector<Page> pages; // while the copy is held
    bool pending = false;    // memory does not have it yet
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
uint64_t g_order = 0;
// most cache operations are nowhere near a copy
std::array<uint16_t, kMegabytes> g_copiesPerMegabyte{};
struct {
    uint32_t start = 0, size = 0;
} g_lastInvalidate;

uint32_t FirstPage(uint32_t start) { return start / kPageSize; }
uint32_t EndPage(uint32_t start, uint32_t size) { return (start + size - 1u) / kPageSize + 1u; }

void CountMegabytes(uint32_t start, uint32_t size, int delta) {
    for (uint32_t mb = start >> 20; mb <= (start + size - 1u) >> 20; ++mb) {
        g_copiesPerMegabyte[mb] = static_cast<uint16_t>(g_copiesPerMegabyte[mb] + delta);
    }
}

bool AnyCopyNear(uint32_t start, uint32_t size) {
    if (size == 0 || start >= Memory::kMem2PhysicalEnd || size > Memory::kMem2PhysicalEnd - start) return false;
    const auto* counts = g_copiesPerMegabyte.data();
    return std::any_of(counts + (start >> 20), counts + ((start + size - 1u) >> 20) + 1,
                       [](uint16_t count) { return count != 0; });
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
    return XXH3_64bits(GuestToHostPtr(Memory::kMem1CachedBase + first, end - first), end - first);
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
    copy.pending = false;
}

void Erase(std::map<uint32_t, GuestCopy>::iterator it) {
    Release(it->first, it->second);
    CountMegabytes(it->first, it->second.range.span, -1);
    g_copies.erase(it);
}

void Hold(uint32_t start, GuestCopy& copy) {
    const uint32_t first = FirstPage(start);
    const uint32_t count = EndPage(start, copy.range.span) - first;
    // other data shares the outer pages. leave them open once it got in the way, unless that is all there is.
    const uint32_t edge = copy.openEdges && !copy.cpuReads && count > 2 ? 1 : 0;
    copy.pages.assign(count, {});
    for (uint32_t i = 0; i < count; ++i) {
        copy.pages[i].hash = HashPage(start, copy, first + i);
        if (i < edge || i >= count - edge) copy.pages[i].state = PageState::Open;
    }
    copy.touched = false;
    ForEachView(first + edge, count - 2 * edge, Memory::HoldPages);
}

bool StillCopy(uint32_t start, const GuestCopy& copy, uint32_t index) {
    return copy.pages[index].state != PageState::Written &&
           copy.pages[index].hash == HashPage(start, copy, FirstPage(start) + index);
}

struct Fetch {
    uint32_t start;
    GuestCopy* copy;
    std::vector<uint8_t> bytes;
    std::vector<bool> fill;
    GXBool ok = GX_FALSE;
};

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
            if (fetch.fill[at / kPageSize - firstPage]) {
                std::memcpy(GuestToHostPtr(Memory::kMem1CachedBase + at, length), from, length);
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
            if (copy.pages.empty()) continue;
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
        // with a page rewritten the buffer is probably in new hands, and nothing watched the open ones
        const bool reused = std::any_of(pages.begin(), pages.end(),
                                        [](const Page& page) { return page.state == PageState::Written; });
        for (uint32_t i = 0; i < pages.size(); ++i) {
            fetch.fill.push_back(StillCopy(fetch.start, *fetch.copy, i) &&
                                 !(reused && pages[i].state == PageState::Open));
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
    for (const auto& fetch : fetches) Release(fetch.start, *fetch.copy);
}

void OnHeldAccess(uint32_t addr, bool write) {
    // the worker cannot wait for itself. without page traps it gets here just for sharing a page with a copy.
    if (GuestFlat::RequiresCheckedAccess() && GxWorker::OnWorker()) return;
    std::lock_guard lock{g_copyMutex};
    const uint32_t physical = CanonicalizeGxMainRamAddress(addr);
    const uint32_t page = physical / kPageSize;
    ForEachView(page, 1, Memory::OpenPages);
    bool fetch = false;
    for (auto& [start, copy] : g_copies) {
        const uint32_t index = page - FirstPage(start);
        if (page < FirstPage(start) || index >= copy.pages.size()) continue;
        auto& state = copy.pages[index].state;
        if (state == PageState::Written) continue;
        copy.touched = true;
        const bool inside = copy.range.Overlaps(start, physical, uint64_t{physical} + 1u);
        if (copy.source != GxCopyReadback::Source::Texture) {
            // opening even the padding hides the next pixel load on the same page
            copy.cpuReads = kReadMemory;
            fetch = true;
        } else if ((write && inside && !copy.cpuReads) || !StillCopy(start, copy, index)) {
            state = PageState::Written;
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
            if (it->second.pending) WriteBack(FirstPage(it->first), EndPage(it->first, it->second.range.span));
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
    for (auto it = g_copies.lower_bound(start); it != g_copies.end() && it->first - start < range.span;) {
        const auto next = std::next(it);
        const bool replaced = it->first == start
            ? it->second.range != range || it->second.source != source
            : !range.stride && it->first - start + it->second.range.span <= range.span;
        if (replaced) Erase(it);
        it = next;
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
    copy.pending = true;
    // a result from the previous use of this address is never valid for the new copy.
    DiscardPrefetch(copy);
    if (!copy.pages.empty() && !copy.touched) return;
    if (copy.touched && copy.uselessHolds < kUselessHolds) ++copy.uselessHolds;
    // without page traps, holding a copy slows down a whole megabyte. an invalidate says the game means to read it.
    const bool costly = GuestFlat::RequiresCheckedAccess() || copy.uselessHolds == kUselessHolds;
    // a game can read the displayed xfb or a small depth probe without invalidating it first.
    if (source == Source::Texture && costly && !copy.invalidated) {
        Release(start, copy);
        copy.pending = true;
        return;
    }
    Hold(start, copy);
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
        if (!copy.pending || copy.source != Source::Display || !copy.cpuReads || copy.displayStream) return;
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
        if (!copy.pending || !copy.range.Overlaps(copyStart, start, uint64_t{start} + size)) continue;
        if (invalidate && !copy.invalidated) {
            copy.invalidated = true;
            if (copy.pages.empty()) Hold(copyStart, copy);
        }
        if (copy.pages.empty()) {
            copy.pending = false;
            continue;
        }
        const uint32_t first = FirstPage(copyStart);
        const uint32_t from = std::max(FirstPage(start), first) - first;
        const uint32_t to = std::min<uint32_t>(EndPage(start, size) - first, static_cast<uint32_t>(copy.pages.size()));
        const auto clean = [&](uint32_t i) { return StillCopy(copyStart, copy, i); };
        const auto range = std::views::iota(from, to);
        const auto all = std::views::iota(0u, static_cast<uint32_t>(copy.pages.size()));
        if (std::ranges::all_of(range, clean)) {
            if (copy.source != Source::Display) untouched.push_back(copyStart);
        } else if (GuestWait::t_runningGuest && std::ranges::any_of(all, clean)) {
            // the game wrote over a part of the copy and wants the gpu to see both
            WriteBack(first, first + static_cast<uint32_t>(copy.pages.size()));
        } else {
            Erase(entry);
        }
    }
    return untouched;
}

void Overwritten(uint32_t addr, uint32_t size) {
    const uint32_t start = CanonicalizeGxMainRamAddress(addr);
    std::lock_guard lock{g_copyMutex};
    if (!AnyCopyNear(start, size)) return;
    for (auto it = g_copies.begin(); it != g_copies.end() && it->first < start + size;) {
        const auto entry = it++;
        if (entry->second.range.Overlaps(entry->first, start, uint64_t{start} + size)) Erase(entry);
    }
}
} // namespace GxCopyReadback
