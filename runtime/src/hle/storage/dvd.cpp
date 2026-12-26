#include "dvd.h"
#include "disc_info.h"
#include "game_info.h"
#include "hle_stubs.h"
#include "isa/big_endian.h"
#include "hle/dvd_contract.h"
#include "hle/dvd_stream_cache.h"
#include "hle/runtime_parse_helpers.h"
#include "memory.h"

// Defined in hle/gx/gx_objects.cpp. DVD reads are DMA-class writes to guest
// RAM: the game brackets them with DCInvalidateRange (not a flush), so the GX
// layer's caches must be notified explicitly that these bytes changed.
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);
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
#define DVD_CB_OFFSET_TRANSFERRED 0x20
#define DVD_FILEINFO_OFFSET_ADDR  0x30
#define DVD_FILEINFO_OFFSET_LEN   0x34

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
    uint32_t size;
    std::string dvdPath;
    fs::path hostPath;
};

// Global State
static std::vector<DVDFileEntry> g_fileEntries;
static std::map<std::string, int32_t> g_pathToEntry;
// Maps each published file's disc range back to its runtime entry.
struct PublishedExtent {
    uint64_t startBytes = 0;
    uint64_t endBytes = 0;
    int32_t entryIndex = -1;
};
static std::vector<PublishedExtent> g_publishedExtents;
static bool g_dvdInitialized = false;
static bool g_partitionOpen = true;
static std::array<uint8_t, 0x440> g_bootHeader{};
static uint32_t g_fstSize = 0;
static std::vector<FstFileEntry> g_fstFiles;
static bool g_fstLoaded = false;
static std::unordered_set<std::string> g_loggedReadErrors;
static constexpr int32_t kDvdFatalError = -3;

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

static bool ReadToGuest(const DVDFileEntry& entry, uint32_t offset, uint32_t length,
                        uint32_t dest, DvdReadContract::HostReadFailure& failure) {
#ifdef _WIN32
    if (entry.discStream) {
        static DvdReadContract::StreamCache cache;
        if (auto view = cache.Read(entry.hostPath, entry.size, offset, length)) {
            CopyToGuestAsDma(dest, view.get(), length);
            return true;
        }
    }
#endif
    std::vector<uint8_t> bytes;
    if (!DvdReadContract::ReadExact(entry.hostPath, offset, length, bytes, failure)) {
        return false;
    }
    CopyToGuestAsDma(dest, bytes.data(), length);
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
    std::fprintf(stderr,
                 "\n[dvd] Set [paths] dvd_root in Config.toml "
                 "to the game's extracted DATA directory.\n");
    std::string details = source ? source : "The configured DVD root could not be opened.";
    if (!path.empty()) {
        details += "\n\nPath: ";
        details += HostPathText(path);
    }
    details += "\n\nSet [paths] dvd_root in Config.toml to the game's extracted "
               "DATA directory.";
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
            char id[7] = {};
            if (!file.read(id, 6)) {
                FailDvdRoot("Configured DVD root has an unreadable or truncated sys/boot.bin", bootBin);
            }
            if (std::string_view(id, 4) != std::string_view(kGame.id, 4)) {
                FailDvd("dvd_region_mismatch", "DVD game mismatch",
                        std::string("Configured DVD root has disc ID '") + id +
                        "', but this build was compiled for " + kGame.id +
                        ".\nThe extracted game assets must match the compiled executable.");
            }
        }
        g_dvdRoot = path;
    });

    return g_dvdRoot;
}

static std::string NormalizePath(const std::string& path);
static fs::path ResolveDvdMappedHostPath(const std::string& dvdPath, const fs::path& fallbackHostPath);

