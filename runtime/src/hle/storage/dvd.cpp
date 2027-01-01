#include "dvd.h"
#include "disc_info.h"
#include "game_info.h"
#include "game_hooks.h"
#include "guest_callback_state.h"
#include "guest_function_imports.h"
#include "guest_interrupt_context.h"
#include "hle_stubs.h"
#include "isa/big_endian.h"
#include "dvd_read.h"
#include "disc_reader.h"
#include "hle/dvd_stream_cache.h"
#include "hle/runtime_parse_helpers.h"
#include "memory.h"
#include "netplay_clock.h"
#include "perf_stats.h"

// Defined in hle/gx/gx_objects.cpp. DVD reads are DMA-class writes to guest
// RAM: the game brackets them with DCInvalidateRange (not a flush), so the GX
// layer's caches must be notified explicitly that these bytes changed.
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);
#include "hle/os/guest_interrupt_scope.h"
#include "hle/os/os_interrupt.h"
#include "hle/storage/riivolution.h"
#include "ppc_runtime.h"
#include "recomp_mod_loader.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "runtime_product.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <deque>
#include <vector>
#include <string>
#include <map>
#include <unordered_set>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <mutex>
#include <sstream>
#include <utility>

namespace fs = std::filesystem;

// ============================================================================
// Configuration
// ============================================================================

// The extracted ISO "DATA" folder. We map its "files" subfolder to the DVD
// root "/" and its "sys" subfolder to "/sys/". The root is user-owned input:
// it is never embedded into or copied by the public runtime.
static fs::path g_dvdRoot;
static std::once_flag g_dvdRootOnce;

static uint32_t CurrentDiscGameCode() {
    return RuntimeHle::CurrentGameCode(kGame.Code());
}

// ============================================================================
// DVD Constants & Structures
// ============================================================================

#define DVD_STATE_FATAL_ERROR  -1
#define DVD_STATE_END           0
#define DVD_STATE_BUSY          1
#define DVD_STATE_WAITING       2
#define DVD_STATE_COVER_CLOSED  3
#define DVD_STATE_NO_DISK       4
#define DVD_STATE_COVER_OPEN    5

// Offsets in DVD Command Block (OS standard)
#define DVD_CB_OFFSET_STATE       0x0C
#define DVD_CB_OFFSET_CHUNK       0x1C
#define DVD_CB_OFFSET_TRANSFERRED 0x20
#define DVD_CB_OFFSET_CALLBACK    0x28
#define DVD_FILEINFO_OFFSET_ADDR  0x30
#define DVD_FILEINFO_OFFSET_LEN   0x34
#define DVD_FILEINFO_OFFSET_CALLBACK 0x38

struct DVDFileEntry {
    fs::path hostPath;
    std::string dvdPath;  // Virtual Wii path (e.g., "/Race/Course.szs")
    uint32_t size;
    uint32_t discOffsetWords = 0;
    bool isDirectory = false;
    bool discStream = false;
};

struct FstFileEntry {
    uint64_t start;
    uint64_t end;
    std::string dvdPath;
};

// Global State
static std::vector<DVDFileEntry> g_fileEntries;
static Dvd::DiscReader g_discReader;
#ifdef _WIN32
static DvdReadContract::StreamCache g_streamCache;
#endif
static std::map<std::string, int32_t> g_pathToEntry;
static std::vector<Dvd::PublishedExtent> g_publishedExtents;
static bool g_partitionOpen = true;
static Dvd::DriveRegisters g_drive;
static Dvd::BootArea g_bootHeader{};
static std::vector<uint8_t> g_fstImage;
static std::vector<FstFileEntry> g_fstFiles;
static bool g_fstLoaded = false;
static std::unordered_set<std::string> g_loggedReadErrors;
static constexpr int32_t kDvdFatalError = -1;

// This MEM2 region is reserved at startup for the published FST.
extern "C" uint32_t g_dvdFstReservedBase;
extern "C" uint32_t g_dvdFstReservedSize;

// Copy into guest RAM plus the DMA notification the GX caches need. A fully writable 1 MiB page
// takes its bytes in one memcpy, since Write8 is a plain store there; any other page keeps Write8.
static void CopyToGuestAsDma(uint32_t dest, const uint8_t* data, size_t size) {
    size_t done = 0;
    while (done < size) {
        const uint32_t address = dest + static_cast<uint32_t>(done);
        const size_t pageLeft = MemoryInline::kPageSize - (address & MemoryInline::kPageMask);
        const size_t chunk = std::min(size - done, pageLeft);
        if (const uintptr_t bias = MemoryInline::g_fullWritablePageBias[address >> MemoryInline::kPageShift];
            bias != 0) {
            std::memcpy(reinterpret_cast<uint8_t*>((bias - 1u) + address), data + done, chunk);
        } else {
            for (size_t i = 0; i < chunk; ++i) {
                Memory::Write8(address + static_cast<uint32_t>(i), data[done + i]);
            }
        }
        done += chunk;
    }
    GxNotifyGuestRamDmaWrite(dest, static_cast<uint32_t>(size));
}

template <typename Copy>
static bool ReadHostRange(const DVDFileEntry& entry, uint32_t offset, uint32_t length,
                          DvdReadContract::HostReadFailure& failure, Copy copy) {
    PerfStats::WaitScope wait{PerfStats::WaitSite::DiscRead};
#ifdef _WIN32
    if (entry.discStream && !entry.hostPath.empty()) {
        if (auto view = g_streamCache.Read(entry.hostPath, entry.size, offset, length)) {
            copy(view.get());
            return true;
        }
    }
#endif
    std::vector<uint8_t> bytes;
    const bool ok = entry.hostPath.empty()
        ? Dvd::ReadImageRange(g_discReader, entry.discOffsetWords, entry.size, offset, length, bytes, failure)
        : DvdReadContract::ReadExact(entry.hostPath, offset, length, bytes, failure);
    if (!ok) return false;
    copy(bytes.data());
    return true;
}

// Host path strings only ever leave this module as UTF-8 display text.
static std::string HostPathText(const fs::path& path) {
    return RuntimeConfigFile::PathToUtf8(path);
}

static bool IsDvdDataRoot(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec) && !ec &&
           fs::is_directory(path / "files", ec) && !ec &&
           fs::is_regular_file(path / "sys" / "fst.bin", ec) && !ec;
}

// Single fatal idiom for this module: crash artifacts under `reason`, the same
// text in the popup, a non-zero exit code, and no second generic report from
// the atexit handler.
[[noreturn]] static void FailDvd(const char* reason, const char* category,
                                 const std::string& details) {
    RuntimeCrash::WriteCrashArtifacts(reason, details);
    SetRuntimeExitCode(EXIT_FAILURE);
    ShowRuntimeFatalPopup(category, details);
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
}

[[noreturn]] static void FailDvdRoot(const char* source, const fs::path& path = {}) {
    RT_LOGF(RT_TAG_DVD, "ERROR: %s", source);
    if (!path.empty()) {
        std::fprintf(stderr, ": %s", HostPathText(path).c_str());
    }
    const std::string help = "Set [paths] dvd_root in " + HostPathText(RuntimeConfigFile::ResolveConfigPath()) +
                             " to the game's extracted DATA directory.";
    std::fprintf(stderr, "\n[dvd] %s\n", help.c_str());
    std::string details = source ? source : "The configured DVD root could not be opened.";
    if (!path.empty()) {
        details += "\n\nPath: ";
        details += HostPathText(path);
    }
    details += "\n\n" + help;
    FailDvd("dvd_root", "DVD data is unavailable", details);
}

