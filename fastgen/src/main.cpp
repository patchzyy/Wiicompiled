// turns the translator's c++ into object files. see usage() for the options
#include "dsp.h"
#include "reader.h"
#include "tables.h"
#include "x64.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <fstream>
#include <thread>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

Support g_support;
u32 g_createPath = 0;
std::unordered_map<u32, std::string> g_native;

namespace {
struct Options {
    fs::path shards, dsp, natives, helpers, out;
    int threads = std::max(1, int(std::thread::hardware_concurrency()));
    u64 first = 0, last = ~0ull; // developer option: only these functions of every shard, for mixed builds
};

struct Totals {
    std::mutex lock;
    size_t functions = 0, code = 0, text = 0;
    std::set<std::string> defined, called;
    std::vector<std::string> errors;
};

[[noreturn]] void usage() {
    fprintf(stderr, "fastgen --shards <generated/build_shards> --helpers <list> --natives <guest_symbols_translated.inc> "
                    "--out <folder> [--dsp <dsp_programs.cpp>] [--threads n] [--functions first:last]\n");
    exit(1);
}

std::string read_file(const fs::path &path) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("cannot read " + path.string());
    std::string text(size_t(fs::file_size(path)), '\0');
    file.read(text.data(), std::streamsize(text.size()));
    return text;
}

void write_object(const fs::path &path, Obj &object) {
    std::vector<u8> bytes = write_coff(object);
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    if (!file.flush())
        throw std::runtime_error("cannot write " + path.string());
}

Options parse(int argc, char **argv) {
    Options options;
    for (int i = 1; i < argc; i++) {
        sv name = argv[i];
        if (++i == argc)
            usage();
        const char *value = argv[i];
        if (name == "--shards")
            options.shards = value;
        else if (name == "--dsp")
            options.dsp = value;
        else if (name == "--natives")
            options.natives = value;
        else if (name == "--helpers")
            options.helpers = value;
        else if (name == "--out")
            options.out = value;
        else if (name == "--threads")
            options.threads = std::max(1, atoi(value));
        else if (name == "--functions" && strchr(value, ':')) {
            options.first = strtoull(value, nullptr, 10);
            options.last = strtoull(strchr(value, ':') + 1, nullptr, 10);
        } else
            usage();
    }
    if (options.shards.empty() || options.natives.empty() || options.helpers.empty() || options.out.empty())
        usage();
    return options;
}

// the helpers clang compiled when the sdk was built
std::set<std::string> read_helpers(const fs::path &path) {
    std::set<std::string> names;
    std::ifstream file(path);
    for (std::string line; std::getline(file, line);)
        names.insert(line);
    return names;
}

// sdk functions with a typed native call, by guest address
void read_natives(const fs::path &path, const std::set<std::string> &helpers) {
    std::string text = read_file(path);
    for (size_t p = 0; (p = text.find("\nGUEST_SYMBOL(", p)) != std::string::npos;) {
        p += 14;
        size_t comma = text.rfind(',', text.find(')', p));
        std::string name = text.substr(p, comma - p);
        std::replace(name.begin(), name.end(), ':', '_');
        name = "fgn_" + name;
        u32 address = u32(strtoul(&text[comma + 1], nullptr, 0));
        if (name == "fgn_EGG__ScnRenderer__CreatePath")
            g_createPath = address;
        if (address < 0xF0000000u && helpers.count(name))
            g_native[address] = name;
    }
}

std::string function_name(sv chunk) {
    size_t entry = chunk.find("MKW_TRANSLATED_ENTRY(");
    if (entry == sv::npos)
        return std::string(chunk.substr(9, chunk.find('"', 9) - 9));
    return std::string(chunk.substr(entry + 21, chunk.find(')', entry) - entry - 21));
}

void compile_function(sv chunk, const std::string &name, Lexer &lexer, Func &function, Obj &object) {
    size_t body = chunk.find("extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(");
    size_t brace = body == sv::npos ? sv::npos : chunk.find("\n{", body);
    if (brace == sv::npos || chunk.find("MKW_TRANSLATED_ENTRY(") == sv::npos)
        throw Bail{"no function body"};
    lexer.run(chunk.data() + brace + 1, chunk.data() + chunk.size());
    function.name = name;
    Front(function, lexer.t).function();
    Back(function, object).run();
}

