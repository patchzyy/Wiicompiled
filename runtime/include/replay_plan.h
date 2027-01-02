#pragma once

#include "replay_config.h"

#include <toml.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Replay {

struct Watch {
    std::string name;
    std::vector<uint32_t> path;
    unsigned size = 4;
};

// settings the guest can see. playback uses the recorded ones.
struct Settings {
    bool extraMemory = false;
    bool widescreen = true;
    bool sensorBarAbove = false;
    bool rumble = true;
    int32_t irSensitivity = 3;
    int32_t speakerVolume = 0x59;
};

struct Recording {
    std::string game;
    bool virtualClock = false;
    bool network = false;
    Settings settings;
    // the exact mod and overlay files it was made with. empty without any.
    std::string mod, overlays;
};

struct Plan {
    bool recording = false;
    bool virtualClock = false;
    bool network = false;
    std::filesystem::path folder, work;
    std::filesystem::path nand, save, inputs;
    uint64_t frames = 0;
    uint64_t stateEvery = 0;
    uint64_t watchEvery = 1;
    std::vector<uint64_t> dumps;
    std::optional<std::pair<uint64_t, uint64_t>> trace;
    std::vector<Watch> watches;
    // what was recorded, when playing.
    std::optional<Recording> source;
};

namespace PlanDetail {

inline void Check(bool condition, const std::string& message) {
    if (!condition) throw std::invalid_argument(message);
}

inline void CheckKeys(const toml::value& table, std::initializer_list<std::string_view> known) {
    Check(table.is_table(), "expected a table");
    for (const auto& [key, value] : table.as_table())
        Check(std::find(known.begin(), known.end(), key) != known.end(), "unknown key '" + key + "'");
}

template <typename T>
std::optional<T> Find(const toml::value& table, const char* key) {
    if (!table.contains(key)) return std::nullopt;
    try {
        return toml::find<T>(table, key);
    } catch (const std::exception&) {
        throw std::invalid_argument(std::string("'") + key + "' has the wrong type");
    }
}

template <typename T>
T Need(const toml::value& table, const char* key) {
    auto value = Find<T>(table, key);
    Check(value.has_value(), std::string("'") + key + "' is missing");
    return *value;
}

inline uint64_t Frames(int64_t value, const char* key) {
    Check(value >= 0, std::string("'") + key + "' is negative");
    return static_cast<uint64_t>(value);
}

inline bool IsVirtual(const toml::value& table) {
    const auto clock = Need<std::string>(table, "clock");
    Check(clock == "virtual" || clock == "player", "'clock' must be virtual or player");
    return clock == "virtual";
}

inline toml::value ReadFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    Check(static_cast<bool>(input), "could not open " + path.filename().string());
    try {
        return toml::parse(input, path.filename().string());
    } catch (const std::exception& error) {
        throw std::invalid_argument(error.what());
    }
}

inline Watch ReadWatch(const toml::value& entry) {
    CheckKeys(entry, {"name", "path", "size"});
    Watch watch;
    watch.name = Need<std::string>(entry, "name");
    Check(!watch.name.empty() && watch.name.find_first_of("\t\r\n") == std::string::npos, "a watch needs a plain name");
    for (const auto value : Need<std::vector<int64_t>>(entry, "path")) {
        Check(value >= INT32_MIN && value <= UINT32_MAX, "a watch path does not fit in 32 bits");
        watch.path.push_back(static_cast<uint32_t>(value));
    }
    Check(!watch.path.empty(), "a watch needs a path");
    const auto size = Find<int64_t>(entry, "size").value_or(4);
    Check(size == 1 || size == 2 || size == 4 || size == 8, "a watch reads 1, 2, 4 or 8 bytes");
    watch.size = static_cast<unsigned>(size);
    return watch;
}

inline void ReadObserve(const toml::value& table, Plan& plan) {
    CheckKeys(table, {"every", "dump", "trace", "watch_every", "watch"});
    plan.stateEvery = Frames(Find<int64_t>(table, "every").value_or(0), "every");
    Check(!plan.stateEvery || plan.virtualClock, "'every' needs the virtual clock");
    for (const auto frame : Find<std::vector<int64_t>>(table, "dump").value_or(std::vector<int64_t>{}))
        plan.dumps.push_back(Frames(frame, "dump"));
    if (const auto range = Find<std::vector<int64_t>>(table, "trace")) {
        Check(range->size() == 2 && (*range)[0] <= (*range)[1], "'trace' needs a first and a last frame");
        plan.trace = {Frames((*range)[0], "trace"), Frames((*range)[1], "trace")};
    }
    plan.watchEvery = Frames(Find<int64_t>(table, "watch_every").value_or(1), "watch_every");
    Check(plan.watchEvery != 0, "'watch_every' must be at least 1");
    if (!table.contains("watch")) return;
    Check(table.at("watch").is_array(), "'watch' has the wrong type");
    for (const auto& entry : table.at("watch").as_array()) plan.watches.push_back(ReadWatch(entry));
}

} // namespace PlanDetail

