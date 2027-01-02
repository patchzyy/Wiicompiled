#pragma once
#include "manifest.h"
#include "target.h"
#include <thread>
#if defined(__x86_64__)
#include <cpuid.h>
#endif

namespace driver {
inline bool host_v3() {
#if defined(__x86_64__)
    unsigned a, b, c, d;
    constexpr unsigned features = bit_AVX | bit_OSXSAVE | bit_F16C | bit_FMA | bit_MOVBE;
    if (!__get_cpuid(1, &a, &b, &c, &d) || (c & features) != features)
        return false;
    unsigned low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    if ((low & 6) != 6 || !__get_cpuid(0x80000001, &a, &b, &c, &d) || !(c & (1u << 5)))
        return false;
    constexpr unsigned extended = bit_AVX2 | bit_BMI | bit_BMI2;
    return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & extended) == extended;
#else
    return false;
#endif
}

struct Options {
    fs::path shards, dsp, natives, helpers, out, disabled, manifest;
    std::string profile = "base";
    unsigned threads = std::max(1u, std::thread::hardware_concurrency());
};

constexpr char usage[] =
    "fastgen --shards <generated/build_shards> --dsp <dsp_programs.cpp> --natives <guest_symbols_translated.inc> "
    "--helpers <helpers.txt> --out <empty folder> [--target windows|linux|macos] [--cpu v2|v3|arm64] [--threads n] "
    "[--profile base|mod] [--manifest <fastgen.tsv>] [--disabled-natives <disabled_natives.txt>]";

template <class Char> Options parse(int argc, Char **argv) {
    Options options;
#ifdef _WIN32
    g_windows = true;
#else
    g_windows = false;
#endif
#ifdef __APPLE__
    g_macos = true;
#else
    g_macos = false;
#endif
#ifdef __aarch64__
    g_arm64 = true;
#else
    g_arm64 = false;
#endif
    g_v3 = host_v3();
    std::set<std::string> seen;
    for (int i = 1; i < argc; i += 2) {
        auto key = path_text(argv[i]);
        if (!seen.insert(key).second)
            throw std::runtime_error("duplicate option: " + key);
        if (i + 1 >= argc || !*argv[i + 1])
            throw std::runtime_error("missing value for " + key);
        fs::path value = argv[i + 1];
        auto text = path_text(value);
        if (text.starts_with("--"))
            throw std::runtime_error("missing value for " + key);
        if (key == "--shards")
            options.shards = value;
        else if (key == "--dsp")
            options.dsp = value;
        else if (key == "--natives")
            options.natives = value;
        else if (key == "--helpers")
            options.helpers = value;
        else if (key == "--out")
            options.out = value;
        else if (key == "--manifest")
            options.manifest = value;
        else if (key == "--disabled-natives")
            options.disabled = value;
        else if (key == "--threads") {
            options.threads = parse_number(text);
            if (!options.threads)
                throw std::runtime_error("expected a positive thread count");
        } else if (key == "--profile" && (text == "base" || text == "mod"))
            options.profile = text;
        else if (key == "--target" && (text == "windows" || text == "linux" || text == "macos")) {
            g_windows = text == "windows";
            g_macos = text == "macos";
        } else if (key == "--cpu" && (text == "v2" || text == "v3" || text == "arm64")) {
            g_v3 = text == "v3";
            g_arm64 = text == "arm64";
        } else
            throw std::runtime_error("invalid option or value: " + key + " " + text);
    }
    if (options.shards.empty() || options.dsp.empty() || options.helpers.empty() || options.natives.empty() ||
        options.out.empty())
        throw std::runtime_error(usage);
    if (g_arm64 ? g_windows : g_macos)
        throw std::runtime_error("this processor is not supported on the target");
    if (options.manifest.empty())
        options.manifest = options.shards / "fastgen.tsv";
    if (options.disabled.empty())
        options.disabled = options.shards / ".." / "disabled_natives.txt";
    return options;
}

inline std::set<std::string> read_helpers(const fs::path &path) {
    std::set<std::string> names;
    read_lines(path, [&](sv line, size_t) {
        if (!identifier(line) || !names.emplace(line).second)
            throw std::runtime_error("invalid or duplicate helper: " + std::string(line));
    });
    if (names.empty())
        throw std::runtime_error("empty SDK helper list: " + path_text(path));
    return names;
}

inline std::set<u32> read_disabled(const fs::path &path) {
    std::set<u32> addresses;
    read_lines(path, [&](sv line, size_t) {
        if (line.starts_with("0x") || line.starts_with("0X"))
            line.remove_prefix(2);
        if (line.size() != 8 || !addresses.insert(parse_number(line, 16)).second)
            throw std::runtime_error("invalid or duplicate disabled address: " + std::string(line));
    });
    return addresses;
}

inline void write_file(const fs::path &path, sv data) {
    std::ofstream file(path, std::ios::binary);
    file.write(data.data(), std::streamsize(data.size()));
    file.close();
    if (!file)
        throw std::runtime_error("cannot write " + path_text(path));
}

// publish the object list last. only remove files created in our own staging directory.
class Output {
    fs::path out, stage;
    std::vector<std::string> files;

  public:
    explicit Output(const fs::path &path) : out(path), stage(path / ".fastgen") {
        fs::create_directories(out);
        if (fs::is_symlink(out) || !fs::is_empty(out) || !fs::create_directory(stage))
            throw std::runtime_error("expected an empty output directory: " + path_text(out));
    }
    Output(const Output &) = delete;
    Output &operator=(const Output &) = delete;

    ~Output() {
        std::error_code ignored;
        for (auto &name : files)
            fs::remove(stage / name, ignored);
        fs::remove(stage, ignored);
    }

    fs::path add(std::string name) {
        files.push_back(std::move(name));
        return stage / files.back();
    }

    void publish() {
        for (const auto &name : files)
            if (fs::exists(fs::symlink_status(out / name)))
                throw std::runtime_error("output already exists: " + name);
        size_t published = 0;
        try {
            for (const auto &name : files) {
                fs::rename(stage / name, out / name);
                ++published;
            }
        } catch (...) {
            std::error_code ignored;
            while (published) {
                const auto &name = files[--published];
                fs::rename(out / name, stage / name, ignored);
            }
            throw;
        }
        files.clear();
    }
};
} // namespace driver