static void InvokeDvdCallback(uint32_t callbackPtr, int32_t result, uint32_t fileInfoPtr) {
    if (callbackPtr == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = static_cast<uint32_t>(result);
    cpu.gpr[4] = fileInfoPtr;
    InvokeIndirectCpu(callbackPtr, &cpu);
}

// Same shape as InvokeDvdCallback minus the command block: the DVDLow callbacks
// take only a result, so r4 is deliberately left untouched here.
static void InvokeDvdLowCallback(uint32_t callbackPtr, int32_t result) {
    if (callbackPtr == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = static_cast<uint32_t>(result);
    InvokeIndirectCpu(callbackPtr, &cpu);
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
    try {
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE,
                        static_cast<uint32_t>(DVD_STATE_FATAL_ERROR));
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, 0);
    } catch (const Memory::AccessViolation&) {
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
    if (entryCount == 0 || entryCount > 0x10000) {
        return;
    }

    const size_t entriesSize = static_cast<size_t>(entryCount) * 12;
    if (entriesSize >= data.size()) {
        return;
    }

    const size_t stringBase = entriesSize;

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
        if (stringBase + nameOffset >= data.size()) {
            break;
        }

        const char* namePtr = reinterpret_cast<const char*>(&data[stringBase + nameOffset]);
        std::string name(namePtr);

        if (type != 0) {
            const uint32_t nextIndex = BigEndian::Read32(&data[entryOff + 8]);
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
        entry.size = fileSize;
        entry.dvdPath = "/" + relPath;
        const fs::path baseHostPath = GetDvdRoot() / "files" / fs::path(relPath);
        entry.hostPath = ResolveDvdMappedHostPath(entry.dvdPath, baseHostPath);
        g_fstFiles.push_back(std::move(entry));
    }

    std::sort(g_fstFiles.begin(), g_fstFiles.end(),
              [](const FstFileEntry& a, const FstFileEntry& b) { return a.start < b.start; });

}

static const PublishedExtent* FindPublishedExtentForByteOffset(uint64_t offset) {
    if (g_publishedExtents.empty()) {
        return nullptr;
    }

    auto it = std::upper_bound(
        g_publishedExtents.begin(), g_publishedExtents.end(), offset,
        [](uint64_t value, const PublishedExtent& extent) { return value < extent.startBytes; });
    if (it == g_publishedExtents.begin()) {
        return nullptr;
    }
    --it;
    if (offset >= it->startBytes && offset < it->endBytes) {
        return &(*it);
    }
    return nullptr;
}

struct AbsReadResult {
    const DVDFileEntry* entry = nullptr;
    uint32_t fileOffset = 0;
    uint32_t readLength = 0;
};

enum class DiscOffset { BytesOrWords, Words };

static bool ResolveAbsRead(uint32_t offset, uint32_t length, AbsReadResult& out,
                           DiscOffset unit = DiscOffset::BytesOrWords) {
    Dvd::EnsureDiscIndex();
    uint64_t effectiveOffset = unit == DiscOffset::Words ? uint64_t{offset} * 4 : offset;
    const PublishedExtent* extent = FindPublishedExtentForByteOffset(effectiveOffset);
    if (!extent && unit == DiscOffset::BytesOrWords) {
        effectiveOffset = uint64_t{offset} * 4;
        extent = FindPublishedExtentForByteOffset(effectiveOffset);
    }

    if (!extent) {
        return false;
    }

    const DVDFileEntry& entry = g_fileEntries[extent->entryIndex];
    const uint32_t fileOffset = static_cast<uint32_t>(effectiveOffset - extent->startBytes);
    uint32_t readLength = length;
    if (readLength == 0 || readLength > entry.size - fileOffset) {
        readLength = entry.size - fileOffset;
    }

    out.entry = &entry;
    out.fileOffset = fileOffset;
    out.readLength = readLength;
    return true;
}

// Helper: Normalize paths (Windows backslash -> forward slash, lowercase for lookup)
static std::string NormalizePath(const std::string& path) {
    return DvdFstContract::NormalizeLookupPath(path);
}

static void RegisterFileEntry(std::string dvdPath, const fs::path& hostPath, uint32_t size) {
    dvdPath = DvdFstContract::CanonicalizePath(dvdPath);

    DVDFileEntry fileEntry;
    fileEntry.hostPath = hostPath;
    fileEntry.dvdPath = dvdPath;
    fileEntry.size = size;

    const int32_t entryNum = static_cast<int32_t>(g_fileEntries.size());
    g_fileEntries.push_back(std::move(fileEntry));
    g_pathToEntry[NormalizePath(dvdPath)] = entryNum;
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

static fs::path ResolveDvdMappedHostPath(const std::string& dvdPath, const fs::path& fallbackHostPath) {
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it != g_pathToEntry.end() && it->second >= 0 &&
        it->second < static_cast<int32_t>(g_fileEntries.size())) {
        return g_fileEntries[it->second].hostPath;
    }

    for (const auto& overlay : RuntimeRiivolution::Overlays()) {
        const fs::path candidate = overlay.root / fs::path(normalized.substr(1));
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }

    return fallbackHostPath;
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

    uint64_t discEndBytes = 0;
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
        // Give empty files a one-byte range so their handles still resolve.
        const uint64_t endBytes = startBytes + std::max<uint32_t>(entry.size, 1u);
        g_publishedExtents.push_back({startBytes, endBytes, static_cast<int32_t>(i)});
    }
    std::sort(g_publishedExtents.begin(), g_publishedExtents.end(),
              [](const PublishedExtent& a, const PublishedExtent& b) {
                  return a.startBytes < b.startBytes;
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
    std::ifstream boot(GetDvdRoot() / "sys" / "boot.bin", std::ios::binary);
    boot.read(reinterpret_cast<char*>(g_bootHeader.data()), g_bootHeader.size());
    g_fstSize = static_cast<uint32_t>(image.bytes.size());
    BigEndian::Write32(g_bootHeader.data() + 0x428, (g_fstSize + 3) / 4);
    BigEndian::Write32(g_bootHeader.data() + 0x42c, g_dvdFstReservedSize / 4);
    const uint32_t fstAddress = g_dvdFstReservedBase;
    for (size_t i = 0; i < image.bytes.size(); ++i) {
        Memory::Write8(fstAddress + static_cast<uint32_t>(i), image.bytes[i]);
    }

    Memory::Write32(0x80000038u, fstAddress);
    Memory::Write32(0x8000003Cu, g_fstSize);

    RT_LOG(RT_TAG_DVD) << "published " << image.entries.size() << " FST entries ("
              << image.bytes.size() << " bytes) at 0x" << std::hex << fstAddress
              << " inside the boot-time MEM2 reservation" << std::dec << std::endl;

    if (const char* dumpPath = std::getenv("MKW_DUMP_FST")) {
        std::ofstream dump(dumpPath, std::ios::binary);
        dump.write(reinterpret_cast<const char*>(image.bytes.data()),
                   static_cast<std::streamsize>(image.bytes.size()));
        RT_LOG(RT_TAG_DVD) << "dumped published FST to " << dumpPath << std::endl;
    }
}

extern "C" const char* DVDResolveHostPathForTest(const char* dvdPath)
{
    static std::string resolved;
    resolved.clear();

    if (!dvdPath || dvdPath[0] == '\0') {
        return nullptr;
    }

    Dvd::EnsureDiscIndex();
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it == g_pathToEntry.end() ||
        it->second < 0 ||
        it->second >= static_cast<int32_t>(g_fileEntries.size()) ||
        g_fileEntries[it->second].isDirectory) {
        return nullptr;
    }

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

static void CompleteDvdCancelState()
{
    InitDvdWaitingQueues();

    // These are the SDK DVD globals used by DVDCancelAll/__DVDPrepareReset.
    // The actual drive work is HLE'd, so complete pending cancel/reset waits.
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sPauseFlag), 0); // Canceling
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sResumeFromHere), 0); // ResumeFromHere
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sPausingFlag), 0); // PausingFlag
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sCancelAllDone), 1); // CancelAllSync complete
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sPrepareResetDone), 1); // PrepareReset complete
    Memory::TryWrite32(GUEST_ADDRESS(DVD::sExecuting), 0); // executing command block
}

