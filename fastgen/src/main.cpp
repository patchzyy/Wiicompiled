// translate the selected shard graph, then publish its objects and inventory together
#include "a64.h"
#include "driver.h"
#include "dsp.h"
#include "reader.h"
#include "x64.h"
#include "tables.h"
#include <atomic>
#include <cstdio>
#include <exception>

namespace driver {
struct Job {
    const Source &source;
    fs::path output;
    std::vector<std::string> defined, required, helpers, registrations;
    std::exception_ptr error;
    size_t bytes = 0;
};

void finish_object(Job &job, Obj &object) {
    if (object.text.empty())
        throw std::runtime_error("empty object");
    job.bytes = object.text.size();
    auto bytes = g_windows ? write_coff(object) : g_macos ? write_macho(object) : write_elf(object);
    write_file(job.output, {reinterpret_cast<const char *>(bytes.data()), bytes.size()});

    std::vector<bool> defined(object.names.size());
    for (auto [symbol, offset] : object.defs) {
        if (defined.at(symbol) || offset >= object.text.size())
            throw std::runtime_error("invalid definition: " + object.names.at(symbol));
        defined[symbol] = true;
        job.defined.push_back(std::move(object.names[symbol]));
    }
    for (size_t i = 0; i < defined.size(); ++i) {
        if (defined[i])
            continue;
        auto &name = object.names[i];
        if (name.ends_with("_fast") || name.ends_with("_sysv")) {
            job.required.push_back(std::move(name));
        } else if (name.starts_with("fgh_") || name.starts_with("fgn_") || name.starts_with("fgr_") ||
                   name.starts_with("fgc_") || name.starts_with("fgs_")) {
            if (name.starts_with("fgs_"))
                name[2] = 'c'; // wrappers call the matching C++ helper
            job.helpers.push_back(std::move(name));
        }
    }
}

void compile_table(Job &job, const std::string &text) {
    Tables tables;
    if (!(job.source.type == "dispatch" ? tables.dispatch(text) : tables.registration(text)))
        throw std::runtime_error("invalid " + job.source.type + " table");
    if (tables.count != job.source.count)
        throw std::runtime_error("table count differs from manifest");
    job.registrations = std::move(tables.registrations);
    finish_object(job, tables.O);
}

void compile_dsp(Job &job, const std::string &text) {
    Dsp dsp;
    if (!dsp.read(text))
        throw std::runtime_error("invalid DSP program");
    if (dsp.count != job.source.count)
        throw std::runtime_error("DSP program count differs from manifest");
    finish_object(job, dsp.O);
}

void check_definition(Obj &object, size_t first, const Definition &definition, const Function &expected) {
    std::string name(definition.name);
    const auto sysvName = name + "_sysv", fastName = name + "_fast";
    bool publicEntry = false, body = false, fast = false;
    u32 publicOffset = 0;
    for (size_t i = first; i < object.defs.size(); ++i) {
        auto [symbol, offset] = object.defs.at(i);
        const auto &entry = object.names.at(symbol);
        if (entry == name) {
            publicEntry = true;
            publicOffset = offset;
        }
        body |= entry == sysvName;
        fast |= entry == fastName;
    }
    if (!fast || (!definition.stateFree && (!publicEntry || (g_windows && !body))))
        throw std::runtime_error("missing output symbol for " + name);
    if (name == expected.name)
        for (const auto &alias : expected.aliases)
            object.defs.push_back({object.sym(alias), publicOffset});
}

void compile_chunk(sv chunk, const Function &expected, CallTraits &traits, Lexer &lexer, Func &function,
                   Obj &object, size_t line) {
    std::string name = expected.name;
    size_t token = sv::npos;
    try {
        TableReader location(chunk.substr(0, chunk.find('\n')), "source location");
        location.expect("#line 1 ");
        if (location.quoted().empty())
            location.fail("missing source name");
        location.take("\r");
        location.finish();
        lexer.run(chunk.data(), chunk.data() + chunk.size());
        auto unit = read_unit(lexer.t);
        if (unit.definitions.size() != 1 + expected.variants.size())
            throw std::runtime_error("variant count differs from manifest");
        if (!std::equal(expected.aliases.begin(), expected.aliases.end(), unit.aliases.begin(), unit.aliases.end()))
            throw std::runtime_error("aliases differ from manifest");
        for (size_t i = 0; i < unit.definitions.size(); ++i) {
            const auto &definition = unit.definitions[i];
            name = i ? expected.variants[i - 1] : expected.name;
            token = definition.body;
            if (name != definition.name)
                throw std::runtime_error("manifest expected " + name + ", found " + std::string(definition.name));
            function.name = definition.name;
            Front front(function, lexer.t, unit, traits);
            try {
                front.function(definition);
            } catch (...) {
                token = front.p;
                throw;
            }

            size_t first = object.defs.size();
            if (g_arm64)
                ArmBack(function, object).run();
            else
                Back(function, object).run();
            check_definition(object, first, definition, expected);
        }
    } catch (...) {
        if (token < lexer.t.size() && !lexer.t[token].s.empty())
            line += std::count(chunk.data(), lexer.t[token].s.data(), '\n');
        auto context = std::to_string(line) + ": " + name + ": ";
        try {
            throw;
        } catch (const Bail &bail) {
            throw std::runtime_error(context + bail.why);
        } catch (const std::exception &error) {
            throw std::runtime_error(context + error.what());
        }
    }
}

void check_header(sv text, const std::string &header) {
    TableReader reader(text, "shard");
    reader.line("// Translator-owned content-addressed aggregate shard; do not edit.");
    reader.line("#include \"guest_abi/guest_abi.h\"");
    reader.line("#include \"" + header + "\"");
    reader.line("#define MKW_STATIC_TRANSLATED_CALL(Target, Entry, Context) do { "
                "ApplyRuntimeCallOptions(Target, Context); Entry(Context); } while (false)");
    reader.line("#define MKW_STATIC_TRANSLATED_GUARDED_CALL(Target, Entry, Context, Mask) do { "
                "ApplyRuntimeCallOptions(Target, Context); PpcFixedNonvolatileFprGuard<Mask> "
                "mkw_static_fpr_guard(Context); Entry(Context); } while (false)");
    reader.finish();
}

void compile_shard(Job &job, const fs::path &path, const CallTable &calls, std::string &text) {
    auto header = CallTraits::header_name(text);
    if (header != path_text(path.stem()) + "_traits.h")
        throw std::runtime_error("expected the matching shard traits header");
    auto traitsText = read_file(path.parent_path() / header);
    CallTraits traits(calls, traitsText);
    Obj object;
    Lexer lexer;
    Func function;
    auto size = text.size();
    text.append(8, '\0'); // allow lexer lookahead at the final token
    sv source(text.data(), size);
    constexpr sv marker = "\n#line 1 \"";
    size_t start = source.find(marker);
    if (start == sv::npos)
        throw std::runtime_error("no function markers");
    check_header(source.substr(0, start + 1), header);
    auto footer = source.rfind("\n#undef MKW_STATIC_TRANSLATED_CALL");
    if (footer == sv::npos || footer < start)
        throw std::runtime_error("missing shard footer");
    TableReader tail(source.substr(footer + 1), "shard footer");
    tail.line("#undef MKW_STATIC_TRANSLATED_CALL");
    tail.line("#undef MKW_STATIC_TRANSLATED_GUARDED_CALL");
    tail.finish();
    source = source.substr(0, footer + 1);
    size_t line = 1 + std::count(source.begin(), source.begin() + start + 1, '\n');
    size_t index = 0;
    while (start < source.size()) {
        ++start;
        size_t next = std::min(source.find(marker, start), source.size());
        sv chunk = source.substr(start, next - start);
        if (index == job.source.functions.size())
            throw std::runtime_error(std::to_string(line) + ": extra function missing from manifest");
        compile_chunk(chunk, job.source.functions[index], traits, lexer, function, object, line);
        ++index;
        line += 1 + std::count(chunk.begin(), chunk.end(), '\n');
        start = next;
    }
    if (index != job.source.functions.size())
        throw std::runtime_error(std::to_string(line) + ": missing " + job.source.functions[index].name);
    finish_object(job, object);
}

void compile(Job &job, const Options &options, const CallTable &calls) {
    auto path = job.source.type == "dsp" ? options.dsp : options.shards / job.source.path;
    auto text = read_file(path);
    if (job.source.type == "dsp")
        compile_dsp(job, text);
    else if (job.source.type == "function")
        compile_shard(job, path, calls, text);
    else
        compile_table(job, text);
}

void compile_all(std::vector<Job> &jobs, const Options &options, const CallTable &calls) {
    std::atomic<size_t> next{0};
    auto worker = [&] {
        for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < jobs.size();) {
            try {
                compile(jobs[i], options, calls);
            } catch (...) {
                jobs[i].error = std::current_exception();
                next.store(jobs.size(), std::memory_order_relaxed);
                break;
            }
        }
    };
    {
        // older apple libraries have no jthread
        struct Workers : std::vector<std::thread> {
            ~Workers() {
                for (auto &thread : *this)
                    thread.join();
            }
        } workers;
        auto count = std::min<size_t>(options.threads, jobs.size());
        for (size_t i = 1; i < count; ++i)
            workers.emplace_back(worker);
        worker();
    }

