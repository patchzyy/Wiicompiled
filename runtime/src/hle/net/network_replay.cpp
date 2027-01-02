#include "network_replay_tap.h"

#include "isa/big_endian.h"
#include "network_replay.h"
#include "network_replay_log.h"
#include "replay.h"
#include "replay_files.h"
#include "runtime_log.h"

#include <xxhash.h>

#include <iterator>
#include <memory>

namespace NetworkReplay {
namespace {

using namespace NetworkHle;
using StartOutcome = NetworkDeferredContract::StartOutcome;
using Disposition = NetworkDeferredContract::StartDisposition;

uint32_t Word(std::span<const IoVector> ranges, size_t index, uint32_t offset = 0) {
    if (index >= ranges.size() || ranges[index].size < offset + 4u) return 0;
    const uint32_t address = ranges[index].address + offset;
    return Memory::Contains(address, 4) ? Memory::Read32(address) : 0;
}

// the descriptor is also an input of these, but sits in the output buffer.
bool AsksInOutput(const Request& request) {
    return request.device == DeviceKind::IpTop &&
           (request.command == IOCTL_SO_POLL || request.command == IOCTL_SO_GETSOCKOPT);
}

uint32_t SocketOf(const Request& request) {
    if (request.device == DeviceKind::Ssl) return request.command == IOCTLV_NET_SSL_NEW ? 0 : Word(request.inputs, 0);
    if (AsksInOutput(request)) return Word(request.outputs, 0);
    switch (request.command) {
    case IOCTLV_SO_SENDTO:
        return Word(request.inputs, 1);
    case IOCTL_SO_ACCEPT:
    case IOCTL_SO_BIND:
    case IOCTL_SO_CLOSE:
    case IOCTL_SO_CONNECT:
    case IOCTL_SO_FCNTL:
    case IOCTL_SO_GETPEERNAME:
    case IOCTL_SO_GETSOCKNAME:
    case IOCTL_SO_SETSOCKOPT:
    case IOCTL_SO_LISTEN:
    case IOCTLV_SO_RECVFROM:
    case IOCTL_SO_SHUTDOWN:
        return Word(request.inputs, 0);
    default:
        return 0;
    }
}

Entry Describe(Kind kind, const Request& request) {
    Entry entry;
    entry.kind = kind;
    entry.device = static_cast<uint8_t>(request.device);
    entry.command = request.command;
    entry.socket = SocketOf(request);
    entry.frame = Replay::Frame();
    for (const auto& range : request.inputs) {
        entry.requestSize += range.size;
        if (range.size && Memory::Contains(range.address, range.size))
            entry.requestHash = XXH3_64bits_withSeed(Memory::GetPointer(range.address, range.size), range.size, entry.requestHash);
    }
    if (AsksInOutput(request)) {
        // the rest of the buffer is what the last answer left there.
        const uint32_t entrySize = request.command == IOCTL_SO_POLL ? 12 : 20;
        const uint32_t size = request.outputs.empty() ? 0 : request.outputs[0].size;
        for (uint32_t offset = 0; offset + entrySize <= size; offset += entrySize) {
            const uint32_t asked[]{Word(request.outputs, 0, offset), Word(request.outputs, 0, offset + 4)};
            entry.requestHash = XXH3_64bits_withSeed(asked, sizeof(asked), entry.requestHash);
        }
    }
    return entry;
}

// ssl calls answer 0 and put their real result in the first output.
int32_t ResultOf(const Request& request, int32_t result) {
    return request.device == DeviceKind::Ssl ? static_cast<int32_t>(Word(request.outputs, 0)) : result;
}

bool IsIdle(const Request& request, int32_t result) {
    if (request.device == DeviceKind::Ssl) return result == SSL_ERR_RAGAIN || result == SSL_ERR_WAGAIN;
    return result == -SO_EAGAIN || result == -SO_EINPROGRESS || result == -SO_EALREADY ||
           (request.command == IOCTL_SO_POLL && result == 0);
}

bool IsReceive(const Request& request) {
    return request.command == (request.device == DeviceKind::Ssl ? uint32_t(IOCTLV_NET_SSL_READ) : uint32_t(IOCTLV_SO_RECVFROM));
}

// answers that hand out something new can't be given twice.
bool Repeats(const Request& request, int32_t result) {
    if (IsReceive(request)) return result <= 0;
    if (request.device == DeviceKind::Ssl) return request.command != IOCTLV_NET_SSL_NEW;
    return request.command != IOCTL_SO_SOCKET && request.command != IOCTL_SO_ACCEPT;
}

bool IsNameLookup(const Request& request) {
    return request.device == DeviceKind::IpTop &&
           (request.command == IOCTL_SO_GETHOSTBYNAME || request.command == IOCTL_SO_INETATON ||
            request.command == IOCTLV_SO_GETADDRINFO);
}

void StoreOutputs(Entry& entry, const Request& request, int32_t result) {
    entry.address = request.outputs.empty() ? 0 : request.outputs[0].address;
    const size_t payload = request.device == DeviceKind::Ssl ? 1 : 0;
    for (size_t i = 0; i < request.outputs.size(); ++i) {
        const auto& range = request.outputs[i];
        uint32_t size = range.size;
        if (IsReceive(request) && i == payload) size = std::min(size, static_cast<uint32_t>(std::max(result, 0)));
        auto& bytes = entry.outputs.emplace_back();
        if (!size || !Memory::Contains(range.address, size)) continue;
        const auto* data = Memory::GetPointer(range.address, size);
        bytes.assign(data, data + size);
    }
}

// a name lookup answers with pointers into its own buffer, which can be somewhere else now.
void MovePointers(std::vector<uint8_t>& bytes, uint32_t command, uint32_t from, uint32_t to) {
    const auto move = [&](size_t offset) -> uint32_t {
        if (offset + 4 > bytes.size()) return 0;
        const uint32_t value = BigEndian::Read32(bytes.data() + offset);
        if (value) BigEndian::Write32(bytes.data() + offset, value - from + to);
        return value;
    };
    if (command == IOCTL_SO_GETHOSTBYNAME) {
        for (const size_t offset : {0u, 4u, 12u}) move(offset);
        for (size_t offset = 0x340; move(offset); offset += 4) {}
    } else if (command == IOCTLV_SO_GETADDRINFO) {
        for (size_t info = 0; info + 0x20 <= bytes.size();) {
            move(info + 0x18);
            const uint32_t next = move(info + 0x1C);
            if (next <= from + info) break;
            info = next - from;
        }
    }
}

struct PendingCall {
    DeviceKind device;
    uint32_t command;
    std::vector<IoVector> inputs, outputs;

