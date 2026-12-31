#include "isa/ppc_isa_quantized.h"
#include "psq_explicit_gqr_tests.h"

#include <algorithm>
#include <array>
#include <csignal>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

// distinguish an ambient gqr lookup from a reserved-type abort.
extern "C" double PPC_PsqL(uint32_t, uint32_t, uint32_t) { throw std::runtime_error("unexpected ambient GQR load"); }
extern "C" void PPC_PsqSt(uint32_t, double, uint32_t, uint32_t) { throw std::runtime_error("unexpected ambient GQR store"); }

static uint64_t checksum = 0;
static unsigned checks = 0;
static void Require(bool condition, const char* message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}
static void Hash(uint64_t value) { checksum = (checksum ^ value) * 1099511628211ull; }

template <typename T> static double ReferenceIntegerLoad(uint32_t scale, uint32_t addr) {
    const auto raw = PsqTestMemory::Read<std::make_unsigned_t<T>>(addr);
    const int exponent = scale < 32 ? int(scale) : int(scale) - 64;
    const float ps0 = static_cast<float>(static_cast<T>(raw)) * std::ldexp(1.0f, -exponent);
    return PpcMakePairedResultInline(ps0, 1.0f).d;
}

template <typename T, uint32_t W> static void ReferenceIntegerStore(uint32_t scale, uint32_t addr, double value) {
    const int exponent = scale < 32 ? int(scale) : int(scale) - 64;
    const auto quantize = [exponent](uint32_t bits) {
        constexpr T lo = std::numeric_limits<T>::min();
        constexpr T hi = std::numeric_limits<T>::max();
        const float lane = PpcBitCastToFloatInline(bits);
        const T result = std::isnan(lane) ? (std::signbit(lane) ? lo : hi)
                                         : static_cast<T>(std::clamp<float>(std::ldexp(lane, exponent), lo, hi));
        return static_cast<std::make_unsigned_t<T>>(result);
    };
    const uint64_t pair = PpcBitCastToU64Inline(value);
    PsqTestMemory::Write(addr, quantize(static_cast<uint32_t>(pair >> 32)));
    if constexpr (W == 0u)
        PsqTestMemory::Write(addr + sizeof(T), quantize(static_cast<uint32_t>(pair)));
}

template <uint32_t I, typename T> static void CheckSingleStoreRounding() {
    using U = std::make_unsigned_t<T>;
    constexpr uint32_t addr = 35u;
    constexpr uint32_t gqr = (I + 2u) * 0x00010001u;
    auto* cpu = TryGetCpuContext();
    const uint32_t saved = cpu->gqr[I];
    cpu->gqr[I] = gqr;
    for (T bound : {std::numeric_limits<T>::min(), std::numeric_limits<T>::max()}) {
        if (bound == 0) continue;
        // A quarter ULP inside the limit rounds away from it in some modes.
        const double edge = static_cast<float>(bound);
        const float next = std::nextafter(static_cast<float>(bound), 0.0f);
        volatile double source = edge + (next - edge) * 0.25;
        volatile float rounded = static_cast<float>(source);
        const auto expected = static_cast<U>(static_cast<T>(rounded));
        auto* host = PsqTestMemory::Pointer(addr);
        PPC_PsqStGqrInline<1, I>(gqr, addr, PPC_PsFromScalarInline(source));
        Require(PsqTestMemory::ReadHost<U>(host) == expected, "single store clamped before rounding");
        PPC_PsqStStackInline<1, I>(cpu, addr, PPC_PsFromScalarInline(source));
        Require(PsqTestMemory::ReadHost<U>(host) == expected, "stack store clamped before rounding");
    }
    cpu->gqr[I] = saved;
}

template <uint32_t W> static double ReferenceLoad(uint32_t type, uint32_t scale, uint32_t addr) {
    if constexpr (W == 0u) {
        switch (type) {
        case 0: return PpcBitCastToDoubleInline(Memory::Read64(addr));
        case 4: return PpcLoadPairPsqIntegerFastInline<uint8_t>(addr, scale);
        case 5: return PpcLoadPairPsqIntegerFastInline<uint16_t>(addr, scale);
        case 6: return PpcLoadPairPsqIntegerFastInline<int8_t>(addr, scale);
        case 7: return PpcLoadPairPsqIntegerFastInline<int16_t>(addr, scale);
        }
    } else {
        switch (type) {
        case 0: return PpcBitCastToDoubleInline((uint64_t{Memory::Read32(addr)} << 32) | 0x3F800000u);
        case 4: return ReferenceIntegerLoad<uint8_t>(scale, addr);
        case 5: return ReferenceIntegerLoad<uint16_t>(scale, addr);
        case 6: return ReferenceIntegerLoad<int8_t>(scale, addr);
        case 7: return ReferenceIntegerLoad<int16_t>(scale, addr);
        }
    }
    std::abort();
}
template <uint32_t W> static void ReferenceStore(uint32_t type, uint32_t scale, uint32_t addr, double value) {
    if (type == 0) {
        const auto storeBits = [](uint32_t bits) {
            return PpcConvertToSingleFTZInline(PpcConvertToDoubleBitsInline(bits));
        };
        const uint64_t pair = PpcBitCastToU64Inline(value);
        const uint32_t first = storeBits(static_cast<uint32_t>(pair >> 32));
        if constexpr (W == 0u)
            Memory::Write64(addr, (uint64_t{first} << 32) | storeBits(static_cast<uint32_t>(pair)));
        else
            Memory::Write32(addr, first);
        return;
    }
    switch (type) {
    case 4: ReferenceIntegerStore<uint8_t, W>(scale, addr, value); return;
    case 5: ReferenceIntegerStore<uint16_t, W>(scale, addr, value); return;
    case 6: ReferenceIntegerStore<int8_t, W>(scale, addr, value); return;
    case 7: ReferenceIntegerStore<int16_t, W>(scale, addr, value); return;
    }
    std::abort();
}

