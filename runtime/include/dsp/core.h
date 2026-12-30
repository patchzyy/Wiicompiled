#pragma once

#include <array>
#include <bit>
#include <cstdint>

namespace WiiDsp {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s8 = int8_t;
using s16 = int16_t;
using s32 = int32_t;
using s64 = int64_t;

struct Host {
    virtual ~Host() = default;
    virtual u8 Read(u32 physical) = 0;
    virtual void Write(u32 physical, u8 value) = 0;
    virtual void Fault(const char* message) = 0;
    virtual void Ifx(bool, u16, u16) {}
    virtual void Dma(u16, u32, u16, u16, const u16*) {}
    virtual void Interrupt() {}
    virtual void Program(u32, bool) {}
    virtual void Memory(bool, u32, u8) {}
};

struct Accelerator {
    u32 start{}, end{}, current{};
    u16 format{}, pred{}, gain{}, input{};
    s16 yn1{}, yn2{};
    bool stopped{};
};

struct Core {
    Host* host{};
    std::array<u16, 32> r{};
    u16 pc{}, control{};
    u8 exceptions{};
    std::array<u16, 4096> iram{}, dram{}, irom{};
    std::array<u16, 2048> coef{};
    std::array<u16, 256> ifx{};
    std::array<u8, 4> sp{};
    std::array<std::array<u16, 32>, 4> stacks{};
    u32 cpuMail{}, dspMail{};
    bool irq{};
    u64 codeVersion{};
    u32 imageId{};
    bool reportProgram{true};
    // counts stores and device accesses that change something.
    u32 effects{};
    Accelerator accel{};

    Core() {
        iram.fill(0x0021);
        r[8] = r[9] = r[10] = r[11] = 0xffff;
        r[19] = 0x0a00;
    }

    u32 ImageId() const {
        u32 id = 0;
        for (u16 word : iram) {
            id = std::rotl(id ^ (word >> 8), 3);
            id = std::rotl(id ^ u8(word), 3);
        }
        return id;
    }

    u16 Instruction(u16 address) const {
        if (address < iram.size()) return iram[address];
        if ((address >> 12) == 8) return irom[address & 0xfff];
        host->Fault("invalid dsp instruction address");
        return 0x0021;
    }
    u16 Fetch() { return Instruction(pc++); }

    void Push(unsigned stack, u16 value) {
        auto& index = sp[stack];
        index = (index + 1) & 31;
        stacks[stack][index] = r[12 + stack];
        r[12 + stack] = value;
    }
    u16 Pop(unsigned stack) {
        auto& index = sp[stack];
        const auto top = r[12 + stack];
        r[12 + stack] = stacks[stack][index];
        index = (index - 1) & 31;
        return top;
    }

    void ExternalInterrupt() {
        if (r[19] & 0x0800) {
            exceptions |= 0x80;
            control &= ~2;
        } else {
            control |= 2;
        }
    }

    u16 Read(unsigned reg);
    void Write(unsigned reg, u16 val);
    void Extend(unsigned reg);
    s64 Acc(unsigned i) const;
    void SetAcc(unsigned i, s64 value);
    s32 Ax(unsigned i) const;
    s64 Product() const;
    s64 RoundedProduct() const;
    void SetProduct(s64 value);
    u16 Advance(unsigned ar, s16 delta) const;
    u16 Retreat(unsigned ar, s16 delta) const;
    u16 Inc(unsigned ar) const;
    u16 Dec(unsigned ar) const;
    bool Condition(unsigned cc) const;
    void Flags(s64 value, bool carry = false, bool overflow = false);
    void Flags16(u16 value, bool carry = false, bool overflow = false, bool over32 = false);
    void Logic(bool zero);
    void AddFlags(s64 a, s64 b, s64 result);
    void SubFlags(s64 a, s64 b, s64 result);
    u16 Load(u16 address);
    void Store(u16 address, u16 value);
};

unsigned RunCompiled(Core& c, unsigned budget);
unsigned Run(Core& c, unsigned budget);

}

#include "registers.h"
