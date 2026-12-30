#include "dsp/execute.h"
#include "ax_dsp.h"
#include "dsp_task.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <iterator>

namespace WiiDsp {

// si @0xffcb, 2 followed by iar $ar0 and halt, padded with zeroes
constexpr u32 CompiledImageId = 0x6111080f;

unsigned RunCompiled(Core& c, unsigned budget) {
    if (!budget || c.imageId != CompiledImageId) return 0;
    if (c.pc == 0 && c.iram[0] == 0x16cb)
        ExecuteFixed<0x16cb>(c);
    else if (c.pc == 2 && c.iram[2] == 0x0008)
        ExecuteFixed<0x0008>(c);
    else
        return 0;
    return 1;
}

} // namespace WiiDsp

namespace {
using namespace WiiDsp;

void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "dsp test failed: %s\n", message);
        std::exit(1);
    }
}

struct TestHost final : Host {
    Core core;
    std::array<u8, 4> memory{};
    unsigned accesses{}, faults{}, interrupts{};

    TestHost() { core.host = this; }
    u8 Read(u32 address) override { ++accesses; return memory.at(address); }
    void Write(u32 address, u8 value) override { ++accesses; memory.at(address) = value; }
    void Fault(const char*) override { ++faults; }
    void Interrupt() override { ++interrupts; }
};

void BootAndMail() {
    struct Task final : AxDspHle::DspTask {
        std::array<u8, 14> program{0x16, 0xfc, 0xdc, 0xd1, 0x16, 0xfd, 0, 0,
                                   0x16, 0xfb, 0, 1, 0, 0x21};
        u8 Read(u32 address) override { return program.at(address); }
        void Write(u32, u8) override { Check(false, "unexpected host write"); }
        void Fault(const char* msg) override { Check(false, msg); }
        bool loaded = false;
        void Program(u32, bool compiled) override { loaded = !compiled; }
        u16 FirstMail() { return m_core.r[4]; }
        u32 CurrentMail() { return m_core.cpuMail; }
    } task;
    task.Reset();
    Check(task.Run(4096) < 4096 && task.ReadMail() == 0x8071feed, "rom ready and idle");
    task.SendMail(0x80f3a001);
    task.SendMail(0x80001234);
    task.Run(128);
    Check(task.CurrentMail() == 0x80001234, "pending mail delivered after first command");
    task.Run(128);
    Check(!task.CpuMailFull() && task.FirstMail() == 0x8000, "rom consumed both mails");
    Check(!task.Boot(0, 0, 0, 0) && !task.Boot(0, 1, 0, 0) && !task.Boot(0, 4, 4095, 0),
          "reject invalid uploads");
    Check(task.Boot(0, 14, 16, 16) && task.loaded, "rom uploads program and enters fallback");
    Check(task.InterruptPending(), "interrupt latched");
    task.AcknowledgeInterrupt();
    Check(!task.InterruptPending() && task.ReadMail() == 0xdcd10000, "ack preserves mail");
}

void InstructionReload() {
    TestHost host;
    auto& c = host.core;
    c.iram = {0x16cb, 2, 0x0008, 0x0021};
    c.imageId = c.ImageId();
    Check(c.imageId == CompiledImageId, "big-endian instruction image id");
    host.memory = {0, 9}; // replace iar $ar0 with iar $ar1
    c.Store(0xffc9, 2);
    c.Store(0xffcd, 2);
    Check(Step(c) && c.pc == 2, "compiled dma instruction");
    Check(c.codeVersion == 1 && c.imageId != CompiledImageId && c.imageId == c.ImageId(),
          "instruction dma invalidates the compiled image");
    Check(!Step(c) && c.r[0] == 0 && c.r[1] == 1, "fallback executes the replacement");

    c.pc = 0;
    host.memory[1] = 8;
    Check(!Step(c) && c.imageId == CompiledImageId, "fallback dma restores the known image");
    Check(Step(c) && c.r[0] == 1, "resume compiled execution");
    Check(Run(c, 8) == 1 && c.pc == 3 && (c.control & 4) && !host.faults, "halt stops dispatch");
}