// the sdk opens /dev/di before it initializes its filesystem from low memory.
void Dvd::EnsureDiscIndex()
{
    static bool initializing = false;
    if (g_dvdInitialized || initializing) return;
    initializing = true;

    CompleteDvdCancelState();
    uint32_t diskHeader = 0x80000000;
    Memory::Write32(diskHeader + 0x00, CurrentDiscGameCode());
    Memory::Write16(diskHeader + 0x04, static_cast<uint16_t>(kGame.MakerCode()));
    Memory::Write8(diskHeader + 0x06, 0x01);        // Disk #1

    const fs::path& rootPath = GetDvdRoot();
    
    // Map "<dvd_root>/files" -> "/"
    ScanDirectory(rootPath / "files", "/");

    // Map "<dvd_root>/sys" -> "/sys/" (e.g. main.dol, bi2.bin)
    ScanDirectory(rootPath / "sys", "/sys/");

    const auto& overlays = RuntimeRiivolution::Overlays();
    if (overlays.empty() && RuntimeProduct::IsRetroRewind()) {
        RT_LOG(RT_TAG_DVD) << "WARNING: no Retro Rewind overlay root was found. "
                     "File replacements (menu archives, karts, drivers, courses) will not apply "
                     "and the game will look and play like the unmodded disc. Set "
                     "[paths] retro_rewind_root in Config.toml "
                     "with the RetroRewind6 folder."
                  << std::endl;
    }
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

    g_dvdInitialized = true;
    initializing = false;
}

