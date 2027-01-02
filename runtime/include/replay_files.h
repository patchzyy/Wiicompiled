#pragma once

#include "host_file.h"
#include "replay_plan.h"

#include <array>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

// the files of a recording and of its results. no guest or host state in here.
namespace Replay {

using Inputs = std::array<std::array<uint8_t, 128>, 4>;
inline constexpr std::string_view kInputMagic = "WCINPUT1";
inline constexpr std::string_view kStateMagic = "WCSTATE1";
inline constexpr uint32_t kChunkSize = 1u << 20;

class File {
public:
    File() = default;
    File(const std::filesystem::path& path, const char* access) : file(RuntimeHostFile::Open(path, access), &std::fclose) {
        if (!file) throw std::runtime_error("could not open " + path.filename().string());
    }

    explicit operator bool() const { return file != nullptr; }

    void Write(const void* data, size_t size) {
        if (size && std::fwrite(data, 1, size, file.get()) != size) throw std::runtime_error("could not write a replay file");
    }
    void Write(std::string_view text) { Write(text.data(), text.size()); }
    template <typename T>
    void Value(T value) {
        static_assert(std::is_integral_v<T>);
        Write(&value, sizeof(value));
    }
    // a crash right after this frame still leaves everything up to it.
    void Flush() {
        if (std::fflush(file.get()) != 0) throw std::runtime_error("could not write a replay file");
    }
    size_t Read(void* data, size_t size) { return std::fread(data, 1, size, file.get()); }

private:
    std::unique_ptr<std::FILE, int (*)(std::FILE*)> file{nullptr, &std::fclose};
};

class InputReader {
public:
    explicit InputReader(const std::filesystem::path& path) : file(path, "rb") {
        std::array<char, kInputMagic.size()> magic{};
        if (file.Read(magic.data(), magic.size()) != magic.size() || std::string_view(magic.data(), magic.size()) != kInputMagic)
            throw std::runtime_error("not an input recording: " + path.filename().string());
    }

    // empty at the end of the recording.
    std::optional<Inputs> Next() {
        Inputs inputs{};
        const auto size = file.Read(inputs.data(), sizeof(inputs));
        if (size == 0) return std::nullopt;
        if (size != sizeof(inputs)) throw std::runtime_error("the input recording ends in the middle of a frame");
        return inputs;
    }

private:
    File file;
};

class InputWriter {
public:
    explicit InputWriter(const std::filesystem::path& path) : file(path, "wb") { file.Write(kInputMagic); }

    void Add(const Inputs& inputs) {
        file.Write(inputs.data(), sizeof(inputs));
        file.Flush();
    }

private:
    File file;
};

struct StateRow {
    uint64_t frame = 0, ticks = 0;
    uint64_t switches = 0, draws = 0, audio = 0, save = 0;
    uint32_t switchCount = 0, drawCount = 0;
    std::vector<uint64_t> memory;
};

class StateWriter {
public:
    StateWriter(const std::filesystem::path& path, std::span<const uint32_t> chunks) : file(path, "wb") {
        file.Write(kStateMagic);
        file.Value(static_cast<uint32_t>(6 * sizeof(uint64_t) + 2 * sizeof(uint32_t) + chunks.size() * sizeof(uint64_t)));
        file.Value(static_cast<uint32_t>(chunks.size()));
        for (const auto address : chunks) file.Value(address);
    }

    void Add(const StateRow& row) {
        for (const auto value : {row.frame, row.ticks, row.switches, row.draws, row.audio, row.save}) file.Value(value);
        file.Value(row.switchCount);
        file.Value(row.drawCount);
        file.Write(row.memory.data(), row.memory.size() * sizeof(uint64_t));
        file.Flush();
    }

private:
    File file;
};

// follows a pointer chain. read(address, size) gives the big-endian value, or nothing for a bad address.
template <typename Read>
std::optional<uint64_t> ReadWatch(const Watch& watch, Read&& read) {
    uint32_t address = watch.path.front();
    for (size_t i = 1; i < watch.path.size(); ++i) {
        const std::optional<uint64_t> pointer = read(address, 4u);
        if (!pointer) return std::nullopt;
        address = static_cast<uint32_t>(*pointer) + watch.path[i];
    }
    return read(address, watch.size);
}

template <typename Read>
std::string WatchRow(uint64_t frame, uint32_t draws, std::span<const Watch> watches, Read&& read) {
    std::string row = std::to_string(frame) + '\t' + std::to_string(draws);
    for (const auto& watch : watches) {
        row += '\t';
        const auto value = ReadWatch(watch, read);
        if (!value) {
            row += '-';
            continue;
        }
        char text[24];
        std::snprintf(text, sizeof(text), "%" PRIx64, *value);
        row += text;
    }
    return row + '\n';
}

inline std::string WatchHeader(std::span<const Watch> watches) {
    std::string row = "frame\tdraws";
    for (const auto& watch : watches) row += '\t' + watch.name;
    return row + '\n';
}

struct Result {
    std::string status = "running";
    std::string reason;
    bool recording = false;
    bool virtualClock = false;
    uint64_t frames = 0;
    uint64_t requestDifferences = 0;
    std::optional<uint64_t> firstRequestDifference;
};

inline std::string ResultJson(const Result& result) {
    std::string reason;
    for (const char c : result.reason) {
        if (static_cast<unsigned char>(c) < 0x20) {
            reason += ' ';
            continue;
        }
        if (c == '"' || c == '\\') reason += '\\';
        reason += c;
    }
    return "{\"status\":\"" + result.status + "\",\"reason\":\"" + reason + "\",\"mode\":\"" +
           (result.recording ? "record" : "play") + "\",\"clock\":\"" + (result.virtualClock ? "virtual" : "player") +
           "\",\"frames\":" + std::to_string(result.frames) +
           ",\"request_differences\":" + std::to_string(result.requestDifferences) + ",\"first_request_difference\":" +
           (result.firstRequestDifference ? std::to_string(*result.firstRequestDifference) : "null") + "}\n";
}

} // namespace Replay
