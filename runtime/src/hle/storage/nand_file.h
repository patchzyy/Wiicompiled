#pragma once

#include "host_file.h"
#include "nand_commit.h"
#include "nand_settings.h"

#include <algorithm>
#include <map>
#include <optional>
#include <string_view>

#ifdef _WIN32
#include <fcntl.h>
#elif defined(__linux__)
#include <linux/fs.h>
#include <sys/syscall.h>
#endif

// defined in nand_fs.cpp.
void LogNandError(const char* func, const char* fmt, ...);
std::string HostPathText(const std::filesystem::path& path);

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
    NAND_RESULT_MAXDEPTH = -16,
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

// the file system moves whole clusters and keeps the last one.
class ClusterCache {
public:
    static constexpr uint32_t kSize = 0x4000;

    // how many clusters the flash has to move for this.
    uint32_t Touch(int32_t fd, uint32_t offset, uint32_t length) {
        if (length == 0) return 0;
        const uint32_t first = offset / kSize;
        const uint32_t last = (offset + length - 1) / kSize;
        const bool kept = fd == m_fd && first == m_cluster;
        m_fd = fd;
        m_cluster = last;
        return last - first + (kept ? 0 : 1);
    }

private:
    int32_t m_fd = -1;
    uint32_t m_cluster = 0;
};

inline uint8_t SafeOpenStage(uint32_t access) {
    return access == 1 ? 2 : 5;
}

inline uint8_t SafeCloseStage(uint32_t access) {
    return access == 1 ? 7 : 9;
}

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

inline void RenameNoReplace(const std::filesystem::path& from, const std::filesystem::path& to,
                            std::error_code& error) {
    error.clear();
#ifdef _WIN32
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
        error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#elif defined(__linux__)
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) != 0)
        error = std::error_code(errno, std::generic_category());
#elif defined(__APPLE__)
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) != 0)
        error = std::error_code(errno, std::generic_category());
#else
    error = std::make_error_code(std::errc::operation_not_supported);
#endif
#ifndef _WIN32
    // some filesystems have no exclusive rename.
    if (error == std::errc::invalid_argument || error == std::errc::function_not_supported ||
        error == std::errc::operation_not_supported || error == std::errc::not_supported) {
        if (std::filesystem::exists(std::filesystem::symlink_status(to, error))) {
            error = std::make_error_code(std::errc::file_exists);
        } else {
            std::filesystem::rename(from, to, error);
        }
    }
#endif
}

// a save folder and /tmp can be on different mounts. copy beside the target, then publish in one step.
inline std::error_code MoveAcrossMounts(const std::filesystem::path& from, const std::filesystem::path& to) {
    namespace fs = std::filesystem;
    std::error_code ec, ignored;
    const auto scratch = RuntimeNandSettings::CreateScratchDirectory(to.parent_path(), "copy", ec, ".nandmove-");
    if (!scratch) return ec;
    const auto copy = *scratch / to.filename();
    const bool directory = fs::is_directory(from, ec);
    if (!ec) fs::copy(from, copy, fs::copy_options::recursive, ec);
    if (!ec) {
        if (directory) RenameNoReplace(copy, to, ec);
        else fs::rename(copy, to, ec);
    }
    fs::remove_all(*scratch, ignored);
    // the target is complete by now, so a failed removal only leaves a second copy.
    if (!ec) fs::remove_all(from, ignored);
    return ec;
}

// copy every file the target doesn't have yet, and return the first error.
inline std::error_code CopyMissing(const std::filesystem::path& from, const std::filesystem::path& to) {
    namespace fs = std::filesystem;
    std::error_code first, ec;
    fs::recursive_directory_iterator it(from, ec), end;
    while (!ec && it != end) {
        const auto target = to / it->path().lexically_relative(from);
        std::error_code entry;
        if (it->is_symlink(entry)) {
            it.disable_recursion_pending();
        } else if (it->is_directory(entry)) {
            fs::create_directories(target, entry);
        } else if (!entry && !fs::exists(target, entry) && !entry) {
            // an interrupted copy must not look like a finished save.
            auto partial = target;
            partial += ".nandclone";
            if (fs::copy_file(it->path(), partial, fs::copy_options::overwrite_existing, entry))
                RenameNoReplace(partial, target, entry);
            std::error_code ignored;
            if (entry) fs::remove(partial, ignored);
        }
        if (entry && !first) first = entry;
        it.increment(ec);
    }
    return first ? first : ec;
}