// FST-only DVD functions run translated so mods can override them safely.

// DVDReadPrio
extern "C" int32_t DVDReadPrio_HLE(uint32_t fileInfoPtr, uint32_t bufferPtr, int32_t length, int32_t offset, int32_t prio)
{
    (void)prio;

    uint32_t startWords = 0;
    try {
        startWords = Memory::Read32(fileInfoPtr + DVD_FILEINFO_OFFSET_ADDR);
    } catch (const Memory::AccessViolation&) {
        return DvdReadFatal(fileInfoPtr, "<invalid DVD file info>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info is outside guest memory");
    }

    // Treat startAddr as an FST offset, including offsets inside a file.
    const uint64_t startBytes = static_cast<uint64_t>(startWords) * 4ull;
    const PublishedExtent* extent = FindPublishedExtentForByteOffset(startBytes);
    if (!extent) {
        return DvdReadFatal(fileInfoPtr, "<unresolved DVD file handle>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info does not reference a published FST extent");
    }

    const DVDFileEntry& entry = g_fileEntries[extent->entryIndex];

    if (offset < 0 || length < 0) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "negative DVD read offset or length");
    }

    const uint64_t extentBias = startBytes - extent->startBytes;
    const uint64_t requestedOffset = extentBias + static_cast<uint32_t>(offset);
    uint32_t uLength = (uint32_t)length;

    if (requestedOffset >= entry.size) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            "read offset is outside the indexed DVD file");
    }
    const uint32_t uOffset = static_cast<uint32_t>(requestedOffset);

    if (uLength > entry.size - uOffset) {
        uLength = entry.size - uOffset;
    }

    if (uLength != 0 && !Memory::Contains(bufferPtr, uLength)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            "DVD read destination is outside guest memory");
    }

    DvdReadContract::HostReadFailure failure;
    if (!ReadToGuest(entry, uOffset, uLength, bufferPtr, failure)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            DvdReadContract::Describe(failure));
    }

    Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, uLength);
    Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
    CompleteDvdCancelState();

    return static_cast<int32_t>(uLength);
}
PPC_NATIVE_OVERRIDE(DVDReadPrio, DVDReadPrio_HLE, int32_t, (uint32_t f, uint32_t b, int32_t l, int32_t o, int32_t p), (f, b, l, o, p));