template <uint32_t W, uint32_t I> static void Check() {
    constexpr uint32_t edges[] = {
        0, 0x80000000u, 1, 0x80000001u, 0x007FFFFFu, 0x00800000u,
        0x3F000000u, 0xBF000000u, 0x3F800000u, 0xBF800000u,
        0x437F0000u, 0x477FFF00u, 0xC7000000u, 0x7F7FFFFFu,
        0x7F800000u, 0xFF800000u, 0x7F800001u, 0xFF812345u, 0x7FC01234u, 0xFFC01234u
    };
    auto* cpu = TryGetCpuContext();
    const auto savedGqr = cpu->gqr[I];
    const auto savedFpscr = cpu->fpscr;
    const auto savedChecked = GuestFlat::checked;
    for (uint32_t type : {0u, 4u, 5u, 6u, 7u}) for (uint32_t scale = 0; scale < 64; ++scale)
    for (unsigned n = 0; n < std::size(edges); ++n) {
        // Include ignored GQR bits and a different type/scale in the unused half.
        const uint32_t half = (scale << 8) | type | 0xC0F8u;
        const uint32_t loadGqr = (half << 16) | 0x2105u;
        const uint32_t storeGqr = half | 0x21050000u;
        const uint64_t raw = (uint64_t(edges[n]) << 32) | edges[(n + 7) % std::size(edges)];
        const double value = PpcBitCastToDoubleInline(raw);
        for (unsigned mode = 0; mode < 5; ++mode) {
            const uint32_t addr = mode == 0 || mode == 4 ? 32u : mode == 1 ? 0xCC008000u : mode == 2 ? 0u : 0xFFFFFF00u;
            constexpr uint32_t offset = 17;
            // float pairs on the stack take the flat route instead of the page table.
            PsqTestMemory::directStack = mode == 4;
            GuestFlat::checked = mode != 4;
            PsqTestMemory::bytes.fill(0xCD);
            BigEndian::Write64(PsqTestMemory::Pointer(addr), raw);
            const auto expected = PpcBitCastToU64Inline(ReferenceLoad<W>(type, scale, addr));
            if (mode == 0 && type == 0 && scale == 0) {
                for (bool checked : {false, true}) {
                    GuestFlat::checked = checked;
                    PsqTestMemory::accesses = 0;
                    const double result = PPC_PsqLGqrInline<W, I>(0, addr);
                    Require(PpcBitCastToU64Inline(result) == expected, "float GQR load");
                    Require(PsqTestMemory::accesses == unsigned(checked), "float GQR load route");
                }
            }
            PsqTestMemory::accesses = 0;
            double loaded;
            if (mode == 0) loaded = PPC_PsqLResolvedStateInline<W, I>(loadGqr, PsqTestMemory::Pointer(addr) - offset, offset, addr);
            else if (mode == 1) loaded = PPC_PsqLResolvedStateInline<W, I>(loadGqr, nullptr, offset, addr);
            else if (mode == 2) loaded = PPC_PsqLStateInline<W, I, false>(loadGqr, addr);
            else loaded = PPC_PsqLStateInline<W, I, true>(loadGqr, addr);
            Require(PpcBitCastToU64Inline(loaded) == expected, "load bits / lane order");
            if (mode == 0) {
                const double gqrLoaded = PPC_PsqLResolvedGqrInline<W, I>(
                    TryGetCpuContext(), loadGqr, PsqTestMemory::Pointer(addr) - offset, offset, addr);
                Require(PpcBitCastToU64Inline(gqrLoaded) == expected, "hoisted-GQR resolved load bits");
            }
            Hash(expected);
            const size_t width = (type == 0 ? 4u : (type == 4 || type == 6) ? 1u : 2u) * (2u - W);
            Require(PsqTestMemory::accesses == ((mode == 0 || mode == 4) ? 0u : 1u), "load route");
            if (PsqTestMemory::accesses) Require(PsqTestMemory::address == addr && PsqTestMemory::width == width, "load slow address / width");

            const bool stack = mode >= 3;
            // Unchecked plain RAM (mode 0) and the direct stack (mode 4) never reach Memory::.
            const bool direct = mode == 0 || mode == 4;
            if constexpr (W == 1u) {
                GuestFlat::checked = mode != 0;
                cpu->gqr[I] = stack ? loadGqr : storeGqr;
                PsqTestMemory::accesses = 0;
                const double result = stack ? PPC_PsqLStackInline<W, I>(cpu, addr)
                                            : PPC_PsqLGqrInline<W, I>(cpu, loadGqr, addr);
                Require(PpcBitCastToU64Inline(result) == expected, "single GQR load bits");
                Require(PsqTestMemory::accesses == unsigned(!direct) &&
                        (direct || (PsqTestMemory::address == addr && PsqTestMemory::width == width)),
                        "single GQR load route");
                GuestFlat::checked = savedChecked;
            }

            PsqTestMemory::bytes.fill(0xCD);
            ReferenceStore<W>(type, scale, addr, value);
            const auto expectedBytes = PsqTestMemory::bytes;
            if constexpr (W == 1u) {
                GuestFlat::checked = mode != 0;
                cpu->gqr[I] = stack ? storeGqr : loadGqr;
                PsqTestMemory::bytes.fill(0xCD);
                PsqTestMemory::accesses = 0;
                if (stack) PPC_PsqStStackInline<W, I>(cpu, addr, value);
                else PPC_PsqStGqrInline<W, I>(cpu, storeGqr, addr, value);
                Require(PsqTestMemory::bytes == expectedBytes, "single GQR store bytes");
                Require(PsqTestMemory::accesses == unsigned(!direct) &&
                        (direct || (PsqTestMemory::address == addr && PsqTestMemory::width == width)),
                        "single GQR store route");
                GuestFlat::checked = savedChecked;
            }
            if (mode == 0 && type == 0 && scale == 0) {
                for (bool checked : {false, true}) {
                    GuestFlat::checked = checked;
                    PsqTestMemory::bytes.fill(0xCD);
                    PsqTestMemory::accesses = 0;
                    PPC_PsqStGqrInline<W, I>(0, addr, value);
                    Require(PsqTestMemory::bytes == expectedBytes, "float GQR store");
                    Require(PsqTestMemory::accesses == unsigned(checked), "float GQR store route");
                    if (PsqTestMemory::accesses) Require(PsqTestMemory::address == addr && PsqTestMemory::width == width, "float GQR store address / width");
                }
            }
            PsqTestMemory::bytes.fill(0xCD);
            PsqTestMemory::accesses = 0;
            if (mode == 0) PPC_PsqStResolvedStateInline<W, I>(storeGqr, PsqTestMemory::Pointer(addr) - offset, offset, addr, value);
            else if (mode == 1) PPC_PsqStResolvedStateInline<W, I>(storeGqr, nullptr, offset, addr, value);
            else if (mode == 2) PPC_PsqStStateInline<W, I, false>(storeGqr, addr, value);
            else PPC_PsqStStateInline<W, I, true>(storeGqr, addr, value);
            Require(PsqTestMemory::bytes == expectedBytes, "store bits / untouched lanes");
            Hash(PsqTestMemory::ReadHost<uint64_t>(PsqTestMemory::Pointer(addr)));
            Require(PsqTestMemory::accesses == ((mode == 0 || mode == 4) ? 0u : 1u), "store route");
            if (PsqTestMemory::accesses) Require(PsqTestMemory::address == addr && PsqTestMemory::width == width, "store slow address / width");
            if (mode == 0) {
                PsqTestMemory::bytes.fill(0xCD);
                PPC_PsqStResolvedGqrInline<W, I>(
                    TryGetCpuContext(), storeGqr, PsqTestMemory::Pointer(addr) - offset, offset, addr, value);
                Require(PsqTestMemory::bytes == expectedBytes, "hoisted-GQR resolved store bytes");
            }
        }
    }
    Require(cpu->fpscr == savedFpscr, "PSQ modified FPSCR");
    GuestFlat::checked = savedChecked;
    cpu->gqr[I] = savedGqr;
}

