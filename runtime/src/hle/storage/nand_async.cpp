// NAND/ISFS HLE: asynchronous entry points, guest callback dispatch and the
// crash-safe NANDSafeOpen/NANDSafeClose shadow-write machinery.
//
// Shared state and helpers live in nand_internal.h.

#include "nand_internal.h"

// Async NAND entry points run the sync call, queue the guest completion callback, and return.
// `params`'s last two args must stay named callbackPtr/commandBlockPtr since the macro bodies
// reference them directly. PPC_NATIVE_OVERRIDE calls stay written out verbatim, not macro-generated,
// because the C# translator regex-scans this file as raw text to decide which addresses to leave untranslated.

// Returns the synchronous result verbatim.
#define NAND_ASYNC_FWD_BODY(Name, Sync, params, sync_args)        \
    extern "C" int32_t Name params {                              \
        int32_t result = Sync sync_args;                          \
        NandQueueIosCallback(callbackPtr, result, commandBlockPtr); \
        return result;                                            \
    }

// Reports only success or failure: the transferred count travels to the guest
// through the callback, so a non-negative result collapses to NAND_RESULT_OK.
#define NAND_ASYNC_FWD_BODY_OKZERO(Name, Sync, params, sync_args) \
    extern "C" int32_t Name params {                              \
        int32_t result = Sync sync_args;                          \
        NandQueueIosCallback(callbackPtr, result, commandBlockPtr); \
        return (result < 0) ? result : NAND_RESULT_OK;            \
    }

NAND_ASYNC_FWD_BODY(NANDOpenAsync_HLE, NANDOpen_HLE,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode))
PPC_NATIVE_OVERRIDE(NAND::OpenAsync, NANDOpenAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode, callbackPtr, commandBlockPtr));

extern "C" int32_t NANDCloseAsync_HLE(uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr);
PPC_NATIVE_OVERRIDE(NAND::CloseAsync, NANDCloseAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY_OKZERO(NANDReadAsync_HLE, NANDRead_HLE,
    (uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, bufferPtr, length))
PPC_NATIVE_OVERRIDE(NAND::ReadAsync, NANDReadAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, bufferPtr, length, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY_OKZERO(NANDWriteAsync_HLE, NANDWrite_HLE,
    (uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, bufferPtr, length))
PPC_NATIVE_OVERRIDE(NAND::WriteAsync, NANDWriteAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, bufferPtr, length, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY_OKZERO(NANDSeekAsync_HLE, NANDSeek_HLE,
    (uint32_t fileInfoPtr, int32_t offset, int32_t whence, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, offset, whence))
PPC_NATIVE_OVERRIDE(NAND::SeekAsync, NANDSeekAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, int32_t offset, int32_t whence, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, offset, whence, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDGetLengthAsync_HLE, NANDGetLength_HLE,
    (uint32_t fileInfoPtr, uint32_t outLengthPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, outLengthPtr))
PPC_NATIVE_OVERRIDE(NAND::GetLengthAsync, NANDGetLengthAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t outLengthPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, outLengthPtr, callbackPtr, commandBlockPtr));

// The private/safe variants forward to the same synchronous library; only
// NANDPrivateSafeOpen has its own implementation.
extern "C" int32_t NANDSafeOpen_HLE(uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode,
                                     uint32_t tempBufferPtr, uint32_t tempBufferSize);
extern "C" int32_t NANDSafeClose_HLE(uint32_t fileInfoPtr);
extern "C" int32_t NANDGetType_HLE(uint32_t pathPtr, uint32_t outTypePtr);

NAND_ASYNC_FWD_BODY(NANDPrivateOpenAsync_HLE, NANDOpen_HLE,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode))
PPC_NATIVE_OVERRIDE(NAND::Private::OpenAsync, NANDPrivateOpenAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateSafeOpenAsync_HLE, NANDSafeOpen_HLE,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t tempBufferPtr, uint32_t tempBufferSize,
     uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode, tempBufferPtr, tempBufferSize))
PPC_NATIVE_OVERRIDE(NAND::Private::SafeOpenAsync, NANDPrivateSafeOpenAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t tempBufferPtr, uint32_t tempBufferSize,
     uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode, tempBufferPtr, tempBufferSize, callbackPtr, commandBlockPtr));

extern "C" int32_t NANDSafeCloseAsync_HLE(uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr);
PPC_NATIVE_OVERRIDE(NAND::SafeCloseAsync, NANDSafeCloseAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateCreateAsync_HLE, NANDCreate_HLE,
    (uint32_t pathPtr, uint32_t perm, uint32_t attr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, perm, attr))
PPC_NATIVE_OVERRIDE(NAND::Private::CreateAsync, NANDPrivateCreateAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t perm, uint32_t attr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, perm, attr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateCreateDirAsync_HLE, NANDCreateDir_HLE,
    (uint32_t pathPtr, uint32_t perm, uint32_t attr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, perm, attr))