// DVDReadAsyncPrio (internal)
// HLE: perform synchronous read and invoke callback immediately.
extern "C" int32_t DVD__ReadAsyncPrio_HLE(uint32_t fileInfoPtr,
                                                   uint32_t bufferPtr,
                                                   int32_t length,
                                                   int32_t offset,
                                                   uint32_t callbackPtr,
                                                   int32_t prio)
{
    const int32_t bytesRead = DVDReadPrio_HLE(fileInfoPtr, bufferPtr, length, offset, prio);

    InvokeDvdCallback(callbackPtr, bytesRead, fileInfoPtr);
    CompleteDvdCancelState();
    return bytesRead >= 0 ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(DVD::ReadAsyncPrio, DVD__ReadAsyncPrio_HLE, int32_t,
         (uint32_t f, uint32_t b, int32_t l, int32_t o, uint32_t cb, int32_t p),
         (f, b, l, o, cb, p));

// DVDReadAbsAsyncPrio (internal)
// HLE: resolve the absolute disc offset to a host file and read it.
extern "C" int32_t DVD__ReadAbsAsyncPrio_HLE(uint32_t cmdBlockPtr,
                                                      uint32_t bufferPtr,
                                                      int32_t length,
                                                      int32_t offset,
                                                      uint32_t callbackPtr,
                                                      int32_t prio)
{
    (void)prio;
    int32_t bytesRead = -1;
    {
        AbsReadResult readInfo;
        const uint32_t requestedLength = length > 0 ? static_cast<uint32_t>(length) : 0;
        const uint32_t absoluteOffset = static_cast<uint32_t>(offset);
        if (length < 0) {
            bytesRead = DvdReadFatal(cmdBlockPtr, "<unmapped DVD offset>", absoluteOffset, 0,
                                     "negative absolute DVD read length");
        } else if (!ResolveAbsRead(absoluteOffset, requestedLength, readInfo)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, "<unmapped DVD offset>", absoluteOffset,
                                     requestedLength,
                                     "absolute DVD read offset is not mapped to a host file");
        } else if (requestedLength != 0 && readInfo.readLength != requestedLength) {
            bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                     readInfo.fileOffset, requestedLength,
                                     "requested range extends beyond the indexed DVD file");
        } else if (requestedLength != 0 && !Memory::Contains(bufferPtr, requestedLength)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                     readInfo.fileOffset, requestedLength,
                                     "DVD read destination is outside guest memory");
        } else {
            DvdReadContract::HostReadFailure failure;
            if (!ReadToGuest(*readInfo.entry, readInfo.fileOffset, readInfo.readLength, bufferPtr, failure)) {
                bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                         readInfo.fileOffset, readInfo.readLength,
                                         DvdReadContract::Describe(failure));
            } else {
                bytesRead = static_cast<int32_t>(readInfo.readLength);
            }
        }

        if (bytesRead >= 0) {
            try {
                Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
                Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_TRANSFERRED,
                                static_cast<uint32_t>(bytesRead));
            } catch (const Memory::AccessViolation&) {
            }
        }
    }

    InvokeDvdCallback(callbackPtr, bytesRead, cmdBlockPtr);
    CompleteDvdCancelState();
    return bytesRead >= 0 ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(DVD::ReadAbsAsyncPrio, DVD__ReadAbsAsyncPrio_HLE, int32_t,
         (uint32_t cb, uint32_t b, int32_t l, int32_t o, uint32_t cbfn, int32_t p),
         (cb, b, l, o, cbfn, p));


// ============================================================================
// Low-Level / Core DVD (The "Magic" Handlers)
// ============================================================================