// derived from dolphin hwtests f28077b1, cputest/nan.cpp (ps_sum0 and ps_sum1).
static void CheckHwtestsSumLanes() {
    constexpr uint32_t addr = 32u;
    BigEndian::Write64(PsqTestMemory::Pointer(addr), 0x7F8000087F800009ull);
    const double c = PPC_PsqLGqrInline<0, 0>(0, addr);
    const double a = PpcPackPairedBitsInline(0x7F800008u, 0x7F800005u);
    const double b = PpcPackPairedBitsInline(0x7F800006u, 0x7FC00010u);
    // only the sum quiets its first nan. the copied lane stays signaling.
    Require(PpcBitCastToU64Inline(PPC_PsSum0Inline(a, b, c)) == 0x7FC000087F800009ull,
            "ps_sum0 changed the nan payload or quieted the loaded ps1");
    Require(PpcBitCastToU64Inline(PPC_PsSum1Inline(a, b, c)) == 0x7F8000087FC00008ull,
            "ps_sum1 changed the nan payload or quieted the loaded ps0");
    const double zero = PpcPackPairedBitsInline(0, 0x7F800005u);
    const double negativeNan = PpcPackPairedBitsInline(0x7F800006u, 0xFFC00010u);
    Require(PpcBitCastToU64Inline(PPC_PsSum1Inline(zero, negativeNan, c)) == 0x7F800008FFC00010ull,
            "ps_sum1 lost the loaded ps0 or the negative nan addend");
}

static void CheckU8Scale0LiteralBytes() {
    struct Case {
        uint32_t ps0Bits;
        uint32_t ps1Bits;
        uint8_t expect0;
        uint8_t expect1;
    };
    constexpr Case cases[] = {
        {0x7FC01234u, 0xFFC01234u, 255u, 0u},
        {0xFF812345u, 0x7F800001u, 0u, 255u},
        {0x7F800001u, 0xFF800000u, 255u, 0u},   // +sNaN, -Inf
        {0x7F800000u, 0x80000000u, 255u, 0u},   // +Inf, -0.0f
        {0xBF800000u, 0x3F000000u, 0u, 0u},     // -1.0f, 0.5f
        {0x437EE666u, 0x437F0000u, 254u, 255u}, // 254.9f, 255.0f
        {0x43960000u, 0x42280000u, 255u, 42u},  // 300.0f, 42.0f
    };
    constexpr uint32_t addr = 32u;
    constexpr uint32_t offset = 17u;
    constexpr uint32_t u8Scale0StoreGqr = 4u;
    for (const auto& c : cases) {
        const double value = PpcBitCastToDoubleInline((uint64_t(c.ps0Bits) << 32) | c.ps1Bits);
        const uint16_t packed = PpcQuantizePairPsqU8Scale0PackedInline(value);
        Require((packed >> 8) == c.expect0 && (packed & 0xFFu) == c.expect1,
                "U8 scale-0 SIMD packed byte mismatch");

        PsqTestMemory::bytes.fill(0xCD);
        PPC_PsqStResolvedGqrInline<0, 0>(TryGetCpuContext(), u8Scale0StoreGqr,
                                         PsqTestMemory::Pointer(addr) - offset, offset, addr, value);
        Require(PsqTestMemory::bytes[addr] == c.expect0 && PsqTestMemory::bytes[addr + 1] == c.expect1,
                "U8 scale-0 resolved paired store byte mismatch");

        PsqTestMemory::bytes.fill(0xCD);
        PPC_PsqStResolvedGqrInline<1, 0>(TryGetCpuContext(), u8Scale0StoreGqr,
                                         PsqTestMemory::Pointer(addr) - offset, offset, addr, value);
        Require(PsqTestMemory::bytes[addr] == c.expect0 && PsqTestMemory::bytes[addr + 1] == 0xCDu,
                "U8 scale-0 resolved single store byte mismatch");
    }
}

// The per-lane scalar formula the integer pair loads used before they stayed in the vector domain.
template <typename T> static uint64_t ScalarPairLoadBits(T ps0, T ps1, uint32_t scale) {
    return PpcBitCastToU64Inline(
        PpcMakePairedResultInline(PpcDequantizePsqInline(ps0, scale), PpcDequantizePsqInline(ps1, scale)).d);
}

