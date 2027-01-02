// The files of the mod this build was made with, as its description lists them.

#pragma once

#include "hle/dvd_contract.h"
#include "hle/mod_description.h"

#include <filesystem>
#include <list>
#include <mutex>
#include <stdexcept>
#include <vector>

// a file is not what every player in the room agreed on. none of its bytes reached the game.
class ChangedPackFile : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class PackFiles {
public:
    // verify: every byte is compared with the description before a caller sees it
    // snapshot: where the build kept its own copies of the code files. empty reads them from the pack
    PackFiles(ModDescription::Description mod, bool verify, std::filesystem::path snapshot = {});

    const ModDescription::Description& Mod() const { return mod; }
    std::filesystem::path HostPath(uint32_t file) const;

    // throws when a file that decided how the game was translated has changed since. with a snapshot
    // the other files have to be the same as well, because newer ones belong to newer code
    void CheckCodeFiles() const;

    // the pack file a disc file is a plain copy of, if it is one. outside a room a player may swap
    // such a file for one of another size. in a room every file is read through Read.
    std::optional<uint32_t> WholeFile(const ModDescription::DiscFile& file) const;

    bool Read(uint32_t file, uint32_t offset, uint32_t length, std::vector<uint8_t>& bytes,
              DvdReadContract::HostReadFailure& failure);

private:
    struct Block {
        uint32_t file;
        uint32_t index;
        std::vector<uint8_t> bytes;
    };
    // games read in small steps, and a block has to be read and hashed whole
    static constexpr size_t kKeptBlocks = 16;

    const Block& VerifiedBlock(uint32_t file, uint32_t index);

    const ModDescription::Description mod;
    const std::filesystem::path root;
    const std::filesystem::path snapshot;
    const bool verify;
    std::mutex mutex;
    std::list<Block> blocks; // last used first
};
