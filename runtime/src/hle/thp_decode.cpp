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

// AAN-style separable inverse DCT on dequantised coefficients, writing 8x8 samples with
// level shift and clamping.
void InverseDct(const float* in, uint8_t* out, int outStride) {
    constexpr float c1 = 1.387039845f, c2 = 1.306562965f, c3 = 1.175875602f, c5 = 0.785694958f,
                    c6 = 0.541196100f, c7 = 0.275899379f;
    float tmp[64];
    for (int x = 0; x < 8; ++x) {
        const float* s = in + x;
        if (s[8] == 0 && s[16] == 0 && s[24] == 0 && s[32] == 0 && s[40] == 0 && s[48] == 0 && s[56] == 0) {
            const float dcValue = s[0] * 0.353553391f;
            for (int y = 0; y < 8; ++y) {
                tmp[y * 8 + x] = dcValue;
            }
            continue;
        }
        const float x0 = s[0], x1 = s[8], x2 = s[16], x3 = s[24], x4 = s[32], x5 = s[40], x6 = s[48],
                    x7 = s[56];
        // Even part.
        const float e0 = (x0 + x4) * 0.353553391f;
        const float e1 = (x0 - x4) * 0.353553391f;
        const float e2 = (x2 * c6 - x6 * c2) * 0.353553391f;
        const float e3 = (x2 * c2 + x6 * c6) * 0.353553391f;
        const float a0 = e0 + e3, a3 = e0 - e3, a1 = e1 + e2, a2 = e1 - e2;
        // Odd part.
        const float o0 = (x1 * c1 + x3 * c3 + x5 * c5 + x7 * c7) * 0.353553391f;
        const float o1 = (x1 * c3 - x3 * c7 - x5 * c1 - x7 * c5) * 0.353553391f;
        const float o2 = (x1 * c5 - x3 * c1 + x5 * c7 + x7 * c3) * 0.353553391f;
        const float o3 = (x1 * c7 - x3 * c5 + x5 * c3 - x7 * c1) * 0.353553391f;
        tmp[0 * 8 + x] = a0 + o0;
        tmp[7 * 8 + x] = a0 - o0;
        tmp[1 * 8 + x] = a1 + o1;
        tmp[6 * 8 + x] = a1 - o1;
        tmp[2 * 8 + x] = a2 + o2;
        tmp[5 * 8 + x] = a2 - o2;
        tmp[3 * 8 + x] = a3 + o3;
        tmp[4 * 8 + x] = a3 - o3;
    }
    for (int y = 0; y < 8; ++y) {
        const float* s = tmp + y * 8;
        const float x0 = s[0], x1 = s[1], x2 = s[2], x3 = s[3], x4 = s[4], x5 = s[5], x6 = s[6], x7 = s[7];
        const float e0 = (x0 + x4) * 0.353553391f;
        const float e1 = (x0 - x4) * 0.353553391f;
        const float e2 = (x2 * c6 - x6 * c2) * 0.353553391f;
        const float e3 = (x2 * c2 + x6 * c6) * 0.353553391f;
        const float a0 = e0 + e3, a3 = e0 - e3, a1 = e1 + e2, a2 = e1 - e2;
        const float o0 = (x1 * c1 + x3 * c3 + x5 * c5 + x7 * c7) * 0.353553391f;
        const float o1 = (x1 * c3 - x3 * c7 - x5 * c1 - x7 * c5) * 0.353553391f;
        const float o2 = (x1 * c5 - x3 * c1 + x5 * c7 + x7 * c3) * 0.353553391f;
        const float o3 = (x1 * c7 - x3 * c5 + x5 * c3 - x7 * c1) * 0.353553391f;
        const float r[8] = {a0 + o0, a1 + o1, a2 + o2, a3 + o3, a3 - o3, a2 - o2, a1 - o1, a0 - o0};
        uint8_t* d = out + y * outStride;
        for (int i = 0; i < 8; ++i) {
            const int v = static_cast<int>(r[i] + 128.5f);
            d[i] = static_cast<uint8_t>(std::clamp(v, 0, 255));
        }
    }
}

bool DecodeBlock(BitReader& br, Decoder& dec, Component& comp, float* coefficients) {
    std::fill(coefficients, coefficients + 64, 0.f);
    const auto& q = dec.quant[comp.quant & 3];
    const auto& dcTable = dec.dc[comp.dcTable & 1];
    const auto& acTable = dec.ac[comp.acTable & 1];
    const int dcLength = DecodeSymbol(br, dcTable);
    if (dcLength > 16) {
        return false;
    }
    const int diff = dcLength != 0 ? Extend(br.get(dcLength), dcLength) : 0;
    comp.dcPredictor += diff;
    coefficients[0] = static_cast<float>(comp.dcPredictor * q[0]);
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
        coefficients[kZigzag[k]] = static_cast<float>(value * q[k]);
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
            alignas(16) float coefficients[64];
            alignas(16) uint8_t block[64];
            const int mcuCols = dec.width / 16, mcuRows = dec.height / 16;
            for (int my = 0; my < mcuRows; ++my) {
                for (int mx = 0; mx < mcuCols; ++mx) {
                    for (int b = 0; b < 4; ++b) {
                        if (!DecodeBlock(br, dec, dec.components[0], coefficients)) {
                            return {false, dec.width, dec.height, "corrupt scan"};
                        }
                        InverseDct(coefficients, block, 8);
                        StoreBlockI8(block, planeY, dec.width, mx * 16 + (b & 1) * 8, my * 16 + (b >> 1) * 8);
                    }
                    for (int c = 1; c < 3; ++c) {
                        if (!DecodeBlock(br, dec, dec.components[c], coefficients)) {
                            return {false, dec.width, dec.height, "corrupt scan"};
                        }
                        InverseDct(coefficients, block, 8);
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
