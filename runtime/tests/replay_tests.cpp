#include "netplay_probe.h"
#include "replay.h"
#include "replay_files.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <map>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (0)

namespace {

namespace fs = std::filesystem;
using namespace Replay;

struct Folder {
    fs::path path = fs::temp_directory_path() /
        ("wiicomp-replay-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Folder() { fs::create_directories(path); }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::string Contents(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

// why it was refused, or nothing.
std::string Refusal(const std::function<void()>& run) {
    try {
        run();
    } catch (const std::exception& error) {
        return error.what();
    }
    return {};
}

Session Load(const fs::path& folder, const std::string& text) {
    const auto file = folder / "session.toml";
    File(file, "wb").Write(text);
    return LoadSession(file);
}

void TestRecordSession() {
    const Folder folder;
    const auto session = Load(folder.path, R"(mode = "record"
recording = "runs/one"
work = "../work"
clock = "virtual"
frames = 3600
nand = "fixture"
save = "pack save"
inputs = "inputs.bin"
[observe]
every = 2
dump = [600, 601]
trace = [600, 800]
watch_every = 60
watch = [ { name = "lap", path = [0x809BD730, 0xC, -4], size = 1 }, { name = "heat", path = [0x809C1E38] } ]
)");
    CHECK(session.plan && session.error.empty());
    const auto& plan = *session.plan;
    CHECK(plan.recording && plan.virtualClock && !plan.network && !plan.source);
    CHECK(plan.folder == folder.path / "runs" / "one" && plan.work == folder.path.parent_path() / "work");
    CHECK(plan.nand == folder.path / "fixture" && plan.save == folder.path / "pack save");
    CHECK(plan.inputs == folder.path / "inputs.bin" && plan.frames == 3600);
    CHECK(plan.stateEvery == 2 && plan.watchEvery == 60 && plan.dumps == std::vector<uint64_t>({600, 601}));
    CHECK(plan.trace && plan.trace->first == 600 && plan.trace->second == 800);
    CHECK(plan.watches.size() == 2 && plan.watches[0].name == "lap" && plan.watches[0].size == 1);
    CHECK(plan.watches[0].path == std::vector<uint32_t>({0x809BD730u, 0xCu, 0xFFFFFFFCu}) && plan.watches[1].size == 4);
}

// real players can be on the other side of this one.
void TestNetworkRecording() {
    const Folder folder;
    const std::string text = "mode = \"record\"\nrecording = \"run\"\nwork = \"work\"\nclock = \"player\"\nnetwork = true\n";
    const auto session = Load(folder.path, text + "nand = \"fixture\"\n");
    CHECK(session.plan && session.plan->network && session.plan->inputs.empty());
    CHECK(Load(folder.path, text).error.find("prepared 'nand'") != std::string::npos);
    CHECK(Load(folder.path, text + "nand = \"fixture\"\ninputs = \"inputs.bin\"\n").error.find("by hand") != std::string::npos);
}

void TestPlaySession() {
    const Folder folder;
    const std::string text = "mode = \"play\"\nrecording = \"run\"\nwork = \"work\"\nclock = \"player\"\n";
    CHECK(!Load(folder.path, text).plan);

    const Recording recording{"RMCP01", true, true, {true, false, true, false, 5, 12}, "c0de-f11e5", "0123456789abcdef"};
    fs::create_directories(folder.path / "run");
    File(folder.path / "run" / "recording.toml", "wb").Write(WriteRecording(recording));
    auto plan = Load(folder.path, text).plan;
    // the clock belongs to this run, the rest to the recording.
    CHECK(plan && !plan->recording && !plan->virtualClock && plan->network && plan->source);
    CHECK(plan->source->game == "RMCP01" && plan->source->virtualClock);
    CHECK(plan->source->mod == recording.mod && plan->source->overlays == recording.overlays);
    const auto& settings = plan->source->settings;
    CHECK(settings.extraMemory && !settings.widescreen && settings.sensorBarAbove && !settings.rumble);
    CHECK(settings.irSensitivity == 5 && settings.speakerVolume == 12);
    CHECK(plan->nand == folder.path / "run" / "nand" && plan->inputs == folder.path / "run" / "inputs.bin");
    CHECK(plan->save.empty() && !plan->stateEvery && !plan->trace && plan->watches.empty());
    fs::create_directories(folder.path / "run" / "save");
    CHECK(Load(folder.path, text).plan->save == folder.path / "run" / "save");

    for (const auto* line : {"network = true\n", "nand = \"x\"\n", "save = \"x\"\n", "inputs = \"x\"\n"})
        CHECK(Load(folder.path, text + line).error.find("only belongs to a new recording") != std::string::npos);
    CHECK(Load(folder.path, text + "[observe]\nevery = 1\n").error.find("virtual clock") != std::string::npos);
    CHECK(Load(folder.path, text + "[observe]\nwatch = [{ name = \"a\", path = [0x80000000] }]\n").plan);
}

void TestContent() {
    const Recording recording{"RMCP01", true, false, {}, "code-files", "overlays"};
    CHECK(Refusal([&] { CheckContent(recording, "code-files", "overlays"); }).empty());
    for (const auto* mod : {"", "code-other", "other-files"})
        CHECK(Refusal([&] { CheckContent(recording, mod, "overlays"); }).find("mod") != std::string::npos);
    for (const auto* overlays : {"", "other"})
        CHECK(Refusal([&] { CheckContent(recording, "code-files", overlays); }).find("overlay") != std::string::npos);
    const Recording plain{"RMCP01", true, false, {}, "", ""};
    CHECK(Refusal([&] { CheckContent(plain, "", ""); }).empty() && !Refusal([&] { CheckContent(plain, "code", ""); }).empty());
}

// the save hash has these paths in it, relative to the work folder.
void TestSaveFolder() {
    const Folder folder;
    Plan plan, alias;
    plan.work = folder.path / "Work";
    fs::create_directories(plan.work);
    CHECK(SaveFolder(plan) == fs::canonical(plan.work) / "save");
#ifdef _WIN32
    alias.work = folder.path / "WORK";
    CHECK(SaveFolder(alias) == SaveFolder(plan));
#endif
    std::error_code ec;
    fs::create_directory_symlink(folder.path, folder.path / "link", ec);
    if (ec) return;
    alias.work = folder.path / "link" / "Work";
    CHECK(SaveFolder(alias) == SaveFolder(plan));
}

void TestBadSessions() {
    const Folder folder;
    const std::string text = "mode = \"record\"\nrecording = \"run\"\nwork = \"work\"\nclock = \"virtual\"\n";
    CHECK(Load(folder.path, text).plan);
    for (const auto* line : {
             "framse = 1\n", "frames = -1\n", "frames = \"many\"\n", "network = 1\n", "nand = \"\"\n", "mode =\n",
             "[observe]\nhash = true\n", "[observe]\nevery = -1\n", "[observe]\ndump = [-1]\n", "[observe]\ntrace = [5]\n",
             "[observe]\ntrace = [5, 4]\n", "[observe]\nwatch_every = 0\n", "[observe]\nwatch = 1\n",
             "[observe]\nwatch = [{ name = \"a\" }]\n", "[observe]\nwatch = [{ name = \"a\", path = [] }]\n",
             "[observe]\nwatch = [{ name = \"a\\tb\", path = [1] }]\n",
             "[observe]\nwatch = [{ name = \"a\", path = [0x100000000] }]\n",
             "[observe]\nwatch = [{ name = \"a\", path = [1], size = 3 }]\n"}) {
        const auto session = Load(folder.path, text + line);
        CHECK(!session.plan && !session.error.empty());
    }
    CHECK(!Load(folder.path, "recording = \"run\"\nwork = \"work\"\nclock = \"virtual\"\n").plan);
    CHECK(!Load(folder.path, "mode = \"record\"\nwork = \"work\"\nclock = \"virtual\"\n").plan);
    CHECK(!Load(folder.path, "mode = \"record\"\nrecording = \"run\"\nclock = \"virtual\"\n").plan);
    CHECK(!Load(folder.path, "mode = \"record\"\nrecording = \"run\"\nwork = \"work\"\nclock = \"fast\"\n").plan);
    CHECK(!LoadSession(folder.path / "missing.toml").plan);
    CHECK(!LoadSession("session.toml").plan);
}

void TestInputs() {
    const Folder folder;
    const auto path = folder.path / "inputs.bin";
    Inputs first{}, second{};
    for (size_t slot = 0; slot < first.size(); ++slot) {
        first[slot].fill(static_cast<uint8_t>(slot + 1));
        second[slot].fill(static_cast<uint8_t>(0xF0 + slot));
    }
    {
        InputWriter writer(path);
        writer.Add(first);
        writer.Add(second);
        // every frame is on disk before the next one.
        CHECK(fs::file_size(path) == kInputMagic.size() + 2 * sizeof(Inputs));
    }
    {
        InputReader reader(path);
        CHECK(reader.Next() == first && reader.Next() == second);
        CHECK(!reader.Next() && !reader.Next());
    }
    fs::resize_file(path, fs::file_size(path) - 1);
    {
        InputReader reader(path);
        CHECK(reader.Next() == first);
        CHECK(!Refusal([&] { reader.Next(); }).empty());
    }
    File(path, "wb").Write("WCINPUT2");
    CHECK(!Refusal([&] { InputReader{path}; }).empty());
    CHECK(!Refusal([&] { InputReader{folder.path / "missing.bin"}; }).empty());
}

void TestState() {
    const Folder folder;
    const auto path = folder.path / "state.bin";
    const std::vector<uint32_t> chunks{0x80000000u, 0x90000000u};
    StateRow row{.frame = 1, .ticks = 2, .switches = 3, .draws = 4, .audio = 5, .save = 6, .switchCount = 7,
                 .drawCount = 8, .memory = {9, 10}};
    {
        StateWriter writer(path, chunks);
        writer.Add(row);
        row.frame = 11;
        writer.Add(row);
    }
    const auto bytes = Contents(path);
    const auto at = [&](size_t offset, auto value) {
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    };
    constexpr size_t kHeader = 8 + 4 * sizeof(uint32_t), kRow = 6 * 8 + 2 * 4 + 2 * 8;
    CHECK(bytes.size() == kHeader + 2 * kRow && bytes.starts_with(kStateMagic));
    CHECK(at(8, uint32_t{}) == kRow && at(12, uint32_t{}) == 2);
    CHECK(at(16, uint32_t{}) == chunks[0] && at(20, uint32_t{}) == chunks[1]);
    for (size_t i = 0; i < 6; ++i) CHECK(at(kHeader + i * 8, uint64_t{}) == i + 1);
    CHECK(at(kHeader + 48, uint32_t{}) == 7 && at(kHeader + 52, uint32_t{}) == 8);
    CHECK(at(kHeader + 56, uint64_t{}) == 9 && at(kHeader + 64, uint64_t{}) == 10);
    CHECK(at(kHeader + kRow, uint64_t{}) == 11);
}

void TestWatches() {
    const std::map<uint32_t, uint64_t> memory{{0x80001000u, 0x80002000u}, {0x80002010u, 0x80003000u}, {0x80002FFCu, 0xABu}};
    const auto read = [&](uint32_t address, unsigned) -> std::optional<uint64_t> {
        const auto found = memory.find(address);
        return found == memory.end() ? std::nullopt : std::optional(found->second);
    };
    const std::vector<Watch> watches{
        {"lap", {0x80001000u, 0x10u, 0xFFFFFFFCu}, 1}, {"base", {0x80001000u}, 4}, {"lost", {0x80005000u, 4u}, 4}};
    CHECK(WatchHeader(watches) == "frame\tdraws\tlap\tbase\tlost\n");
    CHECK(WatchRow(60, 1234, watches, read) == "60\t1234\tab\t80002000\t-\n");
}

void TestResult() {
    Result result;
    CHECK(ResultJson(result) ==
          "{\"status\":\"running\",\"reason\":\"\",\"mode\":\"play\",\"clock\":\"player\",\"frames\":0,"
          "\"request_differences\":0,\"first_request_difference\":null}\n");
    result = {"failed", "a \"bad\"\npath\\", true, true, 12, 3, 7};
    CHECK(ResultJson(result) ==
          "{\"status\":\"failed\",\"reason\":\"a \\\"bad\\\" path\\\\\",\"mode\":\"record\",\"clock\":\"virtual\",\"frames\":12,"
          "\"request_differences\":3,\"first_request_difference\":7}\n");
}

void TestProbe() {
    using Netplay::Probe::Window;
    std::array<float, 12> matrix{}, nudged{};
    matrix[0] = 1.f;
    nudged[0] = std::nextafter(1.f, 2.f);
    const auto hash = [](bool exact, const std::array<float, 12>& value, uint32_t list) {
        Window window;
        window.exact = exact;
        window.List(list, 32);
        window.Position(value);
        return window.hash;
    };
    // netplay only compares what every architecture agrees on, a replay compares every bit.
    CHECK(hash(false, matrix, 1) == hash(false, nudged, 2));
    CHECK(hash(true, matrix, 1) == hash(true, matrix, 1));
    CHECK(hash(true, matrix, 1) != hash(true, nudged, 1) && hash(true, matrix, 1) != hash(true, matrix, 2));
    Window window;
    window.Draw(0x900004);
    window.Add(1);
    CHECK(window.draws == 1);
}

void TestEnding() {
    CHECK(Ending(End::Window, "", 5) == 5);
    ending = [](End end, const char*) { return end == End::Error ? 1 : 0; };
    CHECK(Ending(End::Error, "", 5) == 1 && Ending(End::Game, "", 5) == 0);
    ending = nullptr;
}

} // namespace

int main() {
    TestRecordSession();
    TestNetworkRecording();
    TestPlaySession();
    TestContent();
    TestSaveFolder();
    TestBadSessions();
    TestInputs();
    TestState();
    TestWatches();
    TestResult();
    TestProbe();
    TestEnding();
}
