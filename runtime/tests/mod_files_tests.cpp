#include "../src/hle/storage/pack_files.h"

#include "build_record.h"
#include "netplay_config.h"

#include <cryptopp/sha.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>

namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<uint8_t>;
using Failure = DvdReadContract::HostReadFailure;
constexpr uint32_t kBlock = ModDescription::kBlockSize;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename Error>
bool Throws(const std::function<void()>& action) {
    try {
        action();
    } catch (const Error&) {
        return true;
    }
    return false;
}

std::string Hash(const uint8_t* data, size_t size) {
    ModDescription::Digest digest;
    CryptoPP::SHA256().CalculateDigest(digest.data(), data, size);
    std::string text;
    for (const uint8_t byte : digest) {
        constexpr char digits[] = "0123456789abcdef";
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}

// differs in every block, so a block from the wrong place is noticed
Bytes Pattern(uint32_t size, uint32_t seed) {
    Bytes bytes(size);
    for (uint32_t i = 0; i < size; ++i) bytes[i] = static_cast<uint8_t>((i * 31) ^ (i >> 11) ^ (i >> 20) * 7 ^ seed);
    return bytes;
}

void Write(const fs::path& path, const Bytes& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    Require(output.good(), "could not write a test file");
}

std::string FileJson(const std::string& path, const Bytes& bytes, bool code) {
    std::string blocks;
    for (size_t at = 0; at < bytes.size(); at += kBlock) {
        if (at) blocks += ',';
        blocks += '"' + Hash(bytes.data() + at, std::min<size_t>(kBlock, bytes.size() - at)) + '"';
    }
    return R"({"path":")" + path + R"(","size":)" + std::to_string(bytes.size()) + R"(,"modified":0,"sha256":")" +
           Hash(bytes.data(), bytes.size()) + R"(","code":)" + (code ? "true" : "false") + R"(,"blocks":[)" + blocks + "]}";
}

std::string PackJson(const std::string& root, const std::string& files, const std::string& discFiles,
                     const std::string& save = "null") {
    return R"({"schema":1,"name":"Test Pack","gameId":"RTSP01","disc":0,"revision":1,"root":")" + root +
           R"(","code":"abc","content":"def","files":[)" + files + R"(],"discFiles":[)" + discFiles +
           R"(],"save":)" + save + "}";
}

void JsonReader() {
    const auto value = Json::Parse(" {\"a\": [1, -2, 1.5, true, null], \"b\": \"x\\n\\u00e9\\ud83d\\ude00\", \"c\": {}} ");
    Require(value.has_value(), "valid json was refused");
    const auto& list = *value->Find("a")->List();
    Require(list.size() == 5 && list[0].Integer() == 1u && !list[1].Integer() && !list[2].Integer() &&
            *list[3].Bool() && list[4].IsNull(), "json values were read wrong");
    Require(*value->Find("b")->Text() == "x\n\xc3\xa9\xf0\x9f\x98\x80", "json text was read wrong");
    Require(!value->Find("d") && !list[0].Find("a"), "a missing member was found");
    Require(Json::Parse("18446744073709551615")->Integer() == UINT64_MAX &&
            !Json::Parse("18446744073709551616")->Integer(), "large numbers must stay exact");

    for (const char* bad : {"", "{", "[1,]", "{\"a\":1,}", "{\"a\":1,\"a\":2}", "{a:1}", "[1] x", "01", "1.", "-", "tru",
                            "\"\\x\"", "\"\\ud800\"", "\"a\nb\"", "\"open", "[1 2]"}) {
        Require(!Json::Parse(bad), std::string("bad json was accepted: ") + bad);
    }
    Require(Json::Parse(std::string(20, '[') + std::string(20, ']')).has_value() &&
            !Json::Parse(std::string(5000, '[') + std::string(5000, ']')), "nesting must have a limit");
}

void BuildRecords() {
    const auto proven = BuildRecord::Parse(R"({"schema":1,"mod":{"code":"abc"},"unprovenKinds":[]})");
    Require(proven.proven && proven.modCode == "abc", "a proven build was refused");
    const auto base = BuildRecord::Parse(R"({"schema":1,"mod":null,"unprovenKinds":["fmadd"]})");
    Require(!base.proven && base.modCode.empty(), "an unproven build was accepted");
    Require(!BuildRecord::Parse(std::nullopt).proven, "a missing record proves nothing");
    for (const char* bad : {"", "{}", R"({"schema":1})", R"({"schema":2,"unprovenKinds":[]})",
                            R"({"schema":1,"unprovenKinds":null})", R"({"schema":1,"unprovenKinds":{}})",
                            R"({"schema":1,"unprovenKinds":[])"}) {
        Require(!BuildRecord::Parse(bad).proven, std::string("a damaged record was trusted: ") + bad);
    }
}

