#include "pack_files.h"

#include <cryptopp/sha.h>

#include <algorithm>
#include <fstream>

namespace fs = std::filesystem;

namespace PackFileDetail {

static fs::path FromUtf8(std::string_view text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

static ModDescription::Digest Hash(const std::vector<uint8_t>& bytes) {
    ModDescription::Digest digest;
    CryptoPP::SHA256().CalculateDigest(digest.data(), bytes.data(), bytes.size());
    return digest;
}

static std::optional<ModDescription::Digest> HashFile(const fs::path& path, std::vector<char>& buffer) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return std::nullopt;
    CryptoPP::SHA256 hash;
    while (input.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || input.gcount() > 0) {
        hash.Update(reinterpret_cast<const uint8_t*>(buffer.data()), static_cast<size_t>(input.gcount()));
    }
    if (input.bad()) return std::nullopt;
    ModDescription::Digest digest;
    hash.Final(digest.data());
    return digest;
}

} // namespace PackFileDetail

using PackFileDetail::FromUtf8;

PackFiles::PackFiles(ModDescription::Description description, bool verifyReads, fs::path snapshotRoot)
    : mod(std::move(description)), root(FromUtf8(mod.root)), snapshot(std::move(snapshotRoot)), verify(verifyReads) {
    if (!root.is_absolute() || (!snapshot.empty() && !snapshot.is_absolute()))
        throw std::runtime_error("The mod description has no usable folder.");
}

fs::path PackFiles::HostPath(uint32_t file) const {
    const auto& entry = mod.files.at(file);
    return (entry.code && !snapshot.empty() ? snapshot : root) / FromUtf8(entry.path);
}

void PackFiles::CheckCodeFiles() const {
    const std::string advice = " Start the game from the launcher, which updates it.";
    const auto changed = [&](const ModDescription::File& file) {
        return std::runtime_error("'" + file.path + "' of " + mod.name + " was changed after this game was built." + advice);
    };
    std::vector<char> buffer(ModDescription::kBlockSize);
    for (uint32_t i = 0; i < mod.files.size(); ++i) {
        const auto& file = mod.files[i];
        if (!file.code || PackFileDetail::HashFile(HostPath(i), buffer) == file.sha256) continue;
        if (!snapshot.empty())
            throw std::runtime_error("The saved copy of '" + file.path + "' of " + mod.name +
                                     " is damaged. Build this game again.");
        throw changed(file);
    }
    if (!snapshot.empty()) {
        // the choices in the pack now belong to a newer build, and a room checks every block it reads
        if (verify) return;
        // the saved code only fits the files it was used with. most changes show in the size, before gigabytes are hashed
        for (uint32_t i = 0; i < mod.files.size(); ++i) {
            std::error_code ec;
            if (!mod.files[i].code && (fs::file_size(HostPath(i), ec) != mod.files[i].size || ec)) throw changed(mod.files[i]);
        }
        for (uint32_t i = 0; i < mod.files.size(); ++i) {
            if (!mod.files[i].code && PackFileDetail::HashFile(HostPath(i), buffer) != mod.files[i].sha256) throw changed(mod.files[i]);
        }
        return;
    }

    // choices that were remembered later would otherwise be left out without a word
    const std::string choices = "riivolution/config/" + mod.gameId.substr(0, 4) + ".xml";
    const bool known = std::any_of(mod.files.begin(), mod.files.end(), [&](const ModDescription::File& file) {
        return DvdFstContract::NormalizeLookupPath(file.path) == DvdFstContract::NormalizeLookupPath(choices);
    });
    std::error_code ec;
    if (!known && fs::exists(root / FromUtf8(choices), ec))
        throw std::runtime_error("The options of " + mod.name + " were changed after this game was built." + advice);
}

std::optional<uint32_t> PackFiles::WholeFile(const ModDescription::DiscFile& file) const {
    if (verify || file.parts.size() != 1) return std::nullopt;
    const auto& part = file.parts.front();
    if (part.from != ModDescription::Part::From::Pack || part.offset != 0 || part.size != mod.files[part.file].size)
        return std::nullopt;
    return part.file;
}

const PackFiles::Block& PackFiles::VerifiedBlock(uint32_t index, uint32_t block) {
    const auto kept = std::find_if(blocks.begin(), blocks.end(),
                                   [&](const Block& item) { return item.file == index && item.index == block; });
    if (kept != blocks.end()) {
        blocks.splice(blocks.begin(), blocks, kept);
        return blocks.front();
    }

    const auto& file = mod.files.at(index);
    const uint64_t start = uint64_t{block} * ModDescription::kBlockSize;
    const auto size = static_cast<uint32_t>(std::min<uint64_t>(ModDescription::kBlockSize, file.size - start));
    std::vector<uint8_t> bytes;
    DvdReadContract::HostReadFailure failure;
    // the bytes that were hashed are the ones that are handed out, the file is not opened again for them
    if (!DvdReadContract::ReadExact(HostPath(index), start, size, bytes, failure) ||
        PackFileDetail::Hash(bytes) != file.blocks.at(block))
        throw ChangedPackFile("'" + file.path + "' of " + mod.name + " was changed or removed after you joined the room.");

    blocks.push_front({index, block, std::move(bytes)});
    if (blocks.size() > kKeptBlocks) blocks.pop_back();
    return blocks.front();
}

bool PackFiles::Read(uint32_t index, uint32_t offset, uint32_t length, std::vector<uint8_t>& bytes,
                     DvdReadContract::HostReadFailure& failure) {
    failure = DvdReadContract::HostReadFailure::None;
    if (length == 0) {
        bytes.clear();
        return true;
    }
    if (!verify) return DvdReadContract::ReadExact(HostPath(index), offset, length, bytes, failure);

    const uint32_t size = mod.files.at(index).size;
    if (offset > size || length > size - offset) {
        failure = DvdReadContract::HostReadFailure::BadOffset;
        return false;
    }
    std::vector<uint8_t> staged(length);
    std::lock_guard lock(mutex);
    for (uint32_t done = 0; done < length;) {
        const uint32_t at = offset + done;
        const uint32_t inBlock = at % ModDescription::kBlockSize;
        const auto& block = VerifiedBlock(index, at / ModDescription::kBlockSize);
        const uint32_t count = std::min(length - done, static_cast<uint32_t>(block.bytes.size()) - inBlock);
        std::copy_n(block.bytes.data() + inBlock, count, staged.data() + done);
        done += count;
    }
    bytes = std::move(staged);
    return true;
}
