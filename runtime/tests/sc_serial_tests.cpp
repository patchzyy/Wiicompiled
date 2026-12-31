#include "sc_serial_contract.h"
#include "sc_settings.h"
#include "nand_settings.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <iomanip>
#include <stdexcept>
#include <string>

static void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

static uint32_t ReadWord(const unsigned char* bytes) {
    return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) |
           (uint32_t(bytes[2]) << 8) | uint32_t(bytes[3]);
}

static void TestScSettings() {
    for (const char region : {'P', 'D', 'F', 'U'}) {
        Require(RuntimeSc::EuRgb60Mode(region) == 1, "PAL defaults to PAL60");
    }
    for (const char region : {'E', 'J', 'K'}) {
        Require(RuntimeSc::EuRgb60Mode(region) == 0, "NTSC titles must not see PAL60 enabled");
    }

    const auto& area = RuntimeSc::kProductArea;
    const auto& region = RuntimeSc::kProductGameRegion;
    Require(area.WithoutTable("JPN") == 0 && area.WithoutTable("KOR") == 6 &&
            area.WithoutTable("ROC") == 5, "Keep common areas when only the getter is named");
    Require(region.WithoutTable("JP") == 0 && region.WithoutTable("US") == 1 &&
            region.WithoutTable("EU") == 2, "Resolve common game regions without a named table");
    Require(region.WithoutTable("KR") == 0xffffffffu && area.WithoutTable("CHN") == 0xffffffffu,
            "Require a table for codes that vary by SDK");

    uint8_t tables[] = {
        5, 'T', 'W', 'N', 0, 5, 'R', 'O', 'C', 0, 0xff, 0, 0, 0, 0,
        0, 'J', 'P', 0, 1, 'U', 'S', 0, 2, 'E', 'U', 0, 4, 'K', 'R', 0, 5, 'C', 'N', 0,
    };
    size_t available = sizeof(tables);
    const auto read = [&](uint32_t offset, uint32_t size) {
        return offset + size <= available ? tables + offset : nullptr;
    };
    Require(area.Lookup(0, "ROC", read) == 5, "Recognize the Taiwan area alias");
    Require(area.Lookup(0, "JPN", read) == 0xffffffffu, "An available SDK table takes precedence");
    const uint8_t china[] = {11, 'C', 'H', 'N', 0};
    Require(area.Lookup(0, "CHN", [&](uint32_t offset, uint32_t size) {
        return offset == 12 * 5 ? china : read(0, size);
    }) == 11, "Recognize the last area in the extended SDK table");
    constexpr uint32_t gameTable = 15;
    const auto gameRegion = [&](const char* name) {
        return region.Lookup(gameTable, name, read);
    };
    Require(gameRegion("JP") == 0, "Region zero is valid");
    Require(gameRegion("KR") == 4, "Return the SDK value, not the row index");
    Require(gameRegion("CN") == 5, "Recognize the fifth SDK game region");
    Require(gameRegion("C") == 0xffffffffu, "Require an exact region match");
    --available;
    Require(gameRegion("CN") == 0xffffffffu, "Reject a truncated region entry");
    available = sizeof(tables);
    tables[gameTable + 3 * 4] = 0xff;
    Require(gameRegion("CN") == 0xffffffffu, "Stop at the older SDK table terminator");

    uint32_t shortages = 0xffffffffu;
    const auto writeAnswer = [&](uint32_t address, uint32_t value) {
        Require(address == 4, "Write the install check result to the supplied address");
        shortages = value;
    };
    Require(RuntimeSc::ReportInstallSpace(4, writeAnswer) == 0 && shortages == 0,
            "A successful install check must not report space or inode shortages");
}

int main(int argc, char** argv) {
    try {
        // Feed real generator + SC ABI outputs to the upstream bot decoder.
        // Usage: mkw_sc_serial_tests --timestamp-vectors <unix-seconds> ...
        if (argc > 1 && std::string(argv[1]) == "--timestamp-vectors") {
            for (int i = 2; i < argc; ++i) {
                const auto timestamp = std::stoll(argv[i]);
                const auto serial = RuntimeNandSettings::GenerateSerial(static_cast<std::time_t>(timestamp));
                std::array<unsigned char, 4> output{};
                Require(RuntimeScSerial::Write(serial, 4,
                    [](uint32_t address, size_t size) { return address == 4 && size == 4; },
                    [&](uint32_t, uint32_t value) {
                        for (unsigned j = 0; j < 4; ++j)
                            output[j] = static_cast<unsigned char>(value >> (24 - 8 * j));
                    }) == 1, "Generated serial must pass SC ABI");
                std::cout << timestamp << '\t' << serial << "\tLEH"
                          << std::setfill('0') << std::setw(9) << ReadWord(output.data()) << '\n';
            }
            return 0;
        }
        TestScSettings();
        // Reproduce the reported csnums from the old string-writing override.
        const unsigned char old7886[] = {'7', '8', '8', '6'};
        const unsigned char old7618[] = {'7', '6', '1', '8'};
        Require(ReadWord(old7886) == 926431286, "Reproduce shared LEH926431286");
        Require(ReadWord(old7618) == 926298424, "Reproduce shared LEH926298424");

        std::array<unsigned char, 16> memory;
        size_t available = 4;
        unsigned writes = 0;
        const auto contains = [&](uint32_t address, size_t size) {
            return address == 4 && size <= available;
        };
        const auto write32 = [&](uint32_t address, uint32_t value) {
            ++writes;
            for (unsigned i = 0; i < 4; ++i)
                memory[address + i] = static_cast<unsigned char>(value >> (24 - 8 * i));
        };
        for (const auto& pair : {std::pair{"788600001", 788600001u}, {"788699999", 788699999u},
                 {"761800001", 761800001u}, {"761899999", 761899999u},
                 {"012345678", 12345678u}, {"000000001", 1u}, {"999999999", 999999999u},
                 {"0123456789", 123456789u}, {"1234567890", 1234567890u}, {"4294967295", 4294967295u}}) {
            memory.fill(0xa5);
            writes = 0;
            Require(RuntimeScSerial::Write(pair.first, 4, contains, write32) == 1, "Accept an exactly four-byte output buffer");
            Require(writes == 1 && ReadWord(memory.data() + 4) == pair.second, "Return full numeric serial, including digits after common prefix");
            for (size_t i = 0; i < memory.size(); ++i)
                if (i < 4 || i >= 8) Require(memory[i] == 0xa5, "Do not overwrite adjacent guest stack data");
        }
        for (const char* serial : {"", "4294967296", "00000000001", "7886x1234", "-12345678", "+12345678"}) {
            writes = 0;
            Require(RuntimeScSerial::Write(serial, 4, contains, write32) == 0 && writes == 0, "Reject malformed serial without a write");
        }
        writes = 0;
        Require(RuntimeScSerial::Write("788600001", 0, contains, write32) == 0 && writes == 0, "Reject null output");
        available = 3;
        Require(RuntimeScSerial::Write("788600001", 4, contains, write32) == 0 && writes == 0, "Reject undersized output");
        std::cout << "SC settings, region and serial tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