static void WriteDriveInfo(uint32_t address) {
    std::array<uint8_t, 0x20> info{};
    BigEndian::Write32(info.data(), 2);
    BigEndian::Write32(info.data() + 4, 0x20060526);
    BigEndian::Write32(info.data() + 8, 0x41000000);
    CopyToGuestAsDma(address, info.data(), info.size());
}

static void WriteDiscId(uint32_t address) {
    std::array<uint8_t, 0x20> id{};
    BigEndian::Write32(id.data(), CurrentDiscGameCode());
    BigEndian::Write16(id.data() + 4, static_cast<uint16_t>(kGame.MakerCode()));
    id[6] = 1;
    BigEndian::Write32(id.data() + 0x18, 0x5D1C9EA3);
    CopyToGuestAsDma(address, id.data(), id.size());
}

extern "C" int32_t DVDLowInquiry_HLE(uint32_t driveInfoPtr, uint32_t callback)
{
    if (driveInfoPtr && Memory::Contains(driveInfoPtr, 0x20)) {
        WriteDriveInfo(driveInfoPtr);
    }
    InvokeDvdLowCallback(callback, DvdReadContract::kInterruptTransferComplete);
    CompleteDvdCancelState();
    return 1;
}
PPC_NATIVE_OVERRIDE(DVD::LowInquiry, DVDLowInquiry_HLE, int32_t, (uint32_t b, uint32_t c), (b, c));

// DVDLowReadDiskID
extern "C" int32_t DVDLowReadDiskID_HLE(uint32_t diskIdPtr, uint32_t callback) {
    if (diskIdPtr && Memory::Contains(diskIdPtr, 0x20)) {
        WriteDiscId(diskIdPtr);
    }
    InvokeDvdLowCallback(callback, DvdReadContract::kInterruptTransferComplete);
    CompleteDvdCancelState();
    return 1; // Success
}
PPC_NATIVE_OVERRIDE(DVD::LowReadDiskID, DVDLowReadDiskID_HLE, int32_t, (uint32_t p, uint32_t c), (p, c));

// Host files need no head positioning.
extern "C" int32_t DVDLowSeek_HLE(uint32_t offset, uint32_t callback) {
    (void)offset;
    InvokeDvdLowCallback(callback, DvdReadContract::kInterruptTransferComplete);
    CompleteDvdCancelState();
    return 1;
}
PPC_NATIVE_OVERRIDE(DVD::LowSeek, DVDLowSeek_HLE, int32_t, (uint32_t o, uint32_t c), (o, c));

static uint32_t g_driveError = 0;