static const fs::path& GetDvdRoot() {
    std::call_once(g_dvdRootOnce, []() {
        const fs::path path = RuntimeConfigFile::ResolvedDvdRoot();
        if (path.empty()) {
            FailDvdRoot("No DVD root is configured");
        }
        if (!IsDvdDataRoot(path)) {
            FailDvdRoot("Configured DVD root is not an extracted DATA directory", path);
        }
        std::error_code ec;
        const auto bootBin = path / "sys" / "boot.bin";
        if (fs::is_regular_file(bootBin, ec)) {
            std::ifstream file(bootBin, std::ios::binary);
            file.read(reinterpret_cast<char*>(g_bootHeader.data()), Dvd::kBi2Address);
            if (file.gcount() < 6) {
                FailDvdRoot("Configured DVD root has an unreadable or truncated sys/boot.bin", bootBin);
            }
            const std::string id(reinterpret_cast<const char*>(g_bootHeader.data()), 6);
            if (id.compare(0, 4, kGame.id, 4) != 0) {
                FailDvd("dvd_region_mismatch", "DVD game mismatch",
                        std::string("Configured DVD root has disc ID '") + id +
                        "', but this build was compiled for " + kGame.id +
                        ".\nThe extracted game assets must match the compiled executable.");
            }
        }
        // a single partition read can span the header and bi2.
        std::ifstream bi2(path / "sys" / "bi2.bin", std::ios::binary);
        bi2.read(reinterpret_cast<char*>(g_bootHeader.data() + Dvd::kBi2Address),
                 g_bootHeader.size() - Dvd::kBi2Address);
        g_dvdRoot = path;
    });

    return g_dvdRoot;
}

static const std::vector<uint8_t>& DiscSystemArea() {
    static const auto bytes = [] {
        std::ifstream header(GetDvdRoot() / "disc" / "header.bin", std::ios::binary);
        std::ifstream region(GetDvdRoot() / "disc" / "region.bin", std::ios::binary);
        return Dvd::BuildSystemArea(g_bootHeader, header, region);
    }();
    return bytes;
}

static void WriteDiscId(uint32_t address, const uint8_t* header = nullptr) {
    std::array<uint8_t, 0x20> id{};
    std::copy_n(header && header[0] ? header : DiscSystemArea().data(), id.size(), id.begin());
    BigEndian::Write32(id.data(), CurrentDiscGameCode());
    BigEndian::Write16(id.data() + 4, static_cast<uint16_t>(kGame.MakerCode()));
    BigEndian::Write32(id.data() + 0x18, 0x5D1C9EA3);
    CopyToGuestAsDma(address, id.data(), id.size());
}

static void InvokeDvdCallback(uint32_t callbackPtr, int32_t result,
                              std::optional<uint32_t> commandBlock = std::nullopt) {
    if (!callbackPtr || !TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) return;
    GuestInterruptCallbackContext interrupt;
    auto* cpu = interrupt.get();
    cpu->gpr[3] = static_cast<uint32_t>(result);
    if (commandBlock) cpu->gpr[4] = *commandBlock;
    InvokeIndirectCpu(callbackPtr, cpu);
}

static std::deque<Dvd::PendingRead> g_pendingReads;

static bool ReadStillPending(const Dvd::PendingRead& read) {
    if (!read.block) return true;
    uint32_t state, callback;
    return Memory::TryRead32(read.block + DVD_CB_OFFSET_STATE, state) && state == DVD_STATE_WAITING &&
           Memory::TryRead32(read.block + DVD_CB_OFFSET_CALLBACK, callback) && callback == read.callback;
}

static void DiscardCancelledReads() {
    while (!g_pendingReads.empty() && !ReadStillPending(g_pendingReads.front())) g_pendingReads.pop_front();
    if (g_pendingReads.empty()) GuestCallbacks::completionPump = nullptr;
}

// runs like the drive interrupt: masked, and without switching threads under the interrupted code.
static bool RunReadCallbacks() {
    GuestInterruptScope scope;

    bool delivered = false;
    while (!g_pendingReads.empty() && g_pendingReads.front().answered) {
        const Dvd::PendingRead read = g_pendingReads.front();
        if (read.executingBlock && g_gameHooks.deferDiscCompletion) {
            uint32_t block, state;
            if (Memory::TryRead32(GUEST_ADDRESS(DVD::sExecuting), block) && block == read.executingBlock &&
                Memory::TryRead32(block + DVD_CB_OFFSET_STATE, state) && state == DVD_STATE_BUSY &&
                g_gameHooks.deferDiscCompletion(block)) break;
        }
        g_pendingReads.pop_front();
        if (g_pendingReads.empty()) GuestCallbacks::completionPump = nullptr;

        if (!read.block) {
            InvokeDvdCallback(read.callback, read.result);
            delivered = true;
            continue;
        }

        // the sdk's cancel already answered for a block that is no longer waiting.
        if (!ReadStillPending(read)) continue;
        uint32_t callback = read.callback;
        const bool failed = read.result < 0;
        Memory::Write32(read.block + DVD_CB_OFFSET_TRANSFERRED, failed ? 0 : static_cast<uint32_t>(read.result));
        Memory::Write32(read.block + DVD_CB_OFFSET_STATE,
                        static_cast<uint32_t>(failed ? DVD_STATE_FATAL_ERROR : DVD_STATE_END));
        // the sdk's file callback looks up the user function at delivery time.
        if (read.file) callback = Memory::Read32(read.block + DVD_FILEINFO_OFFSET_CALLBACK);
        InvokeDvdCallback(callback, read.result, read.block);
        delivered = true;
    }
    return delivered;
}

static bool DeliverReadCompletions(std::chrono::steady_clock::time_point now) {
    if (g_pendingReads.size() > 1) DiscardCancelledReads();
    Dvd::MarkAnsweredReads(g_pendingReads, now);
    if (g_pendingReads.empty() || !g_pendingReads.front().answered) return false;
    const bool delivered = RunReadCallbacks();
    // a callback may have woken a thread that outranks this one.
    if (delivered) OS_HLE_RescheduleAfterWait();
    return delivered;
}

static bool PumpReadCompletions() {
    if (!OS_HLE_InterruptsEnabled()) return false;
    // nothing is gained by the wait when every thread already sleeps
    const auto now = GuestCallbacks::allAsleep
        ? std::chrono::steady_clock::time_point::max() : Netplay::Clock::Now();
    if (!DeliverReadCompletions(now)) return false;
    GuestCallbacks::allAsleep = false;
    return true;
}

// the data is already there, but the caller may still have to store what its callback uses.
static void FinishAsyncRead(Dvd::PendingRead read, uint32_t dmaLength = 0) {
    if (read.block) {
        Memory::Write32(read.block + DVD_CB_OFFSET_CALLBACK, read.callback);
        if (read.callback) {
            // a waiting block outside any queue is one the sdk can cancel by itself.
            Memory::Write32(read.block + 0x00, 0);
            Memory::Write32(read.block + 0x04, 0);
            Memory::Write32(read.block + DVD_CB_OFFSET_TRANSFERRED, 0);
            Memory::Write32(read.block + DVD_CB_OFFSET_STATE, DVD_STATE_WAITING);
        }
    }
    read.due = Netplay::Clock::Now() + Dvd::SoonestAnswer(read, dmaLength);
    Dvd::QueueCompletion(g_pendingReads, read);
    GuestCallbacks::allAsleep = false;
    GuestCallbacks::completionPump = g_pendingReads.empty() ? nullptr : PumpReadCompletions;
}

static void ReportDvdReadError(const std::string& hostPath,
                               int64_t offset,
                               uint32_t length,
                               const char* reason) {
    const std::string key = hostPath + "\n" + std::to_string(offset);
    if (!g_loggedReadErrors.insert(key).second) {
        return;
    }

    RT_LOGF(RT_TAG_DVD,
                 "ERROR: DVD read failed: host=\"%s\" offset=%lld (0x%llx) "
                 "length=%u: %s\n",
                 hostPath.c_str(),
                 static_cast<long long>(offset),
                 static_cast<unsigned long long>(offset),
                 length,
                 reason ? reason : "unknown read error");
}

