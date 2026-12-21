#pragma once


#include "ppc_isa_config.h"
#include "guest_abi/cpu_context.h"
#include "ppc_isa_float.h"
#include "big_endian.h"

#include "ppc_isa_memory.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>


inline uint32_t PpcLoadPsqFloatBitsInline(uint32_t value)
{
    const uint32_t magnitude = value & 0x7FFFFFFFu;
    if (magnitude > 0x7F800000u)
        return value | 0x00400000u;
    return value;
}

inline uint32_t PpcStorePsqFloatBitsInline(uint32_t value)
{
    const uint32_t magnitude = value & 0x7FFFFFFFu;
    if (magnitude < 0x00800000u)
        return value & 0x80000000u;
    if (magnitude > 0x7F800000u)
        return value | 0x00400000u;
    return value;
}


#if defined(__x86_64__)
// Quiet signaling NaNs without converting the payload or flushing subnormals.
inline __m128i PpcLoadPairPsqFloatBitsLanesInline(__m128i lanes)
{
#if defined(__AVX512VL__) && defined(__AVX512DQ__)
    const __mmask8 signaling = _mm_fpclass_ps_mask(_mm_castsi128_ps(lanes), 0x80);
    return _mm_mask_or_epi32(lanes, signaling, lanes, _mm_set1_epi32(0x00400000));
#else
    const __m128i magnitude = _mm_and_si128(lanes, _mm_set1_epi32(0x7FFFFFFF));
    const __m128i nanMask = _mm_cmpgt_epi32(magnitude, _mm_set1_epi32(0x7F800000));
    return _mm_or_si128(lanes, _mm_and_si128(nanMask, _mm_set1_epi32(0x00400000)));
#endif
}

#endif

inline uint64_t PpcLoadPairPsqFloatBitsPackedInline(uint64_t value)
{
#if defined(__x86_64__)
    const __m128i lanes = _mm_cvtsi64_si128(static_cast<long long>(value));
    const __m128i result = PpcLoadPairPsqFloatBitsLanesInline(lanes);
    return static_cast<uint64_t>(_mm_cvtsi128_si64(result));
#elif defined(__aarch64__)
    // Equivalent to applying PpcLoadPsqFloatBitsInline to each 32-bit lane: the
    // x86 body above only ever acts on these same two lanes (the upper 64 bits
    // _mm_cvtsi64_si128 zero-fills never survive the final truncating extract).
    const uint32_t lo = PpcLoadPsqFloatBitsInline(static_cast<uint32_t>(value));
    const uint32_t hi = PpcLoadPsqFloatBitsInline(static_cast<uint32_t>(value >> 32));
    return (static_cast<uint64_t>(hi) << 32) | lo;
#endif
}

#if defined(__x86_64__)
template <bool Quiet = false>
inline __m128i PpcStorePairPsqFloatBitsLanesInline(__m128i lanes)
{
#if defined(__AVX512VL__)
    const __mmask8 tiny = _mm_testn_epi32_mask(lanes, _mm_set1_epi32(0x7F800000));
    if constexpr (!Quiet) {
        lanes = PpcLoadPairPsqFloatBitsLanesInline(lanes);
    }
    return _mm_mask_and_epi32(lanes, tiny, lanes, _mm_set1_epi32(static_cast<int>(0x80000000u)));
#else
    const __m128i magnitude = _mm_and_si128(lanes, _mm_set1_epi32(0x7FFFFFFF));
    const __m128i subnormalMask = _mm_cmplt_epi32(magnitude, _mm_set1_epi32(0x00800000));
    if constexpr (!Quiet) {
        const __m128i nanMask = _mm_cmpgt_epi32(magnitude, _mm_set1_epi32(0x7F800000));
        lanes = _mm_or_si128(lanes, _mm_and_si128(nanMask, _mm_set1_epi32(0x00400000)));
    }
    return _mm_andnot_si128(_mm_and_si128(subnormalMask, magnitude), lanes);
#endif
}
#endif

inline uint64_t PpcStorePairPsqFloatBitsPackedInline(uint64_t value)
{
#if defined(__x86_64__)
    const __m128i lanes = _mm_cvtsi64_si128(static_cast<long long>(value));
    return static_cast<uint64_t>(_mm_cvtsi128_si64(PpcStorePairPsqFloatBitsLanesInline(lanes)));
#elif defined(__aarch64__)
    // Equivalent to applying PpcStorePsqFloatBitsInline to each 32-bit lane;
    // same reasoning as the load-side port above.
    const uint32_t lo = PpcStorePsqFloatBitsInline(static_cast<uint32_t>(value));
    const uint32_t hi = PpcStorePsqFloatBitsInline(static_cast<uint32_t>(value >> 32));
    return (static_cast<uint64_t>(hi) << 32) | lo;
#endif
}

#if defined(__x86_64__)
inline __m128i PpcPsqSwapPairBytesInline(__m128i lanes)
{
    const __m128i order = _mm_setr_epi8(
        static_cast<char>(7), static_cast<char>(6), static_cast<char>(5), static_cast<char>(4),
        static_cast<char>(3), static_cast<char>(2), static_cast<char>(1), static_cast<char>(0),
        static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80),
        static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80));
    return _mm_shuffle_epi8(lanes, order);
}

#endif // defined(__x86_64__)

// host -> packed FPR double, guard already proven by the caller.
inline double PpcLoadPairPsqFloatFromHostInline(const uint8_t* host)
{
#if defined(__x86_64__)
    const __m128i raw = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(host));
    return PpcM128ToPsInline(_mm_castsi128_ps(
        PpcLoadPairPsqFloatBitsLanesInline(PpcPsqSwapPairBytesInline(raw))));
#elif defined(__aarch64__)
    // The x86 path's full 8-byte pshufb reversal plus a same-endian load is,
    // taken together, exactly a 64-bit byteswap of a plain little-endian load:
    // it turns the on-disk [ps0 big-endian][ps1 big-endian] byte layout into a
    // native uint64 with low 32 bits = ps1, high 32 bits = ps0 (this file's
    // documented packed-double lane convention).
    uint64_t raw = 0;
    std::memcpy(&raw, host, sizeof(raw));
    const uint64_t swapped = __builtin_bswap64(raw);
    return PpcBitCastToDoubleInline(PpcLoadPairPsqFloatBitsPackedInline(swapped));
#endif
}

// packed FPR double -> host, guard already proven by the caller.
inline void PpcStorePairPsqFloatToHostInline(uint8_t* host, double value)
{
#if defined(__x86_64__)
    const __m128i lanes = PpcStorePairPsqFloatBitsLanesInline(
        _mm_castps_si128(PpcPsToM128Inline(value)));
    _mm_storel_epi64(reinterpret_cast<__m128i*>(host), PpcPsqSwapPairBytesInline(lanes));
#elif defined(__aarch64__)
    // Inverse of the load path above: bswap64 is its own inverse, so applying
    // it to the quieted packed value reproduces the on-disk big-endian bytes.
    const uint64_t quieted = PpcStorePairPsqFloatBitsPackedInline(PpcBitCastToU64Inline(value));
    const uint64_t swapped = __builtin_bswap64(quieted);
    std::memcpy(host, &swapped, sizeof(swapped));
#endif
}

// A signed six-bit GQR scale and its inverse both fit a normal float exponent.
template <bool Inverse>
inline float PpcPsqScaleFactorInline(uint32_t scale)
{
    const int exponent = static_cast<int>(scale ^ 32u) - 32;
    const int biased = Inverse ? 127 - exponent : 127 + exponent;
    return PpcBitCastToFloatInline(static_cast<uint32_t>(biased) << 23);
}

template <typename SignedType>
inline SignedType PpcScaleAndClampPsqInline(float value, uint32_t scale)
{
    constexpr float kMin = static_cast<float>(std::numeric_limits<SignedType>::min());
    constexpr float kMax = static_cast<float>(std::numeric_limits<SignedType>::max());
    const float scaled = scale == 0u ? value : value * PpcPsqScaleFactorInline<false>(scale);
    // Per IBM Gekko Manual §2.3.4, NaN saturates positively to the integer max.
    if (scaled <= kMin)
    {
        return std::numeric_limits<SignedType>::min();
    }
    if (!(scaled < kMax))
    {
        return std::numeric_limits<SignedType>::max();
    }
    return static_cast<SignedType>(scaled);
}

template <typename SignedType>
inline float PpcDequantizePsqInline(SignedType value, uint32_t scale)
{
    if (scale == 0u)
    {
        return static_cast<float>(value);
    }

    return static_cast<float>(value) * PpcPsqScaleFactorInline<true>(scale);
}

// Packed guest-order integer pair ((ps0 << bits) | ps1, as read from memory) -> packed paired-single double.
// On x86 the little-endian widening puts ps1 in lane 0 and ps0 in lane 1, the packed-double lane order, so the
// pair never leaves the vector domain. Bit-exact with PpcDequantizePsqInline per lane: 8/16-bit integers convert
// to float exactly and the power-of-two factor keeps every product exact and normal, so MXCSR state is irrelevant.
template <typename ValueType>
inline double PpcDequantizePairPsqPackedInline(uint32_t packed, uint32_t scale)
{
    static_assert(sizeof(ValueType) <= 2, "32-bit PSQ pairs keep the scalar path");
#if defined(__x86_64__)
    const __m128i raw = _mm_cvtsi32_si128(static_cast<int>(packed));
    __m128i lanes;
    if constexpr (std::is_same_v<ValueType, uint8_t>)
        lanes = _mm_cvtepu8_epi32(raw);
    else if constexpr (std::is_same_v<ValueType, int8_t>)
        lanes = _mm_cvtepi8_epi32(raw);
    else if constexpr (std::is_same_v<ValueType, uint16_t>)
        lanes = _mm_cvtepu16_epi32(raw);
    else
        lanes = _mm_cvtepi16_epi32(raw);
    __m128 values = _mm_cvtepi32_ps(lanes);
    if (scale != 0u)
    {
        values = _mm_mul_ps(values, _mm_set1_ps(PpcPsqScaleFactorInline<true>(scale)));
    }
    return PpcM128ToPsInline(values);
#else
    constexpr uint32_t bits = sizeof(ValueType) * 8u;
    return PpcMakePairedResultInline(
        PpcDequantizePsqInline(static_cast<ValueType>(packed >> bits), scale),
        PpcDequantizePsqInline(static_cast<ValueType>(packed), scale)).d;
#endif
}

// Flat host bytes for a Size-byte PSQ access, or null when the host needs checked access or
// any of the Size bytes wraps past 4 GiB or lands in MMIO. Those keep the Memory:: route;
// deferred and unmapped pages still trap on the flat access itself.
template <uint32_t Size>
MKW_PPC_FORCE_INLINE uint8_t* PpcTryGetPsqFlatHostInline(uint32_t addr)
{
    static_assert(Size == 1 || Size == 2 || Size == 4 || Size == 8);
    if (GuestFlat::RequiresCheckedAccess()) [[unlikely]]
        return nullptr;
    if (MemoryInline::FlatWriteSpanNeedsPolicy(addr, Size)) [[unlikely]]
        return nullptr;
    return MKW_FLAT_GUEST_BASE + addr;
}

// Store form of the above: also null when a byte shares a guard page with executable code, since
// host protection skips the partial edge pages of an executable range and Memory::Write* must
// route those stores through the executable-write check.
template <uint32_t Size>
MKW_PPC_FORCE_INLINE uint8_t* PpcTryGetPsqFlatWritableHostInline(uint32_t addr)
{
    uint8_t* host = PpcTryGetPsqFlatHostInline<Size>(addr);
    if (host != nullptr && MemoryInline::FlatWriteSpanTouchesExecutable(addr, Size)) [[unlikely]]
        return nullptr;
    return host;
}

template <typename T>
MKW_PPC_FORCE_INLINE T PpcReadPsqHostInline(const uint8_t* host)
{
    if constexpr (sizeof(T) == 1)
        return static_cast<T>(*host);
    else if constexpr (sizeof(T) == 2)
        return static_cast<T>(BigEndian::Read16(host));
    else if constexpr (sizeof(T) == 4)
        return static_cast<T>(BigEndian::Read32(host));
    else
        return static_cast<T>((static_cast<uint64_t>(BigEndian::Read32(host)) << 32) |
                              BigEndian::Read32(host + 4));
}

template <typename T>
MKW_PPC_FORCE_INLINE void PpcWritePsqHostInline(uint8_t* host, T value)
{
    if constexpr (sizeof(T) == 1)
        *host = static_cast<uint8_t>(value);
    else if constexpr (sizeof(T) == 2)
        BigEndian::Write16(host, static_cast<uint16_t>(value));
    else if constexpr (sizeof(T) == 4)
        BigEndian::Write32(host, static_cast<uint32_t>(value));
    else
        BigEndian::Write64(host, static_cast<uint64_t>(value));
}