void SessionVariables() {
    using RuntimeConfigFile::ParseNetplayMod;
    const fs::path path = "pack.json";
    const fs::path empty;
    Require(!ParseNetplayMod(nullptr, nullptr) && !ParseNetplayMod(empty.c_str(), ""), "no mod was asked for");
    const auto both = ParseNetplayMod(path.c_str(), "00");
    Require(both && both->path == path && both->sha256 == "00", "the session's mod was lost");
    for (const auto& half : {ParseNetplayMod(path.c_str(), nullptr), ParseNetplayMod(nullptr, "00")}) {
        Require(half && half->path.empty(), "half a mod must not start as a game without one");
    }
    using RuntimeConfigFile::ParseModSnapshot;
    Require(ParseModSnapshot("1") && !ParseModSnapshot(nullptr) && !ParseModSnapshot("") && !ParseModSnapshot("0") &&
            !ParseModSnapshot("11"), "the saved code files are only for a start that asks for them");
}

void Descriptions() {
    for (const char* good : {"a", "a/b.szs", "..a/b..", "a b/.c"}) {
        Require(ModDescription::IsBelowRoot(good), std::string("a normal path was refused: ") + good);
    }
    for (const char* bad : {"", "/a", "a/", "a//b", ".", "..", "../a", "a/../b", "a/./b", "a\\b", "c:/a", "a:b"}) {
        Require(!ModDescription::IsBelowRoot(bad), std::string("an unsafe path was accepted: ") + bad);
    }
    Require(!ModDescription::IsBelowRoot(std::string_view("a\0b", 3)), "a path with a zero was accepted");
    Require(ModDescription::BlockCount(0) == 0 && ModDescription::BlockCount(1) == 1 &&
            ModDescription::BlockCount(kBlock) == 1 && ModDescription::BlockCount(kBlock + 1) == 2 &&
            ModDescription::BlockCount(UINT32_MAX) == 4096, "wrong number of blocks");
    Require(ModDescription::ParseDigest(std::string(64, 'a')) && !ModDescription::ParseDigest(std::string(63, 'a')) &&
            !ModDescription::ParseDigest(std::string(63, 'a') + "g") && !ModDescription::ParseDigest(std::string(64, '-')),
            "digests were read wrong");

    const auto bytes = Pattern(100, 1);
    const auto file = FileJson("a.bin", bytes, false);
    const auto disc = [](const std::string& size, const std::string& parts) {
        return R"({"path":"data/a.bin","size":)" + size + R"(,"parts":[)" + parts + "]}";
    };
    const auto mod = ModDescription::Parse(PackJson("C:/pack", file,
        disc("70", R"({"from":"disc","offset":5,"size":20},{"from":"zero","size":10},{"from":"pack","file":0,"offset":60,"size":40})"),
        R"({"path":"save/RTSP","clone":true})"));
    using From = ModDescription::Part::From;
    Require(mod.files.size() == 1 && mod.files[0].blocks.size() == 1 && mod.discFiles.size() == 1 &&
            mod.revision == 1 && mod.save && mod.save->clone && mod.save->path == "save/RTSP", "the description was read wrong");
    const auto& parts = mod.discFiles[0].parts;
    Require(parts.size() == 3 && parts[0].from == From::Disc && parts[0].offset == 5 && parts[1].from == From::Zero &&
            parts[2].from == From::Pack && parts[2].offset == 60, "the parts were read wrong");

    const auto refused = [&](const std::string& json, const char* what) {
        Require(Throws<std::runtime_error>([&] { (void)ModDescription::Parse(json); }), what);
    };
    refused("{", "damaged json");
    refused(PackJson("C:/pack", FileJson("../a.bin", bytes, false), ""), "a file outside the pack");
    refused(PackJson("C:/pack", file, disc("10", R"({"from":"pack","file":1,"offset":0,"size":10})")), "an unknown file");
    refused(PackJson("C:/pack", file, disc("10", R"({"from":"pack","file":0,"offset":95,"size":10})")), "a part past the end");
    refused(PackJson("C:/pack", file, disc("10", R"({"from":"pack","file":0,"offset":4294967295,"size":10})")), "an offset that wraps");
    refused(PackJson("C:/pack", file, disc("11", R"({"from":"zero","size":10})")), "parts that don't fill the file");
    refused(PackJson("C:/pack", file, disc("10", R"({"from":"other","offset":0,"size":10})")), "an unknown source");
    auto noBlocks = file;
    noBlocks.replace(noBlocks.find("\"blocks\":["), std::string::npos, "\"blocks\":[]}");
    refused(PackJson("C:/pack", noBlocks, ""), "a file without block hashes");
}

