// Durable close of NAND handles. The flush + atomic replace can take 100+ ms, so async closes
// run it on one FIFO worker thread instead of the game thread.

#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>

namespace NandCommit {

enum class Storage { Persistent, Temporary };

struct Request {
    const char* who = "";
    FILE* file = nullptr;              // closed by the commit
    std::filesystem::path path;        // the handle's file (scratch file of a shadow)
    std::filesystem::path commitPath;  // non-empty: atomically replace this with `path`
    bool writable = false;
    std::shared_ptr<std::atomic_bool> failed; // shared by all streams on this shadow
    Storage storage = Storage::Persistent;
};

// Flush, close and publish. On failure the shadow is dropped, the target is untouched and a
// negative NAND result is returned.
int32_t CommitNow(const Request& request) noexcept;

struct Pending {
    std::atomic<bool> done{false};
    int32_t result = 0; // valid once `done` is true
};

// Runs CommitNow on the worker, in submission order.
std::shared_ptr<Pending> CommitAsync(Request request);

// Blocks until every submitted commit has finished; also run at exit.
void WaitForPendingCommits() noexcept;

} // namespace NandCommit
