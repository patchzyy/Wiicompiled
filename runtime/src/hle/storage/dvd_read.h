#pragma once

#include "hle/dvd_contract.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <filesystem>
#include <istream>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Dvd {

constexpr int32_t kCoverClosed = 4;
constexpr int32_t kReadTimedOut = 16;
constexpr int32_t kSecurityError = 32;
constexpr int32_t kBadArgument = 128;

struct PendingRead {
    uint32_t block; // low-level commands have no command block
    uint32_t callback;
    int32_t result;
    bool file = false;
    bool answered = false;
    // when the drive answers
    std::chrono::steady_clock::time_point due{};
};

inline void QueueCompletion(std::deque<PendingRead>& pending, PendingRead read) {
    if (read.block) {
        const auto previous = std::find_if(pending.begin(), pending.end(),
            [&](const PendingRead& item) { return item.block == read.block; });
        if (previous != pending.end()) {
            // a game that asks again and again still gets its answer
            if (read.callback == previous->callback && read.result == previous->result && read.file == previous->file)
                read.due = std::min(read.due, previous->due);
            pending.erase(previous);
        }
    }
    if (read.callback) pending.push_back(read);
}

// A drive never answers while the code that asked is still on its way to wait for it. Games count on that: they start a
// read, get the next buffer ready and then sleep until the callback wakes them, without looking whether it already came
// (Carnival Games). This is about ten times as fast as the drive.
inline std::chrono::nanoseconds SoonestAnswer(const PendingRead& read, uint32_t dmaLength = 0) {
    constexpr int64_t kNanosPerByte = 15;
    // low-level callbacks receive an interrupt code, not the byte count
    const uint32_t bytes = read.block ? std::max(read.result, 0)
        : read.result == DvdReadContract::kInterruptTransferComplete ? dmaLength : 0;
    return std::chrono::milliseconds(1) + std::chrono::nanoseconds(bytes * kNanosPerByte);
}

// a callback can remove a later read and queue another in its place
inline void MarkAnsweredReads(std::deque<PendingRead>& pending, std::chrono::steady_clock::time_point now) {
    for (auto& read : pending) {
        if (read.due > now) break;
        read.answered = true;
    }
}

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

inline bool CanReadPartition(uint32_t address, uint32_t length, bool open) {
    // a zero-length sdk command completes without asking the drive.
    return length == 0 || (open && address && !(address & 31u));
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

// the parts of a disc that are no files there. anything else in this folder is the player's own.
inline std::vector<DvdFstContract::RegisteredFile> SystemFiles(const std::filesystem::path& discRoot) {
    std::vector<DvdFstContract::RegisteredFile> files;
    for (const std::string name : {"apploader.img", "bi2.bin", "boot.bin", "fst.bin", "main.dol"}) {
        const auto path = discRoot / "sys" / name;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec)) continue;
        const auto size = std::filesystem::file_size(path, ec);
        if (!ec) files.push_back({path, "/sys/" + name, static_cast<uint32_t>(size)});
    }
    return files;
}

