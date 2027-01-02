#include "hle/guest_printf.h"
#include "isa/big_endian.h"
#include "guest_memory_stubs.h"
#include "test_check.h"

#include <array>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
constexpr uint32_t base = 0x80004000;
std::array<uint8_t, 1024> memory;

void Check(const std::string& format, const std::string& expected,
           const std::vector<uint32_t>& words = {}, const std::vector<uint64_t>& pairs = {},
           const std::vector<double>& floats = {}, int line = __builtin_LINE()) {
    size_t word = 0, pair = 0, fp = 0, count = 0;
    const auto text = RuntimeHle::FormatGuestPrintf(
        format, count, [&] { return words.at(word++); }, [&] { return pairs.at(pair++); },
        [&] { return floats.at(fp++); }, {});
    Require(text == expected && count == expected.size(), "incorrect output or count for " + format, __FILE__, line);
    Require(word == words.size() && pair == pairs.size() && fp == floats.size(),
            "wrong number of guest arguments consumed by " + format, __FILE__, line);
}

void TestCountStores() {
    memory.fill(0xa5);
    size_t count = 0;
    const auto text = RuntimeHle::FormatGuestPrintf(
        "assertion \"%s\" failed%n", count, [] { return base; }, {}, {},
        [](uint32_t) { return "size < limit"; }, false);
    Require(text == "assertion \"size < limit\" failed", "missing assertion argument");
    Require(BigEndian::Read32(memory.data()) == 0xa5a5a5a5, "diagnostic changed guest memory");
    Check("ab%hhn%%%hn%llnX%jn%ln%u", "ab%X7",
          {base, base + 4, base + 8, base + 16, base + 24, 7});
    Require(BigEndian::Read32(memory.data()) == 0xa5a5a5a5, "hhn changed memory");
    Require(BigEndian::Read32(memory.data() + 4) == 0x0003a5a5, "hn store width");
    Require(BigEndian::Read32(memory.data() + 8) == 0 &&
            BigEndian::Read32(memory.data() + 12) == 3, "lln count");
    Require(BigEndian::Read32(memory.data() + 16) == 0 &&
            BigEndian::Read32(memory.data() + 20) == 4, "jn count");
    Require(BigEndian::Read32(memory.data() + 24) == 4 &&
            BigEndian::Read32(memory.data() + 28) == 0xa5a5a5a5, "ln store width");
}

void TestStrings() {
    BigEndian::Write16(memory.data(), 0x0041);
    BigEndian::Write16(memory.data() + 2, 0x0142);
    BigEndian::Write16(memory.data() + 4, 0);
    Check("%ls|%4.1ls|%s|%ls", "AB|   A||", {base, base, 0, 0});
    memory.fill('x');
    Check("%ls", std::string(512, 'x'), {base});
    Check("%ls", "<invalid_guest_memory>", {base + 1022});
}
} // namespace

uint8_t* Memory::GetPointer(uint32_t address, size_t length) {
    const uint32_t offset = address - base;
    if (offset > memory.size() || length > memory.size() - offset)
        throw AccessViolation(address, length, "unexpected guest address");
    return memory.data() + offset;
}

int main() {
    try {
        TestCountStores();
        TestStrings();
        Check("%jd %jx %.1Lf %u", "-2 100000002 1.5 9", {9}, {UINT64_MAX - 1, 0x100000002ull}, {1.5});
        Check("%p|%12p|%-12p|%012p", "0x00000000|  0x0000abcd|0x80000000  |0x00000000ff",
              {0, 0xabcd, 0x80000000, 0xff});
        Check("%509d", std::string(508, ' ') + "1", {1});
        Check("x%510d %u", "x%510d %u");
        Check("%9999999999999999999d %u", "%9999999999999999999d %u");
        Check("%*.*d %u", "%*.*d %u", {0x80000000});
        Check("%*.*d", "3   ", {0xfffffffcu, 0xffffffffu, 3});
        Check("%.510f %u", "%.510f %u", {}, {}, {1.0});
        Check("%.507d", std::string(506, '0') + "1", {1});
        Check("%.508d %n", "%.508d %n", {1});
        Check("%.507lld %n", "%.507lld %n", {}, {10});
        Check("%0508d %n", "%0508d %n", {1});
        Check("%zf %n", "%zf %n");
        Check("%tf %n", "%tf %n");
        Check("%llf %n", "%llf %n");
        Check("%hf %n", "%hf %n");
        Check("%.1c %n", "%.1c %n");
        Check("%q %n", "%q %n");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