    // earlier jobs have all finished, even if a later one failed first
    for (const auto &job : jobs) {
        if (!job.error)
            continue;
        try {
            std::rethrow_exception(job.error);
        } catch (const Bail &bail) {
            throw std::runtime_error(job.source.path + ": " + bail.why);
        } catch (const std::exception &error) {
            throw std::runtime_error(job.source.path + ":" + error.what());
        } catch (...) {
            throw std::runtime_error(job.source.path + ": unexpected compiler failure");
        }
    }
}

void check_symbols(const std::vector<Job> &jobs, const std::set<std::string> &helpers) {
    std::unordered_set<sv> registrations;
    for (const auto &job : jobs)
        for (const auto &symbol : job.registrations)
            if (!registrations.insert(symbol).second)
                throw std::runtime_error(job.source.path + ": duplicate registration: " + symbol);
    for (const auto &job : jobs)
        for (const auto &function : job.source.functions)
            if (!registrations.contains(function.name))
                throw std::runtime_error(job.source.path + ": missing registration: " + function.name);

    std::unordered_set<sv> definitions;
    for (const auto &job : jobs)
        for (const auto &symbol : job.defined)
            if (!definitions.insert(symbol).second)
                throw std::runtime_error(job.source.path + ": duplicate definition: " + symbol);
    for (const auto &job : jobs) {
        for (const auto &symbol : job.required)
            if (!definitions.contains(symbol))
                throw std::runtime_error(job.source.path + ": unresolved symbol: " + symbol);
        for (const auto &symbol : job.helpers)
            if (!helpers.contains(symbol))
                throw std::runtime_error(job.source.path + ": missing SDK helper: " + symbol);
    }
}