// Players in a room have the same files, but one can play from an image and another from a folder
// or a copy with its files elsewhere. Puts everything where the paths say, for the boot header as
// well, and leaves out what differs by copy. The room check ignores exactly the same things.
// The results only carry paths, sizes and offsets.
inline std::vector<DvdFstContract::RegisteredFile> ArrangeForRoom(
    const std::vector<DvdFstContract::RegisteredFile>& files, BootArea& boot, uint32_t fstCapacity) {
    std::map<std::string, DvdFstContract::RegisteredFile> byPath;
    for (const auto& file : files) {
        const auto path = DvdFstContract::CanonicalizePath(file.dvdPath);
        const auto name = path.substr(path.rfind('/') + 1);
        if (name == ".DS_Store" || name == "Thumbs.db" || name == "desktop.ini") continue;
        const auto key = DvdFstContract::NormalizeLookupPath(path);
        if (key == "/sys/boot.bin" || key == "/sys/fst.bin") continue;
        byPath[key] = {{}, path, file.size};
    }

    uint64_t next = boot.size();
    const auto place = [&](const char* path) -> uint32_t {
        const auto it = byPath.find(path);
        if (it == byPath.end()) return 0;
        const auto words = static_cast<uint32_t>(next / 4);
        it->second.discOffsetWords = words;
        next = (next + std::max<uint64_t>(it->second.size, 4) + 31) & ~uint64_t{31};
        return words;
    };
    place("/sys/apploader.img");
    BigEndian::Write32(boot.data() + 0x420, place("/sys/main.dol"));
    BigEndian::Write32(boot.data() + 0x424, static_cast<uint32_t>(next / 4));
    std::fill(boot.begin() + 0x428, boot.begin() + kBi2Address, uint8_t{0});

    std::vector<DvdFstContract::RegisteredFile> arranged;
    arranged.reserve(byPath.size());
    for (auto& [key, file] : byPath) {
        // no two of them may share a place, whatever they share on this host
        file.hostPath = std::to_string(arranged.size());
        arranged.push_back(std::move(file));
    }
    DvdFstContract::AssignSyntheticExtents(arranged, next + fstCapacity);
    return arranged;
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

template <typename Reader>
bool ReadImageRange(Reader& image, uint32_t startWords, uint32_t fileSize, uint32_t offset,
                    uint32_t length, std::vector<uint8_t>& destination, DvdReadContract::HostReadFailure& failure) {
    if (offset > fileSize || length > fileSize - offset) {
        failure = DvdReadContract::HostReadFailure::BadOffset;
        return false;
    }
    std::vector<uint8_t> bytes(length);
    if (!image.Read(uint64_t{startWords} * 4 + offset, bytes)) {
        failure = DvdReadContract::HostReadFailure::ShortRead;
        return false;
    }
    destination = std::move(bytes);
    failure = DvdReadContract::HostReadFailure::None;
    return true;
}

inline std::optional<std::string_view> MissingRequiredFile(
    const DvdFstContract::Image& image, std::span<const std::string_view> requiredFiles) {
    for (const auto path : requiredFiles) {
        const auto it = image.pathToEntry.find(DvdFstContract::NormalizeLookupPath(std::string(path)));
        if (it == image.pathToEntry.end()) return path;
        const auto& entry = image.entries.at(it->second);
        if (entry.isDirectory || !entry.size) return path;
    }
    return std::nullopt;
}

template <typename Entry>
std::optional<uint32_t> ResolveFileOffsetWords(const std::vector<Entry>& entries,
                                               const std::map<std::string, int32_t>& pathToEntry,
                                               const std::string& path, std::optional<int32_t> relativeEntry) {
    if (path.empty() || path.back() == '/') return std::nullopt;
    int32_t index;
    if (relativeEntry && path.front() != '/') {
        index = *relativeEntry;
    } else {
        const auto it = pathToEntry.find(DvdFstContract::NormalizeLookupPath(path));
        if (it == pathToEntry.end()) return std::nullopt;
        index = it->second;
    }
    if (index < 0 || static_cast<size_t>(index) >= entries.size() || entries[index].isDirectory)
        return std::nullopt;
    return entries[index].discOffsetWords;
}

struct PublishedExtent {
    uint64_t startBytes;
    uint64_t endBytes;
    int32_t entryIndex;
};

inline auto ExtentAfter(const std::vector<PublishedExtent>& extents, uint64_t start) {
    return std::upper_bound(extents.begin(), extents.end(), start,
                            [](uint64_t pos, const PublishedExtent& e) { return pos < e.startBytes; });
}

// absolute reads can cross file boundaries. stage the whole range so a short host read
// leaves guest memory untouched, with zeroes in the gaps between disc contents.
template <typename ReadFile>
inline bool ReadPartitionRange(const BootArea& boot, const std::vector<uint8_t>& fst,
                               const std::vector<PublishedExtent>& extents, uint32_t offsetWords,
                               uint32_t length, std::vector<uint8_t>& result, ReadFile readFile) {
    const uint64_t start = uint64_t{offsetWords} * 4;
    const uint64_t end = start + length;
    const uint64_t fstStart = uint64_t{BigEndian::Read32(boot.data() + 0x424)} * 4;
    const uint64_t fstEnd = fstStart && !fst.empty() ? fstStart + fst.size() : 0;
    uint64_t limit = std::max<uint64_t>(boot.size(), fstEnd);
    if (!extents.empty()) limit = std::max(limit, extents.back().endBytes);
    if (start > limit || end >= limit + 32) return false;

    result.assign(length, 0);
    if (start < boot.size()) {
        std::copy_n(boot.data() + start, std::min<uint64_t>(length, boot.size() - start), result.data());
    }
    if (start < fstEnd && end > fstStart) {
        const auto first = std::max(start, fstStart);
        std::copy_n(fst.data() + (first - fstStart), std::min(end, fstEnd) - first,
                    result.data() + (first - start));
    }

    auto it = ExtentAfter(extents, start);
    if (it != extents.begin()) --it;
    for (; it != extents.end() && it->startBytes < end; ++it) {
        // several paths can share one physical file.
        if (it + 1 != extents.end() && it[1].startBytes == it->startBytes) continue;
        const auto first = std::max(start, it->startBytes);
        const auto last = std::min(end, it->endBytes);
        if (first >= last) continue;
        if (!readFile(it->entryIndex, static_cast<uint32_t>(first - it->startBytes),
                      static_cast<uint32_t>(last - first), result.data() + (first - start))) {
            return false;
        }
    }
    return true;
}

struct FileRead {
    int32_t entryIndex;
    uint32_t offset;
    uint32_t dataLength;
    uint32_t commandWords;
};

inline bool FitsFileWindow(int32_t offset, int32_t length, uint32_t size) {
    return offset >= 0 && length >= 0 && length <= INT32_MAX - offset &&
           DvdReadContract::FitsDmaRead(static_cast<uint32_t>(offset), static_cast<uint32_t>(length), size);
}

inline uint32_t LastReadChunk(uint32_t length) {
    constexpr uint32_t chunkSize = 0x80000;
    return length ? (length - 1) % chunkSize + 1 : 0;
}

// the wii fst and drive commands use words. only the file-relative offset is in bytes.
inline std::optional<FileRead> ResolveFileRead(const std::vector<PublishedExtent>& extents,
                                               uint32_t startWords, uint32_t offset, uint32_t length) {
    const uint64_t start = uint64_t{startWords} * 4;
    auto it = ExtentAfter(extents, start);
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
