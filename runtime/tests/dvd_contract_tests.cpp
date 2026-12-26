#include "hle/dvd_contract.h"
#include "hle/dvd_stream_cache.h"

#include <future>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using DvdFstContract::RegisteredFile;

constexpr uint64_t kDiscEnd = UINT64_C(0x118240000);
constexpr uint64_t kAddressSpace = UINT64_C(4) << 32;
constexpr uint32_t kLarge = 0xF0000000u;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

uint64_t Start(const RegisteredFile& file) {
    return static_cast<uint64_t>(file.discOffsetWords) * 4u;
}

const DvdFstContract::IndexedEntry& Published(const DvdFstContract::Image& image, const std::string& path) {
    const auto it = image.pathToEntry.find(DvdFstContract::NormalizeLookupPath(path));
    Require(it != image.pathToEntry.end(), "missing published entry " + path);
    return image.entries.at(static_cast<size_t>(it->second));
}

void SharedHostFileSharesOneExtent() {
    std::vector<RegisteredFile> files;
    for (int i = 0; i < 8; ++i) {
        files.push_back({"pack/kart.szs", "/Race/Kart/k" + std::to_string(i) + ".szs", kLarge, 0});
    }
    DvdFstContract::AssignSyntheticExtents(files, kDiscEnd);
    for (const RegisteredFile& file : files) {
        Require(file.discOffsetWords != 0 && file.discOffsetWords == files[0].discOffsetWords,
                "registrations of one host file did not share an extent");
    }
    const auto image = DvdFstContract::BuildImage(files);
    Require(Published(image, "/Race/Kart/k7.szs").discOffsetWords == files[0].discOffsetWords,
            "the shared extent was not published");
}

void ReplacedRegistrationsTakeNoSpace() {
    std::vector<RegisteredFile> files;
    for (int i = 0; i < 8; ++i) {
        files.push_back({"layer" + std::to_string(i) + "/Course.szs", "/Race/Course/Course.szs", kLarge, 0});
    }
    DvdFstContract::AssignSyntheticExtents(files, kDiscEnd);
    for (size_t i = 0; i + 1 < files.size(); ++i) {
        Require(files[i].discOffsetWords == 0, "a replaced registration was given an extent");
    }
    Require(Start(files.back()) >= kDiscEnd, "the surviving registration has no extent");
    const auto image = DvdFstContract::BuildImage(files);
    const auto& entry = Published(image, "/Race/Course/Course.szs");
    Require(entry.hostPath == "layer7/Course.szs" && entry.discOffsetWords == files.back().discOffsetWords,
            "the last registration did not win");
}

void DiscReadsAllowOnlyFinalBlockPadding() {
    using DvdReadContract::FitsDmaRead;
    Require(FitsDmaRead(4, 32, 35), "rounded transfer rejected");
    Require(FitsDmaRead(4, 31, 35), "exact transfer rejected");
    Require(!FitsDmaRead(4, 64, 35), "read crossed into another block");
    Require(!FitsDmaRead(36, 0, 35), "offset beyond end accepted");
    Require(!FitsDmaRead(32, UINT32_MAX, 40), "wrapping read accepted");
    Require(FitsDmaRead(0, UINT32_MAX, UINT32_MAX), "large file rejected");
}

void ContentPastTheAddressSpaceStillBoots() {
    std::vector<RegisteredFile> files;
    for (int i = 0; i < 8; ++i) {
        files.push_back({"pack/big" + std::to_string(i), "/patches/big" + std::to_string(i), kLarge, 0});
    }
    files.push_back({"pack/small", "/patches/small", 100, 0});
    const size_t compact = DvdFstContract::AssignSyntheticExtents(files, kDiscEnd);
    Require(compact > 0, "no file was reported as compacted");

    std::set<uint32_t> starts;
    uint64_t previousEnd = 0;
    for (const RegisteredFile& file : files) {
        const uint64_t start = Start(file);
        Require(start >= kDiscEnd && start % 32 == 0 && start < kAddressSpace,
                "a synthetic extent is outside the disc address space");
        Require(start >= previousEnd, "synthetic extents overlap");
        Require(starts.insert(file.discOffsetWords).second, "two files share a start");
        const bool whole = start + file.size <= kAddressSpace;
        previousEnd = start + (whole ? file.size : 32u);
    }
    Require(Start(files[0]) + kLarge <= kAddressSpace, "the first large file was not placed whole");
    DvdFstContract::BuildImage(files);
}

