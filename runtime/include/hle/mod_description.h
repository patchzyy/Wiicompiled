#pragma once

#include "json_document.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// pack.json: a riivolution pack as the translator resolved it for one game. it lists every file the
// pack brings and what the changed disc files are made of, so nothing is left to decide here.
namespace ModDescription {

inline constexpr uint32_t kBlockSize = 1u << 20;
using Digest = std::array<uint8_t, 32>;

struct File {
    std::string path; // below root, with /
    uint32_t size = 0;
    Digest sha256{};
    bool code = false; // decided code, options or patches
    std::vector<Digest> blocks;
};

struct Part {
    enum class From : uint8_t { Pack, Disc, Zero };
    From from = From::Zero;
    uint32_t file = 0; // index into files, for pack parts
    uint32_t offset = 0;
    uint32_t size = 0;
};

struct DiscFile {
    std::string path; // without the leading /
    uint32_t size = 0;
    std::vector<Part> parts;
};

struct Save {
    std::string path;
    bool clone = false;
};

struct Description {
    std::string name;
    std::string gameId;
    uint32_t disc = 0;
    uint32_t revision = 0;
    std::string root;
    std::string code;
    std::string content;
    std::vector<File> files;
    std::vector<DiscFile> discFiles;
    std::optional<Save> save;
};

// a path that stays below the folder it is appended to, on every system
inline bool IsBelowRoot(std::string_view path) {
    if (path.empty() || path.find_first_of(std::string_view("\\:\0", 3)) != std::string_view::npos) return false;
    for (size_t start = 0; start <= path.size();) {
        const size_t end = std::min(path.find('/', start), path.size());
        const auto part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end + 1;
    }
    return true;
}

inline std::optional<Digest> ParseDigest(std::string_view text) {
    Digest digest;
    if (text.size() != digest.size() * 2) return std::nullopt;
    for (size_t i = 0; i < digest.size(); ++i) {
        const char* begin = text.data() + i * 2;
        const auto result = std::from_chars(begin, begin + 2, digest[i], 16);
        if (result.ec != std::errc{} || result.ptr != begin + 2) return std::nullopt;
    }
    return digest;
}

inline uint32_t BlockCount(uint32_t size) {
    return size / kBlockSize + (size % kBlockSize != 0);
}

namespace Detail {

[[noreturn]] inline void Fail(std::string_view what) {
    throw std::runtime_error("The mod description has a bad or missing '" + std::string(what) + "'.");
}

inline const Json::Value& Field(const Json::Value& object, std::string_view name) {
    const auto* value = object.Find(name);
    if (!value) Fail(name);
    return *value;
}

inline const std::string& Text(const Json::Value& object, std::string_view name) {
    const auto* text = Field(object, name).Text();
    if (!text) Fail(name);
    return *text;
}

inline const Json::Array& List(const Json::Value& object, std::string_view name) {
    const auto* list = Field(object, name).List();
    if (!list) Fail(name);
    return *list;
}

inline bool Bool(const Json::Value& object, std::string_view name) {
    const auto* value = Field(object, name).Bool();
    if (!value) Fail(name);
    return *value;
}

inline uint32_t Number(const Json::Value& object, std::string_view name) {
    const auto value = Field(object, name).Integer();
    if (!value || *value > UINT32_MAX) Fail(name);
    return static_cast<uint32_t>(*value);
}

inline const std::string& Path(const Json::Value& object, std::string_view name) {
    const auto& path = Text(object, name);
    if (!IsBelowRoot(path)) Fail(name);
    return path;
}

inline Digest Hash(const Json::Value& value, std::string_view name) {
    const auto digest = value.Text() ? ParseDigest(*value.Text()) : std::nullopt;
    if (!digest) Fail(name);
    return *digest;
}

inline File ReadFile(const Json::Value& json) {
    File file{Path(json, "path"), Number(json, "size"), Hash(Field(json, "sha256"), "sha256"), Bool(json, "code"), {}};
    const auto& blocks = List(json, "blocks");
    if (blocks.size() != BlockCount(file.size)) Fail("blocks");
    file.blocks.reserve(blocks.size());
    for (const auto& block : blocks) file.blocks.push_back(Hash(block, "blocks"));
    return file;
}

inline Part ReadPart(const Json::Value& json, const std::vector<File>& files) {
    Part part;
    part.size = Number(json, "size");
    const auto& from = Text(json, "from");
    if (from == "zero") return part;
    part.offset = Number(json, "offset");
    if (from == "disc") {
        part.from = Part::From::Disc;
    } else if (from == "pack") {
        part.from = Part::From::Pack;
        part.file = Number(json, "file");
        if (part.file >= files.size() || uint64_t{part.offset} + part.size > files[part.file].size) Fail("parts");
    } else {
        Fail("from");
    }
    return part;
}

inline DiscFile ReadDiscFile(const Json::Value& json, const std::vector<File>& files) {
    DiscFile file{Path(json, "path"), Number(json, "size"), {}};
    uint64_t end = 0;
    for (const auto& part : List(json, "parts")) {
        file.parts.push_back(ReadPart(part, files));
        end += file.parts.back().size;
    }
    if (end != file.size) Fail("parts");
    return file;
}

} // namespace Detail

// throws a std::runtime_error that can be shown to the player
inline Description Parse(std::string_view text) {
    using namespace Detail;
    const auto json = Json::Parse(text);
    if (!json) throw std::runtime_error("The mod description is damaged.");
    if (Number(*json, "schema") != 1) Fail("schema");

    Description result;
    result.name = Text(*json, "name");
    result.gameId = Text(*json, "gameId");
    result.disc = Number(*json, "disc");
    result.revision = Number(*json, "revision");
    result.root = Text(*json, "root");
    result.code = Text(*json, "code");
    result.content = Text(*json, "content");
    for (const auto& file : List(*json, "files")) result.files.push_back(ReadFile(file));
    for (const auto& file : List(*json, "discFiles")) result.discFiles.push_back(ReadDiscFile(file, result.files));
    if (const auto& save = Field(*json, "save"); !save.IsNull()) {
        result.save = Save{Path(save, "path"), Bool(save, "clone")};
    }
    return result;
}

// calls read(part, offset in the part, length, destination) for every piece of the range, in order
template <typename Read>
bool ReadParts(const std::vector<Part>& parts, uint32_t offset, uint32_t length, uint8_t* destination, Read&& read) {
    uint64_t start = 0;
    const uint64_t end = uint64_t{offset} + length;
    uint64_t done = offset;
    for (const Part& part : parts) {
        const uint64_t partEnd = start + part.size;
        if (done < end && done < partEnd) {
            const auto count = static_cast<uint32_t>(std::min(end, partEnd) - done);
            if (!read(part, static_cast<uint32_t>(done - start), count, destination + (done - offset))) return false;
            done += count;
        }
        start = partEnd;
    }
    return done == end;
}

} // namespace ModDescription
