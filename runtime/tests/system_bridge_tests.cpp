#include "abi_bridge.h"
#include "guest_flat_memory.h"
#include "system_bridge.h"
#include "memory_slow_test_support.h"
#include "recomp_mod_loader.h"
#include "runtime_product.h"

#include <algorithm>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace {
CpuContext g_cpu{};
std::unordered_map<uint32_t, uint32_t> g_words;
std::vector<uint32_t> g_calls;
unsigned g_unwound = 0;
unsigned g_caught = 0;
bool g_invalidContext = false;
constexpr uint32_t kCtorBase = 0x80100000;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
struct UnwindCounter {
    ~UnwindCounter() { ++g_unwound; }
};
}

Memory::Config Memory::Config::WiiDefaults() { return {}; }
void Memory::Init(const Config&) { g_words.clear(); }
Memory::AccessViolation::AccessViolation(uint32_t address, size_t length, std::string_view reason)
    : std::runtime_error(std::string(reason)), address_(address), length_(length), reason_(reason) {}
bool Memory::Contains(uint32_t, size_t) { return false; }
uint8_t* Memory::GetPointer(uint32_t address, size_t length) {
    throw AccessViolation(address, length, "unmapped test memory");
}
uint32_t MemoryInline::Read32Slow(uint32_t address) {
    const auto found = g_words.find(address);
    if (found == g_words.end()) throw Memory::AccessViolation(address, 4, "unmapped test word");
    return found->second;
}
void MemoryInline::Write32Slow(uint32_t address, uint32_t value) { g_words[address] = value; }

void GuestFlat::ArmNullGuard() {}
bool GuestFlat::FirstNullDereference(NullDereference&) noexcept { return false; }

namespace RecompMod {
const std::vector<MemoryReservation>& MemoryReservations() {
    static const std::vector<MemoryReservation> empty;
    return empty;
}
uint32_t CurrentTranslatedExecutionAddress() noexcept { return 0; }
}
namespace RuntimeProduct {
const Descriptor& Active() noexcept {
    static const Descriptor descriptor{Kind::BaseGame, "test"};
    return descriptor;
}
}
extern "C" {
extern const uint8_t kMkwGuestRegion = 0;
extern const uint32_t kGuestMapSymbolCount = 2;
extern const uint32_t kGuestMapSymbolAddresses[] = {0x805C2C60, 0x805E889C};
extern const char* const kGuestMapSymbolNames[] = {"ControlLoader::Load", "MainLayout::Build"};
void InitializeDataSections() {
    for (const uint32_t start : {MKW_GADDR(80244DE0), MKW_GADDR(8088f400)}) {
        for (uint32_t i = 0; i < 6; ++i) g_words[start + 4 * i] = kCtorBase + 4 * i;
        g_words[start + 24] = 0;
        g_words[start + 28] = 0xffffffff;
        g_words[start + 32] = 0xdeadbeef;
    }
}
}
void InitializePersistentCpuContext() { g_cpu = {}; }
CpuContext& GetPersistentCpuContext() { return g_cpu; }
std::optional<TranslatedFunctionInfo> FindNearestTranslatedFunction(uint32_t) { return std::nullopt; }
const TranslatedFunctionInfo* TranslatedFunctionRegistry::FindByAddressPtr(uint32_t address) {
    static const TranslatedFunctionInfo info{kCtorBase, "test ctor"};
    return address >= kCtorBase && address < kCtorBase + 24 ? &info : nullptr;
}
void InvokeIndirectCpu(uint32_t address, CpuContext* cpu) {
    g_invalidContext |= cpu != &g_cpu || g_currentCpuContext != cpu ||
        cpu->gpr[1] != 0x81700000 || !g_suppressSehReporting || g_sehJumpTarget == nullptr;
    g_calls.push_back(address);
    cpu->gpr[1] = 0;
    const uint32_t index = (address - kCtorBase) / 4;
    if (index == 4) {
#ifdef _WIN32
        longjmp(*g_sehJumpTarget, 1);
#else
        siglongjmp(*g_sehJumpTarget, 1);
#endif
    }
    UnwindCounter counter;
    switch (index) {
    case 0: throw std::runtime_error("escaped constructor");
    case 1: throw Memory::AccessViolation(0xdeadbeef, 4, "escaped memory fault");
    case 2: throw 42;
    case 3:
        try { throw std::runtime_error("handled inside constructor"); }
        catch (const std::runtime_error&) { ++g_caught; }
        break;
    default: break;
    }
}

