// Native THP video frame decoder, in place of the game's THPVideoDecode.
//
// A THP video frame is a baseline JPEG: 4:2:0 YCbCr, Huffman coded, no restart markers and
// no 0xFF byte stuffing in the scan. The game's decoder writes the three planes as GX I8
// textures (8x4 texel tiles), which the movie player then draws. Translated, that decoder
// costs a large share of a frame on slow hosts (the menus play up to four movies at once),
// so this one decodes natively into the same layout.
//
// The decoding core is plain C++ over byte buffers; the override at the bottom maps the
// guest buffers.

#include "thp_decode.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace ThpDecode {
namespace {

constexpr uint8_t kZigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

constexpr int kLookupBits = 9;

struct HuffmanTable {
    bool valid = false;
    // Fast path: the next kLookupBits bits give the code length (0 = longer code) and symbol.
    std::array<uint8_t, 1 << kLookupBits> fastLength{};
    std::array<uint8_t, 1 << kLookupBits> fastSymbol{};
    // Slow path (canonical decoding): per code length, the largest code and the index
    // offset into the symbol list.
    std::array<int32_t, 18> maxCode{};
    std::array<int32_t, 17> valueOffset{};
    std::array<uint8_t, 256> symbols{};
};

struct Component {
    uint8_t id = 0;
    uint8_t h = 1, v = 1;
    uint8_t quant = 0;
    uint8_t dcTable = 0, acTable = 0;
    int dcPredictor = 0;
};

struct BitReader {
    const uint8_t* p;
    const uint8_t* end;
    uint32_t bits = 0;  // left-aligned bit buffer
    int count = 0;
    bool overrun = false;

    void fill() {
        while (count <= 24) {
            uint32_t byte = 0;
            if (p < end) {
                byte = *p++;
            } else {
                overrun = true;
            }
            bits |= byte << (24 - count);
            count += 8;
        }
    }
    uint32_t peek(int n) {
        fill();
        return bits >> (32 - n);
    }
    void skip(int n) {
        bits <<= n;
        count -= n;
    }
    uint32_t get(int n) {
        const uint32_t v = peek(n);
        skip(n);
        return v;
    }
};

struct Decoder {
    std::array<std::array<uint16_t, 64>, 4> quant{};
    std::array<HuffmanTable, 2> dc{}, ac{};
    std::array<Component, 3> components{};
    int componentCount = 0;
    int width = 0, height = 0;
    bool haveFrame = false;
};

bool BuildHuffman(HuffmanTable& table, const uint8_t* counts, const uint8_t* symbols, int total) {
    table = {};
    int k = 0;
    int code = 0;
    for (int length = 1; length <= 16; ++length) {
        table.valueOffset[length] = k - code;
        for (int i = 0; i < counts[length - 1]; ++i, ++k, ++code) {
            if (k >= 256 || k >= total) {
                return false;
            }
            table.symbols[k] = symbols[k];
            if (length <= kLookupBits) {
                const int shift = kLookupBits - length;
                for (int fill = 0; fill < (1 << shift); ++fill) {
                    table.fastLength[(code << shift) | fill] = static_cast<uint8_t>(length);
                    table.fastSymbol[(code << shift) | fill] = symbols[k];
                }
            }
        }
        table.maxCode[length] = counts[length - 1] != 0 ? code - 1 : -1;
        code <<= 1;
    }
    table.maxCode[17] = 0x7fffffff;
    table.valid = true;
    return true;
}

int DecodeSymbol(BitReader& br, const HuffmanTable& table) {
    const uint32_t look = br.peek(kLookupBits);
    if (const int length = table.fastLength[look]; length != 0) {
        br.skip(length);
        return table.fastSymbol[look];
    }
    const uint32_t word = br.peek(16);
    for (int length = kLookupBits + 1; length <= 16; ++length) {
        const int code = static_cast<int>(word >> (16 - length));
        if (table.maxCode[length] >= 0 && code <= table.maxCode[length]) {
            br.skip(length);
            return table.symbols[(table.valueOffset[length] + code) & 0xff];
        }
    }
    br.skip(16);
    return 0;  // corrupt code
}

int Extend(uint32_t value, int length) {
    return value < (1u << (length - 1)) ? static_cast<int>(value) - (1 << length) + 1 : static_cast<int>(value);
}

// Integer inverse DCT (the accurate "islow" method of the IJG libjpeg: 13-bit constants, two
// extra bits between the passes) on dequantised coefficients, writing 8x8 samples with level
// shift and clamping. Integer arithmetic: floating point is slow where this runs (Espresso,
// and far more so the emulated one). The coefficients are cleared as they are read, so the
// next block starts from zeros without a memset.
constexpr int kConstBits = 13;
constexpr int kPass1Bits = 2;
constexpr int32_t kFix0_298631336 = 2446, kFix0_390180644 = 3196, kFix0_541196100 = 4433, kFix0_765366865 = 6270,
                  kFix0_899976223 = 7373, kFix1_175875602 = 9633, kFix1_501321110 = 12299, kFix1_847759065 = 15137,
                  kFix1_961570560 = 16069, kFix2_053119869 = 16819, kFix2_562915447 = 20995, kFix3_072711026 = 25172;

inline int32_t Descale(int32_t x, int n) { return (x + (1 << (n - 1))) >> n; }

inline uint8_t ClampSample(int32_t v) { return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); }