PPC_NATIVE_OVERRIDE(NAND::Private::CreateDirAsync, NANDPrivateCreateDirAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t perm, uint32_t attr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, perm, attr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateDeleteAsync_HLE, NANDDelete_HLE,
    (uint32_t pathPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr))
PPC_NATIVE_OVERRIDE(NAND::Private::DeleteAsync, NANDPrivateDeleteAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateGetStatusAsync_HLE, NANDGetStatus_HLE,
    (uint32_t pathPtr, uint32_t statusPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, statusPtr))
PPC_NATIVE_OVERRIDE(NAND::Private::GetStatusAsync, NANDPrivateGetStatusAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t statusPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, statusPtr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateGetTypeAsync_HLE, NANDGetType_HLE,
    (uint32_t pathPtr, uint32_t outTypePtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, outTypePtr))
PPC_NATIVE_OVERRIDE(NAND::Private::GetTypeAsync, NANDPrivateGetTypeAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t outTypePtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, outTypePtr, callbackPtr, commandBlockPtr));

// NANDSafeOpen/NANDSafeClose crash-safe file replacement, mirroring console semantics (nandSafeOpen
// nandSafeClose): write modes copy the original to a same-volume scratch
// file, and safeClose commits it via fflush -> _commit/fsync -> MoveFileEx(REPLACE_EXISTING | WRITE_THROUGH).

static const char kNandSafeTempSuffix[] = ".nandsafe.tmp";

std::filesystem::path SafeTempPathFor(const std::filesystem::path& hostPath) {
    std::filesystem::path tempPath = hostPath;
    tempPath += kNandSafeTempSuffix;
    return tempPath;
}

// Remove a scratch file left behind by a previous run that died between safe open and
// safe close. Its contents are worthless: the original was never replaced.
bool DiscardStaleSafeTemp(const std::filesystem::path& tempPath) {
    if (!PathExists(tempPath)) {
        return true;
    }
    LogNandWarning("nand-shadow", "WARNING: discarding stale scratch file '%s' from a previous run",
            HostPathText(tempPath).c_str());
    if (NandRemove(tempPath)) {
        return true;
    }
    LogNandError("nand-shadow", "FAILED to remove stale scratch file '%s'",
            HostPathText(tempPath).c_str());
    return false;
}

// True when any live handle already refers to `hostPath`, either directly or as the
// commit target of a shadow. Used to keep shadow writes from hiding data behind a second
// handle on the same file.
bool IsHostPathOpen(const std::filesystem::path& hostPath) {
    NandCommit::WaitForPendingCommits();
    std::lock_guard<std::mutex> lock(g_fdMutex);
    for (const auto& entry : g_fileHandles) {
        if (entry.second.path == hostPath || entry.second.safeCommitPath == hostPath) {
            return true;
        }
    }
    return false;
}

static std::optional<NandCommit::Request> TakeFd(const char* who, int32_t fd) {
    std::lock_guard<std::mutex> lock(g_fdMutex);
    auto it = g_fileHandles.find(fd);
    if (it == g_fileHandles.end()) {
        return std::nullopt;
    }
    NandCommit::Request request;
    request.who = who;
    request.file = it->second.file;
    request.path = it->second.path;
    request.commitPath = it->second.safeCommitPath;
    request.writable = !request.commitPath.empty() || it->second.mode >= 2;
    g_fileHandles.erase(it);
    return request;
}

// Retire a handle: flush writable handles all the way to disk and, when the handle is a
// shadow, atomically publish it over its commit target. On any failure the shadow is
// dropped and the original is left exactly as it was, and the error is returned so the
// guest's close call fails instead of silently reporting success.
int32_t CommitAndCloseFd(const char* who, int32_t fd, bool missingFdIsError) {
    NandCommit::WaitForPendingCommits();
    const auto request = TakeFd(who, fd);
    if (!request) {
        if (missingFdIsError) {
            LogNandError(who, "FAILED: unknown fd=%d", fd);
            return NAND_RESULT_INVALID;
        }
        return NAND_RESULT_OK;
    }
    return NandCommit::CommitNow(*request);
}

// Retires the fd now; the commit runs on the worker and the callback follows it.
static int32_t CloseFdAsync(const char* who, int32_t fd, bool missingFdIsError, uint32_t fileInfoPtr,
                            uint8_t closedFlag, uint32_t callbackPtr, uint32_t commandBlockPtr) {
    auto request = TakeFd(who, fd);
    if (!request) {
        if (missingFdIsError) {
            LogNandError(who, "FAILED: unknown fd=%d", fd);
            NandQueueIosCallback(callbackPtr, NAND_RESULT_INVALID, commandBlockPtr);
            return NAND_RESULT_INVALID;
        }
        Memory::Write8(fileInfoPtr + 0x8a, closedFlag);
        NandQueueIosCallback(callbackPtr, NAND_RESULT_OK, commandBlockPtr);
        return NAND_RESULT_OK;
    }
    NandQueueCommitCallback(callbackPtr, commandBlockPtr, NandCommit::CommitAsync(std::move(*request)),
                            fileInfoPtr, closedFlag, fd);
    return NAND_RESULT_OK;
}