static int32_t DvdReadFatal(uint32_t fileInfoPtr,
                            const std::string& hostPath,
                            int64_t offset,
                            uint32_t length,
                            const char* reason) {
    ReportDvdReadError(hostPath, offset, length, reason);
    if (fileInfoPtr && Memory::Contains(fileInfoPtr, DVD_CB_OFFSET_TRANSFERRED + 4)) {
        Memory::TryWrite32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, 0);
        Memory::TryWrite32(fileInfoPtr + DVD_CB_OFFSET_STATE, static_cast<uint32_t>(DVD_STATE_FATAL_ERROR));
    }
    return kDvdFatalError;
}

static void LoadFstIndex() {
    if (g_fstLoaded) {
        return;
    }
    g_fstLoaded = true;

    const fs::path fstPath = GetDvdRoot() / "sys" / "fst.bin";
    std::ifstream fstFile(fstPath, std::ios::binary);
    if (!fstFile.is_open()) {
        return;
    }

    fstFile.seekg(0, std::ios::end);
    const std::streamsize size = fstFile.tellg();
    fstFile.seekg(0, std::ios::beg);
    if (size < 12) {
        return;
    }

    std::vector<uint8_t> data(static_cast<size_t>(size));
    fstFile.read(reinterpret_cast<char*>(data.data()), size);
    if (!fstFile) {
        return;
    }

    const uint32_t entryCount = BigEndian::Read32(&data[8]);
    if (entryCount == 0 || entryCount > data.size() / 12) {
        return;
    }
    const size_t entriesSize = static_cast<size_t>(entryCount) * 12;
    const std::string_view strings(reinterpret_cast<const char*>(data.data() + entriesSize),
                                   data.size() - entriesSize);

    struct DirFrame {
        uint32_t endIndex;
        std::string path;
    };

    std::vector<DirFrame> stack;
    stack.push_back({entryCount, std::string()});

    g_fstFiles.clear();
    g_fstFiles.reserve(entryCount / 2);

    for (uint32_t i = 1; i < entryCount; ++i) {
        while (!stack.empty() && i >= stack.back().endIndex) {
            stack.pop_back();
        }
        if (stack.empty()) {
            break;
        }

        const size_t entryOff = static_cast<size_t>(i) * 12;
        const uint32_t nameWord = BigEndian::Read32(&data[entryOff]);
        const uint8_t type = static_cast<uint8_t>(nameWord >> 24);
        const uint32_t nameOffset = nameWord & 0x00FFFFFFu;
        const auto name = Dvd::FstName(strings, nameOffset);
        if (name.empty()) break;

        if (type != 0) {
            const uint32_t nextIndex = BigEndian::Read32(&data[entryOff + 8]);
            if (nextIndex <= i || nextIndex > stack.back().endIndex) break;
            std::string dirPath = stack.back().path;
            if (!dirPath.empty()) {
                dirPath += "/";
            }
            dirPath += name;
            stack.push_back({nextIndex, dirPath});
            continue;
        }

        const uint32_t fileOffset = BigEndian::Read32(&data[entryOff + 4]);
        const uint32_t fileSize = BigEndian::Read32(&data[entryOff + 8]);

        std::string relPath = stack.back().path;
        if (!relPath.empty()) {
            relPath += "/";
        }
        relPath += name;

        FstFileEntry entry;
        entry.start = static_cast<uint64_t>(fileOffset) * 4;
        entry.end = entry.start + fileSize;
        entry.dvdPath = "/" + relPath;
        g_fstFiles.push_back(std::move(entry));
    }

    std::sort(g_fstFiles.begin(), g_fstFiles.end(),
              [](const FstFileEntry& a, const FstFileEntry& b) { return a.start < b.start; });
}

static const char* ReadFileDma(const Dvd::FileRead& read, uint32_t length, uint32_t dest) {
    if (length == 0) return nullptr;
    if (!dest || !Memory::Contains(dest, length)) {
        return "DVD read destination is outside guest memory";
    }
    DvdReadContract::HostReadFailure failure;
    const auto copy = [&](const uint8_t* data) { CopyToGuestAsDma(dest, data, read.dataLength); };
    if (read.dataLength && !ReadHostRange(g_fileEntries[read.entryIndex], read.offset, read.dataLength, failure, copy)) {
        return DvdReadContract::Describe(failure);
    }
    if (read.dataLength < length) {
        static constexpr uint8_t padding[32]{};
        CopyToGuestAsDma(dest + read.dataLength, padding, length - read.dataLength);
    }
    return nullptr;
}

// Helper: Normalize paths (Windows backslash -> forward slash, lowercase for lookup)
static std::string NormalizePath(const std::string& path) {
    return DvdFstContract::NormalizeLookupPath(path);
}

static void RegisterFileEntry(std::string dvdPath, const fs::path& hostPath, uint32_t size) {
    dvdPath = DvdFstContract::CanonicalizePath(dvdPath);
    const auto key = NormalizePath(dvdPath);

    DVDFileEntry fileEntry;
    fileEntry.hostPath = hostPath;
    fileEntry.dvdPath = dvdPath;
    fileEntry.size = size;
    fileEntry.discOffsetWords = Dvd::BootFileOffset(g_bootHeader, key);

    const int32_t entryNum = static_cast<int32_t>(g_fileEntries.size());
    g_fileEntries.push_back(std::move(fileEntry));
    g_pathToEntry[key] = entryNum;
}

// True when a disc path already has an entry (vanilla disc or an earlier
// overlay registration). Uses the same canonicalization as RegisterFileEntry.
static bool DvdEntryExists(const std::string& dvdPath) {
    return g_pathToEntry.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath))) !=
           g_pathToEntry.end();
}

// Walk `root` and hand every entry to `visit`. Uses the error_code iterator forms so an
// unreadable entry doesn't abort the rest of the overlay. `announceErrors` keeps the
// disc-index scan noisy and the by-name mapping quiet, matching each caller's old behavior.
template <typename Visit>
static void WalkDirectory(const fs::path& root, bool recursive, bool announceErrors, Visit&& visit) {
    std::error_code ec;

    if (!recursive) {
        for (const auto& entry : fs::directory_iterator(
                 root, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) {
                break;
            }
            visit(entry);
        }
        return;
    }

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        if (announceErrors) {
            RT_LOG(RT_TAG_DVD) << "WARNING: cannot enumerate " << HostPathText(root) << ": "
                      << ec.message() << std::endl;
        }
        return;
    }

    const fs::recursive_directory_iterator end;
    while (it != end) {
        const fs::directory_entry entry = *it;

        it.increment(ec);
        if (ec) {
            if (announceErrors) {
                RT_LOG(RT_TAG_DVD) << "WARNING: stopped enumerating " << HostPathText(root) << ": "
                          << ec.message() << std::endl;
                return;
            }
            visit(entry);
            return;
        }

        visit(entry);
    }
}