template <typename T> static void CheckIntegerPairLoad(T ps0, T ps1, uint32_t scale) {
    using U = std::make_unsigned_t<T>;
    constexpr uint32_t addr = 64u;
    constexpr uint32_t offset = 17u;
    uint8_t* host = PsqTestMemory::Pointer(addr);
    if constexpr (sizeof(T) == 1) {
        host[0] = static_cast<U>(ps0);
        host[1] = static_cast<U>(ps1);
    } else {
        BigEndian::Write16(host, static_cast<U>(ps0));
        BigEndian::Write16(host + 2, static_cast<U>(ps1));
    }
    const uint64_t expected = ScalarPairLoadBits(ps0, ps1, scale);
    Require(PpcBitCastToU64Inline(PpcLoadPairPsqIntegerFastInline<T>(addr, scale)) == expected, "fast integer pair load");
    Require(PpcBitCastToU64Inline(PpcLoadPairPsqIntegerResolvedInline<T>(host - offset, offset, addr, scale)) == expected,
            "resolved integer pair load");
    Require(PpcBitCastToU64Inline(PpcLoadPairPsqIntegerResolvedInline<T>(nullptr, offset, addr, scale)) == expected,
            "resolved-fallback integer pair load");
    for (const bool direct : {false, true}) {
        PsqTestMemory::directStack = direct;
        Require(PpcBitCastToU64Inline(PpcLoadPairPsqIntegerStackInline<T>(addr, scale)) == expected,
                "stack integer pair load");
    }
    PsqTestMemory::directStack = false;
}

// Every value of each lane against a representative set in the other lane, for every scale.
template <typename T> static void CheckIntegerPairLoads() {
    constexpr T lo = std::numeric_limits<T>::min();
    constexpr T hi = std::numeric_limits<T>::max();
    const T others[] = {0, 1, static_cast<T>(-1), lo, hi, static_cast<T>(0x55), static_cast<T>(lo + 1)};
    for (uint32_t scale = 0; scale < 64; ++scale) {
        for (int64_t value = lo; value <= hi; ++value) {
            for (const T other : others) {
                CheckIntegerPairLoad<T>(static_cast<T>(value), other, scale);
                CheckIntegerPairLoad<T>(other, static_cast<T>(value), scale);
            }
        }
    }
}

static std::vector<float> U8StoreInputs() {
    std::vector<float> inputs;
    for (const uint32_t bits : {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu,
                                0x00800000u, 0x80800000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F800000u, 0xFF800000u,
                                0x7F800001u, 0xFF800001u, 0x7FBFFFFFu, 0x7FC00000u, 0xFFC00000u, 0x7FC01234u,
                                0xFFC01234u, 0x7FFFFFFFu, 0x4F000000u, 0xCF000000u, 0x5F000000u}) {
        inputs.push_back(PpcBitCastToFloatInline(bits));
    }
    // Every quarter step through both scales' ranges (scale 61 multiplies by 1/8), plus values just around
    // each integer boundary.
    for (int quarter = -64; quarter <= 2100 * 4; ++quarter) {
        inputs.push_back(static_cast<float>(quarter) * 0.25f);
    }
    for (int boundary = 0; boundary <= 2048; ++boundary) {
        const float b = static_cast<float>(boundary);
        inputs.push_back(std::nextafter(b, -1.0f));
        inputs.push_back(std::nextafter(b, 3000.0f));
    }
    return inputs;
}

template <uint32_t Scale> static void CheckU8PairStore(float ps0, float ps1) {
    constexpr uint32_t addr = 96u;
    constexpr uint32_t offset = 17u;
    const auto quantize = [](float lane) {
        const float scaled = Scale == 0u ? lane : lane / 8.0f;
        if (std::isnan(lane)) return std::signbit(lane) ? uint8_t{0} : uint8_t{255};
        return static_cast<uint8_t>(std::clamp(scaled, 0.0f, 255.0f));
    };
    const uint8_t expect0 = quantize(ps0);
    const uint8_t expect1 = quantize(ps1);
    const double value = PpcPackPairedBitsInline(PpcBitCastToU32Inline(ps0), PpcBitCastToU32Inline(ps1));
    uint8_t* host = PsqTestMemory::Pointer(addr);
    const auto verify = [&](const char* message) {
        Require(host[-1] == 0xCDu && host[0] == expect0 && host[1] == expect1 && host[2] == 0xCDu, message);
        host[-1] = host[0] = host[1] = host[2] = 0xCDu;
    };
    host[-1] = host[0] = host[1] = host[2] = 0xCDu;
    for (const bool direct : {false, true}) {
        PsqTestMemory::directStack = direct;
        if constexpr (Scale == 0u) PpcStorePairPsqU8Scale0FastInline(addr, value);
        else PpcStorePairPsqU8Scale61FastInline(addr, value);
        verify("fast U8 pair store bytes");
        PpcStorePairPsqQuantizedStackInline<uint8_t>(addr, value, Scale);
        verify("stack U8 pair store bytes");
    }
    PsqTestMemory::directStack = false;
    for (uint8_t* resolved : {host - offset, static_cast<uint8_t*>(nullptr)}) {
        if constexpr (Scale == 0u) PpcStorePairPsqU8Scale0ResolvedInline(resolved, offset, addr, value);
        else PpcStorePairPsqU8Scale61ResolvedInline(resolved, offset, addr, value);
        verify("resolved U8 pair store bytes");
    }
    const uint16_t packed = Scale == 0u ? PpcQuantizePairPsqU8Scale0PackedInline(value)
                                        : PpcQuantizePairPsqU8Scale61PackedInline(value);
    Require(packed == ((uint16_t(expect0) << 8) | expect1), "U8 packed quantizer value");
}

static void CheckU8PairStores() {
    static const std::vector<float> inputs = U8StoreInputs();
    const float others[] = {0.0f, -0.0f, 1.0f, 255.0f, 256.0f, 2040.0f, -1.0f,
                            PpcBitCastToFloatInline(0x7FC01234u), PpcBitCastToFloatInline(0x7F800001u),
                            PpcBitCastToFloatInline(0x00000001u), std::numeric_limits<float>::infinity()};
    for (const float value : inputs) {
        for (const float other : others) {
            CheckU8PairStore<0>(value, other);
            CheckU8PairStore<0>(other, value);
            CheckU8PairStore<61>(value, other);
            CheckU8PairStore<61>(other, value);
        }
    }
}

template <uint32_t W> static void CheckScalarFloatStore(double x, uint32_t lane, bool stack) {
    constexpr uint32_t addr = 0x41;
    constexpr size_t width = W ? 4 : 8;
    auto* host = PsqTestMemory::Pointer(addr);
    std::memset(host - 1, 0xA5, 10);
    PsqTestMemory::accesses = 0;
    if (stack) PPC_PsqStKnownStackScalarInline<W, 0u, 0u>(nullptr, addr, x);
    else PPC_PsqStKnownScalarInline<W, 0u, 0u>(nullptr, addr, x);
    const uint64_t got = PsqTestMemory::ReadHost<uint64_t>(host);
    const uint64_t want = (uint64_t{lane} << 32) | (W ? 0xA5A5A5A5u : lane);
    Require(got == want && host[-1] == 0xA5 && host[8] == 0xA5, "scalar psq_st bytes");
    Require(PsqTestMemory::accesses == unsigned(GuestFlat::checked) &&
                (!GuestFlat::checked || (PsqTestMemory::address == addr && PsqTestMemory::width == width)),
            "scalar psq_st route or width");
    Hash(got);
}