    explicit PendingCall(const Request& request) : device(request.device), command(request.command),
        inputs(request.inputs.begin(), request.inputs.end()), outputs(request.outputs.begin(), request.outputs.end()) {}
    operator Request() const { return {device, command, inputs, outputs}; }
};

class Recorder final : public Tap {
public:
    explicit Recorder(const std::filesystem::path& path) : file(path, "wb") { file.Write(kMagic); }

    bool Playing() const override { return false; }
    void Pump() override { ++pump; }
    uint32_t Call() const override { return nextCall; }

    void Answered(const Request& request, int32_t result) override {
        auto entry = Describe(Kind::Direct, request);
        Fill(entry, request, result);
        Add(entry);
    }

    void Started(const Request& request, const StartOutcome& outcome) override {
        auto entry = Describe(Kind::Start, request);
        if (outcome.disposition == Disposition::NotApplicable) {
            entry.outcome = Outcome::NotApplicable;
            entry.idle = true;
        } else if (outcome.disposition == Disposition::Started) {
            entry.outcome = Outcome::Started;
            entry.repeats = IsNameLookup(request);
            entry.call = nextCall;
            waiting.emplace(nextCall++, PendingCall(request));
        } else {
            Fill(entry, request, outcome.result);
        }
        Add(entry);
    }

    void Completed(uint32_t call, int32_t result) override {
        const auto found = waiting.extract(call);
        if (!found) return;
        const Request request = found.mapped();
        Entry entry;
        entry.kind = Kind::Complete;
        entry.device = static_cast<uint8_t>(request.device);
        entry.command = request.command;
        entry.frame = Replay::Frame();
        entry.call = call;
        Fill(entry, request, result);
        Add(entry);
    }

    int32_t Answer(const Request&) override { return 0; }
    StartOutcome Start(const Request&) override { return {}; }
    std::optional<uint32_t> NextReady() override { return std::nullopt; }
    int32_t WriteAnswer() override { return 0; }

    void Flush() { file.Flush(); }

private:
    static void Fill(Entry& entry, const Request& request, int32_t result) {
        const auto value = ResultOf(request, result);
        entry.result = result;
        entry.idle = IsIdle(request, value);
        entry.repeats = Repeats(request, value);
        StoreOutputs(entry, request, value);
    }

    void Add(Entry& entry) {
        entry.pump = pump;
        const auto bytes = Encode(entry);
        file.Write(bytes.data(), bytes.size());
    }

