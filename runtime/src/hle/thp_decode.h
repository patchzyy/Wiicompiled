#pragma once
// Native THP video frame decoder (see thp_decode.cpp).

#include <cstddef>
#include <cstdint>

namespace ThpDecode {

struct Result {
    bool ok;
    int width;
    int height;
    const char* error;
};

// Reads the frame size from the frame header (SOF0) without decoding.
bool ReadSize(const uint8_t* data, size_t size, int& width, int& height);

// Decodes one THP video frame into three GX I8 textures: Y (width x height) and U, V
// (width/2 x height/2), each laid out in 8x4 texel tiles.
Result DecodeFrame(const uint8_t* data, size_t size, uint8_t* planeY, uint8_t* planeU, uint8_t* planeV);

}  // namespace ThpDecode
