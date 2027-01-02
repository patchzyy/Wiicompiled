// NAND/ISFS HLE: redirects Wii NAND paths (e.g. /title/00010004/524d4350/data/rksys.dat) to
// <nand_root>\title\00010004\524d4350\data\rksys.dat on the host.

#include "nand_internal.h"

#include "disc_info.h"
#include "isa/big_endian.h"
#include "hle/storage/riivolution.h"
#include "nand_guest_path.h"
#include "platform/host_platform.h"
#include "runtime_log.h"
#include "u8_archive.h"

// ============================================================================
// Configuration
// ============================================================================

// Base path for the host Wii NAND directory (resolved at runtime).
static std::filesystem::path g_dolphinWiiBase;
static std::once_flag g_dolphinWiiBaseOnce;

// ============================================================================
// Logging
// ============================================================================

static void EmitNandLog(const char* func, const char* fmt, va_list args) {
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, args);
    RT_LOGF(RT_TAG_NAND, "%s: %s\n", func, buf);
}

void LogNandError(const char* func, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    EmitNandLog(func, fmt, args);
    va_end(args);
}

void LogNandWarning(const char* func, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    EmitNandLog(func, fmt, args);
    va_end(args);
}

// ============================================================================
// File Descriptor Management
// ============================================================================

NandFile::Table g_fileHandles;
std::mutex g_fdMutex;

int32_t OpenFd(const std::filesystem::path& path, int32_t mode, NandFile::OpenKind kind) {
    const bool temporary = RuntimeConfigFile::NetplayRequested() && NandFile::Includes(GetNandBasePath(), path);
    std::lock_guard<std::mutex> lock(g_fdMutex);
    return g_fileHandles.Open(path, mode, kind,
                              temporary ? NandCommit::Storage::Temporary : NandCommit::Storage::Persistent);
}

FileHandle* GetHandle(int32_t fd) {
    return g_fileHandles.Get(fd);
}

// ============================================================================
// Path Translation
// ============================================================================

std::string NandDataDir(uint64_t titleId) {
    char path[64];
    std::snprintf(path, sizeof(path), "/title/%08x/%08x/data",
                  static_cast<uint32_t>(titleId >> 32), static_cast<uint32_t>(titleId));
    return path;
}

std::string CurrentNandDataDir() {
    return NandDataDir(DiscInfo::TitleId());
}

std::string NandWorkingDirectory() {
    // the sdk can change directories in translated code between host calls.
    const uint32_t address = GUEST_ADDRESS(NAND::sCurrentDir);
    constexpr size_t capacity = 64;
    if (IsGuestSymbolKnown(address) && Memory::Contains(address, capacity)) {
        const auto* path = reinterpret_cast<const char*>(Memory::GetPointer(address, capacity));
        const auto cwd = RuntimeNandGuestPath::WorkingDirectory({path, capacity});
        if (!cwd.empty()) return std::string(cwd);
    }
    return CurrentNandDataDir();
}

const std::filesystem::path& GetNandBasePath() {
    std::call_once(g_dolphinWiiBaseOnce, []() {
        g_dolphinWiiBase = RuntimeNandPath::DiscoverNandRootPath();
    });

    return g_dolphinWiiBase;
}

std::string HostPathText(const std::filesystem::path& path) {
    return RuntimeConfigFile::PathToUtf8(path);
}

bool NandRemove(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::remove(path, ec) && !ec;
}

// ios starts with an empty /tmp. keep other games' staging files outside this launch's view.
struct NandSessionTemp {
    std::filesystem::path path;

    NandSessionTemp() {
        std::error_code ec;
        const auto parent = GetNandBasePath() / "tmp";
        std::filesystem::create_directories(parent, ec);
        if (!ec) {
            const auto scratch = RuntimeNandSettings::CreateScratchDirectory(
                parent, std::to_string(RuntimePlatform::CurrentProcessId()), ec, ".wiicompiled-");
            if (scratch) path = *scratch;
        }
        if (ec) LogNandError("tmp", "could not create session directory: %s", ec.message().c_str());
    }
    ~NandSessionTemp() {
        // only remove empty directories. interrupted writes may still be recoverable.
        std::error_code ec;
        if (!path.empty()) std::filesystem::remove(path, ec);
    }
};

// Guest paths are absolute and already lexically resolved against the NAND root, so
// they are appended as relative components instead of replacing the root. Empty when a
// component could leave the root (see nand_guest_path.h).
static std::filesystem::path BuildHostNandPath(const std::string& wiiPathStr) {
    // an isolated session already owns the whole nand, including /tmp.
    if (!RuntimeConfigFile::IsolatedSession() && (wiiPathStr == "/tmp" || wiiPathStr.starts_with("/tmp/"))) {
        static const NandSessionTemp session;
        if (session.path.empty()) return {};
        return RuntimeNandGuestPath::AppendBelowRoot(session.path, std::string_view(wiiPathStr).substr(4))
            .value_or(std::filesystem::path{});
    }
    auto hostPath = RuntimeNandGuestPath::AppendBelowRoot(GetNandBasePath(), wiiPathStr);
    return hostPath ? std::move(*hostPath) : std::filesystem::path{};
}