// One big-endian guest access of an unsigned 1/2/4/8-byte value, flat when the width guard allows.
template <typename T>
MKW_PPC_FORCE_INLINE T PpcReadPsqScalarInline(uint32_t addr)
{
    if (const uint8_t* host = PpcTryGetPsqFlatHostInline<sizeof(T)>(addr)) [[likely]]
        return PpcReadPsqHostInline<T>(host);
    if constexpr (sizeof(T) == 1)
        return Memory::Read8(addr);
    else if constexpr (sizeof(T) == 2)
        return Memory::Read16(addr);
    else if constexpr (sizeof(T) == 4)
        return Memory::Read32(addr);
    else
        return Memory::Read64(addr);
}

template <typename T>
MKW_PPC_FORCE_INLINE void PpcWritePsqScalarInline(uint32_t addr, T value)
{
    if (uint8_t* host = PpcTryGetPsqFlatWritableHostInline<sizeof(T)>(addr)) [[likely]]
    {
        PpcWritePsqHostInline<T>(host, value);
        return;
    }
    if constexpr (sizeof(T) == 1)
        Memory::Write8(addr, value);
    else if constexpr (sizeof(T) == 2)
        Memory::Write16(addr, value);
    else if constexpr (sizeof(T) == 4)
        Memory::Write32(addr, value);
    else
        Memory::Write64(addr, value);
}

template <typename T>
inline T PpcReadUnpairedPsqInline(uint32_t addr)
{
    if constexpr (sizeof(T) == 1)
    {
        return static_cast<T>(PpcReadPsqScalarInline<uint8_t>(addr));
    }
    else if constexpr (sizeof(T) == 2)
    {
        return static_cast<T>(PpcReadPsqScalarInline<uint16_t>(addr));
    }
    else
    {
        return static_cast<T>(PpcReadPsqScalarInline<uint32_t>(addr));
    }
}

template <typename T>
inline std::pair<T, T> PpcReadPairPsqInline(uint32_t addr)
{
    if constexpr (sizeof(T) == 1)
    {
        const uint16_t packed = PpcReadPsqScalarInline<uint16_t>(addr);
        return { static_cast<T>(packed >> 8), static_cast<T>(packed) };
    }
    else if constexpr (sizeof(T) == 2)
    {
        const uint32_t packed = PpcReadPsqScalarInline<uint32_t>(addr);
        return { static_cast<T>(packed >> 16), static_cast<T>(packed) };
    }
    else
    {
        const uint64_t packed = PpcReadPsqScalarInline<uint64_t>(addr);
        return { static_cast<T>(packed >> 32), static_cast<T>(packed) };
    }
}

template <typename T>
inline void PpcWriteUnpairedPsqInline(uint32_t addr, T value)
{
    if constexpr (sizeof(T) == 1)
    {
        PpcWritePsqScalarInline<uint8_t>(addr, static_cast<uint8_t>(value));
    }
    else if constexpr (sizeof(T) == 2)
    {
        PpcWritePsqScalarInline<uint16_t>(addr, static_cast<uint16_t>(value));
    }
    else
    {
        PpcWritePsqScalarInline<uint32_t>(addr, static_cast<uint32_t>(value));
    }
}

template <typename T>
inline void PpcWritePairPsqInline(uint32_t addr, T first, T second)
{
    if constexpr (sizeof(T) == 1)
    {
        const uint16_t packed = (static_cast<uint16_t>(first) << 8) | static_cast<uint16_t>(second);
        PpcWritePsqScalarInline<uint16_t>(addr, packed);
    }
    else if constexpr (sizeof(T) == 2)
    {
        const uint32_t packed = (static_cast<uint32_t>(first) << 16) | static_cast<uint32_t>(second);
        PpcWritePsqScalarInline<uint32_t>(addr, packed);
    }
    else
    {
        const uint64_t packed = (static_cast<uint64_t>(first) << 32) | static_cast<uint64_t>(second);
        PpcWritePsqScalarInline<uint64_t>(addr, packed);
    }
}

// The flat reservation makes every 32-bit guest address a host address; a pending-deferred
// (EFB) page is PAGE_NOACCESS so the load faults through the vectored handler instead of
// reading stale bytes, and unmapped pages commit on demand, same as MemoryInline::Flat* loads.
MKW_PPC_FORCE_INLINE const uint8_t* PpcTryGetPsqReadableHostInline(uint32_t addr)
{
    if (GuestFlat::RequiresCheckedAccess()) [[unlikely]]
        return nullptr;
    return MKW_FLAT_GUEST_BASE + addr;
}

// Same reduction for stores. Still refuses a 32-bit address wrap (one host access can't
// reproduce it) and keeps MMIO write policy inline, since a fault record can't carry the
// stored value and a null result must preserve the cold GX FIFO dispatch path byte for byte.
// The old 1 MiB page-cross refusal is gone since the whole 4 GiB is now contiguous; deferred,
// executable, and unmapped pages still trap.
// True when the 8 bytes at addr wrap past 4 GiB (addr >= 0xFFFFFFF9) or touch MMIO
// (0xCC000000..0xCDFFFFFF), checked on the last byte so both cases cost two compares and one branch.
constexpr bool PpcPsqWriteNeedsSlowPath(uint32_t addr)
{
    const uint32_t last = addr + 7u;
    return ((last - 0xCC000000u) < 0x02000007u) | (last < 7u);
}

MKW_PPC_FORCE_INLINE uint8_t* PpcTryGetPsqWritableHostInline(uint32_t addr)
{
    if (GuestFlat::RequiresCheckedAccess()) [[unlikely]]
        return nullptr;
    if (PpcPsqWriteNeedsSlowPath(addr)) [[unlikely]]
        return nullptr;
    return MKW_FLAT_GUEST_BASE + addr;
}

inline double PpcLoadPairPsqFloatFastInline(uint32_t addr)
{
    const uint8_t* host = PpcTryGetPsqReadableHostInline(addr);
    if (host != nullptr) [[likely]]
    {
        return PpcLoadPairPsqFloatFromHostInline(host);
    }
    return PpcBitCastToDoubleInline(
        PpcLoadPairPsqFloatBitsPackedInline(Memory::Read64(addr)));
}

template <int32_t D>
MKW_PPC_FORCE_INLINE double PpcLoadPairPsqFloatDInline(uint32_t addr)
{
    static_assert(D >= -2048 && D <= 2047);
    if (GuestFlat::RequiresCheckedAccess()) [[unlikely]]
        return PpcLoadPairPsqFloatFastInline(addr);
    return PpcLoadPairPsqFloatFromHostInline(MemoryInline::FlatDispHost<D>(addr - static_cast<uint32_t>(D)));
}

inline double PpcLoadSinglePsqFloatFastInline(uint32_t addr)
{
    const uint32_t raw = PpcReadUnpairedPsqInline<uint32_t>(addr);
    return PpcMakePairedResultInline(
        PpcBitCastToFloatInline(raw),
        1.0f).d;
}

template <typename ValueType>
inline double PpcLoadPairPsqIntegerFastInline(uint32_t addr, uint32_t scale = 0u)
{
    if constexpr (sizeof(ValueType) == 1)
    {
        const uint16_t packed = PpcReadPsqScalarInline<uint16_t>(addr);
        return PpcDequantizePairPsqPackedInline<ValueType>(packed, scale);
    }
    else if constexpr (sizeof(ValueType) == 2)
    {
        const uint32_t packed = PpcReadPsqScalarInline<uint32_t>(addr);
        return PpcDequantizePairPsqPackedInline<ValueType>(packed, scale);
    }
    else
    {
        const uint64_t packed = PpcReadPsqScalarInline<uint64_t>(addr);
        return PpcMakePairedResultInline(
            PpcDequantizePsqInline(static_cast<ValueType>(packed >> 32), scale),
            PpcDequantizePsqInline(static_cast<ValueType>(packed), scale)).d;
    }
}

template <typename SignedType>
inline double PpcLoadSinglePsqQuantizedFastInline(uint32_t addr, uint32_t scale)
{
    using UnsignedType = std::make_unsigned_t<SignedType>;
    const UnsignedType value = PpcReadUnpairedPsqInline<UnsignedType>(addr);
    return PpcPackPairedInline(PpcDequantizePsqInline(static_cast<SignedType>(value), scale), 1.0f);
}

inline void PpcStorePairPsqFloatFastInline(uint32_t addr, double value)
{
    uint8_t* host = PpcTryGetPsqWritableHostInline(addr);
    if (host != nullptr) [[likely]]
    {
        PpcStorePairPsqFloatToHostInline(host, value);
        return;
    }
    Memory::Write64(
        addr, PpcStorePairPsqFloatBitsPackedInline(PpcBitCastToU64Inline(value)));
}

inline uint8_t PpcQuantizePsqU8Scale0Inline(float value)
{
    // Per IBM Gekko Manual §2.3.4, NaN saturates positively to 255 for U8.
    if (value <= 0.0f)
    {
        return 0;
    }
    if (!(value < 255.0f))
    {
        return 255;
    }
    return static_cast<uint8_t>(value);
}

// GQR U8 scale 0 is the hot pixel-output path (e.g. THP IDCT Y/U/V stores).
// Quantize both lanes branchlessly in one vector; MINPS with 255 as the second
// operand maps NaN lanes to 255 before MAXPS clamps negative values to 0,
// matching PpcQuantizePsqU8Scale0Inline and IBM Gekko §2.3.4.
#if defined(__x86_64__)
// Native lanes 0 (ps1) and 1 (ps0), each already an integer in [0, 255].
inline __m128i PpcQuantizePairPsqU8Scale0LanesInline(double value)
{
    const __m128 capped = _mm_min_ps(PpcPsToM128Inline(value), _mm_set1_ps(255.0f));
    const __m128 clamped = _mm_max_ps(capped, _mm_setzero_ps());
    return _mm_cvttps_epi32(clamped);
}

// Stores U8-quantized lanes in guest order: byte 0 is ps0 (lane 1), byte 1 is ps1 (lane 0). The lanes are already
// in [0, 255], so taking each low byte equals the saturating packs.
inline void PpcStorePairPsqU8LanesToHostInline(uint8_t* host, __m128i lanes32)
{
    const __m128i order = _mm_setr_epi8(
        static_cast<char>(4), static_cast<char>(0), static_cast<char>(0x80), static_cast<char>(0x80),
        static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80),
        static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80),
        static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80));
    const uint16_t bytes = static_cast<uint16_t>(_mm_cvtsi128_si32(_mm_shuffle_epi8(lanes32, order)));
    std::memcpy(host, &bytes, sizeof(bytes));
}
#endif

inline uint16_t PpcQuantizePairPsqU8Scale0PackedInline(double value)
{
#if defined(__x86_64__)
    const __m128i lanes32 = PpcQuantizePairPsqU8Scale0LanesInline(value);
    const __m128i lanes16 = _mm_packs_epi32(lanes32, lanes32);
    const __m128i lanes8 = _mm_packus_epi16(lanes16, lanes16);
    // Native lane 0 is ps1 and lane 1 is ps0, producing guest-order (ps0 << 8) | ps1.
    return static_cast<uint16_t>(_mm_cvtsi128_si32(lanes8));
#elif defined(__aarch64__)
    PPC_FPR fpr{};
    fpr.d = value;
    const uint8_t q0 = PpcQuantizePsqU8Scale0Inline(fpr.paired.ps0);
    const uint8_t q1 = PpcQuantizePsqU8Scale0Inline(fpr.paired.ps1);
    return static_cast<uint16_t>((static_cast<uint16_t>(q0) << 8) | static_cast<uint16_t>(q1));
#endif
}

MKW_PPC_NO_INLINE inline void PpcStorePairPsqU8Scale0Fallback(
    uint32_t addr, double value)
{
    PPC_FPR fpr{};
    fpr.d = value;
    const uint16_t packed = static_cast<uint16_t>(
        (static_cast<uint16_t>(PpcQuantizePsqU8Scale0Inline(fpr.paired.ps0)) << 8) |
        static_cast<uint16_t>(PpcQuantizePsqU8Scale0Inline(fpr.paired.ps1)));
    Memory::Write16(addr, packed);
}

MKW_PPC_FORCE_INLINE void PpcStorePairPsqU8Scale0FastInline(
    uint32_t addr, double value)
{
    uint8_t* host = PpcTryGetPsqFlatWritableHostInline<sizeof(uint16_t)>(addr);
    if (host == nullptr) [[unlikely]]
    {
        PpcStorePairPsqU8Scale0Fallback(addr, value);
        return;
    }

#if defined(__x86_64__)
    PpcStorePairPsqU8LanesToHostInline(host, PpcQuantizePairPsqU8Scale0LanesInline(value));
#else
    const uint16_t packed = PpcQuantizePairPsqU8Scale0PackedInline(value);
    BigEndian::Write16(host, packed);
#endif
}

