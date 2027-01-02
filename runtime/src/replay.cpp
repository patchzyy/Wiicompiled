#include "replay.h"

#include "aurora_events.h"
#include "game_info.h"
#include "hle/net/network_replay.h"
#include "memory.h"
#include "nand_path.h"
#include "netplay_clock.h"
#include "netplay_input.h"
#include "netplay_probe.h"
#include "netplay_session.h"
#include "ppc_runtime.h"
#include "replay_files.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <xxhash.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <memory>
#include <span>
#include <system_error>
#include <utility>

namespace Replay {
namespace {

namespace fs = std::filesystem;

constexpr unsigned kNoLocalPlayer = 4;

struct Region {
    uint32_t address;
    uint32_t size;
};
// the second one only holds code that mods add.
constexpr std::array<Region, 3> kRegions{{
    {Memory::kMem1CachedBase, static_cast<uint32_t>(Memory::kMem1Size)},
    {0x81800000u, 0x200000u},
    {Memory::kMem2CachedBase, static_cast<uint32_t>(Memory::kMem2Size)},
}};

uint64_t Hash(uint64_t previous, const void* data, size_t size) {
    return XXH3_64bits_withSeed(data, size, previous);
}

struct Registers {
    uint32_t from, to;
    uint32_t gpr[32];
    uint32_t cr, lr, ctr, xer, fpscr, unused;
    uint64_t fpr[32];
    uint32_t gqr[8];
};
static_assert(std::has_unique_object_representations_v<Registers>);

Registers Copy(uint32_t from, uint32_t to, const CpuContext& cpu) {
    Registers out{.from = from, .to = to, .cr = cpu.cr, .lr = cpu.lr, .ctr = cpu.ctr, .xer = cpu.xer, .fpscr = cpu.fpscr};
    std::copy(std::begin(cpu.gpr), std::end(cpu.gpr), out.gpr);
    std::transform(std::begin(cpu.fpr), std::end(cpu.fpr), out.fpr, [](const PPC_FPR& value) { return value.raw; });
    std::copy(std::begin(cpu.gqr), std::end(cpu.gqr), out.gqr);
    return out;
}

// reads behind the page traps, so looking never changes what the guest sees.
std::optional<uint64_t> ReadGuest(uint32_t address, unsigned size) {
    if (!Memory::Contains(address, size)) return std::nullopt;
    const auto* bytes = Memory::GetPointer(address, size);
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) value = value << 8 | bytes[i];
    return value;
}

// the names and bytes of every file the game can see in there.
std::string OverlayId(const std::vector<fs::path>& roots) {
    if (roots.empty()) return {};
    uint64_t hash = 0;
    std::vector<uint8_t> buffer(kChunkSize);
    for (const auto& root : roots) {
        std::vector<std::pair<std::u8string, fs::path>> files;
        for (const auto& entry : fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied))
            if (entry.is_regular_file())
                files.emplace_back(entry.path().lexically_relative(root).generic_u8string(), entry.path());
        std::sort(files.begin(), files.end());
        const uint64_t count = files.size();
        hash = Hash(hash, &count, sizeof(count));
        for (const auto& [name, path] : files) {
            hash = Hash(hash, name.data(), name.size());
            File file(path, "rb");
            uint64_t size = 0;
            while (const auto read = file.Read(buffer.data(), buffer.size())) {
                hash = Hash(hash, buffer.data(), read);
                size += read;
            }
            hash = Hash(hash, &size, sizeof(size));
        }
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016" PRIx64, hash);
    return text;
}

class Run;
Run* current = nullptr;

class Run final : public Observer {
public:
    explicit Run(Plan plan) : plan(std::move(plan)) {
        result.recording = this->plan.recording;
        result.virtualClock = this->plan.virtualClock;
    }

    bool Unthrottled() const { return !plan.inputs.empty(); }

