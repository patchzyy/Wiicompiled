// Shared NAND/ISFS HLE internals, split across nand_fs.cpp (config, logging, fds, paths, FaceLib),
// nand_isfs.cpp (IOS_*/ISFS layer), nand_api.cpp (sync NAND* library), and nand_async.cpp (async
// wrappers, NANDSafeOpen/Close). Anything more than one of those needs is declared here, defined once.

#pragma once

#include "game_info.h"
#include "hle_stubs.h"
#include "nand_check_contract.h"
#include "nand_commit.h"
#include "nand_file.h"
#include "hle/runtime_parse_helpers.h"
#include "memory.h"
#include "nand_path.h"
#include "nand_save_probe.h"
#include "hle/bluetooth_hle.h"
#include "hle/net/network.h"
#include "recomp_mod_loader.h"
#include "runtime_config.h"
#include "runtime_product.h"
#include "wii_es_crypto.h"

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <fstream>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <vector>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>
#endif

// ============================================================================
// Logging
// ============================================================================

// Always-on product logging: NAND failures are how save corruption and a
// misconfigured NAND root reach the player. Severity is chosen by the call site
// - never by inspecting the format string - and both levels print the same way;
// the split records intent and is the single place to add filtering later.
void LogNandError(const char* func, const char* fmt, ...);
inline bool NandValidAsyncCommand(uint32_t callback, uint32_t block) {
    return callback && block && Memory::Contains(block, 8);
}
void TakeFileTableTime();
inline void NandMarkClosed(uint32_t fileInfoPtr, uint8_t mark) {
    if (mark == NAND_OPEN_FLAG_SAFE_CLOSED) {
        Memory::Write8(fileInfoPtr + 0x89, NandFile::SafeCloseStage(Memory::Read8(fileInfoPtr + 0x88)));
    }
    Memory::Write8(fileInfoPtr + 0x8a, mark);
}
int32_t NandQueueCommandCallback(uint32_t callbackPtr, int32_t result, uint32_t commandBlock);
void NandQueueIosCallback(uint32_t callbackPtr, int32_t result, uint32_t callbackArg);
// Async close completion: runs once `commit` is done, with its result.
void NandQueueCommitCallback(uint32_t callbackPtr, uint32_t callbackArg,
                             std::shared_ptr<NandCommit::Pending> commit, uint32_t fileInfoPtr,
                             uint8_t closedFlag, int32_t fd);
void LogNandWarning(const char* func, const char* fmt, ...);

// An empty optional means continue opening normally; otherwise return the
// supplied NAND/IOS error without exposing a failed scan as a missing save.
std::optional<int32_t> NandCheckSystemSaveRead(const char* who,
    const std::filesystem::path& hostPath, int mode, bool ios = false);

// ============================================================================
// File Descriptor Management
// ============================================================================

using FileHandle = NandFile::Handle;
extern NandFile::Table g_fileHandles;
extern std::mutex g_fdMutex;
int32_t OpenFd(const std::filesystem::path& path, int32_t mode, NandFile::OpenKind kind);
FileHandle* GetHandle(int32_t fd);

// ============================================================================
// Path Translation
// ============================================================================

const char* ReadGuestNandPath(uint32_t address);
std::string NandDataDir(uint64_t titleId);
std::string CurrentNandDataDir();
std::string NandWorkingDirectory();
const std::filesystem::path& GetNandBasePath();
std::filesystem::path TranslateNandPath(const char* wiiPath);
int32_t NandCreateEntry(const char* path, bool directory);

bool CreateDirectoryPath(const std::filesystem::path& path);
bool PathExists(const std::filesystem::path& path);
bool IsDirectory(const std::filesystem::path& path);

// Create the directory that contains `path`. False when `path` has no directory
// component, i.e. there was nothing to create.
bool CreateParentDirectories(const std::filesystem::path& path);

// Host paths keep their native encoding end to end; these are the only places a NAND
// path is narrowed, and they narrow to UTF-8 for display.
std::string HostPathText(const std::filesystem::path& path);

bool NandRemove(const std::filesystem::path& path);

bool SeedFaceLibResource(const std::filesystem::path& hostPath);
bool IsFaceLibResourcePath(const char* path);

// ============================================================================
// stdio helpers shared by the NAND* library and the IOS_* device layer
// ============================================================================

struct NandFileExtent {
    long position = 0; // stream position on entry; restored before returning
    long size = 0;
};

NandFileExtent NandProbeFileExtent(FILE* file);

// ============================================================================
// NAND Error Codes
// ============================================================================

// ISFS error codes (IOS filesystem)
enum ISFSResult {
    ISFS_OK = 0,
    ISFS_EINVAL = -101,      // Invalid argument
    ISFS_EACCESS = -102,     // Permission denied
    ISFS_ECORRUPT = -103,    // Data corrupted
    ISFS_EEXIST = -105,      // File exists
    ISFS_ENOENT = -106,      // No such file/directory
    ISFS_ENOMEM = -22,
    ISFS_MAXFILES = -107,
    ISFS_EFULL = -108,       // Filesystem full
    ISFS_MAXFD = -109,
    ISFS_ENAMELEN = -110,
    ISFS_EFDOPEN = -111,
    ISFS_EIO = -114,
    ISFS_ENOTEMPTY = -115,
    ISFS_EUNKNOWN = -117,
    ISFS_EBUSY = -118,
};

// Shadow-write machinery, defined with the NANDSafeOpen/NANDSafeClose section below.
bool IsHostPathOpen(const std::filesystem::path& hostPath);
int32_t CommitAndCloseFd(const char* who, int32_t fd);
// NANDClose's handle checks; NAND_RESULT_OK leaves the handle's fd in `fd`.
int32_t NandPlainClosePrecheck(uint32_t fileInfoPtr, int32_t& fd);

// Synchronous NAND library entry points (defined in nand_api.cpp); the async
// wrappers in nand_async.cpp forward to them.
int32_t OpenPlainNand(uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, bool canPark);
extern "C" int32_t NANDOpen_HLE(uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode);
extern "C" int32_t NANDClose_HLE(uint32_t fileInfoPtr);
extern "C" int32_t NANDRead_HLE(uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length);
extern "C" int32_t NANDWrite_HLE(uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length);
extern "C" int32_t NANDSeek_HLE(uint32_t fileInfoPtr, int32_t offset, int32_t whence);
extern "C" int32_t NANDGetLength_HLE(uint32_t fileInfoPtr, uint32_t outLengthPtr);
extern "C" int32_t NANDCreate_HLE(uint32_t pathPtr, uint32_t perm, uint32_t attr);
extern "C" int32_t NANDDelete_HLE(uint32_t pathPtr);
extern "C" int32_t NANDCreateDir_HLE(uint32_t pathPtr, uint32_t perm, uint32_t attr);
extern "C" int32_t NANDGetStatus_HLE(uint32_t pathPtr, uint32_t outStatusPtr);