// Collapses "." and ".." components against the NAND root. Without this, guest paths like
// "/title/../../../../Users/..." escape the NAND root into the real filesystem under the
// current user's permissions. ".." at the root clamps to the root, matching IOS.
static std::string LexicallyResolveWiiPath(const std::string& path) {
    std::vector<std::string> components;
    std::string component;
    // path is always absolute here, so a leading empty component is implied.
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i < path.size() && path[i] != '/') {
            component.push_back(path[i]);
            continue;
        }
        if (component == "..") {
            if (!components.empty()) {
                components.pop_back();
            }
        } else if (!component.empty() && component != ".") {
            components.push_back(component);
        }
        component.clear();
    }

    std::string resolved;
    for (const std::string& part : components) {
        resolved.push_back('/');
        resolved += part;
    }
    return resolved.empty() ? "/" : resolved;
}

static std::string NormalizeAbsoluteWiiPath(const char* wiiPath) {
    if (!wiiPath || wiiPath[0] == '\0') {
        return {};
    }

    std::string path = wiiPath;
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path[0] != '/') {
        std::string cwd = NandWorkingDirectory();
        if (!cwd.empty() && cwd.back() != '/') {
            cwd.push_back('/');
        }
        path = cwd + path;
    }
    path = LexicallyResolveWiiPath(path);
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

struct RiivolutionSaveRedirect {
    bool enabled = false;
    std::filesystem::path hostDirectory;
};

static std::once_flag g_riivolutionSaveRedirectOnce;
static RiivolutionSaveRedirect g_riivolutionSaveRedirect;

static const RiivolutionSaveRedirect& GetRiivolutionSaveRedirect() {
    // The active pack's <savegame> patch, resolved against the virtual SD root
    // exactly like Dolphin resolves it for Riivolution launches. This keeps
    // the recomp's save in the same folder a Dolphin/WheelWizard launch of the
    // pack uses (e.g. .../Riivolution/WheelWizard/riivolution/save/RetroWFC/RMCP).
    std::call_once(g_riivolutionSaveRedirectOnce, []() {
        const auto& redirect = RuntimeRiivolution::GetSaveRedirect();
        if (!redirect) {
            return;
        }
        g_riivolutionSaveRedirect.enabled = true;
        const auto error = NandFile::PrepareRedirect(BuildHostNandPath(CurrentNandDataDir()),
                                                     redirect->hostDirectory, redirect->clone);
        if (error) {
            LogNandWarning("RiivolutionSave", "WARNING: could not clone the save into '%s': %s",
                           HostPathText(redirect->hostDirectory).c_str(), error.message().c_str());
        }
        g_riivolutionSaveRedirect.hostDirectory = redirect->hostDirectory;
        // the game can still save there without the clone.
        CreateDirectoryPath(g_riivolutionSaveRedirect.hostDirectory);
    });

    return g_riivolutionSaveRedirect;
}

static bool ResolveRiivolutionSaveHostPath(const std::string& absoluteWiiPath,
                                           std::filesystem::path& outHostPath) {
    const RiivolutionSaveRedirect& redirect = GetRiivolutionSaveRedirect();
    if (!redirect.enabled) {
        return false;
    }

    const std::string dataDir = CurrentNandDataDir();
    if (absoluteWiiPath != dataDir &&
        (absoluteWiiPath.size() <= dataDir.size() ||
         absoluteWiiPath.compare(0, dataDir.size(), dataDir) != 0 ||
         absoluteWiiPath[dataDir.size()] != '/')) {
        return false;
    }

    std::string relative;
    if (absoluteWiiPath.size() > dataDir.size()) {
        relative = absoluteWiiPath.substr(dataDir.size() + 1);
    }

    // The path belongs to the redirect either way; an unsafe one resolves to nothing
    // rather than falling back to the NAND root.
    auto redirected = RuntimeNandGuestPath::AppendBelowRoot(redirect.hostDirectory, relative);
    if (!redirected) {
        outHostPath.clear();
        return true;
    }

    outHostPath = std::move(*redirected);
    return true;
}

static std::filesystem::path TranslateAbsolutePath(const std::string& wiiPathStr) {
    // Every guest path operation comes through here; let pending async closes land first.
    NandCommit::WaitForPendingCommits();
    if (wiiPathStr.empty()) {
        return {};
    }

    std::filesystem::path redirectedHostPath;
    if (ResolveRiivolutionSaveHostPath(wiiPathStr, redirectedHostPath)) {
        return redirectedHostPath;
    }

    return BuildHostNandPath(wiiPathStr);
}