static void CheckScalarPairStoreOne(double x, uint32_t lane) {
    const uint64_t pair = (uint64_t{lane} << 32) | lane;
    Require(PpcScalarPairPsqFloatStoreBytesInline(x) == __builtin_bswap64(pair), "scalar psq_st byte form");
    const bool saved = GuestFlat::checked;
    constexpr uint32_t slot = 0x80018041u;
    for (bool checked : {false, true}) {
        GuestFlat::checked = checked;
        PsqTestMemory::directStack = !checked;
        for (bool stack : {false, true}) {
            CheckScalarFloatStore<0>(x, lane, stack);
            CheckScalarFloatStore<1>(x, lane, stack);
        }
        PsqTestMemory::directStack = false;
        PsqTestMemory::accesses = 0;
        auto* host = PsqTestMemory::Pointer(slot);
        std::memset(host - 1, 0xA5, 10);
        PpcStorePairPsqFloatStackFromScalarDInline<24>(slot, x);
        Require(PsqTestMemory::ReadHost<uint64_t>(host) == pair && host[-1] == 0xA5 && host[8] == 0xA5 &&
                    PsqTestMemory::accesses == unsigned(checked) &&
                    (!checked || (PsqTestMemory::address == slot && PsqTestMemory::width == 8)),
                "displaced scalar stack psq_st changed the bytes or checked route");
    }
    GuestFlat::checked = saved;
}

static void CheckScalarPairStoreOne(double x) {
    CheckScalarPairStoreOne(x, PpcConvertToSingleFTZInline(PpcBitCastToU64Inline(x)));
}

template <uint32_t W, uint32_t Gqr> static void CheckScalarSourceRoutes() {
    constexpr uint32_t addr = 37, offset = 5, index = 6;
    constexpr uint32_t type = Gqr & 7u;
    CpuContext cpu{};
    cpu.gqr[index] = Gqr;
    if constexpr (W == 0 && type == 0) {
        const double large = PpcBitCastToDoubleInline(0x5000000000000000ull);
        PPC_PsqStInline<W, index>(&cpu, addr, PpcPsqStoreSource{large, PpcExtendedPs1{large}});
        Require(PsqTestMemory::ReadHost<uint64_t>(PsqTestMemory::Pointer(addr)) == 0x4000000040000000ull,
                "float psq_st must convert both extended lanes with the same bit extraction");
    }
    volatile double input = PpcBitCastToDoubleInline(0x3FFFFFFFFFFFFFFFull);
    volatile float rounded = static_cast<float>(input);
    const uint32_t first = type == 0 ? 0x3FFFFFFFu : PpcBitCastToU32Inline(rounded);
    for (auto source : {PpcPsqStoreSource{input}, PpcPsqStoreSource{input, -2.0f}}) {
        const uint32_t second = source.ps1 ? 0xC0000000u : first;
        const double pair = PpcBitCastToDoubleInline((uint64_t{first} << 32) | second);
        PsqTestMemory::bytes.fill(0xCD);
        ReferenceStore<W>(type, (Gqr >> 8) & 63u, addr, pair);
        const auto expected = PsqTestMemory::bytes;
        const auto check = [&](auto store) {
            PsqTestMemory::bytes.fill(0xCD);
            store();
            Require(PsqTestMemory::bytes == expected, "scalar psq_st source conversion or second lane");
        };
        check([&] { PPC_PsqStInline<W, index>(&cpu, addr, source); });
        check([&] { PPC_PsqStStackInline<W, index>(&cpu, addr, source); });
        check([&] { PPC_PsqStStateInline<W, index, false>(Gqr, addr, source); });
        check([&] { PPC_PsqStStateInline<W, index, true>(Gqr, addr, source); });
        check([&] { PPC_PsqStKnownInline<W, index, Gqr>(&cpu, addr, source); });
        check([&] { PPC_PsqStKnownStackInline<W, index, Gqr>(&cpu, addr, source); });
        CpuContext other{};
        other.gqr[index] = type == 0 ? 7u : 0u;
        check([&] { PPC_PsqStGqrInline<W, index>(&other, Gqr, addr, source); });
        for (auto* host : {PsqTestMemory::Pointer(addr) - offset, static_cast<uint8_t*>(nullptr)}) {
            check([&] { PPC_PsqStResolvedInline<W, index>(&cpu, host, offset, addr, source); });
            check([&] { PPC_PsqStResolvedGqrInline<W, index>(&other, Gqr, host, offset, addr, source); });
            check([&] { PPC_PsqStResolvedStateInline<W, index>(Gqr, host, offset, addr, source); });
            check([&] { PPC_PsqStKnownResolvedInline<W, index, Gqr>(&cpu, host, offset, addr, source); });
        }
    }
}

template <size_t Count> static void CheckStackFprGroup(const double (&values)[Count]) {
    // The overlapping layouts also check the descending order of the two writes per register.
    for (size_t pairOffset : {8u, 0u, 16u}) {
        std::array<uint8_t, 16 * Count + 16> expected;
        expected.fill(0xCD);
        auto actual = expected;
        for (size_t i = Count; i-- > 0;) {
            auto* slot = expected.data() + 3 + 16 * i;
            BigEndian::Write64(slot, PpcBitCastToU64Inline(values[i]));
            const uint32_t lane = PpcConvertToSingleFTZInline(PpcBitCastToU64Inline(values[i]));
            BigEndian::Write32(slot + pairOffset, lane);
            BigEndian::Write32(slot + pairOffset + 4, lane);
        }
        auto* base = actual.data() + 3;
        PpcSaveStackFprsInline(base, base + pairOffset, values);
        Require(actual == expected, "stack FPR save changed bytes, order or adjacent memory");
        if (pairOffset != 8) continue;

        for (size_t i = 0; i + 1 < Count; i += 2) {
            double low, high;
            PpcRestoreStackFprsInline(base + 16 * i, low, high);
            Require(PpcBitCastToU64Inline(low) == PpcBitCastToU64Inline(values[i]) &&
                    PpcBitCastToU64Inline(high) == PpcBitCastToU64Inline(values[i + 1]),
                    "stack FPR restore changed the original double payload");
        }
    }
}

