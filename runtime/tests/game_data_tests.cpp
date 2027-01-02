// reads the made-up files in tests/game_data. the translator's tests write the same bytes.
#include "abi_bridge.h"
#include "game_data.h"
#include "guest_abi/guest_symbols.h"
#include "isa/big_endian.h"
#include "memory.h"
#include "recomp_mod_loader.h"
#include "rel_modules.h"
#include "runtime_product.h"

#include <cstdio>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if defined(MKW_TEST_WITHOUT_PROLOG)
template <> const uint32_t GuestSymbol<"RelProlog">::address = kMissingGuestSymbols;
#else
template <> const uint32_t GuestSymbol<"RelProlog">::address = 0x80510080u;
#endif

namespace {

// the calls mod_data.cpp makes, some of them from before main
struct Calls {
    std::vector<std::string> log;
    RecompMod::InitializerFn memory = nullptr;
    RecompMod::InitializerFn postRel = nullptr;
    int memoryRuns = 0;
};

Calls& Recorded() {
    static Calls calls;
    return calls;
}

CpuContext g_cpu{};
std::vector<std::pair<uint32_t, uint32_t>> g_invoked;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::string Hex(uint32_t value) {
    char text[16];
    std::snprintf(text, sizeof(text), "%08X", value);
    return text;
}

void Log(std::string entry) { Recorded().log.push_back(std::move(entry)); }

uint8_t* Guest(uint32_t address) {
    static std::map<uint32_t, std::vector<uint8_t>> pages;
    auto& page = pages[address & ~0xFFFu];
    page.resize(0x1000);
    return page.data() + (address & 0xFFFu);
}

} // namespace

bool Memory::Contains(uint32_t address, size_t) { return address >= 0x80000000u; }
uint8_t* Memory::GetPointer(uint32_t address, size_t length) {
    Require((address & 0xFFFu) + length <= 0x1000u, "the test memory has separate pages");
    return Guest(address);
}
uint32_t Memory::Read32(uint32_t address) { return BigEndian::Read32(GetPointer(address, 4)); }

void InitializePersistentCpuContext() { g_cpu = {}; }
CpuContext& GetPersistentCpuContext() { return g_cpu; }
void InvokeIndirectCpu(uint32_t target, CpuContext* cpu) {
    g_invoked.emplace_back(target, cpu->gpr[3]);
    cpu->gpr[3] = 1;
}

namespace RecompMod {
void EnableCodeValidation(std::string name) { Log("validate " + name); }
void RegisterMemoryInitializer(InitializerFn fn) { Recorded().memory = fn; }
void RunMemoryInitializers() { ++Recorded().memoryRuns; }
void RegisterPostRelInitializer(InitializerFn fn) { Recorded().postRel = fn; }
void RegisterExecutableRange(uint32_t start, uint32_t end, std::string name, uint32_t) {
    Log("code " + Hex(start) + " " + Hex(end) + " " + name);
}
void RegisterMemoryReservation(uint32_t start, uint32_t end, std::string name) {
    Log("reserve " + Hex(start) + " " + Hex(end) + " " + name);
}
} // namespace RecompMod

