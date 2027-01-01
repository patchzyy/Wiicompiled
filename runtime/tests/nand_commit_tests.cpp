#include "nand_commit.h"
#include "netplay_config.h"
#include "../src/hle/storage/nand_file.h"
#include "../src/hle/storage/nand_usage.h"

#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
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

static void FileAccessModes(const fs::path& root) {
    const auto path = root / "test.dat";
    Require(!NandFile::ValidCreatePermissions(0) && !NandFile::ValidCreatePermissions(0x20) &&
            NandFile::ValidCreatePermissions(0x10) && NandFile::ValidCreatePermissions(0x30),
            "nand creation requires owner read access");
    Require(NandFile::Includes(root / "a", root / "a" / "save") &&
            NandFile::Includes(root / "a", root / "a") &&
            !NandFile::Includes(root / "a", root / "ab" / "save") &&
            !NandFile::Includes(root / "a", root) && !NandFile::Includes(root / "a", {}),
            "open file and directory containment must use complete path components");
    using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
    for (uint32_t mode : {1u, 2u, 3u}) {
        File file(NandFile::OpenExisting(path, mode), std::fclose);
        Require(!file && !fs::exists(path), "open created a missing file");
    }
    WriteFile(path, "abcd");
    for (uint32_t mode : {1u, 2u, 3u}) {
        File file(NandFile::OpenExisting(path / "child", mode), std::fclose);
        Require(!file && NandFile::Missing(errno), "non-directory parent did not report missing");
    }
    Require(RuntimeHostFile::CreateExclusive(path) == EEXIST && ReadFile(path) == "abcd",
            "duplicate create replaced the save");
    char buffer[8]{};
    {
        File file(NandFile::OpenExisting(path, 2), std::fclose);
        Require(file && !NandFile::Read(file.get(), 2, buffer, 1), "write-only handle allowed a read");
        Require(NandFile::Write(file.get(), 2, "x", 1) == 1, "write failed");
    }
    Require(ReadFile(path) == "xbcd", "write open truncated the save or a rejected read moved the cursor");
    {
        File file(NandFile::OpenExisting(path, 1), std::fclose);
        Require(file && !NandFile::Write(file.get(), 1, "y", 1), "read-only handle allowed a write");
        Require(NandFile::Read(file.get(), 1, buffer, sizeof(buffer)) == 4, "short read at eof failed");
        Require(NandFile::Read(file.get(), 1, buffer, 1) == 0, "eof must return zero");
    }
    {
        File file(NandFile::OpenExisting(path, 3), std::fclose);
        Require(file && NandFile::Read(file.get(), 3, buffer, 1) == 1, "read/write open failed");
        Require(NandFile::Write(file.get(), 3, "z", 1) == 1, "write after read failed");
        Require(NandFile::Read(file.get(), 3, buffer, 1) == 1 && buffer[0] == 'c',
                "read after write lost the update stream position");
    }
    Require(ReadFile(path) == "xzcd", "read/write cursor lost");
}

static void CreateRules(const fs::path& root) {
    using namespace NandFile;
    Require(ValidIsfsPath("/") && ValidIsfsPath("/tmp") && !ValidIsfsPath("") &&
            !ValidIsfsPath("tmp") && !ValidIsfsPath("/tmp/"), "wrong isfs path shape");
    Require(ValidIsfsPath("/" + std::string(62, 'a')) && !ValidIsfsPath("/" + std::string(63, 'a')),
            "isfs path must fit with a terminator");
    Require(CheckCreatePath("/", false) == NAND_RESULT_INVALID &&
            CheckCreatePath("/tmp/a\nb", false) == NAND_RESULT_INVALID &&
            CheckCreatePath("/tmp/\x7f", true) == NAND_RESULT_INVALID, "invalid create path accepted");
    Require(CheckCreatePath("/1/2/3/4/5/6/7/8", true) == NAND_RESULT_OK &&
            CheckCreatePath("/1/2/3/4/5/6/7/8/9", true) == NAND_RESULT_MAXDEPTH &&
            CheckCreatePath("/1/2/3/4/5/6/7/8/9", false) == NAND_RESULT_OK, "wrong directory depth limit");
    const auto parent = root / "create";
    const auto child = parent / "save";
    Require(CreateEntry(child, false) == NAND_RESULT_NOEXISTS &&
            CreateEntry(child, true) == NAND_RESULT_NOEXISTS && !fs::exists(parent),
            "create made a missing parent");
    Require(CreateEntry(parent, true) == NAND_RESULT_OK && CreateEntry(parent, true) == NAND_RESULT_EXISTS &&
            CreateEntry(parent, false) == NAND_RESULT_EXISTS && CreateEntry(child, false) == NAND_RESULT_OK,
            "existing directory or file creation failed");
    WriteFile(child, "keep");
    Require(CreateEntry(child, false) == NAND_RESULT_EXISTS && CreateEntry(child, true) == NAND_RESULT_EXISTS &&
            CreateEntry(child / "entry", false) == NAND_RESULT_NOEXISTS && ReadFile(child) == "keep",
            "create replaced an existing file or used it as a parent");
}

