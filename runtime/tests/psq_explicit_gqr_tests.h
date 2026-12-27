#pragma once

#include "isa/ppc_isa_quantized.h"

#include <stdexcept>
#include <string_view>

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
        if (PpcBitCastToU64Inline(pair) != 0xC000000040C00000ull)
            throw std::runtime_error("explicit GQR load expected (-2, 6)");
    };
    checkLoad(PPC_PsqLGqrInline<0, I>(&ambient, gqr, addr));
    checkLoad(PPC_PsqLStackInline<0, I>(&supplied, addr));
    checkLoad(PPC_PsqLResolvedInline<0, I>(&supplied, nullptr, 4, addr));
    checkLoad(PPC_PsqLResolvedGeneric<0, I>(gqr, host - 4, 4, addr));

    const double pair = PpcMakePairedResultInline(-2.0f, 6.0f).d;
    const auto checkStore = [host](auto store) {
        BigEndian::Write64(host, 0xCDCDCDCDCDCDCDCDull);
        store();
        if (PsqTestMemory::ReadHost<uint64_t>(host) != 0xFFFF0003CDCDCDCDull)
            throw std::runtime_error("explicit GQR store expected (-1, 3) and untouched trailing bytes");
    };
    checkStore([&] { PPC_PsqStGqrInline<0, I>(&ambient, gqr, addr, pair); });
    checkStore([&] { PPC_PsqStStackInline<0, I>(&supplied, addr, pair); });
    checkStore([&] { PPC_PsqStResolvedInline<0, I>(&supplied, nullptr, 4, addr, pair); });
    checkStore([&] { PPC_PsqStResolvedGeneric<0, I>(gqr, host - 4, 4, addr, pair); });
}

template <uint32_t Type, uint32_t W>
static void CheckReservedGqr(bool load, std::string_view route) {
    CpuContext cpu{};
    auto* host = PsqTestMemory::bytes.data();
    if (route == "known") {
        if (load) PPC_PsqLKnownInline<W, 7, Type << 16>(&cpu, 0);
        else PPC_PsqStKnownInline<W, 7, Type>(&cpu, 0, 0);
    } else if (route == "known-stack") {
        if (load) PPC_PsqLKnownStackInline<W, 7, Type << 16>(&cpu, 0);
        else PPC_PsqStKnownStackInline<W, 7, Type>(&cpu, 0, 0);
    } else if (route == "known-resolved") {
        if (load) PPC_PsqLKnownResolvedInline<W, 7, Type << 16>(&cpu, host, 0, 0);
        else PPC_PsqStKnownResolvedInline<W, 7, Type>(&cpu, host, 0, 0, 0);
    } else if (route == "resolved" || route == "null") {
        if (route == "null") host = nullptr;
        if (load) PPC_PsqLResolvedStateInline<W, 7>(Type << 16, host, 0, 0);
        else PPC_PsqStResolvedStateInline<W, 7>(Type, host, 0, 0, 0);
    }
}

template <uint32_t W>
static void CheckReservedGqr(uint32_t type, bool load, std::string_view route) {
    switch (type) {
    case 1: return CheckReservedGqr<1, W>(load, route);
    case 2: return CheckReservedGqr<2, W>(load, route);
    case 3: return CheckReservedGqr<3, W>(load, route);
    }
}
