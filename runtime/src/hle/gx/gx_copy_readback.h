#pragma once

#include <cstdint>
#include <vector>

// where a copy lands in guest memory. rows are packed unless the copy has a stride.
struct EfbCopyRange {
    uint32_t span = 0;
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

    uint32_t PackedSize() const { return stride ? ((span - rowBytes) / stride + 1u) * rowBytes : span; }
    bool operator==(const EfbCopyRange&) const = default;
};

// Copies stay on the GPU. Their guest pages are held back, so the first time the game reads one the
// copy is fetched and written to memory. All of this belongs to the thread that records GX commands.
namespace GxCopyReadback {
enum class Source { Texture, Display, DepthProbe };

// register display copies before submission so an older image can still be fetched
void Defer(uint32_t addr, const EfbCopyRange& range, Source source = Source::Texture);

// after recording an inline display copy whose page the game has been touching
void PrefetchDisplay(uint32_t addr);

// the game flushed or invalidated a range. returns the copies in it that still have the newest contents, by
// physical address: the cpu wrote nothing there.
std::vector<uint32_t> CacheOp(uint32_t addr, uint32_t size, bool invalidate);

// something other than the cpu wrote the range.
void Overwritten(uint32_t addr, uint32_t size);
} // namespace GxCopyReadback
