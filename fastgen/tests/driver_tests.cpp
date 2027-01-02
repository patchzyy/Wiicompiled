#include "driver.h"
#include <chrono>
#include <cstdio>

namespace {
using namespace driver;

void require(bool ok, sv message) {
    if (!ok)
        throw std::runtime_error(std::string(message));
}

template <class F> void rejects(F action, sv expected) {
    try {
        action();
    } catch (const std::runtime_error &error) {
        if (sv(error.what()).find(expected) != sv::npos)
            return;
        throw;
    }
    throw std::runtime_error("accepted invalid input: " + std::string(expected));
}

struct Workspace {
    fs::path root;
    Workspace() {
        const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("fastgen driver tests " + std::to_string(id));
        require(fs::create_directory(root), "could not create test directory");
    }
    ~Workspace() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
};

void options() {
    auto parse_args = [](std::initializer_list<const char *> extra) {
        std::vector<const char *> args{"fastgen", "--shards", "build_shards", "--dsp", "sound", "--helpers",
                                      "helpers", "--natives", "symbols", "--out", "output dir"};
        args.insert(args.end(), extra);
        return parse(int(args.size()), args.data());
    };
    auto args = parse_args({"--profile", "mod", "--cpu", "v2", "--target", "linux", "--threads", "3"});
    require(!g_v3 && !g_windows && args.profile == "mod" && args.threads == 3, "profile selection");
    args = parse_args({"--cpu", "v3", "--target", "windows"});
    require(g_v3 && g_windows && args.profile == "base", "target selection");
    for (const char *target : {"macos", "linux"}) {
        parse_args({"--cpu", "arm64", "--target", target});
        require(g_arm64 && !g_windows && !g_v3 && g_macos == (sv(target) == "macos"), "arm64 target selection");
    }
    // in any order
    rejects([&] { parse_args({"--cpu", "arm64", "--target", "windows"}); }, "not supported");
    for (const char *cpu : {"v2", "v3"})
        rejects([&] { parse_args({"--target", "macos", "--cpu", cpu}); }, "not supported");
    parse_args({"--cpu", "v2", "--target", "linux"});
    require(!g_arm64 && !g_macos, "x64 after another target");
    rejects([&] { parse_args({"--target", "android"}); }, "invalid option");
    rejects([&] { parse_args({"--cpu", "v4"}); }, "invalid option");
    rejects([&] { parse_args({"--functions", "0:1"}); }, "invalid option");
    rejects([&] { parse_args({"--out", "duplicate"}); }, "duplicate");
    rejects([&] { parse_args({"--threads"}); }, "missing value");
    rejects([&] { parse_args({"--threads", "0"}); }, "positive");
    for (auto n : {"-1", "1x", "4294967296"})
        rejects([&] { parse_args({"--threads", n}); }, "invalid number");
}

void manifest(const fs::path &shards) {
    const std::string content =
        "fastgen\t1\r\n"
        "shared\tfunction\tcommon/a.cpp\tshared_entry\n"
        "shared\talias\tcommon/a.cpp\talias_entry\n"
        "shared\tvariant\tcommon/a.cpp\tshared_entry_statefree\n"
        "base\tfunction\tbase/b.cpp\tsensitive\n"
        "mod\tfunction\tmod/b.cpp\tsensitive\n"
        "mod\tfunction\textra/mod.cpp\tmod_entry\n"
        "base\tregistration\tbase/r.cpp\t2\n"
        "mod\tregistration\tmod/r.cpp\t3\n"
        "base\tdispatch\tbase/d.cpp\t2\n"
        "mod\tdispatch\tmod/d.cpp\t3\n"
        "shared\tdsp\tdsp_programs.cpp\t0\n";
    for (const char *file : {"common/a.cpp", "base/b.cpp", "mod/b.cpp", "extra/mod.cpp", "base/r.cpp",
                             "mod/r.cpp", "base/d.cpp", "mod/d.cpp"}) {
        fs::create_directories((shards / file).parent_path());
        write_file(shards / file, "");
    }
    auto path = shards / "fastgen.tsv";
    auto read = [&](sv profile) { return read_manifest(path, shards, profile); };
    write_file(path, content);
    auto base = read("base");
    auto mod = read("mod");
    require(base.size() == 5 && mod.size() == 6, "wrong profile size");
    require(base.front().path == "base/b.cpp" && mod.front().path == "common/a.cpp", "unstable order");
    auto &first = mod.front().functions.at(0);
    require(first.name == "shared_entry" && first.variants.at(0) == "shared_entry_statefree" &&
            first.aliases.at(0) == "alias_entry", "incorrect variant or alias");

    auto invalid = [&](std::string extra, sv message) {
        write_file(path, content + extra);
        rejects([&] { read("base"); }, message);
    };
    invalid("shared\tfunction\tcommon/a.cpp\tsensitive", "duplicate symbol");
    invalid("shared\tfunction\t../a.cpp\tbad", "invalid source path");
    invalid("shared\tvariant\tcommon/a.cpp\torphan", "preceding function");
    invalid("shared\tdsp\tdsp_programs.cpp\t2", "consecutive");
    invalid("mod\tregistration\tmod/r.cpp\t3", "duplicate");
    invalid("base\tfunction\tbase/b.cpp\tother\textra", "four tab-separated");
    invalid("shared\tauxiliary\tcommon/new.cpp\tprobe", "unknown record type");
    invalid("mod\tfunction\tmod/missing.cpp\tother", "missing shard");
    write_file(path, "fastgen\t2\n");
    rejects([&] { read("base"); }, "version");
    write_file(path, content);
    write_file(shards / "mod/stale.cpp", "");
    rejects([&] { read("base"); }, "unaccounted");
}

void files(const fs::path &root) {
    const auto path = root / "disabled_natives.txt";
    write_file(path, "");
    require(read_disabled(path).empty(), "empty disabled list");
    write_file(path, "0x12345678\r\n0xabcdef01");
    require(read_disabled(path) == std::set<u32>{0x12345678, 0xabcdef01}, "disabled list");
    write_file(path, "0x12345678\n0x12345678\n");
    rejects([&] { read_disabled(path); }, "duplicate");
    write_file(path, "0x0000001g\n");
    rejects([&] { read_disabled(path); }, "invalid number");
    write_file(path, sv("a\0b", 3));
    rejects([&] { read_file(path); }, "null byte");

    const auto out = root / "objects";
    {
        Output pending(out);
        write_file(pending.add("a.o"), "pending");
        rejects([&] { Output other(out); }, "empty output");
    }
    require(fs::is_empty(out), "failed build published files");
    {
        auto conflict = root / "conflict";
        Output pending(conflict);
        write_file(pending.add("first.o"), "pending");
        write_file(pending.add("second.o"), "pending");
        write_file(conflict / "second.o", "existing");
        rejects([&] { pending.publish(); }, "already exists");
        require(!fs::exists(conflict / "first.o") && read_file(conflict / "second.o") == "existing",
                "partial publish overwrote existing files");
    }
    {
        Output complete(out);
        write_file(complete.add("a.o"), "complete");
        complete.publish();
    }
    rejects([&] { Output stale(out); }, "empty output");
    require(read_file(out / "a.o") == "complete", "changed existing object");
}
} // namespace

int main() try {
    options();
    Workspace workspace;
    manifest(workspace.root / "build_shards");
    files(workspace.root);
    return 0;
} catch (const std::exception &error) {
    fprintf(stderr, "%s\n", error.what());
    return 1;
}
