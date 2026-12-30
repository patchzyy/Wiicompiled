#include "dsp/core.h"
#include "ax_dsp.h"

#include <algorithm>

namespace WiiDsp {
namespace {

// low byte of the 0xffxx hardware registers
enum Port : u8 {
    Coefficients = 0xa0,
    CoefficientsEnd = 0xaf,
    DmaControl = 0xc9,
    DmaLength = 0xcb,
    DmaDspAddress = 0xcd,
    DmaAddressHigh = 0xce,
    DmaAddressLow = 0xcf,
    Format = 0xd1,
    RawData = 0xd3,
    StartHigh = 0xd4,
    StartLow = 0xd5,
    EndHigh = 0xd6,
    EndLow = 0xd7,
    CurrentHigh = 0xd8,
    CurrentLow = 0xd9,
    PredictorScale = 0xda,
    History1 = 0xdb,
    History2 = 0xdc,
    SampleData = 0xdd,
    Gain = 0xde,
    Input = 0xdf,
    DmaMask = 0xef,
    InterruptRequest = 0xfb,
    DspMailHigh = 0xfc,
    DspMailLow = 0xfd,
    CpuMailHigh = 0xfe,
    CpuMailLow = 0xff,
};

enum DmaBits : u16 { FromDsp = 1, Iram = 2, Busy = 4 };
enum Decode : unsigned { Adpcm, InputHold, Pcm, InputAdvance };
enum AcceleratorException : u8 { RawReadEnd = 1 << 3, RawWriteEnd = 1 << 4, SampleEnd = 1 << 5 };

constexpr u32 PhysicalMask = 0x3fffffff;
constexpr u32 LoopAddressMask = 0x3fffffff;
constexpr u32 CurrentAddressMask = 0xbfffffff;
constexpr u32 MailFull = 0x80000000;

u32 WithHigh(u32 value, u16 high) { return (u32(high) << 16) | (value & 0xffff); }
u32 WithLow(u32 value, u16 low) { return (value & 0xffff0000) | low; }

u8 ReadSampleByte(Core& c, u32 address) {
    address = AramReadAddress(address);
    const u8 value = c.host->Read(address);
    c.host->Memory(false, address, value);
    return value;
}

void WriteSampleByte(Core& c, u32 address, u8 value) {
    // writes always land in mem2
    address = AramWriteAddress(address);
    c.host->Write(address, value);
    c.host->Memory(true, address, value);
}

// the current address counts nibbles, bytes or words depending on the format
u16 FetchSample(Core& c) {
    const u32 current = c.accel.current;
    switch (c.accel.format & 3) {
    case 0: {
        const u8 pair = ReadSampleByte(c, current >> 1);
        return (current & 1) ? pair & 0xf : pair >> 4;
    }
    case 1:
        return ReadSampleByte(c, current);
    case 2: {
        const u8 high = ReadSampleByte(c, current * 2);
        const u8 low = ReadSampleByte(c, current * 2 + 1);
        return u16((high << 8) | low);
    }
    default:
        c.host->Fault("invalid dsp accelerator sample size");
        return 0;
    }
}

u16 ReadRaw(Core& c) {
    auto& a = c.accel;
    const u16 value = FetchSample(c);
    // the invalid size only steps within a group of four
    if ((a.format & 3) == 3) a.current = (a.current & ~3u) | ((a.current + 1) & 3);
    else ++a.current;

    if (a.current - 1 == a.end) {
        a.current = a.start;
        c.exceptions |= RawReadEnd;
    }
    a.current &= CurrentAddressMask;
    return value;
}

void WriteRaw(Core& c, u16 value) {
    auto& a = c.accel;
    if (!(a.current & 0x80000000)) {
        c.host->Fault("dsp accelerator write without high bit set");
        return;
    }
    // raw writes are always words, whatever the format says
    WriteSampleByte(c, a.current * 2, u8(value >> 8));
    WriteSampleByte(c, a.current * 2 + 1, u8(value));
    ++a.current;
    c.exceptions |= RawWriteEnd;
}

s16 DecodeAdpcm(const Accelerator& a, u16 sample, s32 coef1, s32 coef2) {
    const s32 nibble = s32((sample & 0xf) ^ 8) - 8;
    // unsigned so the largest history terms wrap
    const u32 history = 0x400u + u32(coef1 * a.yn1) + u32(coef2 * a.yn2);
    const s32 value = nibble * (1 << (a.pred & 0xf)) + (s32(history) >> 11);
    return s16(std::clamp(value, -0x8000, 0x7fff));
}

s16 DecodePcm(Core& c, s16 sample, s32 coef1, s32 coef2) {
    const auto& a = c.accel;
    unsigned shift = 0;
    switch ((a.format >> 4) & 3) {
    case 0: shift = 11; break;
    case 1: break;
    case 2: shift = 16; break;
    default: c.host->Fault("invalid dsp accelerator gain scale"); break;
    }
    const u32 value = u32((s32(s16(a.gain)) * sample) >> shift) +
                      u32((coef1 * a.yn1) >> shift) + u32((coef2 * a.yn2) >> shift);
    return s16(value);
}

// steps one nibble and returns how many extra nibbles a frame header took
u32 AdvanceAdpcm(Core& c) {
    auto& a = c.accel;
    ++a.current;
    // ends at the start of a frame loop without an exception or a new header
    if ((a.end & 0xf) == 0 && a.current == a.end) {
        a.current = a.start + 1;
        return 0;
    }
    if ((a.end & 0xf) == 1 && a.current == a.end - 1) {
        a.current = a.start;
        return 0;
    }
    if (a.current & 0xf) return 0;

    a.pred = ReadSampleByte(c, a.current >> 1);
    a.current += 2;
    return 2;
}

u16 ReadSample(Core& c) {
    auto& a = c.accel;
    if (a.stopped) return 0;

    const unsigned decode = (a.format >> 2) & 3;
    const bool fromInput = decode == InputHold || decode == InputAdvance;
    const u16 sample = fromInput ? a.input : FetchSample(c);
    const unsigned pair = Coefficients + ((a.pred >> 4) & 7) * 2;
    const s16 coef1 = s16(c.ifx[pair]);
    const s16 coef2 = s16(c.ifx[pair + 1]);

    const s16 value = decode == Adpcm ? DecodeAdpcm(a, sample, coef1, coef2)
                                      : DecodePcm(c, s16(sample), coef1, coef2);
    a.yn2 = a.yn1;
    a.yn1 = value;

    u32 header = 0;
    if (decode == Adpcm) header = AdvanceAdpcm(c);
    else if (decode != InputHold) ++a.current;

    if (a.current == a.end + 1 + header) {
        // stays silent until yn2 is written again
        a.current = a.start;
        a.stopped = true;
        c.exceptions |= SampleEnd;
    }
    a.current &= CurrentAddressMask;
    return u16(value);
}

void RunDma(Core& c) {
    const u16 control = c.ifx[DmaControl];
    // whole words only, an odd length moves its last word too
    const u32 length = (u32(c.ifx[DmaLength]) + 1) & ~1u;
    const u32 word = c.ifx[DmaDspAddress];
    const u32 address = WithLow(u32(c.ifx[DmaAddressHigh]) << 16, c.ifx[DmaAddressLow]);
    const bool iram = control & Iram;
    const bool fromDsp = control & FromDsp;
    auto& memory = iram ? c.iram : c.dram;

    // iram can't be read back
    if ((iram && fromDsp) || word * 2 + length > memory.size() * 2) {
        c.host->Fault("unsupported dsp dma");
        return;
    }

    u16* const data = memory.data() + word;
    for (u32 i = 0; i < length / 2u; ++i) {
        const u32 high = (address + i * 2) & PhysicalMask;
        const u32 low = (address + i * 2 + 1) & PhysicalMask;
        if (fromDsp) {
            c.host->Write(high, u8(data[i] >> 8));
            c.host->Write(low, u8(data[i]));
        } else {
            const u8 upper = c.host->Read(high);
            data[i] = u16((upper << 8) | c.host->Read(low));
        }
    }
    if (iram) ++c.codeVersion;
    c.host->Dma(control, address & PhysicalMask, u16(word * 2), length, data);
}

// reading the low half empties the mailbox
u16 TakeMail(Core& c, u32& mail) {
    if (mail & MailFull) ++c.effects;
    mail &= ~MailFull;
    return u16(mail);
}

u16 ReadPort(Core& c, u8 port) {
    auto& a = c.accel;
    switch (port) {
    case DspMailHigh: return u16(c.dspMail >> 16);
    case CpuMailHigh: return u16(c.cpuMail >> 16);
    case DspMailLow: return TakeMail(c, c.dspMail);
    case CpuMailLow: return TakeMail(c, c.cpuMail);

    case StartHigh: return u16(a.start >> 16);
    case StartLow: return u16(a.start);
    case EndHigh: return u16(a.end >> 16);
    case EndLow: return u16(a.end);
    case CurrentHigh: return u16(a.current >> 16);
    case CurrentLow: return u16(a.current);
    case Format: return a.format;
    case PredictorScale: return a.pred;
    case History1: return u16(a.yn1);
    case History2: return u16(a.yn2);
    case Gain: return a.gain;
    case Input: return a.input;
    case RawData: ++c.effects; return ReadRaw(c);
    case SampleData: ++c.effects; return ReadSample(c);

    case DmaControl:
    case DmaLength:
    case DmaDspAddress:
    case DmaAddressHigh:
    case DmaAddressLow:
    case DmaMask:
    case InterruptRequest:
        return c.ifx[port];
    default:
        if (port >= Coefficients && port <= CoefficientsEnd) return c.ifx[port];
        c.host->Fault("read from unknown dsp hardware register");
        return 0;
    }
}

void WritePort(Core& c, u8 port, u16 value) {
    auto& a = c.accel;
    switch (port) {
    // the low half publishes the mail
    case DspMailHigh: c.dspMail = WithHigh(c.dspMail, value) & ~MailFull; break;
    case DspMailLow: c.dspMail = WithLow(c.dspMail, value) | MailFull; break;
    case CpuMailHigh: c.cpuMail = WithHigh(c.cpuMail, value) & ~MailFull; break;
    case CpuMailLow: c.cpuMail = WithLow(c.cpuMail, value) | MailFull; break;
    case InterruptRequest:
        if (value & 1) {
            c.irq = true;
            c.host->Interrupt();
        }
        break;

    case DmaLength:
        // writing the length starts the transfer, which finishes right away
        c.ifx[DmaLength] = value;
        c.ifx[DmaControl] |= Busy;
        if (c.ifx[DmaMask] == 0) RunDma(c);
        c.ifx[DmaControl] &= u16(~Busy);
        c.ifx[DmaLength] = 0;
        break;

    case StartHigh: a.start = WithHigh(a.start, value) & LoopAddressMask; break;
    case StartLow: a.start = WithLow(a.start, value) & LoopAddressMask; break;
    case EndHigh: a.end = WithHigh(a.end, value) & LoopAddressMask; break;
    case EndLow: a.end = WithLow(a.end, value) & LoopAddressMask; break;
    case CurrentHigh: a.current = WithHigh(a.current, value) & CurrentAddressMask; break;
    case CurrentLow: a.current = WithLow(a.current, value) & CurrentAddressMask; break;
    case Format: a.format = value; break;
    case PredictorScale: a.pred = value & 0x7f; break;
    case History1: a.yn1 = s16(value); break;
    case History2:
        a.yn2 = s16(value);
        a.stopped = false;
        break;
    case Gain: a.gain = value; break;
    case Input: a.input = value; break;
    case RawData: WriteRaw(c, value); break;

    case DmaControl:
    case DmaDspAddress:
    case DmaAddressHigh:
    case DmaAddressLow:
    case DmaMask:
    case SampleData:
        c.ifx[port] = value;
        break;
    default:
        if (port >= Coefficients && port <= CoefficientsEnd) c.ifx[port] = value;
        else c.host->Fault("write to unknown dsp hardware register");
        break;
    }
}

} // namespace

u16 Core::Load(u16 address) {
    switch (address >> 12) {
    case 0x0: return dram[address];
    case 0x1: return coef[address & 0x7ff];
    case 0xf: {
        const u16 value = ReadPort(*this, u8(address));
        host->Ifx(false, address, value);
        return value;
    }
    default:
        host->Fault("read from unmapped dsp data memory");
        return 0;
    }
}

void Core::Store(u16 address, u16 value) {
    ++effects;
    switch (address >> 12) {
    case 0x0:
        dram[address] = value;
        break;
    case 0xf:
        host->Ifx(true, address, value);
        WritePort(*this, u8(address), value);
        break;
    default:
        host->Fault("write to unmapped dsp data memory");
        break;
    }
}

} // namespace WiiDsp