void Parts() {
    using ModDescription::Part;
    const std::vector<Part> parts = {{Part::From::Disc, 0, 100, 4}, {Part::From::Zero, 0, 0, 0},
                                     {Part::From::Zero, 0, 0, 3}, {Part::From::Pack, 2, 50, 5}};
    const auto value = [](const Part& part, uint32_t at) {
        return static_cast<uint8_t>(part.from == Part::From::Zero ? 0 : part.offset + at);
    };
    const Bytes whole = {100, 101, 102, 103, 0, 0, 0, 50, 51, 52, 53, 54};
    const auto read = [&](const Part& part, uint32_t at, uint32_t count, uint8_t* out) {
        Require(count > 0 && at + count <= part.size, "a part was read past its end");
        for (uint32_t i = 0; i < count; ++i) out[i] = value(part, at + i);
        return true;
    };
    for (uint32_t offset = 0; offset <= whole.size(); ++offset) {
        for (uint32_t length = 0; offset + length <= whole.size(); ++length) {
            Bytes out(length + 1, 0xee);
            Require(ModDescription::ReadParts(parts, offset, length, out.data(), read) && out.back() == 0xee &&
                    std::equal(out.begin(), out.end() - 1, whole.begin() + offset), "a range was put together wrong");
        }
    }
    Bytes out(20);
    Require(!ModDescription::ReadParts(parts, 10, 3, out.data(), read) &&
            !ModDescription::ReadParts(parts, UINT32_MAX, 2, out.data(), read), "a read past the end must fail");
    Require(!ModDescription::ReadParts(parts, 0, 5, out.data(), [](auto&&...) { return false; }),
            "a failed part must fail the read");
}

void Files(const fs::path& root) {
    const auto track = Pattern(2 * kBlock + 1234, 3);
    const auto code = Pattern(300, 9);
    Write(root / "Track/a.szs", track);
    Write(root / "riivolution/test.xml", code);
    const auto utf8 = root.generic_u8string();
    const std::string trackJson = FileJson("Track/a.szs", track, false);
    const auto size = std::to_string(track.size());
    const auto json = PackJson(std::string(utf8.begin(), utf8.end()),
        trackJson + "," + FileJson("riivolution/test.xml", code, true),
        R"({"path":"a.szs","size":)" + size + R"(,"parts":[{"from":"pack","file":0,"offset":0,"size":)" + size +
        R"(}]},{"path":"b.szs","size":10,"parts":[{"from":"pack","file":0,"offset":1,"size":10}]})");
    const auto mod = ModDescription::Parse(json);

    Bytes bytes;
    Failure failure = Failure::None;
    const auto matches = [&](PackFiles& files, uint32_t offset, uint32_t length) {
        return files.Read(0, offset, length, bytes, failure) && bytes.size() == length &&
               std::equal(bytes.begin(), bytes.end(), track.begin() + offset);
    };
    {
        PackFiles room(mod, true);
        room.CheckCodeFiles();
        Require(!room.WholeFile(mod.discFiles[0]), "a room must read every file through the check");
        Require(matches(room, 0, 32) && matches(room, kBlock - 5, 10) && matches(room, 2 * kBlock, 1234) &&
                matches(room, 0, static_cast<uint32_t>(track.size())) && matches(room, 7, 0), "a checked read was wrong");
        bytes = {1, 2, 3};
        Require(!room.Read(0, static_cast<uint32_t>(track.size()) - 1, 2, bytes, failure) &&
                failure == Failure::BadOffset && bytes == Bytes{1, 2, 3}, "a read past the end was accepted");
    }

    auto changed = track;
    changed[kBlock + 77] ^= 1;
    {
        PackFiles room(mod, true);
        Require(matches(room, 0, 16), "the first block is still good");
        Write(root / "Track/a.szs", changed);
        Require(matches(room, 100, 16), "a block that was checked stays as it was");
        bytes = {1, 2, 3};
        Require(Throws<ChangedPackFile>([&] { room.Read(0, kBlock, 16, bytes, failure); }) &&
                Throws<ChangedPackFile>([&] { room.Read(0, kBlock - 8, 16, bytes, failure); }) && bytes == Bytes{1, 2, 3},
                "changed bytes reached the game");
        Require(matches(room, 2 * kBlock, 16), "other blocks are still good");
    }
    Write(root / "Track/a.szs", Bytes(track.begin(), track.begin() + 2 * kBlock));
    Require(Throws<ChangedPackFile>([&] { PackFiles(mod, true).Read(0, 2 * kBlock, 1, bytes, failure); }),
            "a file that got shorter was accepted");
    fs::remove(root / "Track/a.szs");
    Require(Throws<ChangedPackFile>([&] { PackFiles(mod, true).Read(0, 0, 1, bytes, failure); }), "a removed file was accepted");

    // without a room the player's own files are used as they are
    PackFiles offline(mod, false);
    Require(!offline.Read(0, 0, 1, bytes, failure) && failure == Failure::MissingFile, "a missing file must be reported");
    const auto swapped = Pattern(50, 4);
    Write(root / "Track/a.szs", swapped);
    Require(offline.Read(0, 0, 50, bytes, failure) && bytes == swapped, "a swapped track must work offline");
    Require(offline.WholeFile(mod.discFiles[0]) == 0u && !offline.WholeFile(mod.discFiles[1]), "whole files were mixed up");
    offline.CheckCodeFiles();

    const auto refused = [&] { return Throws<std::runtime_error>([&] { offline.CheckCodeFiles(); }); };
    const auto choices = root / "riivolution/config/RTSP.xml";
    Write(choices, code);
    Require(refused(), "new options were ignored");
    fs::remove(choices);
    Write(root / "riivolution/test.xml", Pattern(300, 10));
    Require(refused(), "a changed patch was ignored");
    fs::remove(root / "riivolution/test.xml");
    Require(refused(), "a removed patch was ignored");

    auto relative = mod;
    relative.root = "pack";
    Require(Throws<std::runtime_error>([&] { PackFiles(relative, true); }), "a relative folder was accepted");
}