static void CheckStackFprs() {
    constexpr uint64_t edges[] = {
        0ull, 0x8000000000000000ull, 1ull, 0x8000000000000001ull, 0x36A0000000000001ull,
        0xB80FFFFFFFFFFFFFull, 0x3810000000000000ull, 0x3FF0000010000000ull, 0x47EFFFFFF0000000ull,
        0xC7F0000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
        0x7FF0000000000001ull, 0x7FF0000020000000ull, 0xFFF4000000000000ull, 0x7FF8123456789ABCull,
        0xFFF8000000000000ull
    };
    uint64_t state = 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < 8192; ++i) {
        double values[4];
        for (size_t lane = 0; lane < 4; ++lane) {
            state ^= state << 13; state ^= state >> 7; state ^= state << 17;
            values[lane] = PpcBitCastToDoubleInline(i < std::size(edges) ? edges[(i + lane) % std::size(edges)] : state);
        }
        CheckStackFprGroup({values[0], values[1]});
        CheckStackFprGroup({values[0], values[1], values[2]});
        CheckStackFprGroup(values);
    }
}

static void CheckQuietPairStores() {
    const uint32_t values[] = {0u, 0x80000000u, 1u, 0x807FFFFFu, 0x00800000u, 0x3F800000u,
                               0x7F800000u, 0xFF800000u, 0x7FC12345u, 0xFFC00001u};
    const bool saved = GuestFlat::checked;
    GuestFlat::checked = false;
    Require(!MemoryInline::ResolvePsqPairHostD<32760>(0xCE000100u), "displacement window overlaps MMIO");
    Require(!MemoryInline::ResolvePsqPairHostD<0>(0x41u), "displacement window wraps");
    Require(MemoryInline::ResolvePsqPairHostD<-32768>(0u) == PsqTestMemory::Pointer(0u),
            "displacement window starts at zero");
    Require(MemoryInline::ResolvePsqPairHostD<32760>(0x80010100u) == PsqTestMemory::Pointer(0x80010100u),
            "ordinary displaced RAM slot");
    for (bool checked : {false, true}) {
        GuestFlat::checked = checked;
        for (uint32_t addr : {0x41u, 0xCBFFFFFCu, 0xCC008000u, 0xFFFFFFFEu}) {
            for (uint32_t a : values) for (uint32_t b : values) {
                const auto pair = PpcMakePairInline(PpcBitCastToFloatInline(a), PpcBitCastToFloatInline(b));
                PsqTestMemory::bytes.fill(0xA5);
                PsqTestMemory::accesses = 0;
                PPC_PsqStKnownInline<0u, 0u, 0u>(nullptr, addr, PpcM128ToPsInline(pair));
                const auto expected = PsqTestMemory::bytes;
                const auto accesses = PsqTestMemory::accesses;
                PsqTestMemory::bytes.fill(0xA5);
                PsqTestMemory::accesses = 0;
                PpcStoreQuietPairPsqFloatInline(addr, pair);
                Require(PsqTestMemory::bytes == expected && PsqTestMemory::accesses == accesses,
                        "arithmetic psq_st changed the bytes or checked access count");
                PsqTestMemory::bytes.fill(0xA5);
                PsqTestMemory::accesses = 0;
                PpcStoreQuietPairPsqFloatInline<-2048>(addr, pair);
                Require(PsqTestMemory::bytes == expected && PsqTestMemory::accesses == accesses,
                        "displaced arithmetic psq_st changed the bytes or checked access count");
                if (addr == 0x41u) {
                    PsqTestMemory::bytes.fill(0xA5);
                    PsqTestMemory::accesses = 0;
                    PpcStoreQuietPairPsqFloatInline<-32768>(addr, pair);
                    Require(PsqTestMemory::bytes == expected && PsqTestMemory::accesses == accesses,
                            "minimum displacement psq_st changed the bytes or checked access count");
                    const auto bits = PpcBitCastToU64Inline(PpcLoadPairPsqFloatFastInline(addr));
                    PsqTestMemory::accesses = 0;
                    Require(PpcBitCastToU64Inline(PpcLoadPairPsqFloatDInline<2047>(addr)) == bits &&
                                PsqTestMemory::accesses == unsigned(checked), "displaced psq_l bits or route");
                    PsqTestMemory::accesses = 0;
                    Require(PpcBitCastToU64Inline(PpcLoadPairPsqFloatDInline<-32768>(addr)) == bits &&
                                PpcBitCastToU64Inline(PpcLoadPairPsqFloatDInline<32760>(addr)) == bits &&
                                PsqTestMemory::accesses == 2u * unsigned(checked),
                            "stack displacement psq_l bits or route");
                }
            }
        }
    }
    GuestFlat::checked = saved;
}

