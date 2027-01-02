#pragma once

#include "isa/ppc_isa_quantized.h"
#include "test_check.h"

template <uint32_t I> static void CheckExplicitPairGqr() {
    CpuContext ambient{};
    CpuContextScope scope(&ambient);
    CpuContext supplied{};
    // load signed bytes at scale 2 and store signed halfwords at scale -1.
    constexpr uint32_t gqr = 0x02063F07u;
    supplied.gqr[I] = gqr;
    constexpr uint32_t addr = 32;
    auto* host = PsqTestMemory::Pointer(addr);
    BigEndian::Write16(host, 0xF818u);
    const auto checkLoad = [](double pair) {
        Require(PpcBitCastToU64Inline(pair) == 0xC000000040C00000ull, "explicit GQR load expected (-2, 6)");
    };
    checkLoad(PPC_PsqLGqrInline<0, I>(&ambient, gqr, addr));
    checkLoad(PPC_PsqLStackInline<0, I>(&supplied, addr));
    checkLoad(PPC_PsqLResolvedInline<0, I>(&supplied, nullptr, 4, addr));
    checkLoad(PPC_PsqLResolvedGeneric<0, I>(gqr, host - 4, 4, addr));

    const double pair = PpcMakePairedResultInline(-2.0f, 6.0f).d;
    const auto checkStore = [host](auto store) {
        BigEndian::Write64(host, 0xCDCDCDCDCDCDCDCDull);
        store();
        Require(PsqTestMemory::ReadHost<uint64_t>(host) == 0xFFFF0003CDCDCDCDull,
                "explicit GQR store expected (-1, 3) and untouched trailing bytes");
    };
    checkStore([&] { PPC_PsqStGqrInline<0, I>(&ambient, gqr, addr, pair); });
    checkStore([&] { PPC_PsqStStackInline<0, I>(&supplied, addr, pair); });
    checkStore([&] { PPC_PsqStResolvedInline<0, I>(&supplied, nullptr, 4, addr, pair); });
    checkStore([&] { PPC_PsqStResolvedGeneric<0, I>(gqr, host - 4, 4, addr, pair); });
}

static void LoadReservedType() {
    CpuContext cpu{};
    PPC_PsqLKnownInline<0, 7, 1u << 16>(&cpu, 0);
}
