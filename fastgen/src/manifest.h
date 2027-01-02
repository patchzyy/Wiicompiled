#pragma once
#include "ir.h"
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace fs = std::filesystem;

namespace driver {
inline std::string path_text(const fs::path &path) {
    auto utf8 = path.generic_u8string();
    return {reinterpret_cast<const char *>(utf8.data()), utf8.size()};
}

inline std::string read_file(const fs::path &path) {
    if (!fs::is_regular_file(path))
        throw std::runtime_error("expected a regular file: " + path_text(path));
    auto length = fs::file_size(path);
    if (length > std::numeric_limits<std::streamsize>::max())
        throw std::runtime_error("file is too large: " + path_text(path));
    std::ifstream input(path, std::ios::binary);
    std::string text(size_t(length), '\0');
    if (!input.read(text.data(), std::streamsize(length)) || input.peek() != EOF || input.bad())
        throw std::runtime_error("failed to read entire file: " + path_text(path));
    if (text.find('\0') != std::string::npos)
        throw std::runtime_error("unexpected null byte: " + path_text(path));
    return text;
}

template <typename F> void read_lines(const fs::path &path, F consume) {
    const auto text = read_file(path);
    sv rest(text);
    size_t number = 0;
    while (!rest.empty()) {
        auto newline = rest.find('\n');
        sv line = rest.substr(0, newline);
        rest.remove_prefix(newline == sv::npos ? rest.size() : newline + 1);
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        try {
            consume(line, ++number);
        } catch (const std::runtime_error &error) {
            throw std::runtime_error(path_text(path) + ":" + std::to_string(number) + ": " + error.what());
        }
    }
}

inline u32 parse_number(sv text, int base = 10) {
    u32 value;
    auto end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, value, base);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error("invalid number: " + std::string(text));
    return value;
}

inline bool identifier(sv name) {
    constexpr sv letters = "_abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    return !name.empty() && letters.find(name.front()) != sv::npos &&
           name.find_first_not_of("_abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == sv::npos;
}

struct Function {
    std::string name;
    bool registered;
    std::vector<std::string> variants, aliases;
};

struct Source {
    std::string scope, type, path;
    std::vector<Function> functions;
    size_t count = 0;
};

inline std::array<sv, 4> fields(sv line) {
    std::array<sv, 4> result;
    for (size_t i = 0; i < result.size(); ++i) {
        auto tab = line.find('\t');
        if (tab == 0 || line.empty() || (tab == sv::npos) != (i == result.size() - 1))
            throw std::runtime_error("expected four tab-separated fields");
        result[i] = line.substr(0, tab);
        if (tab != sv::npos)
            line.remove_prefix(tab + 1);
    }
    return result;
}

inline bool shard_path(sv path) {
    auto slash = path.find('/');
    return slash != sv::npos && path.ends_with(".cpp") && identifier(path.substr(0, slash)) &&
           identifier(path.substr(slash + 1, path.size() - slash - 5));
}

// both profiles can contain a definition with the same name, but neither can shadow shared code
inline std::vector<Source> read_manifest(const fs::path &manifest, const fs::path &shards, sv profile,
                                         bool audit = false) {
    std::map<std::string, Source, std::less<>> files;
    std::unordered_set<std::string> baseNames, modNames;
    Source *previous = nullptr;
    read_lines(manifest, [&](sv line, size_t number) {
        if (number == 1) {
            if (line != "fastgen\t1")
                throw std::runtime_error("expected fastgen manifest version 1");
            return;
        }
        auto [scope, type, path, value] = fields(line);
        if (scope != "shared" && scope != "base" && scope != "mod")
            throw std::runtime_error("unknown profile: " + std::string(scope));
        if (type == "dsp" ? (scope != "shared" || path != "dsp_programs.cpp") : !shard_path(path))
            throw std::runtime_error("invalid source path: " + std::string(path));
        if (type == "auxiliary" && !audit)
            throw std::runtime_error("auxiliary definitions are only allowed in audit mode");
        bool attached = type == "variant" || type == "alias";
        sv category = attached || type == "auxiliary" ? "function" : type;
        auto [it, first] = files.try_emplace(std::string(path));
        Source &source = it->second;
        if (first) {
            source.scope = scope;
            source.type = category;
            source.path = path;
        } else if (scope != source.scope || category != source.type) {
            throw std::runtime_error("conflicting source records for " + source.path);
        }
        if (category == "function") {
            std::string name(value);
            if (!identifier(name))
                throw std::runtime_error("invalid function symbol: " + name);
            if ((scope != "mod" && !baseNames.insert(name).second) ||
                (scope != "base" && !modNames.insert(name).second))
                throw std::runtime_error("duplicate symbol: " + name);
            if (!attached)
                source.functions.push_back({std::move(name), type == "function", {}, {}});
            else if (&source != previous || source.functions.empty())
                throw std::runtime_error("missing preceding function for " + name);
            else if (type == "alias")
                source.functions.back().aliases.push_back(std::move(name));
            else
                source.functions.back().variants.push_back(std::move(name));
        } else if (type == "registration" || type == "dispatch") {
            if (!first || !(source.count = parse_number(value)))
                throw std::runtime_error("duplicate or empty table: " + source.path);
        } else if (type == "dsp") {
            if (!first && !source.count)
                throw std::runtime_error("unexpected DSP program after empty inventory");
            if (value != "-" || !first) {
                if (parse_number(value) != source.count)
                    throw std::runtime_error("DSP indices must start at zero and be consecutive");
                ++source.count;
            }
        } else {
            throw std::runtime_error("unknown record type: " + std::string(type));
        }
        previous = &source;
    });

    std::set<std::string> inventory;
    for (const auto &item : fs::recursive_directory_iterator(shards)) {
        if (item.is_symlink())
            throw std::runtime_error("unexpected link in shards: " + path_text(item.path()));
        if (item.path().extension() == ".cpp") {
            auto relative = path_text(item.path().lexically_relative(shards));
            if (!item.is_regular_file() || !files.contains(relative))
                throw std::runtime_error("unaccounted source: " + relative);
            inventory.insert(relative);
        }
    }

    std::vector<Source> selected;
    size_t functions = 0, dispatch = 0, registrations = 0, dsp = 0;
    for (auto &[path, source] : files) {
        if (source.type != "dsp" && !inventory.contains(path))
            throw std::runtime_error("missing shard: " + path);
        if (source.scope != "shared" && source.scope != profile)
            continue;
        functions += source.functions.size();
        dispatch += source.type == "dispatch";
        registrations += source.type == "registration";
        dsp += source.type == "dsp";
        selected.push_back(std::move(source));
    }
    if (!functions || dispatch != 1 || !registrations || dsp != 1)
        throw std::runtime_error("incomplete or ambiguous manifest for profile " + std::string(profile));
    return selected;
}
} // namespace driver