inline std::error_code PrepareRedirect(const std::filesystem::path& source,
                                       std::filesystem::path target, bool clone) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (target.empty()) return std::make_error_code(std::errc::invalid_argument);
    if (target.filename().empty()) target = target.parent_path();
    // this file stays beside the save until every file is cloned, so the next launch can finish.
    auto pending = target;
    pending += ".clone-pending";
    const bool exists = fs::exists(target, ec);
    if (ec) return ec;
    if (exists && !fs::is_directory(target, ec)) return ec ? ec : std::make_error_code(std::errc::not_a_directory);
    if (exists && (!clone || !fs::exists(pending, ec))) return ec;
    if (!clone || !fs::exists(source, ec)) {
        if (!ec) fs::create_directories(target, ec);
        return ec;
    }
    const auto resolvedSource = fs::canonical(source, ec);
    if (ec) return ec;
    const auto resolvedTarget = fs::weakly_canonical(target, ec);
    if (ec) return ec;
    if (!fs::is_directory(resolvedSource, ec) || Includes(resolvedSource, resolvedTarget))
        return std::make_error_code(std::errc::invalid_argument);

    fs::create_directories(resolvedTarget.parent_path(), ec);
    if (ec) return ec;
    const int marked = RuntimeHostFile::CreateExclusive(pending);
    if (marked != 0 && marked != EEXIST) return std::error_code(marked, std::generic_category());
    fs::create_directories(target, ec);
    if (!ec) ec = CopyMissing(resolvedSource, target);
    if (!ec) fs::remove(pending, ec);
    return ec;
}

inline bool ValidCreatePermissions(uint32_t perm) {
    return (perm & 0x10) != 0; // owner read
}

inline bool ValidIsfsPath(std::string_view path) {
    return !path.empty() && path.size() < 64 && path.front() == '/' && (path.size() == 1 || path.back() != '/');
}

inline int32_t CheckCreatePath(std::string_view path, bool directory) {
    if (!ValidIsfsPath(path) || path == "/" ||
        !std::all_of(path.begin(), path.end(), [](unsigned char ch) { return ch >= 0x20 && ch <= 0x7e; }))
        return NAND_RESULT_INVALID;
    if (directory && std::count(path.begin(), path.end(), '/') > 8) return NAND_RESULT_MAXDEPTH;
    return NAND_RESULT_OK;
}

inline int32_t CreateEntry(const std::filesystem::path& path, bool directory) {
    namespace fs = std::filesystem;
    if (path.empty()) return NAND_RESULT_INVALID;
    std::error_code ec;
    if (!fs::is_directory(path.parent_path(), ec)) {
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
            return NAND_RESULT_UNKNOWN;
        return NAND_RESULT_NOEXISTS;
    }
    if (fs::exists(path, ec)) return NAND_RESULT_EXISTS;
    if (directory) {
        if (fs::create_directory(path, ec)) return NAND_RESULT_OK;
        return !ec || ec == std::errc::file_exists ? NAND_RESULT_EXISTS : NAND_RESULT_UNKNOWN;
    }
    const int result = RuntimeHostFile::CreateExclusive(path);
    if (result == EEXIST) return NAND_RESULT_EXISTS;
    return result == 0 ? NAND_RESULT_OK : NAND_RESULT_UNKNOWN;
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
    bool written = false;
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
        std::error_code ec;
        if (!std::filesystem::exists(from, ec) || !std::filesystem::is_directory(to.parent_path(), ec))
            return NAND_RESULT_NOEXISTS;
        if (InUse(from) || InUse(to)) return NAND_RESULT_OPENFD;
        // ios allows moving a file between directories only under the same name.
        const bool directory = std::filesystem::is_directory(from, ec);
        if (ec) return NAND_RESULT_UNKNOWN;
        if (!directory && from.filename() != to.filename()) return NAND_RESULT_INVALID;
        // a file replaces an older one. the sdk's safe close depends on it.
        if (std::filesystem::exists(to, ec)) {
            if (std::filesystem::is_directory(to, ec) != directory) return NAND_RESULT_INVALID;
            if (directory) return NAND_RESULT_EXISTS;
        }
        std::filesystem::rename(from, to, ec);
        if (ec == std::errc::cross_device_link) ec = MoveAcrossMounts(from, to);
        if (!ec) return NAND_RESULT_OK;
        LogNandError("Rename", "'%s' -> '%s' failed: %s", HostPathText(from).c_str(), HostPathText(to).c_str(),
                     ec.message().c_str());
        return NAND_RESULT_UNKNOWN;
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

inline std::optional<int32_t> Write(Handle& handle, const void* buffer, uint32_t length) {
    const auto moved = Write(handle.file, handle.mode, buffer, length);
    if (moved && *moved > 0) handle.written = true;
    return moved;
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