// an older build plays with its own code files and the pack's other files
void Snapshot(const fs::path& sandbox) {
    const auto root = sandbox / "pack";
    const auto saved = sandbox / "play/inputs/files";
    const auto track = Pattern(kBlock + 500, 3);
    const auto code = Pattern(kBlock + 300, 9);
    const auto newer = Pattern(kBlock + 300, 10);
    const std::string codePath = "Binaries/Code.pul";
    Write(root / "Track/a.szs", track);
    Write(root / codePath, newer);
    Write(root / "riivolution/config/RTSP.xml", newer);
    Write(saved / codePath, code);
    // only code files are ever taken from the copies
    Write(saved / "Track/a.szs", Pattern(kBlock + 500, 4));
    const auto piece = Pattern(200, 5);
    Write(root / "Track/piece.bin", piece);
    Write(root / "Track/empty.bin", {});

    const auto whole = [](const std::string& path, int file, const Bytes& bytes) {
        const auto size = std::to_string(bytes.size());
        return R"({"path":")" + path + R"(","size":)" + size + R"(,"parts":[{"from":"pack","file":)" + std::to_string(file) +
               R"(,"offset":0,"size":)" + size + "}]}";
    };
    const auto utf8 = root.generic_u8string();
    const auto mod = ModDescription::Parse(PackJson(std::string(utf8.begin(), utf8.end()),
        FileJson(codePath, code, true) + "," + FileJson("Track/a.szs", track, false) + "," +
            FileJson("Track/piece.bin", piece, false) + "," + FileJson("Track/empty.bin", {}, false),
        whole("Code.pul", 0, code) + "," + whole("a.szs", 1, track) +
            R"(,{"path":"b.szs","size":10,"parts":[{"from":"pack","file":2,"offset":1,"size":10}]})"));
    Bytes bytes;
    Failure failure = Failure::None;
    const auto reads = [&](PackFiles& files, uint32_t file, const Bytes& expected) {
        return files.Read(file, 0, static_cast<uint32_t>(expected.size()), bytes, failure) && bytes == expected;
    };
    const auto refused = [](const PackFiles& files) {
        return Throws<std::runtime_error>([&] { files.CheckCodeFiles(); });
    };

    for (const bool room : {false, true}) {
        Require(refused(PackFiles(mod, room)), "newer code was accepted without going back");
        PackFiles files(mod, room, saved);
        files.CheckCodeFiles();
        Require(files.HostPath(0) == saved / codePath && files.HostPath(1) == root / "Track/a.szs", "files came from the wrong folder");
        Require(reads(files, 0, code) && reads(files, 1, track), "the older build read the wrong files");
        Require(files.WholeFile(mod.discFiles[0]).has_value() != room, "a room must still check every file");
    }

    // the pack's own files are still checked in a room, and the copies as well
    auto changed = track;
    changed[kBlock + 1] ^= 1;
    Write(root / "Track/a.szs", changed);
    Require(Throws<ChangedPackFile>([&] { PackFiles files(mod, true, saved); reads(files, 1, track); }),
            "a changed track was accepted with saved code");
    {
        PackFiles offline(mod, false, saved);
        Require(reads(offline, 1, changed), "offline the pack's own track must be used");
    }
    {
        PackFiles files(mod, true, saved);
        files.CheckCodeFiles();
        Write(saved / codePath, newer);
        Require(Throws<ChangedPackFile>([&] { reads(files, 0, code); }), "a copy that changed while playing was accepted");
    }

    // offline nothing checks the reads, so files of a newer pack are refused before the game starts
    const auto names = [&](const std::string& path) {
        try {
            PackFiles(mod, false, saved).CheckCodeFiles();
        } catch (const std::runtime_error& error) {
            const std::string message = error.what();
            return message.find("'" + path + "'") != std::string::npos && message.find("saved copy") == std::string::npos;
        }
        return false;
    };
    Write(saved / codePath, code);
    for (const auto& other : {changed, Bytes(track.begin(), track.end() - 1), Pattern(kBlock + 501, 3), Bytes{}}) {
        Write(root / "Track/a.szs", other);
        Require(names("Track/a.szs"), "a changed track was accepted with saved code offline");
    }
    // the time of a file says nothing about its contents
    Write(root / "Track/a.szs", track);
    const auto time = fs::last_write_time(root / "Track/a.szs");
    Write(root / "Track/a.szs", changed);
    fs::last_write_time(root / "Track/a.szs", time);
    Require(names("Track/a.szs"), "a changed track with its old time was accepted");
    fs::remove(root / "Track/a.szs");
    Require(names("Track/a.szs"), "a removed track was accepted with saved code");
    Write(root / "Track/a.szs", track);
    auto otherPiece = piece;
    otherPiece[199] ^= 1;
    Write(root / "Track/piece.bin", otherPiece);
    Require(names("Track/piece.bin"), "a changed file that is only used in parts was accepted");
    Write(root / "Track/piece.bin", piece);
    fs::remove(root / "Track/empty.bin");
    Require(names("Track/empty.bin"), "a removed empty file was accepted");
    Write(root / "Track/empty.bin", {});
    // the same contents written again are fine, and the game never reads a file the description doesn't have
    Write(root / "Track/new.szs", track);
    PackFiles(mod, false, saved).CheckCodeFiles();

    // a bad copy is never replaced by the file in the pack, even when that one is right
    Write(saved / codePath, newer);
    Write(root / codePath, code);
    for (const bool room : {false, true}) Require(refused(PackFiles(mod, room, saved)), "a damaged copy was accepted");
    fs::remove(saved / codePath);
    for (const bool room : {false, true}) Require(refused(PackFiles(mod, room, saved)), "a missing copy was accepted");
    Require(Throws<std::runtime_error>([&] { PackFiles(mod, true, "inputs/files"); }), "a relative folder was accepted");
}

// more blocks than are kept, in and out of order
void ManyBlocks(const fs::path& root) {
    const auto bytes = Pattern(20 * kBlock, 6);
    Write(root / "big.bin", bytes);
    const auto utf8 = root.generic_u8string();
    PackFiles files(ModDescription::Parse(PackJson(std::string(utf8.begin(), utf8.end()), FileJson("big.bin", bytes, false), "")), true);
    Bytes out;
    Failure failure = Failure::None;
    for (uint32_t i = 0; i < 60; ++i) {
        const uint32_t offset = (i * 7 % 20) * kBlock + i;
        Require(files.Read(0, offset, 64, out, failure) && std::equal(out.begin(), out.end(), bytes.begin() + offset),
                "a block was mixed up");
    }
    Require(files.Read(0, 0, static_cast<uint32_t>(bytes.size()), out, failure) && out == bytes, "a whole read was wrong");
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() /
        ("wiicomp-mod-files-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int result = 0;
    try {
        JsonReader();
        BuildRecords();
        SessionVariables();
        Descriptions();
        Parts();
        Files(root / "pack");
        Snapshot(root / "snapshot");
        ManyBlocks(root / "many");
        std::puts("mod files tests passed");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return result;
}