// Helper: Scan directory and build file index.
// addNewFiles=false is Riivolution's create="false": only files already on
// the disc may be replaced, nothing new is added.
static void ScanDirectory(const fs::path& root, const std::string& virtualPrefix,
                          bool recursive = true, bool addNewFiles = true) {
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return;
    }

    const auto registerEntry = [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) {
            return;
        }

        const std::uintmax_t size = fs::file_size(entry.path(), entryEc);
        if (entryEc) {
            RT_LOG(RT_TAG_DVD) << "WARNING: skipping " << HostPathText(entry.path()) << ": "
                      << entryEc.message() << std::endl;
            return;
        }

        const fs::path relative = fs::relative(entry.path(), root, entryEc);
        if (entryEc) {
            return;
        }

        std::string prefix = virtualPrefix.empty() ? "/" : virtualPrefix;
        if (prefix.back() != '/' && prefix.back() != '\\') {
            prefix += "/";
        }
        std::string dvdPath = prefix + HostPathText(relative);
        if (!addNewFiles && !DvdEntryExists(dvdPath)) {
            return;
        }
        RegisterFileEntry(std::move(dvdPath), entry.path(), static_cast<uint32_t>(size));
    };

    WalkDirectory(root, recursive, /*announceErrors=*/true, registerEntry);
}

// Riivolution <folder> without a disc path: replace disc files that share a
// filename with a file in the external folder (Dolphin's
// FindFilenameNodeInFST behavior, applied across the whole index).
static void ApplyFolderByNameMapping(const RuntimeRiivolution::Mapping& mapping) {
    // Snapshot the current index: matches by filename may only target entries
    // that exist before this mapping, and RegisterFileEntry appends.
    std::map<std::string, std::vector<std::string>> discPathsByName;
    const size_t entryCount = g_fileEntries.size();
    for (size_t i = 0; i < entryCount; ++i) {
        const std::string& dvdPath = g_fileEntries[i].dvdPath;
        const size_t lastSlash = dvdPath.rfind('/');
        std::string name = lastSlash == std::string::npos ? dvdPath : dvdPath.substr(lastSlash + 1);
        RuntimeHle::LowerInPlace(name);
        if (!name.empty()) {
            discPathsByName[name].push_back(dvdPath);
        }
    }

    uint32_t replaced = 0;
    const auto applyEntry = [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) {
            return;
        }
        std::string name = HostPathText(entry.path().filename());
        RuntimeHle::LowerInPlace(name);
        const auto matches = discPathsByName.find(name);
        if (matches == discPathsByName.end()) {
            return;
        }
        const std::uintmax_t size = fs::file_size(entry.path(), entryEc);
        if (entryEc) {
            return;
        }
        for (const std::string& dvdPath : matches->second) {
            RegisterFileEntry(dvdPath, entry.path(), static_cast<uint32_t>(size));
            ++replaced;
        }
    };

    WalkDirectory(mapping.hostPath, mapping.recursive, /*announceErrors=*/false, applyEntry);

    RT_LOG(RT_TAG_DVD) << HostPathText(mapping.hostPath) << ": replaced " << replaced
              << " disc file(s) by filename" << std::endl;
}

static void ScanOverlayRoot(const RuntimeRiivolution::Overlay& overlay) {
    if (!overlay.patches) {
        // Fallback for mod roots that mirror the disc filesystem directly (not a
        // Riivolution pack, which wouldn't map anything useful this way).
        RT_LOG(RT_TAG_DVD) << HostPathText(overlay.root)
                  << ": no Riivolution XML found, treating the root as a disc-shaped overlay"
                  << std::endl;
        ScanDirectory(overlay.root, "/");
        return;
    }

    for (const auto& mapping : overlay.patches->mappings) {
        switch (mapping.kind) {
        case RuntimeRiivolution::Mapping::Kind::File: {
            if (!mapping.create && !DvdEntryExists(mapping.discPath)) {
                break;
            }
            std::error_code ec;
            const std::uintmax_t size = fs::file_size(mapping.hostPath, ec);
            if (!ec) {
                RegisterFileEntry(mapping.discPath, mapping.hostPath, static_cast<uint32_t>(size));
            }
            break;
        }
        case RuntimeRiivolution::Mapping::Kind::Folder:
            ScanDirectory(mapping.hostPath, mapping.discPath, mapping.recursive, mapping.create);
            break;
        case RuntimeRiivolution::Mapping::Kind::FolderByName:
            ApplyFolderByNameMapping(mapping);
            break;
        }
    }
}

[[noreturn]] static void FailRuntimeFst(const std::string& reason) {
    RT_LOGF(RT_TAG_DVD, "ERROR: cannot publish the runtime FST: %s\n", reason.c_str());
    FailDvd("dvd_fst", "DVD file table is unavailable", reason);
}

static void BuildAndPublishRuntimeFst(size_t vanillaEntryCount) {
    // Preserve real disc offsets where a runtime entry replaces a file from the
    // extracted image. Created Riivolution paths have no physical disc extent;
    // they are opened by their shared FST/SDK entry number instead.
    for (const FstFileEntry& fstFile : g_fstFiles) {
        const auto mapped = g_pathToEntry.find(NormalizePath(fstFile.dvdPath));
        if (mapped == g_pathToEntry.end() || mapped->second < 0 ||
            mapped->second >= static_cast<int32_t>(g_fileEntries.size())) {
            continue;
        }
        g_fileEntries[mapped->second].discOffsetWords = static_cast<uint32_t>(fstFile.start / 4u);
    }

    std::vector<DvdFstContract::RegisteredFile> registrations;
    registrations.reserve(g_fileEntries.size());
    for (const DVDFileEntry& entry : g_fileEntries) {
        registrations.push_back({entry.hostPath, entry.dvdPath, entry.size, entry.discOffsetWords});
    }

    uint64_t discEndBytes = g_bootHeader.size();
    for (const FstFileEntry& fstFile : g_fstFiles) {
        discEndBytes = std::max(discEndBytes, fstFile.end);
    }

    DvdFstContract::Image image;
    try {
        // Give runtime-added files synthetic disc ranges so reads can find them.
        if (const size_t minimal = DvdFstContract::AssignSyntheticExtents(registrations, discEndBytes)) {
            RT_LOG(RT_TAG_DVD) << "WARNING: " << minimal
                      << " file(s) do not fit the 16 GiB disc offset range whole; they open and "
                         "read normally, but not through absolute disc offsets"
                      << std::endl;
        }
        image = DvdFstContract::BuildImage(registrations);
    } catch (const std::exception& error) {
        FailRuntimeFst(error.what());
    }

    const auto& product = RuntimeProduct::Active();
    if (const auto missing = Dvd::MissingRequiredFile(image, product.requiredDiscFiles)) {
        FailDvd("dvd_missing_asset", "Required game data is missing",
                "The file " + std::string(*missing) + " is missing or empty.\n\n"
                "Disable any custom file overrides and use the launcher to repair or reinstall " +
                std::string(product.displayName) + ", then try again.");
    }

    std::vector<DVDFileEntry> indexedEntries;
    indexedEntries.reserve(image.entries.size());
    for (const DvdFstContract::IndexedEntry& entry : image.entries) {
        // Keep overlay files replaceable while the game is running.
        const auto key = NormalizePath(entry.dvdPath);
        const bool discStream = !entry.isDirectory && (key.ends_with(".thp") || key.ends_with(".brstm")) &&
                                static_cast<size_t>(g_pathToEntry.at(key)) < vanillaEntryCount;
        indexedEntries.push_back({entry.hostPath, entry.dvdPath, entry.size,
                                  entry.discOffsetWords, entry.isDirectory, discStream});
    }
    g_fileEntries = std::move(indexedEntries);
    g_pathToEntry = std::move(image.pathToEntry);

    g_publishedExtents.clear();
    g_publishedExtents.reserve(g_fileEntries.size());
    for (size_t i = 0; i < g_fileEntries.size(); ++i) {
        const DVDFileEntry& entry = g_fileEntries[i];
        if (entry.isDirectory || entry.discOffsetWords == 0) {
            continue;
        }
        const uint64_t startBytes = static_cast<uint64_t>(entry.discOffsetWords) * 4ull;
        g_publishedExtents.push_back({startBytes, startBytes + entry.size, static_cast<int32_t>(i)});
    }
    std::sort(g_publishedExtents.begin(), g_publishedExtents.end(),
              [](const Dvd::PublishedExtent& a, const Dvd::PublishedExtent& b) {
                  if (a.startBytes != b.startBytes) return a.startBytes < b.startBytes;
                  return a.endBytes < b.endBytes;
              });

    // Use the FST memory reserved before guest code can allocate over it.
    if (g_dvdFstReservedBase == 0 || image.bytes.size() > g_dvdFstReservedSize ||
        !Memory::Contains(g_dvdFstReservedBase, g_dvdFstReservedSize)) {
        std::ostringstream reason;
        reason << "The " << image.bytes.size() << "-byte runtime FST does not fit the "
               << g_dvdFstReservedSize << "-byte guest reservation at 0x" << std::hex
               << g_dvdFstReservedBase << ".";
        FailRuntimeFst(reason.str());
    }

    // the sdk can reload the published fst after reopening the partition.
    const auto fstSize = static_cast<uint32_t>(image.bytes.size());
    BigEndian::Write32(g_bootHeader.data() + 0x428, (fstSize + 3) / 4);
    BigEndian::Write32(g_bootHeader.data() + 0x42c, g_dvdFstReservedSize / 4);
    const uint32_t fstAddress = g_dvdFstReservedBase;
    for (size_t i = 0; i < image.bytes.size(); ++i) {
        Memory::Write8(fstAddress + static_cast<uint32_t>(i), image.bytes[i]);
    }

    Memory::Write32(0x80000038u, fstAddress);
    Memory::Write32(0x8000003Cu, fstSize);

    RT_LOG(RT_TAG_DVD) << "published " << image.entries.size() << " FST entries ("
              << image.bytes.size() << " bytes) at 0x" << std::hex << fstAddress
              << " inside the boot-time MEM2 reservation" << std::dec << std::endl;

    if (const char* dumpPath = std::getenv("MKW_DUMP_FST")) {
        std::ofstream dump(dumpPath, std::ios::binary);
        dump.write(reinterpret_cast<const char*>(image.bytes.data()),
                   static_cast<std::streamsize>(image.bytes.size()));
        RT_LOG(RT_TAG_DVD) << "dumped published FST to " << dumpPath << std::endl;
    }
    // a disc reload must survive the guest clearing or replacing its copy.
    g_fstImage = std::move(image.bytes);
    g_fstImage.resize((fstSize + 31u) & ~31u);
}

