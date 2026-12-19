#include "nand_commit.h"

#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

// Provided by nand_fs.cpp in the runtime.
void LogNandError(const char* func, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::fprintf(stderr, "[%s] ", func);
    std::vfprintf(stderr, fmt, args);
    std::fprintf(stderr, "\n");
    va_end(args);
}
std::string HostPathText(const fs::path& path) { return path.string(); }

static void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

static void WriteFile(const fs::path& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

static std::string ReadFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// An unflushed write-mode shadow of `target` holding `bytes`, as NANDOpen builds it.
static NandCommit::Request ShadowClose(const fs::path& target, const std::string& bytes) {
    WriteFile(target, "old");
    NandCommit::Request request;
    request.who = "test";
    request.path = fs::path(target.native() + fs::path(".nandsafe.tmp").native());
    request.commitPath = target;
    request.writable = true;
    request.file = std::fopen(request.path.string().c_str(), "w+b");
    Require(request.file != nullptr, "scratch open failed");
    std::fwrite(bytes.data(), 1, bytes.size(), request.file);
    return request;
}

// The async result arrives once the commit is done, and a reopen after the wait (what every
// NAND path operation does) sees the committed data.
static void AsyncCloseThenReopen(const fs::path& root) {
    const fs::path target = root / "play_rec.dat";
    const std::string payload(1 << 20, 'x');
    const auto pending = NandCommit::CommitAsync(ShadowClose(target, payload));
    NandCommit::WaitForPendingCommits();
    Require(pending->done.load(std::memory_order_acquire) && pending->result == 0, "result delivered");
    Require(ReadFile(target) == payload, "reopen sees the committed data");
}

// Commits queued right before exit() still land (durability as with the old synchronous close).
static int ExitChild(const fs::path& root) {
    for (int i = 0; i < 16; ++i) {
        NandCommit::CommitAsync(ShadowClose(root / std::to_string(i), std::string(256 * 1024, char('a' + i))));
    }
    std::exit(0);
}

static void DrainOnExit(const char* self, const fs::path& root) {
    std::string command = "\"" + std::string(self) + "\" exit-child \"" + root.string() + "\"";
#ifdef _WIN32
    command = "\"" + command + "\""; // cmd.exe strips the outer pair
#endif
    Require(std::system(command.c_str()) == 0, "exit child ran");
    for (int i = 0; i < 16; ++i) {
        Require(ReadFile(root / std::to_string(i)) == std::string(256 * 1024, char('a' + i)), "drained at exit");
    }
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "exit-child") {
        return ExitChild(argv[2]);
    }
    const fs::path root = fs::temp_directory_path() /
        ("wiicomp-nand-commit-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int status = 0;
    try {
        fs::create_directories(root);
        AsyncCloseThenReopen(root);
        DrainOnExit(argv[0], root);
        std::cout << "nand commit tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << "\n";
        status = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return status;
}