extern "C" int32_t NANDSafeOpen_HLE(uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode,
                                     uint32_t tempBufferPtr, uint32_t tempBufferSize) {
    (void)tempBufferPtr;
    (void)tempBufferSize;

    const char* path = pathPtr ? (const char*)Memory::GetPointer(pathPtr) : nullptr;
    if (!path || !fileInfoPtr) {
        LogNandError("NANDSafeOpen", "invalid params: path=%p fileInfo=0x%08X", path, fileInfoPtr);
        return NAND_RESULT_INVALID;
    }
    if (mode < 1 || mode > 3) {
        LogNandError("NANDSafeOpen", "FAILED: invalid access type %u", mode);
        return NAND_RESULT_INVALID;
    }

    const std::filesystem::path hostPath = TranslateNandPath(path);
    if (hostPath.empty()) {
        LogNandError("NANDSafeOpen", "FAILED to translate path '%s'", path);
        return NAND_RESULT_INVALID;
    }

    // accType is recorded in the guest struct before anything else, exactly as the
    // library does, so a caller inspecting NANDFileInfo sees the same layout.
    Memory::Write8(fileInfoPtr + 0x88, static_cast<uint8_t>(mode));

    if (mode == 1) {
        // Read-only safe open reads the original in place; the library builds no scratch
        // copy for this case.
        if (const auto result = NandCheckSystemSaveRead("NANDSafeOpen", hostPath, mode))
            return *result;
        FILE* file = NandFopen(hostPath, "rb");
        if (!file && IsFaceLibResourcePath(path) && SeedFaceLibResource(hostPath)) {
            file = NandFopen(hostPath, "rb");
        }
        if (!file) {
            LogNandError("NANDSafeOpen", "FAILED to open '%s' for reading",
                    HostPathText(hostPath).c_str());
            return NAND_RESULT_NOEXISTS;
        }

        const int32_t fd = AllocateFd(hostPath, file, static_cast<int32_t>(mode));
        Memory::Write32(fileInfoPtr, static_cast<uint32_t>(fd));
        Memory::Write8(fileInfoPtr + 0x8a, NAND_OPEN_FLAG_SAFE_OPEN);
        return NAND_RESULT_OK;
    }

    // Write modes. The library queries the attributes of the original first, so a safe
    // open of a file that does not exist fails instead of creating one.
    if (!PathExists(hostPath)) {
        LogNandError("NANDSafeOpen", "FAILED: '%s' does not exist, safe open never creates it",
                HostPathText(hostPath).c_str());
        return NAND_RESULT_NOEXISTS;
    }
    if (IsDirectory(hostPath)) {
        LogNandError("NANDSafeOpen", "FAILED: '%s' is a directory", HostPathText(hostPath).c_str());
        return NAND_RESULT_INVALID;
    }

    const std::filesystem::path tempPath = SafeTempPathFor(hostPath);
    if (!DiscardStaleSafeTemp(tempPath)) {
        return NAND_RESULT_ACCESS;
    }

    // The scratch file starts as a byte-for-byte copy of the original and the guest is
    // positioned at offset 0, so partial writes keep the bytes they never touch.
    std::error_code ec;
    std::filesystem::copy_file(hostPath, tempPath,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        LogNandError("NANDSafeOpen", "FAILED to seed scratch file '%s' from '%s': %s",
                HostPathText(tempPath).c_str(), HostPathText(hostPath).c_str(),
                ec.message().c_str());
        NandRemove(tempPath);
        return NAND_RESULT_UNKNOWN;
    }

    FILE* file = NandFopen(tempPath, "r+b");
    if (!file) {
        LogNandError("NANDSafeOpen", "FAILED to open scratch file '%s'",
                HostPathText(tempPath).c_str());
        NandRemove(tempPath);
        return NAND_RESULT_UNKNOWN;
    }

    const int32_t fd = AllocateFd(tempPath, file, static_cast<int32_t>(mode));
    {
        std::lock_guard<std::mutex> lock(g_fdMutex);
        auto it = g_fileHandles.find(fd);
        if (it != g_fileHandles.end()) {
            it->second.safeCommitPath = hostPath;
        }
    }

    Memory::Write32(fileInfoPtr, static_cast<uint32_t>(fd));
    Memory::Write8(fileInfoPtr + 0x8a, NAND_OPEN_FLAG_SAFE_OPEN);
    return NAND_RESULT_OK;
}
PPC_NATIVE_OVERRIDE(NAND::SafeOpen, NANDSafeOpen_HLE, int32_t,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t tempBufferPtr, uint32_t tempBufferSize),
    (pathPtr, fileInfoPtr, mode, tempBufferPtr, tempBufferSize));

