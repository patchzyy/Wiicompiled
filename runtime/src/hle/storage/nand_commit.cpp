
#include "nand_commit.h"
#include "netplay_clock.h"
#include "netplay_config.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <cstdlib>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

// Defined in nand_fs.cpp.
void LogNandError(const char* func, const char* fmt, ...);
std::string HostPathText(const std::filesystem::path& path);

namespace NandCommit {
namespace {

// NANDResult values (nand_file.h).
constexpr int32_t kResultOk = 0;
constexpr int32_t kResultUnknown = -64;

bool RemoveFile(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::remove(path, ec) && !ec;
}

bool FlushFile(FILE* file, Storage storage) {
    // a previous write or flush may already have failed with the buffer now empty.
    if (!file || std::ferror(file)) {
        return false;
    }
    if (std::fflush(file) != 0) {
        return false;
    }
    // a session nand is discarded at exit. still check write errors before publication.
    if (storage == Storage::Temporary) return true;
#ifdef _WIN32
    const int osFd = _fileno(file);
    if (osFd < 0) {
        return false;
    }
    return _commit(osFd) == 0;
#else
    const int osFd = fileno(file);
    if (osFd < 0) {
        return false;
    }
    return fsync(osFd) == 0;
#endif
}

// Replace `targetPath` with `tempPath` in one step. Either the old or the new contents
// survive a crash; there is no window where the target is truncated or partial.
bool AtomicReplaceHostFile(const char* who, const std::filesystem::path& tempPath,
                           const std::filesystem::path& targetPath, Storage storage) {
#ifdef _WIN32
    const DWORD flags = MOVEFILE_REPLACE_EXISTING | (storage == Storage::Persistent ? MOVEFILE_WRITE_THROUGH : 0);
    if (MoveFileExW(tempPath.c_str(), targetPath.c_str(), flags)) {
        return true;
    }
    LogNandError(who, "ERROR: MoveFileEx('%s' -> '%s') failed (err=%lu)",
            HostPathText(tempPath).c_str(), HostPathText(targetPath).c_str(),
            static_cast<unsigned long>(GetLastError()));
    return false;
#else
    std::error_code ec;
    std::filesystem::rename(tempPath, targetPath, ec);
    if (ec) {
        LogNandError(who, "ERROR: rename('%s' -> '%s') failed",
                HostPathText(tempPath).c_str(), HostPathText(targetPath).c_str());
        return false;
    }
    if (storage == Storage::Temporary) return true;
    // Durably record the directory entry so the rename itself survives a crash.
    const std::string directory = targetPath.parent_path().string();
    const int dirFd = open(directory.c_str(), O_RDONLY);
    if (dirFd >= 0) {
        fsync(dirFd);
        close(dirFd);
    }
    return true;
#endif
}

struct Job {
    Request request;
    std::shared_ptr<Pending> pending;
};

struct Worker {
    std::mutex mutex;
    std::condition_variable work;
    std::condition_variable idle;
    std::deque<Job> jobs;
    std::atomic<size_t> outstanding{0}; // submitted, not finished
};

// Leaked: the detached worker outlives static destruction.
Worker& TheWorker() {
    static Worker* worker = new Worker;
    return *worker;
}

void WorkerMain(Worker* worker) {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(worker->mutex);
            worker->work.wait(lock, [worker] { return !worker->jobs.empty(); });
            job = std::move(worker->jobs.front());
            worker->jobs.pop_front();
        }
        job.pending->result = CommitNow(job.request);
        job.pending->done.store(true, std::memory_order_release);
        {
            std::lock_guard lock(worker->mutex);
            worker->outstanding.fetch_sub(1, std::memory_order_acq_rel);
        }
        worker->idle.notify_all();
    }
}

void DrainAtExit() { WaitForPendingCommits(); }

bool StartWorker() {
    static const bool started = [] {
        try {
            std::thread(WorkerMain, &TheWorker()).detach();
        } catch (const std::system_error&) {
            return false;
        }
        std::atexit(DrainAtExit); // exit() paths; ExitProcess callers drain themselves
        return true;
    }();
    return started;
}

} // namespace

int32_t CommitNow(const Request& request) noexcept {
    const bool needsCommit = !request.commitPath.empty();

    // Only writable handles get the fsync: _commit/FlushFileBuffers fails on a handle that
    // was opened read-only.
    const bool flushed = !request.writable || FlushFile(request.file, request.storage);
    const bool closed = request.file && std::fclose(request.file) == 0;
    if ((!flushed || !closed) && request.failed) request.failed->store(true);
    const bool failed = !flushed || !closed || (request.failed && request.failed->load());

    if (!needsCommit) {
        if (failed) {
            LogNandError(request.who, "ERROR: flush of '%s' failed", HostPathText(request.path).c_str());
            return kResultUnknown;
        }
        return kResultOk;
    }

    if (failed) {
        LogNandError(request.who, "ERROR: flush of '%s' failed, discarding it and leaving '%s' untouched",
                HostPathText(request.path).c_str(), HostPathText(request.commitPath).c_str());
        RemoveFile(request.path);
        return kResultUnknown;
    }

    if (!AtomicReplaceHostFile(request.who, request.path, request.commitPath, request.storage)) {
        RemoveFile(request.path);
        return kResultUnknown;
    }

    return kResultOk;
}

std::shared_ptr<Pending> CommitAsync(Request request) {
    auto pending = std::make_shared<Pending>();
    // keep the queued guest callback, but don't let host io reorder its completion.
    if (RuntimeConfigFile::NetplayRequested() || Netplay::Clock::Enabled() || !StartWorker()) {
        pending->result = CommitNow(request);
        pending->done.store(true, std::memory_order_release);
        return pending;
    }
    Worker& worker = TheWorker();
    {
        std::lock_guard lock(worker.mutex);
        worker.jobs.push_back({std::move(request), pending});
        worker.outstanding.fetch_add(1, std::memory_order_acq_rel);
    }
    worker.work.notify_one();
    return pending;
}

void WaitForPendingCommits() noexcept {
    Worker& worker = TheWorker();
    if (worker.outstanding.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::unique_lock lock(worker.mutex);
    worker.idle.wait(lock, [&worker] { return worker.outstanding.load(std::memory_order_acquire) == 0; });
}

} // namespace NandCommit