// One 8-point IDCT; in[] is read with the given stride, results go to r[0..7] unscaled.
#define THP_IDCT_1D(i0, i1, i2, i3, i4, i5, i6, i7, r)                                                                \
    do {                                                                                                               \
        int32_t z2 = (i2), z3 = (i6);                                                                                  \
        int32_t z1 = (z2 + z3) * kFix0_541196100;                                                                      \
        const int32_t t2 = z1 - z3 * kFix1_847759065;                                                                  \
        const int32_t t3 = z1 + z2 * kFix0_765366865;                                                                  \
        z2 = (i0);                                                                                                     \
        z3 = (i4);                                                                                                     \
        const int32_t t0 = (z2 + z3) * (1 << kConstBits);                                                              \
        const int32_t t1 = (z2 - z3) * (1 << kConstBits);                                                              \
        const int32_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;                                      \
        int32_t o0 = (i7), o1 = (i5), o2 = (i3), o3 = (i1);                                                            \
        z1 = o0 + o3;                                                                                                  \
        z2 = o1 + o2;                                                                                                  \
        z3 = o0 + o2;                                                                                                  \
        int32_t z4 = o1 + o3;                                                                                          \
        const int32_t z5 = (z3 + z4) * kFix1_175875602;                                                                \
        o0 *= kFix0_298631336;                                                                                         \
        o1 *= kFix2_053119869;                                                                                         \
        o2 *= kFix3_072711026;                                                                                         \
        o3 *= kFix1_501321110;                                                                                         \
        z1 *= -kFix0_899976223;                                                                                        \
        z2 *= -kFix2_562915447;                                                                                        \
        z3 = z3 * -kFix1_961570560 + z5;                                                                               \
        z4 = z4 * -kFix0_390180644 + z5;                                                                               \
        o0 += z1 + z3;                                                                                                 \
        o1 += z2 + z4;                                                                                                 \
        o2 += z2 + z3;                                                                                                 \
        o3 += z1 + z4;                                                                                                 \
        r[0] = t10 + o3;                                                                                               \
        r[7] = t10 - o3;                                                                                               \
        r[1] = t11 + o2;                                                                                               \
        r[6] = t11 - o2;                                                                                               \
        r[2] = t12 + o1;                                                                                               \
        r[5] = t12 - o1;                                                                                               \
        r[3] = t13 + o0;                                                                                               \
        r[4] = t13 - o0;                                                                                               \
    } while (0)

