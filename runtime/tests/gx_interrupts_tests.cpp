#include "../src/hle/gx/gx_interrupts.h"
#include "../src/hle/gx/gx_display_copy.h"
#include "abi_bridge.h"
#include "memory_slow_test_support.h"

#include <dolphin/gx/GXManage.h>

#include <array>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
constexpr uint32_t kHandlers = 0x80003040u;
constexpr uint32_t kContext = 0x80005000u;
constexpr uint32_t kTokenHandler = 0x80006000u;
constexpr uint32_t kFinishHandler = 0x80006004u;
constexpr uint32_t kBreakHandler = 0x80006008u;
std::array<uint8_t, Memory::kMem1Size> g_memory{};
GXDrawDoneCallback g_drawDone = nullptr;
using Events = std::vector<std::optional<uint16_t>>;
Events g_calls;
uint32_t g_interruptMask = 0;
bool g_ackBoth = false;
int g_breaks = 0;
bool g_finishOnToken = false;
bool g_finishOnBreak = false;
uint16_t g_tokenAtBreak = 0;
bool g_releaseAtBreak = false;
size_t g_callsAtBreak = 0;
GxDisplayCopy g_display;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void Token(CpuContext* cpu) {
    Require(cpu->gpr[3] == 0x12 && cpu->gpr[4] == kContext, "wrong token interrupt arguments");
    Require(cpu == TryGetCpuContext(), "interrupt context was not made current");
    const auto pe = Memory::Read32(GUEST_ADDRESS(__peReg));
    g_calls.push_back(Memory::Read16(pe + 0x0E));
    if (std::exchange(g_finishOnToken, false)) {
        g_drawDone();
        GxInterrupts::FinishDraw();
    }
    cpu->gpr[12] = 0xBAD;
    Memory::Write16(pe + 0x0A, Memory::Read16(pe + 0x0A) | (g_ackBoth ? 12 : 4));
}

void Finish(CpuContext* cpu) {
    Require(cpu->gpr[3] == 0x13 && cpu->gpr[4] == kContext, "wrong finish interrupt arguments");
    Require(cpu->gpr[12] != 0xBAD, "previous handler clobbered the next interrupt context");
    const auto pe = Memory::Read32(GUEST_ADDRESS(__peReg));
    Memory::Write16(pe + 0x0A, Memory::Read16(pe + 0x0A) | 8);
    g_calls.push_back(std::nullopt);
}

void BreakPoint(CpuContext* cpu) {
    Require(cpu->gpr[3] == 0x11 && cpu->gpr[4] == kContext, "wrong cp interrupt arguments");
    const auto cp = Memory::Read32(GUEST_ADDRESS(__cpReg));
    Require(Memory::Read16(cp) & 0x10, "missing breakpoint status");
    g_tokenAtBreak = GxInterrupts::LastToken();
    // like the sdk, which leaves the breakpoint itself on
    Memory::Write16(cp + 2, Memory::Read16(cp + 2) & ~0x20);
    if (g_releaseAtBreak) Memory::Write16(cp + 2, Memory::Read16(cp + 2) & ~2);
    g_callsAtBreak = g_calls.size();
    ++g_breaks;
    if (std::exchange(g_finishOnBreak, false)) {
        g_drawDone();
        GxInterrupts::FinishDraw();
    }
}