void account(std::string &report, const Source &source, const std::string &object) {
    auto row = [&](sv type, const std::string &value) {
        report += source.scope + "\t" + std::string(type) + "\t" + source.path + "\t" + value + "\t" + object + "\n";
    };
    if (source.type == "function") {
        for (const auto &function : source.functions) {
            row("function", function.name);
            for (const auto &alias : function.aliases)
                row("alias", alias);
            for (const auto &variant : function.variants)
                row("variant", variant);
        }
    } else if (source.type == "dsp") {
        if (!source.count)
            row("dsp", "-");
        for (size_t i = 0; i < source.count; ++i)
            row("dsp", std::to_string(i));
    } else
        row(source.type, std::to_string(source.count));
}

void build(const Options &options) {
    const auto sources = read_manifest(options.manifest, options.shards, options.profile);
    const auto helpers = read_helpers(options.helpers);
    const auto disabled = read_disabled(options.disabled);
    const auto symbols = read_file(options.natives);
    const CallTable calls(symbols, disabled, helpers);

    Output out(options.out);
    std::vector<Job> jobs;
    jobs.reserve(sources.size());
    const size_t digits = std::to_string(sources.size() - 1).size();
    for (const auto &source : sources) {
        std::string index = std::to_string(jobs.size());
        index.insert(0, digits - index.size(), '0');
        jobs.push_back({source, out.add("fg_" + index + (g_windows ? ".obj" : ".o"))});
    }
    compile_all(jobs, options, calls);
    check_symbols(jobs, helpers);

    std::string objects, report = "fastgen\t1\n";
    size_t functions = 0, variants = 0, entries = 0, bytes = 0;
    for (const auto &job : jobs) {
        auto name = path_text(job.output.filename());
        objects += name + "\n";
        account(report, job.source, name);
        functions += job.source.functions.size();
        for (const auto &function : job.source.functions)
            variants += function.variants.size();
        if (job.source.type == "registration")
            entries += job.source.count;
        bytes += job.bytes;
    }
    if (entries != functions)
        throw std::runtime_error("registration count differs from function count");
    write_file(out.add("accounting.tsv"), report);
    write_file(out.add("objects.txt"), objects);
    out.publish();
    printf("%zu functions, %zu variants, %zu objects, %zu code bytes\n", functions, variants, jobs.size(), bytes);
}
} // namespace driver

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) try {
#else
int main(int argc, char **argv) try {
#endif
    if (argc == 2 && driver::path_text(argv[1]) == "--help") {
        puts(driver::usage);
        return 0;
    }
    driver::build(driver::parse(argc, argv));
    return 0;
} catch (const Bail &bail) {
    fprintf(stderr, "error: %s\n", bail.why.c_str());
    return 2;
} catch (const std::exception &error) {
    fprintf(stderr, "error: %s\n", error.what());
    return 2;
}