// last: the highest zigzag index DecodeBlock stored (0 for a DC-only block).
void InverseDct(int32_t* in, int last, uint8_t* out, int outStride) {
    if (last == 0) {
        // DC only, the most common block in these movies: a flat block.
        const uint8_t v = ClampSample(Descale(in[0], 3) + 128);
        in[0] = 0;
        for (int y = 0; y < 8; ++y) {
            std::memset(out + y * outStride, v, 8);
        }
        return;
    }
    int32_t ws[64];
    for (int x = 0; x < 8; ++x) {
        int32_t* s = in + x;
        if ((s[8] | s[16] | s[24] | s[32] | s[40] | s[48] | s[56]) == 0) {
            const int32_t dcValue = s[0] * (1 << kPass1Bits);
            for (int y = 0; y < 8; ++y) {
                ws[y * 8 + x] = dcValue;
            }
        } else {
            int32_t r[8];
            THP_IDCT_1D(s[0], s[8], s[16], s[24], s[32], s[40], s[48], s[56], r);
            for (int y = 0; y < 8; ++y) {
                ws[y * 8 + x] = Descale(r[y], kConstBits - kPass1Bits);
            }
        }
        for (int y = 0; y < 8; ++y) {
            s[y * 8] = 0;
        }
    }
    constexpr int kFinal = kConstBits + kPass1Bits + 3;
    for (int y = 0; y < 8; ++y) {
        const int32_t* s = ws + y * 8;
        uint8_t* d = out + y * outStride;
        if ((s[1] | s[2] | s[3] | s[4] | s[5] | s[6] | s[7]) == 0) {
            std::memset(d, ClampSample(Descale(s[0], kPass1Bits + 3) + 128), 8);
            continue;
        }
        int32_t r[8];
        THP_IDCT_1D(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], r);
        for (int i = 0; i < 8; ++i) {
            d[i] = ClampSample(Descale(r[i], kFinal) + 128);
        }
    }
}

#undef THP_IDCT_1D

// Decodes one block's coefficients, dequantised, into coefficients[] (natural order), which
// must be all zero on entry. last receives the highest zigzag index written.
bool DecodeBlock(BitReader& br, Decoder& dec, Component& comp, int32_t* coefficients, int& last) {
    const auto& q = dec.quant[comp.quant & 3];
    const auto& dcTable = dec.dc[comp.dcTable & 1];
    const auto& acTable = dec.ac[comp.acTable & 1];
    const int dcLength = DecodeSymbol(br, dcTable);
    if (dcLength > 16) {
        return false;
    }
    const int diff = dcLength != 0 ? Extend(br.get(dcLength), dcLength) : 0;
    comp.dcPredictor += diff;
    coefficients[0] = comp.dcPredictor * q[0];
    last = 0;
    for (int k = 1; k < 64;) {
        const int rs = DecodeSymbol(br, acTable);
        const int run = rs >> 4, size = rs & 15;
        if (size == 0) {
            if (run != 15) {
                break;  // end of block
            }
            k += 16;
            continue;
        }
        k += run;
        if (k > 63) {
            return false;
        }
        const int value = Extend(br.get(size), size);
        coefficients[kZigzag[k]] = value * q[k];
        last = k;
        ++k;
    }
    return !br.overrun;
}

// Copies an 8x8 block into a GX I8 texture (8x4 tiles, row-major tile order).
void StoreBlockI8(const uint8_t* block, uint8_t* plane, int planeWidth, int bx, int by) {
    const int tilesPerRow = planeWidth / 8;
    for (int row = 0; row < 8; ++row) {
        const int y = by + row;
        uint8_t* dst = plane + ((y >> 2) * tilesPerRow + (bx >> 3)) * 32 + (y & 3) * 8;
        std::memcpy(dst, block + row * 8, 8);
    }
}

uint16_t Be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

}  // namespace