std::filesystem::path TranslateNandPath(const char* wiiPath) {
    return TranslateAbsolutePath(NormalizeAbsoluteWiiPath(wiiPath));
}

int32_t NandCreateEntry(const char* path, bool directory) {
    const auto absolute = NormalizeAbsoluteWiiPath(path);
    const auto result = NandFile::CheckCreatePath(absolute, directory);
    if (result != NAND_RESULT_OK) return result;
    return NandFile::CreateEntry(TranslateAbsolutePath(absolute), directory);
}

// ============================================================================
// U8 archive helper (used to seed FaceLib resources from the ISO)
// ============================================================================

static bool ExtractFromU8(const std::filesystem::path& archivePath, const char* targetName,
                          std::vector<uint8_t>& outData) {
    std::ifstream file(archivePath, std::ios::binary);
    if (!file) {
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamsize size = file.tellg();
    if (size < 0x20 || static_cast<uint64_t>(size) > std::vector<uint8_t>{}.max_size()) {
        return false;
    }
    file.seekg(0, std::ios::beg);

    std::vector<uint8_t> data(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(data.data()), size)) {
        return false;
    }

    return RuntimeU8::Extract(data, targetName, outData);
}

// The only FaceLib resource the game ever seeds; every call site used to pass it
// as an argument and the path predicate below hard-codes the same name.
static constexpr char kFaceLibResourceName[] = "RFL_Res.dat";

bool SeedFaceLibResource(const std::filesystem::path& hostPath) {
    std::vector<uint8_t> payload;
    if (const auto dvdRoot = RuntimeConfigFile::ResolvedDvdRoot(); !dvdRoot.empty()) {
        const auto arcPath = dvdRoot / "files" / "contents" / "RFLRes01.arc";
        std::error_code ec;
        if (std::filesystem::exists(arcPath, ec)) {
            ExtractFromU8(arcPath, kFaceLibResourceName, payload);
        }
    }

    if (payload.empty()) {
        LogNandError("FaceLibSeed", "Failed to locate %s in RFLRes01.arc", kFaceLibResourceName);
        return false;
    }

    CreateParentDirectories(hostPath);

    std::ofstream out(hostPath, std::ios::binary);
    if (!out) {
        LogNandError("FaceLibSeed", "Failed to create %s", HostPathText(hostPath).c_str());
        return false;
    }
    out.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
    if (!out) {
        LogNandError("FaceLibSeed", "Failed to write %s", HostPathText(hostPath).c_str());
        return false;
    }

    return true;
}

bool IsFaceLibResourcePath(const char* path) {
    return std::strcmp(path, "/shared2/menu/FaceLib/RFL_Res.dat") == 0;
}

std::optional<int32_t> NandCheckSystemSaveRead(const char* who,
    const std::filesystem::path& hostPath, int mode, bool ios) {
    const auto action = RuntimeNandSave::CheckRead(hostPath, mode);
    if (action == RuntimeNandSave::ReadAction::Proceed) return std::nullopt;
    if (action == RuntimeNandSave::ReadAction::Missing) {
        LogNandWarning(who, "treating empty or zero-filled system save '%s' as missing",
                       HostPathText(hostPath).c_str());
        return ios ? ISFS_ENOENT : NAND_RESULT_NOEXISTS;
    }
    if (action == RuntimeNandSave::ReadAction::RecoveryNeeded) {
        LogNandError(who, "system save '%s' is missing or blank but its .nandsafe.tmp contains data; "
                         "back up both files before attempting recovery",
                     HostPathText(hostPath).c_str());
    } else {
        LogNandError(who, "could not inspect system save '%s' or its write shadow; leaving data untouched",
                     HostPathText(hostPath).c_str());
    }
    return ios ? ISFS_EIO : NAND_RESULT_UNKNOWN;
}

// Create directories recursively
bool CreateDirectoryPath(const std::filesystem::path& path) {
    if (path.empty()) {
        return true;
    }

    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec || std::filesystem::is_directory(path, ec);
}

// Check if a path exists
bool PathExists(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
}

// Check if path is a directory
bool IsDirectory(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_directory(path, ec) && !ec;
}

bool CreateParentDirectories(const std::filesystem::path& path) {
    if (!path.has_parent_path()) {
        return false;
    }
    CreateDirectoryPath(path.parent_path());
    return true;
}

// ============================================================================
// stdio helpers shared by the NAND* library and the IOS_* device layer
// ============================================================================

NandFileExtent NandProbeFileExtent(FILE* file) {
    NandFileExtent extent;
    extent.position = std::ftell(file);
    if (extent.position < 0 || std::fseek(file, 0, SEEK_END) != 0) return {-1, -1};
    extent.size = std::ftell(file);
    if (std::fseek(file, extent.position, SEEK_SET) != 0) return {-1, -1};
    return extent;
}