namespace {

void TestGame() {
    Require(std::string_view(kGame.id) == "TEST01" && kGame.Code() == 0x54455354u && kGame.entryPoint == 0x80004000u &&
                kGame.stackTop == 0x80400000u && kGame.sdaBase == 0x80300000u && kGame.sda2Base == 0x80310000u,
            "game info");
    Require(std::string_view(kMkwSetupVersion) == "1.2.3", "setup version");

    InitializeDataSections();
    Require(Memory::Read32(0x80004000u) == 0x60000000u && Memory::Read32(0x80004004u) == 0x4E800020u, "dol code");
    Require(Memory::Read32(0x80008000u) == 0x01020300u, "dol data");
    Require(Memory::Read32(0x80510080u) == 0x4E800020u && Memory::Read32(0x80510084u) == 7u, "module");
}

void TestModules() {
    const auto modules = RelModules();
    Require(modules.size() == 1, "module count");
    const RelModule& module = modules[0];
    Require(module.id == 3 && module.home == 0x80510000u && module.bss == 0x805100A0u && module.end == 0x805100C0u &&
                module.rsoSize == 0 && !module.Floating(),
            "module fields");
    Require(BigEndian::Read32(module.image + 0x80) == 0x4E800020u, "module image");
    Require(module.codeCount == 1 && module.code[0].start == 0x80510080u && module.code[0].end == 0x80510084u,
            "module code");
    Require(module.originalSize == 0x88 && BigEndian::Read32(module.original) == 3, "the module as it is on the disc");
}

void TestSymbols() {
    Require(MissingGuestSymbolName(0x80004000u) == nullptr, "a known address has no missing name");
    Require(std::string_view(MissingGuestSymbolName(0xF0000010u)) == "OS::Missing", "missing symbol with an offset");
    Require(std::string_view(MissingGuestSymbolName(0xF0010000u)) == "OS::Other", "second missing symbol");

    const auto copies = GuestSymbolCopies();
    Require(copies.size() == 1 && std::string_view(copies[0].name) == "OS::Run" && copies[0].address == 0x80004020u,
            "symbol copies");

    uint32_t start = 0;
    Require(GuestMapSymbolFloor(0x80003FFCu, &start) == nullptr, "nothing below the first symbol");
    Require(std::string_view(GuestMapSymbolFloor(0x8000400Cu, &start)) == "__start" && start == 0x80004000u, "floor");
    Require(std::string_view(GuestMapSymbolFloor(0x80004020u, &start)) == "OS::Run" && start == 0x80004020u, "exact symbol");
    Require(GuestMapSymbolFloor(0x80014020u, &start) == nullptr, "an address far behind the last symbol");

    Require(IsNativeDisabled(0x80004010u) && IsNativeDisabled(0x80004020u) && !IsNativeDisabled(0x80004014u),
            "disabled natives");
}

void TestMod() {
    const auto& product = RuntimeProduct::Active();
    Require(product.kind == RuntimeProduct::Kind::RetroRewind && product.displayName == "Retro Rewind", "product");
    Require(product.requiredDiscFiles.size() == 2 && product.requiredDiscFiles[1] == "/UIAssets.szs", "required files");

    auto& calls = Recorded();
    Require(calls.log == std::vector<std::string>{"validate Test pack", "reserve 80001800 80002000 pack \xC3\xA9"},
            "registrations before main");
    Require(calls.memory && calls.postRel, "initializers");

    calls.log.clear();
    calls.memory();
    // the branch keeps the other bits of its instruction, and the last patch does not match
    Require(Memory::Read32(0x80001800u) == 0x48000011u, "masked patch");
    Require(Memory::Read32(0x80001804u) == 0x11CD0000u, "ordered patches on top of zeroed bytes");
    Require(calls.log == std::vector<std::string>{"code 80001800 80001808 code"}, "code ranges");

    // an empty entry of the constructor table is skipped
    BigEndian::Write32(Memory::GetPointer(0x80001808u, 4), 0);
    BigEndian::Write32(Memory::GetPointer(0x8000180Cu, 4), 0x80002468u);
    calls.postRel();
    Require(g_invoked == std::vector<std::pair<uint32_t, uint32_t>>{{0x80002468u, 0u}, {0x80003000u, 5u}},
            "constructors and then the initializer");
}

void TestStartup() {
#if defined(MKW_TEST_WITHOUT_PROLOG)
    bool refused = false;
    try {
        ApplyStartupModData();
    } catch (const std::runtime_error& error) {
        refused = std::string_view(error.what()).starts_with("Test pack");
    }
    Require(refused, "a mod that waits for modules needs a game that has them");
#else
    ApplyStartupModData();
#endif
    Require(Recorded().memoryRuns == 0, "a mod that patches modules waits for them");
}

} // namespace

int main() {
    try {
        TestGame();
        TestModules();
        TestSymbols();
        TestMod();
        TestStartup();
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << std::endl;
        return 1;
    }
    std::cout << "game data tests passed" << std::endl;
}