inline Recording ReadRecording(const toml::value& document) {
    using namespace PlanDetail;
    CheckKeys(document, {"game", "mod", "overlays", "clock", "network", "settings"});
    Recording recording;
    recording.game = Need<std::string>(document, "game");
    recording.mod = Need<std::string>(document, "mod");
    recording.overlays = Need<std::string>(document, "overlays");
    recording.virtualClock = IsVirtual(document);
    recording.network = Need<bool>(document, "network");
    Check(document.contains("settings"), "'settings' is missing");
    const auto& table = document.at("settings");
    CheckKeys(table, {"extra_memory", "widescreen", "sensor_bar_above", "rumble", "ir_sensitivity", "speaker_volume"});
    auto& settings = recording.settings;
    settings.extraMemory = Need<bool>(table, "extra_memory");
    settings.widescreen = Need<bool>(table, "widescreen");
    settings.sensorBarAbove = Need<bool>(table, "sensor_bar_above");
    settings.rumble = Need<bool>(table, "rumble");
    settings.irSensitivity = Need<int32_t>(table, "ir_sensitivity");
    settings.speakerVolume = Need<int32_t>(table, "speaker_volume");
    return recording;
}

inline std::string WriteRecording(const Recording& recording) {
    const auto& settings = recording.settings;
    const auto flag = [](bool value) { return value ? "true" : "false"; };
    std::string text;
    text += "game = \"" + recording.game + "\"\n";
    text += "mod = \"" + recording.mod + "\"\n";
    text += "overlays = \"" + recording.overlays + "\"\n";
    text += std::string("clock = \"") + (recording.virtualClock ? "virtual" : "player") + "\"\n";
    text += std::string("network = ") + flag(recording.network) + "\n\n[settings]\n";
    text += std::string("extra_memory = ") + flag(settings.extraMemory) + "\n";
    text += std::string("widescreen = ") + flag(settings.widescreen) + "\n";
    text += std::string("sensor_bar_above = ") + flag(settings.sensorBarAbove) + "\n";
    text += std::string("rumble = ") + flag(settings.rumble) + "\n";
    text += "ir_sensitivity = " + std::to_string(settings.irSensitivity) + "\n";
    text += "speaker_volume = " + std::to_string(settings.speakerVolume) + "\n";
    return text;
}

// the same inputs mean nothing to another mod or with other files.
inline void CheckContent(const Recording& source, std::string_view mod, std::string_view overlays) {
    PlanDetail::Check(source.mod == mod, "This recording was made with another version of the mod, or without it.");
    PlanDetail::Check(source.overlays == overlays, "This recording was made with other overlay folders.");
}

// relative paths start at the session file. throws with a reason the developer can act on.
inline Plan ReadPlan(const toml::value& document, const std::filesystem::path& base) {
    using namespace PlanDetail;
    CheckKeys(document, {"mode", "recording", "work", "clock", "frames", "network", "nand", "save", "inputs", "observe"});
    const auto path = [&](const char* key) -> std::filesystem::path {
        const auto value = Find<std::string>(document, key);
        if (!value) return {};
        Check(!value->empty(), std::string("'") + key + "' is empty");
        return (base / std::filesystem::path(std::u8string(value->begin(), value->end()))).lexically_normal();
    };
    Plan plan;
    const auto mode = Need<std::string>(document, "mode");
    Check(mode == "record" || mode == "play", "'mode' must be record or play");
    plan.recording = mode == "record";
    plan.virtualClock = IsVirtual(document);
    plan.folder = path("recording");
    plan.work = path("work");
    Check(!plan.folder.empty(), "'recording' is missing");
    Check(!plan.work.empty(), "'work' is missing");
    plan.frames = Frames(Find<int64_t>(document, "frames").value_or(0), "frames");
    if (plan.recording) {
        plan.network = Find<bool>(document, "network").value_or(false);
        plan.nand = path("nand");
        plan.save = path("save");
        plan.inputs = path("inputs");
        // other people can be on the other side.
        Check(!plan.network || plan.inputs.empty(), "a network recording is played by hand, without 'inputs'");
        Check(!plan.network || !plan.nand.empty(), "a network recording needs a prepared 'nand'");
    } else {
        for (const auto* key : {"network", "nand", "save", "inputs"})
            Check(!document.contains(key), std::string("'") + key + "' only belongs to a new recording");
        plan.nand = plan.folder / "nand";
        if (std::filesystem::is_directory(plan.folder / "save")) plan.save = plan.folder / "save";
        plan.inputs = plan.folder / "inputs.bin";
        plan.source = ReadRecording(ReadFile(plan.folder / "recording.toml"));
        plan.network = plan.source->network;
    }
    if (document.contains("observe")) ReadObserve(document.at("observe"), plan);
    return plan;
}

// where a mod's own save folder goes, spelled the same for every way to write the work folder.
inline std::filesystem::path SaveFolder(const Plan& plan) {
    return std::filesystem::weakly_canonical(plan.work) / "save";
}

struct Session {
    std::optional<Plan> plan;
    std::string error;
};

inline Session LoadSession(const std::filesystem::path& file) {
    Session session;
    try {
        PlanDetail::Check(file.is_absolute(), "WIICOMPILED_REPLAY must be an absolute path");
        session.plan = ReadPlan(PlanDetail::ReadFile(file), file.parent_path());
    } catch (const std::exception& error) {
        session.error = std::string("Invalid replay session: ") + error.what();
    }
    return session;
}

inline const Session& CurrentSession() {
    static const Session session = RuntimeConfigFile::ReplayRequested()
        ? LoadSession(*RuntimeConfigFile::ReplaySessionFile()) : Session{};
    return session;
}

// null outside a replay, and when its session file is broken.
inline const Plan* CurrentPlan() {
    const auto& session = CurrentSession();
    return session.plan ? &*session.plan : nullptr;
}

} // namespace Replay
