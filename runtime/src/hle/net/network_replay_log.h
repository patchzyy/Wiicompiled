#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

// what the network answered, in the order the game got to see it. no guest or host state in here.
namespace NetworkReplay {

inline constexpr std::string_view kMagic = "WCNET001";

enum class Kind : uint8_t {
    Direct,   // answered during the call
    Start,    // a call that may have to wait
    Complete, // the end of one that did
};

enum class Outcome : uint8_t { Answered, NotApplicable, Started };

struct Entry {
    Kind kind = Kind::Direct;
    Outcome outcome = Outcome::Answered;
    uint8_t device = 0;
    bool idle = false;    // nothing to report yet, the game just asks again
    bool repeats = false; // asking again changes nothing
    uint32_t command = 0;
    uint32_t socket = 0;
    uint32_t requestSize = 0;
    uint64_t requestHash = 0;
    uint64_t frame = 0;
    uint64_t pump = 0;
    uint32_t call = 0;    // pairs a start with its completion, from 1
    int32_t result = 0;
    uint32_t address = 0; // where the first output was, for answers with pointers in them
    std::vector<std::vector<uint8_t>> outputs;

    bool SameCall(const Entry& other) const {
        return std::tie(kind, device, command, socket) == std::tie(other.kind, other.device, other.command, other.socket);
    }
};

inline std::vector<uint8_t> Encode(const Entry& entry) {
    std::vector<uint8_t> bytes;
    const auto add = [&](const auto& value) {
        const auto* data = reinterpret_cast<const uint8_t*>(&value);
        bytes.insert(bytes.end(), data, data + sizeof(value));
    };
    add(entry.kind);
    add(entry.outcome);
    add(entry.device);
    add(static_cast<uint8_t>(entry.idle | entry.repeats << 1));
    add(entry.command);
    add(entry.socket);
    add(entry.requestSize);
    add(entry.requestHash);
    add(entry.frame);
    add(entry.pump);
    add(entry.call);
    add(entry.result);
    add(entry.address);
    add(static_cast<uint32_t>(entry.outputs.size()));
    for (const auto& output : entry.outputs) {
        add(static_cast<uint32_t>(output.size()));
        bytes.insert(bytes.end(), output.begin(), output.end());
    }
    return bytes;
}

// takes one entry off the front, or returns nothing when it isn't all there.
inline std::optional<Entry> DecodeEntry(std::span<const uint8_t>& bytes) {
    const auto take = [&](auto& value) {
        if (sizeof(value) > bytes.size()) return false;
        std::memcpy(&value, bytes.data(), sizeof(value));
        bytes = bytes.subspan(sizeof(value));
        return true;
    };
    const auto read = [&](auto&... values) { return (take(values) && ...); };
    Entry entry;
    uint8_t flags = 0;
    uint32_t outputs = 0;
    if (!read(entry.kind, entry.outcome, entry.device, flags, entry.command, entry.socket, entry.requestSize,
              entry.requestHash, entry.frame, entry.pump, entry.call, entry.result, entry.address, outputs)) return std::nullopt;
    if (entry.kind > Kind::Complete || entry.outcome > Outcome::Started || flags > 3)
        throw std::runtime_error("the network recording is damaged");
    entry.idle = flags & 1;
    entry.repeats = flags & 2;
    for (uint32_t i = 0; i < outputs; ++i) {
        uint32_t size = 0;
        if (!read(size) || size > bytes.size()) return std::nullopt;
        const auto data = bytes.first(size);
        entry.outputs.emplace_back(data.begin(), data.end());
        bytes = bytes.subspan(size);
    }
    return entry;
}

struct Log {
    std::vector<Entry> entries;
    bool cut = false; // the game was killed while it wrote the next one
};

// the whole file after its magic.
inline Log Decode(std::span<const uint8_t> bytes) {
    Log log;
    while (!bytes.empty()) {
        auto entry = DecodeEntry(bytes);
        if (!entry) {
            log.cut = true;
            break;
        }
        log.entries.push_back(std::move(*entry));
    }
    return log;
}

// finds the recorded answer for what the game asks now.
// exact: both runs are on the virtual clock, so everything has to come in the recorded order.
// otherwise every kind of call on every socket has its own order, and answers keep their recorded time.
class Playback {
public:
    Playback(std::vector<Entry> recorded, bool exact) : entries(std::move(recorded)), exact(exact) {
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& entry = entries[i];
            if (entry.kind == Kind::Complete) completions[entry.call] = i;
            else streams[KeyOf(entry)].items.push_back(i);
        }
    }