static void RedirectCloning(const fs::path& root) {
    const auto source = root / "source";
    const auto redirect = root / "redirect" / "data";
    fs::create_directories(source / "nested");
    WriteFile(source / "nested" / "save", "original");
    WriteFile(source / "banner.bin", "banner");
    Require(!NandFile::PrepareRedirect(source, redirect, true) &&
            ReadFile(redirect / "nested" / "save") == "original" &&
            ReadFile(redirect / "banner.bin") == "banner", "first redirect did not clone the full save");
    fs::remove(redirect / "banner.bin");
    WriteFile(redirect / "nested" / "save", "changed");
    Require(!NandFile::PrepareRedirect(source, redirect, true) && !fs::exists(redirect / "banner.bin") &&
            ReadFile(redirect / "nested" / "save") == "changed" &&
            ReadFile(source / "nested" / "save") == "original", "redirect restored deleted or modified files");
    const auto empty = root / "empty";
    Require(!NandFile::PrepareRedirect(source, empty, false) && fs::is_empty(empty) &&
            !NandFile::PrepareRedirect(source, empty, true) && fs::is_empty(empty),
            "existing or clone-disabled redirect inherited data");
    Require(NandFile::PrepareRedirect(source, source / "inside", true) && !fs::exists(source / "inside"),
            "redirect cloned into its own source");
    Require(NandFile::PrepareRedirect(source, source / "banner.bin", true) &&
            ReadFile(source / "banner.bin") == "banner", "redirect replaced an existing file");
    const auto fresh = root / "fresh";
    Require(!NandFile::PrepareRedirect(root / "absent", fresh, true) && fs::is_empty(fresh),
            "redirect with no original save failed");
    // a file that can't be cloned doesn't stop the others, and the next launch tries it again.
    const auto resumed = root / "resumed";
    const auto obstacle = resumed / "banner.bin.nandclone";
    fs::create_directories(obstacle / "taken");
    WriteFile(root / "resumed.clone-pending", "");
    Require(NandFile::PrepareRedirect(source, resumed, true) &&
            ReadFile(resumed / "nested" / "save") == "original" && !fs::exists(resumed / "banner.bin"),
            "one bad file stopped the rest of the save from being cloned");
    fs::remove_all(obstacle);
    WriteFile(resumed / "nested" / "save", "played");
    Require(!NandFile::PrepareRedirect(source, resumed, true) && ReadFile(resumed / "banner.bin") == "banner" &&
            ReadFile(resumed / "nested" / "save") == "played" && !fs::exists(root / "resumed.clone-pending"),
            "an unfinished clone was not completed on the next launch");
    fs::remove(resumed / "banner.bin");
    Require(!NandFile::PrepareRedirect(source, resumed, true) && !fs::exists(resumed / "banner.bin"),
            "a finished clone restored a deleted file");
    std::error_code ec;
    NandFile::RenameNoReplace(redirect, fresh, ec);
    Require(ec && fs::is_empty(fresh) && ReadFile(redirect / "nested" / "save") == "changed",
            "publishing a clone replaced another launch's directory");
}

