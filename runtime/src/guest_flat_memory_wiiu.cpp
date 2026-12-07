// Guest memory backing for Wii U (Cafe OS).
//
// The 32-bit host has no room for the 4 GiB guest view the desktop backends
// reserve, and Cafe OS has neither page protection nor fault interception to
// build one with. GuestFlat::RequiresCheckedAccess() is therefore always true
// here (see guest_abi/flat_memory.h): translated code reaches guest memory
// through the software page table, which Memory::Init builds from the host
// pointers this module returns. So this backend only has to provide backing
// stores and the aliasing between the physical, cached and uncached views of
// MEM1 and MEM2, exactly like the macOS backend minus its VM remapping.
//
// MMIO, deferred (EFB) reads and the executable-write guard need no page
// protections: the checked path applies all three in software.
#include "guest_flat_memory.h"

#include <coreinit/memdefaultheap.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace GuestFlat {
namespace {

// Large blocks come from the default heap (MEM2 on Cafe OS); 4 KiB matches the
// Wii page size the region checks below expect.
constexpr uint32_t kBackingAlignment = 0x1000;

struct Store {
    Backing kind = Backing::Owned;
    uint32_t owned = 0;
    uint64_t size = 0;
    uint8_t* host = nullptr;
};

struct Mapping {
    uint32_t base = 0;
    uint64_t size = 0;
    uint8_t* host = nullptr;
};

std::mutex g_mutex;
std::vector<Store> g_stores;
std::vector<Mapping> g_mappings;
std::vector<RegionRequest> g_layout;
bool g_active = false;

inline uint64_t RoundUp(uint64_t value, uint64_t align) {
    return (value + align - 1) & ~(align - 1);
}

// Offset of a region inside the shared MEM1/MEM2 store, so every view of the
// same physical memory lands on the same bytes.
uint64_t Offset(const RegionRequest& r) {
    if (r.backing == Backing::Mem1) return r.base & 0x1fffffffu;
    if (r.backing == Backing::Mem2) return (r.base & 0x1fffffffu) - 0x10000000u;
    return 0;
}

bool Same(const std::vector<RegionRequest>& a, const std::vector<RegionRequest>& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
        [](const auto& x, const auto& y) { return x.base == y.base && x.size == y.size && x.backing == y.backing; });
}

void FreeStores(std::vector<Store>& stores) {
    for (auto& s : stores) {
        if (s.host != nullptr) {
            MEMFreeToDefaultHeap(s.host);
            s.host = nullptr;
        }
    }
}

} // namespace

bool IsActive() { return g_active; }

void Initialize(const std::vector<RegionRequest>& regions) {
    std::lock_guard lock(g_mutex);
    if (g_active) {
        if (!Same(g_layout, regions))
            throw std::runtime_error("flat guest layout cannot be remapped");
        return;
    }

    for (size_t i = 0; i < regions.size(); ++i) {
        const auto& r = regions[i];
        if (r.size == 0) continue;
        if (r.size > kGuestSpaceSize - r.base || r.base % kGuestPageSize != 0 ||
            Offset(r) % kGuestPageSize != 0) {
            throw std::runtime_error("invalid flat guest memory region");
        }
        const uint64_t end = static_cast<uint64_t>(r.base) + RoundUp(r.size, kGuestPageSize);
        for (size_t j = 0; j < i; ++j) {
            const auto& prior = regions[j];
            if (prior.size == 0) continue;
            const uint64_t priorEnd = static_cast<uint64_t>(prior.base) + RoundUp(prior.size, kGuestPageSize);
            if (r.base < priorEnd && prior.base < end)
                throw std::runtime_error("overlapping flat guest memory regions");
        }
    }

    std::vector<Store> stores;
    std::vector<Mapping> mappings;
    try {
        // One store per backing (MEM1, MEM2) and per owned region, sized to
        // the furthest byte any of its views needs.
        for (const auto& r : regions) {
            if (!r.size) continue;
            const uint32_t owned = r.backing == Backing::Owned ? r.base : 0;
            auto it = std::find_if(stores.begin(), stores.end(), [&](const Store& s) {
                return s.kind == r.backing && s.owned == owned;
            });
            const uint64_t need = RoundUp(Offset(r) + r.size, kGuestPageSize);
            if (it == stores.end())
                stores.push_back({r.backing, owned, need, nullptr});
            else
                it->size = std::max(it->size, need);
        }

        for (auto& s : stores) {
            void* host = MEMAllocFromDefaultHeapEx(static_cast<uint32_t>(s.size), kBackingAlignment);
            if (host == nullptr) {
                throw std::runtime_error("unable to allocate " + std::to_string(s.size) +
                                         " bytes of guest backing from the default heap");
            }
            // Guest RAM starts zeroed on the desktop backends (fresh pages); match that.
            std::memset(host, 0, static_cast<size_t>(s.size));
            s.host = static_cast<uint8_t*>(host);
        }

        for (const auto& r : regions) {
            if (!r.size) continue;
            const uint32_t owned = r.backing == Backing::Owned ? r.base : 0;
            const auto& s = *std::find_if(stores.begin(), stores.end(), [&](const Store& x) {
                return x.kind == r.backing && x.owned == owned;
            });
            mappings.push_back({r.base, r.size, s.host + Offset(r)});
        }
    } catch (...) {
        FreeStores(stores);
        throw;
    }

    g_layout = regions;
    g_stores = std::move(stores);
    g_mappings = std::move(mappings);
    g_active = true;
}

uint8_t* HostPointer(uint32_t a) {
    for (const auto& m : g_mappings) {
        if (a >= m.base && uint64_t(a - m.base) < m.size)
            return m.host + (a - m.base);
    }
    return nullptr;
}

void ProtectDeferredRange(uint32_t, size_t) {}
void UnprotectDeferredRange(uint32_t, size_t) {}
void RegisterExecutableRange(uint32_t, uint32_t) {}
FaultCounters Counters() { return {}; }
void LogFaultSummary() noexcept {}
bool HandleAccessViolation(void*, bool) noexcept { return false; }

} // namespace GuestFlat