static void CheckScalarPairStores() {
    // discarded fraction bits, underflow, overflow and nan payloads ignore host rounding.
    CheckScalarPairStoreOne(PpcBitCastToDoubleInline(0x3FF000001FFFFFFFull), 0x3F800000u);
    CheckScalarPairStoreOne(PpcBitCastToDoubleInline(0x380FFFFFFFFFFFFFull), 0x00000000u);
    CheckScalarPairStoreOne(PpcBitCastToDoubleInline(0xB80FFFFFFFFFFFFFull), 0x80000000u);
    CheckScalarPairStoreOne(PpcBitCastToDoubleInline(0x47EFFFFFFFFFFFFFull), 0x7F7FFFFFu);
    CheckScalarPairStoreOne(PpcBitCastToDoubleInline(0x7FF0000000000001ull), 0x7F800000u);
    for (uint32_t bits : {0x7F800001u, 0xFF812345u, 0x7FC12345u}) {
        const double scalar = PpcWidenSingleBitsInline(bits);
        const uint64_t expected = (uint64_t{bits} << 32) | bits;
        Require(PpcBitCastToU64Inline(PPC_PsFromScalarInline(scalar)) == expected, "scalar nan to paired bits");
        Require(PpcScalarPairPsqFloatStoreBytesInline(scalar) == __builtin_bswap64(expected),
                "scalar nan to psq_st bytes");
    }
    auto fromBits = [](uint64_t bits) { double d; std::memcpy(&d, &bits, 8); return d; };
    // Single-precision classes (exact widenings): zeros, denormals, normals, infinities, quiet and
    // signaling NaNs, both signs, and a stride over every pattern.
    for (uint32_t bits : {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00800000u, 0x3F800000u,
                          0x7F7FFFFFu, 0x7F800000u, 0xFF800000u, 0x7F800001u, 0x7FBFFFFFu, 0x7FC00000u,
                          0xFFC00001u, 0xFF800001u}) {
        CheckScalarPairStoreOne(PpcWidenSingleBitsInline(bits));
    }
    for (uint64_t bits = 0; bits <= 0xFFFFFFFFull; bits += 65537u)
        CheckScalarPairStoreOne(PpcWidenSingleBitsInline(static_cast<uint32_t>(bits)));
    // Doubles the narrowing rounds: past FLT_MAX, below the single denormal range, single-denormal
    // results, signaling double NaNs, and random patterns.
    for (uint64_t bits : {0x47EFFFFFF0000000ull, 0x47F0000000000000ull, 0x3690000000000000ull, 0x36A0000000000001ull,
                          0x380FFFFFFFFFFFFFull, 0x3810000000000000ull, 0x7FF0000000000001ull, 0xFFF4000000000000ull,
                          0x7FF8000000000001ull, 0x0000000000000001ull, 0x8000000000000001ull}) {
        CheckScalarPairStoreOne(fromBits(bits));
    }
    uint64_t state = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 200000; ++i) {
        state ^= state << 13; state ^= state >> 7; state ^= state << 17;
        CheckScalarPairStoreOne(fromBits(state));
        // Exponents near the single range, where rounding and denormal results happen.
        CheckScalarPairStoreOne(fromBits((state & 0x800FFFFFFFFFFFFFull) | (static_cast<uint64_t>(0x360 + (state >> 52) % 0x40) << 52)));
    }
}

// The single range check must reject exactly what the old wrap check plus two MMIO checks rejected.
static void CheckPsqWriteSlowPathRange() {
    const auto needsPolicy = [](uint32_t addr) { return MemoryInline::FlatWriteSpanNeedsPolicy(addr, 8); };
    const auto old = [](uint32_t addr) {
        const auto mmio = [](uint32_t a) { return (a & 0xFE000000u) == 0xCC000000u; };
        return addr > UINT32_MAX - 7u || mmio(addr) || mmio(addr + 7u);
    };
    // Both forms only change value next to these edges; sweep 64 KiB around each and stride the rest.
    uint64_t mismatches = 0;
    for (uint32_t edge : {0u, 0xCC000000u, 0xCE000000u}) {
        for (uint32_t offset = 0; offset < 0x10000u; ++offset) {
            const uint32_t addr = edge - 0x8000u + offset;
            mismatches += needsPolicy(addr) != old(addr);
        }
    }
    for (uint64_t addr = 0; addr <= UINT32_MAX; addr += 4093u) {
        mismatches += needsPolicy(static_cast<uint32_t>(addr)) != old(static_cast<uint32_t>(addr));
    }
    Require(mismatches == 0, "psq write range check differs from the wrap and MMIO checks");
    Require(needsPolicy(0xCBFFFFF9u) && !needsPolicy(0xCBFFFFF8u) &&
                needsPolicy(0xCDFFFFFFu) && !needsPolicy(0xCE000000u) &&
                needsPolicy(0xFFFFFFF9u) && !needsPolicy(0xFFFFFFF8u),
            "psq write range boundaries");
}

static void CheckPsqAccessPolicy() {
    const bool saved = GuestFlat::checked;
    GuestFlat::checked = false;
    constexpr uint64_t bits = 0x3F800000C0000000ull;
    for (uint32_t addr : {0xCBFFFFF9u, 0xCC008000u, 0xCDFFFFFFu, 0xFFFFFFF9u}) {
        BigEndian::Write64(PsqTestMemory::Pointer(addr), bits);
        PsqTestMemory::accesses = 0;
        Require(PpcBitCastToU64Inline(PPC_PsqLGqrInline<0>(0, addr)) == bits &&
                    PsqTestMemory::accesses == 1 && PsqTestMemory::address == addr && PsqTestMemory::width == 8,
                "float pair load bypassed checked memory");
        Require(PpcBitCastToU64Inline(PpcLoadPairPsqFloatDInline<-8>(addr)) == bits &&
                    PsqTestMemory::accesses == 2 && PsqTestMemory::address == addr && PsqTestMemory::width == 8,
                "displaced float pair load bypassed checked memory");
    }
    GuestFlat::checked = saved;
}

// The narrow PSQ helpers take the flat route only when all of their bytes are plain RAM.
template <uint32_t Size> static void CheckPsqFlatWidthGuard() {
    const bool saved = GuestFlat::checked;
    GuestFlat::checked = false;
    for (uint32_t edge : {0u, 0xCC000000u, 0xCE000000u}) {
        for (uint32_t offset = 0; offset < 64u; ++offset) {
            const uint32_t addr = edge - 32u + offset;
            Require((PpcTryGetPsqFlatHostInline<Size>(addr) == nullptr) ==
                        MemoryInline::FlatWriteSpanNeedsPolicy(addr, Size),
                    "psq flat width guard differs from the span policy");
        }
    }
    Require(PpcTryGetPsqFlatHostInline<Size>(0xCC000000u - Size) != nullptr &&
                PpcTryGetPsqFlatHostInline<Size>(0xCC000001u - Size) == nullptr &&
                PpcTryGetPsqFlatHostInline<Size>(0xCDFFFFFFu) == nullptr &&
                PpcTryGetPsqFlatHostInline<Size>(0xCE000000u) != nullptr &&
                PpcTryGetPsqFlatHostInline<Size>(0u - Size) != nullptr &&
                (Size == 1 || PpcTryGetPsqFlatHostInline<Size>(1u - Size) == nullptr),
            "psq flat width guard boundaries");
    GuestFlat::checked = true;
    Require(PpcTryGetPsqFlatHostInline<Size>(0x40u) == nullptr, "psq flat width guard ignored checked access");
    GuestFlat::checked = saved;
}