static void DirectoryUsage(const fs::path& root) {
    const auto nand = root / "usage";
    const auto data = nand / "data";
    fs::create_directories(data / "sub");
    WriteFile(nand / "host.bin", "host");
    WriteFile(data / "empty", "");
    WriteFile(data / "small", "a");
    WriteFile(data / "sub" / "exact", std::string(0x4000, 'b'));
    WriteFile(data / "sub" / "large", std::string(0x4001, 'c'));
    WriteFile(data / "large.nandsafe.tmp", "scratch");
    const auto names = NandUsage::ReadDirectory(data, false);
    Require(names && *names == std::vector<std::string>{"sub", "small", "empty"},
            "wrong directory order or host shadow exposed");
    const auto top = NandUsage::ReadDirectory(nand, true);
    Require(top && *top == std::vector<std::string>{"data"}, "root listing exposed host files");
    const auto usage = NandUsage::Measure(data, false);
    Require(usage && usage->clusters == 4 && usage->inodes == 6, "wrong directory usage");
    const auto total = NandUsage::Measure(nand, true);
    Require(total && total->Stats() == std::array<uint32_t, 7>{0x4000, 0x7bbc, 4, 0, 0x300, 0x17f8, 7},
            "wrong nand stats or host-only files counted");
    Require(!NandUsage::Measure(nand / "missing", false), "missing directory treated as empty");
    Require(!NandUsage::Measure(data / "small", false), "file treated as a directory");
    const auto session = nand / "tmp" / ".wiicompiled-test";
    fs::create_directories(session);
    WriteFile(nand / "tmp" / "old", "previous boot");
    WriteFile(session / "banner.bin", std::string(0x4001, 'd'));
    const auto current = NandUsage::Measure(nand, true, session);
    Require(current && current->clusters == 6 && current->inodes == 9, "wrong session temp usage");
}

static void ConcurrentSaveHandles(const fs::path& root) {
    using NandFile::OpenKind;
    Require(NandFile::SafeOpenStage(1) == 2 && NandFile::SafeCloseStage(1) == 7,
            "wrong safe read stages");
    for (uint32_t mode : {2u, 3u}) {
        Require(NandFile::SafeOpenStage(mode) == 5 && NandFile::SafeCloseStage(mode) == 9,
                "wrong safe write stages");
    }
    for (uint8_t mark = 0; mark <= 6; ++mark) {
        for (uint8_t mode = 0; mode <= 4; ++mode) {
            const auto closed = NandFile::SafeClosedFlag(mark, mode);
            const bool valid = mark == 3 && mode >= 1 && mode <= 3;
            Require(valid ? closed == 4 : !closed, "wrong safe close mark or access mode");
        }
    }
    const auto target = root / "shared";
    const auto other = root / "other";
    NandFile::Table table;
    WriteFile(other, "untouched");
    for (bool reverse : {false, true}) {
        WriteFile(target, "abcd");
        int first = table.Open(target, 3, OpenKind::Plain);
        int second = table.Open(target, 2, OpenKind::Plain);
        Require(first >= 0 && second >= 0 && first != second, "concurrent opens failed");
        auto* a = table.Get(first)->file;
        auto* b = table.Get(second)->file;
        Require(NandFile::Write(*table.Get(first), nullptr, 0) == 0 && !table.Get(first)->written,
                "an unused writable descriptor incurred a file table write");
        Require(std::fseek(b, 2, SEEK_SET) == 0 && NandFile::Write(*table.Get(second), "Y", 1) == 1 &&
                table.Get(second)->written && !table.Get(first)->written &&
                NandFile::Write(*table.Get(first), "X", 1) == 1 && table.Get(first)->written,
                "independent writes failed");
        char bytes[3]{};
        Require(std::ftell(a) == 1 && std::ftell(b) == 3, "writers lost independent cursors");
        Require(NandFile::Read(a, 3, bytes, 3) == 3, "short read after write");
        Require(std::string(bytes, 3) == "bYd", "read missed a concurrent write");
        Require(table.Open(target, 3, OpenKind::Safe) == NAND_RESULT_OPENFD, "safe open stole plain shadow");
        Require(table.Rename(other, target) == NAND_RESULT_OPENFD && ReadFile(other) == "untouched",
                "rename replaced an active save");
        if (reverse) std::swap(first, second);
        const auto pending = table.CloseAsync("test", first);
        Require(pending && table.Close("test", second) == NAND_RESULT_OK && pending->done.load() &&
                pending->result == NAND_RESULT_OK, "shared save failed to close");
        Require(ReadFile(target) == "XbYd", "one writer replaced the other's changes");
    }
    const int safe = table.Open(target, 3, OpenKind::Safe);
    Require(safe >= 0 && NandFile::Write(table.Get(safe)->file, 3, "S", 1) == 1, "safe write failed");
    for (auto kind : {OpenKind::Plain, OpenKind::Safe, OpenKind::Ios}) {
        Require(table.Open(target, 2, kind) == NAND_RESULT_OPENFD, "conflicting writer accepted");
    }
    Require(table.Close("test", safe) == NAND_RESULT_OK && ReadFile(target) == "SbYd",
            "overlapping open damaged live scratch");

    const int writer = table.Open(target, 3, OpenKind::Plain);
    const int ios = table.Open(target, 2, OpenKind::Ios);
    Require(writer >= 0 && ios >= 0 && NandFile::Write(table.Get(ios)->file, 2, "I", 1) == 1,
            "ios did not join a plain write");
    auto* reader = table.Get(writer)->file;
    auto* appender = table.Get(ios)->file;
    char byte = 0;
    Require(std::fseek(reader, 0, SEEK_END) == 0 && NandFile::Read(reader, 3, &byte, 1) == 0 &&
            std::fseek(appender, 0, SEEK_END) == 0 && NandFile::Write(appender, 2, "!", 1) == 1 &&
            NandFile::Read(reader, 3, &byte, 1) == 1 && byte == '!', "eof hid an appended byte");
    const auto a = table.CloseAsync("test", writer);
    const auto b = table.CloseAsync("test", ios);
    NandCommit::WaitForPendingCommits();
    Require(a && b && a->result == 0 && b->result == 0 && ReadFile(target) == "IbYd!",
            "queued closes lost an ios write");
}