// Maps host buffers as guest pages through the slow page table, writing big-endian words.
struct GuestPages {
    std::vector<uint8_t> low = std::vector<uint8_t>(0x1000);
    std::vector<uint8_t> data = std::vector<uint8_t>(0x10000);
    GuestPages() {
        MemoryInline::g_pageTable[0x800] = {low.data(), static_cast<uint32_t>(low.size())};
        MemoryInline::g_pageTable[0x803] = {data.data(), static_cast<uint32_t>(data.size())};
    }
    ~GuestPages() {
        MemoryInline::g_pageTable[0x800] = {};
        MemoryInline::g_pageTable[0x803] = {};
    }
    void Put(uint32_t address, uint32_t value) {
        auto& page = (address >> 20) == 0x800 ? low : data;
        const uint32_t offset = address & 0xFFFFF;
        Require(offset + 4 <= page.size(), "test write outside the mapped page");
        for (int i = 0; i < 4; ++i) page[offset + i] = static_cast<uint8_t>(value >> (24 - 8 * i));
    }
};

size_t CountOccurrences(const std::string& text, const std::string& needle) {
    size_t count = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++count;
    return count;
}

void TestLayoutPanicControl() {
    GuestPages pages;
    CpuContext cpu{};
    cpu.gpr[1] = 0x80308DC8;
    pages.Put(0x80308DC8, 0x80308DE8);
    pages.Put(0x80308DE8, 0x80308E68);
    pages.Put(0x80308E6C, 0x805E8990);
    pages.Put(0x80308E68, 0x80308F38);
    pages.Put(0x80308F3C, 0x805C2D50);
    const std::string file = "RecognizePadWindow.brctr";
    std::copy(file.begin(), file.end(), pages.data.begin() + 0x8F40);
    Require(SystemBridge::LayoutPanicControl(&cpu) == file, "missing layout control");
    pages.Put(0x80308E6C, 0);
    Require(SystemBridge::LayoutPanicControl(&cpu).empty(), "unrelated caller identified as a layout");
    pages.Put(0x80308E6C, 0x805E8990);
    pages.Put(0x80308F40, 0);
    Require(SystemBridge::LayoutPanicControl(&cpu).empty(), "empty control name accepted");
    pages.Put(0x80308DE8, 0x80308DC8);
    Require(SystemBridge::LayoutPanicControl(&cpu).empty(), "invalid backchain accepted");
}