void Loops() {
    TestHost host;
    auto& c = host.core;
    c.iram = {
        0x1102, 4, 0x1003, 0x0008, 0x0009, // repeat (three iar $ar0, one iar $ar1) twice
        0x1000, 0x0082, 0xabcd, 0x0021,    // skip a two-word lri
    };
    c.imageId = c.ImageId();
    Check(Run(c, 4) == 4 && c.pc == 3 && c.r[0] == 2, "pause inside nested loop");
    Check(Run(c, 20) == 9 && c.pc == 8 && c.r[0] == 6 && c.r[1] == 2 && !c.r[2],
          "resume loops and skip zero iterations");
    Check(c.sp == std::array<u8, 4>{} && !host.faults, "loop stacks restored");
}

void Interrupts() {
    TestHost host;
    auto& c = host.core;
    c.iram[0] = 0x16fb; // request a host interrupt
    c.iram[1] = 1;
    c.iram[14] = 0x0008;
    c.iram[15] = 0x02ff; // rti
    const auto status = c.r[19];
    c.r[19] &= ~0x0800;
    c.ExternalInterrupt();
    Check((c.control & 2) && !c.exceptions, "masked external interrupt stays pending");
    c.r[19] = status;
    Check(Run(c, 1) == 1 && c.pc == 15 && c.r[0] == 1 && !(c.r[19] & 0x0800),
          "enter external interrupt vector");
    Check(!(c.control & 2), "accepted external interrupt clears the request");
    Check(Run(c, 1) == 1 && c.pc == 0 && c.r[19] == status, "return from interrupt");
    Check(Run(c, 8) == 1 && c.irq && host.interrupts == 1 && c.pc == 2,
          "host interrupt ends the run");
    Check(Run(c, 1) == 0 && !host.faults, "wait for host acknowledgement");
}

void InterruptsInsideLoops() {
    TestHost host;
    auto& c = host.core;
    c.iram[14] = 0x0009; // iar $ar1
    c.iram[15] = 0x02ff; // rti

    c.iram[0] = 0;
    c.iram[1] = 0x1305; // enable external interrupts
    c.iram[2] = 0x0008; // iar $ar0
    c.r[19] &= ~0x0800;
    c.ExternalInterrupt();
    Check(Run(c, 3) == 3 && c.pc == 15 && c.r[1] == 1 && !c.r[0] && c.r[12] == 2,
          "pending interrupt taken right after the program enables it");

    c.pc = 0;
    c.r[1] = 0;
    c.r[19] |= 0x0800;
    c.sp = {};
    c.iram[0] = 0x1003; // repeat iar $ar0 three times
    c.iram[1] = 0x0008;
    c.iram[2] = 0x0021;
    Check(Run(c, 2) == 2 && c.r[0] == 1, "pause inside a single instruction loop");
    c.ExternalInterrupt();
    Check(Run(c, 16) == 5 && c.pc == 2 && c.r[0] == 3 && c.r[1] == 1, "loop continues after the interrupt");
    Check(c.sp == std::array<u8, 4>{} && !host.faults, "interrupt restores the loop stacks");
}

void EmptyBlockLoop() {
    TestHost host;
    auto& c = host.core;
    // the last word of the block is an operand that looks like a two-word lri.
    c.iram = {0x1100, 3, 0x00e0, 0x0080, 0x0008, 0x0021};
    Check(Run(c, 8) == 3 && c.pc == 5 && c.r[0] == 1 && !host.faults, "empty block ends after its last word");
}