extern "C" int32_t NANDSafeClose_HLE(uint32_t fileInfoPtr) {
    if (!fileInfoPtr) {
        return NAND_RESULT_INVALID;
    }

    uint8_t openFlag = 0;
    try {
        openFlag = Memory::Read8(fileInfoPtr + 0x8a);
    } catch (const Memory::AccessViolation&) {
        LogNandError("NANDSafeClose", "memory access violation while reading open flag");
        return NAND_RESULT_INVALID;
    }

    if (openFlag == NAND_OPEN_FLAG_OPEN) {
        // Handle came from a plain NANDOpen; there is no pending commit to publish.
        LogNandWarning("NANDSafeClose", "WARNING: handle was opened with NANDOpen (flag=%u) -> plain close", openFlag);
        return NANDClose_HLE(fileInfoPtr);
    }

    if (openFlag != NAND_OPEN_FLAG_SAFE_OPEN && openFlag != NAND_OPEN_FLAG_SAFE_OPEN_ASYNC) {
        // Safe close is allowed to be called after async sequences that already closed the file.
        return NAND_RESULT_OK;
    }

    const int32_t fd = static_cast<int32_t>(Memory::Read32(fileInfoPtr));
    const int32_t result = CommitAndCloseFd("NANDSafeClose", fd, /*missingFdIsError=*/true);
    if (result != NAND_RESULT_OK) {
        // Leave openFlag alone: NandUtil_safeClose retries transient failures.
        return result;
    }

    Memory::Write8(fileInfoPtr + 0x8a,
                   (openFlag == NAND_OPEN_FLAG_SAFE_OPEN) ? NAND_OPEN_FLAG_SAFE_CLOSED
                                                          : NAND_OPEN_FLAG_SAFE_CLOSED_ASYNC);
    return NAND_RESULT_OK;
}
PPC_NATIVE_OVERRIDE(NAND::SafeClose, NANDSafeClose_HLE, int32_t, (uint32_t fileInfoPtr), (fileInfoPtr));

extern "C" int32_t NANDCloseAsync_HLE(uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr) {
    int32_t fd = -1;
    if (const int32_t check = NandPlainClosePrecheck(fileInfoPtr, fd); check != NAND_RESULT_OK) {
        NandQueueIosCallback(callbackPtr, check, commandBlockPtr);
        return check;
    }
    return CloseFdAsync("NANDClose", fd, /*missingFdIsError=*/false, fileInfoPtr, NAND_OPEN_FLAG_CLOSED,
                        callbackPtr, commandBlockPtr);
}

// Same checks as NANDSafeClose_HLE.
extern "C" int32_t NANDSafeCloseAsync_HLE(uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr) {
    if (!fileInfoPtr) {
        NandQueueIosCallback(callbackPtr, NAND_RESULT_INVALID, commandBlockPtr);
        return NAND_RESULT_INVALID;
    }

    uint8_t openFlag = 0;
    try {
        openFlag = Memory::Read8(fileInfoPtr + 0x8a);
    } catch (const Memory::AccessViolation&) {
        LogNandError("NANDSafeClose", "memory access violation while reading open flag");
        NandQueueIosCallback(callbackPtr, NAND_RESULT_INVALID, commandBlockPtr);
        return NAND_RESULT_INVALID;
    }

    if (openFlag == NAND_OPEN_FLAG_OPEN) {
        LogNandWarning("NANDSafeClose", "WARNING: handle was opened with NANDOpen (flag=%u) -> plain close", openFlag);
        return NANDCloseAsync_HLE(fileInfoPtr, callbackPtr, commandBlockPtr);
    }

    if (openFlag != NAND_OPEN_FLAG_SAFE_OPEN && openFlag != NAND_OPEN_FLAG_SAFE_OPEN_ASYNC) {
        NandQueueIosCallback(callbackPtr, NAND_RESULT_OK, commandBlockPtr);
        return NAND_RESULT_OK;
    }

    const int32_t fd = static_cast<int32_t>(Memory::Read32(fileInfoPtr));
    return CloseFdAsync("NANDSafeClose", fd, /*missingFdIsError=*/true, fileInfoPtr,
                        (openFlag == NAND_OPEN_FLAG_SAFE_OPEN) ? NAND_OPEN_FLAG_SAFE_CLOSED
                                                               : NAND_OPEN_FLAG_SAFE_CLOSED_ASYNC,
                        callbackPtr, commandBlockPtr);
}
