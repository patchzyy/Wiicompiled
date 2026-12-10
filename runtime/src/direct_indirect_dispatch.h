#pragma once

// Builds the DirectIndirectDispatchTable (guest_abi/dispatch.h) the indirect fast path reads.
// Runtime-only: translated code sees the table through TranslatedFunctionRegistry.

#include "guest_abi/dispatch.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <vector>

struct DirectIndirectDispatchStorage {
    struct FreeSlots {
        void operator()(uint32_t* slots) const noexcept { std::free(slots); }
    };

    DirectIndirectDispatchTable table;
    std::unique_ptr<uint32_t[], FreeSlots> slots;
    size_t entryCount = 0;    // records the table answers
    size_t excludedCount = 0; // unguarded records left to the record path by the span or offset limits
};

// 2^24 slots = 64 MiB of table covering 64 MiB of guest code, far more than one image needs.
inline constexpr uint32_t kDirectIndirectDispatchMaxSpan = 1u << 24;

// records is the raw dispatch hash's content: the record FindRawByAddressPtr returns for each
// address. When an address repeats, the first record is that one, as in the hash. Only unguarded,
// 4-byte aligned winners whose DirectIndirectDispatchEntryOf is non-null go in; every other address
// keeps a 0 slot, so its lookup misses and the caller takes the record path. An address the limits
// exclude also misses, which is always safe.
inline DirectIndirectDispatchStorage BuildDirectIndirectDispatchTable(const RawDispatchRecord* const* records,
                                                                      size_t count,
                                                                      uint32_t maxSpan = kDirectIndirectDispatchMaxSpan) {
    std::vector<const RawDispatchRecord*> winners;
    winners.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (records[i] != nullptr) {
            winners.push_back(records[i]);
        }
    }
    std::stable_sort(winners.begin(), winners.end(), [](const RawDispatchRecord* a, const RawDispatchRecord* b) {
        return a->address < b->address;
    });
    winners.erase(std::unique(winners.begin(), winners.end(),
                              [](const RawDispatchRecord* a, const RawDispatchRecord* b) {
                                  return a->address == b->address;
                              }),
                  winners.end());

    struct Candidate {
        uint32_t address;
        uintptr_t entry;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(winners.size());
    for (const RawDispatchRecord* record : winners) {
        if ((record->address & 3u) != 0 || !IsUnguardedRawDispatchRecord(*record)) {
            continue;
        }
        const MkwTranslatedBodyEntry entry = DirectIndirectDispatchEntryOf(*record);
        if (entry == nullptr) {
            continue;
        }
        candidates.push_back({record->address, reinterpret_cast<uintptr_t>(entry)});
    }

    DirectIndirectDispatchStorage storage;
    if (candidates.empty() || maxSpan == 0) {
        storage.excludedCount = candidates.size();
        return storage;
    }

    // Cover the maxSpan-slot window holding the most candidates; usually that is all of them.
    size_t bestFirst = 0;
    size_t bestEnd = 0;
    for (size_t first = 0, end = 0; first < candidates.size(); ++first) {
        if (end < first) {
            end = first;
        }
        while (end < candidates.size() &&
               (candidates[end].address - candidates[first].address) / 4u < maxSpan) {
            ++end;
        }
        if (end - first > bestEnd - bestFirst) {
            bestFirst = first;
            bestEnd = end;
        }
    }

    // Offsets are taken from one below the lowest entry, so none is 0, and an entry more than
    // 4 GiB above it stays out.
    uintptr_t lowest = UINTPTR_MAX;
    for (size_t i = bestFirst; i < bestEnd; ++i) {
        lowest = std::min(lowest, candidates[i].entry);
    }
    const uintptr_t anchor = lowest - 1u;

    const uint32_t base = candidates[bestFirst].address;
    const uint32_t span = (candidates[bestEnd - 1].address - base) / 4u + 1u;
    // calloc so the slots of guest ranges without functions stay untouched zero pages.
    auto* slots = static_cast<uint32_t*>(std::calloc(span, sizeof(uint32_t)));
    if (slots == nullptr) {
        storage.excludedCount = candidates.size();
        return storage;
    }
    storage.slots.reset(slots);
    storage.excludedCount = candidates.size() - (bestEnd - bestFirst);
    for (size_t i = bestFirst; i < bestEnd; ++i) {
        const Candidate& candidate = candidates[i];
        const uintptr_t offset = candidate.entry - anchor;
        if (offset > UINT32_MAX) {
            ++storage.excludedCount;
            continue;
        }
        slots[(candidate.address - base) / 4u] = static_cast<uint32_t>(offset);
        ++storage.entryCount;
    }
    storage.table = {base, span, slots, anchor};
    return storage;
}