bool ReadSize(const uint8_t* data, size_t size, int& width, int& height) {
    const uint8_t* p = data;
    const uint8_t* end = data + size;
    while (end - p >= 4 && p[0] == 0xFF) {
        while (p < end && *p == 0xFF) {
            ++p;
        }
        if (p >= end) {
            return false;
        }
        const uint8_t marker = *p++;
        if (marker == 0xD8) {
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA || end - p < 2) {
            return false;
        }
        const int length = Be16(p);
        if (length < 2 || end - p < length) {
            return false;
        }
        if (marker == 0xC0 && length >= 7) {
            height = Be16(p + 3);
            width = Be16(p + 5);
            return width > 0 && height > 0;
        }
        p += length;
    }
    return false;
}

Result DecodeFrame(const uint8_t* data, size_t size, uint8_t* planeY, uint8_t* planeU, uint8_t* planeV) {
    Decoder dec;
    const uint8_t* p = data;
    const uint8_t* end = data + size;
    for (;;) {
        if (end - p < 2 || p[0] != 0xFF) {
            return {false, 0, 0, "bad marker"};
        }
        while (p < end && *p == 0xFF) {
            ++p;
        }
        if (p >= end) {
            return {false, 0, 0, "truncated"};
        }
        const uint8_t marker = *p++;
        if (marker == 0xD8) {  // SOI
            continue;
        }
        if (marker == 0xD9) {  // EOI before a scan
            return {false, 0, 0, "no scan"};
        }
        if (end - p < 2) {
            return {false, 0, 0, "truncated"};
        }
        const int length = Be16(p);
        if (length < 2 || end - p < length) {
            return {false, 0, 0, "bad segment length"};
        }
        const uint8_t* seg = p + 2;
        const uint8_t* segEnd = p + length;
        p = segEnd;
        switch (marker) {
        case 0xDB:  // DQT
            while (seg < segEnd) {
                const int pq = seg[0] >> 4, tq = seg[0] & 3;
                ++seg;
                for (int i = 0; i < 64; ++i) {
                    if (pq != 0) {
                        dec.quant[tq][i] = Be16(seg);
                        seg += 2;
                    } else {
                        dec.quant[tq][i] = *seg++;
                    }
                }
            }
            break;
        case 0xC4:  // DHT
            while (seg + 17 <= segEnd) {
                const int tc = seg[0] >> 4, th = seg[0] & 1;
                const uint8_t* counts = seg + 1;
                int total = 0;
                for (int i = 0; i < 16; ++i) {
                    total += counts[i];
                }
                if (seg + 17 + total > segEnd) {
                    return {false, 0, 0, "bad DHT"};
                }
                if (!BuildHuffman(tc == 0 ? dec.dc[th] : dec.ac[th], counts, seg + 17, total)) {
                    return {false, 0, 0, "bad DHT"};
                }
                seg += 17 + total;
            }
            break;
        case 0xC0: {  // SOF0
            dec.height = Be16(seg + 1);
            dec.width = Be16(seg + 3);
            dec.componentCount = seg[5];
            if (dec.componentCount != 3) {
                return {false, dec.width, dec.height, "not three components"};
            }
            for (int i = 0; i < 3; ++i) {
                auto& c = dec.components[i];
                c.id = seg[6 + i * 3];
                c.h = seg[7 + i * 3] >> 4;
                c.v = seg[7 + i * 3] & 15;
                c.quant = seg[8 + i * 3];
            }
            dec.haveFrame = true;
            break;
        }
        case 0xDA: {  // SOS: the entropy-coded data follows
            if (!dec.haveFrame) {
                return {false, 0, 0, "scan before frame"};
            }
            const int count = seg[0];
            for (int i = 0; i < count && i < 3; ++i) {
                const uint8_t id = seg[1 + i * 2];
                for (auto& c : dec.components) {
                    if (c.id == id) {
                        c.dcTable = seg[2 + i * 2] >> 4;
                        c.acTable = seg[2 + i * 2] & 15;
                    }
                }
            }
            const auto& y = dec.components[0];
            if (y.h != 2 || y.v != 2 || dec.components[1].h != 1 || dec.components[1].v != 1 ||
                dec.components[2].h != 1 || dec.components[2].v != 1 || (dec.width & 15) != 0 ||
                (dec.height & 15) != 0) {
                return {false, dec.width, dec.height, "unsupported layout"};
            }
            BitReader br{p, end};
            alignas(16) int32_t coefficients[64] = {};
            int last = 0;
            alignas(16) uint8_t block[64];
            const int mcuCols = dec.width / 16, mcuRows = dec.height / 16;
            for (int my = 0; my < mcuRows; ++my) {
                for (int mx = 0; mx < mcuCols; ++mx) {
                    for (int b = 0; b < 4; ++b) {
                        if (!DecodeBlock(br, dec, dec.components[0], coefficients, last)) {
                            return {false, dec.width, dec.height, "corrupt scan"};
                        }
                        InverseDct(coefficients, last, block, 8);
                        StoreBlockI8(block, planeY, dec.width, mx * 16 + (b & 1) * 8, my * 16 + (b >> 1) * 8);
                    }
                    for (int c = 1; c < 3; ++c) {
                        if (!DecodeBlock(br, dec, dec.components[c], coefficients, last)) {
                            return {false, dec.width, dec.height, "corrupt scan"};
                        }
                        InverseDct(coefficients, last, block, 8);
                        StoreBlockI8(block, c == 1 ? planeU : planeV, dec.width / 2, mx * 8, my * 8);
                    }
                }
            }
            return {true, dec.width, dec.height, nullptr};
        }
        default:  // APPn, COM and anything else: skipped
            break;
        }
    }
}

}  // namespace ThpDecode

