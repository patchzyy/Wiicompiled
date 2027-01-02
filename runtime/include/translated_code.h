#pragma once

#include "guest_abi/memory.h"
#include "isa/big_endian.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

struct CpuContext;
struct RelModule;

namespace RecompMod {

// the sdk can change only the fields listed by the original object.
struct RsoLinkField {
    uint32_t address;
    uint32_t mask; // zero for a halfword
    uint32_t value;

    size_t Width() const { return mask ? 4 : 2; }

    bool Accept(uint8_t* expected, const uint8_t* live) const {
        if (!mask) {
            if (BigEndian::Read16(live) != static_cast<uint16_t>(value)) return false;
        } else {
            const auto prior = BigEndian::Read32(expected);
            if (BigEndian::Read32(live) != ((prior & ~mask) | (value & mask))) return false;
        }
        std::memcpy(expected, live, Width());
        return true;
    }
};

void RegisterRsoObject(uint32_t header, const RelModule& module);
void RunRsoLinker(CpuContext* ctx, void (*body)(CpuContext*), std::span<const RsoLinkField> fields);

// only the two ram banks have three views. floating module homes are separate storage.
struct TranslatedCode {
    static constexpr uint32_t kSlices = 120;
    static constexpr uint32_t kPage = 1u << kExecutableWriteGuardPageShift;

    uint32_t start;
    uint32_t end;
    uint32_t owner;
    std::string name;
    uint8_t* live;
    std::vector<uint8_t> expected;

    template <typename Visit>
    void ForAliases(Visit visit) const {
        ForAliases(start, end, visit);
    }

    template <typename Visit>
    static void ForAliases(uint32_t start, uint32_t end, Visit visit) {
        const uint32_t physical = start & 0x3FFFFFFFu;
        const uint64_t limit = uint64_t(physical) + end - start;
        if ((start >> 30) != 1 &&
            (limit <= Memory::kMem1Size ||
             (physical >= Memory::kMem2PhysicalBase && limit <= Memory::kMem2PhysicalEnd))) {
            for (uint32_t base : {0u, Memory::kMem1CachedBase, Memory::kMem1UncachedBase})
                visit(base + physical, base + static_cast<uint32_t>(limit));
        } else {
            visit(start, end);
        }
    }

    std::optional<uint32_t> Difference(size_t offset, size_t length) const {
        if (length == 0 || !std::memcmp(live + offset, expected.data() + offset, length))
            return std::nullopt;
        const auto* first = expected.data() + offset;
        auto mismatch = std::mismatch(first, first + length, live + offset);
        return static_cast<uint32_t>(mismatch.first - expected.data());
    }

    template <typename Check>
    void CheckFrame(uint32_t slice, uint32_t count, Check check) const {
        // only complete pages are read-only. check both edges on every retrace.
        const size_t size = end - start;
        const size_t left = std::min<size_t>((0u - start) & (kPage - 1), size);
        const size_t right = std::min<size_t>(end & (kPage - 1), size - left);
        if (left) check(0, left);
        if (right) check(size - right, right);
        const size_t middle = size - left - right;
        if (!middle) return;
        while (count) {
            const uint32_t next = std::min(kSlices, slice + count);
            const size_t from = middle * slice / kSlices;
            check(left + from, middle * next / kSlices - from);
            count -= next - slice;
            slice = 0;
        }
    }
};

// index all views, keeping one stable copy of the expected bytes per range.
class CodeIndex {
    std::map<uint32_t, TranslatedCode*> aliases;

public:
    void Add(TranslatedCode& code) {
        code.ForAliases([&](uint32_t first, uint32_t) { aliases.emplace(first, &code); });
    }

    void Remove(const TranslatedCode& code) {
        code.ForAliases([&](uint32_t first, uint32_t) { aliases.erase(first); });
    }

    const TranslatedCode* At(uint32_t address) const {
        const auto it = aliases.find(address);
        return it == aliases.end() ? nullptr : it->second;
    }

    template <typename Visit>
    void Intersections(uint32_t address, size_t length, Visit visit) const {
        const uint64_t end = uint64_t(address) + std::min<size_t>(length, UINT32_MAX);
        auto it = aliases.upper_bound(address);
        if (it != aliases.begin()) --it;
        for (; it != aliases.end() && it->first < end; ++it) {
            auto& code = *it->second;
            const auto from = std::max(address, it->first);
            const auto to = std::min<uint64_t>(end, it->first + code.expected.size());
            if (from < to) visit(code, from, from - it->first, to - from);
        }
    }
};

} // namespace RecompMod
