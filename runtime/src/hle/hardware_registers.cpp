#include "hle/hardware_registers.h"

#include "hle/hollywood_gpio.h"
#include "hle_stubs.h"
#include "memory.h"
#include "recomp_mod_loader.h"
#include "runtime_log.h"
#include "audio/ax_dsp.h"
#include "os/os_interrupt.h"

#include <bit>
#include <chrono>
#include <cstring>
#include <iostream>
#include <set>
#include <utility>

extern "C" void AIInitDMA_HLE(uint32_t start, uint32_t length);
extern "C" void AIStartDMA_HLE();
extern "C" void AIStopDMA_HLE();
extern "C" uint32_t AIGetDMAEnableFlag_HLE();
extern "C" uint32_t AIGetDMABytesLeft_HLE();
extern "C" uint32_t AIGetDMAStartAddr_HLE();
extern "C" uint32_t AIGetDMALength_HLE();

// the register layouts follow yet another gamecube documentation and wiibrew's hardware pages.
namespace HardwareRegisters {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kViHandler = 0x80003040u + kViInterrupt * 4;

constexpr uint32_t kCpStatus = 0xCC000000u;
constexpr uint32_t kViTopField = 0xCC00201Cu;
constexpr uint32_t kViBottomField = 0xCC002024u;
constexpr uint32_t kViBeam = 0xCC00202Cu;
constexpr uint32_t kViRetrace = 0xCC002030u;
constexpr uint32_t kPiCause = 0xCC003000u;
constexpr uint32_t kPiConsoleType = 0xCC00302Cu;
constexpr uint32_t kDspBase = 0xCC005000u;
constexpr uint32_t kDspEnd = 0xCC005040u;
constexpr uint32_t kIpcPpcControl = 0xCD000004u;
constexpr uint32_t kHollywoodTimer = 0xCD000010u;
constexpr uint32_t kHollywoodCause = 0xCD000030u;
constexpr uint32_t kDiControl = 0xCD00601Cu;
constexpr uint32_t kSiControl = 0xCD006434u;
constexpr uint32_t kSiStatus = 0xCD006438u;
constexpr uint32_t kExiBase = 0xCD006800u;
constexpr uint32_t kExiChannelSize = 0x14u;
constexpr uint32_t kExiEnd = kExiBase + 3 * kExiChannelSize;
constexpr uint32_t kAiControl = 0xCD006C00u;
constexpr uint32_t kAiCounter = 0xCD006C08u;
constexpr uint32_t kAiTiming = 0xCD006C0Cu;

// the lines that are up, in the bit order of the os interrupt masks
uint32_t g_pending = 0;

constexpr uint32_t Line(uint32_t interrupt) { return 0x80000000u >> interrupt; }
bool IsUp(uint32_t interrupt) { return (g_pending & Line(interrupt)) != 0; }
void Acknowledge(uint32_t interrupt, bool acknowledged) {
    if (acknowledged) g_pending &= ~Line(interrupt);
}

// the audio natives may deliver interrupts while they wait, which a register access never does.
class HoldInterrupts {
public:
    HoldInterrupts() : enabled_(OS_HLE_InterruptsEnabled()) { OS_HLE_RestoreInterruptMirror(false); }
    ~HoldInterrupts() { OS_HLE_RestoreInterruptMirror(enabled_); }
    HoldInterrupts(const HoldInterrupts&) = delete;
    HoldInterrupts& operator=(const HoldInterrupts&) = delete;

private:
    bool enabled_;
};

// ---- dsp interface: 16-bit registers

enum DspRegister : uint32_t {
    kFromDspHigh = 0x04,
    kFromDspLow = 0x06,
    kDspControl = 0x0A,
    kAramMode = 0x16,
    kAramMainHigh = 0x20,
    kAramAddressHigh = 0x24,
    kAramLengthHigh = 0x28,
    kAramLengthLow = 0x2A,
    kAudioStartHigh = 0x30,
    kAudioStartLow = 0x32,
    kAudioControl = 0x36,
    kAudioLeft = 0x3A,
};

enum DspControlBits : uint16_t {
    kDspHalt = 0x004,
    kAiDmaInt = 0x008,
    kAramInt = 0x020,
    kDspInt = 0x080,
    kDspFromRom = 0x800,
};

constexpr uint32_t kInitProgramMail = 0x80544348; // what the sdk's little start-up program answers

uint16_t g_dsp[(kDspEnd - kDspBase) / 2];
bool g_dspFromRom = true;
bool g_dspHalted = false;
uint32_t g_initProgramMail = 0;

// the audio code owns the mailboxes and the dsp's own control bits
uint16_t ReadDspControl() {
    // DSPInit's native starts the dsp without a write to this register
    const bool halted = g_dspHalted && !AxDspHle::CheckInit();
    return AxDspHle::ReadRegister(kDspControl) | (g_dspFromRom ? kDspFromRom : 0) | (halted ? kDspHalt : 0) |
           (IsUp(kDspAiInterrupt) ? kAiDmaInt : 0) | (IsUp(kDspAramInterrupt) ? kAramInt : 0);
}

void WriteDspControl(uint16_t value) {
    Acknowledge(kDspAiInterrupt, value & kAiDmaInt);
    Acknowledge(kDspAramInterrupt, value & kAramInt);
    const bool resumes = g_dspHalted && !(value & kDspHalt);
    g_dspHalted = (value & kDspHalt) != 0;
    g_dspFromRom = (value & kDspFromRom) != 0;
    // only the os start-up code runs a program from aram, and it just waits for this mail.
    g_initProgramMail = resumes && !g_dspFromRom ? kInitProgramMail : 0;
    AxDspHle::WriteRegister(kDspControl, value & ~(kAiDmaInt | kAramInt));
}

uint32_t DspPair(uint32_t high) { return (uint32_t{g_dsp[high / 2]} << 16) | g_dsp[high / 2 + 1]; }

void RunAramDma() {
    const uint32_t control = DspPair(kAramLengthHigh);
    const uint32_t length = control & 0x03FFFFE0u;
    const bool toMain = (control & 0x80000000u) != 0;
    const uint32_t aram = DspPair(kAramAddressHigh) & ~0x1Fu;
    // both sides are physical, and cached memory starts at the same offset for mem1 and mem2. the wii has no
    // aram, so this goes to mem2 like the dsp's own writes.
    const uint32_t main = 0x80000000u | (DspPair(kAramMainHigh) & 0x1FFFFFE0u);
    const uint32_t audio = 0x80000000u | WiiDsp::AramWriteAddress(aram);
    if (Memory::Contains(main, length) && Memory::Contains(audio, length)) {
        std::memmove(Memory::GetPointer(toMain ? main : audio, length),
                     Memory::GetPointer(toMain ? audio : main, length), length);
    } else {
        RT_LOG(RT_TAG_HLE) << "ARAM DMA outside of memory: main 0x" << std::hex << main << " aram 0x" << aram
                           << " length 0x" << length << std::dec << std::endl;
    }
    g_dsp[kAramLengthHigh / 2] &= 0x8000;
    g_dsp[kAramLengthLow / 2] = 0;
    Raise(kDspAramInterrupt);
}

uint16_t ReadDsp(uint32_t reg) {
    HoldInterrupts hold;
    if (g_initProgramMail && reg == kFromDspHigh) return static_cast<uint16_t>(g_initProgramMail >> 16);
    if (g_initProgramMail && reg == kFromDspLow) return static_cast<uint16_t>(std::exchange(g_initProgramMail, 0));
    if (reg < 0x08) return AxDspHle::ReadRegister(reg);
    switch (reg) {
    case kDspControl:
        return ReadDspControl();
    case kAramMode:
        return g_dsp[reg / 2] | 1u; // the aram controller is ready
    case kAudioStartHigh:
        return static_cast<uint16_t>(AIGetDMAStartAddr_HLE() >> 16);
    case kAudioStartLow:
        return static_cast<uint16_t>(AIGetDMAStartAddr_HLE());
    case kAudioControl:
        return static_cast<uint16_t>((AIGetDMAEnableFlag_HLE() << 15) | (AIGetDMALength_HLE() >> 5));
    case kAudioLeft:
        return static_cast<uint16_t>(AIGetDMABytesLeft_HLE() >> 5);
    default:
        return g_dsp[reg / 2];
    }
}

void WriteDsp(uint32_t reg, uint16_t value) {
    HoldInterrupts hold;
    g_dsp[reg / 2] = value;
    if (reg < 0x08) return AxDspHle::WriteRegister(reg, value);
    switch (reg) {
    case kDspControl:
        WriteDspControl(value);
        break;
    case kAramLengthLow:
        RunAramDma();
        break;
    case kAudioStartHigh:
        AIInitDMA_HLE((uint32_t{value} << 16) | (AIGetDMAStartAddr_HLE() & 0xFFFFu), AIGetDMALength_HLE());
        break;
    case kAudioStartLow:
        AIInitDMA_HLE((AIGetDMAStartAddr_HLE() & 0xFFFF0000u) | value, AIGetDMALength_HLE());
        break;
    case kAudioControl: {
        const bool enable = (value & 0x8000u) != 0;
        AIInitDMA_HLE(AIGetDMAStartAddr_HLE(), (value & 0x7FFFu) << 5);
        if (enable != (AIGetDMAEnableFlag_HLE() != 0)) enable ? AIStartDMA_HLE() : AIStopDMA_HLE();
        break;
    }
    }
}

// ---- audio interface: the sample counter of the streaming clock

struct SampleCounter {
    enum Bits : uint32_t {
        Play = 0x01,
        Rate48k = 0x02,
        InterruptMask = 0x04,
        Interrupt = 0x08,
        Reset = 0x20,
    };