static void PublishWithReaderOpen(const fs::path& root) {
    using NandFile::OpenKind;
    NandFile::Table table;
    const auto target = root / "reader";
    for (bool async : {false, true}) {
        WriteFile(target, "old");
        const int writer = table.Open(target, 2, OpenKind::Plain);
        const int reader = table.Open(target, 1, async ? OpenKind::Ios : OpenKind::Plain);
        const int metadata = table.Open(target, 0, OpenKind::Ios);
        Require(writer >= 0 && reader >= 0 && metadata >= 0 &&
                NandFile::Write(table.Get(writer)->file, 2, "new", 3) == 3,
                "reader setup failed");
        char bytes[3]{};
        Require(NandFile::Read(table.Get(reader)->file, 1, bytes, 1) == 1 && bytes[0] == 'n',
                "reader missed the pending write");
        if (async) {
            const auto pending = table.CloseAsync("test", writer);
            NandCommit::WaitForPendingCommits();
            Require(pending && pending->result == 0, "async close failed with active reader");
        } else {
            Require(table.Close("test", writer) == 0, "sync close failed with active reader");
        }
        Require(ReadFile(target) == "new" && !fs::exists(root / "reader.nandsafe.tmp"),
                "writer reported success without publishing");
        Require(table.InUse(target) && NandFile::Read(table.Get(reader)->file, 1, bytes + 1, 2) == 2 &&
                std::string(bytes, 3) == "new", "publication invalidated the reader or its position");
        Require(table.Close("test", metadata) == 0 && table.Close("test", reader) == 0 &&
                !table.InUse(target), "reader close failed");
    }
}