void TestMemoryExcerpts() {
    {
        GuestPages pages;
        CpuContext cpu{};
        cpu.gpr[1] = 0x80301008;
        pages.Put(0x80301008 + 0x8, 0x80302000);     // a stack slot pointing at an object
        cpu.gpr[5] = 0x80303004;                     // shares a window with r24
        cpu.gpr[7] = 0x80900000;                     // unmapped
        cpu.gpr[3] = 0x803013F0;                     // inside the stack block; its object runs past it
        pages.Put(0x803013F0 + 0x20, 0x80306000);
        cpu.gpr[24] = 0x80303000;                    // a list node: next at +0x4
        pages.Put(0x80303000, 0x80303000);
        pages.Put(0x80303004, 0x80304000);
        pages.Put(0x80304000, 0x4C696E6B);           // "Link"
        pages.Put(0x800000DC, 0x80305000);           // active thread queue head
        pages.Put(0x800000E4, 0x80305000);           // current thread
        pages.Put(0x80305000 + 0x2C8, 0x00020000);   // state RUNNING
        pages.Put(0x80305000 + 0x304, 0x80301400);
        pages.Put(0x80305000 + 0x308, 0x80300400);
        pages.Put(0x80300400, 0x12345678);           // overwritten stack guard
        pages.Put(0x80305000 + 0x2FC, 0x80305000);   // a list that loops

        std::ostringstream out;
        SystemBridge::WriteGuestMemoryExcerpts(out, &cpu);
        const std::string text = out.str();
        Require(text.find("== stack r1=0x80301008") != std::string::npos, "stack block missing");
        Require(text.find("80301000:") != std::string::npos && text.find("803013F0:") != std::string::npos &&
                text.find("80301400:") == std::string::npos, "stack block is not the 1 KiB at r1");
        Require(text.find("== 0x80302FE0-0x80303070 from r5 r24") != std::string::npos,
                "register windows were not shared");
        Require(text.find("sp+0x8") != std::string::npos, "stack pointer was not followed");
        Require(text.find("[r24+0x4]") != std::string::npos, "register object field was not followed");
        Require(text.find("from [r3+0x20]") != std::string::npos,
                "object of a register inside the stack block was not followed");
        Require(text.find("80304000: 4C696E6B") != std::string::npos && text.find("Link") != std::string::npos,
                "followed object bytes missing");
        Require(text.find("r7") == std::string::npos && text.find("80900000:") == std::string::npos,
                "unmapped pointer was dumped");
        Require(text.find("0x80305000 (current) state=2") != std::string::npos &&
                text.find("guard=12345678 (overwritten or unset)") != std::string::npos &&
                text.find("thread list loops back to 0x80305000") != std::string::npos,
                "thread list summary is wrong");
    }
    {
        GuestPages pages;
        CpuContext cpu{};
        cpu.gpr[1] = 0x80301000;
        for (uint32_t slot = 0; slot < 0x100; ++slot) pages.Put(0x80301000 + 4 * slot, 0x80302000 + 0x100 * slot);
        for (int reg = 3; reg < 32; ++reg) cpu.gpr[reg] = 0x80310000 - 0x100u * reg;
        std::ostringstream out;
        SystemBridge::WriteGuestMemoryExcerpts(out, &cpu);
        const std::string text = out.str();
        Require(text.find("[memory] 44 windows (limit 64)") != std::string::npos,
                "stack pointers were not capped below the window limit");
        Require(CountOccurrences(text, "\n== 0x") <= 64, "excerpt exceeded the window limit");
    }
    {
        GuestPages pages;
        CpuContext cpu{};
        cpu.gpr[3] = 0x80303000;
        cpu.gpr[4] = 0x80303040;                     // its window must still reach 0x803030A0
        std::ostringstream out;
        SystemBridge::WriteGuestMemoryExcerpts(out, &cpu);
        Require(out.str().find("== 0x80302FE0-0x803030A0 from r3 r4") != std::string::npos,
                "a pointer near a window's end lost its own bytes");
    }
    {
        GuestPages pages;
        CpuContext cpu{};
        pages.Put(0x800000DC, 0x80900000);           // queue head in unmapped memory
        std::ostringstream out;
        SystemBridge::WriteGuestMemoryExcerpts(out, &cpu);
        const std::string text = out.str();
        Require(text.find("0x80900000 state=unreadable prio=unreadable suspend=unreadable "
                          "stack=unreadable-unreadable") != std::string::npos &&
                text.find("sp=unreadable lr=unreadable srr0=unreadable") != std::string::npos &&
                text.find("next thread link unreadable") != std::string::npos,
                "unreadable thread fields were reported as values");
    }
    {
        CpuContext cpu{};
        cpu.gpr[1] = 0x80301000;
        std::ostringstream out;
        SystemBridge::WriteGuestMemoryExcerpts(out, &cpu);
        Require(out.str().find("is unmapped") != std::string::npos &&
                out.str().find("current unreadable") != std::string::npos &&
                out.str().find("thread list unreadable") != std::string::npos,
                "unmapped state was not reported");
    }
}

int main() {
    try {
        TestLayoutPanicControl();
        TestMemoryExcerpts();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::ostringstream log;
    auto* saved = std::cerr.rdbuf(log.rdbuf());
    try {
        CpuContext caller{};
        g_currentCpuContext = &caller;
        SystemBridge::Initialize();
        Require(!g_invalidContext, "constructor context or recovery target was not prepared");
        Require(g_calls.size() == 12, "a constructor failure skipped later constructors");
        for (size_t i = 0; i < g_calls.size(); ++i)
            Require(g_calls[i] == kCtorBase + 4 * (i % 6), "constructor ordering changed");
        Require(g_unwound == 10 && g_caught == 2, "C++ exceptions did not unwind or remain locally catchable");
        Require(!g_suppressSehReporting && g_sehJumpTarget == nullptr, "constructor recovery state leaked");
        Require(g_currentCpuContext == &caller, "constructor scope did not restore the caller context");
        Require(log.str().find("Executed 2 main DOL static constructors.") != std::string::npos &&
                log.str().find("Executed 2 static constructors.") != std::string::npos,
                "failed constructors were counted as successful");
        g_currentCpuContext = nullptr;
    } catch (const std::exception& error) {
        std::cerr.rdbuf(saved);
        std::cerr << error.what() << '\n' << log.str();
        return 1;
    }
    std::cerr.rdbuf(saved);
}