void compile_shard(const fs::path &path, const Options &options, Lexer &lexer, Func &function, Totals &totals) {
    std::string text = read_file(path);
    size_t textSize = text.size(), done = 0;
    text.append(8, '\0'); // the lexer looks a few characters ahead
    Obj object;
    std::vector<std::string> errors;
    u64 number = 0;
    for (size_t p = text.find("#line 1 \""); p < text.size();) {
        size_t next = std::min(text.find("#line 1 \"", p + 10), text.size());
        sv chunk(text.data() + p, next - p);
        p = next;
        u64 index = number++;
        if (index < options.first || index >= options.last)
            continue;
        std::string name = function_name(chunk);
        try {
            compile_function(chunk, name, lexer, function, object);
            done++;
        } catch (const Bail &bail) {
            int line = 1 + int(std::count(const_cast<const char *>(text.data()), chunk.data(), '\n'));
            errors.push_back(path.filename().string() + ":" + std::to_string(line) + ": " + name + ": " + bail.why);
        }
    }
    if (errors.empty())
        write_object(options.out / path.stem().concat(".obj"), object);
    std::vector<char> defined(object.names.size(), 0);
    for (auto &definition : object.defs)
        defined[definition.first] = 1;
    std::lock_guard guard(totals.lock);
    totals.functions += done;
    totals.code += object.text.size();
    totals.text += textSize;
    totals.errors.insert(totals.errors.end(), errors.begin(), errors.end());
    for (size_t i = 0; i < object.names.size(); i++)
        if (sv(object.names[i]).ends_with("_fast"))
            (defined[i] ? totals.defined : totals.called).insert(object.names[i]);
}

void compile_table(const fs::path &path, bool dispatch, const Options &options) {
    Tables tables;
    std::string text = read_file(path);
    if (!(dispatch ? tables.dispatch(text) : tables.registration(text)))
        throw std::runtime_error("table not understood: " + path.string());
    write_object(options.out / path.stem().concat(".obj"), tables.O);
}

void compile_dsp(const Options &options) {
    Dsp dsp;
    std::string text = read_file(options.dsp);
    text.push_back('\0');
    if (!dsp.read(text))
        throw std::runtime_error("sound programs not understood: " + options.dsp.string());
    write_object(options.out / "dsp.obj", dsp.O);
}

// a mixed build calls functions that only clang compiled. those need our calling convention in front
void write_thunks(const Totals &totals, const Options &options) {
    Obj object;
    for (const std::string &name : totals.called) {
        if (totals.defined.count(name))
            continue;
        object.defs.push_back({object.sym(name), u32(object.text.size())});
        for (u8 byte : {0x48, 0x8D, 0x7B, 0x80, 0xE9}) // lea rdi, [rbx - 128]; jmp body
            object.text.push_back(byte);
        object.rt.push_back({u32(object.text.size()), object.sym(name.substr(0, name.size() - 5) + "_sysv"), 4});
        object.text.resize(object.text.size() + 4, 0);
    }
    write_object(options.out / "thunks.obj", object);
}
} // namespace

int main(int argc, char **argv) try {
    Options options = parse(argc, argv);
    auto start = Clock::now();
    std::set<std::string> helpers = read_helpers(options.helpers);
    read_natives(options.natives, helpers);
    fs::create_directories(options.out);

    std::vector<std::function<void(Lexer &, Func &)>> jobs;
    Totals totals;
    if (!options.dsp.empty())
        jobs.push_back([&](Lexer &, Func &) { compile_dsp(options); });
    for (const char *kind : {"base_dispatch", "base_registration"})
        for (auto &entry : fs::directory_iterator(options.shards / kind))
            if (entry.path().extension() == ".cpp")
                jobs.push_back([&, path = entry.path(), dispatch = kind[5] == 'd'](Lexer &, Func &) {
                    compile_table(path, dispatch, options);
                });
    for (auto &entry : fs::directory_iterator(options.shards / "base_common"))
        if (entry.path().extension() == ".cpp")
            jobs.push_back([&, path = entry.path()](Lexer &lexer, Func &function) {
                compile_shard(path, options, lexer, function, totals);
            });

    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < options.threads; i++)
        threads.emplace_back([&] {
            Lexer lexer;
            Func function;
            for (size_t job; (job = next++) < jobs.size();) {
                try {
                    jobs[job](lexer, function);
                } catch (const std::exception &error) {
                    std::lock_guard guard(totals.lock);
                    totals.errors.push_back(error.what());
                }
            }
        });
    for (std::thread &thread : threads)
        thread.join();

    bool mixed = options.first != 0 || options.last != ~0ull;
    if (mixed)
        write_thunks(totals, options);
    else
        for (const std::string &name : totals.called)
            if (!totals.defined.count(name) && totals.errors.empty())
                totals.errors.push_back("called but not in any shard: " + name);
    for (auto &helper : g_support.f)
        if (!helpers.count(helper.first))
            totals.errors.push_back("helper not in the sdk: " + helper.second);
    for (const std::string &error : totals.errors)
        fprintf(stderr, "error: %s\n", error.c_str());
    printf("%zu functions, %.1f MB c++, %.1f MB code, %lld ms\n", totals.functions, totals.text / 1e6, totals.code / 1e6,
           (long long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
    return totals.errors.empty() && totals.functions ? 0 : 2;
} catch (const std::exception &error) {
    fprintf(stderr, "error: %s\n", error.what());
    return 2;
}