MKW_PPC_FORCE_INLINE void PpcStorePairPsqU8Scale0ResolvedInline(
    uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value)
{
    if (!resolvedHost)
    {
        PpcStorePairPsqU8Scale0Fallback(addr, value);
        return;
    }

#if defined(__x86_64__)
    PpcStorePairPsqU8LanesToHostInline(resolvedHost + offset, PpcQuantizePairPsqU8Scale0LanesInline(value));
#else
    const uint16_t packed = PpcQuantizePairPsqU8Scale0PackedInline(value);
    BigEndian::Write16(resolvedHost + offset, packed);
#endif
}

inline uint8_t PpcQuantizePsqU8Scale61Inline(float value)
{
    const float scaled = value * 0.125f;
    if (!(scaled > 0.0f))
    {
        return 0;
    }
    if (scaled >= 255.0f)
    {
        return 255;
    }
    return static_cast<uint8_t>(scaled);
}

// GQR U8 scale 61 is common in paired stores. Quantize both payload lanes as
// one native vector so the normal finite path does not branch once per lane.
// MAXPS with zero as the second operand also maps either NaN lane to zero,
// matching PpcQuantizePsqU8Scale61Inline's !(scaled > 0) rule.
#if defined(__x86_64__)
// Native lanes 0 (ps1) and 1 (ps0), each already an integer in [0, 255].
inline __m128i PpcQuantizePairPsqU8Scale61LanesInline(double value)
{
    const __m128 scaled = _mm_mul_ps(PpcPsToM128Inline(value), _mm_set1_ps(0.125f));
    const __m128 nonNegative = _mm_max_ps(scaled, _mm_setzero_ps());
    const __m128 clamped = _mm_min_ps(nonNegative, _mm_set1_ps(255.0f));
    return _mm_cvttps_epi32(clamped);
}
#endif

inline uint16_t PpcQuantizePairPsqU8Scale61PackedInline(double value)
{
#if defined(__x86_64__)
    const __m128i lanes32 = PpcQuantizePairPsqU8Scale61LanesInline(value);
    const __m128i lanes16 = _mm_packs_epi32(lanes32, lanes32);
    const __m128i lanes8 = _mm_packus_epi16(lanes16, lanes16);
    // Native lane 0 is ps1 and lane 1 is ps0. Packing to the low uint16_t
    // therefore produces the guest-order numeric value (ps0 << 8) | ps1.
    return static_cast<uint16_t>(_mm_cvtsi128_si32(lanes8));
#elif defined(__aarch64__)
    // Equivalent to two calls of the already-portable scalar quantizer above
    // (its own !(scaled > 0) rule maps NaN to 0, matching what MAXPS-with-zero
    // does on the x86 path per the comment there), packed the same way the
    // fallback path just below already does for the non-SIMD case.
    PPC_FPR fpr{};
    fpr.d = value;
    const uint8_t q0 = PpcQuantizePsqU8Scale61Inline(fpr.paired.ps0);
    const uint8_t q1 = PpcQuantizePsqU8Scale61Inline(fpr.paired.ps1);
    return static_cast<uint16_t>((static_cast<uint16_t>(q0) << 8) | static_cast<uint16_t>(q1));
#endif
}

// Preserve the complete memory/MMIO/executable-write behavior off the leaf
// path. Keeping this out of line prevents those uncommon checks from being
// replicated at every compile-time-known PSQ store.
MKW_PPC_NO_INLINE inline void PpcStorePairPsqU8Scale61Fallback(
    uint32_t addr, double value)
{
    PPC_FPR fpr{};
    fpr.d = value;
    const uint16_t packed = static_cast<uint16_t>(
        (static_cast<uint16_t>(PpcQuantizePsqU8Scale61Inline(fpr.paired.ps0)) << 8) |
        static_cast<uint16_t>(PpcQuantizePsqU8Scale61Inline(fpr.paired.ps1)));
    Memory::Write16(addr, packed);
}

// The two-byte width guard rules out checked hosts, a 4 GiB wrap, MMIO and executable
// guard pages before any conversion work; deferred pages still trap on the flat store.
// A null host takes the exact cold path.
MKW_PPC_FORCE_INLINE void PpcStorePairPsqU8Scale61FastInline(
    uint32_t addr, double value)
{
    uint8_t* host = PpcTryGetPsqFlatWritableHostInline<sizeof(uint16_t)>(addr);
    if (host == nullptr) [[unlikely]]
    {
        PpcStorePairPsqU8Scale61Fallback(addr, value);
        return;
    }

#if defined(__x86_64__)
    PpcStorePairPsqU8LanesToHostInline(host, PpcQuantizePairPsqU8Scale61LanesInline(value));
#else
    const uint16_t packed = PpcQuantizePairPsqU8Scale61PackedInline(value);
    BigEndian::Write16(host, packed);
#endif
}

MKW_PPC_FORCE_INLINE void PpcStorePairPsqU8Scale61ResolvedInline(
    uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value)
{
    if (!resolvedHost)
    {
        PpcStorePairPsqU8Scale61Fallback(addr, value);
        return;
    }

#if defined(__x86_64__)
    PpcStorePairPsqU8LanesToHostInline(resolvedHost + offset, PpcQuantizePairPsqU8Scale61LanesInline(value));
#else
    const uint16_t packed = PpcQuantizePairPsqU8Scale61PackedInline(value);
    BigEndian::Write16(resolvedHost + offset, packed);
#endif
}

template <typename QuantizedType>
inline void PpcStorePairPsqQuantizedFastInline(uint32_t addr, double value, uint32_t scale)
{
    PPC_FPR fpr{};
    fpr.d = value;
    if constexpr (std::is_same_v<QuantizedType, uint8_t>)
    {
        if (scale == 0u)
        {
            PpcStorePairPsqU8Scale0FastInline(addr, value);
            return;
        }
        if (scale == 61u)
        {
            PpcStorePairPsqU8Scale61FastInline(addr, value);
            return;
        }
    }

    if constexpr (std::is_signed_v<QuantizedType>)
    {
        const auto first = static_cast<std::make_unsigned_t<QuantizedType>>(
            static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(fpr.paired.ps0, scale)));
        const auto second = static_cast<std::make_unsigned_t<QuantizedType>>(
            static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(fpr.paired.ps1, scale)));
        PpcWritePairPsqInline(addr, first, second);
    }
    else
    {
        const auto first = static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(fpr.paired.ps0, scale));
        const auto second = static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(fpr.paired.ps1, scale));
        PpcWritePairPsqInline(addr, first, second);
    }
}

inline uint32_t PpcStoreSinglePsqFloatBitsInline(double value)
{
    // W=1 applies the same quieting and signed flush as the first lane of W=0.
    return PpcStorePsqFloatBitsInline(PpcBitCastToU32Inline(PpcGetPs0Inline(value)));
}

inline void PpcStoreSinglePsqFloatFastInline(uint32_t addr, double value)
{
    PpcWriteUnpairedPsqInline(addr, PpcStoreSinglePsqFloatBitsInline(value));
}

template <typename QuantizedType>
inline std::make_unsigned_t<QuantizedType> PpcQuantizeSinglePsqInline(double value, uint32_t scale)
{
    float ps0 = PpcGetPs0Inline(value);
    // Keep the clamp after narrowing even under directed rounding.
#if defined(__x86_64__)
    __asm__("" : "+v"(ps0));
#elif defined(__aarch64__)
    __asm__("" : "+w"(ps0));
#endif
    return static_cast<std::make_unsigned_t<QuantizedType>>(PpcScaleAndClampPsqInline<QuantizedType>(ps0, scale));
}

template <typename QuantizedType>
inline void PpcStoreSinglePsqQuantizedFastInline(uint32_t addr, double value, uint32_t scale)
{
    PpcWriteUnpairedPsqInline(addr, PpcQuantizeSinglePsqInline<QuantizedType>(value, scale));
}

inline double PpcLoadPairPsqFloatResolvedInline(uint8_t* resolvedHost, uint32_t offset, uint32_t addr)
{
    // A resolved range is already the proof; MemoryInline::ReadResolved64 only
    // falls back when the host pointer is null.
    if (resolvedHost != nullptr) [[likely]]
        return PpcLoadPairPsqFloatFromHostInline(resolvedHost + offset);
    return PpcBitCastToDoubleInline(PpcLoadPairPsqFloatBitsPackedInline(
        MemoryInline::ReadResolvedFallback<uint64_t>(addr)));
}

inline double PpcLoadSinglePsqFloatResolvedInline(uint8_t* resolvedHost, uint32_t offset, uint32_t addr)
{
    const uint32_t raw = MemoryInline::ReadResolved32(resolvedHost, offset, addr);
    return PpcMakePairedResultInline(PpcBitCastToFloatInline(raw), 1.0f).d;
}

template <typename ValueType>
inline double PpcLoadPairPsqIntegerResolvedInline(uint8_t* resolvedHost, uint32_t offset,
                                                   uint32_t addr, uint32_t scale = 0u)
{
    if constexpr (sizeof(ValueType) == 1) {
        const uint16_t packed = MemoryInline::ReadResolved16(resolvedHost, offset, addr);
        return PpcDequantizePairPsqPackedInline<ValueType>(packed, scale);
    } else if constexpr (sizeof(ValueType) == 2) {
        const uint32_t packed = MemoryInline::ReadResolved32(resolvedHost, offset, addr);
        return PpcDequantizePairPsqPackedInline<ValueType>(packed, scale);
    } else {
        const uint64_t packed = MemoryInline::ReadResolved64(resolvedHost, offset, addr);
        return PpcMakePairedResultInline(
            PpcDequantizePsqInline(static_cast<ValueType>(packed >> 32), scale),
            PpcDequantizePsqInline(static_cast<ValueType>(packed), scale)).d;
    }
}

template <typename SignedType>
inline double PpcLoadSinglePsqQuantizedResolvedInline(uint8_t* resolvedHost, uint32_t offset, uint32_t addr, uint32_t scale)
{
    using UnsignedType = std::make_unsigned_t<SignedType>;
    UnsignedType value;
    if constexpr (sizeof(UnsignedType) == 1) value = MemoryInline::ReadResolved8(resolvedHost, offset, addr);
    else if constexpr (sizeof(UnsignedType) == 2) value = MemoryInline::ReadResolved16(resolvedHost, offset, addr);
    else value = MemoryInline::ReadResolved32(resolvedHost, offset, addr);
    return PpcPackPairedInline(PpcDequantizePsqInline(static_cast<SignedType>(value), scale), 1.0f);
}

inline void PpcStorePairPsqFloatResolvedInline(uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value)
{
    // Mirrors MemoryInline::WriteResolved64: the resolved range is the proof,
    // and only a null host takes the original-address fallback.
    if (resolvedHost != nullptr) [[likely]]
    {
        PpcStorePairPsqFloatToHostInline(resolvedHost + offset, value);
        return;
    }
    MemoryInline::WriteResolvedFallback<uint64_t>(
        addr, PpcStorePairPsqFloatBitsPackedInline(PpcBitCastToU64Inline(value)));
}

template <typename QuantizedType>
inline void PpcStorePairPsqQuantizedResolvedInline(uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value, uint32_t scale)
{
    PPC_FPR fpr{}; fpr.d = value;
    if constexpr (std::is_same_v<QuantizedType, uint8_t>)
    {
        if (scale == 0u)
        {
            PpcStorePairPsqU8Scale0ResolvedInline(resolvedHost, offset, addr, value);
            return;
        }
        if (scale == 61u)
        {
            PpcStorePairPsqU8Scale61ResolvedInline(resolvedHost, offset, addr, value);
            return;
        }
    }
    using Unsigned = std::make_unsigned_t<QuantizedType>;
    const auto quantize = [scale](float lane) -> Unsigned {
        return static_cast<Unsigned>(static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(lane, scale)));
    };
    const Unsigned first = quantize(fpr.paired.ps0);
    const Unsigned second = quantize(fpr.paired.ps1);
    if constexpr (sizeof(QuantizedType) == 1)
        MemoryInline::WriteResolved16(resolvedHost, offset, addr, (static_cast<uint16_t>(first) << 8) | second);
    else if constexpr (sizeof(QuantizedType) == 2)
        MemoryInline::WriteResolved32(resolvedHost, offset, addr, (static_cast<uint32_t>(first) << 16) | second);
    else
        MemoryInline::WriteResolved64(resolvedHost, offset, addr, (static_cast<uint64_t>(first) << 32) | second);
}