#ifndef THP_DECODE_HOST_TEST

#include "hle_stubs.h"
#include "memory.h"
#include "runtime_log.h"

// s32 THPVideoDecode(void* file, void* tileY, void* tileU, void* tileV, void* work)
// Returns 0 on success, like the game's decoder; the work area is not needed.
extern "C" uint32_t THPVideoDecode_HLE_801b3bac(uint32_t file, uint32_t tileY, uint32_t tileU, uint32_t tileV,
                                                uint32_t /*work*/) {
    constexpr uint32_t kError = 25;
    if (file == 0 || tileY == 0 || tileU == 0 || tileV == 0) {
        return kError;
    }
    // The frame's size is not passed in; THP frames are well below this, and the window is
    // shrunk to what is mapped after the frame start.
    size_t window = 1u << 20;
    while (window > 4096 && !Memory::Contains(file, window)) {
        window >>= 1;
    }
    const uint8_t* data = Memory::GetPointer(file, window);
    int width = 0, height = 0;
    if (!ThpDecode::ReadSize(data, window, width, height)) {
        return kError;
    }
    if (width <= 0 || height <= 0) {
        return kError;
    }
    const size_t ySize = static_cast<size_t>(width) * height;
    uint8_t* y = Memory::GetPointer(tileY, ySize);
    uint8_t* u = Memory::GetPointer(tileU, ySize / 4);
    uint8_t* v = Memory::GetPointer(tileV, ySize / 4);
    const auto result = ThpDecode::DecodeFrame(data, window, y, u, v);
    if (!result.ok) {
        static int reported = 0;
        if (reported++ < 8) {
            RT_LOG(RT_TAG_HLE) << "THPVideoDecode: " << result.error << " (" << result.width << "x" << result.height
                               << ")" << std::endl;
        }
        return kError;
    }
    return 0;
}

PPC_NATIVE_OVERRIDE(801B3BAC, THPVideoDecode_HLE_801b3bac, uint32_t,
                    (uint32_t file, uint32_t tileY, uint32_t tileU, uint32_t tileV, uint32_t work),
                    (file, tileY, tileU, tileV, work));

#endif