static bool ReadDisc(uint32_t buffer, uint32_t length, uint32_t offset, bool raw, DiscOffset unit) {
    if (length == 0) return true;
    if (!buffer || !Memory::Contains(buffer, length)) return false;
    if (!raw && !g_partitionOpen) return false;

    Dvd::EnsureDiscIndex();
    const uint64_t bytes = uint64_t{offset} * 4;
    if (bytes + length <= g_bootHeader.size()) {
        CopyToGuestAsDma(buffer, g_bootHeader.data() + bytes, length);
        if (!offset && length >= 0x20) WriteDiscId(buffer);
        return true;
    }

    // an extracted data directory represents a single game partition.
    if (raw && (offset == 0x10000 || offset == 0x10008) && length == 0x20) {
        std::array<uint8_t, 0x20> table{};
        if (offset == 0x10000) {
            BigEndian::Write32(table.data(), 1);
            BigEndian::Write32(table.data() + 4, 0x10008);
        } else {
            BigEndian::Write32(table.data(), 0x50000 / 4);
        }
        CopyToGuestAsDma(buffer, table.data(), table.size());
        return true;
    }
    if (raw && offset == 0x13800 && length == 0x20) {
        DVDFileEntry region{GetDvdRoot() / "disc" / "region.bin", {}, 0x20};
        DvdReadContract::HostReadFailure failure;
        return ReadToGuest(region, 0, length, buffer, failure);
    }
    if (!raw && offset != 0 && offset == BigEndian::Read32(g_bootHeader.data() + 0x424) &&
        length <= g_dvdFstReservedSize && DvdReadContract::FitsDmaRead(0, length, g_fstSize)) {
        std::memmove(Memory::GetPointer(buffer, length), Memory::GetPointer(g_dvdFstReservedBase, length), length);
        GxNotifyGuestRamDmaWrite(buffer, length);
        return true;
    }

    AbsReadResult readInfo;
    if (!ResolveAbsRead(offset, length, readInfo, unit)) {
        ReportDvdReadError("<unmapped DVD offset>", offset, length,
                           "absolute DVD read offset is not mapped to a host file");
        return false;
    }
    if (!DvdReadContract::FitsDmaRead(readInfo.fileOffset, length, readInfo.entry->size)) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset, length,
                           "requested range extends beyond the indexed DVD file");
        return false;
    }

    DvdReadContract::HostReadFailure failure;
    if (!ReadToGuest(*readInfo.entry, readInfo.fileOffset, readInfo.readLength, buffer, failure)) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset,
                           readInfo.readLength, DvdReadContract::Describe(failure));
        return false;
    }
    if (readInfo.readLength < length) {
        static constexpr uint8_t padding[32]{};
        CopyToGuestAsDma(buffer + readInfo.readLength, padding, length - readInfo.readLength);
    }
    return true;
}

static int32_t LowRead(uint32_t buffer, uint32_t length, uint32_t offset, uint32_t callback, bool raw) {
    const bool success = ReadDisc(buffer, length, offset, raw, DiscOffset::BytesOrWords);
    if (!success) g_driveError = 0x052100;
    const auto completion = DvdReadContract::CompletionFor(success);
    InvokeDvdLowCallback(callback, completion.callbackResult);
    CompleteDvdCancelState();
    return completion.returnValue;
}

