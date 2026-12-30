#include "hle/hardware_registers.h"

#include "hle/audio/ax_dsp.h"
#include "hle/os/os_interrupt.h"
#include "hle_stubs.h"
#include "memory_slow_test_support.h"
#include "recomp_mod_loader.h"

#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
constexpr uint32_t kMem2 = 0x90000000u;
constexpr uint32_t kDspControl = 0xCC00500Au;
constexpr uint32_t kExi = 0xCD006800u;
constexpr uint32_t kSiControl = 0xCD006434u;
constexpr uint32_t kSiStatus = 0xCD006438u;
constexpr uint32_t kAiControl = 0xCD006C00u;
std::array<uint8_t, 0x20000> g_mem1{};
std::array<uint8_t, 0x20000> g_mem2{};

bool g_enabled = true;
uint32_t g_masked = 0;
std::vector<uint32_t> g_handled;
void (*g_handler)() = nullptr;

std::vector<std::pair<uint32_t, uint16_t>> g_dspWrites;
bool g_heldWhileWriting = true;
bool g_dspRunning = false;
uint32_t g_dmaStart = 0, g_dmaLength = 0;
bool g_dmaEnabled = false;
int g_dmaStarts = 0;
ViScan g_scan{};

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

uint32_t Read32(uint32_t address) { return HardwareRegisters::Read(address, 4); }
uint32_t Read16(uint32_t address) { return HardwareRegisters::Read(address, 2); }
void Write32(uint32_t address, uint32_t value) { HardwareRegisters::Write(address, 4, value); }
void Write16(uint32_t address, uint32_t value) { HardwareRegisters::Write(address, 2, value); }

uint8_t* Host(uint32_t address, size_t length) {
    for (auto [base, bank] : {std::pair{Memory::kMem1CachedBase, &g_mem1}, std::pair{kMem2, &g_mem2}}) {
        const uint32_t offset = address - base;
        if (offset < bank->size() && length <= bank->size() - offset) return bank->data() + offset;
    }
    return nullptr;
}
} // namespace

bool Memory::Contains(uint32_t address, size_t length) { return Host(address, length) != nullptr; }
uint8_t* Memory::GetPointer(uint32_t address, size_t length) {
    Require(Contains(address, length), "unmapped guest address");
    return Host(address, length);
}
uint32_t MemoryInline::Read32Slow(uint32_t address) { return BigEndian::Read32(Memory::GetPointer(address, 4)); }
uint32_t RecompMod::CurrentTranslatedExecutionAddress() noexcept { return 0x80004000u; }

bool OS_HLE_InterruptsEnabled() noexcept { return g_enabled; }
void OS_HLE_RestoreInterruptMirror(bool enabled) noexcept { g_enabled = enabled; }
bool OS_HLE_InterruptMasked(uint32_t mask) { return (g_masked & mask) != 0; }
bool OS_HLE_DispatchInterrupt(uint32_t mask) {
    g_handled.push_back(mask);
    if (g_handler) g_handler();
    return true;
}

uint32_t AxDspHle::CheckInit() { return g_dspRunning; }
uint16_t AxDspHle::ReadRegister(uint32_t offset) {
    return offset == 0x0A ? 0x0100 : static_cast<uint16_t>(0x4000 | offset);
}
void AxDspHle::WriteRegister(uint32_t offset, uint16_t value) {
    g_heldWhileWriting = g_heldWhileWriting && !g_enabled;
    g_dspWrites.push_back({offset, value});
}
extern "C" void AIInitDMA_HLE(uint32_t start, uint32_t length) {
    g_dmaStart = start;
    g_dmaLength = length;
}
extern "C" void AIStartDMA_HLE() {
    g_dmaEnabled = true;
    ++g_dmaStarts;
}
extern "C" void AIStopDMA_HLE() { g_dmaEnabled = false; }
extern "C" uint32_t AIGetDMAEnableFlag_HLE() { return g_dmaEnabled; }
extern "C" uint32_t AIGetDMABytesLeft_HLE() { return 0x140; }
extern "C" uint32_t AIGetDMAStartAddr_HLE() { return g_dmaStart; }
extern "C" uint32_t AIGetDMALength_HLE() { return g_dmaLength; }
ViScan VI_HLE_Scan() { return g_scan; }

