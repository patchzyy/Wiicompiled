#pragma once

#include "registers.h"

namespace WiiDsp {

struct WriteBack {
    u16 values[4]{};
    u8 regs[4]{};
    u8 count{};

    void Add(unsigned reg, u16 value) {
        regs[count] = static_cast<u8>(reg);
        values[count] = value;
        ++count;
    }

    [[clang::always_inline]] void Apply(Core& c) const {
        for (unsigned i = 0; i < count; ++i)
            c.Write(regs[i], values[i]);
    }
};

[[clang::always_inline]] inline WriteBack Parallel(Core& c, u16 op) {
    constexpr unsigned Ix0 = 4, Ach0 = 16, Sr = 19;
    constexpr unsigned Axl0 = 24, Axh0 = 26, Acl0 = 28, Acm0 = 30;
    const unsigned ext = op & ((op >> 12) == 3 ? 0x7f : 0xff);
    const unsigned ar = ext & 3;
    WriteBack pending;

    const auto next = [&](unsigned reg, bool indexed) {
        return indexed ? c.Advance(reg, static_cast<s16>(c.r[Ix0 + reg])) : c.Inc(reg);
    };

    if (ext < 0x10) {
        if (ext >= 8)
            pending.Add(ar, next(ar, (ext & 4) != 0));
        else if (ext >= 4)
            pending.Add(ar, c.Dec(ar));
    } else if (ext < 0x20) {
        pending.Add(Axl0 + ((ext >> 2) & 3), c.Read(Acl0 + (ext & 3)));
    } else if (ext < 0x40) {
        c.Store(c.r[ar], c.Read(Acl0 + ((ext >> 3) & 3)));
        pending.Add(ar, next(ar, (ext & 4) != 0));
    } else if (ext < 0x80) {
        const unsigned dest = Axl0 + ((ext >> 3) & 7);
        // the main instruction can change the accumulator mode.
        const bool extend = dest >= Acm0 && (c.r[Sr] & 0x4000);
        const u16 value = c.Load(c.r[ar]);
        if (extend)
            pending.Add(Ach0 + (dest - Acm0), (value & 0x8000) ? 0xffff : 0);
        pending.Add(dest, value);
        if (extend)
            pending.Add(Acl0 + (dest - Acm0), 0);
        pending.Add(ar, next(ar, (ext & 4) != 0));
    } else if (ext < 0xc0) {
        // both directions store first, even when the addresses coincide.
        const bool sl = (ext & 2) != 0;
        c.Store(c.r[sl ? 0 : 3], c.Read(Acm0 + (ext & 1)));
        pending.Add(Axl0 + ((ext >> 4) & 3), c.Load(c.r[sl ? 3 : 0]));
        pending.Add(3, next(3, (ext & 8) != 0));
        pending.Add(0, next(0, (ext & 4) != 0));
    } else {
        const bool ldax = ar == 3;
        const unsigned d = (ext >> 5) & 1;
        const unsigned r = (ext >> 4) & 1;
        const unsigned source = ldax ? d : ar;
        const unsigned first = ldax ? Axh0 + r : Axl0 + 2 * d;
        const unsigned second = ldax ? Axl0 + r : Axl0 + 1 + 2 * r;
        pending.Add(first, c.Load(c.r[source]));
        // same-page loads read the first address twice, including io side effects.
        const bool samePage = (c.r[source] >> 10) == (c.r[3] >> 10);
        pending.Add(second, c.Load(c.r[samePage ? source : 3]));
        pending.Add(source, next(source, (ext & 4) != 0));
        pending.Add(3, next(3, (ext & 8) != 0));
    }
    return pending;
}

}