static void CheckPsqFlatNarrowAccesses() {
    CheckPsqFlatWidthGuard<1>();
    CheckPsqFlatWidthGuard<2>();
    CheckPsqFlatWidthGuard<4>();
    CheckPsqFlatWidthGuard<8>();
    const bool saved = GuestFlat::checked;
    constexpr uint32_t addr = 0x60u;
    for (bool checked : {false, true}) {
        GuestFlat::checked = checked;
        PsqTestMemory::bytes.fill(0xA5);
        PsqTestMemory::accesses = 0;
        PpcWritePairPsqInline<uint8_t>(addr, 0x12u, 0x34u);
        PpcWriteUnpairedPsqInline<uint16_t>(addr + 2u, 0x5678u);
        PpcWritePairPsqInline<uint16_t>(addr + 4u, 0x9ABCu, 0xDEF0u);
        const uint8_t expect[] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0};
        Require(std::memcmp(PsqTestMemory::bytes.data() + addr, expect, sizeof(expect)) == 0 &&
                    PsqTestMemory::bytes[addr - 1] == 0xA5 && PsqTestMemory::bytes[addr + 8] == 0xA5,
                "psq narrow stores wrote the wrong bytes");
        const auto u8 = PpcReadPairPsqInline<uint8_t>(addr);
        const auto u16 = PpcReadPairPsqInline<uint16_t>(addr + 4u);
        const auto u32 = PpcReadPairPsqInline<uint32_t>(addr);
        Require(u8.first == 0x12u && u8.second == 0x34u && u16.first == 0x9ABCu && u16.second == 0xDEF0u &&
                    u32.first == 0x12345678u && u32.second == 0x9ABCDEF0u &&
                    PpcReadUnpairedPsqInline<uint8_t>(addr + 7u) == 0xF0u &&
                    PpcReadUnpairedPsqInline<uint16_t>(addr + 2u) == 0x5678u &&
                    PpcReadUnpairedPsqInline<uint32_t>(addr) == 0x12345678u,
                "psq narrow loads read the wrong bytes");
        Require(PsqTestMemory::accesses == (checked ? 9u : 0u), "psq narrow access took the wrong route");
    }
    // Stores touching an executable guard page (stub pages are 16 bytes) keep the checked route.
    GuestFlat::checked = false;
    PsqTestMemory::executablePage = 7u;
    PsqTestMemory::accesses = 0;
    PpcWritePairPsqInline<uint8_t>(0x6Cu, 0x01u, 0x02u);
    Require(PsqTestMemory::accesses == 0u, "psq store beside an executable page left the flat route");
    const double pair = PpcMakePairedResultInline(3.0f, 4.0f).d;
    PpcWritePairPsqInline<uint8_t>(0x6Fu, 0x03u, 0x04u);
    PpcWriteUnpairedPsqInline<uint32_t>(0x74u, 0x01020304u);
    PpcStorePairPsqU8Scale0FastInline(0x7Eu, pair);
    PpcStorePairPsqU8Scale61FastInline(0x7Cu, pair);
    Require(PsqTestMemory::accesses == 4u && PsqTestMemory::bytes[0x6F] == 0x03 &&
                PsqTestMemory::bytes[0x70] == 0x04 && PsqTestMemory::bytes[0x7E] == 3 &&
                PsqTestMemory::bytes[0x7F] == 4,
            "psq store into an executable guard page took the flat route");
    Require(PpcReadUnpairedPsqInline<uint32_t>(0x74u) == 0x01020304u && PsqTestMemory::accesses == 4u,
            "psq load from an executable guard page left the flat route");
    PsqTestMemory::executablePage = UINT32_MAX;
    GuestFlat::checked = saved;
}

int main(int argc, char** argv) {
    try {
        if (argc > 1) {
            std::signal(SIGABRT, [](int) { std::_Exit(86); });
            const uint32_t type = static_cast<uint32_t>(std::stoul(argv[2]));
            const bool single = std::string(argv[3]) == "1";
            const bool load = std::string(argv[1]) == "load";
            if (single) CheckReservedGqr<1>(type, load, argv[4]);
            else CheckReservedGqr<0>(type, load, argv[4]);
            return 0;
        }
        CheckPsqWriteSlowPathRange();
        CheckPsqAccessPolicy();
        CheckPsqFlatNarrowAccesses();
        CheckExplicitPairGqr<0>();
        CheckExplicitPairGqr<7>();
        const auto saved = MkwGetHostFpControl();
        CpuContext ctx{};
        for (uint32_t ni : {0u, 4u}) for (uint32_t rounding = 0; rounding < 4; ++rounding) {
            ctx.fpscr = ni;
            CpuContextScope scope(&ctx);
#if defined(__x86_64__)
            MkwSetHostFpControl((MkwGetHostFpControl() & ~(3u << 13)) | (rounding << 13));
#endif
            CheckHwtestsSumLanes();
            CheckU8Scale0LiteralBytes();
            CheckU8PairStores();
            // Exhaustive lanes under both NI modes; the default and round-toward-zero MXCSR are enough to show
            // the exact conversions do not depend on rounding.
            if (rounding == 0 || rounding == 3) {
                CheckIntegerPairLoads<uint8_t>(); CheckIntegerPairLoads<int8_t>();
                CheckIntegerPairLoads<uint16_t>(); CheckIntegerPairLoads<int16_t>();
            }
            Check<0, 0>(); Check<1, 0>(); Check<0, 7>(); Check<1, 7>();
            Check<1, 2>(); Check<1, 3>(); Check<1, 4>(); Check<1, 5>();
            CheckSingleStoreRounding<2, uint8_t>(); CheckSingleStoreRounding<3, uint16_t>();
            CheckSingleStoreRounding<4, int8_t>(); CheckSingleStoreRounding<5, int16_t>();
            CheckScalarSourceRoutes<0, 0x21053F00u>(); CheckScalarSourceRoutes<1, 0x21053F00u>();
            CheckScalarSourceRoutes<0, 0x21050107u>(); CheckScalarSourceRoutes<1, 0x21050107u>();
            CheckScalarPairStores();
            CheckStackFprs();
            CheckQuietPairStores();
        }
        MkwRestoreHostMxcsr(saved);
        std::cout << "passed " << checks << " checks, checksum " << std::hex << checksum << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
