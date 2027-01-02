#include "hle/net/network_replay_log.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (0)

namespace {

using namespace NetworkReplay;

constexpr uint32_t kSend = 1, kReceive = 2;

Entry Call(Kind kind, uint32_t command, uint32_t socket, uint64_t frame, int32_t result = 0) {
    Entry entry;
    entry.kind = kind;
    entry.command = command;
    entry.socket = socket;
    entry.frame = frame;
    entry.result = result;
    return entry;
}

Entry Idle(uint32_t socket, uint64_t frame) {
    auto entry = Call(Kind::Direct, kReceive, socket, frame, -6);
    entry.idle = entry.repeats = true;
    return entry;
}

Entry Waiting(uint32_t socket, uint64_t frame, uint32_t call) {
    auto entry = Call(Kind::Start, kReceive, socket, frame);
    entry.outcome = Outcome::Started;
    entry.call = call;
    return entry;
}

Entry Done(uint64_t frame, uint64_t pump, uint32_t call, int32_t result) {
    auto entry = Call(Kind::Complete, kReceive, 0, frame, result);
    entry.pump = pump;
    entry.call = call;
    return entry;
}

Entry Ask(uint32_t command, uint32_t socket, uint64_t frame, Kind kind = Kind::Direct) {
    return Call(kind, command, socket, frame);
}

bool Damaged(std::span<const uint8_t> bytes) {
    try {
        Decode(bytes);
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

void TestFormat() {
    Entry first{.kind = Kind::Complete, .outcome = Outcome::NotApplicable, .device = 3, .idle = true, .repeats = false,
                .command = 4, .socket = 5, .requestSize = 6, .requestHash = 0x1122334455667788ull, .frame = 7, .pump = 8,
                .call = 9, .result = -10, .address = 0x80001234u, .outputs = {{1, 2, 3}, {}}};
    const Entry second{.repeats = true, .result = 11};
    auto bytes = Encode(first);
    const auto split = bytes.size();
    const auto more = Encode(second);
    bytes.insert(bytes.end(), more.begin(), more.end());

    const auto log = Decode(bytes);
    const auto& entries = log.entries;
    CHECK(!log.cut);
    CHECK(entries.size() == 2 && Encode(entries[0]) == Encode(first) && Encode(entries[1]) == more);
    const auto& entry = entries[0];
    CHECK(entry.SameCall(first) && entry.outcome == first.outcome && entry.idle && !entry.repeats);
    CHECK(entry.requestHash == first.requestHash && entry.frame == 7 && entry.pump == 8 && entry.call == 9);
    CHECK(entry.result == -10 && entry.address == first.address && entry.outputs == first.outputs);
    CHECK(!entries[1].idle && entries[1].repeats && entries[1].outputs.empty());

    // a crash in the middle of an answer keeps the ones before it.
    for (size_t size = 0; size < bytes.size(); ++size) {
        const auto cut = Decode(std::span(bytes).first(size));
        CHECK(cut.entries.size() == (size < split ? 0u : 1u) && cut.cut == (size != 0 && size != split));
        if (size >= split) CHECK(Encode(cut.entries[0]) == Encode(first));
    }
    bytes[0] = 9;
    CHECK(Damaged(bytes));
}

void TestExactOrder() {
    Playback playback({Call(Kind::Direct, kSend, 1, 5, 10), Waiting(1, 5, 1), Call(Kind::Direct, kSend, 2, 6, 20),
                       Done(7, 3, 1, 30), Call(Kind::Direct, kSend, 1, 8, 40)}, true);
    CHECK(playback.Find(Ask(kSend, 1, 5))->result == 10);
    const auto* started = playback.Find(Ask(kReceive, 1, 5, Kind::Start));
    CHECK(started && started->outcome == Outcome::Started);
    const auto id = playback.Wait(*started, 5);
    // not before everything that came first, and not before its own pump.
    CHECK(!playback.Next(100, 100));
    CHECK(playback.Find(Ask(kSend, 2, 6))->result == 20);
    CHECK(!playback.Next(6, 2));
    const auto ready = playback.Next(7, 3);
    CHECK(ready && ready->id == id && ready->answer->result == 30 && !playback.Next(7, 3));
    CHECK(playback.Find(Ask(kSend, 1, 8))->result == 40);
    CHECK(!playback.Find(Ask(kSend, 1, 9)) && playback.Reason().find("after the end") != std::string::npos);
}

void TestExactDivergence() {
    const std::vector<Entry> entries{Call(Kind::Direct, kSend, 1, 5)};
    auto longer = Ask(kSend, 1, 5);
    longer.requestSize = 4;
    for (const auto& request : {Ask(kSend, 2, 5), Ask(kReceive, 1, 5), Ask(kSend, 1, 5, Kind::Start), longer}) {
        Playback playback(entries, true);
        CHECK(!playback.Find(request) && !playback.Reason().empty());
    }
    Playback playback(entries, true);
    CHECK(playback.Find(Ask(kSend, 1, 99)));
}

void TestMissed() {
    const std::vector<Entry> entries{Call(Kind::Direct, kSend, 1, 5), Call(Kind::Direct, kSend, 2, 7)};
    Playback playback(entries, true);
    CHECK(!playback.Missed(4) && playback.Missed(5));
    CHECK(playback.Find(Ask(kSend, 1, 5)));
    // a shorter playback doesn't get to the last one.
    CHECK(!playback.Missed(6));
    const auto missed = playback.Missed(7);
    CHECK(missed && missed->find("socket 2") != std::string::npos && missed->find("frame 7") != std::string::npos);
    CHECK(playback.Find(Ask(kSend, 2, 7)) && !playback.Missed(100));
    CHECK(!Playback(entries, false).Missed(100));
}

void TestLooseStreams() {
    Playback playback({Call(Kind::Direct, kSend, 1, 1, 10), Call(Kind::Direct, kSend, 2, 1, 20),
                       Call(Kind::Direct, kSend, 1, 2, 11)}, false);
    // sockets don't wait for each other.
    CHECK(playback.Find(Ask(kSend, 1, 1))->result == 10 && playback.Find(Ask(kSend, 1, 1))->result == 11);
    CHECK(playback.Find(Ask(kSend, 2, 1))->result == 20);
    CHECK(!playback.Find(Ask(kSend, 1, 3)) && playback.Reason().find("no more answers") != std::string::npos);
    CHECK(!playback.Find(Ask(kReceive, 1, 1)) && playback.Reason().find("never has") != std::string::npos);
}

void TestLooseIdle() {
    Playback playback({Idle(1, 1), Idle(1, 2), Call(Kind::Direct, kReceive, 1, 10, 5), Idle(1, 11)}, false);
    // asked far more or far less often than while recording, the data still comes at its own time.
    for (uint64_t frame = 1; frame < 10; ++frame)
        for (int i = 0; i < 3; ++i) CHECK(playback.Find(Ask(kReceive, 1, frame))->result == -6);
    CHECK(playback.Find(Ask(kReceive, 1, 10))->result == 5);
    for (int i = 0; i < 3; ++i) CHECK(playback.Find(Ask(kReceive, 1, 10))->result == -6);

    // two messages in a row with nothing between them.
    Playback late({Idle(1, 1), Call(Kind::Direct, kReceive, 1, 2, 5), Call(Kind::Direct, kReceive, 1, 2, 6)}, false);
    CHECK(late.Find(Ask(kReceive, 1, 50))->result == 5 && late.Find(Ask(kReceive, 1, 50))->result == 6);
    CHECK(late.Find(Ask(kReceive, 1, 50))->result == -6);
}

void TestLooseWaits() {
    Playback playback({Waiting(1, 10, 1), Waiting(2, 10, 2), Done(14, 1, 2, 22), Done(20, 2, 1, 11)}, false);
    const auto start = [&](uint32_t socket, uint64_t frame) {
        return playback.Wait(*playback.Find(Ask(kReceive, socket, frame, Kind::Start)), frame);
    };
    const auto first = start(1, 100), second = start(2, 101);
    // each takes as long as it did.
    CHECK(first != second && !playback.Next(104, 1000));
    const auto early = playback.Next(105, 0);
    CHECK(early && early->id == second && early->answer->result == 22 && !playback.Next(109, 0));
    const auto last = playback.Next(110, 0);
    CHECK(last && last->id == first && last->answer->result == 11);

    // one more wait than recorded: nothing ever comes, and the request itself is no difference.
    auto request = Ask(kReceive, 1, 120, Kind::Start);
    request.requestSize = 8;
    request.requestHash = 9;
    const auto* extra = playback.Find(request);
    CHECK(extra && extra->outcome == Outcome::Started && extra->requestSize == 8 && extra->requestHash == 9);
    playback.Wait(*extra, 120);
    CHECK(!playback.Next(100000, 100000));
}

void TestUnansweredWait() {
    // the recording stopped while the game was still waiting.
    Playback playback({Waiting(1, 10, 1)}, false);
    playback.Wait(*playback.Find(Ask(kReceive, 1, 10, Kind::Start)), 10);
    CHECK(!playback.Next(100000, 100000));
}

} // namespace

int main() {
    TestFormat();
    TestExactOrder();
    TestExactDivergence();
    TestMissed();
    TestLooseStreams();
    TestLooseIdle();
    TestLooseWaits();
    TestUnansweredWait();
}