extern "C" int32_t DVDLowRead_HLE(uint32_t buffer, uint32_t length, uint32_t offset, uint32_t callback) {
    return LowRead(buffer, length, offset, callback, false);
}
PPC_NATIVE_OVERRIDE(DVD::LowRead, DVDLowRead_HLE, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

// UnencryptedRead has the same completion and failure contract as DVDLowRead.
extern "C" int32_t DVDLowUnencryptedRead_HLE(uint32_t b, uint32_t l, uint32_t o, uint32_t c) {
    return LowRead(b, l, o, c, true);
}
PPC_NATIVE_OVERRIDE(DVD::LowUnencryptedRead, DVDLowUnencryptedRead_HLE, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

namespace Dvd {

using DvdReadContract::kInterruptTransferComplete;
using DvdReadContract::kInterruptDriveError;
using RuntimeHle::IoVector;

static int32_t DriveError(uint32_t error) {
    g_driveError = error;
    return kInterruptDriveError;
}

static int32_t UnknownCommand(uint32_t cmd) {
    static std::unordered_set<uint32_t> logged;
    if (logged.insert(cmd).second) {
        RT_LOGF(RT_TAG_DVD, "unsupported /dev/di command 0x%x\n", cmd);
    }
    return DriveError(0x052000);
}

static bool HasBytes(IoVector buffer, size_t count) {
    return buffer.address && buffer.size >= count && Memory::Contains(buffer.address, count);
}

int32_t Ioctl(uint32_t cmd, uint32_t input, uint32_t inputSize, uint32_t output, uint32_t outputSize) {
    const IoVector out{output, outputSize};
    switch (cmd) {
    case 0x12:
        if (!HasBytes(out, 0x20)) return -4;
        WriteDriveInfo(output);
        break;
    case 0x70:
        if (!HasBytes(out, 0x20)) return -4;
        WriteDiscId(output);
        break;
    case 0x71: // read
    case 0x8d: { // unencrypted read
        if (!HasBytes({input, inputSize}, 0x20)) return -4;
        const uint32_t length = Memory::Read32(input + 4);
        const uint32_t offset = Memory::Read32(input + 8);
        if (length && !HasBytes(out, length)) return -4;
        if (!ReadDisc(output, length, offset, cmd == 0x8d, DiscOffset::Words)) {
            return DriveError(0x052100);
        }
        break;
    }
    case 0x7a: // cover closed
    case 0x95: // status
    case 0x96: // control
    case 0xe0: // request error
    case 0xe3: // stop motor
    case 0xe4: // audio buffer config
        if (!HasBytes(out, 4)) return -4;
        Memory::Write32(output, cmd == 0xe0 ? std::exchange(g_driveError, 0u) : 0);
        break;
    case 0x8a: // reset
        g_driveError = 0;
        break;
    case 0x8c: // close partition
        g_partitionOpen = false;
        break;
    case 0x86: // clear cover interrupt
    case 0xab: // seek
    case 0xdd: // set maximum rotation
        break;
    case 0xa4: // report key is unsupported on a game disc
        return DriveError(0x053100);
    case 0xda: { // burst cutting area
        if (!HasBytes(out, 0x40)) return -4;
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
        return UnknownCommand(cmd);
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
        if (!HasBytes(vec[1], 4) || !HasBytes(vec[2], 4)) return -4;
        Memory::Write32(vec[1].address, static_cast<uint32_t>(tmd.size()));
        Memory::Write32(vec[2].address, static_cast<uint32_t>(certSize));
        return kInterruptTransferComplete;
    }

    if (!HasBytes(vec[1], 4) || !HasBytes(vec[2], 4) ||
        Memory::Read32(vec[1].address) < tmd.size() || Memory::Read32(vec[2].address) < certSize ||
        !HasBytes(vec[3], ticket.size()) || !HasBytes(vec[4], 4) || !HasBytes(vec[5], tmd.size()) ||
        !HasBytes(vec[6], 4) || !HasBytes(vec[7], certSize) || !HasBytes(vec[8], 4) ||
        !HasBytes(vec[9], 0x18000)) return -4;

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
        if (numIn != 3 || numOut != 2) return -4;
        break;
    case 0x94: // open with tmd and ticket view
        if (numIn != 4 || numOut != 1) return -4;
        break;
    case 0x92: // partition buffer sizes
        if (numIn != 1 || numOut != 2) return -4;
        break;
    case 0x90: // partition parameters
        if (numIn != 3 || numOut != 7) return -4;
        break;
    default:
        return UnknownCommand(cmd);
    }

    if (!vectors || !Memory::Contains(vectors, (numIn + numOut) * 8)) return -4;
    std::array<IoVector, 10> vec{};
    for (uint32_t i = 0; i < numIn + numOut; ++i) {
        vec[i] = RuntimeHle::ReadIoVector(vectors, i);
    }
    if (!HasBytes(vec[0], 0x20)) return -4;
    if (cmd == 0x92 || cmd == 0x90) return PartitionParameters(cmd, vec);

    if (!HasBytes(vec[4], 4)) return -4;
    for (uint32_t i = 1; i < numIn; ++i) {
        if (vec[i].size && !HasBytes(vec[i], vec[i].size)) return -4;
    }
    if (cmd == 0x8b) {
        const auto tmd = DiscInfo::Tmd();
        if (tmd.empty()) return DriveError(0x031100);
        if (!HasBytes(vec[3], tmd.size())) return -4;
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
    InvokeDvdLowCallback(cb, DvdReadContract::kInterruptTransferComplete);
    return 1;
}
PPC_NATIVE_OVERRIDE(DVD::LowClearCoverInterrupt, DVDLowClearCoverInterrupt_HLE, int32_t, (uint32_t cb), (cb));

