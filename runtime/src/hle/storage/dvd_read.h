#pragma once

#include "hle/dvd_contract.h"

#include <array>
#include <istream>
#include <string_view>
#include <utility>

namespace Dvd {

constexpr int32_t kCoverClosed = 4;
constexpr int32_t kReadTimedOut = 16;
constexpr int32_t kSecurityError = 32;
constexpr int32_t kBadArgument = 128;

struct DriveRegisters {
    uint32_t lastLength = 0;
    uint32_t immediate = 0;
    uint32_t error = 0;

    void BeginTransfer(uint32_t length, std::optional<uint32_t> partitionOffset = std::nullopt) {
        // ios records the word offset instead of the length for partition reads.
        lastLength = partitionOffset.value_or(length);
        error = 0;
    }

    uint32_t RequestError() {
        immediate = std::exchange(error, 0u);
        return immediate;
    }
};

inline int32_t DmaResult(uint32_t address, uint32_t capacity, uint32_t length) {
    if (capacity < length) return kReadTimedOut;
    if ((!address && length) || ((address | length) & 31u)) return kBadArgument;
    return DvdReadContract::kInterruptTransferComplete;
}

inline bool RawReadAllowed(uint32_t offsetWords, uint32_t length) {
    // ios permits the system area and two single-block drive probes.
    const uint64_t endWords = uint64_t{offsetWords} + (length >> 2);
    return endWords <= 0x14000 ||
           (offsetWords >= 0x460a0000 && endWords <= 0x460a0008) ||
           (offsetWords >= 0x7ed40000 && endWords <= 0x7ed40008);
}

constexpr size_t kBi2Address = 0x440;
using BootArea = std::array<uint8_t, 0x2440>;

inline uint32_t BootFileOffset(const BootArea& boot, std::string_view path) {
    if (path == "/sys/apploader.img") return boot.size() / 4;
    if (path == "/sys/main.dol") return BigEndian::Read32(boot.data() + 0x420);
    return 0;
}

inline std::optional<size_t> FstReadOffset(const BootArea& boot, size_t size,
                                           uint32_t offsetWords, uint32_t length) {
    const uint32_t startWords = BigEndian::Read32(boot.data() + 0x424);
    if (!startWords || offsetWords < startWords) return std::nullopt;
    const uint64_t relative = uint64_t{offsetWords - startWords} * 4;
    if (relative + length > size) return std::nullopt;
    return static_cast<size_t>(relative);
}

inline std::vector<uint8_t> BuildSystemArea(const BootArea& boot,
                                            std::istream& header, std::istream& region) {
    std::vector<uint8_t> bytes(0x50000);
    // extracted discs can omit all or part of the outer header.
    std::copy_n(boot.begin(), 0x100, bytes.begin());
    bytes[0x60] = bytes[0x61] = 0;
    header.read(reinterpret_cast<char*>(bytes.data()), 0x100);

    // one data partition, with table and partition addresses in words.
    BigEndian::Write32(bytes.data() + 0x40000, 1);
    BigEndian::Write32(bytes.data() + 0x40004, 0x40020 / 4);
    BigEndian::Write32(bytes.data() + 0x40020, 0x50000 / 4);

    // missing region and age ratings are unknown.
    auto* ratings = bytes.data() + 0x4e000;
    BigEndian::Write32(ratings, 0xff);
    std::fill_n(ratings + 0x10, 0x10, 0x80);
    region.read(reinterpret_cast<char*>(ratings), 0x20);
    return bytes;
}

inline std::string_view FstName(std::string_view strings, uint32_t offset) {
    const auto end = strings.find('\0', offset);
    return end == std::string_view::npos ? std::string_view{} : strings.substr(offset, end - offset);
}

struct PublishedExtent {
    uint64_t startBytes;
    uint64_t endBytes;
    int32_t entryIndex;
};

struct FileRead {
    int32_t entryIndex;
    uint32_t offset;
    uint32_t dataLength;
    uint32_t commandWords;
};

inline bool FitsFileWindow(int32_t offset, int32_t length, uint32_t size) {
    return offset >= 0 && length >= 0 &&
           DvdReadContract::FitsDmaRead(static_cast<uint32_t>(offset), static_cast<uint32_t>(length), size);
}

// the wii fst and drive commands use words. only the file-relative offset is in bytes.
inline std::optional<FileRead> ResolveFileRead(const std::vector<PublishedExtent>& extents,
                                               uint32_t startWords, uint32_t offset, uint32_t length) {
    const uint64_t start = uint64_t{startWords} * 4;
    auto it = std::upper_bound(extents.begin(), extents.end(), start,
                               [](uint64_t pos, const PublishedExtent& e) { return pos < e.startBytes; });
    if (it == extents.begin()) return std::nullopt;
    --it;
    if (start > it->endBytes) return std::nullopt;

    const uint32_t size = static_cast<uint32_t>(it->endBytes - it->startBytes);
    const uint64_t requested = start + offset;
    if (requested > it->endBytes ||
        !DvdReadContract::FitsDmaRead(static_cast<uint32_t>(requested - it->startBytes), length, size)) {
        return std::nullopt;
    }
    // the sdk checks byte bounds before issuing a whole-word drive address.
    const uint64_t commandWords = requested >> 2;
    const auto fileOffset = static_cast<uint32_t>(commandWords * 4 - it->startBytes);
    return FileRead{it->entryIndex, fileOffset, std::min(length, size - fileOffset),
                    static_cast<uint32_t>(commandWords)};
}

} // namespace Dvd