inline void PpcStoreSinglePsqFloatResolvedInline(uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value)
{
    MemoryInline::WriteResolved32(resolvedHost, offset, addr, PpcStoreSinglePsqFloatBitsInline(value));
}

template <typename QuantizedType>
inline void PpcStoreSinglePsqQuantizedResolvedInline(uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value, uint32_t scale)
{
    const auto first = PpcQuantizeSinglePsqInline<QuantizedType>(value, scale);
    if constexpr (sizeof(QuantizedType) == 1) MemoryInline::WriteResolved8(resolvedHost, offset, addr, first);
    else if constexpr (sizeof(QuantizedType) == 2) MemoryInline::WriteResolved16(resolvedHost, offset, addr, first);
    else MemoryInline::WriteResolved32(resolvedHost, offset, addr, first);
}

template <typename T>
inline T PpcReadUnpairedPsqStackInline(uint32_t addr)
{
    if constexpr (sizeof(T) == 1)
    {
        return static_cast<T>(MemoryInline::ReadStack8(addr));
    }
    else if constexpr (sizeof(T) == 2)
    {
        return static_cast<T>(MemoryInline::ReadStack16(addr));
    }
    else
    {
        return static_cast<T>(MemoryInline::ReadStack32(addr));
    }
}

template <typename T>
inline void PpcWriteUnpairedPsqStackInline(uint32_t addr, T value)
{
    if constexpr (sizeof(T) == 1)
    {
        MemoryInline::WriteStack8(addr, static_cast<uint8_t>(value));
    }
    else if constexpr (sizeof(T) == 2)
    {
        MemoryInline::WriteStack16(addr, static_cast<uint16_t>(value));
    }
    else
    {
        MemoryInline::WriteStack32(addr, static_cast<uint32_t>(value));
    }
}

template <typename T>
inline void PpcWritePairPsqStackInline(uint32_t addr, T first, T second)
{
    if constexpr (sizeof(T) == 1)
    {
        const uint16_t packed = (static_cast<uint16_t>(first) << 8) | static_cast<uint16_t>(second);
        MemoryInline::WriteStack16(addr, packed);
    }
    else if constexpr (sizeof(T) == 2)
    {
        const uint32_t packed = (static_cast<uint32_t>(first) << 16) | static_cast<uint32_t>(second);
        MemoryInline::WriteStack32(addr, packed);
    }
    else
    {
        const uint64_t packed = (static_cast<uint64_t>(first) << 32) | static_cast<uint64_t>(second);
        MemoryInline::WriteStack64(addr, packed);
    }
}

inline double PpcLoadPairPsqFloatStackInline(uint32_t addr)
{
    return PpcBitCastToDoubleInline(PpcLoadPairPsqFloatBitsPackedInline(MemoryInline::ReadStack64(addr)));
}

inline double PpcLoadSinglePsqFloatStackInline(uint32_t addr)
{
    const uint32_t raw = PpcReadUnpairedPsqStackInline<uint32_t>(addr);
    return PpcMakePairedResultInline(PpcBitCastToFloatInline(raw), 1.0f).d;
}

template <typename ValueType>
inline double PpcLoadPairPsqIntegerStackInline(uint32_t addr, uint32_t scale = 0u)
{
    if constexpr (sizeof(ValueType) == 1)
    {
        const uint16_t packed = MemoryInline::ReadStack16(addr);
        return PpcDequantizePairPsqPackedInline<ValueType>(packed, scale);
    }
    else if constexpr (sizeof(ValueType) == 2)
    {
        const uint32_t packed = MemoryInline::ReadStack32(addr);
        return PpcDequantizePairPsqPackedInline<ValueType>(packed, scale);
    }
    else
    {
        const uint64_t packed = MemoryInline::ReadStack64(addr);
        return PpcMakePairedResultInline(
            PpcDequantizePsqInline(static_cast<ValueType>(packed >> 32), scale),
            PpcDequantizePsqInline(static_cast<ValueType>(packed), scale)).d;
    }
}

template <typename SignedType>
inline double PpcLoadSinglePsqQuantizedStackInline(uint32_t addr, uint32_t scale)
{
    using UnsignedType = std::make_unsigned_t<SignedType>;
    const UnsignedType value = PpcReadUnpairedPsqStackInline<UnsignedType>(addr);
    return PpcPackPairedInline(PpcDequantizePsqInline(static_cast<SignedType>(value), scale), 1.0f);
}

// MemoryInline::WriteStack64's exact proof (WriteStackScalarFast ->
// TryGetPointerFast), then the same Memory::Write64 fallback on a miss.
MKW_PPC_NO_INLINE inline void PpcStorePairPsqFloatStackOutlined(uint32_t addr, double value)
{
    uint8_t* host = nullptr;
    if (MemoryInline::TryGetPointerFast(addr, sizeof(uint64_t), host)) [[likely]]
    {
        PpcStorePairPsqFloatToHostInline(host, value);
        return;
    }
    Memory::Write64(addr, PpcStorePairPsqFloatBitsPackedInline(PpcBitCastToU64Inline(value)));
}

// Only TryGetPointerFast's first tier stays inline, as in MemoryInline::WriteStack*; any miss
// runs the complete original sequence above.
inline void PpcStorePairPsqFloatStackInline(uint32_t addr, double value)
{
    uint8_t* host = nullptr;
    if (MemoryInline::TryGetPointerCoarse(addr, host)) [[likely]]
    {
        PpcStorePairPsqFloatToHostInline(host, value);
        return;
    }
    PpcStorePairPsqFloatStackOutlined(addr, value);
}

// Scalar float psq_st duplicates one single into two big-endian words.
inline uint64_t PpcScalarPairPsqFloatStoreBytesInline(double scalar)
{
#if defined(__x86_64__)
    const __m128 single = _mm_set_ss(static_cast<float>(scalar));
    const __m128i lanes = PpcStorePairPsqFloatBitsLanesInline(_mm_castps_si128(single));
    const __m128i order = _mm_setr_epi8(3, 2, 1, 0, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    return static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_shuffle_epi8(lanes, order)));
#else
    const uint32_t lane = PpcStorePsqFloatBitsInline(PpcBitCastToU32Inline(static_cast<float>(scalar)));
    const uint64_t word = __builtin_bswap32(lane);
    return (word << 32) | word;
#endif
}

inline void PpcStorePairPsqFloatToHostFromScalarInline(uint8_t* host, double scalar)
{
    const uint64_t bytes = PpcScalarPairPsqFloatStoreBytesInline(scalar);
    std::memcpy(host, &bytes, sizeof(bytes));
}

#if defined(__x86_64__)
MKW_PPC_FORCE_INLINE __m128i PpcSwapStackFprsInline(__m128i values)
{
    return _mm_shuffle_epi8(values, _mm_setr_epi8(7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8));
}
#endif

// Each guest word may fault independently. Keep even a dead load observable.
struct __attribute__((packed, may_alias)) PpcStackFprWord
{
    uint64_t bits;
};

// Descending stfd / psq_st saves of scalar FPRs. The caller proved both host ranges.
template <size_t Count>
MKW_PPC_FORCE_INLINE void PpcSaveStackFprsInline(uint8_t* doubles, uint8_t* pairs, const double (&values)[Count])
{
    static_assert(Count >= 2 && Count <= 4);
    uint64_t raw[Count], paired[Count];
#if defined(__x86_64__)
    const __m128d low = _mm_loadu_pd(values);
    __m128 singles = _mm_cvtpd_ps(low);
    const __m128i first = PpcSwapStackFprsInline(_mm_castpd_si128(low));
    std::memcpy(raw, &first, sizeof(first));
    if constexpr (Count > 2)
    {
        const __m128d high = Count == 4 ? _mm_loadu_pd(values + 2) : _mm_set_sd(values[2]);
        singles = _mm_movelh_ps(singles, _mm_cvtpd_ps(high));
        const __m128i second = PpcSwapStackFprsInline(_mm_castpd_si128(high));
        std::memcpy(raw + 2, &second, (Count - 2) * sizeof(uint64_t));
    }

    const __m128i lanes = PpcStorePairPsqFloatBitsLanesInline(_mm_castps_si128(singles));
    const __m128i lowPairs = _mm_shuffle_epi8(lanes, _mm_setr_epi8(3, 2, 1, 0, 3, 2, 1, 0, 7, 6, 5, 4, 7, 6, 5, 4));
    std::memcpy(paired, &lowPairs, sizeof(lowPairs));
    if constexpr (Count > 2)
    {
        const __m128i highPairs = _mm_shuffle_epi8(lanes, _mm_setr_epi8(11, 10, 9, 8, 11, 10, 9, 8, 15, 14, 13, 12, 15, 14, 13, 12));
        std::memcpy(paired + 2, &highPairs, (Count - 2) * sizeof(uint64_t));
    }
#else
    for (size_t i = 0; i < Count; ++i)
    {
        raw[i] = __builtin_bswap64(PpcBitCastToU64Inline(values[i]));
        paired[i] = PpcScalarPairPsqFloatStoreBytesInline(values[i]);
    }
#endif
    std::atomic_signal_fence(std::memory_order_seq_cst);
    for (size_t i = Count; i-- > 0;)
    {
        reinterpret_cast<volatile PpcStackFprWord*>(doubles + 16 * i)->bits = raw[i];
        reinterpret_cast<volatile PpcStackFprWord*>(pairs + 16 * i)->bits = paired[i];
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

MKW_PPC_FORCE_INLINE double PpcRestoreStackFprInline(const uint8_t* slot)
{
    const uint64_t bits = reinterpret_cast<const volatile PpcStackFprWord*>(slot)->bits;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return PpcBitCastToDoubleInline(__builtin_bswap64(bits));
}

MKW_PPC_FORCE_INLINE void PpcRestoreStackFprsInline(const uint8_t* doubles, double& low, double& high)
{
    std::atomic_signal_fence(std::memory_order_seq_cst);
    const uint64_t first = reinterpret_cast<const volatile PpcStackFprWord*>(doubles + 16)->bits;
    const uint64_t second = reinterpret_cast<const volatile PpcStackFprWord*>(doubles)->bits;
    std::atomic_signal_fence(std::memory_order_seq_cst);
#if defined(__x86_64__)
    // Load the high register first, then reverse both the lanes and their bytes.
    const __m128i both = _mm_set_epi64x(static_cast<long long>(second), static_cast<long long>(first));
    const __m128i reverse = _mm_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
    const __m128d values = _mm_castsi128_pd(_mm_shuffle_epi8(both, reverse));
    _mm_storel_pd(&low, values);
    _mm_storeh_pd(&high, values);
#else
    high = PpcBitCastToDoubleInline(__builtin_bswap64(first));
    low = PpcBitCastToDoubleInline(__builtin_bswap64(second));
#endif
}

inline void PpcStorePairPsqFloatStackFromScalarInline(uint32_t addr, double scalar)
{
    uint8_t* host = nullptr;
    if (MemoryInline::TryGetPointerCoarse(addr, host)) [[likely]]
    {
        PpcStorePairPsqFloatToHostFromScalarInline(host, scalar);
        return;
    }
    PpcStorePairPsqFloatStackOutlined(addr, PPC_PsFromScalarInline(scalar));
}

template <int32_t D>
MKW_PPC_FORCE_INLINE void PpcStorePairPsqFloatStackFromScalarDInline(uint32_t addr, double scalar)
{
    if (auto* host = MemoryInline::ResolvePsqPairHostD<D>(addr)) [[likely]]
        return PpcStorePairPsqFloatToHostFromScalarInline(host, scalar);
    PpcStorePairPsqFloatStackFromScalarInline(addr, scalar);
}

inline void PpcStorePairPsqFloatFastFromScalarInline(uint32_t addr, double scalar)
{
    uint8_t* host = PpcTryGetPsqWritableHostInline(addr);
    if (host != nullptr) [[likely]]
    {
        PpcStorePairPsqFloatToHostFromScalarInline(host, scalar);
        return;
    }
    PpcStorePairPsqFloatFastInline(addr, PPC_PsFromScalarInline(scalar));
}

template <typename QuantizedType>
inline void PpcStorePairPsqQuantizedStackInline(uint32_t addr, double value, uint32_t scale)
{
    PPC_FPR fpr{};
    fpr.d = value;
    if constexpr (std::is_same_v<QuantizedType, uint8_t>)
    {
        if (scale == 0u)
        {
            const uint16_t packed = PpcQuantizePairPsqU8Scale0PackedInline(value);
            MemoryInline::WriteStack16(addr, packed);
            return;
        }
        if (scale == 61u)
        {
            const uint16_t packed = PpcQuantizePairPsqU8Scale61PackedInline(value);
            MemoryInline::WriteStack16(addr, packed);
            return;
        }
    }

    if constexpr (std::is_signed_v<QuantizedType>)
    {
        const auto first = static_cast<std::make_unsigned_t<QuantizedType>>(
            static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(fpr.paired.ps0, scale)));
        const auto second = static_cast<std::make_unsigned_t<QuantizedType>>(
            static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(fpr.paired.ps1, scale)));
        PpcWritePairPsqStackInline(addr, first, second);
    }
    else
    {
        const auto first = static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(fpr.paired.ps0, scale));
        const auto second = static_cast<QuantizedType>(PpcScaleAndClampPsqInline<QuantizedType>(fpr.paired.ps1, scale));
        PpcWritePairPsqStackInline(addr, first, second);
    }
}