void FilledSpaceLeavesRoomForMinimalExtents() {
    constexpr uint64_t kDiscEndNearLimit = kAddressSpace - 64 * 1024;
    std::vector<RegisteredFile> files{{"pack/big", "/big", 1024 * 1024, 0}};
    for (int i = 0; i < 1000; ++i) {
        files.push_back({"pack/f" + std::to_string(i), "/f" + std::to_string(i), 100, 0});
    }
    DvdFstContract::AssignSyntheticExtents(files, kDiscEndNearLimit);
    std::set<uint32_t> starts;
    for (const RegisteredFile& file : files) {
        Require(Start(file) >= kDiscEndNearLimit && Start(file) + 32 <= kAddressSpace,
                "a minimal extent is outside the disc address space");
        Require(starts.insert(file.discOffsetWords).second, "two files share a start");
    }
}

void PlacedFilesKeepTheirOffsets() {
    std::vector<RegisteredFile> files{
        {"disc/a", "/a", 0x40, 0x1000},
        {"disc/b", "/b", 0x10, 0},
        {"disc/c", "/c", 0, 0},
        {"disc/d", "/d", 0x21, 0},
    };
    DvdFstContract::AssignSyntheticExtents(files, 0x2000);
    Require(files[0].discOffsetWords == 0x1000, "a real disc offset moved");
    Require(Start(files[1]) == 0x4040, "the first synthetic extent does not follow the placed files");
    Require(Start(files[2]) == 0x4060, "an empty file did not get its own extent");
    Require(Start(files[3]) == 0x4080, "synthetic extents are not packed");
}
#ifdef _WIN32
void StreamViewsSurviveEviction() {
    const auto root = std::filesystem::temp_directory_path() /
                      ("mkw-dvd-stream-" + std::to_string(GetCurrentProcessId()));
    Require(std::filesystem::create_directory(root), "cannot create stream fixture");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } cleanup{root};
    const auto first = root / "0.thp";
    DvdReadContract::StreamCache cache;
    Require(!cache.Read(first, 4, 0, 4), "missing stream accepted");
    std::ofstream(first, std::ios::binary) << "abcd";
    Require(!cache.Read(first, 5, 0, 4), "truncated stream accepted");
    Require(!cache.Read(first, 4, 3, 2), "short range accepted");
    Require(!cache.Read(first, 4, UINT32_MAX, 2), "wrapping range accepted");
    auto view = cache.Read(first, 4, 1, 3);
    Require(view && *view == 'b' && view.get()[2] == 'd', "wrong stream range");
    auto hit = cache.Read(first, 4, 2, 1);
    Require(hit.get() == view.get() + 1, "cache miss for the same file");
    auto reader = std::async(std::launch::async, [&] {
        for (int i = 1; i <= 10; ++i) {
            const auto path = root / (std::to_string(i) + ".thp");
            std::ofstream(path, std::ios::binary) << "efgh";
            auto next = cache.Read(path, 4, 0, 4);
            Require(next && *next == 'e', "wrong stream after eviction");
        }
    });
    reader.get();
    Require(*view == 'b', "eviction invalidated an active read");
    hit.reset();
    view.reset();
    Require(std::filesystem::remove(first), "evicted handle was retained");
    Require(!cache.Read(first, 4, 0, 4), "removed stream still readable");
}
#endif
} // namespace

int main() {
    int failures = 0;
    const auto run = [&](const char* name, void (*test)()) {
        try {
            test();
        } catch (const std::exception& error) {
            std::cerr << "FAILED " << name << ": " << error.what() << '\n';
            ++failures;
        }
    };
    run("disc read padding", DiscReadsAllowOnlyFinalBlockPadding);
    run("shared host file", SharedHostFileSharesOneExtent);
    run("replaced registrations", ReplacedRegistrationsTakeNoSpace);
    run("content past the address space", ContentPastTheAddressSpaceStillBoots);
    run("filled space", FilledSpaceLeavesRoomForMinimalExtents);
    run("placed files", PlacedFilesKeepTheirOffsets);
#ifdef _WIN32
    run("stream cache", StreamViewsSurviveEviction);
#endif
    if (failures == 0) std::cout << "dvd contract tests passed\n";
    return failures == 0 ? 0 : 1;
}