    void Begin(const fs::path& nand, const std::string& mod, const std::vector<fs::path>& overlayRoots) {
        work = nand.parent_path();
        const auto overlays = OverlayId(overlayRoots);
        if (plan.source) CheckContent(*plan.source, mod, overlays);
        if (plan.recording) StartRecording(nand, mod, overlays);
        if (!plan.save.empty() && !RuntimeNandPath::CopyWritable(plan.save, SaveFolder(plan)))
            throw std::runtime_error("could not copy the starting save folder");
        if (!plan.inputs.empty()) reader.emplace(plan.inputs);
        if (plan.network) {
            if (plan.recording) NetworkReplay::Record(plan.folder / "network.bin");
            else NetworkReplay::Play(plan.folder / "network.bin", plan.virtualClock && plan.source->virtualClock);
        }
        if (!plan.watches.empty()) {
            watches = File(work / "watch.tsv", "wb");
            watches.Write(WatchHeader(plan.watches));
        }
        if (plan.trace) {
            threads = File(work / "threads.tsv", "wb");
            threads.Write(TraceHeader());
        }
        WriteResult();

        draws.exact = plan.stateEvery != 0;
        if (plan.stateEvery || !plan.watches.empty()) Netplay::Probe::current = &draws;
        if (plan.stateEvery || plan.trace) observer = this;
        ending = [](End end, const char* reason) { return current->Close(end, reason); };
    }

    void Synchronize() {
        if (Netplay::invalidFrame.load(std::memory_order_relaxed)) Finish("failed", "a picture could not be read back");
        const auto now = Replay::Frame();
        if (plan.frames && now == plan.frames) Complete(now, "played every requested frame");
        Inputs inputs{};
        if (reader) {
            const auto next = reader->Next();
            if (!next) Complete(now, "the inputs end here");
            inputs = *next;
        } else {
            const auto pads = Netplay::InputDetail::CaptureLocalPads();
            for (size_t slot = 0; slot < inputs.size(); ++slot)
                inputs[slot] = Netplay::InputDetail::Encode(pads[slot], Netplay::InputDetail::CaptureLocalRemote(slot));
        }
        Observe(now, false);
        if (writer) writer->Add(inputs);
        if (plan.network) NetworkReplay::Flush();
        if (plan.trace) threads.Flush();
        Netplay::ApplyInputs(inputs, kNoLocalPlayer, now);
        frame.store(now + 1, std::memory_order_relaxed);
    }

    [[noreturn]] void Finish(const char* status, const std::string& reason) {
        Settle(status, reason);
        ExitFromGameLoop(result.status == "finished" ? EXIT_SUCCESS : EXIT_FAILURE);
    }

    void RequestDiffers() noexcept {
        if (!result.requestDifferences++) result.firstRequestDifference = Replay::Frame();
    }

    void Switch(uint32_t from, uint32_t to, const CpuContext& cpu) override {
        const auto registers = Copy(from, to, cpu);
        switches = Hash(switches, &registers, sizeof(registers));
        ++switchCount;
        const auto now = Replay::Frame() ? Replay::Frame() - 1 : 0;
        if (plan.trace && now >= plan.trace->first && now <= plan.trace->second) Trace(now, registers);
    }

    // other threads mix audio and write saves on the normal clock, where there is no state to compare.
    void Audio(const void* samples, size_t bytes) override {
        if (plan.stateEvery) audio = Hash(audio, samples, bytes);
    }

    void SaveWrite(const fs::path& file, int64_t position, const void* data, size_t bytes) override {
        if (!plan.stateEvery) return;
        const auto name = file.lexically_relative(work).generic_u8string();
        save = Hash(save, name.data(), name.size());
        save = Hash(save, &position, sizeof(position));
        save = Hash(save, data, bytes);
    }

private:
    // what the last inputs did only shows now.
    [[noreturn]] void Complete(uint64_t now, const char* reason) {
        Observe(now, true);
        if (const auto missed = NetworkReplay::Missed(now)) Finish("diverged", *missed);
        Finish("finished", reason);
    }