inline void PpcStoreSinglePsqFloatStackInline(uint32_t addr, double value)
{
    PpcWriteUnpairedPsqStackInline(addr, PpcStoreSinglePsqFloatBitsInline(value));
}

template <typename QuantizedType>
inline void PpcStoreSinglePsqQuantizedStackInline(uint32_t addr, double value, uint32_t scale)
{
    PpcWriteUnpairedPsqStackInline(addr, PpcQuantizeSinglePsqInline<QuantizedType>(value, scale));
}

// Paired-Single helpers (psq_l / psq_st). w=0 loads/stores both ps0/ps1 (paired), w=1 only
// ps0 (scalar); i is the GQR index (0-7) for quantization type and scale.
extern "C" double PPC_PsqL(uint32_t addr, uint32_t w, uint32_t i);
extern "C" void PPC_PsqSt(uint32_t addr, double value, uint32_t w, uint32_t i);

// SDK threads start GQR2..5 as unscaled U8, U16, S8 and S16. Guest code may
// change either half, so check the live type and scale before specializing.
template <uint32_t W, uint32_t I>
inline constexpr uint32_t kPpcSdkSingleType = W == 1u && I >= 2u && I <= 5u ? I + 2u : 0u;

template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE double PPC_PsqLKnownInline(CpuContext*, uint32_t addr);
template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE double PPC_PsqLKnownStackInline(CpuContext*, uint32_t addr);
template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE void PPC_PsqStKnownInline(CpuContext*, uint32_t addr, double value);
template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE void PPC_PsqStKnownStackInline(CpuContext*, uint32_t addr, double value);

// Cold generic body for psq_l. The complete quantization switch lives in one
// out-of-line copy so PPC_PsqLInline's float fast path can be force-inlined at
// guest call sites without spilling live registers around a call.
template <uint32_t W, uint32_t I>
MKW_PPC_NO_INLINE MKW_PPC_COLD inline double PPC_PsqLGeneric(uint32_t gqr, uint32_t addr)
{
    static_assert(W <= 1u, "psq load W must be 0 or 1");
    static_assert(I < 8u, "psq load GQR index must be 0..7");
    if constexpr (W == 0u)
    {
        switch (gqr & 0xFFFF0000u)
        {
        case 0x00000000u:
return PpcLoadPairPsqFloatFastInline(addr);
        case 0x00040000u:
return PpcLoadPairPsqIntegerFastInline<uint8_t>(addr);
        case 0x00050000u:
return PpcLoadPairPsqIntegerFastInline<uint16_t>(addr);
        case 0x00060000u:
return PpcLoadPairPsqIntegerFastInline<int8_t>(addr);
        case 0x00070000u:
return PpcLoadPairPsqIntegerFastInline<int16_t>(addr);
        default:
            break;
        }
    }
    else
    {
        const uint32_t type = (gqr >> 16) & 0x7u;
        const uint32_t scale = (gqr >> 24) & 0x3Fu;
        switch (type)
        {
        case 0u:
return PpcLoadSinglePsqFloatFastInline(addr);
        case 4u:
return PpcLoadSinglePsqQuantizedFastInline<uint8_t>(addr, scale);
        case 5u:
return PpcLoadSinglePsqQuantizedFastInline<uint16_t>(addr, scale);
        case 6u:
return PpcLoadSinglePsqQuantizedFastInline<int8_t>(addr, scale);
        case 7u:
return PpcLoadSinglePsqQuantizedFastInline<int16_t>(addr, scale);
        default:
            break;
        }
    }

    return PPC_PsqL(addr, W, I);
}

// Keep the full dispatch out of the common GQR0 float path.
template <uint32_t W>
MKW_PPC_COLD_PRESERVE inline double PpcPsqLGqr0Fallback(uint32_t gqr, uint32_t addr)
{
    return PPC_PsqLGeneric<W, 0u>(gqr, addr);
}

template <uint32_t W, uint32_t I = 0u>
MKW_PPC_FORCE_INLINE double PPC_PsqLGqrInline(uint32_t gqrValue, uint32_t addr)
{
    static_assert(W <= 1u, "psq load W must be 0 or 1");
    static_assert(I < 8u, "psq load GQR index must be 0..7");
    constexpr uint32_t sdkLoad = kPpcSdkSingleType<W, I> << 16;
    if constexpr (sdkLoad != 0u)
    {
        if ((gqrValue & 0x3F070000u) == sdkLoad) [[likely]]
            return PPC_PsqLKnownInline<W, I, sdkLoad>(nullptr, addr);
    }
    if constexpr (W == 0u)
    {
        // Paired float requires type 0 *and* load scale 0 (the pair path in the
        // generic body dispatches on the whole load halfword for that reason).
        if ((gqrValue & 0xFFFF0000u) == 0x00000000u) [[likely]]
        {
            return PpcLoadPairPsqFloatFastInline(addr);
        }
    }
    else
    {
        // Scalar float ignores the load scale, exactly like the generic switch.
        if (((gqrValue >> 16) & 0x7u) == 0u) [[likely]]
        {
            // The store guard also keeps wrapping and MMIO reads on Memory::Read32.
            if (uint8_t* host = PpcTryGetPsqWritableHostInline(addr)) [[likely]]
                return PpcLoadSinglePsqFloatResolvedInline(host, 0, addr);
        }
    }

    if constexpr (I == 0u) return PpcPsqLGqr0Fallback<W>(gqrValue, addr);
    return PPC_PsqLGeneric<W, I>(gqrValue, addr);
}

template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE double PPC_PsqLInline(CpuContext* cpu, uint32_t addr)
{
    if (!cpu) [[unlikely]]
        std::abort();
    return PPC_PsqLGqrInline<W, I>(cpu->gqr[I], addr);
}

template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE double PPC_PsqLInline(uint32_t addr)
{
    return PPC_PsqLInline<W, I>(TryGetCpuContext(), addr);
}

// Context-carrying form, for emission sites that still hand the CpuContext to
// every helper. The context is not read; the null check is retained so a broken
// call site fails the same way the ctx->gqr[I] form does.
template <uint32_t W, uint32_t I = 0u>
MKW_PPC_FORCE_INLINE double PPC_PsqLGqrInline(CpuContext* cpu, uint32_t gqrValue, uint32_t addr)
{
    if (!cpu) [[unlikely]]
    {
        std::abort();
    }
    return PPC_PsqLGqrInline<W, I>(gqrValue, addr);
}

template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE double PPC_PsqLKnownInline(CpuContext*, uint32_t addr)
{
    static_assert(W <= 1u, "psq load W must be 0 or 1");
    static_assert(I < 8u, "psq load GQR index must be 0..7");
    if constexpr (I == 0u && GQR == 0u)
        return PPC_PsqLGqrInline<W, I>(GQR, addr);
    constexpr uint32_t type = (GQR >> 16) & 0x7u;
    constexpr uint32_t scale = (GQR >> 24) & 0x3Fu;
if constexpr (type == 0u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqFloatFastInline(addr);
        else return PpcLoadSinglePsqFloatFastInline(addr);
    }
    else if constexpr (type == 4u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerFastInline<uint8_t>(addr, scale);
        else return PpcLoadSinglePsqQuantizedFastInline<uint8_t>(addr, scale);
    }
    else if constexpr (type == 5u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerFastInline<uint16_t>(addr, scale);
        else return PpcLoadSinglePsqQuantizedFastInline<uint16_t>(addr, scale);
    }
    else if constexpr (type == 6u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerFastInline<int8_t>(addr, scale);
        else return PpcLoadSinglePsqQuantizedFastInline<int8_t>(addr, scale);
    }
    else if constexpr (type == 7u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerFastInline<int16_t>(addr, scale);
        else return PpcLoadSinglePsqQuantizedFastInline<int16_t>(addr, scale);
    }
    else
    {
        return PPC_PsqL(addr, W, I);
    }
}

// Cold generic body for the stack-form psq_l, mirroring PPC_PsqLGeneric: the
// complete quantization switch lives in one out-of-line copy so the hot
// wrapper's float path can be force-inlined at guest call sites without
// spilling live registers around a call.
template <uint32_t W, uint32_t I>
MKW_PPC_NO_INLINE MKW_PPC_COLD inline double PPC_PsqLStackGeneric(uint32_t gqr, uint32_t addr)
{
    static_assert(W <= 1u, "psq stack load W must be 0 or 1");
    static_assert(I < 8u, "psq stack load GQR index must be 0..7");
    if constexpr (W == 0u)
    {
        switch (gqr & 0xFFFF0000u)
        {
        case 0x00000000u:
return PpcLoadPairPsqFloatStackInline(addr);
        case 0x00040000u:
return PpcLoadPairPsqIntegerStackInline<uint8_t>(addr);
        case 0x00050000u:
return PpcLoadPairPsqIntegerStackInline<uint16_t>(addr);
        case 0x00060000u:
return PpcLoadPairPsqIntegerStackInline<int8_t>(addr);
        case 0x00070000u:
return PpcLoadPairPsqIntegerStackInline<int16_t>(addr);
        default:
            break;
        }
    }
    else
    {
        const uint32_t type = (gqr >> 16) & 0x7u;
        const uint32_t scale = (gqr >> 24) & 0x3Fu;
        switch (type)
        {
        case 0u:
return PpcLoadSinglePsqFloatStackInline(addr);
        case 4u:
return PpcLoadSinglePsqQuantizedStackInline<uint8_t>(addr, scale);
        case 5u:
return PpcLoadSinglePsqQuantizedStackInline<uint16_t>(addr, scale);
        case 6u:
return PpcLoadSinglePsqQuantizedStackInline<int8_t>(addr, scale);
        case 7u:
return PpcLoadSinglePsqQuantizedStackInline<int16_t>(addr, scale);
        default:
            break;
        }
    }

    return PPC_PsqL(addr, W, I);
}

// Check the common encoding for this slot before the full dispatch.
template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE double PPC_PsqLStackInline(CpuContext* cpu, uint32_t addr)
{
    static_assert(W <= 1u, "psq stack load W must be 0 or 1");
    static_assert(I < 8u, "psq stack load GQR index must be 0..7");
    if (!cpu) [[unlikely]]
    {
        std::abort();
    }

    const uint32_t gqr = cpu->gqr[I];
    constexpr uint32_t sdkLoad = kPpcSdkSingleType<W, I> << 16;
    if constexpr (sdkLoad != 0u)
    {
        if ((gqr & 0x3F070000u) == sdkLoad) [[likely]]
            return PPC_PsqLKnownStackInline<W, I, sdkLoad>(cpu, addr);
    }
    else if constexpr (W == 0u)
    {
        // Paired float requires type 0 *and* load scale 0 (the pair path in the
        // generic body dispatches on the whole load halfword for that reason).
        if ((gqr & 0xFFFF0000u) == 0x00000000u) [[likely]]
        {
            return PpcLoadPairPsqFloatStackInline(addr);
        }
    }
    else
    {
        // Scalar float ignores the load scale, exactly like the generic switch.
        if (((gqr >> 16) & 0x7u) == 0u) [[likely]]
        {
            return PpcLoadSinglePsqFloatStackInline(addr);
        }
    }

    return PPC_PsqLStackGeneric<W, I>(gqr, addr);
}

template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE double PPC_PsqLStackInline(uint32_t addr)
{
    return PPC_PsqLStackInline<W, I>(TryGetCpuContext(), addr);
}