extern "C" const char* DVDResolveHostPathForTest(const char* dvdPath)
{
    static thread_local std::string resolved;
    resolved.clear();

    if (!dvdPath || dvdPath[0] == '\0') {
        return nullptr;
    }

    if (!Dvd::EnsureDiscIndex()) return nullptr;
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it == g_pathToEntry.end() ||
        it->second < 0 ||
        it->second >= static_cast<int32_t>(g_fileEntries.size()) ||
        g_fileEntries[it->second].isDirectory) {
        return nullptr;
    }

    if (g_fileEntries[it->second].hostPath.empty()) return nullptr;
    resolved = HostPathText(g_fileEntries[it->second].hostPath);
    return resolved.c_str();
}

// ============================================================================
// High-Level DVD API
// ============================================================================

static void InitDvdWaitingQueues()
{
    const uint32_t kQueueBase = GUEST_ADDRESS(DVD::sWaitingQueue);
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t queue = kQueueBase + (i * 8);
        Memory::TryWrite32(queue + 0, queue);
        Memory::TryWrite32(queue + 4, queue);
    }
}

static void InitDvdCommandState()
{
    // initialize once since a callback can enqueue the next command.
    InitDvdWaitingQueues();
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sPauseFlag), 0);
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sResumeFromHere), 0); // ResumeFromHere
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sPausingFlag), 0); // PausingFlag
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sCancelAllDone), 1); // CancelAllSync complete
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sPrepareResetDone), 1); // PrepareReset complete
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sExecuting), 0); // executing command block
}

static void InitDiscIndex()
{
    InitDvdCommandState();
    WriteDiscId(0x80000000);

    const fs::path& rootPath = GetDvdRoot();
    
    if (fs::exists(rootPath / "disc-image.path")) {
        LoadFstIndex();
        if (g_fstFiles.empty() || !g_discReader.Open(HostPathText(rootPath).c_str())) {
            FailDvd("disc_image", "Cannot read the original game file",
                    "Locate the matching image in WiiWizard or extract the game files in Settings.");
        }
        // an empty host path reads the original extent. overlays still register real files last.
        for (const auto& file : g_fstFiles)
            RegisterFileEntry(file.dvdPath, {}, static_cast<uint32_t>(file.end - file.start));
    } else {
        ScanDirectory(rootPath / "files", "/");
    }

    // Map "<dvd_root>/sys" -> "/sys/" (e.g. main.dol, bi2.bin)
    ScanDirectory(rootPath / "sys", "/sys/");

    const auto& overlays = RuntimeRiivolution::Overlays();
    // RegisterFileEntry lets the last registration win, so apply the roots in
    // reverse discovery order: the explicitly configured root outranks the mod
    // manifest.
    const size_t vanillaEntryCount = g_fileEntries.size();
    for (auto overlay = overlays.rbegin(); overlay != overlays.rend(); ++overlay) {
        ScanOverlayRoot(*overlay);
    }
    RT_LOG(RT_TAG_DVD) << "disc index: " << vanillaEntryCount << " disc file(s), "
              << (g_fileEntries.size() - vanillaEntryCount) << " overlay registration(s) from "
              << overlays.size() << " root(s)" << std::endl;

    // Load FST mapping so real files keep their physical disc extents.
    LoadFstIndex();
    BuildAndPublishRuntimeFst(vanillaEntryCount);
}

// the sdk opens /dev/di before it initializes its filesystem from low memory.
bool Dvd::EnsureDiscIndex()
{
    static std::once_flag once;
    static thread_local bool initializing = false;
    // a recursive open must not wait on itself or read a partial index.
    if (initializing) return false;
    std::call_once(once, [] {
        struct InitScope {
            InitScope() { initializing = true; }
            ~InitScope() { initializing = false; }
        } scope;
        InitDiscIndex();
    });
    return true;
}

std::optional<uint32_t> Dvd::FileOffsetWords(const std::string& path, const CpuContext& ctx)
{
    if (!EnsureDiscIndex()) return std::nullopt;
    std::optional<int32_t> relativeEntry;
    // only the translated filesystem knows the current directory. r3 still holds the guest path.
    const auto convert = GUEST_ADDRESS(DVDConvertPathToEntrynum);
    uint32_t initialized;
    if (!path.empty() && path.front() != '/' && IsGuestSymbolKnown(convert) &&
        Memory::TryRead32(GUEST_ADDRESS(DVD::sInitialized), initialized) && initialized) {
        CpuContext lookup = ctx;
        if (TryDispatchResolvedCpuTarget(TranslatedFunctionRegistry::FindByAddressPtr(convert), &lookup))
            relativeEntry = static_cast<int32_t>(lookup.gpr[3]);
    }
    return ResolveFileOffsetWords(g_fileEntries, g_pathToEntry, path, relativeEntry);
}

// FST-only DVD functions run translated so mods can override them safely.

static void WriteReadCommand(uint32_t block, uint32_t offsetWords, uint32_t length, uint32_t buffer) {
    // only a retry of the same pending command can keep its deadline
    if (!g_pendingReads.empty()) {
        std::erase_if(g_pendingReads, [&](const Dvd::PendingRead& read) {
            return read.block == block && (!ReadStillPending(read) || Memory::Read32(block + 0x10) != offsetWords ||
                                           Memory::Read32(block + 0x18) != buffer);
        });
        if (g_pendingReads.empty()) GuestCallbacks::completionPump = nullptr;
    }
    Memory::Write32(block + 0x08, 1); // read
    Memory::Write32(block + 0x10, offsetWords);
    Memory::Write32(block + 0x14, length);
    Memory::Write32(block + 0x18, buffer);
}