    void StartRecording(const fs::path& nand, const std::string& mod, const std::string& overlays) {
        fs::create_directories(plan.folder);
        if (!fs::is_empty(plan.folder)) throw std::runtime_error("the recording folder is not empty");
        fs::copy(nand, plan.folder / "nand", fs::copy_options::recursive);
        if (!plan.save.empty()) fs::copy(plan.save, plan.folder / "save", fs::copy_options::recursive);
        Recording recording{kGame.id, plan.virtualClock, plan.network, {}, mod, overlays};
        auto& settings = recording.settings;
        settings.extraMemory = RuntimeConfigFile::ExtraMemory();
        settings.widescreen = RuntimeConfigFile::WidescreenEnabled(true);
        settings.sensorBarAbove = RuntimeConfigFile::WiiSensorBarAbove();
        settings.rumble = RuntimeConfigFile::WiiRumbleEnabled();
        settings.irSensitivity = RuntimeConfigFile::WiiIrSensitivity();
        settings.speakerVolume = RuntimeConfigFile::WiiSpeakerVolume();
        File(plan.folder / "recording.toml", "wb").Write(WriteRecording(recording));
        writer.emplace(plan.folder / "inputs.bin");
    }

    void Observe(uint64_t now, bool last) {
        if (plan.stateEvery && (last || now % plan.stateEvery == 0)) AddState(now);
        if (!plan.watches.empty() && now % plan.watchEvery == 0) {
            watches.Write(WatchRow(now, static_cast<uint32_t>(draws.draws - watchDraws), plan.watches, ReadGuest));
            watches.Flush();
            watchDraws = draws.draws;
        }
        if (std::find(plan.dumps.begin(), plan.dumps.end(), now) != plan.dumps.end()) Dump(now);
    }

    void AddState(uint64_t now) {
        if (!states) {
            for (const auto& region : kRegions) {
                if (!Memory::Contains(region.address, region.size)) continue;
                for (uint32_t offset = 0; offset < region.size; offset += kChunkSize) chunks.push_back(region.address + offset);
            }
            states.emplace(work / "state.bin", chunks);
            row.memory.resize(chunks.size());
        }
        row.frame = now;
        row.ticks = Netplay::Clock::Peek();
        row.switches = std::exchange(switches, 0);
        row.draws = draws.Finish();
        row.audio = std::exchange(audio, 0);
        row.save = std::exchange(save, 0);
        row.switchCount = std::exchange(switchCount, 0);
        row.drawCount = static_cast<uint32_t>(draws.draws - stateDraws);
        stateDraws = draws.draws;
        std::transform(chunks.begin(), chunks.end(), row.memory.begin(), [](uint32_t address) {
            return XXH3_64bits(Memory::GetPointer(address, kChunkSize), kChunkSize);
        });
        states->Add(row);
    }

    void Dump(uint64_t now) const {
        for (const auto& region : kRegions) {
            if (!Memory::Contains(region.address, region.size)) continue;
            char address[9];
            std::snprintf(address, sizeof(address), "%08x", region.address);
            File(work / ("memory-" + std::to_string(now) + "-" + address + ".bin"), "wb")
                .Write(Memory::GetPointer(region.address, region.size), region.size);
        }
    }

    static std::string TraceHeader() {
        std::string header = "frame\tticks\tfrom\tto\tcr\tlr\tctr\txer\tfpscr";
        for (int i = 0; i < 32; ++i) header += "\tr" + std::to_string(i);
        for (int i = 0; i < 32; ++i) header += "\tf" + std::to_string(i);
        for (int i = 0; i < 8; ++i) header += "\tgqr" + std::to_string(i);
        return header + '\n';
    }

    void Trace(uint64_t now, const Registers& registers) {
        std::string line = std::to_string(now) + '\t' + std::to_string(Netplay::Clock::Peek());
        const auto add = [&](uint64_t value) {
            char text[24];
            std::snprintf(text, sizeof(text), "\t%" PRIx64, value);
            line += text;
        };
        for (const auto value : {registers.from, registers.to, registers.cr, registers.lr, registers.ctr, registers.xer,
                                 registers.fpscr}) add(value);
        for (const auto value : registers.gpr) add(value);
        for (const auto value : registers.fpr) add(value);
        for (const auto value : registers.gqr) add(value);
        threads.Write(line + '\n');
    }