template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE double PPC_PsqLKnownStackInline(CpuContext*, uint32_t addr)
{
    static_assert(W <= 1u, "psq stack load W must be 0 or 1");
    static_assert(I < 8u, "psq stack load GQR index must be 0..7");
    constexpr uint32_t type = (GQR >> 16) & 0x7u;
    constexpr uint32_t scale = (GQR >> 24) & 0x3Fu;
if constexpr (type == 0u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqFloatStackInline(addr);
        else return PpcLoadSinglePsqFloatStackInline(addr);
    }
    else if constexpr (type == 4u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerStackInline<uint8_t>(addr, scale);
        else return PpcLoadSinglePsqQuantizedStackInline<uint8_t>(addr, scale);
    }
    else if constexpr (type == 5u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerStackInline<uint16_t>(addr, scale);
        else return PpcLoadSinglePsqQuantizedStackInline<uint16_t>(addr, scale);
    }
    else if constexpr (type == 6u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerStackInline<int8_t>(addr, scale);
        else return PpcLoadSinglePsqQuantizedStackInline<int8_t>(addr, scale);
    }
    else if constexpr (type == 7u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerStackInline<int16_t>(addr, scale);
        else return PpcLoadSinglePsqQuantizedStackInline<int16_t>(addr, scale);
    }
    else
    {
        return PPC_PsqL(addr, W, I);
    }
}

// Cold generic body for psq_st. See PPC_PsqLGeneric: the full switch stays out
// of line so the float fast path in PPC_PsqStInline can be force-inlined.
template <uint32_t W, uint32_t I>
MKW_PPC_NO_INLINE MKW_PPC_COLD inline void PPC_PsqStGeneric(uint32_t gqr, uint32_t addr, double value)
{
    static_assert(W <= 1u, "psq store W must be 0 or 1");
    static_assert(I < 8u, "psq store GQR index must be 0..7");
    if constexpr (W == 0u)
    {
        switch (gqr & 0x0000FFFFu)
        {
        case 0x0000u:
PpcStorePairPsqFloatFastInline(addr, value);
            return;
        case 0x0004u:
PpcStorePairPsqQuantizedFastInline<uint8_t>(addr, value, 0u);
            return;
        case 0x0005u:
PpcStorePairPsqQuantizedFastInline<uint16_t>(addr, value, 0u);
            return;
        case 0x0006u:
PpcStorePairPsqQuantizedFastInline<int8_t>(addr, value, 0u);
            return;
        case 0x0007u:
PpcStorePairPsqQuantizedFastInline<int16_t>(addr, value, 0u);
            return;
        case 0x3D04u:
PpcStorePairPsqQuantizedFastInline<uint8_t>(addr, value, 61u);
            return;
        default:
            break;
        }
    }
    else
    {
        const uint32_t type = gqr & 0x7u;
        const uint32_t scale = (gqr >> 8) & 0x3Fu;
        switch (type)
        {
        case 0u:
PpcStoreSinglePsqFloatFastInline(addr, value);
            return;
        case 4u:
PpcStoreSinglePsqQuantizedFastInline<uint8_t>(addr, value, scale);
            return;
        case 5u:
PpcStoreSinglePsqQuantizedFastInline<uint16_t>(addr, value, scale);
            return;
        case 6u:
PpcStoreSinglePsqQuantizedFastInline<int8_t>(addr, value, scale);
            return;
        case 7u:
PpcStoreSinglePsqQuantizedFastInline<int16_t>(addr, value, scale);
            return;
        default:
            break;
        }
    }

    PPC_PsqSt(addr, value, W, I);
}

template <uint32_t W>
MKW_PPC_COLD_PRESERVE inline void PpcPsqStGqr0Fallback(uint32_t gqr, uint32_t addr, double value)
{
    PPC_PsqStGeneric<W, 0u>(gqr, addr, value);
}

// psq_st W=0, GQR0=0 after arithmetic that already quieted both lanes.
template <int32_t D = 0>
MKW_PPC_FORCE_INLINE void PpcStoreQuietPairPsqFloatInline(uint32_t addr, PpcPairVec value)
{
    if (uint8_t* host = MemoryInline::ResolvePsqPairHostD<D>(addr)) [[likely]] {
#if defined(__x86_64__)
        const __m128i lanes = PpcStorePairPsqFloatBitsLanesInline<true>(_mm_castps_si128(value));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(host), PpcPsqSwapPairBytesInline(lanes));
#elif defined(__aarch64__)
        const uint32x2_t bits = vreinterpret_u32_f32(value);
        const uint32x2_t magnitude = vand_u32(bits, vdup_n_u32(0x7FFFFFFFu));
        const uint32x2_t tiny = vclt_u32(magnitude, vdup_n_u32(0x00800000u));
        const uint32x2_t lanes = vbic_u32(bits, vand_u32(tiny, magnitude));
        vst1_u8(host, vrev64_u8(vreinterpret_u8_u32(lanes)));
#endif
        return;
    }
    PpcPsqStGqr0Fallback<0u>(0u, addr, PpcM128ToPsInline(value));
}

template <uint32_t W, uint32_t I = 0u>
MKW_PPC_FORCE_INLINE void PPC_PsqStGqrInline(uint32_t gqrValue, uint32_t addr, double value)
{
    static_assert(W <= 1u, "psq store W must be 0 or 1");
    static_assert(I < 8u, "psq store GQR index must be 0..7");
    constexpr uint32_t sdkStore = kPpcSdkSingleType<W, I>;
    if constexpr (sdkStore != 0u)
    {
        if ((gqrValue & 0x3F07u) == sdkStore) [[likely]]
            return PPC_PsqStKnownInline<W, I, sdkStore>(nullptr, addr, value);
    }
    if constexpr (W == 1u)
    {
        // Scalar stores need the executable-range check even on partially protected pages.
        if ((gqrValue & 7u) == 0u) [[likely]]
        {
            PpcStoreSinglePsqFloatFastInline(addr, value);
            return;
        }
    }
    else if ((gqrValue & 0xFFFFu) == 0u) [[likely]]
    {
        if (uint8_t* host = PpcTryGetPsqWritableHostInline(addr)) [[likely]]
        {
            PpcStorePairPsqFloatToHostInline(host, value);
            return;
        }
    }

    if constexpr (I == 0u) PpcPsqStGqr0Fallback<W>(gqrValue, addr, value);
    else PPC_PsqStGeneric<W, I>(gqrValue, addr, value);
}

template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE void PPC_PsqStInline(CpuContext* cpu, uint32_t addr, double value)
{
    if (!cpu) [[unlikely]]
        std::abort();
    PPC_PsqStGqrInline<W, I>(cpu->gqr[I], addr, value);
}

template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE void PPC_PsqStInline(uint32_t addr, double value)
{
    PPC_PsqStInline<W, I>(TryGetCpuContext(), addr, value);
}

template <uint32_t W, uint32_t I = 0u>
MKW_PPC_FORCE_INLINE void PPC_PsqStGqrInline(CpuContext* cpu, uint32_t gqrValue, uint32_t addr, double value)
{
    if (!cpu) [[unlikely]]
    {
        std::abort();
    }
    PPC_PsqStGqrInline<W, I>(gqrValue, addr, value);
}

template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE void PPC_PsqStKnownInline(CpuContext*, uint32_t addr, double value)
{
    static_assert(W <= 1u, "psq store W must be 0 or 1");
    static_assert(I < 8u, "psq store GQR index must be 0..7");
    if constexpr (I == 0u && GQR == 0u)
        return PPC_PsqStGqrInline<W, I>(GQR, addr, value);
    constexpr uint32_t type = GQR & 0x7u;
    constexpr uint32_t scale = (GQR >> 8) & 0x3Fu;
if constexpr (type == 0u)
    {
if constexpr (W == 0u) PpcStorePairPsqFloatFastInline(addr, value);
        else PpcStoreSinglePsqFloatFastInline(addr, value);
    }
    else if constexpr (type == 4u)
    {
        if constexpr (W == 0u && scale == 61u)
        {
            if constexpr (W == 0u) PpcStorePairPsqQuantizedFastInline<uint8_t>(addr, value, scale);
            else PpcStoreSinglePsqQuantizedFastInline<uint8_t>(addr, value, scale);
        }
        else
        {
            if constexpr (W == 0u) PpcStorePairPsqQuantizedFastInline<uint8_t>(addr, value, scale);
            else PpcStoreSinglePsqQuantizedFastInline<uint8_t>(addr, value, scale);
        }
    }
    else if constexpr (type == 5u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedFastInline<uint16_t>(addr, value, scale);
        else PpcStoreSinglePsqQuantizedFastInline<uint16_t>(addr, value, scale);
    }
    else if constexpr (type == 6u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedFastInline<int8_t>(addr, value, scale);
        else PpcStoreSinglePsqQuantizedFastInline<int8_t>(addr, value, scale);
    }
    else if constexpr (type == 7u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedFastInline<int16_t>(addr, value, scale);
        else PpcStoreSinglePsqQuantizedFastInline<int16_t>(addr, value, scale);
    }
    else
    {
        PPC_PsqSt(addr, value, W, I);
    }
}

// PPC_PsqStKnownInline<W, I, GQR>(ctx, addr, PPC_PsFromScalarInline(scalar)), with the paired
// float store done straight from the scalar.
template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE void PPC_PsqStKnownScalarInline(CpuContext* ctx, uint32_t addr, double scalar)
{
    if constexpr (W == 0u && (GQR & 0x7u) == 0u) PpcStorePairPsqFloatFastFromScalarInline(addr, scalar);
    else PPC_PsqStKnownInline<W, I, GQR>(ctx, addr, PPC_PsFromScalarInline(scalar));
}

// Cold generic body for the stack-form psq_st. See PPC_PsqStGeneric: the full
// switch stays out of line so the float fast path in the hot wrapper below can
// be force-inlined.
template <uint32_t W, uint32_t I>
MKW_PPC_NO_INLINE MKW_PPC_COLD inline void PPC_PsqStStackGeneric(uint32_t gqr, uint32_t addr, double value)
{
    static_assert(W <= 1u, "psq stack store W must be 0 or 1");
    static_assert(I < 8u, "psq stack store GQR index must be 0..7");
    if constexpr (W == 0u)
    {
        switch (gqr & 0x0000FFFFu)
        {
        case 0x0000u:
PpcStorePairPsqFloatStackInline(addr, value);
            return;
        case 0x0004u:
PpcStorePairPsqQuantizedStackInline<uint8_t>(addr, value, 0u);
            return;
        case 0x0005u:
PpcStorePairPsqQuantizedStackInline<uint16_t>(addr, value, 0u);
            return;
        case 0x0006u:
PpcStorePairPsqQuantizedStackInline<int8_t>(addr, value, 0u);
            return;
        case 0x0007u:
PpcStorePairPsqQuantizedStackInline<int16_t>(addr, value, 0u);
            return;
        case 0x3D04u:
PpcStorePairPsqQuantizedStackInline<uint8_t>(addr, value, 61u);
            return;
        default:
            break;
        }
    }
    else
    {
        const uint32_t type = gqr & 0x7u;
        const uint32_t scale = (gqr >> 8) & 0x3Fu;
        switch (type)
        {
        case 0u:
PpcStoreSinglePsqFloatStackInline(addr, value);
            return;
        case 4u:
PpcStoreSinglePsqQuantizedStackInline<uint8_t>(addr, value, scale);
            return;
        case 5u:
PpcStoreSinglePsqQuantizedStackInline<uint16_t>(addr, value, scale);
            return;
        case 6u:
PpcStoreSinglePsqQuantizedStackInline<int8_t>(addr, value, scale);
            return;
        case 7u:
PpcStoreSinglePsqQuantizedStackInline<int16_t>(addr, value, scale);
            return;
        default:
            break;
        }
    }

    PPC_PsqSt(addr, value, W, I);
}

// As for stack loads, a different GQR setup takes the full dispatch.
template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE void PPC_PsqStStackInline(CpuContext* cpu, uint32_t addr, double value)
{
    static_assert(W <= 1u, "psq stack store W must be 0 or 1");
    static_assert(I < 8u, "psq stack store GQR index must be 0..7");
    if (!cpu) [[unlikely]]
    {
        std::abort();
    }

    const uint32_t gqr = cpu->gqr[I];
    constexpr uint32_t sdkStore = kPpcSdkSingleType<W, I>;
    if constexpr (sdkStore != 0u)
    {
        if ((gqr & 0x3F07u) == sdkStore) [[likely]]
            return PPC_PsqStKnownStackInline<W, I, sdkStore>(cpu, addr, value);
    }
    else if constexpr (W == 0u)
    {
        // Paired float requires store type 0 *and* store scale 0, matching the
        // generic body's dispatch on the whole store halfword.
        if ((gqr & 0x0000FFFFu) == 0x0000u) [[likely]]
        {
            PpcStorePairPsqFloatStackInline(addr, value);
            return;
        }
    }
    else
    {
        // Scalar float ignores the store scale, exactly like the generic switch.
        if ((gqr & 0x7u) == 0u) [[likely]]
        {
            PpcStoreSinglePsqFloatStackInline(addr, value);
            return;
        }
    }

    PPC_PsqStStackGeneric<W, I>(gqr, addr, value);
}