    uint32_t control = 0;
    uint32_t base = 0;
    uint32_t timing = 0;
    bool reached = false;
    Clock::time_point start{};

    uint32_t Samples() const {
        if (!(control & Play)) return base;
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        const uint64_t rate = (control & Rate48k) ? 48000 : 32000;
        return base + static_cast<uint32_t>(static_cast<uint64_t>(nanos) * rate / 1'000'000'000u);
    }

    void SetControl(uint32_t value) {
        if ((value & Reset) || ((value ^ control) & (Play | Rate48k))) {
            base = (value & Reset) ? 0 : Samples();
            start = Clock::now();
        }
        if (value & Reset) reached = false;
        control = value & ~(Reset | Interrupt);
    }

    void SetTiming(uint32_t value) {
        timing = value;
        reached = false;
    }

    // true once, when the counter gets to the programmed sample or the interrupt is enabled after that
    bool Reaches() {
        constexpr uint32_t enabled = Play | InterruptMask;
        if (reached || !timing || (control & enabled) != enabled || Samples() < timing) return false;
        return reached = true;
    }
};

SampleCounter g_samples;

// ---- the 32-bit devices

uint32_t Latched(uint32_t address) {
    uint32_t value = 0;
    HollywoodGpio_Read32(address, value);
    return value;
}

bool IsExi(uint32_t address) { return address >= kExiBase && address < kExiEnd; }
uint32_t ExiInterrupt(uint32_t address) {
    return kExiTransferInterrupt + 3 * ((address - kExiBase) / kExiChannelSize);
}

uint32_t PiCause() {
    constexpr uint32_t resetButtonUp = 0x10000u;
    const auto group = [](uint32_t first, uint32_t last, uint32_t cause) {
        const uint32_t lines = (Line(first) << 1) - Line(last);
        return (g_pending & lines) ? cause : 0;
    };
    const uint32_t dsp = AxDspHle::ReadRegister(kDspControl) & kDspInt ? 0x40 : 0;
    return resetButtonUp | dsp | group(5, 6, 0x40) | group(8, 8, 0x20) | group(9, 16, 0x10) | group(20, 20, 0x08) |
           group(24, 24, 0x100);
}

// nothing is plugged in, so every transfer ends at once without an answer.
void WriteExi(uint32_t address, uint32_t value) {
    constexpr uint32_t transferDone = 0x008u;
    constexpr uint32_t otherStatus = 0x802u;
    constexpr uint32_t devicePresent = 0x1000u;
    const uint32_t interrupt = ExiInterrupt(address);
    switch ((address - kExiBase) % kExiChannelSize) {
    case 0x00:
        Acknowledge(interrupt, value & transferDone);
        value &= ~(transferDone | otherStatus | devicePresent);
        break;
    case 0x0C:
        if (value & 1u) Raise(interrupt);
        value &= ~1u;
        break;
    case 0x10:
        value = 0;
        break;
    }
    HollywoodGpio_Write32(address, value);
}

constexpr uint32_t kSiDone = 0x80000000u;
bool g_siDone = false; // also set for a game that polls with the interrupt off

void WriteSiControl(uint32_t value) {
    constexpr uint32_t doneEnabled = 0x40000000u;
    constexpr uint32_t failed = 0x20000000u;
    constexpr uint32_t start = 1u;
    constexpr uint32_t noResponse = 0x08000000u;
    if (value & kSiDone) g_siDone = false;
    Acknowledge(kSiInterrupt, value & kSiDone);
    uint32_t stored = (value & ~(kSiDone | failed | start)) | (Latched(kSiControl) & failed);
    if (value & start) {
        const uint32_t channel = (value >> 1) & 3u;
        stored |= failed;
        g_siDone = true;
        HollywoodGpio_Write32(kSiStatus, Latched(kSiStatus) | (noResponse >> (8 * channel)));
        if (value & doneEnabled) Raise(kSiInterrupt);
    }
    HollywoodGpio_Write32(kSiControl, stored);
}

// the first touch of a register without a device names the guest function that needs one.
void ReportUnknown(uint32_t address, bool write, uint32_t value) {
    constexpr size_t limit = 64;
    static std::set<uint32_t> reported;
    if (reported.size() > limit || !reported.insert(address).second) return;
    if (reported.size() > limit) {
        RT_LOG(RT_TAG_HLE) << "WARNING more unknown hardware registers were used, not listing them" << std::endl;
        return;
    }
    RT_LOG(RT_TAG_HLE) << "WARNING no device behind hardware register 0x" << std::hex << address << ": "
                       << (write ? "write of 0x" : "read as 0x") << value << " active=0x"
                       << RecompMod::CurrentTranslatedExecutionAddress();
    if (const CpuContext* cpu = TryGetCpuContext()) std::cerr << " lr=0x" << cpu->lr;
    std::cerr << std::dec << std::endl;
}

uint32_t ReadWord(uint32_t address) {
    uint32_t value = 0;
    const bool known = HollywoodGpio_Read32(address, value);
    if (IsExi(address)) {
        const bool status = (address - kExiBase) % kExiChannelSize == 0;
        return status && IsUp(ExiInterrupt(address)) ? value | 8u : value;
    }
    switch (address) {
    case kCpStatus:
        return value | 0x000C0000u; // the fifo is idle, in the upper halfword
    case kViTopField:
    case kViBottomField:
        // a game with native vi never writes these. they hold the address in 32-byte units.
        if (const uint32_t buffer = value ? 0 : VI_HLE_Scan().frameBuffer & 0x1FFFFFFFu) {
            return 0x10000000u | (buffer >> 5);
        }
        return value;
    case kViBeam: {
        // both counters start at one, and the horizontal one runs through two half lines.
        const ViScan scan = VI_HLE_Scan();
        return ((scan.halfLine / 2 + 1) << 16) | ((scan.halfLine & 1) * scan.halfLineWidth + 1);
    }
    case kViRetrace:
        return IsUp(kViInterrupt) ? value | 0x80000000u : value;
    case kPiCause:
        return PiCause();
    case kPiConsoleType:
        return 0x246500B1u;
    case kHollywoodTimer: {
        const auto now = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
        return static_cast<uint32_t>(static_cast<uint64_t>(now * 1898437.5));
    }
    case kSiControl:
        return g_siDone ? value | kSiDone : value;
    case kAiControl:
        return g_samples.control | (IsUp(kAiInterrupt) ? SampleCounter::Interrupt : 0);
    case kAiCounter:
        return g_samples.Samples();
    case kAiTiming:
        return g_samples.timing;
    }
    if (!known) ReportUnknown(address, false, value);
    return value;
}

void WriteWord(uint32_t address, uint32_t value) {
    if (IsExi(address)) return WriteExi(address, value);
    switch (address) {
    case kPiCause:
    case kHollywoodCause:
        return; // writing only acknowledges
    case kViRetrace:
        Acknowledge(kViInterrupt, !(value & 0x80000000u));
        value &= ~0x80000000u;
        break;
    case kSiControl:
        return WriteSiControl(value);
    case kSiStatus:
        // ones clear the errors, the top bit only starts a copy
        value = Latched(address) & ~(value & 0x0F0F0F0Fu);
        break;
    case kAiControl:
        Acknowledge(kAiInterrupt, value & SampleCounter::Interrupt);
        return g_samples.SetControl(value);
    case kAiCounter:
        return;
    case kAiTiming:
        return g_samples.SetTiming(value);
    case kDiControl:
        value &= ~1u; // the command is over, but no drive answered it
        break;
    case kIpcPpcControl:
        // a request block needs ios, which only answers through the natives
        if (value & 1u) ReportUnknown(address, true, value);
        value &= ~1u;
        break;
    }
    if (!HollywoodGpio_Write32(address, value)) ReportUnknown(address, true, value);
}

// what a write to a part of the word leaves in the rest, so that it neither changes nor acknowledges anything
uint32_t Untouched(uint32_t address) {
    switch (address) {
    case kAiControl: return g_samples.control;
    case kViRetrace: return ReadWord(address);
    case kSiStatus: return 0;
    default: return Latched(address);
    }
}

// starlet's view of the hollywood registers repeats them half way up the window
constexpr uint32_t WithoutMirror(uint32_t address) {
    return (address & 0xFF800000u) == 0xCD800000u ? address & ~0x00800000u : address;
}

bool IsDsp(uint32_t address) { return address >= kDspBase && address < kDspEnd; }

} // namespace

uint32_t Read(uint32_t address, uint32_t size) {
    address = WithoutMirror(address);
    if (address % size) {
        uint32_t value = 0;
        for (uint32_t i = 0; i < size; ++i) value = (value << 8) | Read(address + i, 1);
        return value;
    }
    if (IsDsp(address)) {
        const uint32_t reg = address - kDspBase;
        if (size == 4) {
            const uint32_t high = ReadDsp(reg);
            return (high << 16) | ReadDsp(reg + 2);
        }
        const uint16_t half = ReadDsp(reg & ~1u);
        return size == 2 ? half : (reg & 1u) ? half & 0xFFu : half >> 8;
    }
    const uint32_t word = ReadWord(address & ~3u);
    if (size == 4) return word;
    const uint32_t shift = (4 - size - (address & 3u)) * 8;
    return (word >> shift) & (size == 1 ? 0xFFu : 0xFFFFu);
}

void Write(uint32_t address, uint32_t size, uint32_t value) {
    address = WithoutMirror(address);
    if (address % size) {
        for (uint32_t i = 0; i < size; ++i) Write(address + i, 1, (value >> ((size - 1 - i) * 8)) & 0xFFu);
        return;
    }
    if (IsDsp(address)) {
        const uint32_t reg = address - kDspBase;
        if (size == 4) {
            WriteDsp(reg, static_cast<uint16_t>(value >> 16));
            return WriteDsp(reg + 2, static_cast<uint16_t>(value));
        }
        if (size == 2) return WriteDsp(reg, static_cast<uint16_t>(value));
        // a byte must not acknowledge or start what the other one can
        constexpr uint16_t actions = kAiDmaInt | kAramInt | kDspInt | 0x3u;
        const uint16_t half = (reg & ~1u) == kDspControl ? ReadDsp(kDspControl) & ~actions : g_dsp[reg / 2];
        return WriteDsp(reg & ~1u, static_cast<uint16_t>((reg & 1u) ? (half & 0xFF00u) | value : (half & 0xFFu) | (value << 8)));
    }
    if (size != 4) {
        const uint32_t shift = (4 - size - (address & 3u)) * 8;
        const uint32_t mask = (size == 1 ? 0xFFu : 0xFFFFu) << shift;
        address &= ~3u;
        value = (Untouched(address) & ~mask) | ((value << shift) & mask);
    }
    WriteWord(address, value);
}

void Raise(uint32_t interrupt) { g_pending |= Line(interrupt); }

void ServiceInterrupts() {
    if (!OS_HLE_InterruptsEnabled()) return;
    if (g_samples.Reaches()) Raise(kAiInterrupt);
    // once each, so a handler that leaves its line up can't hold the game here
    for (uint32_t lines = g_pending; lines;) {
        const uint32_t interrupt = std::countl_zero(lines);
        lines &= ~Line(interrupt);
        if (IsUp(interrupt) && OS_HLE_InterruptsEnabled() && !OS_HLE_InterruptMasked(Line(interrupt))) {
            OS_HLE_DispatchInterrupt(Line(interrupt));
        }
    }
}

void Retrace() {
    if (!Memory::Read32(kViHandler)) return;
    Raise(kViInterrupt);
    ServiceInterrupts();
}

} // namespace HardwareRegisters