static void RenameRules(const fs::path& root) {
    NandFile::Table table;
    const auto src = root / "first";
    const auto dst = root / "second";
    fs::create_directories(src);
    fs::create_directories(dst);
    WriteFile(src / "save", "data");
    const int reader = table.Open(src / "save", 1, NandFile::OpenKind::Plain);
    Require(reader >= 0 && table.InUse(src / ".") && !table.InUse(dst / "."),
            "directory alias missed a live descendant or matched its sibling");
    Require(table.Close("test", reader) == NAND_RESULT_OK, "rename reader close failed");
    Require(table.Rename(src / "save", dst / "other") == NAND_RESULT_INVALID &&
            !fs::exists(dst / "other"), "file rename changed the basename");
    Require(table.Rename(src / "save", dst / "save") == NAND_RESULT_OK &&
            ReadFile(dst / "save") == "data", "same-name file move failed");
    fs::create_directory(src / "save");
    Require(table.Rename(dst / "save", src / "save") == NAND_RESULT_INVALID,
            "file replaced a directory");
    Require(table.Rename(src / "save", src / "renamed") == NAND_RESULT_OK,
            "directory rename was rejected");

    // a game writes its banner to /tmp and moves it over the last one on every save.
    for (const char* banner : {"first save", "second"}) {
        WriteFile(src / "save", banner);
        Require(table.Rename(src / "save", dst / "save") == NAND_RESULT_OK && !fs::exists(src / "save") &&
                ReadFile(dst / "save") == banner, "file move did not replace the older file");
    }
    Require(table.Rename(src / "save", dst / "save") == NAND_RESULT_NOEXISTS && ReadFile(dst / "save") == "second",
            "a missing source removed the target");
    Require(table.Rename(dst / "save", root / "absent" / "save") == NAND_RESULT_NOEXISTS &&
            !fs::exists(root / "absent"), "rename made a missing parent");
    WriteFile(src / "save", "new");
    const int open = table.Open(dst / "save", 1, NandFile::OpenKind::Ios);
    Require(open >= 0 && table.Rename(src / "save", dst / "save") == NAND_RESULT_OPENFD &&
            table.Close("test", open) == NAND_RESULT_OK && ReadFile(dst / "save") == "second",
            "rename replaced an open file");
    fs::create_directories(src / "tree");
    fs::create_directories(dst / "tree");
    WriteFile(dst / "tree" / "keep", "kept");
    Require(table.Rename(src / "tree", dst / "tree") == NAND_RESULT_EXISTS && fs::exists(src / "tree") &&
            ReadFile(dst / "tree" / "keep") == "kept", "directory rename replaced another directory");

    Require(!NandFile::MoveAcrossMounts(src / "save", dst / "save") && !fs::exists(src / "save") &&
            ReadFile(dst / "save") == "new", "copied file did not replace the older file");
    Require(NandFile::MoveAcrossMounts(src / "tree", dst / "tree") && fs::exists(src / "tree") &&
            ReadFile(dst / "tree" / "keep") == "kept", "copied directory replaced another directory");
    Require(!NandFile::MoveAcrossMounts(dst / "tree", src / "moved") && !fs::exists(dst / "tree") &&
            ReadFile(src / "moved" / "keep") == "kept", "copied directory lost its files");
    for (const auto& directory : {src, dst}) {
        for (const auto& entry : fs::directory_iterator(directory)) {
            Require(entry.path().filename().string().rfind(".nandmove-", 0) != 0, "copy left its scratch directory");
        }
    }
}

static void ScratchCollisions(const fs::path& root) {
    using NandFile::OpenKind;
    NandFile::Table owner, other;
    const auto target = root / "collision";
    const auto scratch = root / "collision.nandsafe.tmp";
    WriteFile(target, "old");
    WriteFile(scratch, "unrelated");
    for (auto kind : {OpenKind::Plain, OpenKind::Safe}) {
        Require(other.Open(target, 3, kind) < 0 && ReadFile(scratch) == "unrelated" &&
                ReadFile(target) == "old", "open replaced an existing file at the scratch path");
    }

    const auto active = root / "active";
    WriteFile(active, "old");
    const int fd = owner.Open(active, 3, OpenKind::Safe);
    Require(fd >= 0 && NandFile::Write(owner.Get(fd)->file, 3, "new", 3) == 3, "safe write failed");
    Require(other.Open(active, 2, OpenKind::Plain) < 0 && other.Open(active, 3, OpenKind::Safe) < 0,
            "a second descriptor table claimed a live shadow");
    Require(owner.Close("test", fd) == 0 && ReadFile(active) == "new", "live shadow was lost");
}

static void FailedCloseCannotBeRetriedAsSuccess(const fs::path& root) {
    NandFile::Table table;
    for (bool async : {false, true}) {
        const auto target = root / (async ? "async" : "sync");
        auto backup = target;
        backup += ".old";
        WriteFile(target, "old");
        const int fd = table.Open(target, 2, NandFile::OpenKind::Plain);
        Require(fd >= 0 && NandFile::Write(table.Get(fd)->file, 2, "new", 3) == 3, "shadow setup failed");
        // a file cannot atomically replace a directory.
        fs::rename(target, backup);
        fs::create_directory(target);
        if (async) {
            const auto pending = table.CloseAsync("test", fd);
            NandCommit::WaitForPendingCommits();
            Require(pending && pending->done.load() && pending->result < 0, "failed async publication succeeded");
        } else {
            Require(table.Close("test", fd) < 0, "failed sync publication succeeded");
        }
        Require(!table.Get(fd) && table.Close("test", fd) == NAND_RESULT_INVALID && !table.CloseAsync("test", fd),
                "retired descriptor reported a successful retry");
        Require(ReadFile(backup) == "old" && fs::is_directory(target), "publication changed the original");
    }
}

