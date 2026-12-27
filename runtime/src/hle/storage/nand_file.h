#pragma once

#include "host_file.h"
#include "nand_commit.h"

#include <algorithm>
#include <map>
#include <optional>

#ifdef _WIN32
#include <fcntl.h>
#endif

enum NANDResult {
    NAND_RESULT_OK = 0,
    NAND_RESULT_ACCESS = -1,
    NAND_RESULT_ALLOC_FAILED = -2,
    NAND_RESULT_BUSY = -3,
    NAND_RESULT_CORRUPT = -4,
    NAND_RESULT_ECC_CRIT = -5,
    NAND_RESULT_EXISTS = -6,
    NAND_RESULT_INVALID = -8,
    NAND_RESULT_MAXBLOCKS = -9,
    NAND_RESULT_MAXFD = -10,
    NAND_RESULT_MAXFILES = -11,
    NAND_RESULT_NOEXISTS = -12,
    NAND_RESULT_NOTEMPTY = -13,
    NAND_RESULT_OPENFD = -14,
    NAND_RESULT_AUTHENTICATION = -15,
    NAND_RESULT_UNKNOWN = -64,
    NAND_RESULT_FATAL_ERROR = -128,
};

// the file mark at 0x8a is shared by sync and async calls.
enum NANDOpenFlag {
    NAND_OPEN_FLAG_NONE = 0,
    NAND_OPEN_FLAG_OPEN = 1,
    NAND_OPEN_FLAG_CLOSED = 2,
    NAND_OPEN_FLAG_SAFE_OPEN = 3,
    NAND_OPEN_FLAG_SAFE_CLOSED = 4,
};

namespace NandFile {

inline std::optional<uint8_t> SafeClosedFlag(uint8_t mark, uint8_t access) {
    if (mark == NAND_OPEN_FLAG_SAFE_OPEN && access >= 1 && access <= 3) return NAND_OPEN_FLAG_SAFE_CLOSED;
    return std::nullopt;
}

inline bool Aliases(const std::filesystem::path& path, const std::filesystem::path& candidate) {
    std::error_code ec;
    return !candidate.empty() && std::filesystem::equivalent(path, candidate, ec);
}

inline bool Includes(const std::filesystem::path& path, const std::filesystem::path& candidate) {
    if (path.empty() || candidate.empty()) return false;
    if (std::mismatch(path.begin(), path.end(), candidate.begin(), candidate.end()).first == path.end() ||
        Aliases(path, candidate)) return true;
    // a directory may have another spelling on a case-insensitive host.
    std::error_code ec;
    if (!std::filesystem::is_directory(path, ec)) return false;
    for (auto parent = candidate.parent_path(); !parent.empty(); parent = parent.parent_path()) {
        if (Aliases(path, parent)) return true;
        if (parent == parent.root_path()) break;
    }
    return false;
}

inline bool ValidCreatePermissions(uint32_t perm) {
    return (perm & 0x10) != 0; // owner read
}

inline bool Missing(int error) {
    return error == ENOENT || error == ENOTDIR;
}

inline FILE* OpenExisting(const std::filesystem::path& path, uint32_t mode) {
    FILE* file = RuntimeHostFile::Open(path, mode == 2 || mode == 3 ? "r+b" : "rb");
    // another descriptor can modify bytes already buffered by this stream.
    if (file) std::setvbuf(file, nullptr, _IONBF, 0);
    return file;
}

inline FILE* OpenShadowReader(const std::filesystem::path& path) {
#ifdef _WIN32
    // allow the last writer to rename the shadow while this reader stays open.
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return nullptr;
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) {
        CloseHandle(handle);
        return nullptr;
    }
    FILE* file = _fdopen(fd, "rb");
    if (file) std::setvbuf(file, nullptr, _IONBF, 0);
    else _close(fd);
    return file;
#else
    return OpenExisting(path, 1);
#endif
}

enum class OpenKind { Plain, Safe, Ios };

struct Handle {
    FILE* file = nullptr;
    std::filesystem::path path;
    int32_t mode = 0;
    std::filesystem::path target;
    bool exclusive = false;
    std::shared_ptr<std::atomic_bool> failed;
};

class Table {
    std::map<int32_t, Handle> handles;
    int32_t nextFd = 100;

    std::optional<NandCommit::Request> Take(const char* who, int32_t fd) {
        auto node = handles.extract(fd);
        if (node.empty()) return std::nullopt;
        auto& handle = node.mapped();
        // earlier closes only flush their own stream. the last writer publishes.
        if (handle.failed) {
            for (const auto& entry : handles) {
                if (entry.second.failed == handle.failed) {
                    handle.target.clear();
                    break;
                }
            }
        }
        return NandCommit::Request{who, handle.file, std::move(handle.path),
                                   std::move(handle.target), handle.mode >= 2, std::move(handle.failed)};
    }

public:
    Handle* Get(int32_t fd) {
        auto it = handles.find(fd);
        return it == handles.end() ? nullptr : &it->second;
    }

    bool InUse(const std::filesystem::path& path) const {
        for (const auto& entry : handles) {
            if (Includes(path, entry.second.path) || Includes(path, entry.second.target)) return true;
        }
        return false;
    }