static void CompleteRead(uint32_t block, uint32_t words, uint32_t length) {
    // the sdk splits reads into 512 kib transfers and leaves the final chunk in the block.
    if (length) {
        const auto chunk = Dvd::LastReadChunk(length);
        Memory::Write32(block + DVD_CB_OFFSET_CHUNK, chunk);
        g_drive.BeginTransfer(chunk, words + (length - chunk) / 4);
    }
    Memory::Write32(block + DVD_CB_OFFSET_TRANSFERRED, length);
    Memory::Write32(block + DVD_CB_OFFSET_STATE, DVD_STATE_END);
}

static int32_t ReadOpenFile(uint32_t fileInfoPtr, uint32_t bufferPtr, int32_t length, int32_t offset)
{
    if (!fileInfoPtr || !Memory::Contains(fileInfoPtr, DVD_FILEINFO_OFFSET_LEN + 4)) {
        return DvdReadFatal(fileInfoPtr, "<invalid DVD file info>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info is outside guest memory");
    }

    const auto startWords = Memory::Read32(fileInfoPtr + DVD_FILEINFO_OFFSET_ADDR);
    const auto fileLength = Memory::Read32(fileInfoPtr + DVD_FILEINFO_OFFSET_LEN);
    if (!Dvd::FitsFileWindow(offset, length, fileLength)) {
        return DvdReadFatal(fileInfoPtr, "<invalid DVD read>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD read is outside the open file");
    }
    const auto uLength = static_cast<uint32_t>(length);
    if (!uLength) {
        const auto words = startWords + static_cast<uint32_t>(offset) / 4;
        WriteReadCommand(fileInfoPtr, words, 0, bufferPtr);
        CompleteRead(fileInfoPtr, words, 0);
        return 0;
    }
    if (!Dvd::CanReadPartition(bufferPtr, uLength, g_partitionOpen)) {
        return DvdReadFatal(fileInfoPtr, "<invalid DVD read>", offset, uLength,
                            g_partitionOpen ? "invalid DVD read destination" : "DVD partition is closed");
    }
    if (!Dvd::EnsureDiscIndex()) {
        return DvdReadFatal(fileInfoPtr, "<unmapped DVD range>", offset, uLength, "DVD index is not ready");
    }
    const auto read = Dvd::ResolveFileRead(g_publishedExtents, startWords, static_cast<uint32_t>(offset), uLength);
    if (!read) {
        return DvdReadFatal(fileInfoPtr, "<unmapped DVD range>", offset, uLength,
                            "DVD read is outside the indexed file");
    }
    WriteReadCommand(fileInfoPtr, read->commandWords, uLength, bufferPtr);
    if (const char* error = ReadFileDma(*read, uLength, bufferPtr)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(g_fileEntries[read->entryIndex].hostPath),
                            read->offset, uLength, error);
    }

    CompleteRead(fileInfoPtr, read->commandWords, uLength);

    return static_cast<int32_t>(uLength);
}

extern "C" int32_t DVDReadPrio_HLE(uint32_t fileInfoPtr, uint32_t bufferPtr, int32_t length, int32_t offset, int32_t prio)
{
    (void)prio;
    // the sdk sleeps here, so earlier reads finish and call back first even if the caller masked interrupts.
    if (!g_pendingReads.empty()) DeliverReadCompletions(std::chrono::steady_clock::time_point::max());
    return ReadOpenFile(fileInfoPtr, bufferPtr, length, offset);
}
PPC_NATIVE_OVERRIDE(DVDReadPrio, DVDReadPrio_HLE, int32_t, (uint32_t f, uint32_t b, int32_t l, int32_t o, int32_t p), (f, b, l, o, p));

// DVDReadAsyncPrio (internal)
// HLE: read right away, call back once the caller can be interrupted.
extern "C" int32_t DVD__ReadAsyncPrio_HLE(uint32_t fileInfoPtr,
                                                   uint32_t bufferPtr,
                                                   int32_t length,
                                                   int32_t offset,
                                                   uint32_t callbackPtr,
                                                   int32_t prio)
{
    (void)prio;
    if (!fileInfoPtr || !Memory::Contains(fileInfoPtr, 0x3c)) return 0;
    Memory::Write32(fileInfoPtr + DVD_FILEINFO_OFFSET_CALLBACK, callbackPtr);
    const int32_t bytesRead = ReadOpenFile(fileInfoPtr, bufferPtr, length, offset);

    FinishAsyncRead({fileInfoPtr, callbackPtr, bytesRead, true});
    return 1;
}
PPC_NATIVE_OVERRIDE(DVDReadAsyncPrio, DVD__ReadAsyncPrio_HLE, int32_t,
         (uint32_t f, uint32_t b, int32_t l, int32_t o, uint32_t cb, int32_t p),
         (f, b, l, o, cb, p));

static bool ReadDisc(uint32_t buffer, uint32_t length, uint32_t offset, bool raw);
extern "C" int32_t DVD__ReadAbsAsyncPrio_HLE(uint32_t cmdBlockPtr,
                                                      uint32_t bufferPtr,
                                                      int32_t length,
                                                      int32_t offset,
                                                      uint32_t callbackPtr,
                                                      int32_t prio)
{
    (void)prio;
    if (!cmdBlockPtr || !Memory::Contains(cmdBlockPtr, 0x30)) return 0;
    const auto words = static_cast<uint32_t>(offset);
    const auto size = length > 0 ? static_cast<uint32_t>(length) : 0u;
    WriteReadCommand(cmdBlockPtr, words, size, bufferPtr);
    int32_t bytesRead = length;
    if (length < 0 || !Dvd::CanReadPartition(bufferPtr, size, g_partitionOpen) ||
        !ReadDisc(bufferPtr, size, words, false)) {
        bytesRead = DvdReadFatal(cmdBlockPtr, "<absolute DVD read>", words, size,
                                 "absolute DVD read failed");
    } else {
        CompleteRead(cmdBlockPtr, words, size);
    }

    FinishAsyncRead({cmdBlockPtr, callbackPtr, bytesRead});
    return 1;
}

extern "C" void DVDReadAbsAsyncPrio_HLE(CpuContext* ctx) {
    if (g_gameHooks.deferDiscCompletion) {
        // the translated drive status and cancellation code share the sdk's executing block
        GUEST_NEXT(DVDReadAbsAsyncPrio)(ctx);
        return;
    }
    const auto& r = ctx->gpr;
    ctx->gpr[3] = DVD__ReadAbsAsyncPrio_HLE(r[3], r[4], r[5], r[6], r[7], r[8]);
}
REGISTER_NATIVE_WRAPPER_AS(DVDReadAbsAsyncPrio, DVDReadAbsAsyncPrio_HLE);

// a movie player starts its next read when the drive has nothing to do (Black Ops)
extern "C" void DVDGetDriveStatus_HLE(CpuContext* ctx) {
    GUEST_NEXT(DVDGetDriveStatus)(ctx);
    if (ctx->gpr[3] != DVD_STATE_END || g_pendingReads.empty()) return;
    DiscardCancelledReads();
    if (!g_pendingReads.empty()) ctx->gpr[3] = DVD_STATE_BUSY;
}
REGISTER_NATIVE_WRAPPER_AS(DVDGetDriveStatus, DVDGetDriveStatus_HLE);


// ============================================================================
// Low-Level / Core DVD (The "Magic" Handlers)
// ============================================================================

