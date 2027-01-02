// Loads the resolved mod and the overlay folders. See riivolution.h.

#include "hle/storage/riivolution.h"

#include "build_record.h"
#include "game_data.h"
#include "nand_path.h"
#include "netplay_config.h"
#include "pack_files.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <cryptopp/sha.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace RuntimeRiivolution {
namespace {

using RuntimeConfigFile::PathFromUtf8;
using RuntimeConfigFile::PathToUtf8;

struct State {
    std::shared_ptr<PackFiles> pack;
    std::vector<fs::path> overlayRoots;
    std::optional<SaveRedirect> saveRedirect;
};

std::string ReadDescription(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("The description of the mod is missing. Build this game again.");
    return std::string(std::istreambuf_iterator<char>(input), {});
}

// the launcher hands over the hash as well, so the players' agreement and this file can't differ.
std::string ReadSessionDescription(const RuntimeConfigFile::NetplayMod& session) {
    const auto text = ReadDescription(session.path);
    ModDescription::Digest digest;
    CryptoPP::SHA256().CalculateDigest(digest.data(), reinterpret_cast<const uint8_t*>(text.data()), text.size());
    if (ModDescription::ParseDigest(session.sha256) != digest)
        throw std::runtime_error("The mod description of this netplay session was changed. Start a new session.");
    return text;
}

// a pack is resolved for one disc. its filters and file table mean nothing on another one.
void CheckGame(const ModDescription::Description& mod) {
    std::array<char, 8> header{};
    std::ifstream boot(RuntimeConfigFile::ResolvedDvdRoot() / "sys" / "boot.bin", std::ios::binary);
    if (!boot.read(header.data(), header.size()))
        throw std::runtime_error("The game files can't be read. Repair this game in the launcher.");
    if (mod.gameId != std::string_view(header.data(), 6) ||
        mod.disc != static_cast<uint8_t>(header[6]) || mod.revision != static_cast<uint8_t>(header[7])) {
        throw std::runtime_error(mod.name + " was prepared for another version of this game. Build it again.");
    }
}

std::shared_ptr<PackFiles> LoadPack() {
    const bool netplay = RuntimeConfigFile::NetplayRequested();
    const auto& session = RuntimeConfigFile::SessionMod();
    if (netplay && !session) throw std::runtime_error("This netplay session was started without a mod.");

    const auto directory = RuntimeConfigFile::ExecutableDirectory();
    if (!directory) throw std::runtime_error("The folder of this game is unknown.");
    const auto inputs = *directory / "inputs";
    const auto text = netplay ? ReadSessionDescription(*session) : ReadDescription(inputs / "pack.json");
    const auto snapshot = RuntimeConfigFile::ModSnapshotRequested() ? inputs / "files" : fs::path{};

    auto pack = std::make_shared<PackFiles>(ModDescription::Parse(text), netplay, snapshot);
    const auto& mod = pack->Mod();
    if (mod.code != RuntimeBuild::Current().modCode)
        throw std::runtime_error("This game was built with another version or other options of " + mod.name +
                                 ". Build it again.");
    CheckGame(mod);
    pack->CheckCodeFiles();
    RT_LOG(RT_TAG_RIIVOLUTION) << mod.name << ": " << mod.discFiles.size() << " disc file(s) from " << mod.root
                               << (snapshot.empty() ? "" : ", code from this build's own copies") << std::endl;
    return pack;
}

std::vector<fs::path> LoadOverlayRoots() {
    std::vector<fs::path> roots;
    for (const auto& configured : RuntimeConfigFile::OverlayRoots()) {
        const auto root = RuntimeNandPath::ResolveConfiguredPath(configured);
        std::error_code ec;
        if (!fs::is_directory(root, ec)) {
            RT_LOG(RT_TAG_RIIVOLUTION) << "skipped overlay root " << PathToUtf8(root)
                                       << ": not a reachable directory" << std::endl;
            continue;
        }
        // patches have to be in the translated code. leaving them out would start half a mod.
        if (fs::is_directory(root / "riivolution", ec))
            throw std::runtime_error("The overlay folder " + PathToUtf8(root) +
                                     " is a Riivolution pack. Add it to this game in the launcher instead.");
        const bool known = std::any_of(roots.begin(), roots.end(),
                                       [&](const fs::path& other) { return fs::equivalent(root, other, ec); });
        if (known) continue;
        RT_LOG(RT_TAG_RIIVOLUTION) << "overlay root: " << PathToUtf8(root) << std::endl;
        roots.push_back(root);
    }
    return roots;
}

State Load() {
    State state;
    // a mod that only replaces files leaves nothing in the executable
    if (HasModData() || !RuntimeBuild::Current().modCode.empty()) {
        state.pack = LoadPack();
    } else if (RuntimeConfigFile::NetplayRequested() && RuntimeConfigFile::SessionMod()) {
        throw std::runtime_error("This netplay session needs a build with the mod.");
    }
    if (RuntimeConfigFile::NetplayRequested()) return state;

    state.overlayRoots = LoadOverlayRoots();
    if (state.pack && state.pack->Mod().save) {
        const auto& mod = state.pack->Mod();
        const auto* replay = Replay::CurrentPlan();
        state.saveRedirect = {replay ? Replay::SaveFolder(*replay) : PathFromUtf8(mod.root) / PathFromUtf8(mod.save->path),
                              mod.save->clone};
        RT_LOG(RT_TAG_RIIVOLUTION) << "savegame redirect: " << PathToUtf8(state.saveRedirect->hostDirectory)
                                   << (mod.save->clone ? " (clone)" : "") << std::endl;
    }
    return state;
}

const State& Loaded() {
    static const State state = Load();
    return state;
}

} // namespace

void Initialize() { (void)Loaded(); }
const std::shared_ptr<PackFiles>& Pack() { return Loaded().pack; }
std::string ModId() {
    const auto& pack = Pack();
    return pack ? pack->Mod().code + "-" + pack->Mod().content : std::string{};
}
const std::vector<fs::path>& OverlayRoots() { return Loaded().overlayRoots; }
const std::optional<SaveRedirect>& GetSaveRedirect() { return Loaded().saveRedirect; }

} // namespace RuntimeRiivolution
