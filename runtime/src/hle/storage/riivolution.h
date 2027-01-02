// The mod of this build and the overlay folders from Config.toml. A Riivolution pack was resolved by
// the translator (pack.json, see hle/mod_description.h); the runtime only serves the result.

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class PackFiles;

namespace RuntimeRiivolution {

struct SaveRedirect {
    std::filesystem::path hostDirectory;
    bool clone = false;
};

// Checks the mod description, the files the translated code came from and the overlay folders.
// Throws a std::runtime_error for the player. Runs before the game starts.
void Initialize();

// null for a game without a mod
const std::shared_ptr<PackFiles>& Pack();

// names the mod, its options and its exact files. empty without one
std::string ModId();

// folders that look like the disc, highest priority first. they outrank the mod.
const std::vector<std::filesystem::path>& OverlayRoots();

// where the game's /title/<id>/data goes instead of the NAND. never set in a room: those saves
// belong to the session.
const std::optional<SaveRedirect>& GetSaveRedirect();

} // namespace RuntimeRiivolution
