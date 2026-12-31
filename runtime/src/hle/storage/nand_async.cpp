// NAND/ISFS HLE: asynchronous entry points, guest callback dispatch and the
// crash-safe NANDSafeOpen/NANDSafeClose shadow-write machinery.
//
// Shared state and helpers live in nand_internal.h.

#include "nand_internal.h"
#include "nand_file.h"

// Async NAND entry points run the sync call, queue the guest completion callback, and return.
// `params`'s last two args must stay named callbackPtr/commandBlockPtr since the macro bodies
// reference them directly. PPC_NATIVE_OVERRIDE calls stay written out verbatim, not macro-generated,
// because the C# translator regex-scans this file as raw text to decide which addresses to leave untranslated.

#define NAND_ASYNC_FWD_BODY(Name, Sync, params, valid, sync_args) \
    extern "C" int32_t Name params {                              \
        if (!NandValidAsyncCommand(callbackPtr, commandBlockPtr) || !(valid)) return NAND_RESULT_INVALID; \
        return NandQueueCommandCallback(callbackPtr, Sync sync_args, commandBlockPtr); \
    }

NAND_ASYNC_FWD_BODY(NANDOpenAsync_HLE, OpenPlainNand,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t callbackPtr, uint32_t commandBlockPtr),
    pathPtr && fileInfoPtr && mode >= 1 && mode <= 3, (pathPtr, fileInfoPtr, mode, false))
PPC_NATIVE_OVERRIDE(NANDOpenAsync, NANDOpenAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode, callbackPtr, commandBlockPtr));

extern "C" int32_t NANDCloseAsync_HLE(uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr);
PPC_NATIVE_OVERRIDE(NANDCloseAsync, NANDCloseAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDReadAsync_HLE, NANDRead_HLE,
    (uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length, uint32_t callbackPtr, uint32_t commandBlockPtr),
    fileInfoPtr && (!length || bufferPtr), (fileInfoPtr, bufferPtr, length))
PPC_NATIVE_OVERRIDE(NANDReadAsync, NANDReadAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, bufferPtr, length, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDWriteAsync_HLE, NANDWrite_HLE,
    (uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length, uint32_t callbackPtr, uint32_t commandBlockPtr),
    fileInfoPtr && (!length || bufferPtr), (fileInfoPtr, bufferPtr, length))
PPC_NATIVE_OVERRIDE(NANDWriteAsync, NANDWriteAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t bufferPtr, uint32_t length, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, bufferPtr, length, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDSeekAsync_HLE, NANDSeek_HLE,
    (uint32_t fileInfoPtr, int32_t offset, int32_t whence, uint32_t callbackPtr, uint32_t commandBlockPtr),
    fileInfoPtr && whence >= 0 && whence <= 2, (fileInfoPtr, offset, whence))
PPC_NATIVE_OVERRIDE(NANDSeekAsync, NANDSeekAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, int32_t offset, int32_t whence, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, offset, whence, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDGetLengthAsync_HLE, NANDGetLength_HLE,
    (uint32_t fileInfoPtr, uint32_t outLengthPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    fileInfoPtr && outLengthPtr, (fileInfoPtr, outLengthPtr))
PPC_NATIVE_OVERRIDE(NANDGetLengthAsync, NANDGetLengthAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t outLengthPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, outLengthPtr, callbackPtr, commandBlockPtr));

// The private/safe variants forward to the same synchronous library; only
// NANDPrivateSafeOpen has its own implementation.
extern "C" int32_t NANDSafeOpen_HLE(uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode,
                                     uint32_t tempBufferPtr, uint32_t tempBufferSize);
extern "C" int32_t NANDSafeClose_HLE(uint32_t fileInfoPtr);
extern "C" int32_t NANDGetType_HLE(uint32_t pathPtr, uint32_t outTypePtr);

NAND_ASYNC_FWD_BODY(NANDPrivateOpenAsync_HLE, OpenPlainNand,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t callbackPtr, uint32_t commandBlockPtr),
    pathPtr && fileInfoPtr && mode >= 1 && mode <= 3, (pathPtr, fileInfoPtr, mode, false))
