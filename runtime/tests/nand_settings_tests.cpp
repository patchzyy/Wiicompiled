#include "nand_settings.h"
#include "netplay_nand.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

static void Require(bool condition, const char* message = "NAND settings check failed") {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

static std::string ReadBytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// a network recording goes online, so it needs a console of its own.
static void CaptureProfiles(const std::filesystem::path& sandbox) {
    namespace fs = std::filesystem;
    using RuntimeNetplayNand::CaptureProblem;
    const auto managed = sandbox / "capture-managed";
    const auto configured = sandbox / "capture-custom";
    const auto make = [&](const fs::path& root, std::time_t serial) {
        std::string error;
        fs::create_directories(root);
        Require(RuntimeNandSettings::Ensure(root, error, {}, serial), "could not prepare a capture nand");
        return root;
    };
    make(managed, 11);
    make(configured / "inner", 12);
    const auto good = make(sandbox / "capture", 13);
    Require(!CaptureProblem(good, managed, configured) && !CaptureProblem(good, managed, {}), "prepared nand refused");
    Require(CaptureProblem(managed, managed, configured) && CaptureProblem(configured / "inner", managed, configured) &&
            CaptureProblem(sandbox, managed, configured), "a recording went online as the player");
    Require(CaptureProblem(make(sandbox / "capture-shared", RuntimeNetplayNand::kSerialSeed), managed, configured),
            "a recording went online with the shared serial");
    fs::create_directories(sandbox / "capture-empty");
    Require(CaptureProblem(sandbox / "capture-empty", managed, configured) &&
            CaptureProblem(sandbox / "capture-missing", managed, configured), "nand without an identity accepted");
    const auto recorded = make(sandbox / "recording/nand", 14);
    Require(!CaptureProblem(recorded, managed, configured), "prepared nand refused");
    { std::ofstream(sandbox / "recording/recording.toml") << "game"; }
    Require(CaptureProblem(recorded, managed, configured), "a recorded console went online again");
}

static void NetplayProfiles(const std::filesystem::path& sandbox) {
    namespace fs = std::filesystem;
    using RuntimeNetplayNand::ClaimRoot;
    const auto managed = sandbox / "managed";
    const auto configured = sandbox / "custom";
    const auto dirty = sandbox / "dirty";
    const auto empty = sandbox / "empty";
    for (const auto& dir : {managed, configured, dirty, empty}) fs::create_directories(dir);
    { std::ofstream(dirty / "keys.bin") << "private"; }
    Require(!ClaimRoot(managed, managed, configured) && !ClaimRoot(configured, managed, configured),
            "empty offline profiles must remain untouched");
    fs::create_directory(configured / "child");
    Require(!ClaimRoot(configured / "child", managed, configured) && !ClaimRoot(empty, managed, empty / "offline"),
            "temporary and offline profile trees must be disjoint");
    Require(!ClaimRoot({}, managed, configured) && !ClaimRoot("relative", managed, configured) &&
            !ClaimRoot(sandbox / "missing", managed, configured) && !ClaimRoot(dirty / "keys.bin", managed, configured) &&
            !ClaimRoot(dirty, managed, configured) && !ClaimRoot(dirty / ".." / "empty", managed, configured) &&
            fs::is_empty(managed) && fs::is_empty(configured / "child") && ReadBytes(dirty / "keys.bin") == "private",
            "invalid netplay path accepted or modified");
    std::error_code ec;
    fs::create_directory_symlink(empty, sandbox / "alias", ec);
    if (!ec) Require(!ClaimRoot(sandbox / "alias", managed, configured), "linked netplay directory accepted");

    std::atomic<unsigned> winners{0};
    std::vector<std::thread> contenders;
    for (int i = 0; i < 4; ++i) {
        contenders.emplace_back([&] { if (ClaimRoot(empty, managed, configured)) ++winners; });
    }
    for (auto& thread : contenders) thread.join();
    Require(winners == 1 && !ClaimRoot(empty, managed, configured), "two launches shared one nand");

    for (char region : {'P', 'E', 'J', 'K'}) {
        const auto console = ConsoleRegionOf(region);
        std::string first;
        for (const auto peer : {"one", "two"}) {
            const auto directory = sandbox / std::string(1, region) / peer;
            fs::create_directories(directory);
            const auto root = ClaimRoot(directory, managed, configured);
            std::string error;
            Require(root && RuntimeNetplayNand::WriteSysconf(*root, region) &&
                    RuntimeNandSettings::Ensure(*root, error,
                        {console.area, console.model, console.productCode, console.video, console.gameRegion},
                        RuntimeNetplayNand::kSerialSeed), "could not initialize session console");
            const auto settings = RuntimeNandSettings::Read(*root);
            Require(settings && settings->at("SERNO") == "000000001" && settings->at("AREA") == console.area,
                    "guest identity depended on the host");
            const auto sysconf = ReadBytes(*root / "shared2/sys/SYSCONF");
            Require(sysconf.size() == 0x4000 && sysconf.substr(0, 4) == "SCv0" && sysconf.substr(0x3ffc) == "SCed",
                    "invalid sysconf envelope");
            const auto* raw = reinterpret_cast<const uint8_t*>(sysconf.data());
            Require(BigEndian::Read16(raw + 4) == 3 && BigEndian::Read16(raw + 6) == 14 &&
                    BigEndian::Read16(raw + 8) == 23 && BigEndian::Read16(raw + 10) == 31 &&
                    BigEndian::Read16(raw + 12) == 40, "invalid sysconf offset table");
            Require(sysconf[14] == 0x66 && sysconf.substr(15, 7) == "IPL.LNG" &&
                    sysconf[22] == (region == 'J' ? 0 : region == 'K' ? 9 : 1), "invalid guest language entry");
            Require(sysconf[23] == 0x65 && sysconf.substr(24, 6) == "IPL.AR" && sysconf[30] == 1 &&
                    sysconf[31] == 0x66 && sysconf.substr(32, 7) == "IPL.E60" && sysconf[39] == (region == 'P'),
                    "guest video settings did not match the console");
            const auto bytes = sysconf + ReadBytes(RuntimeNandSettings::FilePath(*root));
            if (first.empty()) first = bytes;
            Require(bytes == first, "peer console files differ");
        }
    }
}

int main() {
    const auto root = std::filesystem::temp_directory_path() /
        ("wiicomp-nand-settings-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto path = root / "title/00000001/00000002/data/setting.txt";
    try {
        using namespace RuntimeNandSettings;
        Require(GenerateSerial(1800000123) == "800000123", "Dolphin timestamp modulo");
        Require(GenerateSerial(1000000001) == "000000001", "Dolphin leading zero padding");
        Require(GenerateSerial(-1).empty(), "Invalid clock must not supply an identity");
        // Golden bytes generated by Dolphin's unmodified SettingsHandler.cpp
        // (upstream 2026-09-06), PAL boot fields and synthetic serial 000000001.
        // Everything after this prefix is raw zero padding to 256 bytes.
        const std::string goldenHex =
            "bba6ac929a0bc96b7eed83d27f33a1e7e73d9b836d8b47c59ee23df6b275baab"
            "bec9d9dead03cc7a3bdafee50c30ab9fb86194e119fe4ba19eff62d5ec3aacb3"
            "b5c9d9e3977eac0943d7ff903120a49ef024eafe1cf77be79cf6229a823aabf0f0";
        std::array<uint8_t, 256> golden{};
        for (size_t i = 0; i < goldenHex.size() / 2; ++i) {
            golden[i] = static_cast<uint8_t>(std::stoul(goldenHex.substr(i * 2, 2), nullptr, 16));
        }
        Require(EncodeNew("000000001") == golden, "Exact Dolphin writer golden fixture");
        std::string error;
        Require(!RuntimeNandSettings::Read(root));
        Require(!std::filesystem::exists(root));
        CaptureProfiles(root / "capture");
        NetplayProfiles(root / "netplay");
        std::filesystem::create_directories(path.parent_path());
        const auto scratchParent = root / "scratch-collisions";
        std::filesystem::create_directories(scratchParent / ".setting-init-fixed-0");
        const auto sentinel = scratchParent / ".setting-init-fixed-0" / "setting.txt";
        { std::ofstream output(sentinel); output << "another launch owns this"; }
        const auto occupiedFile = scratchParent / ".setting-init-fixed-1";
        { std::ofstream output(occupiedFile); output << "leave this file alone"; }
        std::error_code scratchError;
        const auto first = CreateScratchDirectory(scratchParent, "boot", scratchError, ".wiicompiled-");
        Require(first.has_value(), "The first boot must own a new temporary directory");
        { std::ofstream output(*first / "banner.bin"); output << "interrupted"; }
        const auto second = CreateScratchDirectory(scratchParent, "boot", scratchError, ".wiicompiled-");
        Require(second && std::filesystem::is_empty(*second) && ReadBytes(*first / "banner.bin") == "interrupted",
                "Reused process ids must not expose or overwrite old temporary saves");
        const auto claimed = CreateScratchDirectory(scratchParent, "fixed", scratchError);
        Require(claimed && *claimed == scratchParent / ".setting-init-fixed-2" && !scratchError,
                "Retry collisions with both existing directories and files");
        Require(ReadBytes(sentinel) == "another launch owns this" &&
                ReadBytes(occupiedFile) == "leave this file alone", "Never modify another launch's scratch data");
        Require(!CreateScratchDirectory(occupiedFile / "not-a-directory", "fixed", scratchError) && scratchError,
                "Real filesystem errors must fail rather than retry indefinitely");

        // Force all claimants to use the same token; this deterministically
        // exercises the collision path even when host clock precision is high.
        std::array<std::optional<std::filesystem::path>, 16> claims;
        std::vector<std::thread> claimants;
        for (size_t i = 0; i < claims.size(); ++i) {
            claimants.emplace_back([&, i] {
                std::error_code ec;
                claims[i] = CreateScratchDirectory(scratchParent, "shared", ec);
            });
        }
        for (auto& claimant : claimants) claimant.join();
        for (size_t i = 0; i < claims.size(); ++i) {
            Require(claims[i].has_value(), "Every concurrent claimant must acquire a scratch directory");
            for (size_t j = 0; j < i; ++j) {
                Require(claims[i] != claims[j], "Concurrent claimants must own different scratch directories");
            }
        }
        const std::string plain = "AREA=USA\r\n\nCODE=LU\r\nSERNO=987654321\r\nGAME=US\r\n";
        std::array<uint8_t, 256> fixture{};
        for (size_t i = 0; i < fixture.size(); ++i) {
            const unsigned shift = i % 32;
            const uint32_t key = shift == 0 ? 0x73B5DBFAu :
                (0x73B5DBFAu << shift) | (0x73B5DBFAu >> (32 - shift));
            fixture[i] = static_cast<uint8_t>(key) ^ (i < plain.size() ? plain[i] : 0);
        }
        {
            std::ofstream output(path, std::ios::binary);
            output.write(reinterpret_cast<const char*>(fixture.data()), fixture.size());
        }
        auto settings = RuntimeNandSettings::Read(root);
        Require(settings && RuntimeNandSettings::HasIdentity(*settings));
        Require(settings->at("SERNO") == "987654321" && settings->at("CODE") == "LU");
        Require(settings->at("AREA") == "USA" && settings->at("GAME") == "US");
        Require(Ensure(root, error, {}, 1800000123), "Existing imported NAND must work");
        std::array<uint8_t, 256> after{};
        {
            std::ifstream input(path, std::ios::binary);
            input.read(reinterpret_cast<char*>(after.data()), after.size());
        }
        Require(after == fixture);
        for (const auto serial : {"", "000000000", "0000000000", "00000000001", "4294967296", "123ABC789"}) {
            (*settings)["SERNO"] = serial;
            Require(!RuntimeNandSettings::HasIdentity(*settings));
        }
        (*settings)["SERNO"] = "012345678";
        Require(RuntimeNandSettings::HasIdentity(*settings));
        (*settings)["CODE"] = "TOOLONG";
        Require(!RuntimeNandSettings::HasIdentity(*settings));
        (*settings)["CODE"] = "LEH";
        settings->erase("GAME");
        Require(!RuntimeNandSettings::HasIdentity(*settings));
        std::filesystem::resize_file(path, 128);
        Require(!RuntimeNandSettings::Read(root));
        const auto damaged = ReadBytes(path);
        Require(!Ensure(root, error, {}, 1800000123), "Do not replace a truncated identity");
        Require(ReadBytes(path) == damaged, "Damaged file must remain untouched");
        Require(error == "Existing NAND setting.txt is unreadable or invalid (read 128 of 256 bytes, file size 128); "
                         "restore it from this console's backup", "Truncated file must be explained");

        // The reason is uploaded with crash reports, so it may never contain file contents.
        const auto encrypt = [](const std::string& text) {
            Bytes bytes{};
            uint32_t key = 0x73B5DBFAu;
            for (size_t i = 0; i < bytes.size(); ++i) {
                bytes[i] = static_cast<uint8_t>(key) ^ static_cast<uint8_t>(i < text.size() ? text[i] : 0);
                key = (key << 1) | (key >> 31);
            }
            return bytes;
        };
        const auto writeFixture = [&](const Bytes& bytes) {
            std::ofstream output(path, std::ios::binary);
            output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        };
        for (const std::string serial : {"0123456789", "1234567890", "4294967295"}) {
            const auto imported = encrypt("AREA=USA\r\nCODE=LU\r\nSERNO=" + serial + "\r\nGAME=US\r\n");
            writeFixture(imported);
            const auto before = ReadBytes(path);
            Require(Ensure(root, error, {}, 1800000123), "Accept an imported ten-digit serial within u32");
            const auto identity = Read(root);
            Require(identity && identity->at("SERNO") == serial && ReadBytes(path) == before,
                    "Preserve the exact imported serial and settings");
        }
        const std::string noNewline = "AREA=USA\rCODE=LU\rGAME=US\rSERNO=987654321";
        auto rawPadded = encrypt(noNewline);
        std::fill(rawPadded.begin() + noNewline.size(), rawPadded.end(), 0);
        const auto decodedSettings = Decode(rawPadded);
        Require(HasIdentity(decodedSettings) && decodedSettings.at("SERNO") == "987654321",
                "CR and raw padding terminate settings without extending the serial");
        const auto problemOf = [&](const Bytes& bytes) {
            writeFixture(bytes);
            const auto before = ReadBytes(path);
            Require(!Ensure(root, error, {}, 1800000123), "Damaged settings must be rejected");
            Require(ReadBytes(path) == before, "Never replace an invalid identity");
            const auto start = error.find('(') + 1;
            return error.substr(start, error.find(')') - start);
        };
        Bytes repeated{};
        Require(problemOf(repeated) == "file is all zeros");
        repeated.fill(0xFF);
        Require(problemOf(repeated) == "file is one repeated byte");
        Bytes unencrypted{};
        std::copy(plain.begin(), plain.end(), unencrypted.begin());
        Require(problemOf(unencrypted) == "file is not encrypted");
        Require(problemOf(encrypt("AREA=USA\r\nCODE=LU\r\nSERNO=98765432A\r\nGAME=US\r\n")) == "SERNO not a number");
        Require(problemOf(encrypt("AREA=\r\nCODE=LU\r\nSERNO=000000000\r\n")) ==
                "SERNO all zeros, AREA empty, GAME missing");
        Require(problemOf(encrypt("AREA=USA\r\nCODE=LU\r\nSERNO=9876543210\r\nGAME=US\r\n")) == "SERNO out of range");
        Require(problemOf(encrypt("AREA=USA\r\nCODE=LU\r\nSERNO=00000000001\r\nGAME=US\r\n")) == "SERNO too long");
        Require(problemOf(encrypt("AREA USA CODE LU SERNO 987654321")) ==
                "SERNO missing, CODE missing, AREA missing, GAME missing");
        for (size_t i = 0; i < fixture.size(); ++i) {
            for (unsigned value = 0; value < 256; ++value) {
                auto corrupted = fixture;
                corrupted[i] = static_cast<uint8_t>(value);
                const auto problem = ContentProblem(corrupted);
                Require(problem.find_first_of("0123456789") == std::string::npos &&
                        problem.find("USA") == std::string::npos, "Problem text must not leak file contents");
            }
        }

        const auto fresh = root / "fresh";
        Require(Ensure(fresh, error, {}, 1800000123), "Missing setting.txt must initialize");
        const auto generated = Read(fresh);
        Require(generated && HasIdentity(*generated), "Generated file must be readable");
        Require(generated->at("SERNO") == "800000123", "Persist Dolphin-generated serial");
        Require(generated->at("CODE") == "LEH" && generated->at("AREA") == "EUR" &&
                generated->at("GAME") == "EU", "PAL first-boot fields");
        Require(generated->at("MODEL") == "RVL-001(EUR)" && generated->at("VIDEO") == "PAL" &&
                generated->at("DVD") == "0" && generated->at("MPCH") == "0x7FFE",
                "Complete Dolphin boot settings");
        const auto firstBoot = ReadBytes(FilePath(fresh));
        Require(firstBoot.size() == 256 && firstBoot.back() == 0, "Dolphin buffer size and raw zero padding");
        Require(Ensure(fresh, error, {}, 1900000999), "Second boot");
        Require(ReadBytes(FilePath(fresh)) == firstBoot, "Second boot must not change any bytes");

        const auto freshNtsc = root / "fresh-ntsc";
        const BootDefaults ntscDefaults{"USA", "RVL-001(USA)", "LU", "NTSC", "US"};
        Require(Ensure(freshNtsc, error, ntscDefaults, 1800000123), "Regional setting.txt must initialize");
        const auto generatedNtsc = Read(freshNtsc);
        Require(generatedNtsc && HasIdentity(*generatedNtsc), "Generated NTSC file must be readable");
        Require(generatedNtsc->at("CODE") == "LU" && generatedNtsc->at("AREA") == "USA" &&
                generatedNtsc->at("GAME") == "US", "NTSC first-boot fields");
        Require(generatedNtsc->at("MODEL") == "RVL-001(USA)" && generatedNtsc->at("VIDEO") == "NTSC",
                "Complete NTSC boot settings");

        const auto blocked = root / "blocked";
        { std::ofstream output(blocked); output << "file obstructing NAND directory"; }
        Require(!Ensure(blocked, error, {}, 1800000123), "Write failure must not return an ephemeral identity");
        Require(!Ensure(root / "bad-clock", error, {}, -1), "Clock failure must not initialize");

        const auto concurrent = root / "concurrent";
        std::array<bool, 16> results{};
        std::vector<std::thread> workers;
        for (size_t i = 0; i < results.size(); ++i) {
            workers.emplace_back([&, i] {
                std::string detail;
                results[i] = Ensure(concurrent, detail, {}, 1800000001 + i);
            });
        }
        for (auto& worker : workers) worker.join();
        for (const bool result : results) Require(result, "Concurrent boot must read the persisted winner");
        const auto winner = ReadBytes(FilePath(concurrent));
        Require(Read(concurrent) && HasIdentity(*Read(concurrent)), "Concurrent boot must persist valid settings");
        Require(Ensure(concurrent, error, {}, 1900000999), "Boot after concurrent initialization");
        Require(ReadBytes(FilePath(concurrent)) == winner, "Concurrent winner must remain stable");

        // Independently decode as Nintendo does: stop at the first encoded NUL.
        // Exercise serials that force Dolphin's extra-LF escaping, not only
        // values that happen to work with a plain rotating-XOR encoder.
        bool sawExtraLf = false;
        for (int serial = 1; serial <= 10000; ++serial) {
            const auto number = GenerateSerial(1000000000 + serial);
            const auto encoded = EncodeNew(number);
            Require(encoded.has_value(), "Serial encoding must fit");
            std::string decoded;
            for (size_t i = 0; i < encoded->size() && (*encoded)[i] != 0; ++i) {
                const unsigned shift = i % 32;
                const uint32_t key = shift == 0 ? 0x73B5DBFAu :
                    (0x73B5DBFAu << shift) | (0x73B5DBFAu >> (32 - shift));
                decoded += static_cast<char>((*encoded)[i] ^ static_cast<uint8_t>(key));
            }
            Require(decoded.find("SERNO=" + number + "\r\n") != std::string::npos &&
                    decoded.find("GAME=EU\r\n") != std::string::npos,
                    "Encoded NUL must not truncate settings");
            sawExtraLf |= decoded.find("\r\n\n") != std::string::npos;
        }
        Require(sawExtraLf, "Exercise Dolphin LF escape path");
        std::filesystem::remove_all(root);
        std::cout << "NAND settings checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::filesystem::remove_all(root);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