template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE void PPC_PsqStStackInline(uint32_t addr, double value)
{
    PPC_PsqStStackInline<W, I>(TryGetCpuContext(), addr, value);
}

// Context-free PSQ entries for translated regions which own GQR state as an
// ordinary native value. All architecturally valid quantization encodings are
// handled directly; reserved encodings retain the generic helper's abort.
template <uint32_t W, bool Stack>
MKW_PPC_NO_INLINE MKW_PPC_COLD double PPC_PsqLStateFallback(uint32_t gqr, uint32_t addr);

extern template double PPC_PsqLStateFallback<0u, false>(uint32_t, uint32_t);
extern template double PPC_PsqLStateFallback<0u, true>(uint32_t, uint32_t);
extern template double PPC_PsqLStateFallback<1u, false>(uint32_t, uint32_t);
extern template double PPC_PsqLStateFallback<1u, true>(uint32_t, uint32_t);

// Keep the normal explicit-state path small and directly optimizable. Exact
// unscaled encodings cover the SDK's common GQR setup; scaled and reserved
// encodings retain the complete implementation in one cold outlined body.
template <uint32_t W, uint32_t I, bool Stack>
MKW_PPC_FORCE_INLINE double PPC_PsqLStateInline(uint32_t gqr, uint32_t addr)
{
    static_assert(W <= 1u && I < 8u);
    switch (gqr & 0xFFFF0000u)
    {
    case 0x00000000u:
        if constexpr (W == 0u) return Stack ? PpcLoadPairPsqFloatStackInline(addr) : PpcLoadPairPsqFloatFastInline(addr);
        else return Stack ? PpcLoadSinglePsqFloatStackInline(addr) : PpcLoadSinglePsqFloatFastInline(addr);
    case 0x00040000u:
        if constexpr (W == 0u) return Stack ? PpcLoadPairPsqIntegerStackInline<uint8_t>(addr, 0u) : PpcLoadPairPsqIntegerFastInline<uint8_t>(addr, 0u);
        else return Stack ? PpcLoadSinglePsqQuantizedStackInline<uint8_t>(addr, 0u) : PpcLoadSinglePsqQuantizedFastInline<uint8_t>(addr, 0u);
    case 0x00050000u:
        if constexpr (W == 0u) return Stack ? PpcLoadPairPsqIntegerStackInline<uint16_t>(addr, 0u) : PpcLoadPairPsqIntegerFastInline<uint16_t>(addr, 0u);
        else return Stack ? PpcLoadSinglePsqQuantizedStackInline<uint16_t>(addr, 0u) : PpcLoadSinglePsqQuantizedFastInline<uint16_t>(addr, 0u);
    case 0x00060000u:
        if constexpr (W == 0u) return Stack ? PpcLoadPairPsqIntegerStackInline<int8_t>(addr, 0u) : PpcLoadPairPsqIntegerFastInline<int8_t>(addr, 0u);
        else return Stack ? PpcLoadSinglePsqQuantizedStackInline<int8_t>(addr, 0u) : PpcLoadSinglePsqQuantizedFastInline<int8_t>(addr, 0u);
    case 0x00070000u:
        if constexpr (W == 0u) return Stack ? PpcLoadPairPsqIntegerStackInline<int16_t>(addr, 0u) : PpcLoadPairPsqIntegerFastInline<int16_t>(addr, 0u);
        else return Stack ? PpcLoadSinglePsqQuantizedStackInline<int16_t>(addr, 0u) : PpcLoadSinglePsqQuantizedFastInline<int16_t>(addr, 0u);
    default:
        return PPC_PsqLStateFallback<W, Stack>(gqr, addr);
    }
}

template <uint32_t W, bool Stack>
MKW_PPC_NO_INLINE MKW_PPC_COLD void PPC_PsqStStateFallback(uint32_t gqr, uint32_t addr, double value);

extern template void PPC_PsqStStateFallback<0u, false>(uint32_t, uint32_t, double);
extern template void PPC_PsqStStateFallback<0u, true>(uint32_t, uint32_t, double);
extern template void PPC_PsqStStateFallback<1u, false>(uint32_t, uint32_t, double);
extern template void PPC_PsqStStateFallback<1u, true>(uint32_t, uint32_t, double);

template <uint32_t W, uint32_t I, bool Stack>
MKW_PPC_FORCE_INLINE void PPC_PsqStStateInline(uint32_t gqr, uint32_t addr, double value)
{
    static_assert(W <= 1u && I < 8u);
    switch (gqr & 0xFFFFu)
    {
    case 0x0000u:
        if constexpr (W == 0u) Stack ? PpcStorePairPsqFloatStackInline(addr, value) : PpcStorePairPsqFloatFastInline(addr, value);
        else Stack ? PpcStoreSinglePsqFloatStackInline(addr, value) : PpcStoreSinglePsqFloatFastInline(addr, value);
        return;
    case 0x0004u:
        if constexpr (W == 0u) { if constexpr (Stack) PpcStorePairPsqQuantizedStackInline<uint8_t>(addr, value, 0u); else PpcStorePairPsqQuantizedFastInline<uint8_t>(addr, value, 0u); }
        else { if constexpr (Stack) PpcStoreSinglePsqQuantizedStackInline<uint8_t>(addr, value, 0u); else PpcStoreSinglePsqQuantizedFastInline<uint8_t>(addr, value, 0u); }
        return;
    case 0x0005u:
        if constexpr (W == 0u) { if constexpr (Stack) PpcStorePairPsqQuantizedStackInline<uint16_t>(addr, value, 0u); else PpcStorePairPsqQuantizedFastInline<uint16_t>(addr, value, 0u); }
        else { if constexpr (Stack) PpcStoreSinglePsqQuantizedStackInline<uint16_t>(addr, value, 0u); else PpcStoreSinglePsqQuantizedFastInline<uint16_t>(addr, value, 0u); }
        return;
    case 0x0006u:
        if constexpr (W == 0u) { if constexpr (Stack) PpcStorePairPsqQuantizedStackInline<int8_t>(addr, value, 0u); else PpcStorePairPsqQuantizedFastInline<int8_t>(addr, value, 0u); }
        else { if constexpr (Stack) PpcStoreSinglePsqQuantizedStackInline<int8_t>(addr, value, 0u); else PpcStoreSinglePsqQuantizedFastInline<int8_t>(addr, value, 0u); }
        return;
    case 0x0007u:
        if constexpr (W == 0u) { if constexpr (Stack) PpcStorePairPsqQuantizedStackInline<int16_t>(addr, value, 0u); else PpcStorePairPsqQuantizedFastInline<int16_t>(addr, value, 0u); }
        else { if constexpr (Stack) PpcStoreSinglePsqQuantizedStackInline<int16_t>(addr, value, 0u); else PpcStoreSinglePsqQuantizedFastInline<int16_t>(addr, value, 0u); }
        return;
    default:
        PPC_PsqStStateFallback<W, Stack>(gqr, addr, value);
        return;
    }
}

template <uint32_t W>
MKW_PPC_NO_INLINE MKW_PPC_COLD double PPC_PsqLResolvedStateFallback(
    uint32_t gqr, uint8_t* resolvedHost, uint32_t offset, uint32_t addr);

extern template double PPC_PsqLResolvedStateFallback<0u>(uint32_t, uint8_t*, uint32_t, uint32_t);
extern template double PPC_PsqLResolvedStateFallback<1u>(uint32_t, uint8_t*, uint32_t, uint32_t);

template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE double PPC_PsqLResolvedStateInline(
    uint32_t gqr, uint8_t* resolvedHost, uint32_t offset, uint32_t addr)
{
    static_assert(W <= 1u && I < 8u);
    if (!resolvedHost) [[unlikely]] return PPC_PsqLStateInline<W, I, false>(gqr, addr);
    const uint32_t type = (gqr >> 16) & 0x7u;
    if (type == 0u) {
        if constexpr (W == 0u) return PpcLoadPairPsqFloatResolvedInline(resolvedHost, offset, addr);
        else return PpcLoadSinglePsqFloatResolvedInline(resolvedHost, offset, addr);
    }
    if constexpr (W == 0u)
    {
        switch (gqr & 0x3F070000u)
        {
        case 0x00040000u: return PpcLoadPairPsqIntegerResolvedInline<uint8_t>(resolvedHost, offset, addr, 0u);
        case 0x00050000u: return PpcLoadPairPsqIntegerResolvedInline<uint16_t>(resolvedHost, offset, addr, 0u);
        case 0x00060000u: return PpcLoadPairPsqIntegerResolvedInline<int8_t>(resolvedHost, offset, addr, 0u);
        case 0x00070000u: return PpcLoadPairPsqIntegerResolvedInline<int16_t>(resolvedHost, offset, addr, 0u);
        default: return PPC_PsqLResolvedStateFallback<W>(gqr, resolvedHost, offset, addr);
        }
    }
    else
    {
        switch (gqr & 0x3F070000u)
        {
        case 0x00040000u: return PpcLoadSinglePsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, 0u);
        case 0x00050000u: return PpcLoadSinglePsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, 0u);
        case 0x00060000u: return PpcLoadSinglePsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, 0u);
        case 0x00070000u: return PpcLoadSinglePsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, 0u);
        default: return PPC_PsqLResolvedStateFallback<W>(gqr, resolvedHost, offset, addr);
        }
    }
}

template <uint32_t W>
MKW_PPC_NO_INLINE MKW_PPC_COLD void PPC_PsqStResolvedStateFallback(
    uint32_t gqr, uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value);

extern template void PPC_PsqStResolvedStateFallback<0u>(uint32_t, uint8_t*, uint32_t, uint32_t, double);
extern template void PPC_PsqStResolvedStateFallback<1u>(uint32_t, uint8_t*, uint32_t, uint32_t, double);

template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE void PPC_PsqStResolvedStateInline(
    uint32_t gqr, uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value)
{
    static_assert(W <= 1u && I < 8u);
    if (!resolvedHost) [[unlikely]]
    {
        PPC_PsqStStateInline<W, I, false>(gqr, addr, value);
        return;
    }
    const uint32_t type = gqr & 0x7u;
    if (type == 0u) {
        if constexpr (W == 0u) PpcStorePairPsqFloatResolvedInline(resolvedHost, offset, addr, value);
        else PpcStoreSinglePsqFloatResolvedInline(resolvedHost, offset, addr, value);
        return;
    }
    if constexpr (W == 0u)
    {
        switch (gqr & 0x3F07u)
        {
        case 0x3D04u: PpcStorePairPsqU8Scale61ResolvedInline(resolvedHost, offset, addr, value); return;
        case 4u: PpcStorePairPsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, 0u); return;
        case 5u: PpcStorePairPsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, value, 0u); return;
        case 6u: PpcStorePairPsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, value, 0u); return;
        case 7u: PpcStorePairPsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, value, 0u); return;
        default: PPC_PsqStResolvedStateFallback<W>(gqr, resolvedHost, offset, addr, value); return;
        }
    }
    else
    {
        switch (gqr & 0x3F07u)
        {
        case 4u: PpcStoreSinglePsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, 0u); return;
        case 5u: PpcStoreSinglePsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, value, 0u); return;
        case 6u: PpcStoreSinglePsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, value, 0u); return;
        case 7u: PpcStoreSinglePsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, value, 0u); return;
        default: PPC_PsqStResolvedStateFallback<W>(gqr, resolvedHost, offset, addr, value); return;
        }
    }
}

template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE void PPC_PsqStKnownStackInline(CpuContext*, uint32_t addr, double value)
{
    static_assert(W <= 1u, "psq stack store W must be 0 or 1");
    static_assert(I < 8u, "psq stack store GQR index must be 0..7");
    constexpr uint32_t type = GQR & 0x7u;
    constexpr uint32_t scale = (GQR >> 8) & 0x3Fu;
if constexpr (type == 0u)
    {
if constexpr (W == 0u) PpcStorePairPsqFloatStackInline(addr, value);
        else PpcStoreSinglePsqFloatStackInline(addr, value);
    }
    else if constexpr (type == 4u)
    {
        if constexpr (W == 0u && scale == 61u)
        {
            if constexpr (W == 0u) PpcStorePairPsqQuantizedStackInline<uint8_t>(addr, value, scale);
            else PpcStoreSinglePsqQuantizedStackInline<uint8_t>(addr, value, scale);
        }
        else
        {
            if constexpr (W == 0u) PpcStorePairPsqQuantizedStackInline<uint8_t>(addr, value, scale);
            else PpcStoreSinglePsqQuantizedStackInline<uint8_t>(addr, value, scale);
        }
    }
    else if constexpr (type == 5u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedStackInline<uint16_t>(addr, value, scale);
        else PpcStoreSinglePsqQuantizedStackInline<uint16_t>(addr, value, scale);
    }
    else if constexpr (type == 6u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedStackInline<int8_t>(addr, value, scale);
        else PpcStoreSinglePsqQuantizedStackInline<int8_t>(addr, value, scale);
    }
    else if constexpr (type == 7u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedStackInline<int16_t>(addr, value, scale);
        else PpcStoreSinglePsqQuantizedStackInline<int16_t>(addr, value, scale);
    }
    else
    {
        PPC_PsqSt(addr, value, W, I);
    }
}