static void FileSeekBounds() {
    using NandFile::SeekTarget;
    Require(SeekTarget(2, 4, 4, 0) == 4, "seek to eof rejected");
    Require(SeekTarget(2, 4, -2, 1) == 0, "relative seek to start rejected");
    Require(SeekTarget(2, 4, -1, 2) == 3, "seek from end rejected");
    Require(!SeekTarget(2, 4, 0, 3), "unknown whence accepted");
    Require(!SeekTarget(2, 4, -3, 1), "seek before start accepted");
    Require(!SeekTarget(2, 4, 1, 2), "seek past eof accepted");
    Require(!SeekTarget(INT32_MAX, INT32_MAX, 1, 1), "overflowing seek accepted");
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

#ifndef _WIN32
static void FailedWriteKeepsOriginal(const fs::path& root) {
    auto request = ShadowClose(root / "original", "partial");
    Require(std::fclose(request.file) == 0, "scratch close failed");
    request.file = std::fopen(request.path.c_str(), "rb");
    Require(request.file && !NandFile::Write(request.file, 2, "x", 1) && std::ferror(request.file),
            "failed to induce a write error");
    Require(NandCommit::CommitNow(request) < 0, "failed write committed");
    Require(ReadFile(request.commitPath) == "old", "failed write replaced original");

    NandFile::Table table;
    const auto target = root / "shared-error";
    WriteFile(target, "old");
    const int first = table.Open(target, 2, NandFile::OpenKind::Plain);
    const int last = table.Open(target, 2, NandFile::OpenKind::Plain);
    Require(first >= 0 && last >= 0 && NandFile::Write(table.Get(last)->file, 2, "new", 3) == 3,
            "shared error setup failed");
    auto* stream = table.Get(first);
    stream->file = std::freopen(stream->path.c_str(), "rb", stream->file);
    Require(stream->file && !NandFile::Write(stream->file, 2, "x", 1) && std::ferror(stream->file),
            "failed to induce a shared write error");
    const auto failed = table.CloseAsync("test", first);
    const auto final = table.CloseAsync("test", last);
    NandCommit::WaitForPendingCommits();
    Require(failed && final && failed->result < 0 && final->result < 0 && ReadFile(target) == "old",
            "last close published a previously failed write");
}
#endif

// Commits queued right before exit() still land (durability as with the old synchronous close).
static int ExitChild(const fs::path& root) {
    for (int i = 0; i < 16; ++i) {
        NandCommit::CommitAsync(ShadowClose(root / std::to_string(i), std::string(256 * 1024, char('a' + i))));
    }
    std::exit(0);
}

static void TemporarySaves(const fs::path& root) {
    using NandFile::OpenKind;
    constexpr auto temporary = NandCommit::Storage::Temporary;
    NandFile::Table table;
    const auto path = root / "session.bin";
    const auto shadow = root / "session.bin.nandsafe.tmp";
    WriteFile(path, "abcdef");
    const auto writer = table.Open(path, 3, OpenKind::Plain, temporary);
    Require(writer >= 0 && !fs::exists(shadow) && table.Get(writer)->target.empty(),
            "plain session open copied the file");
    const auto reader = table.Open(path, 1, OpenKind::Ios, temporary);
    Require(reader >= 0 && table.Open(path, 2, OpenKind::Safe, temporary) == NAND_RESULT_OPENFD,
            "exclusive session writer stole an open file");
    char buffer[6]{};
    Require(NandFile::Write(*table.Get(writer), "x", 1) == 1 &&
            NandFile::Read(table.Get(reader)->file, 1, buffer, 6) == 6 &&
            std::string_view(buffer, 6) == "xbcdef", "session reader missed a plain write");
    Require(table.Close("read", reader) == 0 && table.Close("write", writer) == 0, "plain session close failed");
    const auto safe = table.Open(path, 3, OpenKind::Safe, temporary);
    Require(safe >= 0 && fs::exists(shadow) && table.Open(path, 1, OpenKind::Plain, temporary) == NAND_RESULT_OPENFD,
            "session safe open lost its private shadow");
    Require(NandFile::Write(*table.Get(safe), "y", 1) == 1 && ReadFile(path) == "xbcdef",
            "session safe write published early");
    const auto close = table.CloseAsync("safe", safe);
    Require(close && close->done.load() && close->result == 0 && ReadFile(path) == "ybcdef" && !fs::exists(shadow),
            "session safe close did not publish before its callback");
    const auto failed = table.Open(path, 3, OpenKind::Safe, temporary);
    Require(failed >= 0 && NandFile::Write(*table.Get(failed), "z", 1) == 1, "failed shadow setup");
    table.Get(failed)->failed->store(true);
    Require(table.Close("failed", failed) < 0 && ReadFile(path) == "ybcdef" && !fs::exists(shadow),
            "session safe close published a failed write");
    const auto normal = table.Open(path, 3, OpenKind::Plain);
    Require(normal >= 0 && fs::exists(shadow) && table.Close("normal", normal) == 0,
            "session environment disabled recovery on persistent storage");
}

static int NetplayChild(const fs::path& root) {
#ifdef _WIN32
    if (_wputenv_s(L"WIICOMPILED_NETPLAY_V1", L"fixture") ||
        _wputenv_s(L"WIICOMPILED_NETPLAY_NAND", root.c_str())) return 1;
#else
    if (setenv("WIICOMPILED_NETPLAY_V1", "fixture", 1) ||
        setenv("WIICOMPILED_NETPLAY_NAND", root.c_str(), 1)) return 1;
#endif
    if (RuntimeConfigFile::NetplayDirectory() != root) return 1;
    TemporarySaves(root);
    const auto target = root / "netplay-save";
    const auto pending = NandCommit::CommitAsync(ShadowClose(target, "new"));
    return pending->done.load() && pending->result == 0 && ReadFile(target) == "new" ? 0 : 1;
}

static void RunChild(const char* self, const fs::path& root, const char* mode) {
    std::string command = "\"" + std::string(self) + "\" " + mode + " \"" + root.string() + "\"";
#ifdef _WIN32
    command = "\"" + command + "\""; // cmd.exe strips the outer pair
#endif
    Require(std::system(command.c_str()) == 0, mode);
}

static void DrainOnExit(const char* self, const fs::path& root) {
    RunChild(self, root, "exit-child");
    for (int i = 0; i < 16; ++i) {
        Require(ReadFile(root / std::to_string(i)) == std::string(256 * 1024, char('a' + i)), "drained at exit");
    }
}

void TestClusterCache() {
    NandFile::ClusterCache cache;
    Require(cache.Touch(3, 0, 0x14000) == 5, "a read moves every cluster it touches");
    Require(cache.Touch(3, 0x10000, 32) == 0 && cache.Touch(3, 0x13ff0, 32) == 1, "the last cluster is kept");
    Require(cache.Touch(4, 0x14000, 32) == 1, "another file has other clusters");
    Require(cache.Touch(4, 0, 0) == 0, "nothing moves for nothing");
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "netplay-child") {
        return NetplayChild(argv[2]);
    }
    if (argc == 3 && std::string(argv[1]) == "exit-child") {
        return ExitChild(argv[2]);
    }
    const fs::path root = fs::temp_directory_path() /
        ("wiicomp-nand-commit-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int status = 0;
    try {
        fs::create_directories(root);
        FileAccessModes(root);
        CreateRules(root);
        RedirectCloning(root);
        ConcurrentSaveHandles(root);
        PublishWithReaderOpen(root);
        RenameRules(root);
        ScratchCollisions(root);
        FailedCloseCannotBeRetriedAsSuccess(root);
        FileSeekBounds();
        TestClusterCache();
        DirectoryUsage(root);
        AsyncCloseThenReopen(root);
#ifndef _WIN32
        FailedWriteKeepsOriginal(root);
#endif
        DrainOnExit(argv[0], root);
        RunChild(argv[0], root, "netplay-child");
        std::cout << "nand commit tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << "\n";
        status = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return status;
}