    // null when the recording has no answer. Reason() says why.
    const Entry* Find(const Entry& request) {
        return exact ? FindExact(request) : FindLoose(request);
    }

    // the game waits for this answer now. ids tell two waits apart.
    uint32_t Wait(const Entry& started, uint64_t frame) {
        const uint32_t id = nextWait++;
        const auto completion = completions.find(started.call);
        if (completion == completions.end()) return id; // it never came
        const auto& answer = entries[completion->second];
        waits.push_back({id, completion->second, frame + (answer.frame - std::min(answer.frame, started.frame))});
        return id;
    }

    struct Ready {
        uint32_t id;
        const Entry* answer;
    };

    // call until it returns nothing. pump counts the times the game could have received answers.
    std::optional<Ready> Next(uint64_t frame, uint64_t pump) {
        const auto due = std::find_if(waits.begin(), waits.end(), [&](const Waiting& wait) {
            return exact ? wait.entry == cursor && entries[cursor].pump <= pump : wait.frame <= frame;
        });
        if (due == waits.end()) return std::nullopt;
        const Ready ready{due->id, &entries[due->entry]};
        waits.erase(due);
        if (exact) ++cursor;
        return ready;
    }

    // only the exact order tells an answer nobody wanted from one that would still come.
    std::optional<std::string> Missed(uint64_t frame) const {
        if (!exact || cursor >= entries.size() || entries[cursor].frame > frame) return std::nullopt;
        return "the game never got to " + Describe(entries[cursor]) + ", recorded in frame " +
               std::to_string(entries[cursor].frame);
    }

    const std::string& Reason() const { return reason; }

private:
    using Key = std::tuple<Kind, uint8_t, uint32_t, uint32_t>;
    static Key KeyOf(const Entry& entry) { return {entry.kind, entry.device, entry.command, entry.socket}; }

    struct Stream {
        std::vector<size_t> items;
        size_t next = 0;
        const Entry* lastIdle = nullptr;
        const Entry* last = nullptr;
    };
    struct Waiting {
        uint32_t id;
        size_t entry;
        uint64_t frame;
    };

    static std::string Describe(const Entry& entry) {
        return std::string(entry.kind == Kind::Complete ? "an answer to " : "") + "command " +
               std::to_string(entry.command) + " of device " + std::to_string(entry.device) + " on socket " +
               std::to_string(entry.socket);
    }

    const Entry* FindExact(const Entry& request) {
        if (cursor >= entries.size()) {
            reason = "the game sent " + Describe(request) + " after the end of the network recording";
            return nullptr;
        }
        const auto& entry = entries[cursor];
        if (!entry.SameCall(request) || entry.requestSize != request.requestSize) {
            reason = "the game sent " + Describe(request) + " (" + std::to_string(request.requestSize) +
                     " bytes) where the recording has " + Describe(entry) + " (" + std::to_string(entry.requestSize) + " bytes)";
            return nullptr;
        }
        ++cursor;
        return &entry;
    }

    const Entry* FindLoose(const Entry& request) {
        const auto found = streams.find(KeyOf(request));
        if (found == streams.end()) {
            reason = "the recording never has " + Describe(request);
            return nullptr;
        }
        auto& stream = found->second;
        // skip ahead to the next real answer once its time has come.
        auto real = stream.next;
        while (real < stream.items.size() && entries[stream.items[real]].idle) ++real;
        const bool waited = real != stream.next;
        if (real < stream.items.size() && (!waited || entries[stream.items[real]].frame <= request.frame)) {
            stream.next = real + 1;
            stream.last = &entries[stream.items[real]];
            if (waited) stream.lastIdle = &entries[stream.items[real - 1]];
            return stream.last;
        }
        if (waited) return stream.lastIdle = &entries[stream.items[stream.next]];
        // asked more often than while recording.
        const auto* last = stream.last;
        if (last && last->outcome == Outcome::Started) return last->repeats ? last : NeverAnswer(request);
        if (stream.lastIdle) return stream.lastIdle;
        if (last && last->repeats) return last;
        reason = "the recording has no more answers for " + Describe(request);
        return nullptr;
    }

    const Entry* NeverAnswer(const Entry& request) {
        unanswered = request;
        unanswered.outcome = Outcome::Started;
        return &unanswered;
    }

    const std::vector<Entry> entries;
    const bool exact;
    Entry unanswered;
    size_t cursor = 0;
    std::map<Key, Stream> streams;
    std::map<uint32_t, size_t> completions;
    std::vector<Waiting> waits;
    uint32_t nextWait = 1;
    std::string reason;
};

} // namespace NetworkReplay