namespace {

void TestLatchedAndUnknown() {
    Require(Read32(0xCC003000u) & 0x10000u, "the reset button reads as held");
    Require(Read32(0xCC00302Cu) >> 28 == 2, "wrong console type");
    Require(Read16(0xCC000000u) == 0x000C, "the fifo is not idle");
    Require(Read16(0xCC00206Eu) == 0, "the test region is not japan");

    Write32(0xCD0000C0u, 0x11223344u);
    HardwareRegisters::Write(0xCD8000C1u, 1, 0xAB);
    Require(Read32(0xCD8000C0u) == 0x11AB3344u && Read32(0xCD0000C0u) == 0x11AB3344u, "the mirror is a copy");
    Require(HardwareRegisters::Read(0xCD0000C1u, 2) == 0xAB33u, "an unaligned read lost its byte order");

    std::ostringstream log;
    auto* saved = std::cerr.rdbuf(log.rdbuf());
    const bool zero = Read32(0xCC00F000u) == 0;
    Write32(0xCC00F000u, 0x1234u);
    const bool kept = Read32(0xCC00F000u) == 0x1234u;
    std::cerr.rdbuf(saved);
    const std::string text = log.str();
    Require(zero && kept, "an unknown register has to read as zero and keep a write");
    const size_t first = text.find("0xcc00f000");
    Require(first != std::string::npos && text.find("0xcc00f000", first + 1) == std::string::npos &&
                text.find("active=0x80004000") != std::string::npos,
            "an unknown register has to be reported once, with the guest function");
}

void TestDsp() {
    Write32(0xCC005000u, 0x80F3A001u);
    Require(g_dspWrites == std::vector<std::pair<uint32_t, uint16_t>>{{0, 0x80F3}, {2, 0xA001}} && g_heldWhileWriting &&
                g_enabled,
            "a mail has to arrive high half first, with interrupts held");
    Require(Read32(0xCC005004u) == 0x40044006u, "mail from the dsp was not passed on");
    Require(Read16(kDspControl) == 0x0900, "wrong dsp control at power on");

    // __OSInitAudioSystem: halt, reset, then run a program from aram. it reads the register before each change.
    const auto change = [](uint32_t clear, uint32_t set) {
        Write16(kDspControl, (Read16(kDspControl) & ~clear) | set);
    };
    Write16(kDspControl, 0x08AC);
    change(0, 0x001);
    Require((Read16(kDspControl) & 0x805) == 0x804, "the dsp reset did not end halted");
    change(0x800, 0);
    Require(!(Read16(kDspControl) & 0xC00), "the boot rom bit is stuck");
    Require(!(Read16(0xCC005004u) & 0x8000), "a halted dsp sent mail");
    change(0x004, 0);
    Require(Read16(0xCC005004u) == 0x8054 && Read16(0xCC005006u) == 0x4348, "the start-up program did not answer");
    Require(!(Read16(0xCC005004u) & 0x8000), "the start-up mail was not taken");
    HardwareRegisters::Raise(HardwareRegisters::kDspAramInterrupt);
    Write16(kDspControl, 0x0820);
    HardwareRegisters::Raise(HardwareRegisters::kDspAramInterrupt);
    HardwareRegisters::Write(kDspControl, 1, 0x08);
    Require(Read16(kDspControl) & 0x020, "writing the upper byte acknowledged an interrupt");
    Write16(kDspControl, 0x0020);
    // the same steps with the boot rom selected are the audio code's business
    change(0, 0x004);
    Write16(kDspControl, 0x08AC);
    change(0, 0x001);
    g_dspRunning = true;
    Require(!(Read16(kDspControl) & 0x004), "a dsp that DSPInit started reads as halted");
    g_dspRunning = false;
    change(0x004, 0);
    Require(!(Read16(0xCC005004u) & 0x8000) && !(Read16(kDspControl) & 0x004), "the boot rom sent the start-up mail");
}

void TestAramDma() {
    const auto transfer = [](uint32_t main, uint32_t aram, uint32_t control) {
        Write32(0xCC005020u, main);
        Write32(0xCC005024u, aram);
        Write32(0xCC005028u, control);
    };
    for (uint32_t i = 0; i < 64; ++i) g_mem1[0x1000 + i] = static_cast<uint8_t>(i + 1);
    transfer(0x1000, 0x2000, 64);
    Require(std::memcmp(&g_mem2[0x2000], &g_mem1[0x1000], 64) == 0, "main memory did not reach aram");
    Require((Read16(kDspControl) & 0x20) && Read32(0xCC005028u) == 0, "the aram transfer did not finish");
    Require(Read32(0xCC003000u) & 0x40, "the aram interrupt is missing from the cause register");
    Write16(kDspControl, 0x0820);
    Require(!(Read16(kDspControl) & 0x20) && !(Read32(0xCC003000u) & 0x40), "the aram interrupt was not acknowledged");
    transfer(0x3000, 0x2000, 0x80000040u);
    Require(std::memcmp(&g_mem1[0x3000], &g_mem1[0x1000], 64) == 0, "aram did not reach main memory");
    transfer(0x01FFFFE0u, 0, 64); // outside of memory
    Require(Read16(kDspControl) & 0x20, "a bad aram transfer hangs its caller");
    Write16(kDspControl, 0x0820);
}

void TestAudioDma() {
    Write16(0xCC005030u, 0x0012);
    Write16(0xCC005032u, 0x3440);
    Write16(0xCC005036u, 0x8014);
    Require(g_dmaStart == 0x00123440u && g_dmaLength == 0x280 && g_dmaEnabled, "the audio dma was not started");
    Write16(0xCC005036u, 0x8014);
    Require(g_dmaStarts == 1, "a running audio dma was started again");
    Require(Read32(0xCC005030u) == 0x00123440u && Read16(0xCC005036u) == 0x8014 && Read16(0xCC00503Au) == 10,
            "wrong audio dma state");
    Write16(0xCC005036u, 0x0014);
    Require(!g_dmaEnabled && g_dmaLength == 0x280, "the audio dma was not stopped");
}

void TestSampleCounter() {
    using namespace std::chrono_literals;
    Require(Read32(0xCD006C08u) == 0, "a stopped sample counter moved");
    Write32(kAiControl, 0x23); // reset and play at 48 khz
    Require(Read32(kAiControl) == 0x03, "the counter reset did not clear itself");
    std::this_thread::sleep_for(10ms);
    const uint32_t running = Read32(0xCD006C08u);
    Require(running >= 480, "the sample counter does not run");
    Write32(kAiControl, 0x02);
    const uint32_t stopped = Read32(0xCD006C08u);
    std::this_thread::sleep_for(2ms);
    Require(stopped >= running && Read32(0xCD006C08u) == stopped, "a stopped sample counter lost its value");

    Write32(0xCD006C0Cu, 1);
    Write32(kAiControl, 0x23);
    std::this_thread::sleep_for(2ms);
    g_handled.clear();
    HardwareRegisters::ServiceInterrupts();
    Require(g_handled.empty(), "a disabled sample interrupt was delivered");
    Write32(kAiControl, 0x07); // the counter is already past the sample
    g_handler = [] { Write32(kAiControl, Read32(kAiControl)); };
    HardwareRegisters::ServiceInterrupts();
    HardwareRegisters::ServiceInterrupts();
    g_handler = nullptr;
    Require(g_handled == std::vector<uint32_t>{0x80000000u >> 8}, "expected one interrupt at the programmed sample");
    Write32(kAiControl, 0);
}

void TestVideo() {
    g_scan = {0, 429, 0x80100000u};
    Require(Read32(0xCC00202Cu) == 0x00010001u, "the beam starts at one");
    g_scan.halfLine = 21;
    Require(Read16(0xCC00202Cu) == 11 && Read16(0xCC00202Eu) == 430, "wrong beam position");
    Require(Read32(0xCC00201Cu) == (0x10000000u | (0x00100000u >> 5)), "the native frame buffer is missing");
    Write32(0xCC00201Cu, 0x10001234u);
    Require(Read32(0xCC00201Cu) == 0x10001234u, "the game's own frame buffer was replaced");

    Write32(0xCC002030u, 0x11001100u);
    g_handled.clear();
    HardwareRegisters::Retrace();
    Require(g_handled.empty() && !(Read16(0xCC002030u) & 0x8000), "a retrace without a handler stays up");
    BigEndian::Write32(&g_mem1[0x3040 + 4 * 24], 0x80005000u);
    HardwareRegisters::Retrace();
    Require(g_handled.size() == 1 && (Read32(0xCC003000u) & 0x100), "the retrace did not reach the handler");
    Write16(0xCC002032u, 0x0002);
    Require(Read16(0xCC002030u) & 0x8000, "a write to the other half acknowledged the retrace");
    Write16(0xCC002030u, 0x1100);
    Require(!(Read16(0xCC002030u) & 0x8000) && !(Read32(0xCC003000u) & 0x100), "the retrace was not acknowledged");
}

void TestSerial() {
    Write32(kExi + 0x14, 0x0000100Fu); // channel 1, no device
    Require(!(Read32(kExi + 0x14) & 0x1000), "an empty exi channel has a device");
    Write32(kExi + 0x14 + 0x10, 0xDEADBEEFu);
    Write32(kExi + 0x14 + 0x0C, 0x31);
    Require(Read32(kExi + 0x14 + 0x0C) == 0x30 && Read32(kExi + 0x14 + 0x10) == 0, "the exi transfer did not finish");
    Require((Read32(kExi + 0x14) & 8) && !(Read32(kExi) & 8) && (Read32(0xCC003000u) & 0x10),
            "the exi transfer did not raise its own channel");
    Write32(kExi + 0x14, 8);
    Require(!(Read32(kExi + 0x14) & 8), "the exi interrupt was not acknowledged");

    Write32(kSiControl, 0x00010105u); // channel 2, polled
    Require((Read32(kSiControl) & 0xE0000001u) == 0xA0000000u, "a polled si transfer did not finish with an error");
    Require(Read32(kSiStatus) == 0x00000800u, "an empty si channel answered");
    Require(!(Read32(0xCC003000u) & 8), "a polled si transfer raised an interrupt");
    Write16(kSiStatus, 0x0F00);
    Require(Read32(kSiStatus) == 0x00000800u, "a write to the other half cleared the si error");
    Write32(kSiStatus, 0x00000F00u);
    Require(Read32(kSiStatus) == 0, "the si error was not cleared");
    Write32(kSiControl, 0xC0010101u);
    Require((Read32(kSiControl) & 0x80000000u) && (Read32(0xCC003000u) & 8), "the si interrupt is missing");
    Write32(kSiControl, 0x80000000u);
    Require(!(Read32(kSiControl) & 0x80000000u) && !(Read32(0xCC003000u) & 8), "the si interrupt was not acknowledged");
}

void TestInterrupts() {
    constexpr uint32_t line = 0x80000000u >> HardwareRegisters::kDspAiInterrupt;
    g_handled.clear();
    HardwareRegisters::Raise(HardwareRegisters::kDspAiInterrupt);
    Require(Read16(kDspControl) & 0x08, "the audio interrupt is missing from dsp control");
    g_enabled = false;
    HardwareRegisters::ServiceInterrupts();
    g_enabled = true;
    g_masked = line;
    HardwareRegisters::ServiceInterrupts();
    g_masked = 0;
    Require(g_handled.empty(), "a held interrupt was delivered");
    HardwareRegisters::ServiceInterrupts();
    Require(g_handled == std::vector<uint32_t>{line}, "a line that stays up is delivered once each time");
    g_handler = [] { Write16(kDspControl, Read16(kDspControl)); };
    HardwareRegisters::ServiceInterrupts();
    HardwareRegisters::ServiceInterrupts();
    g_handler = nullptr;
    Require(g_handled.size() == 2, "an acknowledged interrupt came back");
}

} // namespace

int main() {
    try {
        TestLatchedAndUnknown();
        TestDsp();
        TestAramDma();
        TestAudioDma();
        TestSampleCounter();
        TestVideo();
        TestSerial();
        TestInterrupts();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