static int32_t StartDma(uint32_t address, uint32_t capacity, uint32_t length) {
    const auto status = Dvd::DmaResult(address, capacity, length);
    if (status != DvdReadContract::kInterruptTransferComplete) return status;
    if (length && !Memory::Contains(address, length)) return Dvd::kBadArgument;
    g_drive.BeginTransfer(length);
    return status;
}

static void WriteDriveInfo(uint32_t address) {
    std::array<uint8_t, 0x20> info{};
    BigEndian::Write32(info.data(), 2);
    BigEndian::Write32(info.data() + 4, 0x20060526);
    BigEndian::Write32(info.data() + 8, 0x41000000);
    CopyToGuestAsDma(address, info.data(), info.size());
}

extern "C" int32_t DVDLowInquiry_HLE(uint32_t driveInfoPtr, uint32_t callback)
{
    const auto status = StartDma(driveInfoPtr, 0x20, 0x20);
    if (status == DvdReadContract::kInterruptTransferComplete) WriteDriveInfo(driveInfoPtr);
    FinishAsyncRead({0, callback, status}, 0x20);
    return 1;
}
PPC_NATIVE_OVERRIDE(DVDLowInquiry, DVDLowInquiry_HLE, int32_t, (uint32_t b, uint32_t c), (b, c));

// DVDLowReadDiskID
extern "C" int32_t DVDLowReadDiskID_HLE(uint32_t diskIdPtr, uint32_t callback) {
    const auto status = StartDma(diskIdPtr, 0x20, 0x20);
    if (status == DvdReadContract::kInterruptTransferComplete) WriteDiscId(diskIdPtr);
    FinishAsyncRead({0, callback, status}, 0x20);
    return 1;
}
PPC_NATIVE_OVERRIDE(DVDLowReadDiskID, DVDLowReadDiskID_HLE, int32_t, (uint32_t p, uint32_t c), (p, c));

// Host files need no head positioning.
extern "C" int32_t DVDLowSeek_HLE(uint32_t offset, uint32_t callback) {
    (void)offset;
    g_drive.error = 0;
    FinishAsyncRead({0, callback, DvdReadContract::kInterruptTransferComplete});
    return 1;
}
PPC_NATIVE_OVERRIDE(DVDLowSeek, DVDLowSeek_HLE, int32_t, (uint32_t o, uint32_t c), (o, c));

static bool ReadDisc(uint32_t buffer, uint32_t length, uint32_t offset, bool raw) {
    if (length == 0) return true;
    if (!buffer || !Memory::Contains(buffer, length)) return false;
    if (!raw && !g_partitionOpen) return false;

    if (!Dvd::EnsureDiscIndex()) return false;
    const uint64_t bytes = uint64_t{offset} * 4;
    if (raw || bytes + length <= g_bootHeader.size()) {
        if (raw && bytes + length > DiscSystemArea().size()) return false;
        const auto* header = raw ? DiscSystemArea().data() : g_bootHeader.data();
        CopyToGuestAsDma(buffer, header + bytes, length);
        if (!offset && length >= 0x20) WriteDiscId(buffer, header);
        return true;
    }

    const auto read = Dvd::ResolveFileRead(g_publishedExtents, offset, 0, length);
    // an expanded fst can overlap an original file's absolute address.
    const auto fstOffset = Dvd::FstReadOffset(g_bootHeader, g_fstImage.size(), offset, length);
    if (fstOffset && (*fstOffset == 0 || !read)) {
        CopyToGuestAsDma(buffer, g_fstImage.data() + *fstOffset, length);
        return true;
    }

    if (read && read->dataLength == length) {
        if (const char* error = ReadFileDma(*read, length, buffer)) {
            ReportDvdReadError(HostPathText(g_fileEntries[read->entryIndex].hostPath), read->offset, length, error);
            return false;
        }
        return true;
    }

    std::vector<uint8_t> staged;
    const auto readPart = [](int32_t index, uint32_t pos, uint32_t size, uint8_t* dest) {
        DvdReadContract::HostReadFailure failure;
        const auto& entry = g_fileEntries[index];
        const auto copy = [&](const uint8_t* data) { std::memcpy(dest, data, size); };
        if (!ReadHostRange(entry, pos, size, failure, copy)) {
            ReportDvdReadError(HostPathText(entry.hostPath), pos, size, DvdReadContract::Describe(failure));
            return false;
        }
        return true;
    };
    if (!Dvd::ReadPartitionRange(g_bootHeader, g_fstImage, g_publishedExtents, offset, length, staged, readPart)) {
        return false;
    }
    CopyToGuestAsDma(buffer, staged.data(), staged.size());
    if (!offset && length >= 0x20) WriteDiscId(buffer, g_bootHeader.data());
    return true;
}

static DvdReadContract::LowReadCompletion ReadCommand(uint32_t buffer, uint32_t capacity,
                                                       uint32_t length, uint32_t offset, bool raw) {
    if (raw) {
        if (!Dvd::RawReadAllowed(offset, length)) return {1, Dvd::kSecurityError};
        const auto status = StartDma(buffer, capacity, length);
        if (status != DvdReadContract::kInterruptTransferComplete) return {1, status};
    } else if (!g_partitionOpen || capacity < length ||
               (length && (!buffer || !Memory::Contains(buffer, length)))) {
        return {1, Dvd::kSecurityError};
    } else {
        g_drive.BeginTransfer(length, offset);
    }
    const bool success = ReadDisc(buffer, length, offset, raw);
    if (!success) g_drive.error = 0x052100;
    return DvdReadContract::CompletionFor(success);
}

static int32_t LowRead(uint32_t buffer, uint32_t length, uint32_t offset, uint32_t callback, bool raw) {
    const auto completion = ReadCommand(buffer, length, length, offset, raw);
    uint32_t block = 0;
    if (!raw && length && g_gameHooks.deferDiscCompletion) {
        Memory::TryRead32(GUEST_ADDRESS(DVD::sExecuting), block);
    }
    FinishAsyncRead({0, callback, completion.callbackResult, false, block}, length);
    return completion.returnValue;
}