// PPC_PsqStKnownStackInline<W, I, GQR>(ctx, addr, PPC_PsFromScalarInline(scalar)), with the paired
// float store done straight from the scalar.
template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE void PPC_PsqStKnownStackScalarInline(CpuContext* ctx, uint32_t addr, double scalar)
{
    if constexpr (W == 0u && (GQR & 0x7u) == 0u) PpcStorePairPsqFloatStackFromScalarInline(addr, scalar);
    else PPC_PsqStKnownStackInline<W, I, GQR>(ctx, addr, PPC_PsFromScalarInline(scalar));
}

// Cold generic body for the resolved-host psq_l. Only reached with a non-null
// resolvedHost; the null case keeps its original PPC_PsqL behaviour in the
// force-inlined wrapper below.
template <uint32_t W, uint32_t I>
MKW_PPC_NO_INLINE MKW_PPC_COLD inline double PPC_PsqLResolvedGeneric(
    uint32_t gqr, uint8_t* resolvedHost, uint32_t offset, uint32_t addr)
{
    if constexpr (W == 0u) {
        switch (gqr & 0xFFFF0000u) {
        case 0x00000000u: return PpcLoadPairPsqFloatResolvedInline(resolvedHost, offset, addr);
        case 0x00040000u: return PpcLoadPairPsqIntegerResolvedInline<uint8_t>(resolvedHost, offset, addr);
        case 0x00050000u: return PpcLoadPairPsqIntegerResolvedInline<uint16_t>(resolvedHost, offset, addr);
        case 0x00060000u: return PpcLoadPairPsqIntegerResolvedInline<int8_t>(resolvedHost, offset, addr);
        case 0x00070000u: return PpcLoadPairPsqIntegerResolvedInline<int16_t>(resolvedHost, offset, addr);
        default: return PPC_PsqL(addr, W, I);
        }
    } else {
        const uint32_t type = (gqr >> 16) & 7u;
        const uint32_t scale = (gqr >> 24) & 0x3Fu;
        switch (type) {
        case 0u: return PpcLoadSinglePsqFloatResolvedInline(resolvedHost, offset, addr);
        case 4u: return PpcLoadSinglePsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, scale);
        case 5u: return PpcLoadSinglePsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, scale);
        case 6u: return PpcLoadSinglePsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, scale);
        case 7u: return PpcLoadSinglePsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, scale);
        default: return PPC_PsqL(addr, W, I);
        }
    }
}

// Hot wrapper with hoisted GQR: resolved host pointer plus the float GQR encoding
// is a compare and a direct byteswapped access without reloading ctx->gqr[I].
// Null host and non-float encodings tail-call the shared cold fallback in ppc_quantized.cpp.
template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE double PPC_PsqLResolvedGqrInline(CpuContext* cpu, uint32_t gqr,
                                                      uint8_t* resolvedHost,
                                                      uint32_t offset, uint32_t addr)
{
    (void)cpu;
    static_assert(W <= 1u && I < 8u);
    if (!resolvedHost) [[unlikely]]
        return PPC_PsqLResolvedStateFallback<W>(gqr, nullptr, offset, addr);
    if constexpr (W == 0u) {
        // Paired float: load type 0 with load scale 0.
        if ((gqr & 0xFFFF0000u) == 0x00000000u) [[likely]]
            return PpcLoadPairPsqFloatResolvedInline(resolvedHost, offset, addr);
    } else {
        // Scalar float ignores the load scale.
        if (((gqr >> 16) & 7u) == 0u) [[likely]]
            return PpcLoadSinglePsqFloatResolvedInline(resolvedHost, offset, addr);
    }
    return PPC_PsqLResolvedStateFallback<W>(gqr, resolvedHost, offset, addr);
}

// Hot wrapper: resolved host pointer plus the float GQR encoding is the case
// that dominates translated code, so it is a compare and a direct byteswapped
// access. Null host and every non-float encoding stay out of line.
template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE double PPC_PsqLResolvedInline(CpuContext* cpu, uint8_t* resolvedHost,
                                                   uint32_t offset, uint32_t addr)
{
    if (!resolvedHost) [[unlikely]] return PPC_PsqL(addr, W, I);
    return PPC_PsqLResolvedGqrInline<W, I>(cpu, cpu->gqr[I], resolvedHost, offset, addr);
}

template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_NO_INLINE MKW_PPC_COLD inline double PPC_PsqLKnownResolvedFallback(
    uint32_t addr)
{
    return PPC_PsqLKnownInline<W, I, GQR>(nullptr, addr);
}

template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE double PPC_PsqLKnownResolvedInline(CpuContext* cpu, uint8_t* resolvedHost,
                                                        uint32_t offset, uint32_t addr)
{
    if (!resolvedHost) [[unlikely]] return PPC_PsqLKnownResolvedFallback<W, I, GQR>(addr);
    static_assert(W <= 1u, "psq resolved load W must be 0 or 1");
    static_assert(I < 8u, "psq resolved load GQR index must be 0..7");
    constexpr uint32_t type = (GQR >> 16) & 0x7u;
    constexpr uint32_t scale = (GQR >> 24) & 0x3Fu;
if constexpr (type == 0u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqFloatResolvedInline(resolvedHost, offset, addr);
        else return PpcLoadSinglePsqFloatResolvedInline(resolvedHost, offset, addr);
    }
    else if constexpr (type == 4u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerResolvedInline<uint8_t>(resolvedHost, offset, addr, scale);
        else return PpcLoadSinglePsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, scale);
    }
    else if constexpr (type == 5u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerResolvedInline<uint16_t>(resolvedHost, offset, addr, scale);
        else return PpcLoadSinglePsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, scale);
    }
    else if constexpr (type == 6u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerResolvedInline<int8_t>(resolvedHost, offset, addr, scale);
        else return PpcLoadSinglePsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, scale);
    }
    else if constexpr (type == 7u)
    {
if constexpr (W == 0u) return PpcLoadPairPsqIntegerResolvedInline<int16_t>(resolvedHost, offset, addr, scale);
        else return PpcLoadSinglePsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, scale);
    }
    else
    {
        return PPC_PsqL(addr, W, I);
    }
}

// Cold generic body for the resolved-host psq_st. Only reached with a non-null
// resolvedHost; the null case keeps its original PPC_PsqSt behaviour in the
// force-inlined wrapper below.
template <uint32_t W, uint32_t I>
MKW_PPC_NO_INLINE MKW_PPC_COLD inline void PPC_PsqStResolvedGeneric(
    uint32_t gqr, uint8_t* resolvedHost, uint32_t offset, uint32_t addr, double value)
{
    if constexpr (W == 0u) {
        switch (gqr & 0xFFFFu) {
        case 0x0000u: PpcStorePairPsqFloatResolvedInline(resolvedHost, offset, addr, value); return;
        case 0x0004u: PpcStorePairPsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, 0u); return;
        case 0x0005u: PpcStorePairPsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, value, 0u); return;
        case 0x0006u: PpcStorePairPsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, value, 0u); return;
        case 0x0007u: PpcStorePairPsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, value, 0u); return;
        case 0x3D04u: PpcStorePairPsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, 61u); return;
        default: PPC_PsqSt(addr, value, W, I); return;
        }
    } else {
        const uint32_t type = gqr & 7u;
        const uint32_t scale = (gqr >> 8) & 0x3Fu;
        switch (type) {
        case 0u: PpcStoreSinglePsqFloatResolvedInline(resolvedHost, offset, addr, value); return;
        case 4u: PpcStoreSinglePsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, scale); return;
        case 5u: PpcStoreSinglePsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, value, scale); return;
        case 6u: PpcStoreSinglePsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, value, scale); return;
        case 7u: PpcStoreSinglePsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, value, scale); return;
        default: PPC_PsqSt(addr, value, W, I); return;
        }
    }
}

// Hot wrapper with hoisted GQR: resolved host pointer plus the float GQR encoding
// becomes a compare and a direct byteswapped store without reloading ctx->gqr[I].
// Null host and non-float encodings tail-call the shared cold fallback in ppc_quantized.cpp.
template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE void PPC_PsqStResolvedGqrInline(CpuContext* cpu, uint32_t gqr,
                                                     uint8_t* resolvedHost,
                                                     uint32_t offset, uint32_t addr, double value)
{
    (void)cpu;
    static_assert(W <= 1u && I < 8u);
    if (!resolvedHost) [[unlikely]] {
        PPC_PsqStResolvedStateFallback<W>(gqr, nullptr, offset, addr, value);
        return;
    }
    if constexpr (W == 0u) {
        // Paired float: store type 0 with store scale 0.
        if ((gqr & 0xFFFFu) == 0x0000u) [[likely]] {
            PpcStorePairPsqFloatResolvedInline(resolvedHost, offset, addr, value);
            return;
        }
    } else {
        // Scalar float ignores the store scale.
        if ((gqr & 7u) == 0u) [[likely]] {
            PpcStoreSinglePsqFloatResolvedInline(resolvedHost, offset, addr, value);
            return;
        }
    }
    PPC_PsqStResolvedStateFallback<W>(gqr, resolvedHost, offset, addr, value);
}

// Hot wrapper: resolved host pointer plus the float GQR encoding becomes a
// compare and a direct byteswapped store. Null host and every non-float
// encoding (including U8 scale 61) stay out of line.
template <uint32_t W, uint32_t I>
MKW_PPC_FORCE_INLINE void PPC_PsqStResolvedInline(CpuContext* cpu, uint8_t* resolvedHost,
                                                  uint32_t offset, uint32_t addr, double value)
{
    if (!resolvedHost) [[unlikely]] { PPC_PsqSt(addr, value, W, I); return; }
    PPC_PsqStResolvedGqrInline<W, I>(cpu, cpu->gqr[I], resolvedHost, offset, addr, value);
}

template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_NO_INLINE MKW_PPC_COLD inline void PPC_PsqStKnownResolvedFallback(
    uint32_t addr, double value)
{
    PPC_PsqStKnownInline<W, I, GQR>(nullptr, addr, value);
}


template <uint32_t W, uint32_t I, uint32_t GQR>
MKW_PPC_FORCE_INLINE void PPC_PsqStKnownResolvedInline(CpuContext* cpu, uint8_t* resolvedHost,
                                                       uint32_t offset, uint32_t addr, double value)
{
    if (!resolvedHost) [[unlikely]] { PPC_PsqStKnownResolvedFallback<W, I, GQR>(addr, value); return; }
    static_assert(W <= 1u, "psq resolved store W must be 0 or 1");
    static_assert(I < 8u, "psq resolved store GQR index must be 0..7");
    constexpr uint32_t type = GQR & 0x7u;
    constexpr uint32_t scale = (GQR >> 8) & 0x3Fu;
if constexpr (type == 0u)
    {
if constexpr (W == 0u) PpcStorePairPsqFloatResolvedInline(resolvedHost, offset, addr, value);
        else PpcStoreSinglePsqFloatResolvedInline(resolvedHost, offset, addr, value);
    }
    else if constexpr (type == 4u)
    {
        if constexpr (W == 0u && scale == 61u)
        {
            if constexpr (W == 0u) PpcStorePairPsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, scale);
            else PpcStoreSinglePsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, scale);
        }
        else
        {
            if constexpr (W == 0u) PpcStorePairPsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, scale);
            else PpcStoreSinglePsqQuantizedResolvedInline<uint8_t>(resolvedHost, offset, addr, value, scale);
        }
    }
    else if constexpr (type == 5u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, value, scale);
        else PpcStoreSinglePsqQuantizedResolvedInline<uint16_t>(resolvedHost, offset, addr, value, scale);
    }
    else if constexpr (type == 6u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, value, scale);
        else PpcStoreSinglePsqQuantizedResolvedInline<int8_t>(resolvedHost, offset, addr, value, scale);
    }
    else if constexpr (type == 7u)
    {
if constexpr (W == 0u) PpcStorePairPsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, value, scale);
        else PpcStoreSinglePsqQuantizedResolvedInline<int16_t>(resolvedHost, offset, addr, value, scale);
    }
    else
    {
        PPC_PsqSt(addr, value, W, I);
    }
}