    int32_t Rename(const std::filesystem::path& from, const std::filesystem::path& to) {
        NandCommit::WaitForPendingCommits();
        if (InUse(from) || InUse(to)) return NAND_RESULT_OPENFD;
        std::error_code ec;
        // ios allows moving a file between directories only under the same name.
        const bool directory = std::filesystem::is_directory(from, ec);
        if (ec) return NAND_RESULT_UNKNOWN;
        if (!directory && from.filename() != to.filename()) return NAND_RESULT_INVALID;
        if (std::filesystem::exists(to, ec) && std::filesystem::is_directory(to, ec) != directory)
            return NAND_RESULT_INVALID;
        std::filesystem::rename(from, to, ec);
        return ec ? NAND_RESULT_UNKNOWN : NAND_RESULT_OK;
    }

    int32_t Open(const std::filesystem::path& path, int32_t mode, OpenKind kind) {
        namespace fs = std::filesystem;
        NandCommit::WaitForPendingCommits();
        const bool safeWrite = kind == OpenKind::Safe && mode >= 2;
        bool seed = kind != OpenKind::Ios && mode >= 2;
        Handle handle;
        handle.path = path;
        handle.mode = mode;
        for (const auto& entry : handles) {
            const auto& live = entry.second;
            if (live.path == path) {
                if (safeWrite || !live.target.empty()) return NAND_RESULT_OPENFD;
                seed = false;
            } else if (live.target == path) {
                if (safeWrite || live.exclusive) return NAND_RESULT_OPENFD;
                if (mode < 2) {
                    // readers follow the file across publication without owning the shadow.
                    handle.file = OpenShadowReader(live.path);
                    if (!handle.file) return NAND_RESULT_ACCESS;
                    break;
                }
                handle.path = live.path;
                handle.target = live.target;
                handle.failed = live.failed;
                seed = false;
                break;
            } else if (Aliases(path, live.path) || Aliases(path, live.target)) {
                // two different spellings must not claim the same scratch file.
                return NAND_RESULT_OPENFD;
            }
        }

        if (seed) {
            std::error_code ec;
            if (!fs::exists(path, ec)) return ec ? NAND_RESULT_ACCESS : NAND_RESULT_NOEXISTS;
            handle.path += ".nandsafe.tmp";
            if (InUse(handle.path)) return NAND_RESULT_OPENFD;
            // a pre-existing shadow may belong to another process or contain recovery data.
            if (!fs::copy_file(path, handle.path, ec)) {
                return ec == std::errc::file_exists ? NAND_RESULT_OPENFD : NAND_RESULT_ACCESS;
            }
            handle.target = path;
            handle.exclusive = safeWrite;
            handle.failed = std::make_shared<std::atomic_bool>(false);
        }

        if (!handle.file) handle.file = OpenExisting(handle.path, mode);
        if (!handle.file) {
            const bool missing = Missing(errno);
            if (seed) {
                std::error_code ec;
                fs::remove(handle.path, ec);
            }
            return missing ? NAND_RESULT_NOEXISTS : NAND_RESULT_ACCESS;
        }
        const int32_t fd = nextFd++;
        handles.emplace(fd, std::move(handle));
        return fd;
    }

    int32_t Close(const char* who, int32_t fd) {
        NandCommit::WaitForPendingCommits();
        const auto request = Take(who, fd);
        return request ? NandCommit::CommitNow(*request) : NAND_RESULT_INVALID;
    }

    std::shared_ptr<NandCommit::Pending> CloseAsync(const char* who, int32_t fd) {
        auto request = Take(who, fd);
        return request ? NandCommit::CommitAsync(std::move(*request)) : nullptr;
    }
};

inline std::optional<int32_t> Read(FILE* file, int32_t mode, void* buffer, uint32_t length) {
    if (mode != 1 && mode != 3) return std::nullopt;
    if (!length) return 0;
    // reset the update stream's write state, and recheck eof after another writer appends.
    if ((mode == 3 || std::feof(file)) && std::fseek(file, 0, SEEK_CUR) != 0) return std::nullopt;
    const auto count = std::fread(buffer, 1, length, file);
    if (count < length && std::ferror(file)) return std::nullopt;
    return static_cast<int32_t>(count);
}

inline std::optional<int32_t> Write(FILE* file, int32_t mode, const void* buffer, uint32_t length) {
    if (mode != 2 && mode != 3) return std::nullopt;
    if (!length) return 0;
    // an update stream needs a positioning operation when switching from read to write.
    if (mode == 3 && std::fseek(file, 0, SEEK_CUR) != 0) return std::nullopt;
    if (std::fwrite(buffer, 1, length, file) != length || std::fflush(file) != 0) return std::nullopt;
    return static_cast<int32_t>(length);
}

inline std::optional<int32_t> SeekTarget(int64_t position, int64_t size, int32_t offset, int32_t whence) {
    if (position < 0 || position > INT32_MAX || size < 0 || size > INT32_MAX) return std::nullopt;
    int64_t target = offset;
    if (whence == 1) target += position;
    else if (whence == 2) target += size;
    else if (whence != 0) return std::nullopt;
    if (target < 0 || target > size) return std::nullopt;
    return static_cast<int32_t>(target);
}

} // namespace NandFile
