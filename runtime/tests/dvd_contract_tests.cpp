#include "hle/dvd_contract.h"
#include "hle/dvd_stream_cache.h"
#include "runtime_product.h"
#include "../src/hle/storage/dvd_read.h"
#include "../src/hle/storage/es_view.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <set>
#include <sstream>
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

void ReadsLinkedFilesAtPartitionOffsets() {
    struct {
        uint64_t position = 0;
        bool connected = true;
        bool Read(uint64_t offset, std::vector<uint8_t>& bytes) {
            position = offset;
            bytes.at(0) = 42;
            return connected;
        }
    } image;
    std::vector<uint8_t> result;
    DvdReadContract::HostReadFailure failure;
    Require(Dvd::ReadImageRange(image, 0x44000000, 32, 29, 3, result, failure), "end of file");
    Require(image.position == 0x11000001dull && result.size() == 3 && result[0] == 42, "large offset");
    Require(!Dvd::ReadImageRange(image, 1, 32, 29, 4, result, failure) && image.position == 0x11000001dull,
            "read crossed into another file");
    image.connected = false;
    result = {11};
    Require(!Dvd::ReadImageRange(image, 1, 32, 0, 4, result, failure) && result == std::vector<uint8_t>{11},
            "partial reply overwrote destination");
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

void RequiredFilesUseMergedDiscPaths() {
    static constexpr std::string_view required[]{"/ReplacedAssets.szs", "/UIAssets.szs"};
    std::vector<RegisteredFile> files{
        {"pack/Assets/ReplacedAssets.szs", "/Assets/ReplacedAssets.szs", 128},
        {"pack/Assets/UIAssets.szs", "/Assets/UIAssets.szs", 128},
    };
    const auto missing = [&] {
        return Dvd::MissingRequiredFile(DvdFstContract::BuildImage(files), required);
    };
    const RuntimeProduct::Descriptor base{RuntimeProduct::Kind::BaseGame, "base"};
    Require(!Dvd::MissingRequiredFile(DvdFstContract::BuildImage(files), base.requiredDiscFiles),
            "base game required an overlay");
    Require(missing() == "/ReplacedAssets.szs", "unmapped pack folder accepted as a disc overlay");

    files.push_back({"pack/Assets/ReplacedAssets.szs", "/ReplacedAssets.szs", 128});
    Require(missing() == "/UIAssets.szs", "missing default UI archive accepted");
    files.push_back({"override/ui.szs", "/uiassets.szs", 128});
    Require(!missing(), "merged default assets required extra language archives");
    files.push_back({"override/empty.szs", "/UIAssets.szs", 0});
    Require(missing() == "/UIAssets.szs", "empty final override accepted");
}

void ProgramOffsetsUsePublishedFiles() {
    std::vector<RegisteredFile> files{
        {{}, "/second.dol", 4096, 0x44000000},
        {{}, "/bin/second.dol", 4096, 0},
        {"mods/second.dol", "/bin/SECOND.dol", 8192, 0x12345678},
        {"mods/extra.dol", "/bin/extra.dol", 1024, 0},
    };
    DvdFstContract::AssignSyntheticExtents(files, kDiscEnd);
    const auto image = DvdFstContract::BuildImage(files);
    const auto lookup = [&](const std::string& path, std::optional<int32_t> relative = std::nullopt) {
        return Dvd::ResolveFileOffsetWords(image.entries, image.pathToEntry, path, relative);
    };
    Require(lookup("SECOND.dol") == 0x44000000u, "lost a linked file without a leading slash");
    Require(lookup("/Bin/second.DOL") == 0x12345678u, "did not use the published replacement");
    Require(lookup("bin/extra.dol") == files.back().discOffsetWords && files.back().discOffsetWords != 0,
            "lost a synthetic extent");
    const auto local = image.pathToEntry.at("/bin/second.dol");
    Require(lookup("second.dol", local) == 0x12345678u, "ignored the sdk's current directory");
    Require(!lookup("second.dol", -1) && !lookup("second.dol", 999), "failed relative lookup retried at root");
    Require(!lookup("/missing.dol") && !lookup("/bin") && !lookup("/second.dol/"),
            "opened a missing program or directory");
}

void DiscReadsAllowOnlyFinalBlockPadding() {
    Require(Dvd::FitsFileWindow(4, 32, 5), "allowed final sector rounding rejected");
    Require(!Dvd::FitsFileWindow(4, 33, 5), "read exceeded open subfile by a full block");
    Require(!Dvd::FitsFileWindow(6, 0, 5), "empty read beyond subfile accepted");
    Require(!Dvd::FitsFileWindow(0, -1, 5), "negative length accepted");
    Require(Dvd::FitsFileWindow(INT32_MAX - 32, 32, INT32_MAX), "last signed file offset rejected");
    Require(!Dvd::FitsFileWindow(INT32_MAX - 31, 32, INT32_MAX), "padding crossed the signed offset limit");
    Require(!Dvd::FitsFileWindow(INT32_MAX, 1, 0x90000000u), "signed end wrapped inside a large file");
    Require(!Dvd::FitsFileWindow(INT32_MAX, INT32_MAX, INT32_MAX), "signed read overflow accepted");
    using DvdReadContract::FitsDmaRead;
    Require(FitsDmaRead(0, 104, 100), "non-aligned final padding rejected");
    Require(FitsDmaRead(100, 31, 100), "padding-only read rejected");
    Require(!FitsDmaRead(100, 32, 100) && !FitsDmaRead(0, 132, 100), "extra block accepted");
    Require(FitsDmaRead(UINT32_MAX, 31, UINT32_MAX), "padding near 4 GiB wrapped");
    Require(!FitsDmaRead(UINT32_MAX, 32, UINT32_MAX), "excess padding near 4 GiB accepted");
    Require(FitsDmaRead(4, 32, 35), "rounded transfer rejected");
    Require(FitsDmaRead(4, 31, 35), "exact transfer rejected");
    Require(!FitsDmaRead(4, 64, 35), "read crossed into another block");
    Require(!FitsDmaRead(36, 0, 35), "offset beyond end accepted");
    Require(!FitsDmaRead(32, UINT32_MAX, 40), "wrapping read accepted");
    Require(FitsDmaRead(0, UINT32_MAX, UINT32_MAX), "large file rejected");
}

void ReadCompletionsPreserveOrder() {
    std::deque<Dvd::PendingRead> queue;
    Dvd::QueueCompletion(queue, {0, 0x10, 1});
    Dvd::QueueCompletion(queue, {0x100, 0x20, 32, true});
    Dvd::QueueCompletion(queue, {0, 0x10, 2});
    Dvd::QueueCompletion(queue, {0, 0, 1});
    Require(queue.size() == 3 && queue[0].result == 1 && queue[1].file && queue[2].result == 2,
            "low-level completions were dropped or reordered");
    Dvd::QueueCompletion(queue, {0x100, 0x20, 64});
    Require(queue.size() == 3 && queue[1].result == 2 && queue.back().result == 64 && !queue.back().file,
            "reused command block retained an earlier completion");
    Dvd::QueueCompletion(queue, {0x100, 0, 32});
    Require(queue.size() == 2 && !queue[0].block && !queue[1].block,
            "callback-free block reuse disturbed low-level completions");
}

void ReadsAreAnsweredInTime() {
    const std::chrono::steady_clock::time_point start{std::chrono::seconds(1)};
    std::deque<Dvd::PendingRead> queue;
    for (int at : {1, 2, 2}) {
        queue.push_back({0, 0x10, 1});
        queue.back().due = start + std::chrono::milliseconds(at);
    }
    const auto minimum = std::chrono::milliseconds(1);
    Require(Dvd::SoonestAnswer({0x100, 0x10, -1}) == minimum &&
            Dvd::SoonestAnswer({0x100, 0x10, 0x69820}) > std::chrono::milliseconds(7), "large read answered at once");
    const auto success = DvdReadContract::CompletionFor(true);
    const auto error = DvdReadContract::CompletionFor(false);
    Require(Dvd::SoonestAnswer({0, 0x10, success.callbackResult}, 0x80000) ==
            Dvd::SoonestAnswer({0x100, 0x10, 0x80000}), "low-level read timed by interrupt code");
    Require(Dvd::SoonestAnswer({0, 0x10, error.callbackResult}, 0x80000) == minimum,
            "failed low-level read timed as a transfer");
    Dvd::MarkAnsweredReads(queue, start);
    Require(!queue.front().answered, "read answered while it was asked for");
    Dvd::MarkAnsweredReads(queue, start + std::chrono::milliseconds(1));
    Require(queue[0].answered && !queue[1].answered, "later read answered too early");
    Dvd::MarkAnsweredReads(queue, start + std::chrono::milliseconds(2));
    Require(queue[1].answered && queue[2].answered, "due reads held back");
    queue.clear();
    Dvd::PendingRead read{0x100, 0x10, 0};
    read.due = start;
    Dvd::QueueCompletion(queue, read);
    read.due = start + std::chrono::milliseconds(5);
    Dvd::QueueCompletion(queue, read);
    Dvd::MarkAnsweredReads(queue, start);
    Require(queue.size() == 1 && queue.front().answered, "repeated read put off its answer");
    read.result = 32;
    read.due = start + minimum;
    Dvd::QueueCompletion(queue, read);
    Require(!queue.front().answered, "callback replacement joined the current batch");
    Dvd::MarkAnsweredReads(queue, start);
    Require(!queue.front().answered, "new read inherited the old command's deadline");
}

void ReadChunkSizes() {
    Require(Dvd::LastReadChunk(0) == 0 && Dvd::LastReadChunk(31) == 31, "wrong short read size");
    Require(Dvd::LastReadChunk(0x80000) == 0x80000 && Dvd::LastReadChunk(0x100000) == 0x80000,
            "full read chunk lost at boundary");
    Require(Dvd::LastReadChunk(0x100020) == 32, "wrong final read chunk");
}

void DmaFailuresReturnDriveInterrupts() {
    Require(Dvd::CanReadPartition(0x80001000, 31, true), "odd partition length rejected");
    Require(!Dvd::CanReadPartition(0x80001004, 32, true), "unaligned sdk destination accepted");
    Require(!Dvd::CanReadPartition(0x80001000, 32, false), "closed partition read accepted");
    Require(Dvd::CanReadPartition(0, 0, false), "empty read required a drive transfer");
    const auto success = DvdReadContract::CompletionFor(true);
    Require(success.returnValue == 1 && success.callbackResult == 1,
            "successful read did not report transfer complete");
    const auto failure = DvdReadContract::CompletionFor(false);
    Require(failure.returnValue == 1 && failure.callbackResult == 2,
            "accepted drive error reported as submission failure");
    Require(Dvd::DmaResult(0x80001000, 64, 32) == 1, "valid dma rejected");
    Require(Dvd::DmaResult(0x80001000, 31, 32) == 16, "short dma buffer did not time out");
    Require(Dvd::DmaResult(0x80001004, 32, 32) == 128, "unaligned dma address accepted");
    Require(Dvd::DmaResult(0x80001000, 32, 31) == 128, "unaligned dma length accepted");
    Require(Dvd::DmaResult(0, 32, 32) == 128, "missing dma destination accepted");
    Require(Dvd::RawReadAllowed(0x13ff8, 32) && !Dvd::RawReadAllowed(0x13ff9, 32),
            "raw read must stay within the system area");
    Require(!Dvd::RawReadAllowed(UINT32_MAX, 32), "raw read wrapped into system area");
    for (uint32_t probe : {0x460a0000u, 0x7ed40000u}) {
        Require(Dvd::RawReadAllowed(probe, 32) && !Dvd::RawReadAllowed(probe, 64) &&
                !Dvd::RawReadAllowed(probe - 1, 32), "wrong raw drive probe window");
    }
}

void DriveRegisterReads() {
    Dvd::DriveRegisters drive;
    drive.BeginTransfer(32);
    drive.error = 0x052100;
    Require(drive.RequestError() == 0x052100 && drive.immediate == 0x052100 && drive.lastLength == 32,
            "request error lost drive result or transfer length");
    Require(drive.RequestError() == 0 && drive.immediate == 0, "drive error was not consumed");
    drive.error = 0x052000;
    drive.BeginTransfer(64, 0x1234);
    Require(drive.lastLength == 0x1234 && drive.RequestError() == 0, "stale error or wrong partition length");
    drive.BeginTransfer(64, 0);
    Require(drive.lastLength == 0, "zero partition offset was treated as a raw read");
}

void DiscIdPreservesRevisionAndStreamingFlags() {
    Dvd::BootArea boot{};
    boot[7] = 3;
    boot[8] = 1;
    boot[0x60] = boot[0x61] = 1;
    boot[0x420] = 7;
    std::istringstream missing, missingRegion;
    const auto fallback = Dvd::BuildSystemArea(boot, missing, missingRegion);
    Require(fallback[6] == 0 && fallback[7] == 3 && fallback[8] == 1, "boot disc id lost");
    Require(!fallback[0x60] && !fallback[0x61] && !fallback[0x420], "partition metadata leaked into raw header");
    Require(BigEndian::Read32(fallback.data() + 0x4e000) == 0xff && fallback[0x4e01f] == 0x80,
            "missing region data was not marked unknown");
    std::istringstream header("AAAA01\x01\x02");
    std::istringstream region(std::string("\0\0\0\x02", 4));
    const auto id = Dvd::BuildSystemArea(boot, header, region);
    Require(id[6] == 1 && id[7] == 2 && id[8] == 1, "partial outer header lost disc metadata");
    Require(id.size() == 0x50000 && BigEndian::Read32(id.data() + 0x40000) == 1 &&
            BigEndian::Read32(id.data() + 0x40004) == 0x10008 &&
            BigEndian::Read32(id.data() + 0x40020) == 0x14000 &&
            BigEndian::Read32(id.data() + 0x40024) == 0, "wrong data partition table");
    Require(BigEndian::Read32(id.data() + 0x4e000) == 2 && id[0x4e010] == 0x80,
            "partial region record lost region or fallback age ratings");
}

void DiscMetadataViews() {
    std::array<uint8_t, 0x1e4 + 2 * 0x24> tmd{};
    BigEndian::Write32(tmd.data(), 0x10001);
    BigEndian::Write32(tmd.data() + 0x18c, 0x10000);
    BigEndian::Write32(tmd.data() + 0x1d8, 0xdeadbeef);
    BigEndian::Write32(tmd.data() + 0x1dc, 0x00030002);
    BigEndian::Write32(tmd.data() + 0x1e4, 0x11223344);
    BigEndian::Write32(tmd.data() + 0x1e4 + 0x10, 0xdeadbeef);
    BigEndian::Write32(tmd.data() + 0x1e4 + 0x24, 0x55667788);
    const auto view = EsMetadata::TmdView::Parse(tmd.data(), tmd.size());
    Require(view && view->count == 2 && view->Size() == 0x7c, "wrong disc metadata view size");
    Require(view->ContentIdsToWrite(0, 0) == 0 && view->ContentIdsToWrite(1, 4) == 1 &&
            view->ContentIdsToWrite(3, 12) == 2 && !view->ContentIdsToWrite(2, 4) &&
            !view->ContentIdsToWrite(0x40000001, 4), "content id limit or output size ignored");
    const auto bytes = view->Bytes();
    Require(BigEndian::Read32(bytes.data() + 0x0c) == 0x10000 &&
            BigEndian::Read32(bytes.data() + 0x58) == 0x00030002 &&
            BigEndian::Read32(bytes.data() + 0x5c) == 0x11223344 &&
            BigEndian::Read32(bytes.data() + 0x6c) == 0x55667788, "wrong public metadata fields");
    Require(!EsMetadata::TmdView::Parse(tmd.data(), tmd.size() - 1) &&
            !EsMetadata::TmdView::Parse(tmd.data(), 0x1e3) &&
            !EsMetadata::TmdView::Parse(tmd.data(), 0x400000), "invalid metadata length accepted");
    BigEndian::Write32(tmd.data(), 0);
    Require(!EsMetadata::TmdView::Parse(tmd.data(), tmd.size()), "invalid metadata type accepted");

    std::array<uint8_t, 0x2a4> ticket{};
    ticket[0x1bc] = 1;
    ticket[0x1d0] = 42;
    ticket.back() = 99;
    const auto fields = EsMetadata::TicketView(ticket.data());
    Require(fields[0] == 1 && fields[1] == 0 && fields[4] == 42 && fields.back() == 99,
            "ticket view lost version or public fields");
}

void BootFilesUsePartitionAddresses() {
    Dvd::BootArea boot{};
    Require(boot.size() == 0x2440 && Dvd::kBi2Address == 0x440, "wrong boot area layout");
    Require(!Dvd::FstReadOffset(boot, 64, 0, 32), "absent fst mapped at disc start");
    BigEndian::Write32(boot.data() + 0x420, 0x10000);
    BigEndian::Write32(boot.data() + 0x424, 0x40000000);
    Require(Dvd::BootFileOffset(boot, "/sys/apploader.img") == 0x2440 / 4 &&
            Dvd::BootFileOffset(boot, "/sys/main.dol") == 0x10000 &&
            Dvd::BootFileOffset(boot, "/other/main.dol") == 0, "wrong boot file placement");
    Require(Dvd::FstReadOffset(boot, 64, 0x40000000, 64) == 0 &&
            Dvd::FstReadOffset(boot, 64, 0x40000008, 32) == 32, "partial fst read failed");
    Require(!Dvd::FstReadOffset(boot, 64, 0x3fffffff, 32) &&
            !Dvd::FstReadOffset(boot, 64, 0x40000009, 32) &&
            !Dvd::FstReadOffset(boot, 64, UINT32_MAX, 32), "fst range wrapped or crossed boundary");
}

void PartitionReadsSpanDiscContents() {
    Dvd::BootArea boot{};
    boot.back() = 0x7f;
    BigEndian::Write32(boot.data() + 0x424, 0x2500 / 4);
    const std::vector<uint8_t> fst(32, 0x80);
    const std::vector<Dvd::PublishedExtent> extents{
        {0x2440, 0x2460, 1}, {0x2480, 0x2485, 2}, {0x2490, 0x24a0, 3}, {0x2490, 0x24a0, 4},
    };
    std::vector<uint8_t> data;
    const auto read = [&](uint32_t start, uint32_t length) {
        return Dvd::ReadPartitionRange(boot, fst, extents, start / 4, length, data,
            [](int32_t index, uint32_t pos, uint32_t size, uint8_t* dest) {
                if (index == 3) return false; // superseded by the next entry at this offset
                for (uint32_t i = 0; i < size; ++i) dest[i] = static_cast<uint8_t>(index + pos + i);
                return true;
            });
    };
    Require(read(0x2420, 64) && data[31] == 0x7f && data[32] == 1 && data[63] == 32,
            "boot to apploader read lost data");
    Require(read(0x2484, 24) && data[0] == 6 && data[1] == 0 && data[11] == 0 && data[12] == 4,
            "partition padding hid the next file");
    Require(read(0x24e0, 64) && data[31] == 0 && data[32] == 0x80, "gap to fst read lost data");
    Require(!read(0xfffffffcu, 64), "unmapped partition tail accepted");
    Require(!Dvd::ReadPartitionRange(boot, fst, extents, 0x2480 / 4, 32, data,
                [](int32_t index, uint32_t, uint32_t, uint8_t*) { return index != 4; }),
            "second host file failure ignored");
}

void FstNamesStayWithinTheStringTable() {
    constexpr std::string_view names("one\0two\0end", 11);
    Require(Dvd::FstName(names, 0) == "one" && Dvd::FstName(names, 4) == "two",
            "valid fst names missing");
    Require(Dvd::FstName(names, 8).empty(), "unterminated fst name accepted");
    Require(Dvd::FstName(names, 11).empty() && Dvd::FstName(names, 0xffffff).empty(),
            "invalid fst name offset accepted");
}

void WiiReadsUseWordOffsetsAndByteLengths() {
    const std::vector<Dvd::PublishedExtent> extents{
        {0x1000, 0x1100, 1}, {0x4000, 0x4023, 2}, {0x4100, 0x4100, 3},
        {UINT64_C(0x100000000), UINT64_C(0x100000040), 4},
    };
    const auto whole = Dvd::ResolveFileRead(extents, 0x1000, 0, 64);
    Require(whole && whole->entryIndex == 2 && whole->offset == 0 && whole->dataLength == 35,
            "word offset selected the wrong file or read padding from the host");
    const auto partial = Dvd::ResolveFileRead(extents, 0x1001, 4, 32);
    Require(partial && partial->offset == 8 && partial->dataLength == 27,
            "file handle bias and byte offset were not combined");
    constexpr std::string_view data = "0123456789abcdef";
    for (uint32_t offset : {1u, 3u, 4u, 7u}) {
        const auto read = Dvd::ResolveFileRead(extents, 0x1000, offset, 4);
        Require(read && read->commandWords == (offset < 4 ? 0x1000u : 0x1001u) &&
                data.substr(read->offset, read->dataLength) == (offset < 4 ? "0123" : "4567"),
                "word-addressed command and transferred data disagree");
    }
    Require(!Dvd::ResolveFileRead(extents, 0x1000, 35, 32), "alignment hid out-of-bounds padding");
    const auto high = Dvd::ResolveFileRead(extents, 0x40000000, 0, 32);
    Require(high && high->entryIndex == 4, "disc byte offset wrapped at 4 GiB");
    Require(!Dvd::ResolveFileRead(extents, 0x1000, 0, 96), "excess transfer accepted");
    Require(!Dvd::ResolveFileRead(extents, 0x1001, UINT32_MAX, 0), "file offset overflow accepted");
    Require(!Dvd::ResolveFileRead(extents, 0x1009, 0, 4), "gap mapped as file data");
    const auto empty = Dvd::ResolveFileRead(extents, 0x1000, 0, 0);
    Require(empty && empty->dataLength == 0, "zero length expanded to end of file");
    Require(Dvd::ResolveFileRead(extents, 0x1000, 35, 0).has_value(), "zero length at eof rejected");
    Require(Dvd::ResolveFileRead(extents, 0x1040, 0, 0).has_value(), "empty file rejected");
    const auto padding = Dvd::ResolveFileRead(extents, 0x1040, 0, 31);
    Require(padding && !padding->dataLength, "padding-only read attempted host io");
    const auto shortTail = Dvd::ResolveFileRead(extents, 0x1000, 0, 39);
    Require(shortTail && shortTail->dataLength == 35, "non-aligned padded read has wrong host length");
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

void FolderOrderDoesNotMoveFiles() {
    const std::vector<RegisteredFile> listed{
        {"m/b", "/b", 64}, {"m/A", "/A", 32}, {"m/a", "/a", 96}, {"m/c/d", "/c/d", 1}, {"m/C/e", "/C/e", 2},
    };
    std::vector<uint8_t> expected;
    for (size_t turn = 0; turn < listed.size() * 2; ++turn) {
        auto files = listed;
        std::rotate(files.begin(), files.begin() + turn % files.size(), files.end());
        if (turn >= files.size()) std::reverse(files.begin(), files.end());
        files = DvdFstContract::InPathOrder(files);
        Require(files.size() == listed.size(), "sorting lost a file");
        DvdFstContract::AssignSyntheticExtents(files, kDiscEnd);
        const auto bytes = DvdFstContract::BuildImage(files).bytes;
        if (expected.empty()) expected = bytes;
        Require(bytes == expected, "the folder's order reached the game");
    }
}

void OnlyDiscFilesCountAsSystemFiles() {
    const auto root = std::filesystem::temp_directory_path() /
        ("wiicomp-dvd-sys-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root / "sys/apploader.img"); // a folder is no file
    const auto list = [&] {
        std::string names;
        for (const auto& file : Dvd::SystemFiles(root)) names += file.dvdPath + ":" + std::to_string(file.size) + " ";
        return names;
    };
    for (const char* name : {"main.dol", "fst.bin", "boot.bin", "bi2.bin"}) std::ofstream(root / "sys" / name) << name;
    const auto before = list();
    std::ofstream(root / "sys/a note.txt") << "mine";
    std::ofstream(root / "sys/zz.bin") << "mine";
    const auto after = list();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    Require(before == "/sys/bi2.bin:7 /sys/boot.bin:8 /sys/fst.bin:7 /sys/main.dol:8 ", "wrong system files: " + before);
    Require(after == before, "an extra file next to the system files reached the game");
}

// one player has an image, the other a folder that was made from a rebuilt disc
void RoomsShareOneDiscLayout() {
    constexpr uint32_t kFstCapacity = 0x200000;
    Dvd::BootArea imageBoot{}, folderBoot{};
    for (auto* boot : {&imageBoot, &folderBoot}) {
        std::copy_n("RTSP01", 6, boot->begin());
        boot->back() = 7;
    }
    BigEndian::Write32(imageBoot.data() + 0x420, 0x10000);
    BigEndian::Write32(imageBoot.data() + 0x424, 0x20000);
    BigEndian::Write32(imageBoot.data() + 0x428, 0x30);
    BigEndian::Write32(folderBoot.data() + 0x420, 0x55555);
    BigEndian::Write32(folderBoot.data() + 0x424, 0x66666);
    BigEndian::Write32(folderBoot.data() + 0x434, 0x77777);

    // files of an image have no host path, and two of them can have the same size
    std::vector<RegisteredFile> image{
        {{}, "/Race/b.szs", 100, 0x40000}, {{}, "/Race/a.szs", 100, 0x50000}, {{}, "/empty", 0, 0},
        {{}, "/Race/Thumbs.db", 9, 0x60000},
        {"i/apploader.img", "/sys/apploader.img", 0x1001, 0x2440 / 4}, {"i/bi2.bin", "/sys/bi2.bin", 0x2000},
        {"i/boot.bin", "/sys/boot.bin", 0x440}, {"i/fst.bin", "/sys/fst.bin", 500}, {"i/main.dol", "/sys/main.dol", 0x4321, 0x10000},
        {"patched:/Race/a.szs", "/race/A.szs", 200, 0},
    };
    std::vector<RegisteredFile> folder{
        {"f/main.dol", "/sys/main.dol", 0x4321, 0x55555}, {"f/fst.bin", "/sys/fst.bin", 480}, {"f/boot.bin", "/sys/boot.bin", 0x2440},
        {"f/bi2.bin", "/sys/bi2.bin", 0x2000}, {"f/apploader.img", "/sys/apploader.img", 0x1001, 0x2440 / 4},
        {"f/empty", "/empty", 0, 0x123}, {"f/a", "/Race/a.szs", 100, 0x111}, {"f/b", "/Race/b.szs", 100, 0x99999},
        {"f/.DS_Store", "/.DS_Store", 1}, {"f/desktop.ini", "/Race/desktop.ini", 2},
        {"patched:/Race/a.szs", "/race/A.szs", 200, 0x111},
    };
    const auto first = Dvd::ArrangeForRoom(image, imageBoot, kFstCapacity);
    const auto second = Dvd::ArrangeForRoom(folder, folderBoot, kFstCapacity);
    const auto table = DvdFstContract::BuildImage(first);
    Require(table.bytes == DvdFstContract::BuildImage(second).bytes, "two players got different file tables");
    Require(imageBoot == folderBoot && imageBoot.back() == 7 && imageBoot[0] == 'R', "two players got different boot headers");
    for (const char* hidden : {"/sys/boot.bin", "/sys/fst.bin", "/Race/Thumbs.db", "/.DS_Store", "/Race/desktop.ini"})
        Require(!table.pathToEntry.contains(DvdFstContract::NormalizeLookupPath(hidden)), "a room shows a player's own file");

    const auto& dol = Published(table, "/sys/main.dol");
    Require(Published(table, "/race/a.szs").size == 200, "the mod's file did not win");
    Require(Published(table, "/sys/apploader.img").discOffsetWords == 0x2440 / 4 &&
            dol.discOffsetWords == Dvd::BootFileOffset(imageBoot, "/sys/main.dol") &&
            Dvd::FstReadOffset(imageBoot, 64, BigEndian::Read32(imageBoot.data() + 0x424), 64) == 0,
            "the boot header points elsewhere");

    // the table itself lies between the program and the files
    std::vector<std::pair<uint64_t, uint64_t>> ranges{{0, imageBoot.size()}};
    const uint64_t fst = uint64_t{BigEndian::Read32(imageBoot.data() + 0x424)} * 4;
    ranges.emplace_back(fst, fst + kFstCapacity);
    for (const auto& file : first) ranges.emplace_back(Start(file), Start(file) + std::max<uint64_t>(file.size, 1));
    std::sort(ranges.begin(), ranges.end());
    for (size_t i = 1; i < ranges.size(); ++i)
        Require(ranges[i - 1].second <= ranges[i].first && ranges[i].first % 32 == 0, "two parts of the disc overlap");

    // what the room check does compare still shows
    folder[7].size = 101;
    Require(DvdFstContract::BuildImage(Dvd::ArrangeForRoom(folder, folderBoot, kFstCapacity)).bytes != table.bytes,
            "another file size went unnoticed");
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
    run("linked image", ReadsLinkedFilesAtPartitionOffsets);
    run("required disc files", RequiredFilesUseMergedDiscPaths);
    run("program offsets", ProgramOffsetsUsePublishedFiles);
    run("disc read padding", DiscReadsAllowOnlyFinalBlockPadding);
    run("read completion order", ReadCompletionsPreserveOrder);
    run("read completion time", ReadsAreAnsweredInTime);
    run("read chunk sizes", ReadChunkSizes);
    run("dma result", DmaFailuresReturnDriveInterrupts);
    run("drive register reads", DriveRegisterReads);
    run("disc id", DiscIdPreservesRevisionAndStreamingFlags);
    run("disc metadata views", DiscMetadataViews);
    run("boot file placement", BootFilesUsePartitionAddresses);
    run("partition reads", PartitionReadsSpanDiscContents);
    run("fst name bounds", FstNamesStayWithinTheStringTable);
    run("wii disc offsets", WiiReadsUseWordOffsetsAndByteLengths);
    run("shared host file", SharedHostFileSharesOneExtent);
    run("replaced registrations", ReplacedRegistrationsTakeNoSpace);
    run("content past the address space", ContentPastTheAddressSpaceStillBoots);
    run("filled space", FilledSpaceLeavesRoomForMinimalExtents);
    run("placed files", PlacedFilesKeepTheirOffsets);
    run("folder order", FolderOrderDoesNotMoveFiles);
    run("system files", OnlyDiscFilesCountAsSystemFiles);
    run("room layout", RoomsShareOneDiscLayout);
#ifdef _WIN32
    run("stream cache", StreamViewsSurviveEviction);
#endif
    if (failures == 0) std::cout << "dvd contract tests passed\n";
    return failures == 0 ? 0 : 1;
}