    int Close(End end, const char* reason) noexcept {
        // a recording can stop anywhere. a playback that is cut short proves nothing.
        const bool stopped = end == End::Window && plan.recording;
        const char* status = end == End::Game ? "ended_by_game" : stopped ? "finished" : "failed";
        Settle(status, reason);
        return end == End::Game || stopped ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    void Settle(const char* status, const std::string& reason) noexcept {
        ending = nullptr;
        observer = nullptr;
        result.status = status;
        result.reason = reason;
        RT_LOGF(RT_TAG_RUNTIME, "replay %s after %llu frames: %s\n", status,
                static_cast<unsigned long long>(Replay::Frame()), reason.c_str());
        try {
            if (plan.network) NetworkReplay::Flush();
            if (plan.trace) threads.Flush();
            WriteResult();
        } catch (const std::exception& error) {
            RT_LOGF(RT_TAG_RUNTIME, "could not write the replay result: %s\n", error.what());
        }
    }

    void WriteResult() {
        result.frames = Replay::Frame();
        if (!RuntimeHostFile::WriteAtomically(work / "result.json", ResultJson(result)))
            throw std::runtime_error("could not write result.json");
    }

    const Plan plan;
    fs::path work;
    Result result;
    std::optional<InputReader> reader;
    std::optional<InputWriter> writer;
    std::optional<StateWriter> states;
    File watches, threads;
    std::vector<uint32_t> chunks;
    StateRow row;
    Netplay::Probe::Window draws;
    uint64_t stateDraws = 0, watchDraws = 0;
    uint64_t switches = 0, audio = 0, save = 0;
    uint32_t switchCount = 0;
};

} // namespace

void Initialize() {
    const auto& session = CurrentSession();
    if (!session.plan) throw std::invalid_argument(session.error);
    const auto& plan = *session.plan;
    if (RuntimeConfigFile::NetplayRequested()) throw std::invalid_argument("A replay can't run inside a netplay session.");
    if (plan.source && plan.source->game != kGame.id)
        throw std::invalid_argument("This recording is from " + plan.source->game + ", not " + kGame.id + ".");
    for (const auto& path : {plan.nand, plan.save})
        if (!path.empty() && !fs::is_directory(path))
            throw std::invalid_argument("The replay folder " + RuntimeConfigFile::PathToUtf8(path) + " does not exist.");
    if (plan.recording && plan.network) {
        const auto configured = RuntimeConfigFile::NandRoot();
        if (const auto* problem = RuntimeNetplayNand::CaptureProblem(plan.nand, RuntimeNandPath::ManagedNandRootPath(),
                configured.empty() ? fs::path{} : RuntimeNandPath::ResolveConfiguredPath(configured)))
            throw std::invalid_argument(std::string("The NAND of this network recording can't be used: ") + problem + ".");
    }

    // lives until the process ends, which skips destructors.
    current = new Run(plan);
    if (plan.virtualClock) Netplay::Clock::Start();
    mode.store(plan.recording ? Mode::Record : Mode::Play, std::memory_order_relaxed);
}

void Begin(const fs::path& nand, const std::string& mod, const std::vector<fs::path>& overlays) {
    current->Begin(nand, mod, overlays);
}

bool Unthrottled() noexcept { return current->Unthrottled(); }

void Synchronize() {
    try {
        current->Synchronize();
    } catch (const std::exception& error) {
        current->Finish("failed", error.what());
    }
}

void Diverged(const std::string& reason) { current->Finish("diverged", reason); }

void RequestDiffers() noexcept { current->RequestDiffers(); }

std::optional<int64_t> UnixMilliseconds() {
    if (!Active()) return std::nullopt;
    constexpr int64_t kGuestEpoch = 946684800000;
    const auto ticks = Netplay::Clock::Enabled() ? Netplay::Clock::Peek() : PPC_ReadTimeBase();
    return kGuestEpoch + static_cast<int64_t>(ticks / Netplay::Clock::kMillisecond);
}

} // namespace Replay