void CheckFirstSelection(CpuContext* cpu) {
    constexpr uint32_t front = 0x80400000, back = 0x80500000;
    const int before = g_breaks;
    g_calls.clear();
    g_display.Copy({front});
    g_display.Copy({back});
    g_display.Latch(false);
    g_display.Select(front);
    Require(!g_display.ReplacingImplicitBuffer(), "unflushed selection affected the fifo");
    g_display.ConfigureMode(VI_TVMODE_NTSC_PROG, VI_NTSC);
    g_display.Flush();
    GxInterrupts::PostToken(27);
    GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x81234100, 0x23));
    GxInterrupts::PostToken(28);
    const auto cp = Memory::Read32(GUEST_ADDRESS(__cpReg));
    Require(GxInterrupts::LastToken() == 27 && (Memory::Read16(cp) & 0x10) && g_breaks == before,
            "polling before vi latched did not see the stopped gpu");
    Require(GxInterrupts::Process(cpu) && g_calls == Events{27} && g_breaks == before,
            "breakpoint saw the inferred front buffer or blocked earlier work");
    g_display.Latch(true);
    Require(g_display.current.frameBuffer == back && !GxInterrupts::Process(cpu) && GxInterrupts::LastToken() == 27,
            "fifo advanced before the first field latched");
    g_display.Latch(false);
    g_releaseAtBreak = true;
    Require(g_display.current.frameBuffer == front && GxInterrupts::Process(cpu) && g_breaks == before + 1 &&
                g_callsAtBreak == 1 && g_calls == Events{27, 28},
            "first selection did not release the breakpoint and following token in order");

    g_display.Select(back);
    g_display.Flush();
    GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x81234120, 0x23));
    Require(GxInterrupts::Process(cpu) && g_breaks == before + 2, "ordinary flip delayed the next breakpoint");
    g_display = {};
    g_display.Copy({front});
    g_display.Select(back);
    g_display.Flush();
    Require(g_display.ReplacingImplicitBuffer(), "missing startup flip for draw finish");
    GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x81234140, 0x23));
    GxInterrupts::PostToken(29);
    GxInterrupts::Process(cpu);
    Require(g_breaks == before + 2 && GxInterrupts::LastToken() == 28, "callback beat the pending flip");
    GxInterrupts::FinishDraw();
    Require(g_tokenAtBreak == 28, "resumed breakpoint saw a later token before releasing the gpu");
    Require(g_breaks == before + 3 && g_calls == Events{27, 28, 29, std::nullopt} && !GxInterrupts::Process(cpu),
            "explicit draw finish did not release the startup breakpoint");
    g_calls.clear();
    GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x81234160, 0x23));
    GxInterrupts::Process(cpu);
    g_finishOnBreak = true;
    g_drawDone();
    GxInterrupts::FinishDraw();
    Require(g_breaks == before + 4 && g_calls == Events{std::nullopt, std::nullopt} && !GxInterrupts::Process(cpu),
            "nested draw wait in a delayed breakpoint duplicated a finish");
    g_display = {};
    g_releaseAtBreak = false;
}
} // namespace

bool VI_HLE_ReplacingImplicitBuffer() {
    return g_display.ReplacingImplicitBuffer();
}

bool OS_HLE_InterruptMasked(uint32_t mask) {
    return (g_interruptMask & mask) != 0;
}

GXDrawDoneCallback GXSetDrawDoneCallback(GXDrawDoneCallback callback) {
    return std::exchange(g_drawDone, callback);
}

const TranslatedFunctionInfo* TranslatedFunctionRegistry::FindByAddressPtrSlow(uint32_t address) {
    static const TranslatedFunctionInfo token{.address = kTokenHandler, .rawCpuInvoker = Token};
    static const TranslatedFunctionInfo finish{.address = kFinishHandler, .rawCpuInvoker = Finish};
    static const TranslatedFunctionInfo breakpoint{.address = kBreakHandler, .rawCpuInvoker = BreakPoint};
    if (address == kTokenHandler) return &token;
    if (address == kFinishHandler) return &finish;
    if (address == kBreakHandler) return &breakpoint;
    return nullptr;
}

CpuContext& GetPersistentCpuContext() {
    static CpuContext cpu{};
    return cpu;
}
uint32_t FilterScnRendererPathMaskOption(uint32_t mask) noexcept { return mask; }
void RuntimeCrash::FatalMissingGuestTarget(uint32_t, CpuContext*) noexcept { std::abort(); }

bool Memory::Contains(uint32_t address, size_t length) {
    const auto offset = address - kMem1CachedBase;
    return offset < g_memory.size() && length <= g_memory.size() - offset;
}

uint8_t* Memory::GetPointer(uint32_t address, size_t length) {
    Require(Contains(address, length), "unmapped guest address");
    return g_memory.data() + (address - kMem1CachedBase);
}

uint16_t MemoryInline::Read16Slow(uint32_t addr) { return BigEndian::Read16(Memory::GetPointer(addr, 2)); }
uint32_t MemoryInline::Read32Slow(uint32_t addr) { return BigEndian::Read32(Memory::GetPointer(addr, 4)); }
void MemoryInline::Write16Slow(uint32_t addr, uint16_t value) { BigEndian::Write16(Memory::GetPointer(addr, 2), value); }
void MemoryInline::Write32Slow(uint32_t addr, uint32_t value) { BigEndian::Write32(Memory::GetPointer(addr, 4), value); }

