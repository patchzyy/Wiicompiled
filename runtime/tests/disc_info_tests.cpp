#include "disc_info.h"
#include "game_info.h"
#include "isa/big_endian.h"
#include "memory.h"
#include "memory_slow_test_support.h"
#include "runtime_config.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

bool Memory::Contains(uint32_t, size_t) { return false; }
uint32_t MemoryInline::Read32Slow(uint32_t) { throw std::runtime_error("unexpected guest read"); }

namespace {
namespace fs = std::filesystem;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void Write(const fs::path& path, std::span<const uint8_t> bytes) {
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    Require(file.good(), "could not write fixture");
}

void CheckDisc(bool fallback) {
    const auto root = fs::temp_directory_path() /
                      ("disc-info-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Require(fs::create_directory(root), "could not create fixture");
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } cleanup{root};
    fs::create_directory(root / "sys");
    std::array<uint8_t, 0x80> boot{};
    const auto title = std::string(64, 'A') + " disc two";
    std::copy(title.begin(), title.end(), boot.begin() + 0x20);
    Write(root / "sys/boot.bin", boot);
    const auto cwd = fs::current_path();
    fs::current_path(root);
    const auto unconfigured = DiscInfo::Title();
    fs::current_path(cwd);
    Require(unconfigured == kGame.id, "unconfigured disc used the working directory");
    RuntimeConfigFile::dvdRoot = root;
    Require(DiscInfo::Title() == title, "disc title truncated at 64 bytes");
    boot[0x21] = 0;
    Write(root / "sys/boot.bin", std::span(boot).first(0x60));
    Require(DiscInfo::Title() == "A", "short boot header lost a complete title");
    std::fill(boot.begin() + 0x20, boot.end(), 'B');
    Write(root / "sys/boot.bin", boot);
    Require(DiscInfo::Title() == std::string(0x60, 'B'), "full-width title without a terminator lost");

    std::array<uint8_t, 0x1e4 + 0x24> tmd{};
    BigEndian::Write32(tmd.data(), 0x10001);
    BigEndian::Write64(tmd.data() + 0x184, 0x0000000100000038ull);
    BigEndian::Write64(tmd.data() + 0x18c, 0x0001000054535450ull);
    BigEndian::Write16(tmd.data() + 0x1de, 1);
    Write(root / "tmd.bin", std::span(tmd).first(tmd.size() - 1));
    std::array<uint8_t, 0x2a4> ticket{};
    Write(root / "ticket.bin", ticket);
    BigEndian::Write32(ticket.data(), 0x10001);
    if (fallback) {
        BigEndian::Write32(tmd.data(), 0);
        ticket[0x1bc] = 1;
    }
    Write(root / "sys/tmd.bin", tmd);
    Write(root / "sys/ticket.bin", ticket);
    if (fallback) {
        Require(DiscInfo::Tmd().empty() && DiscInfo::Ticket().empty(), "invalid metadata exposed");
        Require(DiscInfo::IosNumber() == 36, "invalid tmd changed ios");
        Require(DiscInfo::TitleId() == (0x0001000400000000ull | kGame.Code()), "invalid tmd changed save path");
    } else {
        Require(DiscInfo::Tmd().size() == tmd.size(), "incomplete content table masked valid tmd");
        Require(DiscInfo::Ticket().size() == ticket.size() && DiscInfo::Ticket()[3] == 1, "wrong ticket");
        Require(DiscInfo::IosNumber() == 56 && DiscInfo::TitleId() == 0x0001000054535450ull, "wrong tmd fields");
    }
}
}

int main(int argc, char** argv) try {
    CheckDisc(argc == 2 && std::string_view(argv[1]) == "fallback");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