extern "C" int32_t DVDLowRead_HLE(uint32_t buffer, uint32_t length, uint32_t offset, uint32_t callback) {
    if (buffer & 31u) return 0;
    return LowRead(buffer, length, offset, callback, false);
}
PPC_NATIVE_OVERRIDE(DVDLowRead, DVDLowRead_HLE, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

extern "C" int32_t DVDLowUnencryptedRead_HLE(uint32_t b, uint32_t l, uint32_t o, uint32_t c) {
    return LowRead(b, l, o, c, true);
}
PPC_NATIVE_OVERRIDE(DVDLowUnencryptedRead, DVDLowUnencryptedRead_HLE, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

namespace Dvd {

using DvdReadContract::kInterruptTransferComplete;
using DvdReadContract::kInterruptDriveError;
using RuntimeHle::IoVector;

static int32_t DriveError(uint32_t error) {
    g_drive.error = error;
    return kInterruptDriveError;
}

static int32_t UnknownCommand(uint32_t cmd, int32_t result) {
    static std::unordered_set<uint32_t> logged;
    if (logged.insert(cmd).second) {
        RT_LOGF(RT_TAG_DVD, "unsupported /dev/di command 0x%x\n", cmd);
    }
    return result;
}

static bool HasBytes(IoVector buffer, size_t count) {
    return buffer.address && buffer.size >= count && Memory::Contains(buffer.address, count);
}

int32_t Ioctl(uint32_t cmd, uint32_t input, uint32_t inputSize, uint32_t output, uint32_t outputSize) {
    if (inputSize != 0x20 || !HasBytes({input, inputSize}, 0x20)) return kSecurityError;
    const IoVector out{output, outputSize};
    switch (cmd) {
    case 0x12:
    case 0x70:
        if (const auto status = StartDma(output, outputSize, 0x20); status != kInterruptTransferComplete) return status;
        if (cmd == 0x12) WriteDriveInfo(output);
        else WriteDiscId(output);
        break;
    case 0x71: // read
    case 0x8d: { // unencrypted read
        const uint32_t length = Memory::Read32(input + 4);
        const uint32_t offset = Memory::Read32(input + 8);
        return ReadCommand(output, outputSize, length, offset, cmd == 0x8d).callbackResult;
    }
    case 0x79: // wait for cover close
        return kCoverClosed;
    case 0x7f: // invalid spinup command
        return kBadArgument;
    case 0x83: // last transfer length
    case 0x84: // immediate buffer
        if (!HasBytes(out, 4)) return kSecurityError;
        Memory::Write32(output, cmd == 0x83 ? g_drive.lastLength : g_drive.immediate);
        break;
    case 0x88: // cover status
        if (!HasBytes(out, 4)) return kSecurityError;
        Memory::Write32(output, 2);
        break;
    case 0x7a: // cover register
    case 0x95: // status
    case 0x96: // control
        if (!HasBytes(out, 4)) return kSecurityError;
        Memory::Write32(output, 0);
        break;
    case 0xe0: // request error
    case 0xe3: // stop motor
    case 0xe4: // audio buffer config
        if (!HasBytes(out, 4)) return kSecurityError;
        if (cmd == 0xe0) g_drive.RequestError();
        else g_drive.error = 0;
        Memory::Write32(output, g_drive.immediate);
        break;
    case 0x7e: // notify reset
    case 0x8a: // reset
        g_drive.error = 0;
        [[fallthrough]];
    case 0x8c: // close partition
        g_partitionOpen = false;
        break;
    case 0x85: // mask cover interrupt
    case 0x86: // clear cover interrupt
    case 0x87: // unmask status interrupts
    case 0x89: // unmask cover interrupt
        break;
    case 0xab: // seek
    case 0xdd: // set maximum rotation
        g_drive.error = 0;
        break;
    case 0xa4: // report key is unsupported on a game disc
        if (const auto status = StartDma(output, outputSize, 0x20); status != kInterruptTransferComplete) return status;
        return DriveError(0x052000);
    case 0xda: { // burst cutting area
        if (const auto status = StartDma(output, outputSize, 0x40); status != kInterruptTransferComplete) return status;
        std::array<uint8_t, 0x40> bca{};
        std::ifstream file(GetDvdRoot() / "disc" / "bca.bin", std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(bca.data()), bca.size())) {
            bca.fill(0);
            bca[0x33] = 1;
        }
        CopyToGuestAsDma(output, bca.data(), bca.size());
        break;
    }
    default:
        return UnknownCommand(cmd, kSecurityError);
    }
    return kInterruptTransferComplete;
}

static int32_t PartitionParameters(uint32_t cmd, const std::array<IoVector, 10>& vec) {
    const auto tmd = DiscInfo::Tmd();
    const auto ticket = DiscInfo::Ticket();
    const auto certPath = GetDvdRoot() / "cert.bin";
    std::error_code ec;
    const auto certSize = fs::file_size(certPath, ec);
    if (ec || certSize > UINT32_MAX || tmd.empty() || ticket.empty()) return DriveError(0x031100);

    if (cmd == 0x92) {
        if (!HasBytes(vec[1], 4) || !HasBytes(vec[2], 4)) return kBadArgument;
        Memory::Write32(vec[1].address, static_cast<uint32_t>(tmd.size()));
        Memory::Write32(vec[2].address, static_cast<uint32_t>(certSize));
        return kInterruptTransferComplete;
    }

    if (!HasBytes(vec[1], 4) || !HasBytes(vec[2], 4) ||
        Memory::Read32(vec[1].address) < tmd.size() || Memory::Read32(vec[2].address) < certSize ||
        !HasBytes(vec[3], ticket.size()) || !HasBytes(vec[4], 4) || !HasBytes(vec[5], tmd.size()) ||
        !HasBytes(vec[6], 4) || !HasBytes(vec[7], certSize) || !HasBytes(vec[8], 4) ||
        !HasBytes(vec[9], 0x18000)) return kBadArgument;

    DvdReadContract::HostReadFailure failure;
    std::vector<uint8_t> certs, hashes;
    if (!DvdReadContract::ReadExact(certPath, 0, static_cast<uint32_t>(certSize), certs, failure) ||
        !DvdReadContract::ReadExact(GetDvdRoot() / "h3.bin", 0, 0x18000, hashes, failure)) {
        return DriveError(0x031100);
    }
    CopyToGuestAsDma(vec[3].address, ticket.data(), ticket.size());
    Memory::Write32(vec[4].address, static_cast<uint32_t>(tmd.size()));
    CopyToGuestAsDma(vec[5].address, tmd.data(), tmd.size());
    Memory::Write32(vec[6].address, static_cast<uint32_t>(certs.size()));
    CopyToGuestAsDma(vec[7].address, certs.data(), certs.size());
    Memory::Write32(vec[8].address, 0x20000 / 4);
    CopyToGuestAsDma(vec[9].address, hashes.data(), hashes.size());
    return kInterruptTransferComplete;
}

int32_t Ioctlv(uint32_t cmd, uint32_t numIn, uint32_t numOut, uint32_t vectors) {
    switch (cmd) {
    case 0x8b: // open partition
        if (numIn != 3 || numOut != 2) return kBadArgument;
        break;
    case 0x94: // open with tmd and ticket view
        if (numIn != 4 || numOut != 1) return kBadArgument;
        break;
    case 0x92: // partition buffer sizes
        if (numIn != 1 || numOut != 2) return kBadArgument;
        break;
    case 0x90: // partition parameters
        if (numIn != 3 || numOut != 7) return kBadArgument;
        break;
    default:
        return UnknownCommand(cmd, kBadArgument);
    }

    if (!vectors || !Memory::Contains(vectors, (numIn + numOut) * 8)) return kBadArgument;
    std::array<IoVector, 10> vec{};
    for (uint32_t i = 0; i < numIn + numOut; ++i) {
        vec[i] = RuntimeHle::ReadIoVector(vectors, i);
    }
    if (vec[0].size != 0x20 || !HasBytes(vec[0], 0x20)) return kBadArgument;
    if (cmd == 0x92 || cmd == 0x90) return PartitionParameters(cmd, vec);

    if (!HasBytes(vec[4], 4)) return kBadArgument;
    for (uint32_t i = 1; i < numIn; ++i) {
        if (vec[i].size && !HasBytes(vec[i], vec[i].size)) return kBadArgument;
    }
    if (cmd == 0x8b) {
        const auto tmd = DiscInfo::Tmd();
        if (tmd.empty()) return DriveError(0x031100);
        if (!HasBytes(vec[3], tmd.size())) return kBadArgument;
        CopyToGuestAsDma(vec[3].address, tmd.data(), tmd.size());
    }
    g_partitionOpen = true;
    Memory::Write32(vec[4].address, 0);
    return kInterruptTransferComplete;
}

}

// ============================================================================
// Other Necessary Stubs
// ============================================================================

extern "C" int32_t DVDCheckDevice_HLE() { return 1; } // Ready
PPC_NATIVE_OVERRIDE(__DVDCheckDevice, DVDCheckDevice_HLE, int32_t, (), ());

extern "C" int32_t DVDLowClearCoverInterrupt_HLE(uint32_t cb) {
    FinishAsyncRead({0, cb, DvdReadContract::kInterruptTransferComplete});
    return 1;
}
PPC_NATIVE_OVERRIDE(DVDLowClearCoverInterrupt, DVDLowClearCoverInterrupt_HLE, int32_t, (uint32_t cb), (cb));