void WaitInDataMemory() {
    struct Task final : AxDspHle::DspTask {
        u8 Read(u32) override { return 0; }
        void Write(u32, u8) override {}
        void Fault(const char* msg) override { Check(false, msg); }
        void Load() {
            Reset();
            m_core.pc = 0;
            // poll @0x10, then raise a host interrupt and halt
            const u16 program[]{0x00de, 0x0010, 0xb100, 0x0295, 0, 0x16fb, 1, 0x0021};
            const u16 handler[]{0x0e01, 0x00fe, 0x0010, 0x02ff}; // @0x10 = 1
            std::copy(std::begin(program), std::end(program), m_core.iram.begin());
            std::copy(std::begin(handler), std::end(handler), m_core.iram.begin() + 0x20);
            m_core.iram[14] = 0x029f;
            m_core.iram[15] = 0x20;
        }
    } task;
    task.Load();
    Check(task.Run(100'000) < 512 && !task.InterruptPending(), "polling its own memory counts as idle");
    task.AssertInterrupt();
    Check(task.InterruptRequested(), "cpu interrupt waits for the dsp");
    task.Run(100'000);
    Check(!task.InterruptRequested() && task.InterruptPending() && task.Halted(), "cpu interrupt ends the wait");
}

void BoundedDma() {
    TestHost host;
    auto& c = host.core;
    host.memory = {0xab, 0xcd};
    c.Store(0xffcd, 0x0fff);
    c.Store(0xffcb, 2);
    Check(c.dram.back() == 0xabcd && !c.codeVersion, "dma into last data word");
    c.Store(0xffc9, 1);
    c.Store(0xffcf, 2);
    c.Store(0xffcb, 2);
    Check(host.memory[2] == 0xab && host.memory[3] == 0xcd && !host.faults,
          "big-endian dma back to host");
    c.Store(0xffc9, 0);
    c.Store(0xffcb, 1);
    Check(c.dram.back() == 0xabcd && !host.faults, "an odd length moves its last word");
    c.Store(0xffcb, 3);
    c.Store(0xffcb, 4);
    Check(host.faults == 2 && host.accesses == 6, "reject overflowing dma before copying");
    Check(!c.Load(0xffcb) && !c.Load(0xffc9), "rejected dma clears length and busy");
}

void AramAddressing() {
    struct AddressHost final : Host {
        u32 read{}, written{};
        u8 Read(u32 address) override { read = address; return 0x32; }
        void Write(u32 address, u8) override { written = address; }
        void Fault(const char* msg) override { Check(false, msg); }
    } host;
    Core c;
    c.host = &host;
    c.Store(0xffd1, 0x19); // pcm8
    c.Store(0xffde, 1);
    for (bool extraMemory : {true, false}) {
        ConfigureAram(extraMemory);
        const u32 expected = extraMemory ? 0x14000003u : 0x10000003u;
        c.Store(0xffd8, 0x1400);
        c.Store(0xffd9, 3);
        Check(c.Load(0xffdd) == 0x32 && host.read == expected, "pcm read used the wrong mem2 size");

        c.Store(0xffd8, 0x8200);
        c.Store(0xffd9, 1);
        c.Store(0xffd3, 0xabcd);
        Check(host.written == expected, "raw word write used the wrong mem2 size");

        c.Store(0xffd8, 0x0200);
        c.Store(0xffd9, 3);
        Check(c.Load(0xffd3) == 0x32 && host.read == 3, "mem1 wrap changed with mem2 size");
    }
}

void SampleOutput() {
    TestHost host;
    auto& c = host.core;
    host.memory = {0x80, 0x04};
    c.Store(0xffd1, 0x0a); // pcm16 at half gain
    c.Store(0xffde, 0x400);
    Check(c.Load(0xffdd) == 0xc002 && c.exceptions == 0x20, "signed pcm and sample end");
    Check(c.Load(0xffdd) == 0 && host.accesses == 2, "silence until history is restored");

    host.memory[1] = 0x7e;
    c.Store(0xffd1, 0); // adpcm
    c.Store(0xffd9, 2);
    c.Store(0xffd7, 3);
    c.Store(0xffda, 2);
    c.Store(0xffdc, 0);
    Check(c.Load(0xffdd) == 28 && c.Load(0xffdd) == 0xfff8, "signed adpcm nibbles and scale");
    Check(c.Load(0xffdb) == 0xfff8 && c.Load(0xffdc) == 28 && !host.faults, "sample history");
}

} // namespace

int main() {
    BootAndMail();
    InstructionReload();
    Loops();
    Interrupts();
    InterruptsInsideLoops();
    EmptyBlockLoop();
    WaitInDataMemory();
    BoundedDma();
    AramAddressing();
    SampleOutput();
}