int main() {
    try {
        CpuContext cpu{};
        GxInterrupts::Init();
        Require(g_drawDone && !GxInterrupts::Process(&cpu), "expected an idle queue and a draw-done callback");
        const auto pe = Memory::Read32(GUEST_ADDRESS(__peReg));
        const auto control = pe + 0x0A;
        Require(Memory::Read16(control) == 3, "missing pe interrupt enables");

        GxInterrupts::PostToken(1);
        g_drawDone();
        GxInterrupts::Process(&cpu);
        Require(g_calls.empty() && !GxInterrupts::Process(&cpu), "unhandled interrupts were not discarded");

        Memory::Write32(0x800000D4u, kContext);
        Memory::Write32(kHandlers + 4 * 0x12, kTokenHandler);
        Memory::Write32(kHandlers + 4 * 0x13, kFinishHandler);
        GxInterrupts::PostToken(0xABCD);
        g_drawDone();
        GxInterrupts::PostToken(0);
        Require(GxInterrupts::Process(&cpu), "pending interrupts were missed");
        Require(g_calls == Events{0xABCD, std::nullopt, 0}, "wrong tokens or interrupt order");
        Require(cpu.gpr[3] == 0 && cpu.gpr[4] == 0 && cpu.gpr[12] == 0, "interrupted registers changed");
        Require(Memory::Read16(control) == 3, "write-only acknowledgements leaked into pe control");
        Require(!GxInterrupts::Process(&cpu), "queue was not drained");

        g_calls.clear();
        GxInterrupts::PostToken(7);
        GxInterrupts::FinishDraw();
        Require(g_calls == Events{7, std::nullopt}, "expected one finish after the token");
        Require(!GxInterrupts::Process(&cpu), "synthesized finish still pending");

        g_calls.clear();
        g_drawDone();
        GxInterrupts::PostToken(8);
        GxInterrupts::FinishDraw();
        Require(g_calls == Events{std::nullopt, 8}, "queued finish was lost, repeated or reordered");
        Require(!GxInterrupts::Process(&cpu), "queued finish still pending");

        g_calls.clear();
        Memory::Write16(control, 2);
        GxInterrupts::PostToken(9);
        GxInterrupts::PostToken(10);
        g_drawDone();
        GxInterrupts::Process(&cpu);
        Require(g_calls == Events{std::nullopt}, "masked token interrupted or finish was blocked");
        Require(Memory::Read16(pe + 0x0E) == 10 && GxInterrupts::LastToken() == 10, "masked token was not readable");
        Require(!GxInterrupts::Process(&cpu), "masked interrupt kept the guest busy");
        Memory::Write16(control, 3);
        Require(GxInterrupts::Process(&cpu) && g_calls == Events{std::nullopt, 10}, "wrong unmasked token");
        Require(!GxInterrupts::Process(&cpu), "unmasked token repeated");

        g_calls.clear();
        Memory::Write16(control, 1);
        g_drawDone();
        GxInterrupts::PostToken(11);
        GxInterrupts::Process(&cpu);
        Require(g_calls == Events{11}, "masked finish interrupted or token was blocked");
        Memory::Write16(control, 3 | 8);
        Require(!GxInterrupts::Process(&cpu) && g_calls == Events{11}, "acknowledged finish was delivered");
        Require(Memory::Read16(control) == 3, "finish acknowledgement stayed set");

        g_calls.clear();
        Memory::Write16(control, 0);
        GxInterrupts::PostToken(15);
        g_drawDone();
        GxInterrupts::Process(&cpu);
        Require(g_calls.empty(), "disabled pe interrupts were delivered");
        g_ackBoth = true;
        Memory::Write16(control, 3);
        GxInterrupts::Process(&cpu);
        g_ackBoth = false;
        Require(g_calls == Events{15} && !GxInterrupts::Process(&cpu), "token acknowledgement missed pending finish");

        g_calls.clear();
        g_interruptMask = 0x2000;
        GxInterrupts::PostToken(16);
        g_drawDone();
        GxInterrupts::Process(&cpu);
        Require(g_calls == Events{std::nullopt}, "wrong os token mask");
        g_interruptMask = 0x1000;
        GxInterrupts::FinishDraw();
        Require(g_calls == Events{std::nullopt, 16}, "wrong os finish mask");
        g_interruptMask = 0;
        Require(GxInterrupts::Process(&cpu) && g_calls == Events{std::nullopt, 16, std::nullopt},
                "masked draw finish lost");
        Require(!GxInterrupts::Process(&cpu), "unmasked finish repeated");

        Memory::Write32(kHandlers + 4 * 0x11, kBreakHandler);
        g_interruptMask = 0x4000;
        GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x81234000, 0x23));
        GxInterrupts::Process(&cpu);
        Require(g_breaks == 0 && !GxInterrupts::Process(&cpu), "masked breakpoint was delivered");
        g_interruptMask = 0;
        Require(GxInterrupts::Process(&cpu) && g_breaks == 1, "masked breakpoint lost");
        g_interruptMask = 0x4000;
        GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x81234020, 0x23));
        GxInterrupts::Process(&cpu);
        GxInterrupts::ArmBreakPoint(0x81234040, 0x23);
        g_interruptMask = 0;
        Require(!GxInterrupts::Process(&cpu) && g_breaks == 1, "superseded breakpoint was delivered");

        g_calls.clear();
        GxInterrupts::PostToken(20);
        GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x81234060, 0x23));
        GxInterrupts::PostToken(21);
        Require(GxInterrupts::LastToken() == 20, "token behind a breakpoint was readable");
        Require(GxInterrupts::Process(&cpu) && g_calls == Events{20} && g_breaks == 2, "gpu ran past the breakpoint");
        Require(!GxInterrupts::Process(&cpu), "stopped gpu kept the guest busy");
        const auto cp = Memory::Read32(GUEST_ADDRESS(__cpReg));
        Require(GxInterrupts::LastToken() == 20 && (Memory::Read16(cp) & 0x10), "the handler released the gpu");
        const auto next = GxInterrupts::ArmBreakPoint(0x81234080, 0x23);
        Require(!(Memory::Read16(cp) & 0x10), "moved breakpoint still reported the previous stop");
        GxInterrupts::ReachBreakPoint(next);
        GxInterrupts::PostToken(22);
        Require(GxInterrupts::LastToken() == 21, "moving the breakpoint did not release its token");
        Memory::Write16(cp + 2, Memory::Read16(cp + 2) & ~0x22);
        Require(GxInterrupts::LastToken() == 22 && !(Memory::Read16(cp) & 0x10),
                "disabling the breakpoint did not release its token");
        Require(GxInterrupts::Process(&cpu) && g_calls == Events{20, 21, 22}, "released tokens were lost");
        GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x812340A0, 0x23));
        GxInterrupts::PostToken(23);
        GxInterrupts::FinishDraw();
        Require(g_calls == Events{20, 21, 22, 23, std::nullopt}, "finished draw left tokens behind");

        g_calls.clear();
        g_finishOnToken = true;
        GxInterrupts::PostToken(24);
        GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x812340C0, 0x23));
        GxInterrupts::PostToken(25);
        GxInterrupts::Process(&cpu);
        Require(g_calls == Events{24, 25, std::nullopt} && g_callsAtBreak == 1,
                "draw wait in a token handler overtook the breakpoint");
        Require(!GxInterrupts::Process(&cpu), "nested draw wait left pending events");

        g_calls.clear();
        g_interruptMask = 0x4000;
        GxInterrupts::ReachBreakPoint(GxInterrupts::ArmBreakPoint(0x812340E0, 0x23));
        GxInterrupts::PostToken(26);
        GxInterrupts::Process(&cpu);
        Require(g_calls.empty(), "token passed a masked breakpoint");
        g_interruptMask = 0;
        g_releaseAtBreak = true;
        Require(GxInterrupts::Process(&cpu) && g_calls == Events{26}, "unmasked handler did not release its token");
        g_releaseAtBreak = false;

        CheckFirstSelection(&cpu);

        g_calls.clear();
        GxInterrupts::PostToken(12);
        g_drawDone();
        GxInterrupts::Init();
        Require(!GxInterrupts::Process(&cpu) && g_calls.empty(), "pending interrupts survived reinitialization");
        Require(GxInterrupts::LastToken() == 0 && Memory::Read16(pe + 0x0E) == 0, "stale token after reinitialization");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
