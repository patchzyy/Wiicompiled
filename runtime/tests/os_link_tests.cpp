#include "isa/big_endian.h"
#include "memory_slow_test_support.h"
#include "rel_modules.h"
#include "recomp_mod_loader.h"
#include "translated_code.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <map>
#include <stdexcept>
#include <vector>

extern "C" uint32_t OSLink_HLE(uint32_t header, uint32_t bss, uint32_t fixed = 0);
extern "C" uint32_t OSUnlink_HLE(uint32_t header);
extern "C" uint32_t RSOLocateObject_HLE(uint32_t header, uint32_t bss, uint32_t mode);

namespace {
constexpr uint32_t kHead = 0x800030C8u;
constexpr uint32_t kTail = 0x800030CCu;
constexpr uint32_t kStringTable = 0x800030D0u;
constexpr uint32_t kHeapA = 0x80500000u;
constexpr uint32_t kHeapB = 0x80501000u;
constexpr uint32_t kFixedHome = 0x80502000u;
constexpr uint32_t kSize = 0xC0u;
constexpr uint32_t kBss = 0xA0u;
constexpr uint32_t kSections = 0x4Cu;
constexpr uint32_t kTableEnd = kSections + 4 * 8;

using Image = std::array<uint8_t, kSize>;

// section 1 is code at 0x80, section 2 data at 0x90 and section 3 bss
Image MakeImage(uint32_t id) {
    Image image{};
    const auto put = [&](uint32_t offset, uint32_t value) { BigEndian::Write32(image.data() + offset, value); };
    put(0x00, id);
    put(0x0C, 4);
    put(0x10, kSections);
    put(0x14, 0x10);
    put(0x1C, 3);
    put(0x20, kSize - kBss);
    put(0x30, 0x01010200);
    put(0x38, 4);
    put(0x3C, 8);
    put(0x40, 0x20);
    put(0x44, 0x20);
    put(0x48, kBss);
    put(kSections + 0x08, 0x81);
    put(kSections + 0x0C, 0x10);
    put(kSections + 0x10, 0x90);
    put(kSections + 0x14, 0x10);
    put(kSections + 0x1C, kSize - kBss);
    std::fill(image.begin() + 0x80, image.begin() + kBss, uint8_t{0x11});
    return image;
}

constexpr uint32_t kRsoHome = kRelHomes + 0x300;

Image MakeRso(uint32_t nameLength) {
    Image image{};
    const auto put = [&](uint32_t offset, uint32_t value) { BigEndian::Write32(image.data() + offset, value); };
    put(0x08, 4);
    put(0x0C, 0x58);
    put(0x10, 0xA0);
    put(0x14, nameLength);
    put(0x18, 1);
    put(0x1C, kSize - kBss);
    put(0x20, 0x01010200);
    put(0x28, 4);
    put(0x2C, 8);
    put(0x30, 0xF0);
    put(0x34, 12);
    put(0x38, 0xD0);
    put(0x3C, 12);
    put(0x40, 0xB0);
    put(0x44, 16);
    put(0x48, 0xC0);
    put(0x4C, 0xDC);
    put(0x50, 12);
    put(0x54, 0xE8);
    put(0x60, 0x80);
    put(0x64, 0x10);
    put(0x68, 0x90);
    put(0x6C, 0x10);
    put(0x74, kSize - kBss);
    std::fill(image.begin() + 0x80, image.begin() + kBss, uint8_t{0x22});
    return image;
}

const Image kImages[] = {MakeImage(7), MakeImage(9), MakeImage(11), MakeRso(4)};

const Image kWithImports = [] {
    auto image = MakeImage(13);
    BigEndian::Write32(image.data() + 0x24, 0xB8);
    BigEndian::Write32(image.data() + 0x28, 0xA0);
    BigEndian::Write32(image.data() + 0x2C, 24);
    BigEndian::Write32(image.data() + 0x48, 0xC0);
    return image;
}();

constexpr uint32_t kProvider = kRelHomes + 0x100;
constexpr uint32_t kConsumer = kRelHomes + 0x700;
constexpr uint32_t kCall = 0x48000001u | ((kProvider + 0x84 - (kConsumer + 0x80)) & 0x03FFFFFCu);
constexpr uint32_t kConditional = 0x40820001u | ((kProvider + 0x88 - (kConsumer + 0x84)) & 0xFFFCu);
const Image kConsumerImage = [] {
    auto image = kWithImports;
    BigEndian::Write32(image.data(), 17);
    BigEndian::Write32(image.data() + 0x48, 0x120);
    BigEndian::Write32(image.data() + 0x80, kCall);
    BigEndian::Write32(image.data() + 0x84, kConditional);
    BigEndian::Write32(image.data() + 0x90, kProvider + kBss + 4);
    BigEndian::Write32(image.data() + 0x94, 0x81A18190u);
    return image;
}();

using RsoBytes = std::array<uint8_t, 0xFC>;
RsoBytes DiscRso(uint8_t fill) {
    RsoBytes raw{};
    std::copy(kImages[3].begin(), kImages[3].end(), raw.begin());
    std::fill(raw.begin() + 0x80, raw.begin() + kBss, fill);
    BigEndian::Write32(raw.data() + 0xF0, 0x84);
    BigEndian::Write32(raw.data() + 0xF4, 0x101);
    BigEndian::Write32(raw.data() + 0xD0, 0x94);
    BigEndian::Write32(raw.data() + 0xD4, 1);
    return raw;
}

const auto kDiscA = DiscRso(0xEE);
const auto kDiscB = [] {
    auto raw = DiscRso(0xBB);
    BigEndian::Write32(raw.data() + 0xD0, 0x8F);
    BigEndian::Write32(raw.data() + 0xD4, 109);
    BigEndian::Write32(raw.data() + 0xF0, kBss);
    BigEndian::Write32(raw.data() + 0xF4, 0x100);  // r_ppc_none
    return raw;
}();
const auto kCrossSection = [] {
    auto raw = DiscRso(0xEE);
    BigEndian::Write32(raw.data() + 0xD0, 0x8E);
    return raw;
}();
const auto kEmptyInternal = [] {
    auto raw = DiscRso(0x22);
    BigEndian::Write32(raw.data() + 0x30, sizeof(RsoBytes));
    BigEndian::Write32(raw.data() + 0x34, 0);
    return raw;
}();
uint32_t ModuleId(const RsoBytes& raw) {
    uint32_t id = 2166136261u;
    for (size_t i = 8; i < raw.size(); ++i) id = (id ^ raw[i]) * 16777619u;
    return id;
}

const auto kRawRel = [] {
    auto data = MakeImage(7);
    std::fill(data.begin() + 0x80, data.begin() + kBss, uint8_t{0xEE});
    return data;
}();

const RelCodeRange kText[] = {{kRelHomes + 0x80, kRelHomes + 0x90}};
const RelCodeRange kRsoText[] = {{kRsoHome + 0x80, kRsoHome + 0x90}};
RelModule kModules[] = {
    {7, kRelHomes, kRelHomes + kBss, kRelHomes + kSize, kImages[0].data(), 0,
     kRawRel.data(), kRawRel.size(), kText, 1},
    {9, kRelHomes + 0x100, kRelHomes + 0x100 + kBss, kRelHomes + 0x100 + kSize, kImages[1].data()},
    {11, kFixedHome, kFixedHome + kBss, kFixedHome + kSize, kImages[2].data()},
    {13, kRelHomes + 0x200, kRelHomes + 0x200 + kBss, kRelHomes + 0x200 + kSize, kWithImports.data()},
    {17, kConsumer, kConsumer + kBss, kConsumer + kSize, kConsumerImage.data()},
    {ModuleId(kDiscA), kRsoHome, kRsoHome + kBss, kRsoHome + kSize, kImages[3].data(), sizeof(RsoBytes),
     kDiscA.data(), kDiscA.size(), kRsoText, 1},
    {ModuleId(kDiscB), kRsoHome + 0x100, kRsoHome + 0x100 + kBss, kRsoHome + 0x100 + kSize, kImages[3].data(), sizeof(RsoBytes)},
    {ModuleId(kCrossSection), kRsoHome + 0x200, kRsoHome + 0x200 + kBss, kRsoHome + 0x200 + kSize, kImages[3].data(), sizeof(RsoBytes)},
    {ModuleId(kEmptyInternal), kRsoHome + 0x300, kRsoHome + 0x300 + kBss, kRsoHome + 0x300 + kSize,
     kEmptyInternal.data(), sizeof(RsoBytes)},
};

std::map<uint32_t, std::vector<uint8_t>> g_memory;

uint8_t* Host(uint32_t address, size_t length) {
    for (auto& [start, bytes] : g_memory) {
        if (address >= start && address - start + length <= bytes.size()) return bytes.data() + (address - start);
    }
    throw std::runtime_error("test touched unmapped memory");
}

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename Action>
void RequireThrows(Action action, const char* message) {
    try {
        action();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(message);
}

// what the game reads from the disc: the same header, but sections nobody relocated
void LoadFile(uint32_t address, const Image& image) {
    std::copy(image.begin(), image.end(), Host(address, kSize));
    std::fill_n(Host(address + 0x80, 0x20), 0x20, uint8_t{0xEE});
}

bool Filled(uint32_t address, size_t length, uint8_t value) {
    const uint8_t* bytes = Host(address, length);
    return std::all_of(bytes, bytes + length, [&](uint8_t byte) { return byte == value; });
}

void RequireLinked(uint32_t header, uint32_t home) {
    Require(Memory::Read32(header + 0x10) == header + kSections, "section table was not rebased");
    Require(Memory::Read32(header + kSections + 0x08) == home + 0x81, "code section is not at the home");
    Require(Memory::Read32(header + kSections + 0x10) == home + 0x90, "data section is not at the home");
    Require(Memory::Read32(header + kSections + 0x18) == home + kBss, "bss section is not at the home");
    Require(Memory::Read8(header + 0x33) == 3, "bss section was not recorded");
    Require(Memory::Read32(header + 0x34) == home + 0x80 && Memory::Read32(header + 0x38) == home + 0x84 &&
            Memory::Read32(header + 0x3C) == home + 0x98, "entry points are not at the home");
    Require(Memory::Read32(header + 0x14) == 0x80400010u, "name does not point into the string table");
    Require(Memory::Read32(header + 0x48) == header + kBss, "fix size was not rebased");
    Require(Filled(home + 0x80, 0x20, 0x11), "sections were not copied to the home");
    Require(Filled(home + kBss, kSize - kBss, 0), "bss was not cleared");
}

bool g_guarded = false;
std::vector<RecompMod::TranslatedCode> g_code;

void TestGuardedLink() {
    g_guarded = true;
    for (uint32_t field : {0x80u, 0x90u, 0xBFu}) {
        LoadFile(kHeapA, kImages[0]);
        Memory::Write8(kHeapA + field, 0x77);
        RequireThrows([] { OSLink_HLE(kHeapA, kHeapA + 0x800); }, "changed module payload accepted");
        Require(g_code.empty() && !Memory::Read32(kHead), "failed link published code");
    }
    LoadFile(kHeapA, kImages[0]);
    for (int i = 0; i < 2; ++i) {
        Require(OSLink_HLE(kHeapA, kHeapA + 0x800) == 1, "verified rel failed to link");
        Require(g_code.size() == 1 && g_code.front().start == kRelHomes + 0x80 &&
                g_code.front().expected[0] == 0x11, "incorrect linked image or guard location");
        OSUnlink_HLE(kHeapA);
        Require(g_code.empty(), "unloaded code stayed guarded");
        Memory::Write8(kRelHomes + 0x80, 0x88);
    }
    std::copy(kDiscA.begin(), kDiscA.end(), Host(kHeapA, kDiscA.size()));
    Memory::Write8(kHeapA + 0xFB, 1);
    RequireThrows([] { RSOLocateObject_HLE(kHeapA, kHeapA + 0x800, 0); }, "changed rso tail accepted");
    Memory::Write8(kHeapA + 0xFB, 0);
    Require(RSOLocateObject_HLE(kHeapA, kHeapA + 0x800, 0) == 1 && g_code.size() == 1 &&
            g_code.front().start == kRsoHome + 0x80, "verified rso did not publish code");
    g_guarded = false;
}

void TestCodeCoverage() {
    using RecompMod::TranslatedCode;
    const RecompMod::RsoLinkField branch{0, 0x03FFFFFC, 0x100};
    uint8_t before[] = {0x48, 0, 0, 1};
    uint8_t after[] = {0x48, 0, 1, 0};
    Require(!branch.Accept(before, after), "an altered link bit was accepted");
    after[3] = 1;
    Require(branch.Accept(before, after) && BigEndian::Read32(before) == 0x48000101, "valid rso link failed");
    constexpr uint32_t size = 0x4123;
    std::vector<uint8_t> live(size);
    for (uint32_t start : {0x80001004u, 0x90001004u, 0x81A01004u}) {
        TranslatedCode code{start, start + size, 0, "test", live.data(), live};
        RecompMod::CodeIndex index;
        index.Add(code);
        int hits = 0;
        for (const uint32_t base : {0u, 0x80000000u, 0xC0000000u}) {
            index.Intersections((start & 0x3FFFFFFF) + base - 1, 4, [&](const auto&, uint32_t, size_t offset, size_t length) {
                Require(offset == 0 && length == 3, "incorrect alias intersection");
                ++hits;
            });
        }
        Require(hits == (start == 0x81A01004u ? 1 : 3), "wrong alias count");
        index.Remove(code);
        index.Intersections(start, size, [](const auto&, uint32_t, size_t, size_t) {
            throw std::runtime_error("unloaded code was still indexed");
        });
        std::vector<int> seen(size);
        for (uint32_t slice = 0; slice < TranslatedCode::kSlices; ++slice) {
            code.CheckFrame(slice, 1, [&](size_t offset, size_t length) {
                for (size_t i = offset; i < offset + length; ++i) ++seen.at(i);
            });
        }
        for (uint32_t i = 0; i < size; ++i)
            Require(seen[i] == (i < 0xFFC || i >= 0x3FFC ? TranslatedCode::kSlices : 1), "scan missed bytes");
        live[13] = 1;
        Require(code.Difference(8, 6) == 13 && !code.Difference(8, 5), "wrong first mismatch");
        live[13] = 0;
        Require(!code.Difference(0, size), "a transient, restored store affected the next frame");
    }
}

void TestLinkAndUnlink() {
    LoadFile(kHeapA, kImages[0]);
    LoadFile(kHeapB, kImages[1]);
    std::fill_n(Host(kRelHomes, kSize), kSize, uint8_t{0x55});
    Require(OSLink_HLE(kHeapA, kHeapA + 0x800) == 1 && OSLink_HLE(kHeapB, kHeapB + 0x800) == 1, "link failed");
    RequireLinked(kHeapA, kRelHomes);
    RequireLinked(kHeapB, kRelHomes + 0x100);
    Require(Memory::Read32(kHead) == kHeapA && Memory::Read32(kTail) == kHeapB, "module list ends are wrong");
    Require(Memory::Read32(kHeapA + 4) == kHeapB && Memory::Read32(kHeapA + 8) == 0 &&
            Memory::Read32(kHeapB + 4) == 0 && Memory::Read32(kHeapB + 8) == kHeapA, "module list links are wrong");
    RequireThrows([] { OSLink_HLE(kHeapA, 0); }, "a linked module was linked again");

    Require(OSUnlink_HLE(kHeapA) == 1, "unlink failed");
    Require(Memory::Read32(kHead) == kHeapB && Memory::Read32(kTail) == kHeapB &&
            Memory::Read32(kHeapB + 8) == 0, "module was not taken off the list");
    Require(std::equal(kImages[0].begin(), kImages[0].begin() + kTableEnd, Host(kHeapA, kTableEnd)),
            "header was not restored");
    RequireThrows([] { OSUnlink_HLE(kHeapA); }, "unlinked a module twice");
    Require(Memory::Read32(kHead) == kHeapB && Memory::Read32(kTail) == kHeapB, "double unlink lost another module");

    // the game's writes are gone after the same copy is linked again
    std::fill_n(Host(kRelHomes + 0x90, 0x30), 0x30, uint8_t{0x77});
    OSLink_HLE(kHeapA, kHeapA + 0x800);
    RequireLinked(kHeapA, kRelHomes);
    Require(Memory::Read32(kHead) == kHeapB && Memory::Read32(kTail) == kHeapA, "relinked module is not last");

    OSUnlink_HLE(kHeapA);
    OSUnlink_HLE(kHeapB);
    Require(Memory::Read32(kHead) == 0 && Memory::Read32(kTail) == 0, "module list is not empty");
}

void TestLinkImports() {
    LoadFile(kHeapA, kWithImports);
    // the import table and relocation streams are only present in the guest copy.
    constexpr uint32_t ids[] = {9, 13, 0};
    std::fill_n(Host(kHeapA + 0xC0, 0x21), 0x21, uint8_t{0x77});
    std::fill_n(Host(kHeapA + 0x800, 0x21), 0x21, uint8_t{0x77});
    for (uint32_t i = 0; i < 3; ++i) {
        Memory::Write32(kHeapA + 0xA0 + 8 * i, ids[i]);
        Memory::Write32(kHeapA + 0xA4 + 8 * i, 0xB8 + 8 * i);
        Memory::Write32(kHeapA + 0xB8 + 8 * i, 0x0000CB00);
    }
    for (uint32_t fixed : {0u, 1u}) {
        const uint32_t bss = kHeapA + (fixed ? 0xC0 : 0x800);
        Require(OSLink_HLE(kHeapA, bss, fixed) == 1, "link with imports failed");
        Require(Memory::Read32(kHeapA + 0x24) == kHeapA + 0xB8 && Memory::Read32(kHeapA + 0x28) == kHeapA + 0xA0,
                "relocation metadata does not point into the guest copy");
        Require(Memory::Read32(kHeapA + 0x2C) == (fixed ? 8 : 24), "wrong import size");
        Require(Memory::Read32(kHeapA + 0xA4) == kHeapA + 0xB8 && Memory::Read32(kHeapA + 0xB8) == 0x0000CB00,
                "external relocation stream is not available");
        Require(Filled(bss, 0x20, 0) && Memory::Read8(bss + 0x20) == 0x77, "wrong guest bss clear");
        Require(OSUnlink_HLE(kHeapA) == 1, "unlink with imports failed");
        auto expected = kWithImports;
        if (fixed) BigEndian::Write32(expected.data() + 0x2C, 8);
        Require(std::equal(expected.begin(), expected.begin() + kTableEnd, Host(kHeapA, kTableEnd)),
                "unlink did not restore the retained import header");
        const uint32_t base = fixed ? kHeapA : 0;
        Require(Memory::Read32(kHeapA + 0xA4) == 0xB8 && Memory::Read32(kHeapA + 0xAC) == base + 0xC0 &&
                Memory::Read32(kHeapA + 0xB4) == base + 0xC8, "unlink should rebase only retained imports");
        Require(Filled(bss, 0x20, 0), "unlink modified reused relocation storage");
    }
}

void PutRecord(uint32_t pos, uint32_t word, uint32_t addend) {
    Memory::Write32(kHeapA + pos, word);
    Memory::Write32(kHeapA + pos + 4, addend);
}

void LoadConsumer() {
    LoadFile(kHeapA, kConsumerImage);
    Memory::Write32(kHeapA + 0x80, 0x48000001);
    Memory::Write32(kHeapA + 0x84, 0x40820001);
    Memory::Write32(kHeapA + 0x90, 0x12345678);
    Memory::Write32(kHeapA + 0x94, 0);
    PutRecord(0xA0, 9, 0xB8);
    PutRecord(0xA8, 17, 0x120);
    PutRecord(0xB0, 0, 0x128);
    PutRecord(0xB8, 0x0000CA01, 0);
    PutRecord(0xC0, 0x00000A01, 4);       // rel24 to code
    PutRecord(0xC8, 0x0000CA02, 0);
    PutRecord(0xD0, 0x00000103, 4);       // addr32 to bss
    PutRecord(0xD8, 0x0002CC00, 0);       // mark reference still advances the offset
    PutRecord(0xE0, 0x00020602, 0x8000);  // high adjusted and low halves
    PutRecord(0xE8, 0x00020402, 0x8000);
    PutRecord(0xF0, 0x0000CA03, 0);
    PutRecord(0xF8, 0x0000C900, 0);
    PutRecord(0x100, 0x00000101, 4);
    PutRecord(0x108, 0x0000CA01, 0);
    PutRecord(0x110, 0x00040B01, 8);       // rel14 to code
    PutRecord(0x118, 0x0000CB00, 0);
    PutRecord(0x120, 0x0000CB00, 0);
    PutRecord(0x128, 0x0000CB00, 0);
}

void TestGuardedProvider() {
    LoadConsumer();
    LoadFile(kHeapB, kImages[1]);
    const std::vector<uint8_t> provider(Host(kHeapB, kSize), Host(kHeapB, kSize) + kSize);
    const std::vector<uint8_t> consumer(Host(kHeapA, 0x130), Host(kHeapA, 0x130) + 0x130);
    const RelCodeRange text[] = {{kConsumer + 0x80, kConsumer + 0x90}};
    auto& supplier = kModules[1];
    auto& client = kModules[4];
    const auto previousSupplier = supplier;
    const auto previousClient = client;
    supplier.original = provider.data();
    supplier.originalSize = static_cast<uint32_t>(provider.size());
    client.original = consumer.data();
    client.originalSize = static_cast<uint32_t>(consumer.size());
    client.code = text;
    client.codeCount = 1;
    g_guarded = true;

    for (int pass = 0; pass < 2; ++pass) {
        Require(OSLink_HLE(kHeapA, kHeapA + 0x120, 1) == 1, "retained consumer did not link");
        Require(g_code.size() == 1 && BigEndian::Read32(g_code[0].expected.data()) == 0x48000001,
                "unresolved import was guarded as linked");
        Memory::Write32(kHeapA + 0xC4, 8);
        RequireThrows([] { OSLink_HLE(kHeapB, kHeapB + 0x800); }, "changed live relocation accepted");
        Memory::Write32(kHeapA + 0xC4, 4);
        Require(OSLink_HLE(kHeapB, kHeapB + 0x800) == 1, "verified provider did not link");
        Require(BigEndian::Read32(g_code[0].expected.data()) == kCall, "late import was not reflected");
        OSUnlink_HLE(kHeapB);
        Require(BigEndian::Read32(g_code[0].expected.data()) == 0x48000019, "unresolved branch was not reflected");
        OSUnlink_HLE(kHeapA);
        Require(g_code.empty(), "a released module remained executable");
    }
    supplier = previousSupplier;
    client = previousClient;
    g_guarded = false;
}

void TestProviderLifetime() {
    for (bool providerFirst : {false, true}) {
        LoadConsumer();
        LoadFile(kHeapB, kImages[1]);
        const auto linkProvider = [] {
            Require(OSLink_HLE(kHeapB, kHeapB + 0x800) == 1, "provider link failed");
        };
        if (providerFirst) linkProvider();
        Require(OSLink_HLE(kHeapA, kHeapA + 0x120, 1) == 1, "consumer link failed");
        Require(Memory::Read32(kConsumer + kBss) == 0, "initial link left a relocation in bss");
        Memory::Write32(kConsumer + 0x9C, 0xAABBCCDD);
        if (!providerFirst) {
            Require(Memory::Read32(kConsumer + 0x80) == 0x48000001 &&
                    Memory::Read32(kConsumer + 0x84) == 0x40820001 &&
                    Memory::Read32(kConsumer + 0x90) == 0x12345678 &&
                    Memory::Read32(kConsumer + 0x94) == 0, "absent provider was prelinked");
            linkProvider();
            Require(Memory::Read32(kConsumer + kBss) == kProvider + 0x84, "late bss relocation was lost");
        }
        Require(Memory::Read32(kConsumer + 0x80) == kCall &&
                Memory::Read32(kConsumer + 0x84) == kConditional &&
                Memory::Read32(kConsumer + 0x90) == kProvider + kBss + 4 &&
                Memory::Read32(kConsumer + 0x94) == 0x81A18190u, "provider references were not resolved");
        Memory::Write32(kConsumer + 0x80, kCall & ~1u);
        Require(OSUnlink_HLE(kHeapB) == 1, "provider unlink failed");
        Require(Memory::Read32(kConsumer + 0x80) == 0x48000018 &&
                Memory::Read32(kConsumer + 0x84) == 0x40820001 &&
                Memory::Read32(kConsumer + 0x90) == 0 && Memory::Read32(kConsumer + 0x94) == 0 &&
                Memory::Read32(kConsumer + kBss) == 0, "unloaded provider is still referenced");
        linkProvider();
        Require(Memory::Read32(kConsumer + 0x80) == (kCall & ~1u) &&
                Memory::Read32(kConsumer + 0x84) == kConditional &&
                Memory::Read32(kConsumer + 0x90) == kProvider + kBss + 4 &&
                Memory::Read32(kConsumer + 0x94) == 0x81A18190u &&
                Memory::Read32(kConsumer + 0x9C) == 0xAABBCCDD, "provider reload damaged live consumer data");
        std::fill_n(Host(kHeapA + 0x120, 0x20), 0x20, uint8_t{0x77});
        OSUnlink_HLE(kHeapA);
        Require(OSLink_HLE(kHeapA, kHeapA + 0x120, 1) == 1 && Memory::Read32(kConsumer + 0x80) == kCall,
                "fixed relink read discarded streams");
        OSUnlink_HLE(kHeapA);
        OSUnlink_HLE(kHeapB);
    }

    LoadConsumer();
    Memory::Write32(kHeapA + 0xD0, 0x000E0103);
    RequireThrows([] { OSLink_HLE(kHeapA, kHeapA + 0x120, 1); }, "cross-section import patch was accepted");
    Require(Memory::Read32(kHead) == 0 && Memory::Read32(kHeapA + 0xA4) == 0xB8,
            "bad import partially linked the module");
    LoadFile(kHeapB, kImages[1]);
    OSLink_HLE(kHeapB, kHeapB + 0x800);
    RequireThrows([] { OSLink_HLE(kHeapA, kHeapA + 0x120, 1); }, "bad import bypassed a loaded provider");
    Require(Memory::Read32(kTail) == kHeapB && Memory::Read32(kHeapA + 0xA4) == 0xB8,
            "bad import changed the provider list");
    OSUnlink_HLE(kHeapB);
}

void TestDetachedImports() {
    LoadFile(kHeapA, kWithImports);
    LoadFile(kHeapB, kWithImports);
    constexpr uint32_t delta = kHeapA - kHeapB;
    Memory::Write32(kHeapB + 0x24, delta + 0xB8);
    Memory::Write32(kHeapB + 0x28, delta + 0xA0);
    Memory::Write32(kHeapA + 0xA0, 9);
    Memory::Write32(kHeapA + 0xA4, delta + 0xB8);
    Memory::Write32(kHeapA + 0xA8, 13);
    Memory::Write32(kHeapA + 0xAC, delta + 0xC0);
    Memory::Write32(kHeapA + 0xB0, 0);
    Memory::Write32(kHeapA + 0xB4, delta + 0xC8);
    Memory::Write32(kHeapA + 0xB8, 0x0000CB00);
    for (int pass = 0; pass < 2; ++pass) {
        Require(OSLink_HLE(kHeapB, kHeapB + 0x800, 1) == 1, "detached link failed");
        Require(Memory::Read32(kHeapA + 0xA4) == kHeapA + 0xB8, "wrong detached stream address");
        if (!pass) std::fill_n(Host(kHeapA + 0xA8, 16), 16, uint8_t{0x77});
        Require(Filled(kHeapA + 0xA8, 16, 0x77), "relink touched discarded imports");
        OSUnlink_HLE(kHeapB);
        Require(Memory::Read32(kHeapB + 0x2C) == 8 && Memory::Read32(kHeapA + 0xA4) == delta + 0xB8 &&
                Filled(kHeapA + 0xA8, 16, 0x77), "unlink revived discarded imports");
    }

    Memory::Write32(kHeapA + 0xA0, 13);
    Require(OSLink_HLE(kHeapB, kHeapB + 0x800, 1) == 1, "self-only fixed link failed");
    std::fill_n(Host(kHeapA, kSize), kSize, uint8_t{0x77});
    OSUnlink_HLE(kHeapB);
    Require(Memory::Read32(kHeapB + 0x2C) == 0 && OSLink_HLE(kHeapB, kHeapB + 0x800, 1) == 1,
            "relink required a discarded file");
    OSUnlink_HLE(kHeapB);
    Require(Filled(kHeapA, kSize, 0x77), "empty import table touched the old file");
}

void TestLinkRequirements() {
    LoadFile(kHeapA + 4, kImages[0]);
    Require(OSLink_HLE(kHeapA + 4, kHeapA + 0x800) == 0, "misaligned module was linked");
    LoadFile(kHeapA, kImages[0]);
    Require(OSLink_HLE(kHeapA, kHeapA + 0x804) == 0, "misaligned bss was accepted");
    RequireThrows([] { OSLink_HLE(kHeapA, 0); }, "missing bss was accepted");
    Memory::Write32(kHeapA + 0x1C, 4);
    Require(OSLink_HLE(kHeapA, kHeapA + 0x800) == 0, "unsupported version was accepted");
    Memory::Write32(kHeapA + 0x1C, 2);
    Require(OSLink_HLE(kHeapA, kHeapA + 0x800, 1) == 0, "fixed link requires version 3");
    Memory::Write32(kHeapA + 0x1C, 3);
    Memory::Write32(kHeapA + kSections + 8, 0x85);
    RequireThrows([] { OSLink_HLE(kHeapA, kHeapA + 0x800); }, "changed section layout was accepted");
    Require(Memory::Read32(kHead) == 0 && Memory::Read32(kTail) == 0 && Memory::Read32(kHeapA + 0x10) == kSections,
            "failed link changed module state");
}

void TestFixedAddress() {
    LoadFile(kFixedHome, kImages[2]);
    RequireThrows([] { OSLink_HLE(kFixedHome, kFixedHome + 0x800); }, "bss at another address was accepted");
    OSLink_HLE(kFixedHome, kFixedHome + kBss);
    RequireLinked(kFixedHome, kFixedHome);
    OSUnlink_HLE(kFixedHome);
    LoadFile(kHeapA, kImages[2]);
    RequireThrows([] { OSLink_HLE(kHeapA, kFixedHome + kBss); }, "fixed module was accepted at another address");
}

void TestUnknownModules() {
    LoadFile(kHeapA, kImages[0]);
    Memory::Write32(kHeapA + 0x20, 0x40);
    RequireThrows([] { OSLink_HLE(kHeapA, 0); }, "another version of the module was accepted");
    Memory::Write32(kHeapA, 8);
    RequireThrows([] { OSLink_HLE(kHeapA, 0); }, "a module the translator never saw was accepted");
    Require(Memory::Read32(kHead) == 0, "a rejected module is on the list");
}

void LoadRso(uint32_t address, const RsoBytes& raw = kDiscA) {
    std::copy(raw.begin(), raw.end(), Host(address, raw.size()));
    Memory::Write32(address, 0x1234);
    Memory::Write32(address + 4, 0x5678);
}

void TestRso() {
    for (uint32_t mode : {0u, 1u, 2u}) {
        const uint32_t header = mode == 1 ? kHeapB : kHeapA;
        const uint32_t bss = header + 0x100;
        LoadRso(header);
        std::fill_n(Host(bss, 0x20), 0x20, uint8_t{0x77});
        std::fill_n(Host(kRsoHome, kSize), kSize, uint8_t{0x77});
        Require(RSOLocateObject_HLE(header, bss, mode) == 1, "rso locate failed");
        Require(Memory::Read32(header) == 0x1234 && Memory::Read32(header + 4) == 0x5678, "list links changed");
        for (uint32_t field : {0x0Cu, 0x10u, 0x30u, 0x38u, 0x40u, 0x48u, 0x4Cu, 0x54u})
            Require(Memory::Read32(header + field) == header + BigEndian::Read32(kImages[3].data() + field),
                    "rso metadata not relative to the loaded file");
        Require(Memory::Read32(header + 0x60) == kRsoHome + 0x80 && Memory::Read32(header + 0x68) == kRsoHome + 0x90 &&
                Memory::Read32(header + 0x70) == kRsoHome + kBss && Memory::Read8(header + 0x23) == 3, "rso sections");
        Require(Memory::Read32(header + 0x24) == kRsoHome + 0x80 && Memory::Read32(header + 0x28) == kRsoHome + 0x84 &&
                Memory::Read32(header + 0x2C) == kRsoHome + 0x98, "rso entry points");
        Require(Memory::Read32(header + 0xF0) == kRsoHome + 0x84 && Memory::Read32(header + 0xD0) == kRsoHome + 0x94,
                "rso relocation target");
        Require(Memory::Read32(header + 0xE0) == kRsoHome + 0x98, "rso unresolved import");
        Require(Memory::Read32(header + 0x34) == (mode ? 0u : 12u) && Memory::Read32(header + 0x3C) == 12,
                "rso relocation table discarded at wrong time");
        Require(Filled(kRsoHome + 0x80, 0x20, 0x22) && Filled(header + 0x80, 0x20, 0xEE), "rso linked data");
        Require(Filled(kRsoHome + kBss, 0x20, 0) && Filled(bss, 0x20, mode == 2 ? 0x77 : 0), "rso bss");
        RequireThrows([=] { RSOLocateObject_HLE(header, bss, mode); }, "rso located twice");
    }
    LoadRso(kHeapA);
    Require(RSOLocateObject_HLE(kHeapA, kHeapA + 0xF0, 1) == 1 && Filled(kHeapA + 0xF0, 0x20, 0),
            "rso bss could not reuse internal relocations");

    constexpr uint32_t buffer = 0x80504000;
    g_memory[buffer].resize(kEmptyInternal.size());
    LoadRso(buffer, kEmptyInternal);
    Require(RSOLocateObject_HLE(buffer, kHeapA + 0x100, 0) == 1 &&
            Memory::Read32(buffer + 0x30) == buffer + kEmptyInternal.size(), "empty table at end of rso");
}

void TestInvalidRso() {
    LoadRso(kHeapA, kDiscB);
    Require(RSOLocateObject_HLE(kHeapA, kHeapA + 0x100, 1) == 1, "same-layout rso not recognized");
    Require(Memory::Read32(kHeapA + 0x24) == kRsoHome + 0x180, "wrong same-layout rso");
    Require(Memory::Read32(kHeapA + 0xD0) == kRsoHome + 0x18F, "sda21 byte offset was not preserved");
    Require(Memory::Read32(kHeapA + 0xF0) == kRsoHome + 0x100 + kBss, "no-op record was not rebased");
    LoadRso(kHeapA, DiscRso(0xAA));
    const auto locate = [] { RSOLocateObject_HLE(kHeapA, kHeapA + 0x100, 1); };
    RequireThrows(locate, "unrecognized rso was accepted");
    LoadRso(kHeapA);
    Require(RSOLocateObject_HLE(kHeapA, 0, 3) == 0, "bad rso mode was accepted");
    RequireThrows([] { RSOLocateObject_HLE(kHeapA, 0, 1); }, "missing rso bss was accepted");
    LoadRso(kHeapA, kCrossSection);
    RequireThrows(locate, "rso relocation crossed a section boundary");
    for (const uint32_t field : {0x08u, 0x0Cu, 0x60u, 0xD0u, 0xE4u, 0xF0u}) {
        LoadRso(kHeapA);
        Memory::Write32(kHeapA + field, 0xFFFFFFFCu);
        RequireThrows(locate, "bad rso offset was accepted");
        Require(Memory::Read32(kHeapA + 0x10) == 0xA0, "bad rso was partially linked");
    }
}
} // namespace

namespace RecompMod {
bool CodeValidationEnabled() noexcept { return g_guarded; }
std::string_view CodeValidationName() noexcept { return "guard test"; }
void RegisterRsoObject(uint32_t, const RelModule&) {}
void CheckExecutableWrite(uint32_t address, size_t length, uint64_t) {
    CodeIndex index;
    for (auto& code : g_code) index.Add(code);
    index.Intersections(address, length, [](const auto&, uint32_t, size_t, size_t) {
        throw std::runtime_error("overlapping module");
    });
}
void RegisterExecutableRange(uint32_t start, uint32_t end, std::string name, uint32_t owner) {
    auto* live = Host(start, end - start);
    g_code.push_back({start, end, owner, std::move(name), live, {live, live + (end - start)}});
}
void UnregisterModuleCode(uint32_t owner) {
    std::erase_if(g_code, [&](const TranslatedCode& code) { return code.owner == owner; });
}
void ApplyLinkPatch(uint32_t address, const uint8_t* bytes, size_t length) {
    CodeIndex index;
    for (auto& code : g_code) index.Add(code);
    index.Intersections(address, length, [&](auto& code, uint32_t at, size_t offset, size_t size) {
        std::copy_n(bytes + (at - address), size, code.expected.data() + offset);
    });
    std::copy_n(bytes, length, Host(address, length));
}
} // namespace RecompMod

std::span<const RelModule> RelModules() { return kModules; }

uint8_t* Memory::GetPointer(uint32_t address, size_t length) { return Host(address, length); }
bool Memory::Contains(uint32_t address, size_t length) {
    for (const auto& [start, bytes] : g_memory)
        if (address >= start && address - start + length <= bytes.size()) return true;
    return false;
}
uint8_t MemoryInline::Read8Slow(uint32_t address) { return *Host(address, 1); }
uint32_t MemoryInline::Read32Slow(uint32_t address) { return BigEndian::Read32(Host(address, 4)); }
void MemoryInline::Write8Slow(uint32_t address, uint8_t value) { *Host(address, 1) = value; }
void MemoryInline::Write32Slow(uint32_t address, uint32_t value) { BigEndian::Write32(Host(address, 4), value); }

int main() {
    g_memory[0x80003000u].resize(0x1000);
    g_memory[kHeapA].resize(0x3000);
    g_memory[kRelHomes].resize(0x1000);
    try {
        Memory::Write32(kStringTable, 0x80400000u);
        TestLinkAndUnlink();
        TestLinkImports();
        TestProviderLifetime();
        TestDetachedImports();
        TestLinkRequirements();
        TestFixedAddress();
        TestUnknownModules();
        TestRso();
        TestInvalidRso();
        TestCodeCoverage();
        TestGuardedProvider();
        TestGuardedLink();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