PPC_NATIVE_OVERRIDE(NANDPrivateOpenAsync, NANDPrivateOpenAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateSafeOpenAsync_HLE, NANDSafeOpen_HLE,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t tempBufferPtr, uint32_t tempBufferSize,
     uint32_t callbackPtr, uint32_t commandBlockPtr),
    pathPtr && fileInfoPtr && mode >= 1 && mode <= 3, (pathPtr, fileInfoPtr, mode, tempBufferPtr, tempBufferSize))
PPC_NATIVE_OVERRIDE(NANDPrivateSafeOpenAsync, NANDPrivateSafeOpenAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t tempBufferPtr, uint32_t tempBufferSize,
     uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, fileInfoPtr, mode, tempBufferPtr, tempBufferSize, callbackPtr, commandBlockPtr));

extern "C" int32_t NANDSafeCloseAsync_HLE(uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr);
PPC_NATIVE_OVERRIDE(NANDSafeCloseAsync, NANDSafeCloseAsync_HLE, int32_t,
    (uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (fileInfoPtr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateCreateAsync_HLE, NANDCreate_HLE,
    (uint32_t pathPtr, uint32_t perm, uint32_t attr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    pathPtr, (pathPtr, perm, attr))
PPC_NATIVE_OVERRIDE(NANDPrivateCreateAsync, NANDPrivateCreateAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t perm, uint32_t attr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, perm, attr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateCreateDirAsync_HLE, NANDCreateDir_HLE,
    (uint32_t pathPtr, uint32_t perm, uint32_t attr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    pathPtr, (pathPtr, perm, attr))
PPC_NATIVE_OVERRIDE(NANDPrivateCreateDirAsync, NANDPrivateCreateDirAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t perm, uint32_t attr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, perm, attr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateDeleteAsync_HLE, NANDDelete_HLE,
    (uint32_t pathPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    pathPtr, (pathPtr))
PPC_NATIVE_OVERRIDE(NANDPrivateDeleteAsync, NANDPrivateDeleteAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateGetStatusAsync_HLE, NANDGetStatus_HLE,
    (uint32_t pathPtr, uint32_t statusPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    pathPtr && statusPtr, (pathPtr, statusPtr))
PPC_NATIVE_OVERRIDE(NANDPrivateGetStatusAsync, NANDPrivateGetStatusAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t statusPtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, statusPtr, callbackPtr, commandBlockPtr));

NAND_ASYNC_FWD_BODY(NANDPrivateGetTypeAsync_HLE, NANDGetType_HLE,
    (uint32_t pathPtr, uint32_t outTypePtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    pathPtr && outTypePtr, (pathPtr, outTypePtr))
PPC_NATIVE_OVERRIDE(NANDPrivateGetTypeAsync, NANDPrivateGetTypeAsync_HLE, int32_t,
    (uint32_t pathPtr, uint32_t outTypePtr, uint32_t callbackPtr, uint32_t commandBlockPtr),
    (pathPtr, outTypePtr, callbackPtr, commandBlockPtr));

bool IsHostPathOpen(const std::filesystem::path& hostPath) {
    std::lock_guard<std::mutex> lock(g_fdMutex);
    NandCommit::WaitForPendingCommits();
    return g_fileHandles.InUse(hostPath);
}

int32_t CommitAndCloseFd(const char* who, int32_t fd) {
    std::lock_guard<std::mutex> lock(g_fdMutex);
    return g_fileHandles.Close(who, fd);
}

static int32_t CloseFdAsync(const char* who, int32_t fd, uint32_t fileInfoPtr,
                            uint8_t closedFlag, uint32_t callbackPtr, uint32_t commandBlockPtr) {
    std::shared_ptr<NandCommit::Pending> pending;
    {
        std::lock_guard<std::mutex> lock(g_fdMutex);
        pending = g_fileHandles.CloseAsync(who, fd);
    }
    if (!pending) return NAND_RESULT_INVALID;
    NandQueueCommitCallback(callbackPtr, commandBlockPtr, std::move(pending), fileInfoPtr, closedFlag, fd);
    return NAND_RESULT_OK;
}

extern "C" int32_t NANDSafeOpen_HLE(uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode,
                                     uint32_t tempBufferPtr, uint32_t tempBufferSize) {
    (void)tempBufferPtr;
    (void)tempBufferSize;

    const char* path = ReadGuestNandPath(pathPtr);
    if (!path || !fileInfoPtr || !Memory::Contains(fileInfoPtr, 0x8b)) {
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
    Memory::Write8(fileInfoPtr + 0x89, 0);

    if (mode == 1) {
        if (const auto result = NandCheckSystemSaveRead("NANDSafeOpen", hostPath, mode))
            return *result;
        if (!PathExists(hostPath) && IsFaceLibResourcePath(path)) SeedFaceLibResource(hostPath);
    }
    if (IsDirectory(hostPath)) return NAND_RESULT_INVALID;
    const int32_t fd = OpenFd(hostPath, mode, NandFile::OpenKind::Safe);
    if (fd < 0) return fd;
    Memory::Write32(fileInfoPtr, static_cast<uint32_t>(fd));
    Memory::Write8(fileInfoPtr + 0x89, NandFile::SafeOpenStage(mode));
    Memory::Write8(fileInfoPtr + 0x8a, NAND_OPEN_FLAG_SAFE_OPEN);
    return NAND_RESULT_OK;
}
PPC_NATIVE_OVERRIDE(NANDSafeOpen, NANDSafeOpen_HLE, int32_t,
    (uint32_t pathPtr, uint32_t fileInfoPtr, uint32_t mode, uint32_t tempBufferPtr, uint32_t tempBufferSize),
    (pathPtr, fileInfoPtr, mode, tempBufferPtr, tempBufferSize));

static std::optional<uint8_t> SafeClosePrecheck(uint32_t fileInfoPtr) {
    if (!fileInfoPtr || !Memory::Contains(fileInfoPtr, 0x8b)) return std::nullopt;
    return NandFile::SafeClosedFlag(Memory::Read8(fileInfoPtr + 0x8a), Memory::Read8(fileInfoPtr + 0x88));
}

extern "C" int32_t NANDSafeClose_HLE(uint32_t fileInfoPtr) {
    const auto closed = SafeClosePrecheck(fileInfoPtr);
    if (!closed) return NAND_RESULT_INVALID;
    const int32_t fd = static_cast<int32_t>(Memory::Read32(fileInfoPtr));
    const int32_t result = CommitAndCloseFd("NANDSafeClose", fd);
    if (result == NAND_RESULT_OK) {
        const bool written = Memory::Read8(fileInfoPtr + 0x88) >= 2;
        NandMarkClosed(fileInfoPtr, *closed);
        if (written) TakeFileTableTime();
    }
    return result;
}
PPC_NATIVE_OVERRIDE(NANDSafeClose, NANDSafeClose_HLE, int32_t, (uint32_t fileInfoPtr), (fileInfoPtr));

extern "C" int32_t NANDCloseAsync_HLE(uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr) {
    if (!NandValidAsyncCommand(callbackPtr, commandBlockPtr)) return NAND_RESULT_INVALID;
    int32_t fd = -1;
    if (const int32_t check = NandPlainClosePrecheck(fileInfoPtr, fd); check != NAND_RESULT_OK) {
        return check;
    }
    return CloseFdAsync("NANDClose", fd, fileInfoPtr, NAND_OPEN_FLAG_CLOSED,
                        callbackPtr, commandBlockPtr);
}

extern "C" int32_t NANDSafeCloseAsync_HLE(uint32_t fileInfoPtr, uint32_t callbackPtr, uint32_t commandBlockPtr) {
    if (!NandValidAsyncCommand(callbackPtr, commandBlockPtr)) return NAND_RESULT_INVALID;
    const auto closed = SafeClosePrecheck(fileInfoPtr);
    if (!closed) return NAND_RESULT_INVALID;
    const int32_t fd = static_cast<int32_t>(Memory::Read32(fileInfoPtr));
    return CloseFdAsync("NANDSafeClose", fd, fileInfoPtr, *closed, callbackPtr, commandBlockPtr);
}