    Replay::File file;
    uint64_t pump = 0;
    uint32_t nextCall = 1;
    std::map<uint32_t, PendingCall> waiting;
};

class Player final : public Tap {
public:
    Player(std::vector<Entry> entries, bool exact) : playback(std::move(entries), exact) {}

    bool Playing() const override { return true; }
    void Pump() override { ++pump; }
    uint32_t Call() const override { return call; }

    void Answered(const Request&, int32_t) override {}
    void Started(const Request&, const StartOutcome&) override {}
    void Completed(uint32_t, int32_t) override {}

    int32_t Answer(const Request& request) override {
        const auto asked = Describe(Kind::Direct, request);
        return Write(Find(asked), request, asked);
    }

    StartOutcome Start(const Request& request) override {
        const auto asked = Describe(Kind::Start, request);
        const auto& entry = Find(asked);
        if (entry.outcome == Outcome::NotApplicable) return StartOutcome::NotApplicable();
        if (entry.outcome == Outcome::Answered) return StartOutcome::Immediate(Write(entry, request, asked));
        call = playback.Wait(entry, Replay::Frame());
        waiting.emplace(call, PendingCall(request));
        return StartOutcome::Started(0);
    }

    std::optional<uint32_t> NextReady() override {
        ready = playback.Next(Replay::Frame(), pump);
        return ready ? std::optional(ready->id) : std::nullopt;
    }

    int32_t WriteAnswer() override {
        const auto found = waiting.extract(ready->id);
        return Write(*ready->answer, found.mapped(), *ready->answer);
    }

    std::optional<std::string> Missed(uint64_t frame) const { return playback.Missed(frame); }

private:
    const Entry& Find(const Entry& asked) {
        const auto* entry = playback.Find(asked);
        if (!entry) Replay::Diverged(playback.Reason());
        if (entry->requestSize != asked.requestSize || entry->requestHash != asked.requestHash) Replay::RequestDiffers();
        return *entry;
    }

    static int32_t Write(const Entry& entry, const Request& request, const Entry& asked) {
        for (size_t i = 0; i < std::min(entry.outputs.size(), request.outputs.size()); ++i) {
            auto bytes = entry.outputs[i];
            const auto& range = request.outputs[i];
            if (i == 0 && entry.result == 0 && IsNameLookup(request)) MovePointers(bytes, request.command, entry.address, range.address);
            const auto size = std::min(static_cast<uint32_t>(bytes.size()), range.size);
            if (size && Memory::Contains(range.address, size)) CopyToGuest(range.address, bytes.data(), size);
        }
        return WholeSend(entry, request, asked);
    }

    // a message that went out whole does so again, also when it has another length now.
    static int32_t WholeSend(const Entry& entry, const Request& request, const Entry& asked) {
        const bool ssl = request.device == DeviceKind::Ssl;
        if (request.command != (ssl ? uint32_t(IOCTLV_NET_SSL_WRITE) : uint32_t(IOCTLV_SO_SENDTO)) ||
            entry.requestSize == asked.requestSize) return entry.result;
        const size_t payload = ssl ? 1 : 0;
        if (payload >= request.inputs.size()) return entry.result;
        const uint32_t size = request.inputs[payload].size;
        const uint32_t recorded = entry.requestSize - (asked.requestSize - size);
        if (static_cast<uint32_t>(ResultOf(request, entry.result)) != recorded) return entry.result;
        if (!ssl) return static_cast<int32_t>(size);
        Memory::Write32(request.outputs[0].address, size);
        return entry.result;
    }

    Playback playback;
    uint64_t pump = 0;
    uint32_t call = 0;
    std::map<uint32_t, PendingCall> waiting;
    std::optional<Playback::Ready> ready;
};

Recorder* recorder = nullptr;
Player* player = nullptr;

} // namespace

// both stay until the process ends, like the sockets they stand for.
void Record(const std::filesystem::path& file) {
    tap = recorder = new Recorder(file);
}

void Play(const std::filesystem::path& file, bool exact) {
    std::ifstream input(file, std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
    if (bytes.size() < kMagic.size() || std::memcmp(bytes.data(), kMagic.data(), kMagic.size()) != 0)
        throw std::runtime_error("could not read the network recording");
    auto log = Decode(std::span(bytes).subspan(kMagic.size()));
    if (log.cut) RT_LOGF(RT_TAG_NET, "the network recording stops in the middle of an answer, playing the %zu before it\n",
                         log.entries.size());
    tap = player = new Player(std::move(log.entries), exact);
}

void Flush() {
    if (recorder) recorder->Flush();
}

std::optional<std::string> Missed(uint64_t frame) {
    return player ? player->Missed(frame) : std::nullopt;
}

} // namespace NetworkReplay
